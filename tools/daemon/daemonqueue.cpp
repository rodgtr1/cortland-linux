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
#include "daemonqueue_p.h"

#include "agentmail.h"
#include "agytrust.h"
#include "agentstate.h"
#include "config.h"
#include "gitservice.h"
#include "headlessvt.h"
#include "ptyprocess.h"
#include "ipcserver.h"
#include "panenames.h"
#include "sandbox.h"
#include "queue.h"
#include "riskscan.h"
#include "taskboard.h"
#include "verify.h"
#include "worktrees.h"

#include <QCoreApplication>
#include <QDateTime>
#include <QDir>
#include <QElapsedTimer>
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

// git and gh, off the event loop only: each run on the event loop's thread is
// counted (DaemonServer::queueGitOnMainThreadForTest) and warned about.
std::atomic<int> gitOnMainThread{0};
// Every git run, by subcommand (DaemonServer::queueGitRunsForTest).
QMutex gitRunsMutex;
QHash<QString, int> gitRuns;
std::atomic<int> ghTimeoutForTest{0};
void offTheEventLoop(const char* what, const QStringList& args) {
    const QCoreApplication* app = QCoreApplication::instance();
    if (!app || QThread::currentThread() != app->thread()) return;
    ++gitOnMainThread;
    qWarning("cortlandd: %s %s ran on the event loop", what, qPrintable(args.join(QLatin1Char(' '))));
}

}  // namespace

namespace daemonqueue {

const QString kLeadPrefix = QStringLiteral("queue:");

QJsonObject qOk(const QJsonObject& result) {
    QJsonObject r{{QStringLiteral("ok"), true}};
    if (!result.isEmpty()) r[QStringLiteral("result")] = result;
    return r;
}

QJsonObject qFail(const QString& error) { return {{QStringLiteral("ok"), false}, {QStringLiteral("error"), error}}; }

QString now(bool ms) {
    return QDateTime::currentDateTimeUtc().toString(ms ? QStringLiteral("yyyy-MM-dd'T'HH:mm:ss.zzz'Z'")
                                                      : QStringLiteral("yyyy-MM-dd'T'HH:mm:ss'Z'"));
}

// "30 minutes", "60 s", "500 ms".
static QString durationText(int ms) {
    if (ms >= 120000 && ms % 60000 == 0) return QStringLiteral("%1 minutes").arg(ms / 60000);
    if (ms >= 1000 && ms % 1000 == 0) return QStringLiteral("%1 s").arg(ms / 1000);
    return QStringLiteral("%1 ms").arg(ms);
}

// False, with why in `refusal`: where a sandboxed agent has worked, git
// couldn't be kept from running what it supplied (gitguard.h).
static bool startGit(QProcess& p, const QString& dir, const QStringList& args, Fetch fetch, QString* refusal) {
    offTheEventLoop("git", args);
    {
        const QMutexLocker lock(&gitRunsMutex);
        ++gitRuns[args.value(0)];
    }
    const gitguard::Guard guard = gitguard::forCommand(dir, args);
    *refusal = guard.refusal;
    if (!refusal->isEmpty()) return false;
    p.setWorkingDirectory(dir);
    QProcessEnvironment env = QProcessEnvironment::systemEnvironment();
    env.insert(QStringLiteral("GIT_TERMINAL_PROMPT"), QStringLiteral("0"));
    // A status never takes the index's lock to refresh it: the worker may be
    // at work in that worktree, and its own commit would fail on the lock.
    env.insert(QStringLiteral("GIT_OPTIONAL_LOCKS"), QStringLiteral("0"));
    if (fetch == Fetch::Never) env.insert(QStringLiteral("GIT_NO_LAZY_FETCH"), QStringLiteral("1"));
    gitguard::readRealCommits(env);
    p.setProcessEnvironment(env);
    // core.fsmonitor names a program git runs: never one a worktree's config
    // (written from inside a sandboxed pane, say) chose.
    p.start(QStringLiteral("git"), QStringList{QStringLiteral("-c"), QStringLiteral("core.fsmonitor=false")} + guard.args + args);
    return true;
}

static QString timedOut(const QStringList& args, int timeoutMs) {
    return QStringLiteral("git %1 timed out after %2").arg(args.value(0), durationText(timeoutMs));
}

Git git(const QString& dir, const QStringList& args, int timeoutMs, Fetch fetch) {
    QProcess p;
    if (QString why; !startGit(p, dir, args, fetch, &why)) return {false, {}, why};
    if (!p.waitForFinished(timeoutMs)) {
        p.kill();
        p.waitForFinished(1000);
        return {false, {}, timedOut(args, timeoutMs)};
    }
    const bool normal = p.exitStatus() == QProcess::NormalExit;
    return {normal && p.exitCode() == 0, QString::fromUtf8(p.readAllStandardOutput()),
            QString::fromUtf8(p.readAllStandardError()), normal ? p.exitCode() : -1};
}

GitHead gitHead(const QString& dir, const QStringList& args, qsizetype maxBytes, bool* cut, int timeoutMs, Fetch fetch) {
    QProcess p;
    GitHead g;
    if (!startGit(p, dir, args, fetch, &g.err)) return g;
    QElapsedTimer t;
    t.start();
    bool ended = !p.waitForStarted(timeoutMs);
    while (!ended && g.out.size() <= maxBytes && t.elapsed() < timeoutMs) {
        const int left = qBound(1, int(timeoutMs - t.elapsed()), 200);
        if (!p.waitForReadyRead(left)) ended = p.state() == QProcess::NotRunning || p.waitForFinished(1);
        g.out += p.readAllStandardOutput();
    }
    const bool over = g.out.size() > maxBytes;
    if (!ended) {
        p.kill();
        p.waitForFinished(1000);
    }
    if (over) {
        g.out.truncate(maxBytes);
        *cut = true;
        g.ok = true;
        return g;
    }
    g.err = ended ? QString::fromUtf8(p.readAllStandardError()) : timedOut(args, timeoutMs);
    g.ok = ended && p.error() != QProcess::FailedToStart && p.exitStatus() == QProcess::NormalExit && p.exitCode() == 0;
    return g;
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
Refs loadRefs(const QString& root) {
    Refs r;
    const Git g = git(root, {QStringLiteral("for-each-ref"), QStringLiteral("--format=%(refname) %(objectname)"),
                             QStringLiteral("refs/heads"), QStringLiteral("refs/remotes/origin")});
    if (!g.ok) return r;
    for (const QString& line : g.out.split(QLatin1Char('\n'), Qt::SkipEmptyParts)) {
        const QString name = line.section(QLatin1Char(' '), 0, 0).trimmed();
        r.names.insert(name);
        r.commits.insert(name, line.section(QLatin1Char(' '), 1).trimmed());
    }
    return r;
}

// The GitHub CLI, with no prompts, colour or update notices; not ok when
// there's no gh.
Git gh(const QString& dir, const QStringList& args, int timeoutMs, qsizetype keepBytes) {
    const QString program = QStandardPaths::findExecutable(QStringLiteral("gh"));
    if (const int ms = ghTimeoutForTest.load()) timeoutMs = ms;
    offTheEventLoop("gh", args);
    if (program.isEmpty()) return {false, {}, QStringLiteral("no gh")};
    QProcess p;
    p.setWorkingDirectory(dir);
    QProcessEnvironment env = QProcessEnvironment::systemEnvironment();
    for (const char* k : {"GH_PROMPT_DISABLED", "GH_NO_UPDATE_NOTIFIER", "NO_COLOR"}) env.insert(QLatin1String(k), QStringLiteral("1"));
    env.insert(QStringLiteral("GIT_TERMINAL_PROMPT"), QStringLiteral("0"));
    // `gh pr create` runs a git status of its own.
    if (args.mid(0, 2) == QStringList{QStringLiteral("pr"), QStringLiteral("create")})
        if (const QString why = gitguard::guardEnvironment(dir, env); !why.isEmpty()) return {false, {}, why};
    p.setProcessEnvironment(env);
    p.start(program, args);
    QByteArray kept;
    bool ended = false;
    if (keepBytes > 0) {
        QElapsedTimer t;
        t.start();
        const bool began = p.waitForStarted(timeoutMs);
        while (began && !ended && t.elapsed() < timeoutMs) {
            const int left = qBound(1, int(timeoutMs - t.elapsed()), 200);
            if (!p.waitForReadyRead(left)) ended = p.state() == QProcess::NotRunning || p.waitForFinished(1);
            kept += p.readAllStandardOutput();
            if (kept.size() > 2 * keepBytes) kept = kept.right(keepBytes);
        }
    } else {
        ended = p.waitForFinished(timeoutMs);
    }
    if (!ended) {
        p.kill();
        p.waitForFinished(1000);
        return {false, {}, QStringLiteral("gh timed out")};
    }
    const bool normal = p.exitStatus() == QProcess::NormalExit;
    return {normal && p.exitCode() == 0, QString::fromUtf8(kept + p.readAllStandardOutput()),
            QString::fromUtf8(p.readAllStandardError()), normal ? p.exitCode() : -1};
}

queue::BaseFacts baseFacts(const QString& root, const QString& branch, const QString& base, const QString& def, const queue::BaseOwner& owner,
                           const Refs* refs, QString* error) {
    queue::BaseFacts f;
    if (base.isEmpty() || base == def) return f;
    auto onOrigin = [&](const QString& b) {
        if (b.isEmpty()) return false;
        if (refs) return refs->onOrigin(b);
        const Git g = git(root, {QStringLiteral("ls-remote"), QStringLiteral("--heads"), QStringLiteral("origin"),
                                 QStringLiteral("refs/heads/") + b});
        if (!g.ok && error && error->isEmpty()) {
            const QString why = g.err.trimmed().split(QLatin1Char('\n')).last();
            *error = QStringLiteral("Couldn't ask origin for %1: %2").arg(b, why.isEmpty() ? QStringLiteral("git ls-remote failed") : why);
        }
        return g.ok && !g.out.trimmed().isEmpty();
    };
    const bool hasLocalBase = refs ? refs->local(base) : branchExists(root, base);
    const QString originDef = QStringLiteral("refs/remotes/origin/") + def;
    auto checkMergedInto = [&](const QString& targetRef) {
        if (git(root, {QStringLiteral("merge-base"), QStringLiteral("--is-ancestor"), base, targetRef}).ok) {
            f.inDefault = true;
            f.merged = true;
            return;
        }
        // Rebased or cherry-picked in: every commit has its copy ("-").
        const Git c = git(root, {QStringLiteral("cherry"), targetRef, base});
        const QStringList lines = c.out.split(QLatin1Char('\n'), Qt::SkipEmptyParts);
        if (c.ok && !lines.isEmpty() &&
            std::all_of(lines.cbegin(), lines.cend(), [](const QString& l) { return l.startsWith(QLatin1Char('-')); })) {
            f.merged = true;
            // Its commits still on the card's branch (not rebased off them
            // yet). A fix may have moved the base since the branch left it.
            f.onBranch = git(root, {QStringLiteral("merge-base"), QStringLiteral("--is-ancestor"), base, branch}).ok ||
                         (!owner.reviewedCommit.isEmpty() &&
                          git(root, {QStringLiteral("merge-base"), QStringLiteral("--is-ancestor"), owner.reviewedCommit, branch}).ok);
        }
    };
    if (hasLocalBase) {
        checkMergedInto(def);
        if (!f.merged && (refs ? refs->onOrigin(def)
                               : git(root, {QStringLiteral("rev-parse"), QStringLiteral("--verify"), QStringLiteral("--quiet"), originDef}).ok)) {
            checkMergedInto(originDef);
        }
    }
    if (f.merged) return f;
    f.onOrigin = onOrigin(base);
    if (!f.onOrigin && owner.prBranch != base) f.prBranchOnOrigin = onOrigin(owner.prBranch);
    // When publishing (`refs == nullptr`), the base branch may have just been
    // merged and deleted on GitHub while local `def` hasn't been pulled yet.
    // Refresh `origin/<def>` once before refusing with "waits for PR".
    if (!refs && hasLocalBase && !f.onOrigin && !f.prBranchOnOrigin &&
        git(root, {QStringLiteral("fetch"), QStringLiteral("--quiet"), QStringLiteral("origin"), def}).ok) {
        checkMergedInto(originDef);
    }
    return f;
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
// left out: it's finished, and done items pile up. queue_show passes none, and
// gets `head`, the commit an item in review is at.
QJsonObject itemWithGit(const QString& root, const queue::Item& it, const QString& def, bool body,
                        const Refs* refs, bool withGit) {
    QJsonObject o = queue::toJson(it, body);
    o[QStringLiteral("file")] = queue::itemPath(queue::queueDir(root), it.id);
    if (!withGit) return o;
    // Read before the rest: if the branch moves meanwhile, `head` is the older
    // commit, and accepting with it (queue_accept's expect_commit) is refused.
    if (!refs && it.state == queue::State::Review && !it.branch.isEmpty())
        if (const QString head = branchCommit(root, QStringLiteral("refs/heads/") + it.branch); !head.isEmpty())
            o[QStringLiteral("head")] = head;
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
// question (what was asked), question_at (when, from its task's log: which
// question it is), reply (an escalation's proposed reply), at}.
QString answersPath(const QString& qdir, const QString& id) {
    return queue::reportPath(qdir, id).chopped(3) + QStringLiteral(".answers.json");
}

QString unsentFeedbackPath(const QString& qdir, const QString& id) {
    return queue::reportPath(qdir, id).chopped(3) + QStringLiteral(".unsent.txt");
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
WorktreeStatus worktreeStatus(const QString& worktree, bool renamesAsBoth) {
    WorktreeStatus s;
    if (worktree.isEmpty() || !QFileInfo(worktree).isDir()) {
        s.error = worktree.isEmpty() ? QStringLiteral("the item has no worktree")
                                     : QStringLiteral("its worktree %1 is gone").arg(worktree);
        return s;
    }
    QStringList args{QStringLiteral("status"), QStringLiteral("--porcelain=v1"), QStringLiteral("-z"),
                     QStringLiteral("--untracked-files=all"),
                     // Never into a nested repository the worker committed as
                     // a gitlink: its own config (a clean filter, an fsmonitor)
                     // would run here, outside the sandbox. A changed commit
                     // still shows.
                     QStringLiteral("--ignore-submodules=dirty")};
    if (renamesAsBoth) args << QStringLiteral("--no-renames");
    const Git st = git(worktree, args);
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
    // With an agent's filters off, a file that uses one can look modified
    // when it isn't.
    QStringList modified;
    for (const auto& [xy, path] : std::as_const(s.entries))
        if (xy == QLatin1String(" M")) modified << path;
    s.unsure = gitguard::maybeUnchanged(worktree, modified);
    s.entries.removeIf([&](const auto& e) { return e.first == QLatin1String(" M") && s.unsure.contains(e.second); });
    return s;
}

QJsonObject checksFacts(const QString& root, const QString& qdir, const queue::Item& it, const QString& def,
                        const QList<queue::Item>& items, bool withGit) {
    int count = 0;
    const QJsonObject last = queue::lastAttempt(qdir, it.id, &count);
    if (last.isEmpty() && it.checks.isEmpty() && it.state != queue::State::Checking) return {};
    QJsonObject f{{QStringLiteral("_last"), last}, {QStringLiteral("_attempts"), count}};
    if (!withGit || it.state != queue::State::Review || it.branch.isEmpty()) return f;
    auto commitOf = [&](const QString& branch) {
        return git(root, {QStringLiteral("rev-parse"), QStringLiteral("--verify"), QStringLiteral("--quiet"),
                          QStringLiteral("refs/heads/%1^{commit}").arg(branch)})
            .out.trimmed();
    };
    const QString head = commitOf(it.branch);
    if (!head.isEmpty()) f[QStringLiteral("head")] = head;
    const bool wt = !it.worktree.isEmpty() && QFileInfo(it.worktree).isDir();
    f[QStringLiteral("worktree")] = wt;
    if (wt) {
        const WorktreeStatus st = worktreeStatus(it.worktree);
        if (st.ok) f[QStringLiteral("dirty")] = QJsonArray::fromStringList(st.paths());
    }
    // Where its base branch is now, against the pinned base.
    const QString base = it.base.isEmpty() ? def : it.base;
    if (!it.baseCommit.isEmpty() && !base.isEmpty()) {
        const QString tip = commitOf(base);
        if (!tip.isEmpty()) {
            const bool contains = tip == it.baseCommit ||
                                  git(root, {QStringLiteral("merge-base"), QStringLiteral("--is-ancestor"), it.baseCommit, tip}).ok;
            const Git n = git(root, {QStringLiteral("rev-list"), QStringLiteral("--count"), it.baseCommit + QStringLiteral("..") + tip});
            QJsonObject up{{QStringLiteral("branch"), base}, {QStringLiteral("commit"), tip},
                           {QStringLiteral("contains_base"), contains}};
            if (n.ok) up[QStringLiteral("ahead")] = n.out.trimmed().toInt();
            f[QStringLiteral("upstream")] = up;
        }
    }
    QJsonArray builds;
    for (const queue::Item& x : items)
        if (x.id != it.id && x.base == it.branch && queue::started(x.state)) builds << x.id;
    f[QStringLiteral("builds_on")] = builds;
    return f;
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
            s.files.insert(QLatin1String(queue::kOtherCheckout), (sym.isEmpty() ? QStringLiteral("detached") : sym) + QLatin1Char(' ') + wtHead);
        auto snap = [&](const QString& xy, const QString& path) {
            QFile f(QDir(worktree).filePath(path));
            QString hash = QStringLiteral("gone");
            if (f.open(QIODevice::ReadOnly)) {
                QCryptographicHash h(QCryptographicHash::Sha1);
                h.addData(&f);
                hash = QString::fromLatin1(h.result().toHex());
            }
            s.files.insert(path, xy + QLatin1Char(' ') + hash);
        };
        // Whether git lists a file that uses a filter that's off there turns
        // on more than what's in it (a git status the reviewer runs), so each
        // is always looked at.
        const QStringList filtered = gitguard::filteredFiles(worktree).value_or(QStringList());
        for (const auto& [xy, path] : worktreeStatus(worktree).entries)
            if (xy != QLatin1String(" M") || !filtered.contains(path)) snap(xy, path);
        for (const QString& path : filtered)
            if (!s.files.contains(path))
                snap(QFileInfo(QDir(worktree).filePath(path)).isExecutable() ? QStringLiteral("filtered, executable") : QStringLiteral("filtered"),
                     path);
    }
    s.tree = s.files.isEmpty()
                 ? QStringLiteral("clean")
                 : QString::fromLatin1(
                       QCryptographicHash::hash(QJsonDocument(s.files).toJson(QJsonDocument::Compact), QCryptographicHash::Sha1)
                           .toHex()
                           .left(16));
    return s;
}

WeakenedScan scanWeakened(const QString& root, const QString& base, const QString& head) {
    WeakenedScan s{base, head, {}, {}};
    if (head.isEmpty()) {
        s.note = QStringLiteral("its branch has no commit to read");
        return s;
    }
    if (base.isEmpty()) {
        s.note = QStringLiteral("no base commit was pinned when its branch was made");
        return s;
    }
    auto why = [](const Git& g) {
        const QString line = g.err.trimmed().section(QLatin1Char('\n'), 0, 0);
        return line.isEmpty() ? QStringLiteral("git failed") : line;
    };
    const Git from = git(root, {QStringLiteral("rev-parse"), QStringLiteral("--verify"), QStringLiteral("--end-of-options"),
                                base + QStringLiteral("^{commit}")});
    if (!from.ok) {
        s.note = QStringLiteral("its base commit %1 can't be read (%2)").arg(base.left(12), why(from));
        return s;
    }
    // In the main checkout, whose .gitattributes the worker can't change: its
    // own could call a test file binary and hide what changed.
    QStringList args{QStringLiteral("diff-tree"), QStringLiteral("-r"), QStringLiteral("--no-renames"), QStringLiteral("--no-color"),
                     QStringLiteral("--no-ext-diff"), QStringLiteral("--no-textconv")};
    const QStringList commits{from.out.trimmed(), head};
    const Git names = git(root, args + QStringList{QStringLiteral("--name-status")} + commits);
    const Git patch = names.ok ? git(root, args + QStringList{QStringLiteral("-p"), QStringLiteral("-U3"), QStringLiteral("--src-prefix=a/"),
                                                              QStringLiteral("--dst-prefix=b/")} + commits)
                               : names;
    if (!patch.ok) {
        s.note = QStringLiteral("its changes since %1 can't be read (%2)").arg(base.left(12), why(patch));
        return s;
    }
    const QHash<QString, QString> byPath = git::splitDiffByFile(patch.out);
    QList<turns::Change> changes;
    for (const git::BranchDiffEntry& e : git::parseNameStatusOutput(names.out))
        changes << turns::Change{e.path,
                                 e.status == QLatin1Char('D')   ? git::FileStatus::Deleted
                                 : e.status == QLatin1Char('A') ? git::FileStatus::Added
                                                                : git::FileStatus::Modified,
                                 byPath.value(e.path)};
    for (const risk::Finding& f : risk::weakenedTests(changes, &s.note)) s.found << queue::weakenedLabel(f.message, f.path, f.line);
    return s;
}

// The checks' result in a line, for the reviewer's brief: which passed, and
// what the worker left uncommitted (in the worktree the checks ran in, but
// not on the branch).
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

}  // namespace daemonqueue

using namespace daemonqueue;

bool DaemonServer::isQueueLead(const QString& leadPane) { return leadPane.startsWith(kLeadPrefix); }

int DaemonServer::queueGitOnMainThreadForTest() { return gitOnMainThread.load(); }

void DaemonServer::setQueueGhTimeoutForTest(int ms) { ghTimeoutForTest = ms; }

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
namespace daemonqueue {

QString sandboxAllowError(const queue::Item& item) {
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
void queueTrust(const QString& root, const queue::Item& item) {
    if (queue::privilegedFields(item).isEmpty()) return;
    QString error;
    if (!queue::TrustStore().trust(root, item, &error))
        qWarning("cortlandd: queue: couldn't record trust for %s: %s", qPrintable(item.id), qPrintable(error));
}

}  // namespace daemonqueue
}  // namespace cortlandd
