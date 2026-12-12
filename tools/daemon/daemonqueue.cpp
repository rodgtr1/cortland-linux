// The queue's runner (docs/queue.md): turns ready items into tasks with one
// worker each, runs the repository's checks when a worker reports, and moves
// items through their states. Every decision goes through the pure core in
// src/queue.h; this file does the git, the files and the panes.
//
// Cortland leads each item's task: the task's leadPane is "queue:<repo root>",
// so what a worker sends its lead (report, question, exit, agent state) comes
// to queueWorkerEvent instead of into a pane. Workers open in a window's
// "Queue · <repo>" tab: the first one's pane opens it, the rest split beside
// a worker there, and it closes with its last; they're ordinary task workers
// made by task_spawn.

#include "daemonserver.h"

#include "agentmail.h"
#include "agytrust.h"
#include "agentstate.h"
#include "config.h"
#include "headlessvt.h"
#include "ptyprocess.h"
#include "ipcserver.h"
#include "panenames.h"
#include "sandbox.h"
#include "queue.h"
#include "taskboard.h"
#include "verify.h"
#include "worktrees.h"

#include <QCoreApplication>
#include <QDateTime>
#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QFutureWatcher>
#include <QJsonArray>
#include <QJsonObject>
#include <QHash>
#include <QMutex>
#include <QPointer>
#include <QCryptographicHash>
#include <QProcess>
#include <QRegularExpression>
#include <QScopeGuard>
#include <QSet>
#include <QStandardPaths>
#include <QJsonDocument>
#include <QThread>
#include <QTimer>
#include <QUuid>
#include <QtConcurrent/QtConcurrentRun>

#include <algorithm>
#include <atomic>
#include <optional>

namespace cortlandd {
namespace {

const QString kLeadPrefix = QStringLiteral("queue:");

QJsonObject qOk(const QJsonObject& result = {}) {
    QJsonObject r{{QStringLiteral("ok"), true}};
    if (!result.isEmpty()) r[QStringLiteral("result")] = result;
    return r;
}

QJsonObject qFail(const QString& error) { return {{QStringLiteral("ok"), false}, {QStringLiteral("error"), error}}; }

QString now(bool ms = false) {
    return QDateTime::currentDateTimeUtc().toString(ms ? QStringLiteral("yyyy-MM-dd'T'HH:mm:ss.zzz'Z'")
                                                      : QStringLiteral("yyyy-MM-dd'T'HH:mm:ss'Z'"));
}

template <typename Work, typename Done>
void inBackground(QObject* owner, Work work, Done done) {
    using T = std::invoke_result_t<Work>;
    auto* watcher = new QFutureWatcher<T>(owner);
    QObject::connect(watcher, &QFutureWatcher<T>::finished, owner, [watcher, done = std::move(done)]() mutable {
        T result = watcher->result();
        watcher->deleteLater();
        done(result);
    });
    watcher->setFuture(QtConcurrent::run(std::move(work)));
}

// git and gh, off the event loop only: each run on the event loop's thread is
// counted (DaemonServer::queueGitOnMainThreadForTest) and warned about.
std::atomic<int> gitOnMainThread{0};
// Every git run, by subcommand (DaemonServer::queueGitRunsForTest).
QMutex gitRunsMutex;
QHash<QString, int> gitRuns;
void offTheEventLoop(const char* what, const QStringList& args) {
    const QCoreApplication* app = QCoreApplication::instance();
    if (!app || QThread::currentThread() != app->thread()) return;
    ++gitOnMainThread;
    qWarning("cortlandd: %s %s ran on the event loop", what, qPrintable(args.join(QLatin1Char(' '))));
}

// git, off the event loop only.
struct Git {
    bool ok = false;
    QString out;
    QString err;
};
Git git(const QString& dir, const QStringList& args) {
    offTheEventLoop("git", args);
    {
        const QMutexLocker lock(&gitRunsMutex);
        ++gitRuns[args.value(0)];
    }
    QProcess p;
    p.setWorkingDirectory(dir);
    QProcessEnvironment env = QProcessEnvironment::systemEnvironment();
    env.insert(QStringLiteral("GIT_TERMINAL_PROMPT"), QStringLiteral("0"));
    p.setProcessEnvironment(env);
    p.start(QStringLiteral("git"), args);
    if (!p.waitForFinished(60000)) {
        p.kill();
        p.waitForFinished(1000);
        return {false, {}, QStringLiteral("git timed out")};
    }
    return {p.exitStatus() == QProcess::NormalExit && p.exitCode() == 0, QString::fromUtf8(p.readAllStandardOutput()),
            QString::fromUtf8(p.readAllStandardError())};
}

// The main checkout of the repository holding `dir` (a worktree's too), so
// every worktree shares one queue.
QString mainRoot(const QString& dir) {
    const Git g = git(dir, {QStringLiteral("rev-parse"), QStringLiteral("--path-format=absolute"),
                            QStringLiteral("--git-common-dir")});
    if (!g.ok) return {};
    const QString common = QDir::cleanPath(g.out.trimmed());
    if (QFileInfo(common).fileName() != QLatin1String(".git")) return {};
    return QFileInfo(QFileInfo(common).absolutePath()).canonicalFilePath();
}

bool branchExists(const QString& root, const QString& branch) {
    return git(root, {QStringLiteral("rev-parse"), QStringLiteral("--verify"), QStringLiteral("--quiet"),
                      QStringLiteral("refs/heads/") + branch})
        .ok;
}

// origin's HEAD, else main, else master, else what the main checkout is on.
QString defaultBranch(const QString& root) {
    const Git g = git(root, {QStringLiteral("symbolic-ref"), QStringLiteral("--short"),
                             QStringLiteral("refs/remotes/origin/HEAD")});
    if (g.ok && g.out.trimmed().startsWith(QLatin1String("origin/"))) {
        const QString b = g.out.trimmed().mid(7);
        if (branchExists(root, b)) return b;
    }
    for (const QString& b : {QStringLiteral("main"), QStringLiteral("master")})
        if (branchExists(root, b)) return b;
    return worktree::primaryBranch(root);
}

bool merged(const QString& root, const QString& branch, const QString& into) {
    return branchExists(root, branch) &&
           git(root, {QStringLiteral("merge-base"), QStringLiteral("--is-ancestor"), branch, into}).ok;
}

// Commits on `into` the branch doesn't have, for a branch known to exist; -1
// when git can't say.
int behindExisting(const QString& root, const QString& branch, const QString& into) {
    const Git g = git(root, {QStringLiteral("rev-list"), QStringLiteral("--count"), branch + QStringLiteral("..") + into});
    bool ok = false;
    const int n = g.out.trimmed().toInt(&ok);
    return g.ok && ok ? n : -1;
}

// The local branches and origin's copies of them, from one git run: for
// queue_list, which asks about every item and card. Empty when git fails,
// so every branch then reads as missing (and unpushed), as a rev-parse each
// would. On origin means git's own record of it, no network call: as fresh
// as the last push or fetch.
struct Refs {
    QSet<QString> names;  // full ref names: refs/heads/…, refs/remotes/origin/…
    bool local(const QString& branch) const {
        return !branch.isEmpty() && names.contains(QStringLiteral("refs/heads/") + branch);
    }
    bool onOrigin(const QString& branch) const {
        return !branch.isEmpty() && names.contains(QStringLiteral("refs/remotes/origin/") + branch);
    }
};

Refs loadRefs(const QString& root) {
    Refs r;
    const Git g = git(root, {QStringLiteral("for-each-ref"), QStringLiteral("--format=%(refname)"),
                             QStringLiteral("refs/heads"), QStringLiteral("refs/remotes/origin")});
    if (!g.ok) return r;
    for (const QString& line : g.out.split(QLatin1Char('\n'), Qt::SkipEmptyParts)) r.names.insert(line.trimmed());
    return r;
}

// The GitHub CLI, with no prompts, colour or update notices; not ok when
// there's no gh.
Git gh(const QString& dir, const QStringList& args) {
    const QString program = QStandardPaths::findExecutable(QStringLiteral("gh"));
    offTheEventLoop("gh", args);
    if (program.isEmpty()) return {false, {}, QStringLiteral("no gh")};
    QProcess p;
    p.setWorkingDirectory(dir);
    QProcessEnvironment env = QProcessEnvironment::systemEnvironment();
    for (const char* k : {"GH_PROMPT_DISABLED", "GH_NO_UPDATE_NOTIFIER", "NO_COLOR"}) env.insert(QLatin1String(k), QStringLiteral("1"));
    env.insert(QStringLiteral("GIT_TERMINAL_PROMPT"), QStringLiteral("0"));
    p.setProcessEnvironment(env);
    p.start(program, args);
    if (!p.waitForFinished(60000)) {
        p.kill();
        p.waitForFinished(1000);
        return {false, {}, QStringLiteral("gh timed out")};
    }
    return {p.exitStatus() == QProcess::NormalExit && p.exitCode() == 0, QString::fromUtf8(p.readAllStandardOutput()),
            QString::fromUtf8(p.readAllStandardError())};
}

// "+12 −3" for base...branch, or empty.
QString shortDiff(const QString& root, const QString& base, const QString& branch) {
    const Git g = git(root, {QStringLiteral("diff"), QStringLiteral("--shortstat"), base + QStringLiteral("...") + branch});
    if (!g.ok) return {};
    static const QRegularExpression ins(QStringLiteral("(\\d+) insertion")), del(QStringLiteral("(\\d+) deletion"));
    const auto a = ins.match(g.out), d = del.match(g.out);
    return QStringLiteral("+%1 \u2212%2")
        .arg(a.hasMatch() ? a.captured(1) : QStringLiteral("0"), d.hasMatch() ? d.captured(1) : QStringLiteral("0"));
}

QString readText(const QString& path) {
    QFile f(path);
    if (!f.open(QIODevice::ReadOnly)) return {};
    return QString::fromUtf8(f.read(256 * 1024));
}

bool writeText(const QString& path, const QString& text) {
    QDir().mkpath(QFileInfo(path).absolutePath());
    QString error;
    return taskboard::save(path, text, &error);
}

// An item's JSON with what git knows: how far its branch is behind the
// default branch. With `refs` (queue_list: every item at once), branches are
// looked up in it instead of one git run each, and a done item's behind is
// left out: it's finished, and done items pile up. queue_show passes none.
QJsonObject itemWithGit(const QString& root, const queue::Item& it, const QString& def, bool body,
                        const Refs* refs = nullptr, bool withGit = true) {
    QJsonObject o = queue::toJson(it, body);
    o[QStringLiteral("file")] = queue::itemPath(queue::queueDir(root), it.id);
    if (!withGit) return o;
    auto exists = [&](const QString& b) { return refs ? refs->local(b) : branchExists(root, b); };
    const bool skipBehind = it.state == queue::State::Dropped || (refs && it.state == queue::State::Done);
    if (!it.branch.isEmpty() && !skipBehind && exists(it.branch)) {
        const int n = behindExisting(root, it.branch, def);
        if (n >= 0) {
            o[QStringLiteral("behind")] = n;
            o[QStringLiteral("behind_text")] = QStringLiteral("behind %1 by %2").arg(def).arg(n);
        }
    }
    // What review would show: the branch's own changes on its base.
    if ((it.state == queue::State::Review || it.state == queue::State::Done) && !it.branch.isEmpty() &&
        !it.base.isEmpty() && exists(it.branch)) {
        const Git g = git(root, {QStringLiteral("diff"), QStringLiteral("--shortstat"),
                                 it.base + QStringLiteral("...") + it.branch});
        if (g.ok) {
            static const QRegularExpression ins(QStringLiteral("(\\d+) insertion")), del(QStringLiteral("(\\d+) deletion"));
            const auto a = ins.match(g.out), d = del.match(g.out);
            o[QStringLiteral("diff")] = QStringLiteral("+%1 \u2212%2")
                                            .arg(a.hasMatch() ? a.captured(1) : QStringLiteral("0"),
                                                 d.hasMatch() ? d.captured(1) : QStringLiteral("0"));
        }
    }
    return o;
}

// The person's git identity as the repository sees it (its own config, then
// the global one with its includes), as GIT_AUTHOR_* and GIT_COMMITTER_*: a
// sandboxed worker can't read a git config that links outside home, and
// mustn't make one up. Empty when git has none.
QStringList gitIdentityEnv(const QString& root) {
    const QString name = git(root, {QStringLiteral("config"), QStringLiteral("user.name")}).out.trimmed();
    const QString email = git(root, {QStringLiteral("config"), QStringLiteral("user.email")}).out.trimmed();
    if (name.isEmpty() || email.isEmpty()) return {};
    return {QStringLiteral("GIT_AUTHOR_NAME=") + name, QStringLiteral("GIT_AUTHOR_EMAIL=") + email,
            QStringLiteral("GIT_COMMITTER_NAME=") + name, QStringLiteral("GIT_COMMITTER_EMAIL=") + email};
}

// agy's trust in an item's worktree (agytrust.h), just before an agy worker
// or reviewer starts in it: agy asks "is this folder safe?" in any folder not
// listed by exact path, and nobody is there to answer. Only the worktree
// cortlandd makes for the item's branch beside the queue's repository,
// <root>.worktrees/<branch> (`worktree`, the item's: never a pane's folder),
// and only if the repository's main checkout is trusted already. Runs git:
// off the event loop. Returns what it did, for the log.
QString trustItemWorktree(const QString& root, const QString& branch, const QString& worktree) {
    const QString got = QFileInfo(worktree).canonicalFilePath();
    const QString expected = QFileInfo(worktree::pathForBranch(branch, root)).canonicalFilePath();
    if (got.isEmpty() || got != expected)
        return QStringLiteral("agy trust: %1 isn't %2's own worktree beside %3; not trusted").arg(worktree, branch, root);
    QString log;
    agytrust::forgetGone(&log);
    agytrust::trustWorktree(worktree::mainCheckout(root), got, &log);
    return log;
}

// Checks to run: a command from the repository's verify.toml or config.toml's
// [verify] (verify::hasCommands). A starter with every command commented out
// is no checks.
bool repoHasChecks(const QString& root, const Config* config) {
    return verify::hasCommands(root, config ? config->section(QStringLiteral("verify")) : QVariantMap{});
}

// Whether a CLI is installed, looked up as worktree::findTool does (PATH, then
// the usual bin folders cortlandd's PATH may lack): the default reviewer
// prefers another family's when one is installed (queue::defaultReviewer).
bool cliInstalled(const QString& program) { return !worktree::findTool(program).isEmpty(); }

// Each agent review's verdict, in order: reports/<id>.reviews.json.
QString reviewsPath(const QString& qdir, const QString& id) {
    return queue::reportPath(qdir, id).chopped(3) + QStringLiteral(".reviews.json");
}

QJsonArray readReviews(const QString& qdir, const QString& id) {
    return QJsonDocument::fromJson(readText(reviewsPath(qdir, id)).toUtf8()).array();
}

// The lead's answers and escalations, the fallbacks to you, and your
// overrules, in order: reports/<id>.answers.json, entries {by ("lead",
// "you", "Cortland"), kind (answer, escalate, fallback, overrule), text,
// question (what was asked), at}.
QString answersPath(const QString& qdir, const QString& id) {
    return queue::reportPath(qdir, id).chopped(3) + QStringLiteral(".answers.json");
}

QJsonArray readAnswers(const QString& qdir, const QString& id) {
    return QJsonDocument::fromJson(readText(answersPath(qdir, id)).toUtf8()).array();
}

void appendAnswer(const QString& qdir, const QString& id, const QJsonObject& entry) {
    QJsonArray all = readAnswers(qdir, id);
    QJsonObject e = entry;
    e[QStringLiteral("at")] = now();
    all << e;
    writeText(answersPath(qdir, id), QString::fromUtf8(QJsonDocument(all).toJson(QJsonDocument::Indented)));
}

// The worktree's changed and untracked files, as git status lists them
// (files git ignores aren't). `ok` false: git status failed (no worktree, or
// not a git checkout). git, so off the event loop only.
struct WorktreeStatus {
    bool ok = false;
    QString error;
    QList<std::pair<QString, QString>> entries;  // "XY" status → path
    QStringList paths() const {
        QStringList out;
        for (const auto& e : entries) out << e.second;
        return out;
    }
};
WorktreeStatus worktreeStatus(const QString& worktree) {
    WorktreeStatus s;
    if (worktree.isEmpty() || !QFileInfo(worktree).isDir()) {
        s.error = worktree.isEmpty() ? QStringLiteral("the item has no worktree")
                                     : QStringLiteral("its worktree %1 is gone").arg(worktree);
        return s;
    }
    const Git st = git(worktree, {QStringLiteral("status"), QStringLiteral("--porcelain=v1"), QStringLiteral("-z"),
                                  QStringLiteral("--untracked-files=all")});
    s.ok = st.ok;
    if (!st.ok) s.error = st.err.trimmed().isEmpty() ? QStringLiteral("git status failed") : st.err.trimmed();
    const QStringList entries = st.out.split(QLatin1Char('\0'), Qt::SkipEmptyParts);
    for (int i = 0; i < entries.size(); ++i) {
        const QString& e = entries[i];
        if (e.size() < 4) continue;
        const QString xy = e.left(2);
        if (xy.contains(QLatin1Char('R')) || xy.contains(QLatin1Char('C'))) ++i;  // its old path follows
        s.entries.append({xy, e.mid(3)});
    }
    return s;
}

// Ask an agent (docs/queue.md, "Ask an agent"): the item's draft request,
// reports/<id>.draft.json: {task, question_at (when the question it's for was
// asked), pane (the one asked; empty while it opens), by ("lead", or the
// worker command's short name), opened (Cortland opened the pane), worker
// (its task worker id, when opened), asked_at}, and once the draft is in,
// {text, why} or {yours}, and at. The brief of a pane Cortland opens is
// reports/<id>.draft/brief.md (mounted read-only in its sandbox).
QString draftPath(const QString& qdir, const QString& id) {
    return queue::reportPath(qdir, id).chopped(3) + QStringLiteral(".draft.json");
}
QString draftDir(const QString& qdir, const QString& id) { return queue::reportPath(qdir, id).chopped(3) + QStringLiteral(".draft"); }
QJsonObject readDraft(const QString& qdir, const QString& id) {
    return QJsonDocument::fromJson(readText(draftPath(qdir, id)).toUtf8()).object();
}
void writeDraft(const QString& qdir, const QString& id, const QJsonObject& draft) {
    writeText(draftPath(qdir, id), QString::fromUtf8(QJsonDocument(draft).toJson(QJsonDocument::Indented)));
}
bool draftIsIn(const QJsonObject& d) {
    return d.contains(QStringLiteral("text")) || d.contains(QStringLiteral("yours"));
}

// What a reviewer must leave as it was: the branch's commit, and the
// worktree's state (each changed or untracked file's status and content, and
// its HEAD when that isn't the branch's tip). `tree` is "clean" or a hash of
// `files`. Kept as reports/<id>.review-state.json while the review runs, so
// the verdict can say which files changed. git, so off the event loop only.
struct TreeSnap {
    QString head;
    QString tree;
    QJsonObject files;  // path → "XY <sha1 of its content>" (and "(HEAD)" → where it points)
};
QString reviewStatePath(const QString& qdir, const QString& id) {
    return queue::reportPath(qdir, id).chopped(3) + QStringLiteral(".review-state.json");
}
TreeSnap snapTree(const QString& root, const QString& worktree, const QString& branch) {
    TreeSnap s;
    if (!branch.isEmpty())
        s.head = git(root, {QStringLiteral("rev-parse"), QStringLiteral("--verify"), QStringLiteral("--quiet"),
                            QStringLiteral("refs/heads/") + branch})
                     .out.trimmed();
    if (!worktree.isEmpty() && QFileInfo(worktree).isDir()) {
        const QString wtHead = git(worktree, {QStringLiteral("rev-parse"), QStringLiteral("HEAD")}).out.trimmed();
        const QString sym = git(worktree, {QStringLiteral("symbolic-ref"), QStringLiteral("-q"), QStringLiteral("HEAD")})
                                .out.trimmed();
        if (sym != QLatin1String("refs/heads/") + branch || wtHead != s.head)
            s.files.insert(QStringLiteral("(HEAD)"), (sym.isEmpty() ? QStringLiteral("detached") : sym) + QLatin1Char(' ') + wtHead);
        for (const auto& [xy, path] : worktreeStatus(worktree).entries) {
            QFile f(QDir(worktree).filePath(path));
            QString hash = QStringLiteral("gone");
            if (f.open(QIODevice::ReadOnly)) {
                QCryptographicHash h(QCryptographicHash::Sha1);
                h.addData(&f);
                hash = QString::fromLatin1(h.result().toHex());
            }
            s.files.insert(path, xy + QLatin1Char(' ') + hash);
        }
    }
    s.tree = s.files.isEmpty()
                 ? QStringLiteral("clean")
                 : QString::fromLatin1(
                       QCryptographicHash::hash(QJsonDocument(s.files).toJson(QJsonDocument::Compact), QCryptographicHash::Sha1)
                           .toHex()
                           .left(16));
    return s;
}

// The checks' result in a line, for the reviewer's brief: which passed, and
// what the worker left uncommitted (in the worktree the checks ran in, but
// not on the branch).
QString checksResult(const QString& qdir, const queue::Item& it);
QString checksSummary(const QString& qdir, const queue::Item& it) {
    QString out = checksResult(qdir, it);
    if (!it.uncommitted.isEmpty())
        out += QStringLiteral(". The worker left uncommitted changes, which the checks saw but the branch doesn't "
                              "have: %1")
                   .arg(queue::uncommittedList(it.uncommitted));
    if (!it.commitNote.isEmpty()) out += QStringLiteral(". Cortland %1").arg(it.commitNote);
    return out;
}
QString checksResult(const QString& qdir, const queue::Item& it) {
    if (it.checks == QLatin1String("none")) return QStringLiteral("this repository has no checks");
    QStringList names;
    const QJsonArray checks =
        QJsonDocument::fromJson(readText(queue::reportPath(qdir, it.id).chopped(3) + QStringLiteral(".checks.json")).toUtf8())
            .array();
    for (const QJsonValue& v : checks) names << v.toObject().value(QStringLiteral("name")).toString();
    names.removeAll(QString());
    return names.isEmpty() ? QStringLiteral("the repository's checks passed")
                           : QStringLiteral("the repository's checks passed (%1)").arg(names.join(QStringLiteral(", ")));
}

// The task's newest reviewer: the one reviewing the current round.
taskboard::Worker* latestReviewer(taskboard::Task& t) {
    for (auto w = t.workers.rbegin(); w != t.workers.rend(); ++w)
        if (w->role == QLatin1String("reviewer")) return &*w;
    return nullptr;
}

}  // namespace

bool DaemonServer::isQueueLead(const QString& leadPane) { return leadPane.startsWith(kLeadPrefix); }

int DaemonServer::queueGitOnMainThreadForTest() { return gitOnMainThread.load(); }

int DaemonServer::queueGitRunsForTest(const QString& subcommand) {
    const QMutexLocker lock(&gitRunsMutex);
    return gitRuns.value(subcommand);
}

QString DaemonServer::queueRootOf(const QString& leadPane) {
    return isQueueLead(leadPane) ? leadPane.mid(kLeadPrefix.size()) : QString();
}

// Why the item's sandbox_allow can't be mounted as it is, if it can't: each
// path is checked as queue allow checks it (absolute, and not the whole home
// nor anything above it).
static QString sandboxAllowError(const queue::Item& item) {
    if (!item.sandbox) return {};
    for (const QString& p : item.sandboxAllow) {
        if (!p.startsWith(QLatin1Char('/')))
            return QStringLiteral("sandbox_allow: %1 isn't an absolute path").arg(p);
        // As written, and where it leads now (a link to / or the home is the same as naming it).
        const QString canonical = QFileInfo(p).canonicalFilePath();
        if (!Sandbox::mountsWorkspace(QDir::cleanPath(p)) || (!canonical.isEmpty() && !Sandbox::mountsWorkspace(canonical)))
            return QStringLiteral("sandbox_allow: %1 would hand the sandbox your whole home: allow a folder inside "
                                  "it, or run it unsandboxed")
                .arg(p);
    }
    return {};
}

// The person approved the item's privileged fields as they are now
// (docs/queue.md, "By hand"): Mark ready, Add ready, Allow, Retry.
static void queueTrust(const QString& root, const queue::Item& item) {
    if (queue::privilegedFields(item).isEmpty()) return;
    QString error;
    if (!queue::TrustStore().trust(root, item, &error))
        qWarning("cortlandd: queue: couldn't record trust for %s: %s", qPrintable(item.id), qPrintable(error));
}

// --- Requests -----------------------------------------------------------------

void DaemonServer::handleQueue(IpcConnection* conn, const QString& action, const QJsonObject& r,
                               const QString& callerPane, const DaemonSession* callerSession) {
    if (!m_config || !m_config->queueEnabled()) {
        conn->reply(qFail(QStringLiteral("The queue is off: turn it on in Preferences > Agents > Work queue "
                                          "([queue] enabled = true in config.toml)")));
        return;
    }
    // The verdict is the item's reviewer's alone, from its pane.
    if (action == QLatin1String("queue_verdict")) return queueVerdict(conn, r, callerPane);
    // An answer or escalation is the item's lead's alone, from its pane.
    if (action == QLatin1String("queue_answer") || action == QLatin1String("queue_escalate"))
        return queueLeadReply(conn, action, r, callerPane);
    // A draft of your answer is the asked pane's alone, from that pane.
    if (action == QLatin1String("queue_draft")) return queueDraft(conn, r, callerPane, conn->restricted());
    const bool restricted = conn->restricted();
    // An agent's pane (sandboxed, a task's worker, or running an agent) may
    // add drafts and read, nothing more: a planning agent fills the queue,
    // only you start, accept or send back.
    const bool agent = restricted || (callerSession && (callerSession->isSandboxed() || callerSession->runsAgent())) ||
                       (!callerPane.isEmpty() && taskOfWorkerConst(callerPane));
    if (agent && !queue::agentMay(action)) {
        conn->reply(qFail(QStringLiteral("Not from an agent's pane: there, the queue only adds drafts, proposes "
                                         "plans and reads (add, propose, list, show, status)")));
        return;
    }
    // Which repository (docs/queue.md, "Which queue"): a sandboxed pane's
    // own, whatever it names; otherwise the one it names (--repo), else the
    // request's directory, else the caller's. Any of them may be a worktree:
    // mainRoot() takes it to its main checkout, whose queue every worktree
    // shares.
    const QString repo = r.value(QStringLiteral("repo")).toString();
    QString dir;
    if (restricted) {
        if (!callerSession || callerSession->sandboxRoot().isEmpty()) {
            conn->reply(qFail(QStringLiteral("A sandboxed pane without a workspace has no queue")));
            return;
        }
        dir = callerSession->sandboxRoot();
    } else {
        dir = !repo.isEmpty() ? repo : r.value(QStringLiteral("cwd")).toString();
        if (dir.isEmpty() && callerSession) dir = callerSession->currentCwd();
        // The panel names the focused pane: a queue worker's is its queue's,
        // even once Accept has removed the worktree it sits in.
        if (const taskboard::Task* t = taskOfWorkerConst(r.value(QStringLiteral("pane_id")).toString());
            t && isQueueLead(t->leadPane))
            dir = queueRootOf(t->leadPane);
    }
    if (!restricted && !repo.isEmpty() && (!repo.startsWith(QLatin1Char('/')) || !QFileInfo(repo).isDir())) {
        conn->reply(qFail(QStringLiteral("--repo %1 isn't a folder").arg(repo)));
        return;
    }
    if (!dir.startsWith(QLatin1Char('/')) || !QFileInfo(dir).isDir()) {
        conn->reply(qFail(QStringLiteral("Invalid arguments for command: %1 (cwd: an absolute directory in the "
                                         "repository)")
                              .arg(action)));
        return;
    }
    // The planning agent's pane leads what it adds (docs/queue.md, "The
    // lead"); a queue worker's or reviewer's pane doesn't (its fix items
    // take their owner's lead), and you (no agent) lead nothing.
    QString adder;
    // A proposal records the same pane: it leads what the person adds from it.
    if ((action == QLatin1String("queue_add") || action == QLatin1String("queue_propose")) && !callerPane.isEmpty() &&
        callerSession && callerSession->runsAgent()) {
        const taskboard::Task* t = taskOfWorkerConst(callerPane);
        if (!t || !isQueueLead(t->leadPane)) adder = callerPane;
    }
    // A sandboxed pane: its own repository, found without git and without
    // trusting a pointer the sandbox could have written (queue::sandboxedRoot).
    // Naming another (--repo) is refused, never followed.
    if (restricted) {
        QString why;
        const QString root = queue::sandboxedRoot(dir, &why);
        if (root.isEmpty()) {
            conn->reply(qFail(QStringLiteral("No queue for this sandboxed pane: %1. A sandboxed pane can only use its "
                                             "own repository's queue; tell the person.")
                                  .arg(why)));
            return;
        }
        if (!repo.isEmpty()) {
            const QString named = QFileInfo(repo).canonicalFilePath();
            const QString ws = QFileInfo(dir).canonicalFilePath();
            if (named.isEmpty() || (named != root && named != ws && !named.startsWith(ws + QLatin1Char('/')))) {
                conn->reply(qFail(QStringLiteral("A sandboxed pane can only use its own repository's queue (%1), "
                                                 "not %2")
                                      .arg(root, repo)));
                return;
            }
        }
        return queueAction(conn, action, r, root, agent, adder, restricted);
    }
    QPointer<IpcConnection> c(conn);
    const bool fromPane = !callerPane.isEmpty();
    inBackground(this, [dir] { return mainRoot(dir); },
                 [this, c, action, r, agent, dir, adder, restricted, repo, fromPane](const QString& root) {
        if (!c || c->closed()) return;
        if (root.isEmpty()) {
            if (!repo.isEmpty())
                c->reply(qFail(QStringLiteral("No queue: --repo %1 isn't in a git repository (nor a worktree of one)")
                                   .arg(dir)));
            else if (fromPane)
                c->reply(qFail(QStringLiteral("No queue for this pane: its folder, %1, isn't in a git repository (nor "
                                              "a worktree of one). Ask the person which repository's queue it goes "
                                              "in, then run the command again with --repo <that repository>")
                                   .arg(dir)));
            else
                c->reply(qFail(QStringLiteral("Not in a git repository: %1").arg(dir)));
            return;
        }
        queueAction(c, action, r, root, agent, adder, restricted);
    });
}

void DaemonServer::queueAction(IpcConnection* conn, const QString& action, const QJsonObject& r, const QString& root,
                               bool agent, const QString& adder, bool restricted) {
    const QString qdir = queue::queueDir(root);
    QueueRunner& run = m_queues[root];
    run.root = root;
    queueWatch(root);
    auto reply = [conn](const QJsonObject& o) { conn->reply(o); };
    auto fail = [conn](const QString& e) { conn->reply(qFail(e)); };
    QPointer<IpcConnection> c(conn);

    auto status = [this, root, qdir]() {
        const QueueRunner& q = m_queues[root];
        QJsonObject counts;
        int busy = 0;
        for (const queue::Item& it : queue::loadItems(qdir)) {
            const QString s = queue::stateName(it.state);
            counts[s] = counts.value(s).toInt() + 1;
            if (queue::holdsSlot(it.state)) ++busy;
        }
        QJsonObject o{{QStringLiteral("root"), root},
                      {QStringLiteral("running"), q.on},
                      {QStringLiteral("busy"), busy},
                      {QStringLiteral("max_running"), m_config->queueMaxRunning()},
                      {QStringLiteral("counts"), counts},
                      {QStringLiteral("has_checks"), repoHasChecks(root, m_config)},
                      // Open PR on a Stack ready card needs the GitHub CLI.
                      {QStringLiteral("gh"), !QStandardPaths::findExecutable(QStringLiteral("gh")).isEmpty()},
                      {QStringLiteral("default_worker"), m_config->queueWorker()},
                      {QStringLiteral("review"), queue::reviewModeName(queue::reviewModeOf({}, m_config->queueReview()))},
                      {QStringLiteral("reviewer"), m_config->queueReviewer().trimmed().isEmpty()
                                                       ? queue::defaultReviewer(m_config->queueWorker(), cliInstalled)
                                                       : m_config->queueReviewer().trimmed()}};
        if (!q.why.isEmpty()) o[QStringLiteral("why")] = q.why;
        if (!q.paused.isEmpty()) o[QStringLiteral("paused_why")] = q.paused;
        return o;
    };

    if (action == QLatin1String("queue_status")) return reply(qOk(status()));
    if (action == QLatin1String("queue_start")) {
        run.on = true;
        run.why.clear();
        run.paused.clear();
        queueTick(root);
        queueChanged(root);
        return reply(qOk(status()));
    }
    if (action == QLatin1String("queue_stop")) {
        // Workers already at work go on; nothing new starts.
        run.on = false;
        run.why.clear();
        run.paused.clear();
        queueChanged(root);
        return reply(qOk(status()));
    }

    if (action == QLatin1String("queue_list") || action == QLatin1String("queue_show")) {
        const QString wantState = r.value(QStringLiteral("state")).toString().trimmed().toLower();
        const QString wantStack = r.value(QStringLiteral("stack")).toString().trimmed().toLower();
        const QString id = r.value(QStringLiteral("id")).toString().trimmed().toLower();
        if (!wantState.isEmpty() && !queue::stateFromName(wantState)) return fail(QStringLiteral("Unknown state ") + wantState);
        const bool show = action == QLatin1String("queue_show");
        if (show && !queue::isItemId(id)) return fail(QStringLiteral("queue show needs an item id (q…)"));
        const int max = m_config->queueMaxRunning();
        inBackground(
            this,
            [root, qdir, wantState, wantStack, id, show, max]() -> QJsonObject {
                QStringList errors;
                const QList<queue::Item> items = queue::loadItems(qdir, &errors);
                const QString def = defaultBranch(root);
                // queue_list asks about every item's and card's branch: one
                // git run for them all. queue_show asks git as it goes.
                const std::optional<Refs> refs = show ? std::nullopt : std::optional<Refs>(loadRefs(root));
                auto exists = [&](const QString& b) { return refs ? refs->local(b) : branchExists(root, b); };
                QHash<QString, bool> mergedCache;
                auto isMerged = [&](const QString& b) {
                    if (!mergedCache.contains(b))
                        mergedCache.insert(b, exists(b) && git(root, {QStringLiteral("merge-base"),
                                                                     QStringLiteral("--is-ancestor"), b, def}).ok);
                    return mergedCache.value(b);
                };
                const queue::Pick pick = queue::pickNext(items, max, isMerged, def);
                // Every ready item's own wait (pick-next stops at the first it
                // starts), and whether it would start now, slots aside: what a
                // paused runner holds back.
                const QHash<QString, QString> held = queue::readyButWaiting(items, isMerged, def);
                auto annotate = [&](QJsonObject& o, const queue::Item& it) {
                    const QString why = pick.waiting.value(it.id, held.value(it.id));
                    if (!why.isEmpty()) o[QStringLiteral("waiting")] = why;
                    if (it.state == queue::State::Ready && !held.contains(it.id)) o[QStringLiteral("startable")] = true;
                };
                if (show) {
                    for (const queue::Item& it : items) {
                        if (it.id != id) continue;
                        QJsonObject o = itemWithGit(root, it, def, true);
                        annotate(o, it);
                        const QString report = readText(queue::reportPath(qdir, it.id));
                        if (!report.isEmpty()) o[QStringLiteral("report")] = report;
                        // The last checks, one entry each (name, state, exit_code, output_tail).
                        const QJsonDocument checks = QJsonDocument::fromJson(
                            readText(queue::reportPath(qdir, it.id).chopped(3) + QStringLiteral(".checks.json")).toUtf8());
                        if (checks.isArray()) o[QStringLiteral("checks_results")] = checks.array();
                        // Each agent review's verdict, its whole text.
                        if (const QJsonArray reviews = readReviews(qdir, it.id); !reviews.isEmpty())
                            o[QStringLiteral("reviews")] = reviews;
                        // The lead's answers to its worker, and what became of them.
                        if (const QJsonArray answers = readAnswers(qdir, it.id); !answers.isEmpty())
                            o[QStringLiteral("answers")] = answers;
                        // What the worker saved to show its work.
                        if (const QJsonArray ev = queue::evidence(qdir, it.id); !ev.isEmpty())
                            o[QStringLiteral("evidence")] = ev;
                        return {{QStringLiteral("item"), o}};
                    }
                    return {{QStringLiteral("error"), QStringLiteral("No queue item %1 in %2").arg(id, root)}};
                }
                QJsonArray out;
                // Past runs: no per-item git (behind, diff) on each refresh.
                const QSet<QString> finished = queue::finishedIds(items);
                for (const queue::Item* it : queue::panelOrder(items)) {
                    if (!wantState.isEmpty() && queue::stateName(it->state) != wantState) continue;
                    if (!wantStack.isEmpty() && it->stack != wantStack) continue;
                    QJsonObject o = itemWithGit(root, *it, def, false, &*refs, !finished.contains(it->id));
                    annotate(o, *it);
                    out << o;
                }
                QJsonObject res{{QStringLiteral("root"), root}, {QStringLiteral("default_branch"), def},
                                {QStringLiteral("items"), out}};
                // A ready stack's (or loose item's) card: what stackReadyJson
                // says, with what git and the evidence folders know.
                auto readyJson = [&](const queue::StackReady& rd) {
                    QJsonObject ro = queue::stackReadyJson(rd, items);
                    const bool exists = refs->local(rd.branch);
                    ro[QStringLiteral("exists")] = exists;
                    ro[QStringLiteral("merged")] = exists && isMerged(rd.branch);
                    ro[QStringLiteral("pushed")] = exists && refs->onOrigin(rd.branch);
                    if (const int n = exists ? behindExisting(root, rd.branch, def) : -1; n >= 0) {
                        ro[QStringLiteral("behind")] = n;
                        ro[QStringLiteral("behind_text")] = QStringLiteral("behind %1 by %2").arg(def).arg(n);
                    }
                    if (exists && !rd.base.isEmpty())
                        if (const QString d = shortDiff(root, rd.base, rd.branch); !d.isEmpty()) ro[QStringLiteral("diff")] = d;
                    QJsonArray phases;
                    int evidence = 0;
                    for (const QJsonValue& p : ro.value(QStringLiteral("phases")).toArray()) {
                        QJsonObject po = p.toObject();
                        const int n = int(queue::evidence(qdir, po.value(QStringLiteral("id")).toString()).size());
                        po[QStringLiteral("evidence")] = n;
                        evidence += n;
                        phases << po;
                    }
                    ro[QStringLiteral("phases")] = phases;
                    ro[QStringLiteral("evidence")] = evidence;
                    return ro;
                };
                // The stacks those items belong to, for their titles and order.
                QJsonArray stacks;
                QSet<QString> seen;
                for (const QJsonValue& v : out) {
                    const QString sid = v.toObject().value(QStringLiteral("stack")).toString();
                    if (sid.isEmpty() || seen.contains(sid)) continue;
                    seen.insert(sid);
                    const auto st = queue::loadStack(qdir, sid);
                    if (!st) continue;
                    QJsonObject so{{QStringLiteral("id"), st->id}, {QStringLiteral("title"), st->title},
                                   {QStringLiteral("items"), QJsonArray::fromStringList(st->items)}};
                    if (!st->prUrl.isEmpty()) so[QStringLiteral("pr_url")] = st->prUrl;
                    // Every phase accepted: the stack's review, with what git
                    // and the evidence folders know.
                    if (const queue::StackReady rd = queue::stackReady(*st, items, def); rd.ready)
                        so[QStringLiteral("ready")] = readyJson(rd);
                    stacks << so;
                }
                // Each loose item accepted and not merged: a stack of one for
                // its own Ready for PR card (loose: true; its id the item's).
                // Branches checked only for those not dismissed.
                if (wantState.isEmpty() && wantStack.isEmpty())
                    for (const queue::Item& it : items) {
                        const queue::StackReady rd = queue::looseReady(it, items, def);
                        if (!rd.ready || rd.dismissed || !refs->local(rd.branch) || isMerged(rd.branch)) continue;
                        QJsonObject ro = readyJson(rd);
                        // One item: its title, not "1 · title".
                        QJsonArray phases = ro.value(QStringLiteral("phases")).toArray();
                        if (!phases.isEmpty()) {
                            QJsonObject p0 = phases[0].toObject();
                            p0[QStringLiteral("label")] = it.title;
                            phases[0] = p0;
                            ro[QStringLiteral("phases")] = phases;
                        }
                        stacks << QJsonObject{{QStringLiteral("id"), it.id}, {QStringLiteral("title"), it.title},
                                              {QStringLiteral("items"), QJsonArray{it.id}}, {QStringLiteral("loose"), true},
                                              {QStringLiteral("ready"), ro}};
                    }
                res[QStringLiteral("stacks")] = stacks;
                // Plans agents proposed, waiting for the person's Add.
                QJsonArray proposals;
                for (const queue::Proposal& p : queue::loadProposals(qdir))
                    if (auto preview = queue::proposalPreview(p)) proposals << *preview;
                if (!proposals.isEmpty()) res[QStringLiteral("proposals")] = proposals;
                if (!errors.isEmpty()) res[QStringLiteral("errors")] = QJsonArray::fromStringList(errors);
                return res;
            },
            [this, c, root](QJsonObject res) {
                if (!c || c->closed()) return;
                if (res.contains(QStringLiteral("error"))) return c->reply(qFail(res.value(QStringLiteral("error")).toString()));
                // The worker's pane, for the panel's Go to pane; and the
                // background shells its turn ended with, while it runs.
                auto withPane = [this, root](QJsonObject o) {
                    if (const auto q = m_queues.constFind(root);
                        q != m_queues.cend() && o.value(QStringLiteral("state")).toString() == QLatin1String("running"))
                        if (const int n = q->shells.value(o.value(QStringLiteral("id")).toString()); n > 0)
                            o[QStringLiteral("shells")] = n;
                    const QString task = o.value(QStringLiteral("task")).toString();
                    if (task.isEmpty() || !m_tasks.contains(task)) return o;
                    const taskboard::Worker* w = m_tasks[task].worker(o.value(QStringLiteral("worker_id")).toString());
                    if (w && !w->paneId.isEmpty() && findSessionByPaneId(w->paneId)) o[QStringLiteral("pane")] = w->paneId;
                    return o;
                };
                // The task's latest question, when the item's reason is cut from it
                // (an older one, or a reason from elsewhere, isn't what it waits on).
                auto latestQuestion = [this](const QJsonObject& o) {
                    const QString task = o.value(QStringLiteral("task")).toString();
                    if (task.isEmpty() || !m_tasks.contains(task)) return QString();
                    const auto& log = m_tasks[task].log;
                    for (auto e = log.crbegin(); e != log.crend(); ++e) {
                        if (e->kind != QLatin1String("question")) continue;
                        // The item file keeps the reason on one line.
                        const QString full = e->text.trimmed();
                        QString reason = o.value(QStringLiteral("reason")).toString().simplified();
                        if (reason.endsWith(QChar(0x2026))) reason.chop(1);
                        return full.simplified().startsWith(reason.trimmed()) ? full : QString();
                    }
                    return QString();
                };
                if (res.contains(QStringLiteral("item"))) {
                    QJsonObject item = withPane(res.value(QStringLiteral("item")).toObject());
                    // Blocked on something in the pane (a prompt, a limit, a denial):
                    // what the pane shows now, since an answer can't pick a menu option.
                    const QString kind = item.value(QStringLiteral("blocked_kind")).toString();
                    // Blocked on the worker's question (or a denial it asked
                    // about): the whole latest question, which the reason cuts short.
                    if (kind == QLatin1String("question") || kind == QLatin1String("sandbox")) {
                        const QString question = latestQuestion(item);
                        if (!question.isEmpty()) item[QStringLiteral("question")] = question;
                    }
                    // An agent's draft of your answer (Ask an agent), asked for or in.
                    if (kind == QLatin1String("question"))
                        if (const auto cur = queue::loadItem(queue::queueDir(root), item.value(QStringLiteral("id")).toString()))
                            if (const QJsonObject d = queueDraftJson(queue::queueDir(root), *cur); !d.isEmpty())
                                item[QStringLiteral("draft")] = d;
                    if (!kind.isEmpty() && kind != QLatin1String("question")) {
                        if (const DaemonSession* s = findSessionByPaneId(item.value(QStringLiteral("pane")).toString()))
                            item[QStringLiteral("screen")] =
                                headlessvt::readVisible(s->replay.snapshot(), s->lastCols, s->lastRows, 14);
                    }
                    res[QStringLiteral("item")] = item;
                } else {
                    QJsonArray items;
                    for (const QJsonValue& v : res.value(QStringLiteral("items")).toArray()) items << withPane(v.toObject());
                    res[QStringLiteral("items")] = items;
                    if (res.contains(QStringLiteral("proposals"))) {
                        QJsonArray proposals;
                        for (const QJsonValue& v : res.value(QStringLiteral("proposals")).toArray())
                            proposals << queueProposalLive(v.toObject());
                        res[QStringLiteral("proposals")] = proposals;
                    }
                    const QueueRunner& q = m_queues[root];
                    if (!q.dropErrors.isEmpty()) {
                        QJsonArray errors = res.value(QStringLiteral("errors")).toArray();
                        for (auto it = q.dropErrors.cbegin(); it != q.dropErrors.cend(); ++it)
                            errors << QStringLiteral("%1: %2").arg(it.key(), it.value());
                        res[QStringLiteral("errors")] = errors;
                    }
                }
                c->reply(qOk(res));
            });
        return;
    }

    const bool hasChecks = repoHasChecks(root, m_config);

    if (action == QLatin1String("queue_add")) return reply(queueAdd(root, r, agent, false, adder, restricted));
    if (action == QLatin1String("queue_propose") || action.startsWith(QLatin1String("queue_proposal_")))
        return queueProposal(conn, action, r, root, agent, adder, restricted);

    // Drag to reorder: the ids in their new panel order.
    if (action == QLatin1String("queue_order")) {
        QStringList ids;
        for (const QJsonValue& v : r.value(QStringLiteral("ids")).toArray()) {
            const QString id = v.toString().trimmed().toLower();
            if (!queue::isItemId(id)) return fail(QStringLiteral("queue order takes item ids (q…)"));
            if (!ids.contains(id)) ids << id;
        }
        if (ids.isEmpty()) return fail(QStringLiteral("queue order needs the ids in their new order"));
        QList<queue::Item> items = queue::loadItems(qdir);
        for (const QString& id : ids) {
            const bool known = std::any_of(items.cbegin(), items.cend(), [&](const queue::Item& it) { return it.id == id; });
            if (!known) return fail(QStringLiteral("No queue item %1").arg(id));
        }
        const QStringList changed = queue::applyOrder(items, ids);
        QString error;
        for (const queue::Item& it : items)
            if (changed.contains(it.id) && !queue::saveItem(qdir, it, &error)) return fail(error);
        queueTick(root);
        return reply(qOk({{QStringLiteral("order"), QJsonArray::fromStringList(ids)},
                          {QStringLiteral("changed"), QJsonArray::fromStringList(changed)}}));
    }

    // "+ Add": a new spec from the template, in the folder. The watcher
    // leaves it alone until it's saved with changes, then adopts it.
    if (action == QLatin1String("queue_template")) {
        QDir().mkpath(qdir);
        const QString text = queue::newItemTemplate(QFileInfo(root).fileName());
        for (int n = 1; n < 100; ++n) {
            const QString path = QDir(qdir).filePath(queue::templateFileName(n));
            QFile f(path);
            if (!f.open(QIODevice::WriteOnly | QIODevice::NewOnly)) continue;
            f.write(text.toUtf8());
            f.close();
            return reply(qOk({{QStringLiteral("file"), path}, {QStringLiteral("root"), root}}));
        }
        return fail(QStringLiteral("Couldn't write a new item template in %1").arg(qdir));
    }

    // A Stack ready card's actions: Dismiss, Open diff (the whole stack in a
    // checkout of its branch), Open PR (you clicked it: pushes the branch,
    // creates its PR unless one is open, and answers its URL; never merges).
    if (action == QLatin1String("queue_stack_dismiss") || action == QLatin1String("queue_stack_diff") ||
        action == QLatin1String("queue_stack_pr")) {
        // A stack (s…), or a loose item (q…) as a stack of one. The default
        // branch is git's, so it's found off the event loop; the queue's
        // files are read once it's known.
        const QString sid = r.value(QStringLiteral("id")).toString().trimmed().toLower();
        inBackground(this, [root] { return defaultBranch(root); }, [this, c, root, qdir, action, sid](const QString& def) {
            // A dismiss still lands if the caller hung up; only its reply is lost.
            auto replyC = [c](const QJsonObject& o) {
                if (c && !c->closed()) c->reply(o);
            };
            auto failC = [replyC](const QString& e) { replyC(qFail(e)); };
            const QList<queue::Item> all = queue::loadItems(qdir);
            std::optional<queue::Stack> st;
            std::optional<queue::Item> loose;
            queue::StackReady rd;
            QString why;
            if (queue::isStackId(sid)) {
                st = queue::loadStack(qdir, sid, &why);
                if (!st) return failC(why.isEmpty() ? QStringLiteral("No queue stack %1").arg(sid) : why);
                rd = queue::stackReady(*st, all, def);
                if (!rd.ready) return failC(QStringLiteral("Stack %1 isn't ready: not every phase is accepted").arg(sid));
            } else if (queue::isItemId(sid)) {
                loose = queue::loadItem(qdir, sid, &why);
                if (!loose) return failC(why.isEmpty() ? QStringLiteral("No queue item %1").arg(sid) : why);
                rd = queue::looseReady(*loose, all, def);
                if (!rd.ready) return failC(QStringLiteral("%1 isn't ready for a PR: it isn't an accepted loose item").arg(sid));
                st = queue::Stack{};
                st->id = loose->id;
                st->title = loose->title;
            } else {
                return failC(QStringLiteral("%1 needs a stack id (s…) or an item id (q…)").arg(action));
            }
            if (action == QLatin1String("queue_stack_dismiss")) {
                QString error;
                if (loose) {
                    loose->prDismissed = rd.branch;
                    if (!queue::saveItem(qdir, *loose, &error)) return failC(error);
                } else {
                    st->dismissed = rd.branch;
                    if (!queue::saveStack(qdir, *st, &error)) return failC(error);
                }
                queueChanged(root);
                return replyC(qOk({{QStringLiteral("id"), sid}, {QStringLiteral("dismissed"), rd.branch}}));
            }
            const bool pr = action == QLatin1String("queue_stack_pr");
            const QString branch = rd.branch, base = rd.base;
            const QString title = queue::stackPrTitle(*st), body = queue::stackPrBody(*st, rd, all);
            inBackground(
                this,
                [root, branch, base, pr, title, body]() -> QJsonObject {
                    if (!branchExists(root, branch)) return {{QStringLiteral("error"), QStringLiteral("The branch %1 is gone").arg(branch)}};
                    if (!pr) {
                        // Its worktree if it's still there, else one made for it.
                        const auto wt = worktree::ensure(branch, root);
                        if (!wt.value) return {{QStringLiteral("error"), wt.error}};
                        return {{QStringLiteral("worktree"), *wt.value}, {QStringLiteral("base"), base},
                                {QStringLiteral("branch"), branch}};
                    }
                    if (QStandardPaths::findExecutable(QStringLiteral("gh")).isEmpty())
                        return {{QStringLiteral("error"), QStringLiteral("Open PR needs the GitHub CLI (gh)")}};
                    QJsonObject out{{QStringLiteral("branch"), branch}, {QStringLiteral("base"), base}};
                    // Pushed first, every time: the PR shows what the branch
                    // holds now (a fix accepted since the last push included).
                    // Both ends named, so push.default can't send it elsewhere.
                    const Git push = git(root, {QStringLiteral("push"), QStringLiteral("-u"), QStringLiteral("origin"),
                                                QStringLiteral("refs/heads/%1:refs/heads/%1").arg(branch)});
                    if (!push.ok) {
                        const QString why = push.err.trimmed().split(QLatin1Char('\n')).last();
                        return {{QStringLiteral("error"), QStringLiteral("Couldn't push %1: %2")
                                                              .arg(branch, why.isEmpty() ? QStringLiteral("git push failed") : why)}};
                    }
                    out[QStringLiteral("pushed")] = true;
                    // A PR already open for the branch: that one.
                    const Git view = gh(root, {QStringLiteral("pr"), QStringLiteral("view"), branch, QStringLiteral("--json"),
                                               QStringLiteral("url,state")});
                    const QJsonObject existing = QJsonDocument::fromJson(view.out.toUtf8()).object();
                    if (view.ok && existing.value(QStringLiteral("state")).toString() == QLatin1String("OPEN")) {
                        out[QStringLiteral("url")] = existing.value(QStringLiteral("url")).toString();
                        out[QStringLiteral("existing")] = true;
                        return out;
                    }
                    // Else it's created, from the stack's title and sign-offs.
                    const Git create = gh(root, {QStringLiteral("pr"), QStringLiteral("create"), QStringLiteral("--base"), base,
                                                 QStringLiteral("--head"), branch, QStringLiteral("--title"), title,
                                                 QStringLiteral("--body"), body});
                    QString url;
                    for (const QString& line : create.out.split(QLatin1Char('\n')))
                        if (line.trimmed().startsWith(QLatin1String("https://"))) url = line.trimmed();
                    if (!create.ok || url.isEmpty()) {
                        const QString why = (create.err.trimmed().isEmpty() ? create.out : create.err).trimmed();
                        return {{QStringLiteral("error"), QStringLiteral("gh couldn't create the pull request: %1")
                                                              .arg(why.isEmpty() ? QStringLiteral("no URL") : why)}};
                    }
                    out[QStringLiteral("url")] = url;
                    out[QStringLiteral("existing")] = false;
                    return out;
                },
                [this, c, root, qdir, sid, isLoose = loose.has_value(), branch](const QJsonObject& res) {
                    // The PR it opened is kept on the stack (or loose item), with
                    // the branch it pushed: the card says "PR opened" from then
                    // on, until a fix accepted later moves the branch.
                    const QString url = res.value(QStringLiteral("url")).toString();
                    if (!res.contains(QStringLiteral("error")) && !url.isEmpty()) {
                        QString error;
                        if (isLoose) {
                            if (auto it = queue::loadItem(qdir, sid)) {
                                it->prUrl = url;
                                it->prBranch = branch;
                                queue::saveItem(qdir, *it, &error);
                            }
                        } else if (auto st = queue::loadStack(qdir, sid)) {
                            st->prUrl = url;
                            st->prBranch = branch;
                            queue::saveStack(qdir, *st, &error);
                        }
                        queueChanged(root);
                    }
                    if (!c || c->closed()) return;
                    if (res.contains(QStringLiteral("error"))) return c->reply(qFail(res.value(QStringLiteral("error")).toString()));
                    c->reply(qOk(res));
                });
        });
        return;
    }

    // The rest name an item (or, for ready and drop, a stack).
    const QString id = r.value(QStringLiteral("id")).toString().trimmed().toLower();
    QList<queue::Item> targets;
    if (queue::isStackId(id) && (action == QLatin1String("queue_ready") || action == QLatin1String("queue_drop"))) {
        QString why;
        const auto st = queue::loadStack(qdir, id, &why);
        if (!st) return fail(why);
        for (const QString& iid : st->items)
            if (auto it = queue::loadItem(qdir, iid)) targets << *it;
    } else {
        QString why;
        auto it = queue::loadItem(qdir, id, &why);
        if (!it) return fail(why.isEmpty() ? QStringLiteral("No queue item %1").arg(id) : why);
        targets << *it;
    }
    QString error;

    if (action == QLatin1String("queue_ready")) {
        QJsonArray done;
        const bool single = targets.size() == 1 && !queue::isStackId(id);
        QList<queue::Item> marked;
        for (queue::Item& it : targets) {
            if (!single && it.state != queue::State::Draft) continue;
            QString why;
            if (!queue::canMarkReady(it, hasChecks, &why)) return fail(QStringLiteral("%1: %2").arg(it.id, why));
            if (const QString bad = sandboxAllowError(it); !bad.isEmpty())
                return fail(QStringLiteral("%1: %2").arg(it.id, bad));
            queue::apply(it, queue::Event::MarkReady);
            marked << it;
            done << it.id;
        }
        // Fixes just marked ready move up their stack, in front of the first
        // item that hasn't started (queue::placeFix), so they run next. All of
        // it is worked out before anything is saved, over the queue as it is,
        // with the items the runner is starting counted as started.
        QList<queue::Item> all = queue::loadItems(qdir);
        for (queue::Item& x : all)
            for (const queue::Item& m : marked)
                if (m.id == x.id) x = m;
        const QSet<QString> starting = m_queues.contains(root) ? m_queues.value(root).starting : QSet<QString>();
        QHash<QString, queue::State> held;
        for (queue::Item& x : all)
            if (starting.contains(x.id)) {
                held.insert(x.id, x.state);
                x.state = queue::State::Running;
            }
        QHash<QString, queue::Stack> stacks;
        QStringList rewired, fixes;
        QJsonArray moved;
        for (const queue::Item& m : marked) {
            if (m.fixOf.isEmpty() || m.stack.isEmpty()) continue;
            if (!stacks.contains(m.stack)) {
                const auto st = queue::loadStack(qdir, m.stack);
                if (!st) continue;
                stacks.insert(m.stack, *st);
            }
            const queue::FixPlace place = queue::placeFix(stacks[m.stack], all, m.id);
            if (place.before.isEmpty()) continue;
            fixes << m.id;
            for (const QString& c : place.changed)
                if (c != m.id && !rewired.contains(c)) rewired << c;
            moved << QJsonObject{{QStringLiteral("id"), m.id}, {QStringLiteral("fix_of"), m.fixOf},
                                 {QStringLiteral("before"), place.before}};
        }
        for (queue::Item& x : all)
            if (held.contains(x.id)) x.state = held.value(x.id);
        // Saved so the runner, reading the files meanwhile, never sees an item
        // free to start early: first the items now waiting on a fix (blocked
        // while the fix on disk is still a draft), then the fixes, then the rest.
        QStringList order;
        for (const QString& c : rewired)
            if (!fixes.contains(c)) order << c;
        order << fixes;
        for (const queue::Item& m : marked)
            if (!order.contains(m.id)) order << m.id;
        for (const QString& sid : order)
            for (const queue::Item& x : all)
                if (x.id == sid && !queue::saveItem(qdir, x, &error)) return fail(error);
        for (const queue::Stack& st : stacks)
            if (!queue::saveStack(qdir, st, &error)) return fail(error);
        // Yours: what it runs with, as you see it now.
        for (const queue::Item& m : marked) queueTrust(root, m);
        queueTick(root);
        QJsonObject res{{QStringLiteral("ready"), done}};
        if (!moved.isEmpty()) res[QStringLiteral("moved")] = moved;
        return reply(qOk(res));
    }

    queue::Item& it = targets.first();
    const queue::Item before = it;

    // While the agent reviews, the item isn't yours yet: acting would race its
    // verdict (it lands on an accepted item, or its send back and fix items
    // apply to work you approved). Stop the reviewer first (queue_decide).
    auto underReview = [&]() -> QString {
        if (!queue::reviewing(it)) return {};
        return QStringLiteral("The agent is still reviewing %1: wait for its verdict, or stop the reviewer first "
                              "(Decide without the reviewer, or cortland-ctl queue decide %1)")
            .arg(it.id);
    };

    if (action == QLatin1String("queue_decide")) {
        if (!queue::reviewing(it))
            return fail(it.state == queue::State::Review
                            ? QStringLiteral("%1 isn't under agent review: it's yours already").arg(it.id)
                            : QStringLiteral("%1 isn't in review (it's %2)").arg(it.id, queue::stateName(it.state)));
        const QString model = it.reviewModel;
        // Its round: a reviewer still starting hasn't counted one yet.
        const int round = queue::reviewerStarted(it) ? qMax(1, it.reviewRound) : it.reviewRound + 1;
        queueStopReview(root, it, QStringLiteral("you decide without the reviewer"));
        if (!queue::saveItem(qdir, it, &error)) return fail(error);
        // In its history, so the drawer says why there's no verdict.
        QJsonArray reviews = readReviews(qdir, it.id);
        QJsonObject entry{{QStringLiteral("round"), round},
                          {QStringLiteral("verdict"), QString()},
                          {QStringLiteral("label"), QStringLiteral("stopped")},
                          {QStringLiteral("text"), QStringLiteral("You decided without the reviewer: it was stopped before its verdict.")},
                          {QStringLiteral("by"), QStringLiteral("you")},
                          {QStringLiteral("action"), QStringLiteral("stopped")},
                          {QStringLiteral("at"), now()}};
        if (!model.isEmpty()) entry[QStringLiteral("review_model")] = model;
        reviews << entry;
        writeText(reviewsPath(qdir, it.id), QString::fromUtf8(QJsonDocument(reviews).toJson(QJsonDocument::Indented)));
        if (m_tasks.contains(it.task)) saveTask(m_tasks[it.task]);
        queueChanged(root);
        return reply(qOk({{QStringLiteral("id"), it.id}, {QStringLiteral("state"), queue::stateName(it.state)}}));
    }

    if (action == QLatin1String("queue_accept")) {
        if (const QString e = underReview(); !e.isEmpty()) return fail(e);
        if (const QString e = queueAcceptItem(root, it, QStringLiteral("you"), {}); !e.isEmpty()) return fail(e);
        return reply(qOk({{QStringLiteral("id"), it.id}, {QStringLiteral("state"), queue::stateName(it.state)},
                          {QStringLiteral("branch"), it.branch}}));
    }

    if (action == QLatin1String("queue_send_back")) {
        const QString text = r.value(QStringLiteral("text")).toString().trimmed();
        if (text.isEmpty()) return fail(QStringLiteral("send-back needs your feedback"));
        // What send back needs (a worker to send it to), checked first.
        if (const QString e = queueSendBackError(it); !e.isEmpty()) return fail(e);
        if (const QString e = underReview(); !e.isEmpty()) return fail(e);
        if (const QString e = queueSendBackItem(root, it, QStringLiteral("you"), text); !e.isEmpty()) return fail(e);
        return reply(qOk({{QStringLiteral("id"), it.id}, {QStringLiteral("state"), queue::stateName(it.state)}}));
    }

    if (action == QLatin1String("queue_retry") || action == QLatin1String("queue_allow")) {
        // After a sandbox denial: allow a path for this item, or re-run it
        // unsandboxed. Either way a fresh run, since a running sandbox's
        // mounts can't change.
        if (action == QLatin1String("queue_allow")) {
            const QString path = QDir::cleanPath(r.value(QStringLiteral("path")).toString().trimmed());
            if (!path.startsWith(QLatin1Char('/')) || !QFileInfo::exists(path))
                return fail(QStringLiteral("queue allow needs an existing absolute path"));
            // As written, and where it leads (a link to / or the home is the same
            // as naming it), as sandboxAllowError checks it at start.
            const QString canonical = QFileInfo(path).canonicalFilePath();
            if (!Sandbox::mountsWorkspace(path) || (!canonical.isEmpty() && !Sandbox::mountsWorkspace(canonical)))
                return fail(QStringLiteral("%1 would hand the sandbox your whole home: allow a folder inside it, or "
                                           "re-run the item unsandboxed")
                                .arg(path));
            if (!it.sandboxAllow.contains(path)) it.sandboxAllow << path;
        }
        if (r.value(QStringLiteral("unsandboxed")).toBool()) it.sandbox = false;
        if (!queue::apply(it, queue::Event::Retry, &error)) return fail(error);
        if (!queue::saveItem(qdir, it, &error)) return fail(error);
        queueTrust(root, it);
        // The new run gets reviews of its own (the old ones stay in its task file).
        QFile::remove(reviewsPath(qdir, it.id));
        QFile::remove(reviewStatePath(qdir, it.id));
        QFile::remove(answersPath(qdir, it.id));
        queueEndRun(root, before, true, false);
        queueMarkStale(root, it.id);
        queueTick(root);
        QJsonObject out{{QStringLiteral("id"), it.id}, {QStringLiteral("state"), queue::stateName(it.state)}};
        if (!it.sandbox) out[QStringLiteral("sandbox")] = false;
        if (!it.sandboxAllow.isEmpty()) out[QStringLiteral("sandbox_allow")] = QJsonArray::fromStringList(it.sandboxAllow);
        return reply(qOk(out));
    }

    if (action == QLatin1String("queue_ask_agent")) return queueAskAgent(conn, root, it);

    if (action == QLatin1String("queue_overrule")) {
        // Your correction of the lead's answer, to the worker.
        const QString text = r.value(QStringLiteral("text")).toString().trimmed();
        if (text.isEmpty()) return fail(QStringLiteral("overrule needs your correction"));
        if (text.size() > 20000) return fail(QStringLiteral("Keep the correction under 20000 characters"));
        // Only while the worker works on (or waits again on) the answer: once
        // it's reported, its report would be lost; Send back carries a correction then.
        if (it.state == queue::State::Review)
            return fail(QStringLiteral("%1 is in review: send it back with your correction instead").arg(it.id));
        if (it.state != queue::State::Running && it.state != queue::State::Blocked)
            return fail(QStringLiteral("%1 is %2: overrule is for a running or blocked item")
                            .arg(it.id, queue::stateName(it.state)));
        QJsonObject answered;
        for (const QJsonValue& v : readAnswers(qdir, it.id))
            if (v.toObject().value(QStringLiteral("kind")).toString() == QLatin1String("answer") &&
                v.toObject().value(QStringLiteral("by")).toString() != QLatin1String("you"))
                answered = v.toObject();
        if (answered.isEmpty()) return fail(QStringLiteral("%1's lead hasn't answered anything to overrule").arg(it.id));
        const QString pane = queueWorkerPane(it);
        if (pane.isEmpty())
            return fail(QStringLiteral("%1's worker isn't running: retry it, or send it back with your correction").arg(it.id));
        taskboard::Task& t = m_tasks[it.task];
        const taskboard::Worker* w = t.worker(it.workerId);
        deliverMail(pane, agentmail::wrap(QStringLiteral("the person"), queue::overruleText(text),
                                          {{QStringLiteral("task"), t.id}, {QStringLiteral("kind"), QStringLiteral("correction")}}));
        logToTask(t, QStringLiteral("you"), w ? taskboard::label(*w) : QStringLiteral("worker"), QStringLiteral("overrule"),
                  queue::overruleText(text));
        appendAnswer(qdir, it.id,
                     {{QStringLiteral("by"), QStringLiteral("you")},
                      {QStringLiteral("kind"), QStringLiteral("overrule")},
                      {QStringLiteral("text"), text},
                      {QStringLiteral("overrules"), answered.value(QStringLiteral("text")).toString()}});
        queueMessaged(pane);  // blocked again on the same question: this answers it
        queueChanged(root);
        return reply(qOk({{QStringLiteral("id"), it.id}, {QStringLiteral("sent"), true}}));
    }

    if (action == QLatin1String("queue_drop")) {
        const bool removeWorktree = r.value(QStringLiteral("remove_worktree")).toBool();
        QJsonArray dropped;
        const bool single = targets.size() == 1 && !queue::isStackId(id);
        // Dropping a stack's last open phase can leave it ready.
        QHash<QString, QueueStackSnap> readyBefore;
        for (const queue::Item& x : targets)
            if (!x.stack.isEmpty() && !readyBefore.contains(x.stack))
                readyBefore.insert(x.stack, queueStackSnap(root, x.stack));
        for (queue::Item& x : targets) {
            if (!single && (x.state == queue::State::Done || x.state == queue::State::Dropped)) continue;
            const queue::Item was = x;
            if (!queue::apply(x, queue::Event::Drop, &error)) return fail(QStringLiteral("%1: %2").arg(x.id, error));
            x.finished = now();
            if (!queue::saveItem(qdir, x, &error)) return fail(error);
            queueEndRun(root, was, removeWorktree, true);
            queueMarkStale(root, x.id);
            dropped << x.id;
        }
        for (auto s = readyBefore.cbegin(); s != readyBefore.cend(); ++s) queueStackReadyCheck(root, s.key(), s.value());
        queueTick(root);
        return reply(qOk({{QStringLiteral("dropped"), dropped}}));
    }

    fail(QStringLiteral("Unknown command: %1").arg(action));
}

QJsonObject DaemonServer::queueAdd(const QString& root, const QJsonObject& r, bool agent, bool dropped,
                                   const QString& adder, bool restricted, const QueueAddAs& as) {
    const QString qdir = queue::queueDir(root);
    auto taken = [qdir](const QString& id) {
        return QFileInfo::exists(queue::itemPath(qdir, id)) || QFileInfo::exists(queue::stackPath(qdir, id));
    };
    const bool hasChecks = repoHasChecks(root, m_config);

    const QString text = r.value(QStringLiteral("text")).toString();
    if (text.trimmed().isEmpty() || text.size() > 200000) return qFail(QStringLiteral("queue add needs a spec"));
    // A proposal's Add is the person's: ready when their choice says so.
    const bool wantReady = r.value(QStringLiteral("ready")).toBool() && (!agent || as.person);
    QStringList after;
    for (const QJsonValue& v : r.value(QStringLiteral("after")).toArray()) after << v.toString().trimmed().toLower();
    for (const QString& a : after)
        if (!queue::isItemId(a) || !QFileInfo::exists(queue::itemPath(qdir, a)))
            return qFail(QStringLiteral("No queue item %1 to come after").arg(a));
    const QString afterMode = r.value(QStringLiteral("after_mode")).toString();
    if (!afterMode.isEmpty() && afterMode != QLatin1String("accept") && afterMode != QLatin1String("checks"))
        return qFail(QStringLiteral("--after-mode is accept or checks"));
    // From an agent's pane, nothing may widen what runs (queue::limitAgentItem):
    // what was dropped goes in the reply's note.
    QStringList limited;
    // Overrides from the command line, on top of the file's own fields.
    auto override = [&](queue::Item& it, int index) {
        const bool first = index == 0;
        if (r.contains(QStringLiteral("worker")) && !agent) it.worker = r.value(QStringLiteral("worker")).toString();
        if (agent) {
            const QStringList dropped =
                queue::limitAgentItem(it) + (r.contains(QStringLiteral("worker")) ? QStringList{QStringLiteral("--worker")}
                                                                                    : QStringList{});
            for (const QString& k : dropped)
                if (!limited.contains(k)) limited << k;
        }
        if (!afterMode.isEmpty())
            it.afterMode = afterMode == QLatin1String("checks") ? queue::AfterMode::Checks : queue::AfterMode::Accept;
        // The person's choices from a proposal's preview, on what the agent may set.
        if (as.person) as.person(it, index);
        if (first)
            for (const QString& a : after)
                if (!it.after.contains(a)) it.after << a;
        // Only drafts and ready come in from a file; the rest is Cortland's.
        // A dropped file is always a draft, whatever it says: it may have
        // come with a clone or pull, so marking it ready is yours.
        if (agent || dropped || (it.state != queue::State::Draft && it.state != queue::State::Ready))
            it.state = queue::State::Draft;
    };
    // Added ready by you (your queue add, or your Add on a proposal's
    // preview): what it runs with is yours.
    const bool yours = !dropped && (!agent || as.person);
    auto makeReady = [&](queue::Item& it) -> QString {
        if (!wantReady || it.state == queue::State::Ready) return {};
        QString why;
        if (!queue::canMarkReady(it, hasChecks, &why)) return why;
        if (const QString bad = sandboxAllowError(it); !bad.isEmpty()) return bad;
        queue::apply(it, queue::Event::MarkReady);
        return {};
    };
    // The lead (docs/queue.md, "The lead"): the file's lead: (a pane id or
    // name; "none" for no lead), else the agent's pane it came from.
    auto resolveLead = [&](QString& lead) -> QString {
        const QString want = lead.trimmed();
        if (want.isEmpty()) {
            lead = adder;
            return {};
        }
        if (want.compare(QLatin1String(queue::kNoLead), Qt::CaseInsensitive) == 0) {
            lead = QLatin1String(queue::kNoLead);
            return {};
        }
        QString err;
        QString id = panenames::resolve(want, paneDirectory(nullptr, nullptr), &err);
        // A pane id stays the lead even when its pane has closed: its
        // questions then come to you.
        if (id.isEmpty() && !QUuid::fromString(want).isNull()) id = want.toLower();
        if (id.isEmpty()) return QStringLiteral("lead: %1: %2").arg(want, err);
        if (restricted && id != adder)
            return QStringLiteral("lead: from a sandboxed pane, a stack's lead is that pane or none");
        lead = id;
        return {};
    };
    const QDateTime stamp = QDateTime::currentDateTimeUtc();
    auto created = [&](int i) {
        return stamp.addMSecs(i).toString(QStringLiteral("yyyy-MM-dd'T'HH:mm:ss.zzz'Z'"));
    };
    auto notes = [&](QJsonObject& out, const QString& draftNote) {
        QStringList parts;
        if (as.person) return;  // the person chose those fields in the preview
        if (agent && r.value(QStringLiteral("ready")).toBool()) parts << draftNote;
        if (!limited.isEmpty())
            parts << QStringLiteral("From an agent's pane these are the person's to set, so they were left out: %1 "
                                    "(it runs sandboxed, with [queue]'s worker and reviewer)")
                         .arg(limited.join(QStringLiteral(", ")));
        if (!parts.isEmpty()) out[QStringLiteral("note")] = parts.join(QStringLiteral(". "));
    };

    if (queue::isStackPlan(text)) {
        if (r.contains(QStringLiteral("fix_of"))) return qFail(QStringLiteral("--fix-of adds one item, not a stack"));
        QString why;
        auto plan = queue::parseStackPlan(text, taken, {}, &why);
        if (!plan) return qFail(why);
        if (const QString e = resolveLead(plan->stack.lead); !e.isEmpty()) return qFail(e);
        queueRecordLeadConversation(plan->stack.lead, plan->stack.leadConversation, plan->stack.leadWorkspace);
        for (int i = 0; i < plan->items.size(); ++i) {
            queue::Item& it = plan->items[i];
            it.lead = plan->stack.lead;
            it.leadConversation = plan->stack.leadConversation;
            it.leadWorkspace = plan->stack.leadWorkspace;
            override(it, i);
            it.created = created(i);
            if (const QString e = makeReady(it); !e.isEmpty()) return qFail(QStringLiteral("%1: %2").arg(it.title, e));
        }
        if (as.dryRun) return qOk({{QStringLiteral("title"), plan->stack.title}, {QStringLiteral("phases"), int(plan->items.size())}});
        QString error;
        if (!queue::createStack(qdir, plan->stack, &error)) return qFail(error);
        QJsonArray ids;
        for (const queue::Item& it : plan->items) {
            if (!queue::createItem(qdir, it, &error)) return qFail(error);
            if (yours && it.state == queue::State::Ready) queueTrust(root, it);
            ids << it.id;
        }
        QJsonObject out{{QStringLiteral("stack"), plan->stack.id}, {QStringLiteral("items"), ids},
                        {QStringLiteral("state"), queue::stateName(plan->items.first().state)},
                        {QStringLiteral("dir"), qdir}};
        if (const QString lead = plan->stack.lead; !lead.isEmpty() && lead != QLatin1String(queue::kNoLead))
            out[QStringLiteral("lead")] = lead;
        notes(out, QStringLiteral("Added as drafts: items from an agent's pane always are"));
        queueTick(root);
        return qOk(out);
    }

    queue::Item it;
    if (text.startsWith(QLatin1String("---"))) {
        QString why;
        auto parsed = queue::parseItem(text, QString(), &why);
        if (!parsed) return qFail(why);
        it = *parsed;
    } else {
        it.body = text.trimmed() + QLatin1Char('\n');
    }
    it.id = queue::newItemId(taken);
    if (it.id.isEmpty()) return qFail(QStringLiteral("Couldn't choose an item id"));
    if (r.contains(QStringLiteral("title"))) it.title = r.value(QStringLiteral("title")).toString().simplified();
    if (it.title.isEmpty()) it.title = queue::titleFromSpec(it.body);
    if (it.title.isEmpty()) return qFail(QStringLiteral("queue add needs a spec"));
    if (r.contains(QStringLiteral("done_when"))) it.doneWhen = r.value(QStringLiteral("done_when")).toString().trimmed();
    if (it.doneWhen.isEmpty()) it.doneWhen = QStringLiteral("verify");
    override(it, 0);
    it.created = created(0);

    std::optional<queue::Item> owner;
    std::optional<queue::Stack> stack;
    const QString fixOf = r.value(QStringLiteral("fix_of")).toString().trimmed().toLower();
    if (!fixOf.isEmpty()) {
        QString why;
        owner = queue::loadItem(qdir, fixOf, &why);
        if (!owner) return qFail(why);
        if (!owner->stack.isEmpty()) {
            stack = queue::loadStack(qdir, owner->stack, &why);
            if (!stack) return qFail(why);
        }
        queue::addFix(*owner, it, stack ? &*stack : nullptr);
        if (!r.contains(QStringLiteral("title"))) it.title = QStringLiteral("Fix: %1").arg(owner->title);
    }
    // A fix item is its owner's lead's, whoever adds it (its worker, its reviewer).
    if (owner && it.lead.trimmed().isEmpty()) {
        it.lead = owner->lead;
        it.leadConversation = owner->leadConversation;
        it.leadWorkspace = owner->leadWorkspace;
    } else if (const QString e = resolveLead(it.lead); !e.isEmpty()) {
        return qFail(e);
    } else {
        queueRecordLeadConversation(it.lead, it.leadConversation, it.leadWorkspace);
    }
    if (const QString e = makeReady(it); !e.isEmpty()) return qFail(e);
    if (as.dryRun) return qOk({{QStringLiteral("title"), it.title}, {QStringLiteral("phases"), 1}});
    QString error;
    if (!queue::createItem(qdir, it, &error)) return qFail(error);
    if (yours && it.state == queue::State::Ready) queueTrust(root, it);
    if (owner && !queue::saveItem(qdir, *owner, &error)) return qFail(error);
    if (stack && !queue::saveStack(qdir, *stack, &error)) return qFail(error);
    QJsonObject out{{QStringLiteral("id"), it.id}, {QStringLiteral("state"), queue::stateName(it.state)},
                    {QStringLiteral("file"), queue::itemPath(qdir, it.id)}};
    if (!queue::leadOf(it).isEmpty()) out[QStringLiteral("lead")] = queue::leadOf(it);
    if (!it.stack.isEmpty()) out[QStringLiteral("stack")] = it.stack;
    if (!it.after.isEmpty()) out[QStringLiteral("after")] = QJsonArray::fromStringList(it.after);
    notes(out, QStringLiteral("Added as a draft: items from an agent's pane always are"));
    queueTick(root);
    return qOk(out);
}

// --- Proposed plans (docs/queue.md, "Proposed plans") ------------------------------

QJsonObject DaemonServer::queueProposalLive(QJsonObject o) const {
    const QString pane = o.value(QStringLiteral("pane")).toString();
    const DaemonSession* s = pane.isEmpty() ? nullptr : findSessionByPaneId(pane);
    const bool open = s && !s->exited;
    o[QStringLiteral("pane_open")] = open;
    if (open) o[QStringLiteral("pane_label")] = senderLabel(pane);
    // What the preview's pickers start from: [queue]'s, and what's installed.
    const QString worker = m_config->queueWorker();
    o[QStringLiteral("default_worker")] = worker;
    o[QStringLiteral("default_reviewer")] = m_config->queueReviewer().trimmed().isEmpty()
                                                ? queue::defaultReviewer(worker, cliInstalled)
                                                : m_config->queueReviewer().trimmed();
    o[QStringLiteral("default_review")] = queue::reviewModeName(queue::reviewModeOf({}, m_config->queueReview()));
    o[QStringLiteral("hands_off")] = queue::defaultHandsOff(m_config->queueReview());
    o[QStringLiteral("modes")] = queue::handsOffJson();
    const QStringList choices = queue::agentChoices(cliInstalled);
    o[QStringLiteral("choices")] = QJsonArray::fromStringList(choices);
    // Who reviews each worker when the reviewer is left to [queue].
    QStringList workers = choices;
    workers << worker;
    for (const QJsonValue& ph : o.value(QStringLiteral("phases")).toArray())
        workers << ph.toObject().value(QStringLiteral("suggested")).toObject().value(QStringLiteral("worker")).toString();
    QJsonObject autoReviewer;
    for (const QString& w : workers)
        if (!w.trimmed().isEmpty())
            autoReviewer[w.trimmed()] = m_config->queueReviewer().trimmed().isEmpty() ? queue::defaultReviewer(w, cliInstalled)
                                                                                     : m_config->queueReviewer().trimmed();
    o[QStringLiteral("auto_reviewer")] = autoReviewer;
    return o;
}

void DaemonServer::queueProposal(IpcConnection* conn, const QString& action, const QJsonObject& r, const QString& root,
                                 bool agent, const QString& adder, bool restricted) {
    const QString qdir = queue::queueDir(root);
    auto reply = [conn](const QJsonObject& o) { conn->reply(o); };
    auto fail = [conn](const QString& e) { conn->reply(qFail(e)); };

    if (action == QLatin1String("queue_propose")) {
        for (const char* k : {"fix_of", "after", "worker", "ready", "title", "done_when", "after_mode"})
            if (r.contains(QLatin1String(k)))
                return fail(QStringLiteral("queue propose takes the plan only (--file plan.md or -): its fields go "
                                           "in its front matter"));
        const QString text = r.value(QStringLiteral("text")).toString();
        // Validated as queue add would take it from this pane; nothing is created.
        const QJsonObject check = queueAdd(root, {{QStringLiteral("text"), text}}, agent, false, adder, restricted,
                                           QueueAddAs{true, {}});
        if (!check.value(QStringLiteral("ok")).toBool()) return reply(check);
        queue::Proposal p;
        p.id = queue::newProposalId([&](const QString& id) { return QFileInfo::exists(queue::proposalPath(qdir, id)); });
        if (p.id.isEmpty()) return fail(QStringLiteral("Couldn't choose a proposal id"));
        p.pane = adder;
        p.restricted = restricted;
        p.text = text;
        p.created = now(true);
        QString error;
        if (!queue::saveProposal(qdir, p, &error)) return fail(error);
        // One pending plan per pane: this one replaces what it proposed before.
        QJsonArray replaced;
        if (!p.pane.isEmpty())
            for (const queue::Proposal& old : queue::loadProposals(qdir))
                if (old.id != p.id && old.pane == p.pane && queue::removeProposal(qdir, old.id)) replaced << old.id;
        queueChanged(root);
        const QJsonObject res = check.value(QStringLiteral("result")).toObject();
        QJsonObject out{{QStringLiteral("proposal"), p.id},
                        {QStringLiteral("title"), res.value(QStringLiteral("title"))},
                        {QStringLiteral("phases"), res.value(QStringLiteral("phases"))},
                        {QStringLiteral("file"), queue::proposalPath(qdir, p.id)},
                        {QStringLiteral("note"),
                         QStringLiteral("Proposed: the person previews it in the queue panel, chooses the workers, "
                                        "reviewers and how hands-off, and adds it. Nothing is added until they do. "
                                        "If they want changes, it comes to this pane; propose again to replace it")}};
        if (!replaced.isEmpty()) out[QStringLiteral("replaced")] = replaced;
        return reply(qOk(out));
    }

    // The rest is the person's, from the panel (agentMay refuses agents).
    if (agent) return fail(QStringLiteral("Not from an agent's pane: adding a proposed plan is the person's"));
    const QString id = r.value(QStringLiteral("id")).toString().trimmed().toLower();
    QString why;
    const std::optional<queue::Proposal> p = queue::loadProposal(qdir, id, &why);
    if (!p) return fail(why);
    const DaemonSession* s = p->pane.isEmpty() ? nullptr : findSessionByPaneId(p->pane);
    const bool live = s && !s->exited;
    auto tellPane = [&](const QString& kind, const QString& text) {
        if (!live) return;
        deliverMail(p->pane, agentmail::wrap(QStringLiteral("the person"), text,
                                             {{QStringLiteral("proposal"), p->id}, {QStringLiteral("kind"), kind}}));
    };

    if (action == QLatin1String("queue_proposal_discard")) {
        if (!queue::removeProposal(qdir, p->id)) return fail(QStringLiteral("Couldn't remove proposed plan %1").arg(p->id));
        queueChanged(root);
        return reply(qOk({{QStringLiteral("proposal"), p->id}, {QStringLiteral("discarded"), true}}));
    }

    if (action == QLatin1String("queue_proposal_change")) {
        if (!live)
            return fail(QStringLiteral("The pane that proposed %1 is closed: Add it as it is, or Discard it").arg(p->id));
        const QString text = r.value(QStringLiteral("text")).toString().trimmed();
        tellPane(QStringLiteral("proposal_change"),
                 QStringLiteral("The person wants changes%1\n\n(To your proposed plan %2. Propose the revised plan with "
                                "cortland-ctl queue propose; it replaces this one.)")
                     .arg(text.isEmpty() ? QStringLiteral(".") : QStringLiteral(": ") + text, p->id));
        return reply(qOk({{QStringLiteral("proposal"), p->id}, {QStringLiteral("sent"), true},
                          {QStringLiteral("pane"), p->pane}}));
    }

    if (action != QLatin1String("queue_proposal_add")) return fail(QStringLiteral("Unknown command: %1").arg(action));

    // The person's choices. A hands-off mode sets review, after_mode and
    // whether every phase is marked ready; review and after_mode given on
    // their own win over it.
    std::optional<queue::HandsOff> mode;
    if (const QString m = r.value(QStringLiteral("mode")).toString(); !m.isEmpty()) {
        mode = queue::handsOffMode(m);
        if (!mode) return fail(QStringLiteral("mode is check, signoff or overnight"));
    }
    std::optional<queue::ReviewMode> review = mode ? std::optional(mode->review) : std::nullopt;
    if (r.contains(QStringLiteral("review"))) {
        review = queue::reviewModeFromName(r.value(QStringLiteral("review")).toString());
        if (!review) return fail(QStringLiteral("review is suggest, send_back, accept or off"));
    }
    std::optional<queue::AfterMode> afterMode = mode ? std::optional(mode->afterMode) : std::nullopt;
    if (r.contains(QStringLiteral("after_mode"))) {
        const QString a = r.value(QStringLiteral("after_mode")).toString();
        if (a != QLatin1String("accept") && a != QLatin1String("checks")) return fail(QStringLiteral("after_mode is accept or checks"));
        afterMode = a == QLatin1String("checks") ? queue::AfterMode::Checks : queue::AfterMode::Accept;
    }
    const bool sandbox = r.value(QStringLiteral("sandbox")).toBool(true);
    const bool ready = mode ? mode->ready : r.value(QStringLiteral("ready")).toBool();
    // Worker and reviewer per phase: phases[i]'s, else the request's, else
    // what the agent suggested when it's one of Cortland's choices (what the
    // preview preselects); "" is [queue]'s. A suggestion that isn't listed
    // is never taken unasked: the person didn't see it in full.
    const auto preview = queue::proposalPreview(*p, &why);
    if (!preview) return fail(why);
    const QJsonArray phases = preview->value(QStringLiteral("phases")).toArray();
    const QJsonArray chosen = r.value(QStringLiteral("phases")).toArray();
    // Listed, as the preview's listed() has it: [queue]'s default worker or
    // reviewer, an installed choice, or who reviews a worker by default.
    const QJsonObject offered = queueProposalLive(*preview);
    QSet<QString> listed{offered.value(QStringLiteral("default_worker")).toString().trimmed(),
                         offered.value(QStringLiteral("default_reviewer")).toString().trimmed()};
    for (const QJsonValue& c : offered.value(QStringLiteral("choices")).toArray()) listed << c.toString().trimmed();
    for (const QJsonValue& c : offered.value(QStringLiteral("auto_reviewer")).toObject()) listed << c.toString().trimmed();
    listed.remove(QString());
    QStringList notTaken;
    auto pick = [&](int i, const QString& key) {
        const QJsonObject c = chosen.at(i).toObject();
        if (c.contains(key)) return c.value(key).toString().trimmed();
        if (r.contains(key)) return r.value(key).toString().trimmed();
        const QString s = phases.at(i).toObject().value(QStringLiteral("suggested")).toObject().value(key).toString().trimmed();
        if (s.isEmpty() || listed.contains(s)) return s;
        notTaken << QStringLiteral("phase %1's %2 %3").arg(i + 1).arg(key, s);
        return QString();
    };
    auto person = [&](queue::Item& it, int i) {
        it.worker = pick(i, QStringLiteral("worker"));
        it.reviewBy = pick(i, QStringLiteral("review_by"));
        if (review) it.review = queue::reviewModeName(*review);
        if (afterMode) it.afterMode = *afterMode;
        it.sandbox = sandbox;
    };
    // The proposing pane leads it, while it's open; else nobody does.
    QJsonObject res = queueAdd(root, {{QStringLiteral("text"), p->text}, {QStringLiteral("ready"), ready}}, true, false,
                               live ? p->pane : QString(), live && p->restricted, QueueAddAs{false, person});
    if (!res.value(QStringLiteral("ok")).toBool()) return reply(res);
    queue::removeProposal(qdir, p->id);
    QJsonObject out = res.value(QStringLiteral("result")).toObject();
    out[QStringLiteral("proposal")] = p->id;
    if (mode) out[QStringLiteral("mode")] = mode->key;
    if (!notTaken.isEmpty())
        out[QStringLiteral("note")] =
            QStringLiteral("Not one of Cortland's choices, so [queue]'s was used instead of the agent's suggestion: %1. "
                           "To run it anyway, name it with --worker or --review-by")
                .arg(notTaken.join(QStringLiteral("; ")));
    res[QStringLiteral("result")] = out;
    const QJsonArray ids = out.contains(QStringLiteral("items")) ? out.value(QStringLiteral("items")).toArray()
                                                                  : QJsonArray{out.value(QStringLiteral("id"))};
    QStringList idList;
    for (const QJsonValue& v : ids) idList << v.toString();
    tellPane(QStringLiteral("proposal_added"),
             QStringLiteral("The person added your proposed plan %1 to the queue: %2%3.%4")
                 .arg(p->id, out.contains(QStringLiteral("stack")) ? out.value(QStringLiteral("stack")).toString() + QStringLiteral(" (")
                                                                   : QString(),
                      idList.join(QStringLiteral(", ")) + (out.contains(QStringLiteral("stack")) ? QStringLiteral(")") : QString()),
                      out.value(QStringLiteral("lead")).toString() == p->pane
                          ? QStringLiteral(" You lead it: its workers' questions come to this pane first.")
                          : QString()));
    queueChanged(root);
    reply(res);
}

// --- The folder watcher -------------------------------------------------------------

void DaemonServer::queueWatch(const QString& root) {
    if (!m_queueWatcher) {
        m_queueWatcher = new QFileSystemWatcher(this);
        auto changed = [this](const QString& path) {
            // The item file or the folder: either way, its repository's queue.
            for (auto it = m_queues.begin(); it != m_queues.end(); ++it) {
                const QString qdir = queue::queueDir(it.key());
                if (path != qdir && !path.startsWith(qdir + QLatin1Char('/'))) continue;
                if (it->folderDebounce) it->folderDebounce->start();
                return;
            }
        };
        connect(m_queueWatcher, &QFileSystemWatcher::directoryChanged, this, changed);
        connect(m_queueWatcher, &QFileSystemWatcher::fileChanged, this, changed);
    }
    QueueRunner& run = m_queues[root];
    run.root = root;
    // Timeouts of items that run (again, after a restart).
    if (!m_queueClock) {
        m_queueClock = new QTimer(this);
        m_queueClock->setInterval(5000);
        connect(m_queueClock, &QTimer::timeout, this, [this] { queueCheckLimits(); });
    }
    if (!m_queueClock->isActive()) m_queueClock->start();
    if (!run.folderDebounce) {
        run.folderDebounce = new QTimer(this);
        run.folderDebounce->setSingleShot(true);
        run.folderDebounce->setInterval(250);
        connect(run.folderDebounce, &QTimer::timeout, this, [this, root] { queueFolderChanged(root); });
    }
    const QString qdir = queue::queueDir(root);
    // The folder is the queue's own: made here so files dropped in later are seen.
    if (!QFileInfo(qdir).isDir()) QDir().mkpath(qdir);
    QStringList want{qdir};
    for (const QFileInfo& f : QDir(qdir).entryInfoList({QStringLiteral("*.md")}, QDir::Files))
        want << f.absoluteFilePath();
    const QStringList have = m_queueWatcher->files() + m_queueWatcher->directories();
    QStringList add;
    for (const QString& p : want)
        if (!have.contains(p)) add << p;
    if (!add.isEmpty()) m_queueWatcher->addPaths(add);
    if (!run.reviewsRecovered) {
        run.reviewsRecovered = true;
        QTimer::singleShot(0, this, [this, root] { queueRecoverReviews(root); });
    }
    queuePrune(root);
}

void DaemonServer::queuePrune(const QString& root) {
    if (!m_config || !m_config->queueEnabled()) return;
    const int days = m_config->queueRetainDays();
    if (days <= 0) return;
    QueueRunner& run = m_queues[root];
    // At most once an hour per repository: the folder watcher calls here on every change.
    const qint64 nowMs = QDateTime::currentMSecsSinceEpoch();
    if (run.prunedMs && nowMs - run.prunedMs < kQueuePruneEveryMs) return;
    run.prunedMs = nowMs;
    const QString qdir = queue::queueDir(root);
    inBackground(
        this,
        [qdir, days]() {
            QStringList errors;
            const queue::Prunable gone = queue::pruneQueue(qdir, QDateTime::currentDateTimeUtc(), days, &errors);
            return std::make_pair(gone, errors);
        },
        [this, root, days](const std::pair<queue::Prunable, QStringList>& res) {
            const queue::Prunable& gone = res.first;
            for (const QString& e : res.second) qWarning("queue %s: retention: %s", qPrintable(root), qPrintable(e));
            if (gone.items.isEmpty()) return;
            qInfo("queue %s: removed %lld finished item(s) older than %d days (%s)%s", qPrintable(root),
                  qint64(gone.items.size()), days, qPrintable(gone.items.join(QLatin1Char(' '))),
                  gone.stacks.isEmpty() ? "" : qPrintable(QStringLiteral(", stacks ") + gone.stacks.join(QLatin1Char(' '))));
            queueChanged(root);
        });
}

void DaemonServer::queueRecoverReviews(const QString& root) {
    const QString qdir = queue::queueDir(root);
    // Workers whose session didn't outlive the last cortlandd: review.
    queueSweepGoneWorkers(root);
    for (queue::Item& it : queue::loadItems(qdir)) {
        if (!queue::reviewing(it)) continue;
        // Its reviewer was still starting when Cortland stopped: start it now
        // (or, if it can't start, it's yours). One starting now is this cortlandd's.
        if (!queue::reviewerStarted(it)) {
            const QDateTime pending = QDateTime::fromString(it.reviewPending, Qt::ISODateWithMs);
            if (!(pending.isValid() && pending.toMSecsSinceEpoch() >= m_queueSinceMs) &&
                !m_queues[root].reviewStarting.contains(it.id))
                queueStartReview(root, it.id);
            continue;
        }
        // Started by this cortlandd: its reviewer is starting or at work.
        const QDateTime started = QDateTime::fromString(it.reviewStarted, Qt::ISODateWithMs);
        if (started.isValid() && started.toMSecsSinceEpoch() >= m_queueSinceMs) continue;
        if (m_tasks.contains(it.task)) {
            const taskboard::Worker* rw = it.reviewer.isEmpty() ? latestReviewer(m_tasks[it.task])
                                                                : m_tasks[it.task].worker(it.reviewer);
            const DaemonSession* s = rw ? findSessionByPaneId(rw->paneId) : nullptr;
            if (s && !s->exited) continue;
        }
        const QString why = QStringLiteral("the reviewer stopped: Cortland restarted");
        queueApplyVerdict(root, it, queue::Verdict::NeedsYou,
                          QStringLiteral("The reviewer stopped: Cortland restarted before its verdict. Review it "
                                         "yourself, or send it back for a fresh review."),
                          QStringLiteral("Cortland"), why);
    }
    // A question asked of a lead before this cortlandd, whose pane is gone:
    // yours. (One whose lead is still open waits on lead_timeout.)
    for (queue::Item& it : queue::loadItems(qdir)) {
        if (it.state != queue::State::Blocked || it.leadAsked.isEmpty()) continue;
        const QDateTime asked = QDateTime::fromString(it.leadAsked, Qt::ISODateWithMs);
        if (asked.isValid() && asked.toMSecsSinceEpoch() >= m_queueSinceMs) continue;
        const DaemonSession* lead = findSessionByPaneId(queue::leadOf(it));
        if (lead && !lead->exited) continue;
        queueLeadFallback(root, it, QStringLiteral("The lead stopped: Cortland restarted before it answered"),
                          QStringLiteral("fallback"), QStringLiteral("Cortland"));
    }
}

void DaemonServer::queueLoadTaskRoots() {
    if (!m_config || !m_config->queueEnabled()) return;
    QStringList roots;
    for (const taskboard::Task& t : std::as_const(m_tasks))
        if (const QString root = queueRootOf(t.leadPane); !t.done && !root.isEmpty() && !roots.contains(root)) roots << root;
    for (const QString& root : roots)
        if (!m_queues.contains(root) && QFileInfo(queue::queueDir(root)).isDir()) queueWatch(root);
}

void DaemonServer::queueFolderChanged(const QString& root) {
    if (!m_config || !m_config->queueEnabled()) return;
    const QString qdir = queue::queueDir(root);
    QueueRunner& run = m_queues[root];
    // Adopt dropped files: an id, a rename to <id>.md, draft unless they say
    // ready (and may be). A stack plan becomes its stack. "+ Add"'s template
    // waits until it's been edited.
    QJsonArray renamed;
    const QString repoName = QFileInfo(root).fileName();
    for (const QFileInfo& f : QDir(qdir).entryInfoList({QStringLiteral("*.md")}, QDir::Files, QDir::Name)) {
        if (!queue::isDroppedFile(f.fileName())) continue;
        const QString path = f.absoluteFilePath();
        // Still being written (or saved empty): the next change brings it back.
        if (f.size() == 0) continue;
        const QString text = readText(path);
        if (queue::isUnchangedTemplate(text, repoName)) {
            run.dropErrors.remove(f.fileName());
            continue;
        }
        const QJsonObject res = queueAdd(root, {{QStringLiteral("text"), queue::withoutTemplateNote(text)}}, false, true);
        if (!res.value(QStringLiteral("ok")).toBool()) {
            run.dropErrors.insert(f.fileName(), res.value(QStringLiteral("error")).toString());
            continue;
        }
        run.dropErrors.remove(f.fileName());
        QFile::remove(path);
        const QJsonObject out = res.value(QStringLiteral("result")).toObject();
        QJsonObject entry{{QStringLiteral("from"), path}};
        if (out.contains(QStringLiteral("id"))) {
            entry[QStringLiteral("to")] = out.value(QStringLiteral("file")).toString();
            entry[QStringLiteral("id")] = out.value(QStringLiteral("id")).toString();
        } else {
            const QString first = out.value(QStringLiteral("items")).toArray().first().toString();
            entry[QStringLiteral("to")] = queue::itemPath(qdir, first);
            entry[QStringLiteral("id")] = first;
            entry[QStringLiteral("stack")] = out.value(QStringLiteral("stack")).toString();
        }
        renamed << entry;
    }
    // Forget errors for files that are gone.
    for (auto it = run.dropErrors.begin(); it != run.dropErrors.end();) {
        if (QFileInfo::exists(QDir(qdir).filePath(it.key()))) ++it;
        else it = run.dropErrors.erase(it);
    }
    queueWatch(root);  // new files, and files an atomic save replaced
    // An edit may have made something startable.
    queueTick(root);
    queueChanged(root, renamed);
}

void DaemonServer::queueChanged(const QString& root, const QJsonArray& renamed, const QJsonObject& needs) {
    QJsonObject ev{{QStringLiteral("kind"), QStringLiteral("queue")}, {QStringLiteral("root"), root}};
    if (!renamed.isEmpty()) ev[QStringLiteral("renamed")] = renamed;
    if (!needs.isEmpty()) ev[QStringLiteral("needs")] = needs;
    pushStateEvent(ev);
    // The public events stream (§4.3): live only, never in a backlog.
    if (m_subscribers.isEmpty()) return;
    QJsonObject pub{{QStringLiteral("type"), QStringLiteral("queue")},
                    {QStringLiteral("root"), root},
                    {QStringLiteral("repo"), QFileInfo(root).fileName()}};
    if (!needs.isEmpty()) pub[QStringLiteral("needs")] = needs;
    pub[QStringLiteral("at")] = QDateTime::currentDateTimeUtc().toString(QStringLiteral("yyyy-MM-dd'T'HH:mm:ss'Z'"));
    broadcastIpcEvent(pub);
}

void DaemonServer::queueNeedsYou(const QString& root, const queue::Item& item, const QString& paneId,
                                 const QString& kind, const QString& reason) {
    QJsonObject needs{{QStringLiteral("id"), item.id},
                      {QStringLiteral("title"), item.title},
                      {QStringLiteral("state"), queue::stateName(item.state)},
                      {QStringLiteral("reason"), reason.isEmpty() ? item.reason : reason},
                      {QStringLiteral("repo"), QFileInfo(root).fileName()}};
    if (!kind.isEmpty()) needs[QStringLiteral("kind")] = kind;
    else if (const QString k = queue::blockedKind(item); !k.isEmpty()) needs[QStringLiteral("kind")] = k;
    if (!paneId.isEmpty()) needs[QStringLiteral("pane")] = paneId;
    queueChanged(root, {}, needs);
}

// --- Starting items ---------------------------------------------------------------

void DaemonServer::queueTick(const QString& root) {
    QueueRunner& run = m_queues[root];
    run.root = root;
    queuePrune(root);  // hourly at most
    if (!run.on) return;
    if (run.ticking) {
        run.tickAgain = true;
        return;
    }
    run.ticking = true;
    run.tickAgain = false;
    const int max = m_config ? m_config->queueMaxRunning() : 2;
    const QSet<QString> starting = run.starting;
    struct Next {
        queue::Pick pick;
        queue::Item item;
        QString branch;
        QStringList reports;  // for each of item.after: its report
        QList<queue::Item> deps;
        QString error;
    };
    inBackground(
        this,
        [root, max, starting]() -> Next {
            Next n;
            const QString qdir = queue::queueDir(root);
            QList<queue::Item> items = queue::loadItems(qdir);
            // Being started already: holding a slot, and not to be picked again.
            for (queue::Item& it : items)
                if (starting.contains(it.id)) it.state = queue::State::Running;
            const QString def = defaultBranch(root);
            if (def.isEmpty()) {
                n.error = QStringLiteral("Can't tell this repository's default branch");
                return n;
            }
            QHash<QString, bool> cache;
            n.pick = queue::pickNext(
                items, max,
                [&](const QString& b) {
                    if (!cache.contains(b)) cache.insert(b, merged(root, b, def));
                    return cache.value(b);
                },
                def);
            if (n.pick.id.isEmpty()) return n;
            for (const queue::Item& it : items)
                if (it.id == n.pick.id) n.item = it;
            for (const QString& d : n.item.after) {
                for (const queue::Item& it : items)
                    if (it.id == d) n.deps << it;
                n.reports << readText(queue::reportPath(qdir, d));
            }
            n.branch = queue::branchFor(n.item, [&](const QString& b) { return branchExists(root, b); });
            return n;
        },
        [this, root](const Next& n) {
            QueueRunner& run = m_queues[root];
            run.ticking = false;
            if (!run.on) return;
            const QString whyBefore = run.why;
            if (!n.error.isEmpty()) {
                run.why = n.error;
            } else if (n.pick.id.isEmpty()) {
                // Say why the first waiting item waits, if anything is ready.
                QStringList waits;
                for (auto it = n.pick.waiting.cbegin(); it != n.pick.waiting.cend(); ++it)
                    waits << QStringLiteral("%1 %2").arg(it.key(), it.value());
                waits.sort();
                if (run.starting.isEmpty()) run.why = waits.join(QStringLiteral("; "));
            } else if (const auto fresh = queue::loadItem(queue::queueDir(root), n.item.id);
                       !fresh || fresh->state != queue::State::Ready || fresh->after != n.item.after) {
                // Changed since it was picked (a fix marked ready moved in
                // front of it, or it was dropped): not started; the tick
                // below picks again.
            } else {
                run.starting.insert(n.item.id);
                const queue::Item item = n.item;
                const queue::Base base = n.pick.base;
                const QString branch = n.branch;
                // The handoff for each dependency, in `after` order.
                QStringList packed;
                for (int i = 0; i < n.deps.size(); ++i) {
                    const queue::Item& d = n.deps.at(i);
                    // id \x1f title \x1f branch \x1f report
                    packed << QStringList{d.id, d.title, d.branch, n.reports.value(i)}.join(QChar(0x1f));
                }
                // Workers open in a window's tab for their queue.
                if (!localWindowClient() && !activeWindowClient(true)) {
                    run.starting.remove(item.id);
                    run.why = QStringLiteral("No Cortland window is open: queue workers run in a window's \"%1\" "
                                             "tab, so nothing starts until one is")
                                  .arg(queueTabTitle(root, queueTabKey(root, item)));
                } else {
                    queueStart(root, item, base, branch, packed);
                }
            }
            // The panel's header says why nothing starts.
            if (run.why != whyBefore) queueChanged(root);
            if (run.tickAgain || !n.pick.id.isEmpty()) queueTick(root);
        });
}

void DaemonServer::queueTabOpened(const QString& root, const QString& tab, const QString& opened) {
    auto release = [this, root, tab] {
        QueueRunner& r = m_queues[root];
        r.openingTabs.remove(tab);
        const auto waiters = r.tabWaiters.take(tab);
        for (const auto& w : waiters) w();
    };
    auto here = [this, opened] {
        const DaemonSession* s = findSessionByPaneId(opened);
        return s && !s->exited && windowForSession(s);
    };
    if (opened.isEmpty() || here()) {
        QTimer::singleShot(0, this, release);  // after this pane's own start
        return;
    }
    auto* timer = new QTimer(this);
    auto tries = std::make_shared<int>(0);
    connect(timer, &QTimer::timeout, this, [timer, tries, here, release] {
        if (!here() && ++*tries <= 100) return;
        timer->deleteLater();
        timer->stop();
        release();
    });
    timer->start(150);
}

QString DaemonServer::queueTabKey(const QString& root, const queue::Item& item) {
    if (!item.stack.isEmpty()) return item.stack;
    // A loose item's fixes go in its tab: follow fix_of to where it starts
    // (a fix of a stacked item is in that stack, above).
    const QString qdir = queue::queueDir(root);
    queue::Item at = item;
    QSet<QString> seen{at.id};
    while (!at.fixOf.isEmpty() && !seen.contains(at.fixOf)) {
        const auto owner = queue::loadItem(qdir, at.fixOf);
        if (!owner) break;
        if (!owner->stack.isEmpty()) return owner->stack;
        seen.insert(owner->id);
        at = *owner;
    }
    return at.id;
}

QString DaemonServer::queueTabTitle(const QString& root, const QString& tab) {
    const QString qdir = queue::queueDir(root);
    QString name;
    if (queue::isStackId(tab)) {
        if (const auto stack = queue::loadStack(qdir, tab)) name = stack->title;
    } else if (const auto item = queue::loadItem(qdir, tab)) {
        name = item->title;
    }
    // A title may be a Markdown heading ("# Queue: …").
    while (name.startsWith(QLatin1Char('#'))) name.remove(0, 1);
    name = name.simplified();
    if (name.isEmpty()) name = tab.isEmpty() ? QFileInfo(root).fileName() : tab;
    return QStringLiteral("Queue · %1").arg(name).left(80);
}

QString DaemonServer::queueTabPane(const QString& root, const QString& tab) const {
    // The newest of the tab's worker panes still open in a window: they're
    // all in it (the first opened it, the rest split from one there). Only
    // panes of this stack (or loose item): another queue's are in its own tab.
    const QString qdir = queue::queueDir(root);
    QString best;
    QDateTime newest;
    for (const taskboard::Task& t : m_tasks) {
        if (t.leadPane != kLeadPrefix + root || t.queueItem.isEmpty()) continue;
        if (!best.isEmpty() && t.created <= newest) continue;
        QString live;
        for (const taskboard::Worker& w : t.workers) {
            const DaemonSession* s = w.paneId.isEmpty() ? nullptr : findSessionByPaneId(w.paneId);
            if (s && !s->exited && !s->paneless && windowForSession(s)) live = w.paneId;
        }
        if (live.isEmpty()) continue;
        // Read its item only now: most of the queue's tasks are long done.
        const auto item = queue::loadItem(qdir, t.queueItem);
        if (!item || queueTabKey(root, *item) != tab) continue;
        best = live;
        newest = t.created;
    }
    return best;
}

void DaemonServer::queueStart(const QString& root, const queue::Item& item, const queue::Base& base,
                              const QString& branch, const QStringList& packedDeps) {
    // Each allowed path as queue allow checks it, again now (before its
    // branch is made): the item file may name any (never the whole home, nor
    // /). And what widens how it runs must be what you approved
    // (queue::privilegedTrusted): the file may have come with a pull.
    QString refused = sandboxAllowError(item);
    if (refused.isEmpty()) queue::privilegedTrusted(queue::TrustStore(), root, item, &refused);
    if (!refused.isEmpty()) {
        QueueRunner& run = m_queues[root];
        run.starting.remove(item.id);
        run.why = QStringLiteral("%1 couldn't start: %2").arg(item.id, refused);
        const QString qdir = queue::queueDir(root);
        // Back to a draft, so the next tick doesn't pick it again: yours to fix.
        if (auto fresh = queue::loadItem(qdir, item.id); fresh && fresh->state == queue::State::Ready) {
            fresh->state = queue::State::Draft;
            fresh->reason = QStringLiteral("couldn't start: %1").arg(refused);
            queue::saveItem(qdir, *fresh);
        }
        queueChanged(root);
        return;
    }
    struct Prepared {
        QString error;
        QStringList identity;  // GIT_AUTHOR_* / GIT_COMMITTER_* from the host's git config
        QString trustLog;      // an agy worker's worktree trust (trustItemWorktree)
    };
    // The rest, once the branch is made: deferred while another worker is
    // opening the queue's tab, so it splits beside that one rather than
    // opening a second tab.
    auto launch = std::make_shared<std::function<void(const Prepared&)>>();
    std::weak_ptr<std::function<void(const Prepared&)>> self = launch;
    const QString tab = queueTabKey(root, item);
    *launch = [this, root, item, base, branch, packedDeps, tab, self](const Prepared& prepared) {
            if (QueueRunner& r = m_queues[root]; r.openingTabs.contains(tab)) {
                if (auto again = self.lock()) r.tabWaiters[tab] << [again, prepared] { (*again)(prepared); };
                return;
            }
            if (!prepared.trustLog.isEmpty()) qInfo("cortlandd: %s", qPrintable(prepared.trustLog));
            const QString& gitError = prepared.error;
            QueueRunner& run = m_queues[root];
            const QString qdir = queue::queueDir(root);
            auto giveUp = [&](const QString& why) {
                run.starting.remove(item.id);
                run.why = QStringLiteral("%1 couldn't start: %2").arg(item.id, why);
                if (auto fresh = queue::loadItem(qdir, item.id); fresh && fresh->state == queue::State::Ready) {
                    fresh->reason = QStringLiteral("couldn't start: %1").arg(why);
                    queue::saveItem(qdir, *fresh);
                }
            };
            if (!gitError.isEmpty()) return giveUp(gitError);
            // Beside a worker in its queue's tab (its stack's, or its own if
            // it's in none), else in a new one (none is open yet, or you
            // closed it): that worker's pane is its first.
            const QString splitFrom = queueTabPane(root, tab);
            const bool opensTab = splitFrom.isEmpty();
            const QStringList argv = queue::workerArgv(item, m_config->queueWorker());
            if (argv.isEmpty()) return giveUp(QStringLiteral("no worker command (set worker: or [queue] worker)"));

            queue::Item planned = item;
            planned.branch = branch;
            planned.base = base.branch;
            QList<queue::Handoff> deps;
            for (const QString& p : packedDeps) {
                const QStringList f = p.split(QChar(0x1f));
                deps << queue::Handoff{f.value(0), f.value(1), f.value(2), queue::itemPath(qdir, f.value(0)), f.value(3)};
            }

            // The item's task, led by the queue.
            taskboard::Task t;
            t.request = queue::taskRequest(planned, deps);
            t.title = QStringLiteral("Queue %1: %2").arg(item.id, item.title).left(80);
            t.leadPane = kLeadPrefix + root;
            t.queueItem = item.id;  // clients read it, not the title
            t.created = QDateTime::currentDateTimeUtc();
            const QString dir = taskboard::tasksDir(root, root);
            QString error;
            bool made = false;
            for (int attempt = 0; attempt < 5 && !made; ++attempt) {
                t.id = taskboard::newId([&](const QString& id) {
                    return m_tasks.contains(id) || QFileInfo::exists(QDir(dir).filePath(id + QStringLiteral(".md")));
                });
                if (t.id.isEmpty()) break;
                t.file = QDir(dir).filePath(t.id + QStringLiteral(".md"));
                made = taskboard::createNew(t.file, taskboard::render(t), &error);
            }
            if (!made) return giveUp(error.isEmpty() ? QStringLiteral("couldn't create its task") : error);
            // Its evidence folder: the one folder of the main checkout its
            // sandbox may write (its task file only read), so screenshots
            // outlive the worker's scratch folder. A retry keeps what's there.
            const QString evidence = queue::evidenceDir(qdir, item.id);
            if (!QDir().mkpath(evidence) || QFileInfo(evidence).isSymLink())
                return giveUp(QStringLiteral("couldn't make its evidence folder %1").arg(evidence));
            m_tasks.insert(t.id, t);
            pushTaskChange(&m_tasks[t.id]);
            const QString taskId = t.id;

            QJsonObject spawn{{QStringLiteral("action"), QStringLiteral("task_spawn")},
                              {QStringLiteral("task"), taskId},
                              {QStringLiteral("role"), item.id},
                              {QStringLiteral("text"), queue::workerPart(planned, evidence)},
                              {QStringLiteral("done_when"), queue::workerDoneWhen(planned)},
                              {QStringLiteral("command"), QJsonArray::fromStringList(argv)},
                              {QStringLiteral("brief"), true},
                              {QStringLiteral("worktree"), branch},
                              {QStringLiteral("direction"), QStringLiteral("right")},
                              {QStringLiteral("sandbox"), item.sandbox},
                              // Nobody's there to answer Claude Code's folder trust prompt; the
                              // sandbox can't see a git config outside home (a dotfiles link);
                              // and the task file is in the main checkout.
                              {QStringLiteral("sandbox_trust"), true},
                              {QStringLiteral("sandbox_ro"), QJsonArray{dir}},
                              {QStringLiteral("sandbox_rw"),
                               QJsonArray::fromStringList(QStringList(item.sandboxAllow) << evidence)}};
            if (!prepared.identity.isEmpty()) spawn[QStringLiteral("env")] = QJsonArray::fromStringList(prepared.identity);
            if (opensTab) {
                spawn[QStringLiteral("new_tab_title")] = queueTabTitle(root, tab);
                spawn[QStringLiteral("cwd")] = root;
                run.openingTabs.insert(tab);
            } else {
                spawn[QStringLiteral("split_from")] = splitFrom;
            }
            // Its worktree in the queue's repository, not in the folder of
            // the (sandboxed) worker it's split beside.
            spawn[QStringLiteral("worktree_repo")] = root;
            auto* conn = new IpcConnection(
                [this, root, item, base, branch, taskId, opensTab, tab](const QJsonObject& resp) {
                    QueueRunner& q = m_queues[root];
                    // The tab is open (or failed to): the workers waiting for
                    // it go on, beside this one once its session is here (the
                    // window starts it as the pane appears).
                    if (opensTab) {
                        const QString opened = resp.value(QStringLiteral("result")).toObject()
                                                   .value(QStringLiteral("pane")).toObject()
                                                   .value(QStringLiteral("pane_id")).toString();
                        queueTabOpened(root, tab, opened);
                    }
                    const QString qdir = queue::queueDir(root);
                    q.starting.remove(item.id);
                    taskboard::Task* task = m_tasks.contains(taskId) ? &m_tasks[taskId] : nullptr;
                    if (!resp.value(QStringLiteral("ok")).toBool()) {
                        const QString why = resp.value(QStringLiteral("error")).toString();
                        q.why = QStringLiteral("%1 couldn't start: %2").arg(item.id, why);
                        if (task) {
                            task->done = true;
                            logToTask(*task, QStringLiteral("Cortland"), QString(), QStringLiteral("done"),
                                      QStringLiteral("The worker couldn't start: %1").arg(why));
                        }
                        if (auto fresh = queue::loadItem(qdir, item.id); fresh && fresh->state == queue::State::Ready) {
                            fresh->reason = QStringLiteral("couldn't start: %1").arg(why);
                            queue::saveItem(qdir, *fresh);
                        }
                        return;
                    }
                    const QJsonObject pane = resp.value(QStringLiteral("result")).toObject().value(QStringLiteral("pane")).toObject();
                    auto fresh = queue::loadItem(qdir, item.id);
                    queue::Item run = fresh ? *fresh : item;
                    run.task = taskId;
                    run.workerId = pane.value(QStringLiteral("worker")).toString();
                    run.branch = branch;
                    run.base = base.branch;
                    run.worktree = worktree::pathForBranch(branch, root);
                    if (!fresh || !queue::apply(run, queue::Event::Start)) {
                        // Dropped (or changed by hand) while it was starting.
                        queueEndRun(root, run, false, false);
                        return;
                    }
                    run.started = now();
                    queue::saveItem(qdir, run);
                    q.why.clear();
                    queueWatch(root);  // starts the timeout clock
                    // A worker that stopped (at a prompt, or its turn over) before
                    // the item was running: what it said then counts now.
                    const QString paneId = pane.value(QStringLiteral("pane_id")).toString();
                    if (const DaemonSession* s = findSessionByPaneId(paneId); s && s->agent && !s->exited) {
                        const QString st = s->agent->stateName();
                        if (st == QLatin1String("ready") || st == QLatin1String("done"))
                            queueWorkerEvent(paneId, {{QStringLiteral("type"), QStringLiteral("agent_state")},
                                                      {QStringLiteral("state"), st}});
                    }
                    queueTick(root);
                },
                this);
            handleTask(conn, QStringLiteral("task_spawn"), spawn, QString(), kLeadPrefix + root, nullptr);
        };
    // An agy worker: its worktree made now, in the place its spawn would make
    // it (which then reuses it), and trusted for agy there.
    const bool agy = m_config && agytrust::isAgyCommand(queue::workerArgv(item, m_config->queueWorker()));
    inBackground(
        this,
        [root, base, branch, agy]() -> Prepared {
            Prepared p;
            if (!branchExists(root, branch)) {
                const Git g = git(root, {QStringLiteral("branch"), branch, base.branch});
                if (!g.ok) p.error = QStringLiteral("git branch failed: %1").arg(g.err.trimmed());
            }
            p.identity = gitIdentityEnv(root);
            if (agy && p.error.isEmpty()) {
                const worktree::Result<QString> wt = worktree::ensure(branch, root);
                // Not made: the spawn's own ensure says why.
                if (wt.value) p.trustLog = trustItemWorktree(root, branch, *wt.value);
            }
            return p;
        },
        [launch](const Prepared& prepared) { (*launch)(prepared); });
}

// --- Ending a run -----------------------------------------------------------------

void DaemonServer::queueClosePane(const QString& paneId) {
    DaemonSession* s = paneId.isEmpty() ? nullptr : findSessionByPaneId(paneId);
    if (!s || s->exited) return;
    DaemonClient* win = windowForSession(s);
    if (!win) {
        destroySession(s->id, true);
        return;
    }
    // close_tab: a pane left alone in its tab (the queue's shell closed)
    // goes with its tab; the window otherwise won't close a tab's last pane.
    forwardToWindow(nullptr,
                    {{QStringLiteral("action"), QStringLiteral("pane_close")},
                     {QStringLiteral("pane_id"), paneId},
                     {QStringLiteral("close_tab"), true}},
                    QString(),
                    [paneId](const QJsonObject& resp) {
                        if (!resp.value(QStringLiteral("ok")).toBool())
                            qWarning("cortlandd: queue: couldn't close pane %s: %s", qPrintable(paneId),
                                     qPrintable(resp.value(QStringLiteral("error")).toString()));
                    },
                    win);
}

void DaemonServer::queueEndRun(const QString& root, const queue::Item& run, bool removeWorktree, bool force) {
    if (m_tasks.contains(run.task)) {
        taskboard::Task& t = m_tasks[run.task];
        // The worker's pane, and a reviewer's still open.
        for (const taskboard::Worker& w : t.workers)
            if (w.id == run.workerId || w.role == QLatin1String("reviewer") || w.role == QLatin1String("drafter"))
                queueClosePane(w.paneId);
        if (!t.done) {
            t.done = true;
            logToTask(t, QStringLiteral("Cortland"), QString(), QStringLiteral("done"),
                      QStringLiteral("Queue item %1 left the run (%2).").arg(run.id, queue::stateName(run.state)));
        }
    }
    if (!removeWorktree || run.worktree.isEmpty() || run.branch.isEmpty()) return;
    const QString id = run.id, path = run.worktree, branch = run.branch;
    // After the pane has closed, so nothing runs in the folder.
    QTimer::singleShot(1500, this, [this, root, id, path, branch, force] {
        inBackground(
            this,
            [root, path, branch, force]() -> QString {
                // agy's trust in it, if Cortland gave it, goes with the folder.
                auto untrustGone = qScopeGuard([] {
                    QString log;
                    agytrust::forgetGone(&log);
                    if (!log.isEmpty()) qInfo("cortlandd: %s", qPrintable(log));
                });
                if (!QFileInfo(path).isDir()) return QStringLiteral("already gone");
                if (!force && worktree::isDirty(path))
                    return QString::fromLatin1(queue::kUncommittedNote);
                const auto res = worktree::remove(branch, root, force);
                return res.value ? QStringLiteral("removed (branch %1 kept)").arg(branch)
                                 : QStringLiteral("left in place: %1").arg(res.error);
            },
            [root, id](const QString& note) {
                const QString qdir = queue::queueDir(root);
                if (auto it = queue::loadItem(qdir, id)) {
                    it->worktreeNote = note;
                    queue::saveItem(qdir, *it);
                }
            });
    });
}

void DaemonServer::queueMarkStale(const QString& root, const QString& id) {
    const QString qdir = queue::queueDir(root);
    const QList<queue::Item> items = queue::loadItems(qdir);
    for (const QString& sid : queue::staleAfter(items, id)) {
        auto it = queue::loadItem(qdir, sid);
        if (!it) continue;
        if (!queue::apply(*it, queue::Event::DependencyChanged, nullptr,
                          QStringLiteral("base changed: %1 was retried or dropped").arg(id)))
            continue;
        queue::saveItem(qdir, *it);
        // Its worker builds on work that's gone: it stops, and you retry or drop it.
        QString pane;
        if (m_tasks.contains(it->task)) {
            taskboard::Task& t = m_tasks[it->task];
            if (taskboard::Worker* w = t.worker(it->workerId)) {
                pane = w->paneId;
                const QString text = QStringLiteral(
                    "Stop: %1, which this item builds on, was retried or dropped, so your base is gone. Don't "
                    "commit anything more; the person will retry this item on the new base or drop it.")
                                         .arg(id);
                if (const DaemonSession* s = findSessionByPaneId(pane); s && !s->exited) {
                    w->status = QStringLiteral("stale");
                    deliverMail(pane, agentmail::wrap(QStringLiteral("Cortland"), text,
                                                      {{QStringLiteral("task"), t.id},
                                                       {QStringLiteral("kind"), QStringLiteral("stale")}}));
                    logToTask(t, QStringLiteral("Cortland"), taskboard::label(*w), QStringLiteral("stale"), text);
                }
            }
        }
        queueNeedsYou(root, *it, pane);
    }
}

// --- What workers send their lead --------------------------------------------------

bool DaemonServer::queueWorkerEvent(const QString& childId, const QJsonObject& event) {
    const QString root = queueRootOf(m_parentOf.value(childId));
    if (root.isEmpty()) return false;
    taskboard::Worker* w = nullptr;
    taskboard::Task* t = taskOfWorker(childId, &w);
    if (!t || !w || t->done) return true;
    // The item's reviewer, not its worker.
    if (w->role == QLatin1String("reviewer")) {
        queueReviewerEvent(root, *t, *w, event);
        return true;
    }
    const QString qdir = queue::queueDir(root);
    auto item = queue::loadItem(qdir, w->role);  // the worker's role is its item's id
    if (!item || item->task != t->id) return true;
    const QString type = event.value(QStringLiteral("type")).toString();
    const queue::State was = item->state;
    auto lastLog = [&](const QString& kind) {
        for (auto e = t->log.crbegin(); e != t->log.crend(); ++e)
            if (e->kind == kind) return e->text;
        return QString();
    };

    // Anything but its turn ending without a report: no idle clock.
    if (type == QLatin1String("report") || type == QLatin1String("question") || type == QLatin1String("exit"))
        queueWorkerActive(root, w->id, item->id);
    if (type == QLatin1String("report")) {
        if (item->state == queue::State::Blocked && queue::apply(*item, queue::Event::Answer))
            queue::saveItem(qdir, *item);
        queueEndDraft(qdir, *item);  // no question waits now
        if (item->state != queue::State::Running) return true;
        queueReportCommitted(root, item->id, item->task, lastLog(QStringLiteral("report")));
        return true;
    }
    if (type == QLatin1String("question")) {
        // "sandbox denied: …" as the question makes it a denial (blockedKind).
        const QString question = lastLog(QStringLiteral("question"));
        if (queue::apply(*item, queue::Event::Ask, nullptr, queue::shortReason(question))) {
            queue::saveItem(qdir, *item);
            queueRouteQuestion(root, *item, childId, question);
        }
        return true;
    }
    if (type == QLatin1String("exit")) {
        if (item->state == queue::State::Blocked) queue::apply(*item, queue::Event::Answer);
        const int code = event.value(QStringLiteral("exit_code")).toInt();
        if (queue::apply(*item, queue::Event::Exit, nullptr,
                         code < 0 ? QStringLiteral("the worker ended") : QStringLiteral("the worker exited (code %1)").arg(code)))
            queue::saveItem(qdir, *item);
        else if (item->state != was)
            queue::saveItem(qdir, *item);
        queueTick(root);
        return true;
    }
    if (type == QLatin1String("agent_state")) {
        const QString state = event.value(QStringLiteral("state")).toString();
        static const QString prompt = QLatin1String(queue::kPromptReason) + QStringLiteral(" in pane %1");
        if (state == QLatin1String("ready") && item->state == queue::State::Running) {
            if (queue::apply(*item, queue::Event::Ask, nullptr, prompt.arg(shortIdOf(childId)))) {
                queue::saveItem(qdir, *item);
                queueNeedsYou(root, *item, childId);
            }
        } else if (state == QLatin1String("done") && item->state == queue::State::Running) {
            queueTurnEnded(root, *item, childId);
        } else if (state == QLatin1String("working")) {
            queueWorkerActive(root, w->id, item->id);
            // At work again: a prompt it waited on is answered, an idle block is over.
            const QString kind = queue::blockedKind(*item);
            if ((kind == QLatin1String("prompt") || kind == QLatin1String("idle")) &&
                queue::apply(*item, queue::Event::Answer))
                queue::saveItem(qdir, *item);
        }
        return true;
    }
    return true;
}

void DaemonServer::queueMessaged(const QString& paneId) {
    const QString root = queueRootOf(m_parentOf.value(paneId));
    if (root.isEmpty()) return;
    taskboard::Worker* w = nullptr;
    taskboard::Task* t = taskOfWorker(paneId, &w);
    if (!t || !w || t->done) return;
    const QString qdir = queue::queueDir(root);
    auto item = queue::loadItem(qdir, w->role);
    if (item && item->task == t->id && item->state == queue::State::Blocked &&
        queue::apply(*item, queue::Event::Answer)) {
        queue::saveItem(qdir, *item);
        w->status = QStringLiteral("working");
        saveTask(*t);
        queueEndDraft(qdir, *item);  // answered: a draft request for it goes
    }
}

void DaemonServer::queueTurnEnded(const QString& root, queue::Item& item, const QString& paneId) {
    const DaemonSession* s = findSessionByPaneId(paneId);
    if (!s) return;
    const QString screen = headlessvt::readVisible(s->replay.snapshot(), s->lastCols, s->lastRows, 20);
    const QString qdir = queue::queueDir(root);
    if (const QString line = queue::rateLimitLine(screen); !line.isEmpty()) {
        // Nothing new starts until you resume: the next worker would hit it too.
        QueueRunner& run = m_queues[root];
        run.on = false;
        run.paused = QStringLiteral("%1's worker hit a usage limit (\"%2\"). Start the runner again once it has reset.")
                         .arg(item.id, line);
        if (queue::apply(item, queue::Event::Ask, nullptr, QLatin1String(queue::kLimitReason) + QStringLiteral(": ") + line)) {
            queue::saveItem(qdir, item);
            queueNeedsYou(root, item, paneId);
        }
        queueChanged(root);
        return;
    }
    if (item.sandbox) {
        if (const QString line = queue::sandboxDenialLine(screen); !line.isEmpty()) {
            if (queue::apply(item, queue::Event::Ask, nullptr, QLatin1String(queue::kSandboxReason) + QStringLiteral(": ") + line)) {
                queue::saveItem(qdir, item);
                queueNeedsYou(root, item, paneId);
                return;
            }
        }
    }
    // Nothing else took it: idle without a report. The clock starts
    // (queueCheckIdle), and background shells still running go on the item.
    QueueRunner& run = m_queues[root];
    run.idle[item.workerId].turnEnded(QDateTime::currentMSecsSinceEpoch());
    if (m_queueClock && !m_queueClock->isActive()) m_queueClock->start();  // queueCheckIdle runs on it
    const int shells = queue::backgroundShells(screen);
    if (shells != run.shells.value(item.id)) {
        if (shells > 0) run.shells.insert(item.id, shells);
        else run.shells.remove(item.id);
        queueChanged(root);
    }
}

void DaemonServer::queueWorkerActive(const QString& root, const QString& workerId, const QString& itemId) {
    if (!m_queues.contains(root)) return;
    QueueRunner& run = m_queues[root];
    if (auto c = run.idle.find(workerId); c != run.idle.end()) c->clear();  // its nudge stays spent
    if (run.shells.remove(itemId)) queueChanged(root);
}

void DaemonServer::queueCheckIdle(const QString& root, queue::Item& item, qint64 nowMs) {
    QueueRunner& run = m_queues[root];
    const auto c = run.idle.find(item.workerId);
    if (c == run.idle.end() || item.state != queue::State::Running) return;
    const qint64 limit = queue::idleTimeoutSeconds(m_config ? m_config->queueIdleTimeout() : QString());
    const queue::IdleClock::Due due = c->due(nowMs, limit);
    if (due == queue::IdleClock::Due::Nothing) return;
    const QString pane = queueWorkerPane(item);
    if (pane.isEmpty()) return;  // gone: queueSweepGoneWorkers has it
    taskboard::Task* t = m_tasks.contains(item.task) ? &m_tasks[item.task] : nullptr;
    taskboard::Worker* w = t ? t->worker(item.workerId) : nullptr;
    if (due == queue::IdleClock::Due::Nudge) {
        const QString text = queue::idleNudgeText((nowMs - c->sinceMs) / 1000);
        c->nudgedAt(nowMs);
        deliverMail(pane, agentmail::wrap(QStringLiteral("Cortland"), text,
                                          {{QStringLiteral("task"), item.task}, {QStringLiteral("kind"), QStringLiteral("idle")}}));
        if (t && w) logToTask(*t, QStringLiteral("Cortland"), taskboard::label(*w), QStringLiteral("idle"), text);
        return;
    }
    // Idle again for as long after its nudge: yours, as a prompt block is.
    c->clear();
    run.shells.remove(item.id);
    if (!queue::apply(item, queue::Event::Ask, nullptr, queue::idleBlockedReason(shortIdOf(pane)))) return;
    queue::saveItem(queue::queueDir(root), item);
    if (t && w)
        logToTask(*t, QStringLiteral("Cortland"), QStringLiteral("you"), QStringLiteral("note"),
                  QStringLiteral("%1 went idle again without reporting, after its reminder: it's yours. Go to its "
                                 "pane, or message it.")
                      .arg(taskboard::label(*w)));
    queueNeedsYou(root, item, pane);
}

void DaemonServer::queueStopWorker(const QString& root, queue::Item& item, const QString& reason) {
    const QString qdir = queue::queueDir(root);
    if (item.state == queue::State::Blocked) queue::apply(item, queue::Event::Answer);
    if (!queue::apply(item, queue::Event::Timeout, nullptr, reason)) return;
    queue::saveItem(qdir, item);
    QString pane;
    if (m_tasks.contains(item.task)) {
        taskboard::Task& t = m_tasks[item.task];
        if (taskboard::Worker* w = t.worker(item.workerId)) {
            pane = w->paneId;
            w->status = QStringLiteral("stopped");
            logToTask(t, QStringLiteral("Cortland"), taskboard::label(*w), QStringLiteral("stopped"),
                      QStringLiteral("Stopped: %1.").arg(reason));
        }
    }
    // Its process ends; the pane stays, so you can read what it did.
    if (DaemonSession* s = pane.isEmpty() ? nullptr : findSessionByPaneId(pane); s && !s->exited && s->pty)
        s->pty->terminate();
    queueNeedsYou(root, item, pane);
    queueTick(root);
}

// --- A worker gone without a word ---------------------------------------------------
//
// A worker's exit comes from its pty. A pane closed in the window (or its
// tab), `task close`, or a cortlandd that stopped ends the session without
// one: destroySession drops the pty and its exit signal together. Without
// this, the item stayed `running` for good, and Retry (review, blocked or
// stale only) couldn't free it.

void DaemonServer::queueWorkerSessionGone(const QString& paneId) {
    const QString root = queueRootOf(m_parentOf.value(paneId));
    if (root.isEmpty()) return;
    taskboard::Worker* w = nullptr;
    taskboard::Task* t = taskOfWorker(paneId, &w);
    // A finished task's panes close on purpose (accept, retry, drop).
    if (!t || !w || t->done || w->role == QLatin1String("reviewer")) return;
    const auto item = queue::loadItem(queue::queueDir(root), w->role);
    if (!item || item->task != t->id || item->workerId != w->id) return;
    queueWorkerGone(root, item->id, QStringLiteral("the worker's pane closed before it reported"));
}

void DaemonServer::queueSweepGoneWorkers(const QString& root) {
    QueueRunner& run = m_queues[root];
    const qint64 nowMs = QDateTime::currentMSecsSinceEpoch();
    for (const queue::Item& it : queue::loadItems(queue::queueDir(root))) {
        // Only running: a blocked item waits on you, and Retry and Drop already work there.
        if (it.state != queue::State::Running) {
            run.workerSeen.remove(it.id);
            continue;
        }
        if (run.starting.contains(it.id) || run.workerGoing.contains(it.id)) continue;
        if (!queueWorkerPane(it).isEmpty()) {
            run.workerSeen.insert(it.id);
            continue;
        }
        const QDateTime started = QDateTime::fromString(it.started, Qt::ISODate);
        const qint64 startedMs = started.isValid() ? started.toMSecsSinceEpoch() : 0;
        // `started` is to the second: one in this cortlandd's first second isn't from before it.
        if (startedMs + 1000 <= m_queueSinceMs)
            queueWorkerGone(root, it.id, QStringLiteral("the worker's session is gone: Cortland restarted before it reported"));
        else if (run.workerSeen.contains(it.id))
            queueWorkerGone(root, it.id, QStringLiteral("the worker's pane closed before it reported"));
        else if (nowMs - startedMs > 60000)  // the window opens its pane a moment after the spawn
            queueWorkerGone(root, it.id, QStringLiteral("the worker's pane never opened"));
    }
}

void DaemonServer::queueWorkerGone(const QString& root, const QString& id, const QString& why) {
    QueueRunner& run = m_queues[root];
    if (run.workerGoing.contains(id)) return;
    const QString qdir = queue::queueDir(root);
    const auto item = queue::loadItem(qdir, id);
    if (!item || item->state != queue::State::Running) return;
    run.workerGoing.insert(id);
    // Its worktree stays as it is; whether it holds uncommitted work goes in the reason.
    const QString path = item->worktree;
    inBackground(
        this, [path] { return !path.isEmpty() && QFileInfo(path).isDir() && worktree::isDirty(path); },
        [this, root, id, why](bool dirty) {
            QueueRunner& q = m_queues[root];
            q.workerGoing.remove(id);
            q.workerSeen.remove(id);
            const QString qdir = queue::queueDir(root);
            auto it = queue::loadItem(qdir, id);
            if (!it || it->state != queue::State::Running) return;
            if (!queueWorkerPane(*it).isEmpty()) return;  // back meanwhile (a takeover's session)
            const QString reason =
                dirty ? why + QStringLiteral("; its uncommitted changes are left in the worktree") : why;
            if (!queue::apply(*it, queue::Event::Exit, nullptr, reason)) return;
            queue::saveItem(qdir, *it);
            if (m_tasks.contains(it->task)) {
                taskboard::Task& t = m_tasks[it->task];
                if (taskboard::Worker* w = t.worker(it->workerId)) {
                    if (!w->status.startsWith(QLatin1String("accepted")) && !w->status.startsWith(QLatin1String("exited")) &&
                        w->status != QLatin1String("ended"))
                        w->status = QStringLiteral("closed");
                    logToTask(t, QStringLiteral("Cortland"), taskboard::label(*w), QStringLiteral("exit"),
                              QStringLiteral("Gone: %1. %2 is in review.").arg(reason, id));
                }
            }
            queueTick(root);
        });
}

void DaemonServer::queueCheckLimits() {
    const QDateTime nowUtc = QDateTime::currentDateTimeUtc();
    bool anyRunning = false;
    for (auto r = m_queues.begin(); r != m_queues.end(); ++r) {
        const QString root = r.key();
        queueSweepGoneWorkers(root);
        for (queue::Item& it : queue::loadItems(queue::queueDir(root))) {
            if (it.state != queue::State::Running && it.state != queue::State::Blocked) continue;
            anyRunning = true;
            if (const QString why = queue::timeoutReason(it, nowUtc, m_config ? m_config->queueTimeout() : QString());
                !why.isEmpty())
                queueStopWorker(root, it, why);
            if (it.state == queue::State::Running) queueCheckIdle(root, it, nowUtc.toMSecsSinceEpoch());
            // A question the lead has: past lead_timeout, or its pane gone, it's yours.
            if (it.state != queue::State::Blocked || it.leadAsked.isEmpty()) continue;
            const DaemonSession* lead = findSessionByPaneId(queue::leadOf(it));
            if (!lead || lead->exited)
                queueLeadFallback(root, it, QStringLiteral("The lead's pane closed before it answered"),
                                  QStringLiteral("fallback"), QStringLiteral("Cortland"));
            else if (const QString why = queue::leadTimeoutReason(it, nowUtc, m_config ? m_config->queueLeadTimeout()
                                                                                         : QString());
                     !why.isEmpty())
                queueLeadFallback(root, it, why, QStringLiteral("fallback"), QStringLiteral("Cortland"));
        }
    }
    if (!anyRunning && m_queueClock) m_queueClock->stop();
}

void DaemonServer::queueWorkerCost(const QString& paneId, double costUsd) {
    const QString root = queueRootOf(m_parentOf.value(paneId));
    if (root.isEmpty()) return;
    taskboard::Worker* w = nullptr;
    taskboard::Task* t = taskOfWorker(paneId, &w);
    if (!t || !w || t->done) return;
    auto item = queue::loadItem(queue::queueDir(root), w->role);
    if (!item || item->task != t->id) return;
    if (const QString why = queue::overBudgetReason(*item, costUsd); !why.isEmpty()) queueStopWorker(root, *item, why);
}

// --- Checks -------------------------------------------------------------------------

// A worker reported: first, is its work committed? The checks run in its
// worktree, uncommitted files included, so a file it forgot to add would pass
// them and be missing from the branch. Anything left (files git ignores
// don't count) goes back to the worker, still running, up to
// kMaxCommitRounds times a run; after that the checks run anyway and the
// leftover is recorded on the item (uncommitted) for the review and you.
void DaemonServer::queueReportCommitted(const QString& root, const QString& id, const QString& task,
                                        const QString& report) {
    QueueRunner& run = m_queues[root];
    if (run.committing.contains(id)) return;  // a report's being looked at already
    const auto item = queue::loadItem(queue::queueDir(root), id);
    if (!item) return;
    run.committing.insert(id);
    inBackground(
        this, [worktree = item->worktree] { return worktreeStatus(worktree); },
        [this, root, id, task, report](const WorktreeStatus& st) {
            QueueRunner& q = m_queues[root];
            q.committing.remove(id);
            const QString qdir = queue::queueDir(root);
            auto it = queue::loadItem(qdir, id);
            // Retried, stopped or timed out meanwhile: this report is over.
            if (!it || it->task != task || it->state != queue::State::Running) return;
            const QStringList files = st.paths();
            if (st.ok && !files.isEmpty() && it->commitRounds < queue::kMaxCommitRounds && m_tasks.contains(task)) {
                taskboard::Task& t = m_tasks[task];
                if (taskboard::Worker* w = t.worker(it->workerId)) {
                    ++it->commitRounds;
                    queue::saveItem(qdir, *it);
                    const QString text = queue::uncommittedMessage(files);
                    w->status = QStringLiteral("working");
                    deliverMail(w->paneId, agentmail::wrap(QStringLiteral("Cortland"), text,
                                                           {{QStringLiteral("task"), t.id},
                                                            {QStringLiteral("kind"), QStringLiteral("uncommitted")}}));
                    logToTask(t, QStringLiteral("Cortland"), taskboard::label(*w), QStringLiteral("uncommitted"), text);
                    queueChanged(root);
                    return;
                }
            }
            // Couldn't look (its worktree gone, or not a git checkout): the
            // checks run as before, and the review and you see why.
            it->uncommitted = st.ok ? files : QStringList();
            it->commitNote = st.ok ? QString() : QStringLiteral("couldn't check for uncommitted changes: %1").arg(st.error);
            if (!queue::apply(*it, queue::Event::Report)) return;
            it->reported = now();
            ++q.reports[id];  // a review's snapshot from before this is stale
            writeText(queue::reportPath(qdir, id), report + QLatin1Char('\n'));
            queue::saveItem(qdir, *it);
            queueRunChecks(root, id);
        });
}

void DaemonServer::queueRunChecks(const QString& root, const QString& id) {
    const QString qdir = queue::queueDir(root);
    auto item = queue::loadItem(qdir, id);
    if (!item || !m_tasks.contains(item->task)) return;
    const taskboard::Worker* w = m_tasks[item->task].worker(item->workerId);
    const QString pane = w ? w->paneId : QString();
    QueueRunner& run = m_queues[root];
    run.checking.insert(id);
    auto done = [this, root, id](const QJsonObject& resp) {
        QueueRunner& q = m_queues[root];
        q.checking.remove(id);
        const QString qdir = queue::queueDir(root);
        auto it = queue::loadItem(qdir, id);
        if (!it || it->state != queue::State::Checking) return;
        it->checked = now();
        QString tail;
        if (!resp.value(QStringLiteral("ok")).toBool()) {
            const QString error = resp.value(QStringLiteral("error")).toString();
            if (error.startsWith(QLatin1String("No checks"))) {
                // A repo with no checks: review shows the report alone.
                queue::apply(*it, queue::Event::ChecksPass);
                it->checks = QStringLiteral("none");
                it->checksDetail.clear();
            } else {
                // They couldn't run: that's for you to see, not the worker.
                it->autoRounds = queue::kMaxAutoRounds;
                queue::apply(*it, queue::Event::ChecksFail, nullptr, QStringLiteral("checks couldn't run: %1").arg(error));
                it->checksDetail = error;
            }
        } else {
            const QJsonObject res = resp.value(QStringLiteral("result")).toObject();
            QStringList failed;
            for (const QJsonValue& v : res.value(QStringLiteral("checks")).toArray()) {
                const QJsonObject c = v.toObject();
                const QString state = c.value(QStringLiteral("state")).toString();
                if (state == QLatin1String("passed")) continue;
                failed << QStringLiteral("%1: %2 (exit %3)")
                              .arg(c.value(QStringLiteral("name")).toString(), state)
                              .arg(c.value(QStringLiteral("exit_code")).toInt());
                tail += c.value(QStringLiteral("output_tail")).toString().right(1500) + QLatin1Char('\n');
            }
            const bool pass = res.value(QStringLiteral("failed")).toInt() == 0 && failed.isEmpty() &&
                              res.value(QStringLiteral("status")).toString() != QLatin1String("failed");
            if (pass) {
                queue::apply(*it, queue::Event::ChecksPass);
                it->checksDetail.clear();
            } else {
                it->checksDetail = failed.join(QStringLiteral("; "));
                queue::apply(*it, queue::Event::ChecksFail);
            }
        }
        // Each check's result, for the panel's Check output.
        writeText(queue::reportPath(qdir, id).chopped(3) + QStringLiteral(".checks.json"),
                  QString::fromUtf8(QJsonDocument(resp.value(QStringLiteral("result"))
                                                      .toObject()
                                                      .value(QStringLiteral("checks"))
                                                      .toArray())
                                        .toJson(QJsonDocument::Compact)));
        // Passed (or nothing to check): the agent review. Reviewing from
        // now, saved with the review state, so it's never yours (Needs you,
        // Accept) while its reviewer starts.
        const bool review = it->state == queue::State::Review &&
                            (it->checks == QLatin1String("pass") || it->checks == QLatin1String("none"));
        if (review && queueCanReview(*it)) it->reviewPending = now(true);
        queue::saveItem(qdir, *it);
        if (review) queueStartReview(root, id);
        // The automatic round: the failure goes back to the same worker.
        if (it->state == queue::State::Running && m_tasks.contains(it->task)) {
            taskboard::Task& t = m_tasks[it->task];
            if (taskboard::Worker* w = t.worker(it->workerId)) {
                const QString text = queue::failureMessage(it->checksDetail, tail);
                w->status = QStringLiteral("working");
                deliverMail(w->paneId, agentmail::wrap(QStringLiteral("Cortland"), text,
                                                       {{QStringLiteral("task"), t.id},
                                                        {QStringLiteral("kind"), QStringLiteral("checks")}}));
                logToTask(t, QStringLiteral("Cortland"), taskboard::label(*w), QStringLiteral("checks"), text);
            }
        }
        queueTick(root);
    };
    const DaemonSession* s = pane.isEmpty() ? nullptr : findSessionByPaneId(pane);
    if (!s) return done(qFail(QStringLiteral("the worker's pane is gone, so its checks can't run")));
    if (ownsChecks(s)) {
        auto* conn = new IpcConnection(done, this);
        return runChecksFor(conn, s, true);
    }
    DaemonClient* win = windowForSession(s, false);
    if (!win) win = activeWindowClient(false);
    forwardToWindow(nullptr,
                    {{QStringLiteral("action"), QStringLiteral("verify_run")},
                     {QStringLiteral("pane_id"), pane},
                     {QStringLiteral("wait"), true}},
                    QString(), done, win);
}

// --- Accept and send back ---------------------------------------------------------

QString DaemonServer::queueAcceptItem(const QString& root, queue::Item& it, const QString& by, const QString& text) {
    const QString qdir = queue::queueDir(root);
    QString error;
    const QueueStackSnap readyBefore = it.stack.isEmpty() ? QueueStackSnap{} : queueStackSnap(root, it.stack);
    if (!queue::apply(it, queue::Event::Accept, &error)) return error;
    it.finished = now();
    it.acceptedBy = by == QLatin1String("you") ? QStringLiteral("you") : QStringLiteral("agent");
    if (!queue::saveItem(qdir, it, &error)) return error;
    if (m_tasks.contains(it.task)) {
        taskboard::Task& t = m_tasks[it.task];
        if (taskboard::Worker* w = t.worker(it.workerId)) {
            w->status = QStringLiteral("accepted");
            logToTask(t, by, taskboard::label(*w), QStringLiteral("accepted"),
                      text.trimmed().isEmpty() ? QStringLiteral("Accepted.") : text.trimmed());
        }
    }
    queueEndRun(root, it, true, false);
    if (!it.stack.isEmpty()) queueStackReadyCheck(root, it.stack, readyBefore);
    queueTick(root);
    return {};
}

DaemonServer::QueueStackSnap DaemonServer::queueStackSnap(const QString& root, const QString& stack) {
    const QString qdir = queue::queueDir(root);
    QueueStackSnap s;
    s.stack = queue::loadStack(qdir, stack);
    if (s.stack) s.items = queue::loadItems(qdir);
    return s;
}

void DaemonServer::queueStackReadyCheck(const QString& root, const QString& stack, const QueueStackSnap& before) {
    // After, read now: what this accept or drop left, whatever comes next.
    const QueueStackSnap after = queueStackSnap(root, stack);
    if (!after.stack) return;
    inBackground(this, [root] { return defaultBranch(root); }, [this, root, stack, before, after](const QString& def) {
        QString branchBefore;
        if (before.stack)
            if (const queue::StackReady was = queue::stackReady(*before.stack, before.items, def); was.ready)
                branchBefore = was.branch;
        const queue::Stack& st = *after.stack;
        const queue::StackReady rd = queue::stackReady(st, after.items, def);
        if (!rd.ready || rd.dismissed || rd.branch == branchBefore) return;
        QString reason = QStringLiteral("Every phase is accepted: %1 onto %2 for one PR.").arg(rd.branch, rd.base);
        if (!rd.openFixes.isEmpty())
            reason += QStringLiteral(" Open fix items, not on it yet: %1.").arg(rd.openFixes.join(QStringLiteral(", ")));
        queueChanged(root, {},
                     {{QStringLiteral("kind"), QStringLiteral("stack_ready")},
                      {QStringLiteral("id"), stack},
                      {QStringLiteral("stack"), stack},
                      {QStringLiteral("title"), st.title.isEmpty() ? stack : st.title},
                      {QStringLiteral("state"), QStringLiteral("done")},
                      {QStringLiteral("branch"), rd.branch},
                      {QStringLiteral("base"), rd.base},
                      {QStringLiteral("open_fixes"), int(rd.openFixes.size())},
                      {QStringLiteral("reason"), reason},
                      {QStringLiteral("repo"), QFileInfo(root).fileName()}});
    });
}

QString DaemonServer::queueSendBackError(const queue::Item& it) const {
    if (it.state != queue::State::Review)
        return queue::next(it.state, queue::Event::SendBack).error;
    if (queueWorkerPane(it).isEmpty())
        return QStringLiteral("%1's worker has ended, so there's no one to send it back to: retry it instead").arg(it.id);
    return {};
}

QString DaemonServer::queueSendBackItem(const QString& root, queue::Item& it, const QString& by, const QString& text) {
    const QString qdir = queue::queueDir(root);
    if (const QString e = queueSendBackError(it); !e.isEmpty()) return e;
    taskboard::Task* t = &m_tasks[it.task];
    taskboard::Worker* w = t->worker(it.workerId);
    QString error;
    if (!queue::apply(it, queue::Event::SendBack, &error)) return error;
    if (!queue::saveItem(qdir, it, &error)) return error;
    w->status = QStringLiteral("working");
    deliverMail(w->paneId, agentmail::wrap(by, text,
                                           {{QStringLiteral("task"), t->id}, {QStringLiteral("kind"), QStringLiteral("feedback")}}));
    logToTask(*t, by, taskboard::label(*w), QStringLiteral("feedback"), text);
    return {};
}

// --- The reviewer ---------------------------------------------------------------------

void DaemonServer::queueStartReview(const QString& root, const QString& id) {
    if (!m_config) return;
    const QString qdir = queue::queueDir(root);
    auto it = queue::loadItem(qdir, id);
    if (!it || it->state != queue::State::Review || queue::reviewerStarted(*it)) return;
    if (!queueCanReview(*it) || !queueReviewTrusted(root, *it)) return queueReviewNotStarting(root, *it);
    QueueRunner& run = m_queues[root];
    if (run.reviewStarting.contains(id)) return;
    if (it->reviewPending.isEmpty()) {
        it->reviewPending = now(true);
        queue::saveItem(qdir, *it);
        queueChanged(root);
    }
    run.reviewStarting.insert(id);
    // What the reviewer must leave as it was, before it starts.
    const QString worktree = it->worktree, branch = it->branch, task = it->task;
    const int reported = run.reports.value(id);
    ++m_queueReviewSnaps;
    inBackground(
        this,
        [root, worktree, branch, delay = m_queueSnapDelayMs] {
            if (delay > 0) QThread::msleep(delay);
            return snapTree(root, worktree, branch);
        },
        [this, root, id, task, reported](const TreeSnap& snap) {
            m_queues[root].reviewStarting.remove(id);
            const QString qdir = queue::queueDir(root);
            auto fresh = queue::loadItem(qdir, id);
            if (!fresh) return;
            // Retried meanwhile: if its new run's review is pending already,
            // its start waited on this snapshot (reviewStarting), so start it now.
            if (fresh->task != task) {
                if (fresh->state == queue::State::Review && !fresh->reviewPending.isEmpty() &&
                    !queue::reviewerStarted(*fresh))
                    queueStartReview(root, id);
                return;
            }
            // You decided (queue_decide), or it's no longer in review (dropped): no review.
            if (fresh->state != queue::State::Review || fresh->reviewPending.isEmpty()) return;
            // The worker reported again meanwhile (sent back, then done): this
            // snapshot is of the round before, so take another.
            if (m_queues[root].reports.value(id) != reported) return queueStartReview(root, id);
            writeText(reviewStatePath(qdir, id),
                      QString::fromUtf8(QJsonDocument(QJsonObject{{QStringLiteral("head"), snap.head},
                                                                  {QStringLiteral("tree"), snap.tree},
                                                                  {QStringLiteral("files"), snap.files}})
                                            .toJson(QJsonDocument::Indented)));
            queueSpawnReviewer(root, id, snap.head, snap.tree);
        });
}

void DaemonServer::queueSpawnReviewer(const QString& root, const QString& id, const QString& head,
                                      const QString& tree) {
    if (!m_config) return;
    const QString qdir = queue::queueDir(root);
    auto it = queue::loadItem(qdir, id);
    // Only the review that's starting: not one you stopped meanwhile
    // (queue_decide clears review_pending), nor one already spawned.
    if (!it || it->state != queue::State::Review || queue::reviewerStarted(*it) || it->reviewPending.isEmpty()) return;
    if (!queueCanReview(*it) || !queueReviewTrusted(root, *it)) return queueReviewNotStarting(root, *it);
    taskboard::Task& t = m_tasks[it->task];
    const taskboard::Worker* worker = t.worker(it->workerId);
    const QStringList argv = queue::reviewerArgv(*it, m_config->queueReviewer(), m_config->queueWorker(), cliInstalled);
    if (argv.isEmpty()) return queueReviewNotStarting(root, *it);
    // The worker's evidence folder, read-only (made now for a run from before
    // there was one: a mount needs a folder). Never a link's target.
    // Below its worker, in the queue's tab; else beside another worker
    // there; else it opens the tab (after any other pane opening it now, so
    // it splits beside that one rather than opening a second tab).
    QString splitFrom;
    if (const DaemonSession* s = findSessionByPaneId(worker->paneId); s && !s->exited && !s->paneless && windowForSession(s))
        splitFrom = worker->paneId;
    const QString tab = queueTabKey(root, *it);
    if (splitFrom.isEmpty()) splitFrom = queueTabPane(root, tab);
    QueueRunner& run = m_queues[root];
    if (splitFrom.isEmpty() && run.openingTabs.contains(tab)) {
        // Only for this review's start: not once it's stopped and another
        // round's is pending (that one queues its own head and tree).
        run.tabWaiters[tab] << [this, root, id, head, tree, pending = it->reviewPending] {
            const auto cur = queue::loadItem(queue::queueDir(root), id);
            if (!cur || cur->reviewPending != pending) return;
            queueSpawnReviewer(root, id, head, tree);
        };
        return;
    }
    const bool opensTab = splitFrom.isEmpty();
    if (opensTab) run.openingTabs.insert(tab);
    QString evidence = queue::evidenceDir(qdir, id);
    if (!QDir().mkpath(evidence) || QFileInfo(evidence).isSymLink()) evidence.clear();

    // A fresh round: its verdict comes with queue_verdict.
    it->reviewRound += 1;
    it->reviewPending.clear();
    it->reviewStarted = now(true);
    it->reviewHead = head;
    it->reviewTree = tree;
    it->reviewer.clear();
    it->reviewModel = queue::reviewerModel(argv);
    it->verdict.clear();
    it->verdictText.clear();
    it->followups.clear();
    queue::saveItem(qdir, *it);
    const QString mode = queue::reviewModeName(queue::reviewModeOf(*it, m_config->queueReview()));
    logToTask(t, QStringLiteral("Cortland"), QString(), QStringLiteral("review"),
              QStringLiteral("Checks passed: review %1 of %2 by an agent (%3, review: %4).")
                  .arg(it->reviewRound)
                  .arg(it->id, argv.join(QLatin1Char(' ')), mode));

    QJsonObject spawn{{QStringLiteral("action"), QStringLiteral("task_spawn")},
                      {QStringLiteral("task"), t.id},
                      {QStringLiteral("role"), QStringLiteral("reviewer")},
                      {QStringLiteral("text"), queue::reviewerPart(*it, checksSummary(qdir, *it), evidence)},
                      {QStringLiteral("done_when"), queue::reviewerDoneWhen(*it)},
                      {QStringLiteral("command"), QJsonArray::fromStringList(argv)},
                      {QStringLiteral("brief"), true},
                      {QStringLiteral("worktree"), it->branch},
                      {QStringLiteral("direction"), QStringLiteral("down")},
                      {QStringLiteral("sandbox"), it->sandbox},
                      {QStringLiteral("sandbox_trust"), true},
                      // The worker's evidence, to look at, not change.
                      {QStringLiteral("sandbox_ro"),
                       evidence.isEmpty() ? QJsonArray{taskboard::tasksDir(root, root)}
                                          : QJsonArray{taskboard::tasksDir(root, root), evidence}}};
    if (splitFrom.isEmpty()) {
        spawn[QStringLiteral("new_tab_title")] = queueTabTitle(root, tab);
        spawn[QStringLiteral("cwd")] = root;
    } else {
        spawn[QStringLiteral("split_from")] = splitFrom;
    }
    // The item's worktree, in the queue's repository: never one in whatever
    // folder the (sandboxed) worker it's split beside has moved to.
    spawn[QStringLiteral("worktree_repo")] = root;
    const QString taskId = t.id, started = it->reviewStarted;
    auto* conn = new IpcConnection(
        [this, root, id, taskId, opensTab, started, tab](const QJsonObject& resp) {
            const QJsonObject pane =
                resp.value(QStringLiteral("result")).toObject().value(QStringLiteral("pane")).toObject();
            if (opensTab) queueTabOpened(root, tab, pane.value(QStringLiteral("pane_id")).toString());
            const QString qdir = queue::queueDir(root);
            auto fresh = queue::loadItem(qdir, id);
            if (!fresh || fresh->task != taskId || !queue::reviewerStarted(*fresh) || fresh->reviewStarted != started) {
                // Stopped while its pane opened (you decided, retried or
                // dropped it): the pane it just opened closes too.
                if (!resp.value(QStringLiteral("ok")).toBool()) return;
                const QString paneId = pane.value(QStringLiteral("pane_id")).toString();
                if (m_tasks.contains(taskId)) {
                    taskboard::Task& t = m_tasks[taskId];
                    if (taskboard::Worker* rw = t.worker(pane.value(QStringLiteral("worker")).toString())) {
                        rw->status = QStringLiteral("stopped");
                        logToTask(t, QStringLiteral("Cortland"), taskboard::label(*rw), QStringLiteral("review"),
                                  QStringLiteral("Review stopped: its review ended while its pane opened."));
                        saveTask(t);
                    }
                }
                if (!paneId.isEmpty()) queueClosePane(paneId);
                queueChanged(root);
                return;
            }
            if (!resp.value(QStringLiteral("ok")).toBool()) {
                const QString why = resp.value(QStringLiteral("error")).toString();
                fresh->verdict = queue::verdictName(queue::Verdict::NeedsYou);
                fresh->verdictText = QStringLiteral("The reviewer couldn't start: %1").arg(why);
                fresh->reviewModel.clear();  // no agent reviewed it
                queue::saveItem(qdir, *fresh);
                if (m_tasks.contains(taskId))
                    logToTask(m_tasks[taskId], QStringLiteral("Cortland"), QString(), QStringLiteral("review"),
                              fresh->verdictText);
                queueNeedsYou(root, *fresh, QString(), QStringLiteral("review"), fresh->verdictText);
                return;
            }
            const QString workerId = pane.value(QStringLiteral("worker")).toString();
            // Its verdict may have come first (it can, for a quick one).
            if (fresh->reviewer.isEmpty() && !workerId.isEmpty()) {
                fresh->reviewer = workerId;
                queue::saveItem(qdir, *fresh);
            }
            queueChanged(root);
        },
        this);
    if (!agytrust::isAgyCommand(argv)) {
        handleTask(conn, QStringLiteral("task_spawn"), spawn, QString(), kLeadPrefix + root, nullptr);
        queueChanged(root);
        return;
    }
    queueChanged(root);
    // An agy reviewer: the item's worktree trusted for agy first (whatever the
    // worker was), off the event loop. A review stopped meanwhile closes the
    // pane as it opens (above).
    QPointer<IpcConnection> cptr(conn);
    inBackground(
        this, [root, branch = it->branch, wt = it->worktree] { return trustItemWorktree(root, branch, wt); },
        [this, cptr, spawn, root](const QString& log) {
            if (!log.isEmpty()) qInfo("cortlandd: %s", qPrintable(log));
            if (cptr) handleTask(cptr, QStringLiteral("task_spawn"), spawn, QString(), kLeadPrefix + root, nullptr);
        });
}

void DaemonServer::queueVerdict(IpcConnection* conn, const QJsonObject& r, const QString& callerPane) {
    const QString id = r.value(QStringLiteral("id")).toString().trimmed().toLower();
    taskboard::Worker* w = nullptr;
    taskboard::Task* t = callerPane.isEmpty() ? nullptr : taskOfWorker(callerPane, &w);
    if (!t || !w || !isQueueLead(t->leadPane) || w->role != QLatin1String("reviewer") || t->queueItem != id ||
        latestReviewer(*t) != w) {
        conn->reply(qFail(QStringLiteral("A verdict comes only from the pane of %1's reviewer (the agent Cortland "
                                         "starts to review it once its checks pass)")
                              .arg(id.isEmpty() ? QStringLiteral("the item") : id)));
        return;
    }
    const QString root = queueRootOf(t->leadPane);
    const QString qdir = queue::queueDir(root);
    QString why;
    auto item = queue::loadItem(qdir, id, &why);
    if (!item) return conn->reply(qFail(why));
    if (item->task != t->id || (!item->reviewer.isEmpty() && item->reviewer != w->id))
        return conn->reply(qFail(QStringLiteral("You aren't reviewing %1's current run").arg(id)));
    if (!queue::reviewerStarted(*item))
        return conn->reply(qFail(!item->verdict.isEmpty() && item->state == queue::State::Review
                                     ? QStringLiteral("%1 has its verdict already").arg(id)
                                     : QStringLiteral("%1 isn't waiting for a review (it's %2)")
                                           .arg(id, queue::stateName(item->state))));
    const auto verdict = queue::verdictFromName(r.value(QStringLiteral("verdict")).toString());
    if (!verdict) return conn->reply(qFail(QStringLiteral("The verdict is accept, follow_ups, send_back or needs_you")));
    const QString text = r.value(QStringLiteral("text")).toString().trimmed();
    if (text.isEmpty())
        return conn->reply(qFail(*verdict == queue::Verdict::SendBack
                                     ? QStringLiteral("send_back needs your feedback for the worker")
                                     : QStringLiteral("The verdict needs its text: a sign-off (what you checked, why "
                                                      "it passes), or what the person must decide")));
    if (text.size() > 20000) return conn->reply(qFail(QStringLiteral("Keep the verdict's text under 20000 characters")));
    if (*verdict == queue::Verdict::FollowUps) {
        const QList<queue::Item> items = queue::loadItems(qdir);
        const QStringList added = queue::followupsOf(*item, [&](const QString& fid) -> const queue::Item* {
            for (const queue::Item& x : items)
                if (x.id == fid) return &x;
            return nullptr;
        });
        if (added.isEmpty())
            return conn->reply(qFail(QStringLiteral("follow_ups: add each follow-up first, with cortland-ctl queue add "
                                                    "--fix-of %1 \"<what's left>\", then give the verdict")
                                         .arg(id)));
    }
    // Acted on only if the reviewer left the branch and worktree as they
    // were when its review started.
    QueueRunner& run = m_queues[root];
    if (run.verdicts.contains(id)) return conn->reply(qFail(QStringLiteral("%1 has its verdict already").arg(id)));
    run.verdicts.insert(id);
    const QString by = taskboard::label(*w), workerId = w->id, taskId = t->id;
    const QString worktree = item->worktree, branch = item->branch;
    const QString headBefore = item->reviewHead, treeBefore = item->reviewTree;
    // The review this verdict is for: one stopped and started again meanwhile isn't it.
    const QString started = item->reviewStarted;
    const int round = item->reviewRound;
    const QJsonObject filesBefore =
        QJsonDocument::fromJson(readText(reviewStatePath(qdir, id)).toUtf8()).object().value(QStringLiteral("files")).toObject();
    QPointer<IpcConnection> reply(conn);
    struct Change {
        TreeSnap now;
        int newCommits = 0;
    };
    inBackground(
        this,
        [root, worktree, branch, headBefore, delay = m_queueSnapDelayMs] {
            Change c;
            if (delay > 0) QThread::msleep(delay);
            c.now = snapTree(root, worktree, branch);
            if (!headBefore.isEmpty() && !c.now.head.isEmpty() && c.now.head != headBefore) {
                const Git n = git(root, {QStringLiteral("rev-list"), QStringLiteral("--count"),
                                         headBefore + QStringLiteral("..") + c.now.head});
                if (n.ok) c.newCommits = n.out.trimmed().toInt();
            }
            return c;
        },
        [this, reply, root, id, taskId, workerId, by, headBefore, treeBefore, filesBefore, started, round,
         verdict = *verdict, text](const Change& c) {
            m_queues[root].verdicts.remove(id);
            const QString qdir = queue::queueDir(root);
            auto fresh = queue::loadItem(qdir, id);
            if (!fresh || fresh->task != taskId || !queue::reviewerStarted(*fresh) || fresh->reviewStarted != started ||
                fresh->reviewRound != round) {
                if (reply) reply->reply(qFail(QStringLiteral("%1 isn't waiting for a review any more (you acted first)").arg(id)));
                return;
            }
            if (fresh->reviewer.isEmpty()) fresh->reviewer = workerId;
            QStringList files;
            for (auto i = c.now.files.begin(); i != c.now.files.end(); ++i)
                if (filesBefore.value(i.key()) != i.value()) files << i.key();
            for (auto i = filesBefore.begin(); i != filesBefore.end(); ++i)
                if (!c.now.files.contains(i.key())) files << i.key();
            files.removeDuplicates();
            const QString changed = queue::reviewerChange(headBefore, c.now.head, treeBefore, c.now.tree, c.newCommits, files);
            QJsonObject out;
            if (changed.isEmpty()) {
                out = queueApplyVerdict(root, *fresh, verdict, text, by);
            } else {
                QString reason = changed;
                reason[0] = reason[0].toUpper();
                const QString whole = QStringLiteral("%1, so its verdict (%2) isn't acted on.\n\n%3")
                                          .arg(reason, queue::verdictLabel(queue::verdictName(verdict)), text);
                out = queueApplyVerdict(root, *fresh, queue::Verdict::NeedsYou, whole, by, changed);
                out[QStringLiteral("changed")] = changed;
            }
            if (reply) reply->reply(qOk(out));
        });
}

QJsonObject DaemonServer::queueApplyVerdict(const QString& root, queue::Item& item, queue::Verdict verdict,
                                            const QString& text, const QString& by, const QString& forYou) {
    const QString qdir = queue::queueDir(root);
    const queue::ReviewMode mode = queue::reviewModeOf(item, m_config ? m_config->queueReview() : QString());
    const int maxRounds = m_config ? m_config->queueMaxReviewRounds() : 2;
    const int round = qMax(1, item.reviewRound);
    const QList<queue::Item> items = queue::loadItems(qdir);
    item.verdict = queue::verdictName(verdict);
    item.verdictText = queue::shortReason(text, 2000);
    item.followups = queue::followupsOf(item, [&](const QString& fid) -> const queue::Item* {
        for (const queue::Item& x : items)
            if (x.id == fid) return &x;
        return nullptr;
    });
    queue::saveItem(qdir, item);

    // The follow-ups start as drafts, or ready ([queue] followups).
    QStringList readied;
    // Only on a follow_ups verdict that's acted on: not a reviewer that changed
    // the worktree, nor one that sent it back or left it to you.
    if (m_config && m_config->queueFollowupsReady() && forYou.isEmpty() && verdict == queue::Verdict::FollowUps) {
        const bool hasChecks = repoHasChecks(root, m_config);
        for (const QString& fid : item.followups) {
            auto f = queue::loadItem(qdir, fid);
            if (!f || f->state != queue::State::Draft || !queue::canMarkReady(*f, hasChecks)) continue;
            queue::apply(*f, queue::Event::MarkReady);
            if (queue::saveItem(qdir, *f)) readied << fid;
        }
    }

    // The reviewer's work is done: its verdict in the task, its pane closed.
    taskboard::Task* t = m_tasks.contains(item.task) ? &m_tasks[item.task] : nullptr;
    QString reviewerPane;
    if (t) {
        taskboard::Worker* rw = item.reviewer.isEmpty() ? nullptr : t->worker(item.reviewer);
        if (rw) m_queues[root].reviewNudged.remove(rw->id);  // this review's reminder only
        if (rw) {
            rw->status = QStringLiteral("reviewed");
            reviewerPane = rw->paneId;
        }
        QString line = QStringLiteral("Verdict, review %1 (review: %2): %3.")
                           .arg(round)
                           .arg(queue::reviewModeName(mode), queue::verdictLabel(item.verdict));
        if (!item.followups.isEmpty())
            line += QStringLiteral(" Follow-ups: %1%2.")
                        .arg(item.followups.join(QStringLiteral(", ")),
                             readied.isEmpty() ? QStringLiteral(" (drafts)") : QStringLiteral(" (marked ready)"));
        logToTask(*t, by, QStringLiteral("lead"), QStringLiteral("verdict"), line + QStringLiteral("\n\n") + text);
    }
    if (!reviewerPane.isEmpty())
        QTimer::singleShot(400, this, [this, reviewerPane] { queueClosePane(reviewerPane); });

    // As far as [queue] review lets it go.
    queue::ReviewDecision d = forYou.isEmpty() ? queue::decideReview(verdict, mode, round, maxRounds)
                                               : queue::ReviewDecision{queue::ReviewAction::ForYou, forYou};
    QString acted = QStringLiteral("for_you");
    if (d.action == queue::ReviewAction::SendBack) {
        if (const QString e = queueSendBackItem(root, item, by, text); e.isEmpty()) acted = QStringLiteral("sent_back");
        else d = {queue::ReviewAction::ForYou, e};
    } else if (d.action == queue::ReviewAction::Accept) {
        if (const QString e = queueAcceptItem(root, item, by, text); e.isEmpty()) acted = QStringLiteral("accepted");
        else d = {queue::ReviewAction::ForYou, e};
    }
    const QString workerPane = t && t->worker(item.workerId) ? t->worker(item.workerId)->paneId : QString();
    if (acted == QLatin1String("for_you")) {
        if (t)
            logToTask(*t, QStringLiteral("Cortland"), QString(), QStringLiteral("review"),
                      QStringLiteral("For you: %1.").arg(d.why));
        queueNeedsYou(root, item, workerPane, QStringLiteral("review"),
                      QStringLiteral("Reviewed by agent: %1. %2").arg(queue::verdictLabel(item.verdict), item.verdictText));
    }

    // Its history, whole: the drawer's, and Send back's feedback.
    QJsonArray reviews = readReviews(qdir, item.id);
    QJsonObject entry{{QStringLiteral("round"), round},
                      {QStringLiteral("verdict"), queue::verdictName(verdict)},
                      {QStringLiteral("label"), queue::verdictLabel(queue::verdictName(verdict))},
                      {QStringLiteral("text"), text},
                      {QStringLiteral("by"), by},
                      {QStringLiteral("mode"), queue::reviewModeName(mode)},
                      {QStringLiteral("action"), acted},
                      {QStringLiteral("at"), now()}};
    if (!item.reviewModel.isEmpty()) entry[QStringLiteral("review_model")] = item.reviewModel;
    if (acted == QLatin1String("for_you")) entry[QStringLiteral("why")] = d.why;
    if (!forYou.isEmpty()) entry[QStringLiteral("not_acted_on")] = true;
    if (!item.followups.isEmpty()) entry[QStringLiteral("followups")] = QJsonArray::fromStringList(item.followups);
    if (!readied.isEmpty()) entry[QStringLiteral("readied")] = QJsonArray::fromStringList(readied);
    reviews << entry;
    writeText(reviewsPath(qdir, item.id), QString::fromUtf8(QJsonDocument(reviews).toJson(QJsonDocument::Indented)));
    if (t) saveTask(*t);
    queueChanged(root);
    queueTick(root);

    QJsonObject out{{QStringLiteral("id"), item.id},
                    {QStringLiteral("verdict"), queue::verdictName(verdict)},
                    {QStringLiteral("action"), acted},
                    {QStringLiteral("state"), queue::stateName(item.state)}};
    if (acted == QLatin1String("for_you")) out[QStringLiteral("note")] = QStringLiteral("For the person: %1").arg(d.why);
    if (!item.followups.isEmpty()) out[QStringLiteral("followups")] = QJsonArray::fromStringList(item.followups);
    return out;
}

void DaemonServer::queueStopReview(const QString& root, queue::Item& item, const QString& why) {
    if (m_tasks.contains(item.task)) {
        taskboard::Task& t = m_tasks[item.task];
        // Spawned (its pane may still be opening: it closes when it does,
        // in queueSpawnReviewer). Only starting: there's no reviewer yet,
        // and the latest one is an earlier round's.
        if (taskboard::Worker* rw = queue::reviewerStarted(item) ? latestReviewer(t) : nullptr) {
            m_queues[root].reviewNudged.remove(rw->id);
            rw->status = QStringLiteral("stopped");
            logToTask(t, QStringLiteral("Cortland"), taskboard::label(*rw), QStringLiteral("review"),
                      QStringLiteral("Review stopped: %1.").arg(why));
            queueClosePane(rw->paneId);
        } else {
            logToTask(t, QStringLiteral("Cortland"), QString(), QStringLiteral("review"),
                      QStringLiteral("Review stopped before its reviewer started: %1.").arg(why));
        }
    }
    item.reviewPending.clear();
    item.reviewStarted.clear();
    item.reviewer.clear();
    item.reviewModel.clear();
}

bool DaemonServer::queueCanReview(const queue::Item& item) const {
    if (!m_config || queue::reviewModeOf(item, m_config->queueReview()) == queue::ReviewMode::Off) return false;
    const auto t = m_tasks.constFind(item.task);
    if (t == m_tasks.cend() || t->done) return false;
    return std::any_of(t->workers.cbegin(), t->workers.cend(),
                       [&](const taskboard::Worker& w) { return w.id == item.workerId; });
}

// A reviewer runs only with what you approved (queue::privilegedTrusted):
// review_by or review edited in the file since it started means no agent
// review, and the item is yours, saying why.
bool DaemonServer::queueReviewTrusted(const QString& root, queue::Item& item) {
    QString why;
    if (queue::privilegedTrusted(queue::TrustStore(), root, item, &why)) return true;
    item.reason = QStringLiteral("no agent review: %1").arg(why);
    if (item.reviewPending.isEmpty()) {
        queue::saveItem(queue::queueDir(root), item);
        queueChanged(root);
    }
    return false;
}

void DaemonServer::queueReviewNotStarting(const QString& root, queue::Item& item) {
    if (item.reviewPending.isEmpty()) return;
    item.reviewPending.clear();
    queue::saveItem(queue::queueDir(root), item);
    queueChanged(root);
}

void DaemonServer::queueReviewerEvent(const QString& root, taskboard::Task& t, taskboard::Worker& w,
                                      const QJsonObject& event) {
    const QString qdir = queue::queueDir(root);
    auto item = queue::loadItem(qdir, t.queueItem);
    // Only the current review's reviewer counts; an earlier one's exit
    // (its pane closed after its verdict) doesn't.
    if (!item || item->task != t.id || !queue::reviewerStarted(*item) || latestReviewer(t) != &w ||
        (!item->reviewer.isEmpty() && item->reviewer != w.id))
        return;
    // Its verdict is in, being checked against the worktree (queueVerdict's
    // snapshot): that verdict decides, not an exit or a turn's end meanwhile.
    if (m_queues[root].verdicts.contains(item->id)) return;
    if (item->reviewer.isEmpty()) item->reviewer = w.id;
    const QString type = event.value(QStringLiteral("type")).toString();
    const QString label = taskboard::label(w);
    auto remind = [&](const QString& why) {
        const QString text = QStringLiteral("%1 Give your verdict on %2 with cortland-ctl queue verdict %2 "
                                            "accept|follow_ups|send_back|needs_you \"<text>\".")
                                 .arg(why, item->id);
        w.status = QStringLiteral("working");
        deliverMail(w.paneId, agentmail::wrap(QStringLiteral("Cortland"), text,
                                              {{QStringLiteral("task"), t.id}, {QStringLiteral("kind"), QStringLiteral("review")}}));
        logToTask(t, QStringLiteral("Cortland"), label, QStringLiteral("review"), text);
    };
    if (type == QLatin1String("report")) {
        remind(QStringLiteral("A report isn't a verdict."));
        return;
    }
    if (type == QLatin1String("question")) {
        // What it can't settle is the person's.
        QString question;
        for (auto e = t.log.crbegin(); e != t.log.crend(); ++e)
            if (e->kind == QLatin1String("question") && e->from == label) {
                question = e->text.trimmed();
                break;
            }
        queueApplyVerdict(root, *item, queue::Verdict::NeedsYou,
                          QStringLiteral("The reviewer asks: %1").arg(question.isEmpty() ? QStringLiteral("(no text)") : question),
                          label);
        return;
    }
    if (type == QLatin1String("exit")) {
        const int code = event.value(QStringLiteral("exit_code")).toInt();
        queueApplyVerdict(root, *item, queue::Verdict::NeedsYou,
                          code < 0 ? QStringLiteral("The reviewer ended without a verdict.")
                                   : QStringLiteral("The reviewer exited (code %1) without a verdict.").arg(code),
                          QStringLiteral("Cortland"));
        return;
    }
    if (type == QLatin1String("agent_state")) {
        const QString state = event.value(QStringLiteral("state")).toString();
        QueueRunner& run = m_queues[root];
        if (state == QLatin1String("done")) {
            // Its turn ended without a verdict: once a reminder, then yours.
            if (!run.reviewNudged.contains(w.id)) {
                run.reviewNudged.insert(w.id);
                remind(QStringLiteral("Your turn ended without a verdict."));
            } else {
                queueApplyVerdict(root, *item, queue::Verdict::NeedsYou,
                                  QStringLiteral("The reviewer's turn ended twice without a verdict: read its pane."),
                                  QStringLiteral("Cortland"));
            }
        } else if (state == QLatin1String("ready")) {
            // Still the reviewer's (not in Needs you): it's the prompt in its
            // pane that waits on you, not the item.
            queueNeedsYou(root, *item, w.paneId, QStringLiteral("reviewer_prompt"),
                          QStringLiteral("The reviewer is waiting at a prompt in its pane (%1): answer it there.")
                              .arg(shortIdOf(w.paneId)));
        }
    }
}

// --- The lead (docs/queue.md, "The lead") -------------------------------------------

QString DaemonServer::queueWorkerPane(const queue::Item& item) const {
    if (item.task.isEmpty() || !m_tasks.contains(item.task)) return {};
    for (const taskboard::Worker& w : m_tasks[item.task].workers) {
        if (w.id != item.workerId) continue;
        const DaemonSession* s = findSessionByPaneId(w.paneId);
        return s && !s->exited ? w.paneId : QString();
    }
    return {};
}

void DaemonServer::queueRouteQuestion(const QString& root, queue::Item& item, const QString& workerPane,
                                      const QString& question) {
    const QString qdir = queue::queueDir(root);
    const QString leadPane = queue::leadOf(item);
    const DaemonSession* s = leadPane.isEmpty() ? nullptr : findSessionByPaneId(leadPane);
    queue::LeadPane lp;
    lp.live = s && !s->exited && leadPane != workerPane;
    lp.agent = lp.live && s->runsAgent();
    if (!lp.live) lp.sameConversation = queueSameConversation(item, workerPane);
    const queue::LeadRoute route = queue::routeQuestion(item, lp);
    if (!route.toLead) {
        if (!route.why.isEmpty()) {
            item.leadNote = route.why;
            queue::saveItem(qdir, item);
            appendAnswer(qdir, item.id,
                         {{QStringLiteral("by"), QStringLiteral("Cortland")}, {QStringLiteral("kind"), QStringLiteral("fallback")},
                          {QStringLiteral("text"), route.why}, {QStringLiteral("question"), question}});
            if (m_tasks.contains(item.task))
                logToTask(m_tasks[item.task], QStringLiteral("Cortland"), QStringLiteral("you"), QStringLiteral("note"),
                          route.why + QLatin1Char('.'));
        }
        queueNeedsYou(root, item, workerPane);
        return;
    }
    if (!route.movedTo.isEmpty()) queueMoveLead(root, item, route.movedTo, question);
    const QString askPane = queue::leadOf(item);
    // The lead's turn: no card, no notification; the item says so.
    item.leadAsked = now();
    queue::saveItem(qdir, item);
    QList<QPair<QString, QString>> attrs{{QStringLiteral("queue"), item.id}, {QStringLiteral("kind"), QStringLiteral("question")}};
    if (!item.task.isEmpty()) attrs.prepend({QStringLiteral("task"), item.task});
    deliverMail(askPane, agentmail::wrap(senderLabel(workerPane), queue::leadQuestion(item, question), attrs));
    if (m_tasks.contains(item.task))
        logToTask(m_tasks[item.task], QStringLiteral("Cortland"), QStringLiteral("lead"), QStringLiteral("note"),
                  QStringLiteral("The question went to the stack's lead (pane %1) first.").arg(shortIdOf(askPane)));
    if (m_queueClock && !m_queueClock->isActive()) m_queueClock->start();
    queueChanged(root);
}

void DaemonServer::queueRecordLeadConversation(const QString& leadPane, QString& conversation,
                                               QString& workspace) const {
    // Cortland's own: what it launched the pane with; else what the lead's
    // own telemetry says its transcript is. The lead is who it says it is
    // here; another pane takes over only by its launch (queueSameConversation).
    conversation.clear();
    workspace.clear();
    const QString pane = leadPane.trimmed();
    if (pane.isEmpty() || pane.compare(QLatin1String(queue::kNoLead), Qt::CaseInsensitive) == 0) return;
    const DaemonSession* s = findSessionByPaneId(pane);
    if (!s || s->exited) return;
    QStringList argv;
    for (const QJsonValue& v : s->meta.value(QStringLiteral("argv")).toArray()) argv << v.toString();
    conversation = queue::launchConversation(argv);
    if (conversation.isEmpty()) conversation = queue::transcriptConversation(s->logPath);
    if (!conversation.isEmpty() && s->isSandboxed()) workspace = s->sandboxRoot();
}

QStringList DaemonServer::queueSameConversation(const queue::Item& item, const QString& workerPane) const {
    QStringList out;
    if (item.leadConversation.isEmpty()) return out;
    const QString old = queue::leadOf(item);
    for (const DaemonSession* s : m_sessions) {
        if (!s || s->exited || !s->runsAgent()) continue;
        const QString pane = s->paneId();
        if (pane.isEmpty() || pane == old || pane == workerPane || out.contains(pane)) continue;
        // A worker's or reviewer's pane (of any task) never leads.
        if (taskOfWorkerConst(pane)) continue;
        // A sandboxed lead's conversation stays in its workspace.
        if (!item.leadWorkspace.isEmpty() && (!s->isSandboxed() || s->sandboxRoot() != item.leadWorkspace)) continue;
        // Only what Cortland launched the pane with counts, never what the
        // pane reports about itself.
        QStringList argv;
        for (const QJsonValue& v : s->meta.value(QStringLiteral("argv")).toArray()) argv << v.toString();
        if (queue::launchConversation(argv) == item.leadConversation) out << pane;
    }
    return out;
}

void DaemonServer::queueMoveLead(const QString& root, queue::Item& item, const QString& to, const QString& question) {
    const QString qdir = queue::queueDir(root);
    const QString from = queue::leadOf(item);
    auto rebind = [&](queue::Item& x) {
        if (queue::leadOf(x) != from) return false;
        x.lead = to;
        return true;
    };
    rebind(item);
    queue::saveItem(qdir, item);
    // The stack and its unfinished items that had the same lead.
    if (!item.stack.isEmpty()) {
        if (auto st = queue::loadStack(qdir, item.stack); st && st->lead.trimmed() == from) {
            st->lead = to;
            queue::saveStack(qdir, *st);
        }
        for (queue::Item& x : queue::loadItems(qdir)) {
            if (x.id == item.id || x.stack != item.stack) continue;
            if (x.state == queue::State::Done || x.state == queue::State::Dropped) continue;
            if (rebind(x)) queue::saveItem(qdir, x);
        }
    }
    const QString text = queue::leadMovedText(shortIdOf(from), shortIdOf(to));
    appendAnswer(qdir, item.id,
                 {{QStringLiteral("by"), QStringLiteral("Cortland")}, {QStringLiteral("kind"), QStringLiteral("lead_moved")},
                  {QStringLiteral("text"), text}, {QStringLiteral("question"), question},
                  {QStringLiteral("from"), from}, {QStringLiteral("to"), to}});
    if (m_tasks.contains(item.task))
        logToTask(m_tasks[item.task], QStringLiteral("Cortland"), QStringLiteral("lead"), QStringLiteral("note"),
                  text);
}

void DaemonServer::queueLeadFallback(const QString& root, queue::Item& item, const QString& note, const QString& kind,
                                     const QString& by, const QString& text) {
    const QString qdir = queue::queueDir(root);
    item.leadAsked.clear();
    item.leadNote = note;
    queue::saveItem(qdir, item);
    appendAnswer(qdir, item.id,
                 {{QStringLiteral("by"), by}, {QStringLiteral("kind"), kind},
                  {QStringLiteral("text"), text.isEmpty() ? note : text}});
    if (m_tasks.contains(item.task))
        logToTask(m_tasks[item.task], by == QLatin1String("lead") ? QStringLiteral("lead") : QStringLiteral("Cortland"),
                  QStringLiteral("you"), kind == QLatin1String("escalate") ? QStringLiteral("escalate") : QStringLiteral("note"),
                  text.isEmpty() ? note + QLatin1Char('.') : text);
    queueNeedsYou(root, item, queueWorkerPane(item));
}

void DaemonServer::queueLeadReply(IpcConnection* conn, const QString& action, const QJsonObject& r,
                                  const QString& callerPane) {
    const bool answer = action == QLatin1String("queue_answer");
    const QString id = r.value(QStringLiteral("id")).toString().trimmed().toLower();
    const QString text = r.value(QStringLiteral("text")).toString().trimmed();
    if (!queue::isItemId(id)) return conn->reply(qFail(QStringLiteral("queue %1 needs an item id (q…)").arg(answer ? "answer" : "escalate")));
    if (text.isEmpty())
        return conn->reply(qFail(answer ? QStringLiteral("queue answer needs the answer for the worker")
                                        : QStringLiteral("queue escalate needs why it's the person's to decide")));
    if (text.size() > 20000) return conn->reply(qFail(QStringLiteral("Keep it under 20000 characters")));
    // The item, in whichever queue it's in, led by the caller's pane: a
    // queue this cortlandd has loaded, one an open queue task names, else
    // the caller's own repository (right after a restart, nothing may have
    // loaded it yet).
    auto ledHere = [id, callerPane](const QString& root) -> std::optional<queue::Item> {
        if (root.isEmpty() || callerPane.isEmpty()) return std::nullopt;
        auto it = queue::loadItem(queue::queueDir(root), id);
        if (it && queue::leadOf(*it).compare(callerPane, Qt::CaseInsensitive) == 0) return it;
        return std::nullopt;
    };
    QStringList roots = m_queues.keys();
    for (const taskboard::Task& t : std::as_const(m_tasks))
        if (const QString root = queueRootOf(t.leadPane); !t.done && !root.isEmpty() && !roots.contains(root)) roots << root;
    for (const QString& root : roots)
        if (auto item = ledHere(root)) return queueLeadReplyIn(conn, action, id, text, root, *item);
    const DaemonSession* caller = callerPane.isEmpty() ? nullptr : findSessionByPaneId(callerPane);
    // A sandboxed pane's queue is its workspace's, as for every queue action.
    const QString cwd = !caller || caller->exited ? QString()
                        : conn->restricted()      ? caller->sandboxRoot()
                                                  : caller->currentCwd();
    auto refuse = [id](IpcConnection* c) {
        c->reply(qFail(QStringLiteral("Only %1's lead answers or escalates its questions, from its own pane "
                                      "(the planning agent's pane that added it)")
                           .arg(id)));
    };
    if (!cwd.startsWith(QLatin1Char('/'))) return refuse(conn);
    QPointer<IpcConnection> c(conn);
    inBackground(this, [cwd] { return mainRoot(cwd); }, [this, c, action, id, text, refuse, ledHere](const QString& root) {
        if (!c || c->closed()) return;
        if (auto item = ledHere(root)) return queueLeadReplyIn(c, action, id, text, root, *item);
        refuse(c);
    });
}

void DaemonServer::queueLeadReplyIn(IpcConnection* conn, const QString& action, const QString& id, const QString& text,
                                    const QString& root, queue::Item found) {
    const bool answer = action == QLatin1String("queue_answer");
    // Its queue, loaded if it wasn't: watched, timed, and recovered.
    if (!m_queues.contains(root)) queueWatch(root);
    std::optional<queue::Item> item = std::move(found);
    if (item->state != queue::State::Blocked || queue::blockedKind(*item) != QLatin1String("question"))
        return conn->reply(qFail(QStringLiteral("%1 isn't waiting on a question (it's %2)").arg(id, queue::stateName(item->state))));
    if (item->leadAsked.isEmpty())
        return conn->reply(qFail(QStringLiteral("%1's question is the person's now (%2)")
                                     .arg(id, item->leadNote.isEmpty() ? QStringLiteral("it went to them") : item->leadNote)));
    const QString qdir = queue::queueDir(root);
    const QString question = m_tasks.contains(item->task) ? [&] {
        const auto& log = m_tasks[item->task].log;
        for (auto e = log.crbegin(); e != log.crend(); ++e)
            if (e->kind == QLatin1String("question")) return e->text;
        return item->reason;
    }() : item->reason;
    if (!answer) {
        queueLeadFallback(root, *item, QStringLiteral("The lead escalated: %1").arg(queue::shortReason(text, 300)),
                          QStringLiteral("escalate"), QStringLiteral("lead"), text);
        return conn->reply(qOk({{QStringLiteral("id"), id}, {QStringLiteral("escalated"), true},
                                {QStringLiteral("note"), QStringLiteral("It's the person's now, with your note")}}));
    }
    const QString pane = queueWorkerPane(*item);
    if (pane.isEmpty())
        return conn->reply(qFail(QStringLiteral("%1's worker isn't running any more").arg(id)));
    taskboard::Task& t = m_tasks[item->task];
    const taskboard::Worker* w = t.worker(item->workerId);
    // As the person's answer box sends it: to the worker's input, logged, and
    // the item running again.
    deliverMail(pane, agentmail::wrap(QStringLiteral("lead"), text,
                                      {{QStringLiteral("task"), t.id}, {QStringLiteral("kind"), QStringLiteral("answer")}}));
    logToTask(t, QStringLiteral("lead"), w ? taskboard::label(*w) : QStringLiteral("worker"), QStringLiteral("answer"), text);
    appendAnswer(qdir, id,
                 {{QStringLiteral("by"), QStringLiteral("lead")}, {QStringLiteral("kind"), QStringLiteral("answer")},
                  {QStringLiteral("text"), text}, {QStringLiteral("question"), question}});
    queueMessaged(pane);
    queueChanged(root);
    conn->reply(qOk({{QStringLiteral("id"), id}, {QStringLiteral("answered"), true}}));
}

// --- Ask an agent (docs/queue.md, "Ask an agent") ------------------------------------

QPair<QString, QString> DaemonServer::queueOpenQuestion(const queue::Item& item) const {
    if (item.task.isEmpty() || !m_tasks.contains(item.task)) return {};
    const auto& log = m_tasks[item.task].log;
    for (auto e = log.crbegin(); e != log.crend(); ++e)
        if (e->kind == QLatin1String("question"))
            return {e->text, e->at.toUTC().toString(Qt::ISODateWithMs)};
    return {};
}

QJsonObject DaemonServer::queueCurrentDraft(const QString& qdir, const queue::Item& item) const {
    // Only while the item waits on the question it's for, and that question
    // is yours (the lead isn't answering it).
    if (item.state != queue::State::Blocked || queue::blockedKind(item) != QLatin1String("question") ||
        !item.leadAsked.isEmpty())
        return {};
    const QJsonObject d = readDraft(qdir, item.id);
    if (d.isEmpty() || d.value(QStringLiteral("task")).toString() != item.task) return {};
    const QString at = queueOpenQuestion(item).second;
    if (at.isEmpty() || d.value(QStringLiteral("question_at")).toString() != at) return {};
    return d;
}

QJsonObject DaemonServer::queueDraftJson(const QString& qdir, const queue::Item& item) const {
    const QJsonObject d = queueCurrentDraft(qdir, item);
    if (d.isEmpty()) return {};
    QJsonObject out{{QStringLiteral("by"), d.value(QStringLiteral("by")).toString()},
                    {QStringLiteral("asked_at"), d.value(QStringLiteral("asked_at")).toString()}};
    if (draftIsIn(d)) {
        out[QStringLiteral("state")] = QStringLiteral("in");
        for (const char* k : {"text", "why", "yours", "at"})
            if (d.contains(QLatin1String(k))) out[QLatin1String(k)] = d.value(QLatin1String(k));
        return out;
    }
    const QString pane = d.value(QStringLiteral("pane")).toString();
    const DaemonSession* s = pane.isEmpty() ? nullptr : findSessionByPaneId(pane);
    // Still opening, or its pane open: asking. Its pane closed with no draft: gone.
    out[QStringLiteral("state")] = pane.isEmpty() || (s && !s->exited) ? QStringLiteral("asking") : QStringLiteral("gone");
    return out;
}

void DaemonServer::queueEndDraft(const QString& qdir, const queue::Item& item) {
    const QJsonObject d = readDraft(qdir, item.id);
    if (d.isEmpty()) return;
    QFile::remove(draftPath(qdir, item.id));
    QDir(draftDir(qdir, item.id)).removeRecursively();
    if (!d.value(QStringLiteral("opened")).toBool()) return;
    const QString pane = d.value(QStringLiteral("pane")).toString();
    const QString task = d.value(QStringLiteral("task")).toString();
    if (m_tasks.contains(task))
        if (taskboard::Worker* w = m_tasks[task].worker(d.value(QStringLiteral("worker")).toString());
            w && w->status != QLatin1String("done")) {
            w->status = QStringLiteral("done");
            saveTask(m_tasks[task]);
        }
    if (const DaemonSession* s = pane.isEmpty() ? nullptr : findSessionByPaneId(pane); s && !s->exited) queueClosePane(pane);
}

void DaemonServer::queueAskAgent(IpcConnection* conn, const QString& root, queue::Item item) {
    const QString qdir = queue::queueDir(root);
    const QString id = item.id;
    if (item.state != queue::State::Blocked || queue::blockedKind(item) != QLatin1String("question"))
        return conn->reply(qFail(QStringLiteral("%1 isn't waiting on a question (it's %2)").arg(id, queue::stateName(item.state))));
    if (!item.leadAsked.isEmpty())
        return conn->reply(qFail(QStringLiteral("The lead has %1's question: it answers it, or hands it to you").arg(id)));
    const QString workerPane = queueWorkerPane(item);
    if (workerPane.isEmpty())
        return conn->reply(qFail(QStringLiteral("%1's worker isn't running any more: retry it instead").arg(id)));
    const auto [question, questionAt] = queueOpenQuestion(item);
    if (question.trimmed().isEmpty() || questionAt.isEmpty())
        return conn->reply(qFail(QStringLiteral("%1's question isn't in its task file").arg(id)));
    if (const QJsonObject cur = queueDraftJson(qdir, item); cur.value(QStringLiteral("state")).toString() == QLatin1String("asking"))
        return conn->reply(qFail(QStringLiteral("Already asked %1: its draft comes into the answer box")
                                     .arg(cur.value(QStringLiteral("by")).toString() == QLatin1String("lead")
                                              ? QStringLiteral("the lead")
                                              : cur.value(QStringLiteral("by")).toString())));
    queueEndDraft(qdir, item);  // an earlier request: its pane closes

    queue::DraftContext ctx;
    ctx.answers = readAnswers(qdir, id);
    ctx.question = question;
    ctx.why = item.leadNote;
    QJsonObject record{{QStringLiteral("task"), item.task}, {QStringLiteral("question_at"), questionAt},
                       {QStringLiteral("asked_at"), now(true)}};
    taskboard::Task& t = m_tasks[item.task];

    // The stack's lead, when its pane (or the one its conversation moved to,
    // as for a question) is live and runs an agent.
    if (const QString lead = queue::leadOf(item); !lead.isEmpty()) {
        const DaemonSession* s = findSessionByPaneId(lead);
        queue::LeadPane lp;
        lp.live = s && !s->exited && lead != workerPane;
        lp.agent = lp.live && s->runsAgent();
        if (!lp.live) lp.sameConversation = queueSameConversation(item, workerPane);
        const queue::LeadRoute route = queue::routeQuestion(item, lp);
        if (route.toLead) {
            if (!route.movedTo.isEmpty()) queueMoveLead(root, item, route.movedTo, question);
            const QString pane = queue::leadOf(item);
            record[QStringLiteral("pane")] = pane;
            record[QStringLiteral("by")] = QStringLiteral("lead");
            record[QStringLiteral("opened")] = false;
            writeDraft(qdir, id, record);
            deliverMail(pane, agentmail::wrap(QStringLiteral("the person"), queue::draftAskLead(item, ctx),
                                              {{QStringLiteral("task"), t.id},
                                               {QStringLiteral("queue"), id},
                                               {QStringLiteral("kind"), QStringLiteral("draft")}}));
            logToTask(t, QStringLiteral("you"), QStringLiteral("lead"), QStringLiteral("note"),
                      QStringLiteral("Asked the stack's lead (pane %1) to draft the answer to the worker's question.")
                          .arg(shortIdOf(pane)));
            queueChanged(root);
            return conn->reply(qOk({{QStringLiteral("id"), id}, {QStringLiteral("asked"), QStringLiteral("lead")},
                                    {QStringLiteral("pane"), pane}}));
        }
    }

    // Else a new agent pane: [queue]'s worker, sandboxed, in the item's
    // worktree, with the brief in a file it can read.
    if (!m_config) return conn->reply(qFail(QStringLiteral("No configuration")));
    QStringList argv = QProcess::splitCommand(m_config->queueWorker().trimmed());
    if (argv.isEmpty()) return conn->reply(qFail(QStringLiteral("No worker command to ask ([queue] worker)")));
    if (!item.stack.isEmpty())
        if (const auto st = queue::loadStack(qdir, item.stack)) {
            ctx.stackTitle = st->title;
            ctx.stackIntro = st->body;
            for (const QString& iid : st->items) {
                if (iid == id) break;
                const auto x = queue::loadItem(qdir, iid);
                if (!x || x->state == queue::State::Dropped) continue;
                ctx.earlier << queue::DraftPhase{x->id, x->title, x->body, readText(queue::reportPath(qdir, x->id))};
            }
        }
    const QString dir = draftDir(qdir, id);
    const QString brief = QDir(dir).filePath(QStringLiteral("brief.md"));
    if (!QDir().mkpath(dir) || QFileInfo(dir).isSymLink() || !writeText(brief, queue::draftBrief(item, ctx)))
        return conn->reply(qFail(QStringLiteral("Couldn't write the brief in %1").arg(dir)));
    argv << queue::draftPrompt(id, brief);
    const QString by = queue::shortWorker(m_config->queueWorker());
    record[QStringLiteral("pane")] = QString();
    record[QStringLiteral("by")] = by.isEmpty() ? QStringLiteral("agent") : by;
    record[QStringLiteral("opened")] = true;
    writeDraft(qdir, id, record);

    // Below the worker's pane, else beside another queue pane, else a tab.
    QString splitFrom;
    if (const DaemonSession* s = findSessionByPaneId(workerPane); s && !s->exited && !s->paneless && windowForSession(s))
        splitFrom = workerPane;
    const QString tab = queueTabKey(root, item);
    if (splitFrom.isEmpty()) splitFrom = queueTabPane(root, tab);
    QJsonObject spawn{{QStringLiteral("action"), QStringLiteral("task_spawn")},
                      {QStringLiteral("task"), t.id},
                      {QStringLiteral("role"), QStringLiteral("drafter")},
                      {QStringLiteral("text"),
                       QStringLiteral("Draft the person's answer to %1's open question (Ask an agent); its brief is %2.")
                           .arg(id, brief)},
                      {QStringLiteral("command"), QJsonArray::fromStringList(argv)},
                      {QStringLiteral("brief"), false},
                      {QStringLiteral("worktree"), item.branch},
                      {QStringLiteral("worktree_repo"), root},
                      {QStringLiteral("direction"), QStringLiteral("down")},
                      {QStringLiteral("sandbox"), true},
                      {QStringLiteral("sandbox_trust"), true},
                      {QStringLiteral("sandbox_ro"), QJsonArray{dir}}};
    // Opens the item's queue tab when none is there. If another pane is
    // opening it right now, this one opens its own rather than waiting (the
    // person is waiting on the reply); only the first opener marks the tab.
    bool opensTab = false;
    if (splitFrom.isEmpty()) {
        spawn[QStringLiteral("new_tab_title")] = queueTabTitle(root, tab);
        spawn[QStringLiteral("cwd")] = root;
        QueueRunner& run = m_queues[root];
        opensTab = !run.openingTabs.contains(tab);
        if (opensTab) run.openingTabs.insert(tab);
    } else {
        spawn[QStringLiteral("split_from")] = splitFrom;
    }
    const QString askedAt = record.value(QStringLiteral("asked_at")).toString(), taskId = t.id;
    QPointer<IpcConnection> c(conn);
    auto* spawned = new IpcConnection(
        [this, c, root, id, askedAt, taskId, opensTab, tab, by](const QJsonObject& resp) {
            const QJsonObject pane = resp.value(QStringLiteral("result")).toObject().value(QStringLiteral("pane")).toObject();
            const QString paneId = pane.value(QStringLiteral("pane_id")).toString();
            if (opensTab) queueTabOpened(root, tab, paneId);
            const QString qdir = queue::queueDir(root);
            QJsonObject d = readDraft(qdir, id);
            const bool ours = d.value(QStringLiteral("asked_at")).toString() == askedAt;
            if (!resp.value(QStringLiteral("ok")).toBool()) {
                if (ours) {
                    QFile::remove(draftPath(qdir, id));
                    QDir(draftDir(qdir, id)).removeRecursively();
                    queueChanged(root);
                }
                if (c && !c->closed())
                    c->reply(qFail(QStringLiteral("Couldn't open an agent's pane: %1").arg(resp.value(QStringLiteral("error")).toString())));
                return;
            }
            if (!ours) {
                // Answered (or asked again) while its pane opened: it closes.
                if (!paneId.isEmpty()) queueClosePane(paneId);
                if (c && !c->closed()) c->reply(qFail(QStringLiteral("%1 doesn't wait on that question any more").arg(id)));
                return;
            }
            d[QStringLiteral("pane")] = paneId;
            d[QStringLiteral("worker")] = pane.value(QStringLiteral("worker")).toString();
            writeDraft(qdir, id, d);
            if (m_tasks.contains(taskId))
                logToTask(m_tasks[taskId], QStringLiteral("you"), pane.value(QStringLiteral("worker")).toString(),
                          QStringLiteral("note"),
                          QStringLiteral("Asked an agent (%1, pane %2) to draft the answer to the worker's question.")
                              .arg(by, shortIdOf(paneId)));
            queueChanged(root);
            if (c && !c->closed())
                c->reply(qOk({{QStringLiteral("id"), id}, {QStringLiteral("asked"), by}, {QStringLiteral("pane"), paneId}}));
        },
        this);
    queueChanged(root);
    if (!agytrust::isAgyCommand(argv)) {
        handleTask(spawned, QStringLiteral("task_spawn"), spawn, QString(), kLeadPrefix + root, nullptr);
        return;
    }
    // An agy drafter: the item's worktree trusted for agy first, off the event loop.
    QPointer<IpcConnection> sptr(spawned);
    inBackground(
        this, [root, branch = item.branch, wt = item.worktree] { return trustItemWorktree(root, branch, wt); },
        [this, sptr, spawn, root](const QString& log) {
            if (!log.isEmpty()) qInfo("cortlandd: %s", qPrintable(log));
            if (sptr) handleTask(sptr, QStringLiteral("task_spawn"), spawn, QString(), kLeadPrefix + root, nullptr);
        });
}

void DaemonServer::queueDraft(IpcConnection* conn, const QJsonObject& r, const QString& callerPane, bool restricted) {
    const QString id = r.value(QStringLiteral("id")).toString().trimmed().toLower();
    if (!queue::isItemId(id)) return conn->reply(qFail(QStringLiteral("queue draft needs an item id (q…)")));
    const QString text = r.value(QStringLiteral("text")).toString().trimmed();
    const QString why = r.value(QStringLiteral("why")).toString().trimmed();
    const QString yours = r.value(QStringLiteral("yours")).toString().trimmed();
    if (text.isEmpty() == yours.isEmpty())
        return conn->reply(qFail(QStringLiteral("queue draft needs the answer with --why, or --yours with why it's the "
                                                "person's: one of them")));
    if (!text.isEmpty() && why.isEmpty())
        return conn->reply(qFail(QStringLiteral("queue draft needs --why: one or two lines on what settles it")));
    if (text.size() > 20000 || why.size() > 4000 || yours.size() > 4000)
        return conn->reply(qFail(QStringLiteral("Keep the answer under 20000 characters, and --why or --yours under 4000")));
    // The item whose draft request names the caller's pane: in a queue this
    // cortlandd has loaded, one an open queue task names, else the caller's
    // own repository.
    auto askedHere = [this, id, callerPane](const QString& root) -> std::optional<QPair<queue::Item, QJsonObject>> {
        if (root.isEmpty() || callerPane.isEmpty()) return std::nullopt;
        const QString qdir = queue::queueDir(root);
        const QJsonObject d = readDraft(qdir, id);
        if (d.value(QStringLiteral("pane")).toString().compare(callerPane, Qt::CaseInsensitive) != 0) return std::nullopt;
        auto it = queue::loadItem(qdir, id);
        if (!it) return std::nullopt;
        return QPair<queue::Item, QJsonObject>{*it, d};
    };
    QStringList roots = m_queues.keys();
    for (const taskboard::Task& t : std::as_const(m_tasks))
        if (const QString root = queueRootOf(t.leadPane); !t.done && !root.isEmpty() && !roots.contains(root)) roots << root;
    for (const QString& root : roots)
        if (auto found = askedHere(root)) return queueDraftIn(conn, r, root, found->first, found->second);
    auto refuse = [id](IpcConnection* c) {
        c->reply(qFail(QStringLiteral("Only the pane Cortland asked to draft %1's answer sends its draft").arg(id)));
    };
    const DaemonSession* caller = callerPane.isEmpty() ? nullptr : findSessionByPaneId(callerPane);
    const QString cwd = !caller || caller->exited ? QString() : restricted ? caller->sandboxRoot() : caller->currentCwd();
    if (!cwd.startsWith(QLatin1Char('/'))) return refuse(conn);
    QPointer<IpcConnection> c(conn);
    inBackground(this, [cwd] { return mainRoot(cwd); }, [this, c, r, refuse, askedHere](const QString& root) {
        if (!c || c->closed()) return;
        if (auto found = askedHere(root)) return queueDraftIn(c, r, root, found->first, found->second);
        refuse(c);
    });
}

void DaemonServer::queueDraftIn(IpcConnection* conn, const QJsonObject& r, const QString& root, queue::Item item,
                                QJsonObject record) {
    if (!m_queues.contains(root)) queueWatch(root);
    const QString qdir = queue::queueDir(root);
    const QString id = item.id;
    if (queueCurrentDraft(qdir, item).isEmpty())
        return conn->reply(qFail(QStringLiteral("%1 doesn't wait on the question you were asked about any more (it's %2)")
                                     .arg(id, queue::stateName(item.state))));
    if (draftIsIn(record))
        return conn->reply(qFail(QStringLiteral("Your draft for %1 is in already: the person has it").arg(id)));
    const QString text = r.value(QStringLiteral("text")).toString().trimmed();
    const QString yours = r.value(QStringLiteral("yours")).toString().trimmed();
    if (!text.isEmpty()) {
        record[QStringLiteral("text")] = text;
        record[QStringLiteral("why")] = r.value(QStringLiteral("why")).toString().trimmed();
    } else {
        record[QStringLiteral("yours")] = yours;
    }
    record[QStringLiteral("at")] = now(true);
    writeDraft(qdir, id, record);
    const QString by = record.value(QStringLiteral("by")).toString();
    if (m_tasks.contains(item.task))
        logToTask(m_tasks[item.task], by == QLatin1String("lead") ? QStringLiteral("lead") : by, QStringLiteral("you"),
                  QStringLiteral("note"),
                  text.isEmpty() ? QStringLiteral("Drafted for the person: it's theirs to decide. %1").arg(yours)
                                 : QStringLiteral("Drafted for the person's answer: %1").arg(text));
    queueChanged(root);
    conn->reply(qOk({{QStringLiteral("id"), id},
                     {QStringLiteral("drafted"), true},
                     {QStringLiteral("note"), QStringLiteral("It's in the person's answer box; they edit it and send it. "
                                                             "The worker doesn't get it from you.")}}));
    // A pane Cortland opened for it is done: it closes, after its reply.
    if (record.value(QStringLiteral("opened")).toBool()) {
        const QString pane = record.value(QStringLiteral("pane")).toString();
        const QString task = record.value(QStringLiteral("task")).toString();
        if (m_tasks.contains(task))
            if (taskboard::Worker* w = m_tasks[task].worker(record.value(QStringLiteral("worker")).toString())) {
                w->status = QStringLiteral("done");
                saveTask(m_tasks[task]);
            }
        QTimer::singleShot(300, this, [this, pane] {
            if (const DaemonSession* s = findSessionByPaneId(pane); s && !s->exited) queueClosePane(pane);
        });
    }
}

void DaemonServer::queueDraftSent(const QString& workerPane, const QString& id, const QString& text) {
    const QString root = queueRootOf(m_parentOf.value(workerPane));
    if (root.isEmpty()) return;
    taskboard::Worker* w = nullptr;
    taskboard::Task* t = taskOfWorker(workerPane, &w);
    if (!t || !w || w->role != id) return;
    const QString qdir = queue::queueDir(root);
    const auto item = queue::loadItem(qdir, id);
    if (!item || item->task != t->id) return;
    const QJsonObject d = queueCurrentDraft(qdir, *item);
    if (!d.contains(QStringLiteral("text"))) return;
    appendAnswer(qdir, id,
                 {{QStringLiteral("by"), QStringLiteral("you")},
                  {QStringLiteral("kind"), QStringLiteral("answer")},
                  {QStringLiteral("text"), text.trimmed()},
                  {QStringLiteral("question"), queueOpenQuestion(*item).first},
                  {QStringLiteral("drafted_by"), d.value(QStringLiteral("by")).toString()}});
}

}  // namespace cortlandd
