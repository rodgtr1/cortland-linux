#include "github.h"
#include "workspacebackend.h"

#include <QDesktopServices>
#include <QFileInfo>
#include <QFutureWatcher>
#include <QGuiApplication>
#include <QHash>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QProcess>
#include <QProcessEnvironment>
#include <QRegularExpression>
#include <QSet>
#include <QStandardPaths>
#include <QUrl>
#include <QtConcurrent>
#include <algorithm>

namespace gh {
namespace {

QJsonObject objectOf(const QByteArray& json) {
    QJsonParseError err;
    const QJsonDocument doc = QJsonDocument::fromJson(json, &err);
    return err.error == QJsonParseError::NoError && doc.isObject() ? doc.object() : QJsonObject();
}

QString login(const QJsonValue& v) { return v.toObject().value("login").toString(); }

QString quoted(const QString& body) {
    QStringList lines = body.trimmed().split('\n');
    for (QString& l : lines) {
        if (l.endsWith('\r')) l.chop(1);
        l = QStringLiteral("  ") + l;
    }
    return lines.join('\n');
}

QString checkLabel(const Check& c) {
    return c.workflow.isEmpty() || c.workflow == c.name ? c.name : QStringLiteral("%1 (%2)").arg(c.name, c.workflow);
}

} // namespace

int PullRequest::count(CheckState s) const {
    return int(std::count_if(checks.begin(), checks.end(), [s](const Check& c) { return c.state == s; }));
}

QString PullRequest::displayState() const {
    if (state == "MERGED") return "merged";
    if (state == "CLOSED") return "closed";
    return draft ? "draft" : "open";
}

// --- parsing -------------------------------------------------------------------------

CheckState checkRunState(const QString& status, const QString& conclusion) {
    if (status.compare("COMPLETED", Qt::CaseInsensitive) != 0) return CheckState::Pending;
    const QString c = conclusion.toUpper();
    if (c == "SUCCESS") return CheckState::Passed;
    if (c == "SKIPPED" || c == "NEUTRAL" || c == "STALE") return CheckState::Skipped;
    if (c == "FAILURE" || c == "CANCELLED" || c == "TIMED_OUT" || c == "ACTION_REQUIRED" ||
        c == "STARTUP_FAILURE" || c == "ERROR")
        return CheckState::Failed;
    return CheckState::Pending;
}

CheckState statusContextState(const QString& state) {
    const QString s = state.toUpper();
    if (s == "SUCCESS") return CheckState::Passed;
    if (s == "FAILURE" || s == "ERROR") return CheckState::Failed;
    return CheckState::Pending;  // PENDING, EXPECTED
}

qint64 runIdFromUrl(const QString& url) {
    static const QRegularExpression re(QStringLiteral("/actions/runs/(\\d+)"));
    const auto m = re.match(url);
    return m.hasMatch() ? m.captured(1).toLongLong() : 0;
}

std::optional<PullRequest> parsePullRequest(const QByteArray& json) {
    const QJsonObject o = objectOf(json);
    if (!o.contains("number")) return std::nullopt;
    PullRequest pr;
    pr.number = o.value("number").toInt();
    pr.url = o.value("url").toString();
    pr.state = o.value("state").toString().toUpper();
    pr.draft = o.value("isDraft").toBool();
    pr.title = o.value("title").toString();
    pr.base = o.value("baseRefName").toString();
    pr.head = o.value("headRefName").toString();
    pr.reviewDecision = o.value("reviewDecision").toString();
    // Re-runs leave several entries with one name; the latest one counts.
    QHash<QString, int> byKey;
    for (const QJsonValue& v : o.value("statusCheckRollup").toArray()) {
        const QJsonObject e = v.toObject();
        Check c;
        if (e.value("__typename").toString() == "StatusContext" || e.contains("context")) {
            c.name = e.value("context").toString();
            c.state = statusContextState(e.value("state").toString());
            c.url = e.value("targetUrl").toString();
            c.startedAt = QDateTime::fromString(e.value("startedAt").toString(), Qt::ISODate);
        } else {
            c.name = e.value("name").toString();
            c.workflow = e.value("workflowName").toString();
            c.state = checkRunState(e.value("status").toString(), e.value("conclusion").toString());
            c.url = e.value("detailsUrl").toString();
            c.startedAt = QDateTime::fromString(e.value("startedAt").toString(), Qt::ISODate);
        }
        c.runId = runIdFromUrl(c.url);
        const QString key = c.workflow + '\n' + c.name;
        const auto it = byKey.constFind(key);
        if (it == byKey.constEnd()) {
            byKey.insert(key, pr.checks.size());
            pr.checks << c;
        } else if (!pr.checks[*it].startedAt.isValid() || (c.startedAt.isValid() && c.startedAt >= pr.checks[*it].startedAt)) {
            pr.checks[*it] = c;
        }
    }
    return pr;
}

std::optional<RepoInfo> parseRepoInfo(const QByteArray& json) {
    const QJsonObject o = objectOf(json);
    if (!o.contains("url")) return std::nullopt;
    RepoInfo r;
    r.url = o.value("url").toString();
    r.nameWithOwner = o.value("nameWithOwner").toString();
    r.defaultBranch = o.value("defaultBranchRef").toObject().value("name").toString();
    return r;
}

QList<Review> parseReviews(const QByteArray& json) {
    QList<Review> out;
    for (const QJsonValue& v : objectOf(json).value("reviews").toArray()) {
        const QJsonObject r = v.toObject();
        out << Review{login(r.value("author")), r.value("state").toString(), r.value("body").toString()};
    }
    return out;
}

QList<Comment> parseComments(const QByteArray& json) {
    QList<Comment> out;
    for (const QJsonValue& v : objectOf(json).value("comments").toArray()) {
        const QJsonObject c = v.toObject();
        out << Comment{login(c.value("author")), c.value("body").toString()};
    }
    return out;
}

QList<InlineComment> parseInlineComments(const QByteArray& json) {
    QList<InlineComment> out;
    const QJsonDocument doc = QJsonDocument::fromJson(json);
    for (const QJsonValue& v : doc.array()) {
        const QJsonObject c = v.toObject();
        InlineComment ic;
        ic.author = login(c.value("user"));
        ic.path = c.value("path").toString();
        ic.body = c.value("body").toString();
        if (c.value("line").isDouble()) {
            ic.line = c.value("line").toInt();
        } else {
            ic.outdated = true;
            ic.line = c.value("original_line").toInt();
        }
        out << ic;
    }
    return out;
}

QString urlFromCreateOutput(const QString& output) {
    const QStringList lines = output.split('\n');
    for (auto it = lines.crbegin(); it != lines.crend(); ++it) {
        const QString l = it->trimmed();
        if (l.startsWith("https://") || l.startsWith("http://")) return l;
    }
    return {};
}

bool isNoPullRequest(const QString& stderrText) {
    return stderrText.contains("no pull requests found", Qt::CaseInsensitive);
}

bool isAuthFailure(const QString& stderrText) {
    return stderrText.contains("gh auth login") || stderrText.contains("not logged in", Qt::CaseInsensitive) ||
           stderrText.contains("authentication required", Qt::CaseInsensitive);
}

QString tidyFailedLog(const QString& log, int maxLines) {
    static const QRegularExpression ansi(QStringLiteral("\x1b\\[[0-9;]*[A-Za-z]"));
    static const QRegularExpression stamp(QStringLiteral("^\\x{FEFF}?\\d{4}-\\d\\d-\\d\\dT[0-9:.]+Z ?"));
    QStringList out;
    QString lastHeader;
    for (QString line : log.split('\n')) {
        if (line.endsWith('\r')) line.chop(1);
        line.remove(ansi);
        // `job<TAB>step<TAB>timestamp text`
        const QStringList cols = line.split('\t');
        QString text = line;
        if (cols.size() >= 3) {
            const QString header = QStringLiteral("[%1 / %2]").arg(cols[0], cols[1]);
            if (header != lastHeader) {
                out << header;
                lastHeader = header;
            }
            text = cols.mid(2).join('\t');
        }
        text.remove(stamp);
        out << text;
    }
    while (!out.isEmpty() && out.last().trimmed().isEmpty()) out.removeLast();
    if (maxLines > 0 && out.size() > maxLines) out = out.mid(out.size() - maxLines);
    return out.join('\n');
}

// --- prompts -------------------------------------------------------------------------

QString failurePrompt(const PullRequest& pr, const QList<FailedLog>& logs) {
    QStringList p;
    p << QStringLiteral("CI checks failed on pull request #%1 \"%2\" (%3).").arg(pr.number).arg(pr.title, pr.url);
    p << QString() << QStringLiteral("Failed checks:");
    for (const Check& c : pr.checks) {
        if (c.state != CheckState::Failed) continue;
        p << (c.url.isEmpty() ? QStringLiteral("- %1").arg(checkLabel(c))
                              : QStringLiteral("- %1: %2").arg(checkLabel(c), c.url));
    }
    for (const FailedLog& l : logs) {
        if (l.log.trimmed().isEmpty()) continue;
        p << QString() << QStringLiteral("Log of the failed steps, %1 (run %2), last lines:").arg(l.checkName).arg(l.runId);
        p << QStringLiteral("```") << l.log << QStringLiteral("```");
    }
    p << QString()
      << QStringLiteral("Find the cause of these failures and fix it. `gh run view <run-id> --log-failed` shows "
                        "the full logs.");
    return p.join('\n');
}

QString reviewPrompt(const PullRequest& pr, const QList<Review>& reviews, const QList<Comment>& comments,
                     const QList<InlineComment>& inline_) {
    QStringList body;
    QStringList rs;
    for (const Review& r : reviews) {
        if (r.body.trimmed().isEmpty() && r.state != "CHANGES_REQUESTED") continue;
        const QString state = r.state.toLower().replace('_', ' ');
        rs << QStringLiteral("- %1 (%2)%3").arg(r.author, state, r.body.trimmed().isEmpty() ? QString() : ":");
        if (!r.body.trimmed().isEmpty()) rs << quoted(r.body);
    }
    if (!rs.isEmpty()) body << QString() << QStringLiteral("Reviews:") << rs;
    QStringList is;
    QList<InlineComment> sorted = inline_;
    std::stable_sort(sorted.begin(), sorted.end(), [](const InlineComment& a, const InlineComment& b) {
        return a.path != b.path ? a.path < b.path : a.line < b.line;
    });
    for (const InlineComment& c : sorted) {
        if (c.body.trimmed().isEmpty()) continue;
        const QString where = c.line > 0 ? QStringLiteral("%1:%2").arg(c.path).arg(c.line) : c.path;
        is << QStringLiteral("- %1 (%2%3):").arg(where, c.author, c.outdated ? QStringLiteral(", outdated") : QString());
        is << quoted(c.body);
    }
    if (!is.isEmpty()) body << QString() << QStringLiteral("Inline comments:") << is;
    QStringList cs;
    for (const Comment& c : comments) {
        if (c.body.trimmed().isEmpty()) continue;
        cs << QStringLiteral("- %1:").arg(c.author) << quoted(c.body);
    }
    if (!cs.isEmpty()) body << QString() << QStringLiteral("Conversation:") << cs;
    if (body.isEmpty()) return {};
    QStringList p;
    p << QStringLiteral("Review feedback on pull request #%1 \"%2\" (%3).").arg(pr.number).arg(pr.title, pr.url);
    p << body;
    p << QString() << QStringLiteral("Address this feedback in the code.");
    return p.join('\n');
}

QString pickAgentPane(const QList<reviewcomments::AgentPane>& panes, const QString& root, const QString& focused) {
    const QList<reviewcomments::Agent> agents = reviewcomments::candidates(panes, root);
    for (const reviewcomments::Agent& a : agents)
        if (a.id == focused) return a.id;
    return agents.isEmpty() ? QString() : agents.first().id;
}

Draft draftFrom(const QStringList& subjects, const QString& branch) {
    if (subjects.isEmpty()) return {branch, {}};
    if (subjects.size() == 1) return {subjects.first(), {}};
    QStringList body;
    for (const QString& s : subjects) body << QStringLiteral("- ") + s;
    return {subjects.last(), body.join('\n')};
}

// --- running gh ----------------------------------------------------------------------

bool installed() { return !QStandardPaths::findExecutable("gh").isEmpty(); }

git::ProcessResult run(const QString& root, const QStringList& args, int timeoutMs) {
    git::ProcessResult r;
    const QString program = QStandardPaths::findExecutable("gh");
    if (program.isEmpty()) {
        r.gitMissing = true;
        r.startError = QStringLiteral("gh isn't installed");
        return r;
    }
    QProcess p;
    if (!root.isEmpty() && QFileInfo(root).isDir()) p.setWorkingDirectory(root);
    QProcessEnvironment env = QProcessEnvironment::systemEnvironment();
    env.insert("GH_PROMPT_DISABLED", "1");
    env.insert("GH_NO_UPDATE_NOTIFIER", "1");
    env.insert("GH_SPINNER_DISABLED", "1");
    env.insert("NO_COLOR", "1");
    env.insert("GH_PAGER", "cat");
    env.insert("GIT_TERMINAL_PROMPT", "0");
    // `gh pr create` runs a git status of its own.
    if (args.mid(0, 2) == QStringList{"pr", "create"})
        if (r.startError = gitguard::guardEnvironment(root, env); !r.startError.isEmpty()) return r;
    p.setProcessEnvironment(env);
    p.start(program, args);
    if (!p.waitForStarted(30000)) {
        r.startError = p.errorString();
        return r;
    }
    r.started = true;
    p.closeWriteChannel();
    if (!p.waitForFinished(timeoutMs) && p.state() != QProcess::NotRunning) {
        r.timedOut = true;
        p.kill();
        p.waitForFinished(2000);
    }
    r.stdoutBytes = p.readAllStandardOutput();
    r.stderrBytes = p.readAllStandardError();
    r.exitCode = p.exitStatus() == QProcess::NormalExit ? p.exitCode() : -1;
    return r;
}

Availability checkAvailability() {
    if (!installed()) return Availability::Missing;
    const git::ProcessResult r = run({}, {"auth", "status"}, 30000);
    return r.succeeded() ? Availability::Ready : Availability::Unauthenticated;
}

namespace {
QString failureText(const QString& what, const git::ProcessResult& r) {
    if (r.timedOut) return QStringLiteral("%1 timed out.").arg(what);
    if (!r.started) return QStringLiteral("%1: gh could not be run: %2").arg(what, r.startError);
    const QString err = r.err().trimmed();
    return err.isEmpty() ? QStringLiteral("%1 failed.").arg(what) : QStringLiteral("%1 failed: %2").arg(what, err);
}
} // namespace

Snapshot fetch(const QString& root, Availability known, const std::optional<RepoInfo>& knownRepo) {
    Snapshot s;
    // A PATH lookup, so a gh uninstalled since the last check is noticed.
    if (!installed()) {
        s.availability = Availability::Missing;
        return s;
    }
    s.availability = known == Availability::Unknown ? checkAvailability() : known;
    if (s.availability != Availability::Ready) return s;
    s.repo = knownRepo;
    if (!s.repo) {
        const git::ProcessResult r = run(root, {"repo", "view", "--json", "url,nameWithOwner,defaultBranchRef"});
        if (r.succeeded()) s.repo = parseRepoInfo(r.stdoutBytes);
        if (!s.repo) {
            // gh answers every command this way once its token is revoked.
            if (isAuthFailure(r.err())) s.availability = Availability::Unauthenticated;
            return s;  // not a GitHub repository (or no remote)
        }
    }
    s.isGitHub = true;
    const git::ProcessResult r =
        run(root, {"pr", "view", "--json",
                   "number,url,state,isDraft,title,baseRefName,headRefName,reviewDecision,statusCheckRollup"});
    if (r.succeeded()) {
        s.pr = parsePullRequest(r.stdoutBytes);
        if (!s.pr) s.error = QStringLiteral("gh pr view gave output Cortland could not read.");
    } else if (isAuthFailure(r.err())) {
        s.availability = Availability::Unauthenticated;
    } else if (!isNoPullRequest(r.err())) {
        s.error = failureText(QStringLiteral("gh pr view"), r);
    }
    return s;
}

CreateResult createPullRequest(const QString& root, const QString& base, const QString& title, const QString& body,
                               bool draft) {
    CreateResult out;
    const git::Service git;
    const auto branch = git.currentBranch(root);
    if (!branch.ok() || branch->isEmpty() || branch->startsWith('(')) {
        out.error = QStringLiteral("Check out a branch before opening a pull request.");
        return out;
    }
    QString into = base;
    if (into.isEmpty()) {
        const auto found = git.defaultBranch(root);
        if (found.ok()) into = found->value_or(QString());
    }
    if (*branch == into) {
        out.error = QStringLiteral("Make a branch first: a pull request can't go from %1 into itself.").arg(into);
        return out;
    }
    // Where the branch is pushed: to the branch it tracks on a remote, or else
    // to one of its own name on origin. Tracking the base (as after `git
    // checkout -b fix origin/main`) only says where it started: pushing there
    // would put the commits on the base itself.
    const auto upstream = git.upstream(root);
    const bool tracks = upstream.ok() && upstream->has_value();
    const auto branchConfig = [&](const QString& key) {
        return git.run(root, {"config", "--get", "branch." + *branch + '.' + key}, {}).out().trimmed();
    };
    const QString refs = QStringLiteral("refs/heads/");
    const QString configuredRemote = branchConfig("remote");
    const QString configuredMerge = branchConfig("merge");
    QString remote = tracks ? configuredRemote : QString();
    const QString merge = tracks ? configuredMerge : QString();
    const QString tracked = merge.startsWith(refs) ? merge.mid(refs.size()) : QString();
    const bool own = !remote.isEmpty() && remote != "." && !tracked.isEmpty() && tracked != into;
    const QString head = own ? tracked : *branch;
    if (!own) remote = QStringLiteral("origin");
    if (!own || (*upstream)->ahead > 0) {
        // Both ends named, so the user's push.default can't send it elsewhere.
        QStringList args{"push"};
        // -u only when the branch doesn't already name origin's branch as its
        // upstream (as after a prune removed the remote-tracking ref): git
        // replaces .git/config on every -u, even with the same values, and a
        // replaced file is no longer read-only in running sandboxes.
        if (!own && !(configuredRemote == remote && configuredMerge == refs + head)) args << "-u";
        args << remote << "HEAD:" + refs + head;
        git::RunOptions push;
        push.timeoutMs = git::kUserOperationTimeoutMs;
        const git::ProcessResult r = git.run(root, args, push);
        if (!r.succeeded()) {
            out.error = git::failureOf({"push"}, r).message();
            return out;
        }
    }
    QStringList args{"pr", "create", "--head", head, "--title", title, "--body", body};
    if (!base.isEmpty()) args << "--base" << base;
    if (draft) args << "--draft";
    const git::ProcessResult r = run(root, args, 2 * 60 * 1000);
    if (!r.succeeded()) {
        out.error = failureText(QStringLiteral("gh pr create"), r);
        return out;
    }
    out.url = urlFromCreateOutput(r.out());
    return out;
}

Draft draftFor(const QString& root, const QString& base, const QString& branch) {
    const git::Service git;
    QStringList subjects;
    for (const QString& ref : {QStringLiteral("origin/") + base, base}) {
        if (base.isEmpty()) break;
        const git::ProcessResult r =
            git.run(root, {"log", "--no-color", "--format=%s", "--reverse", ref + "..HEAD", "--"}, {});
        if (r.succeeded()) {
            for (const QString& s : r.out().split('\n'))
                if (!s.trimmed().isEmpty()) subjects << s.trimmed();
            return draftFrom(subjects, branch);
        }
    }
    // No base to compare with: the last commit alone.
    const git::ProcessResult r = git.run(root, {"log", "-1", "--no-color", "--format=%s"}, {});
    if (r.succeeded() && !r.out().trimmed().isEmpty()) subjects << r.out().trimmed();
    return draftFrom(subjects, branch);
}

QString fetchFailurePrompt(const QString& root, const PullRequest& pr) {
    QList<std::pair<qint64, QString>> runs;  // run id, first failed check's name
    QSet<qint64> seen;
    for (const Check& c : pr.checks) {
        if (c.state != CheckState::Failed || c.runId == 0 || seen.contains(c.runId)) continue;
        seen.insert(c.runId);
        runs << std::pair{c.runId, checkLabel(c)};
    }
    QList<FailedLog> logs;
    // The budget is shared, so one noisy run cannot crowd out the others.
    const int each = runs.isEmpty() ? 0 : std::max(20, kLogTailLines / int(runs.size()));
    for (const auto& [id, name] : runs) {
        const git::ProcessResult r = run(root, {"run", "view", QString::number(id), "--log-failed"}, 2 * 60 * 1000);
        if (!r.succeeded()) continue;
        logs << FailedLog{name, id, tidyFailedLog(r.out(), each)};
    }
    return failurePrompt(pr, logs);
}

QString fetchReviewPrompt(const QString& root, const PullRequest& pr, QString* error) {
    const QString n = QString::number(pr.number);
    const git::ProcessResult top = run(root, {"pr", "view", n, "--json", "reviews,comments"});
    if (!top.succeeded()) {
        if (error) *error = failureText(QStringLiteral("gh pr view"), top);
        return {};
    }
    // gh fills {owner}/{repo} from the repository it runs in.
    const git::ProcessResult inl =
        run(root, {"api", QStringLiteral("repos/{owner}/{repo}/pulls/%1/comments?per_page=100").arg(n)});
    if (!inl.succeeded()) {
        if (error) *error = failureText(QStringLiteral("gh api"), inl);
        return {};
    }
    return reviewPrompt(pr, parseReviews(top.stdoutBytes), parseComments(top.stdoutBytes),
                        parseInlineComments(inl.stdoutBytes));
}

} // namespace gh

// --- PullRequestModel ------------------------------------------------------------------

namespace {
template <typename Work, typename Done>
void inBackground(QObject* receiver, Work work, Done done) {
    using R = decltype(work());
    auto* watcher = new QFutureWatcher<R>(receiver);
    QObject::connect(watcher, &QFutureWatcher<R>::finished, receiver, [watcher, done] {
        done(watcher->result());
        watcher->deleteLater();
    });
    watcher->setFuture(QtConcurrent::run(std::move(work)));
}

QString checkStateName(gh::CheckState s) {
    switch (s) {
    case gh::CheckState::Passed: return "passed";
    case gh::CheckState::Failed: return "failed";
    case gh::CheckState::Pending: return "pending";
    case gh::CheckState::Skipped: return "skipped";
    }
    return {};
}
} // namespace

PullRequestModel::PullRequestModel(QObject* parent) : QObject(parent) {
    m_env.openUrl = [](const QString& url) { QDesktopServices::openUrl(QUrl(url)); };
    m_poll.setSingleShot(true);
    connect(&m_poll, &QTimer::timeout, this, [this] {
        if (m_panelVisible) refresh();
    });
    if (auto* app = qobject_cast<QGuiApplication*>(QCoreApplication::instance())) {
        connect(app, &QGuiApplication::applicationStateChanged, this, [this](Qt::ApplicationState s) {
            if (s == Qt::ApplicationActive && m_panelVisible) ensureFresh();
        });
    }
}

bool PullRequestModel::hiddenByBackend() const {
    // gh runs on this machine; a remote workspace's repository is not here.
    WorkspaceBackend* b = WorkspaceBackend::current();
    return b && b->isRemote();
}

QString PullRequestModel::state() const {
    if (m_root.isEmpty() || hiddenByBackend() || m_branch.isEmpty() || m_branch.startsWith('(')) return "hidden";
    switch (m_availability) {
    case gh::Availability::Missing: return "missing";
    case gh::Availability::Unauthenticated: return "unauthenticated";
    case gh::Availability::Unknown: return "loading";
    case gh::Availability::Ready: break;
    }
    if (!m_snapshot.isGitHub) return m_inFlight && !m_repo ? "loading" : "notGitHub";
    if (m_snapshot.pr) return "pullRequest";
    if (!m_snapshot.error.isEmpty()) return "error";
    if (m_repo && m_branch == m_repo->defaultBranch) return "defaultBranch";
    return "none";
}

QString PullRequestModel::hint() const {
    const QString s = state();
    if (s == "missing") return tr("Install the GitHub CLI (gh) to open PRs");
    if (s == "unauthenticated") return tr("Run gh auth login to open PRs");
    return {};
}

QVariantList PullRequestModel::checks() const {
    QVariantList out;
    if (!m_snapshot.pr) return out;
    for (const gh::Check& c : m_snapshot.pr->checks)
        out << QVariantMap{{"name", c.name}, {"state", checkStateName(c.state)}, {"url", c.url}};
    return out;
}

void PullRequestModel::setPanelVisible(bool visible) {
    if (visible == m_panelVisible) return;
    m_panelVisible = visible;
    if (!visible) m_poll.stop();
    emit changed();
    if (visible) ensureFresh();
}

void PullRequestModel::setFocusedPane(const QString& paneId) {
    if (paneId == m_focusedPane) return;
    m_focusedPane = paneId;
    emit changed();
}

void PullRequestModel::setOperation(const QString& root, const QString& op) {
    if (op == m_operations.value(root)) return;
    if (op.isEmpty()) m_operations.remove(root);
    else m_operations.insert(root, op);
    emit changed();
}

QVariantMap PullRequestModel::known() const {
    QVariantMap out;
    for (auto it = m_known.cbegin(); it != m_known.cend(); ++it)
        if (it->snapshot.pr)
            out.insert(it.key(), QVariantMap{{"number", it->snapshot.pr->number}, {"branch", it->branch}});
    return out;
}

void PullRequestModel::remember() {
    if (!m_root.isEmpty()) m_known.insert(m_root, Known{m_branch, m_snapshot, m_repo, m_lastRefresh});
}

void PullRequestModel::invalidate(const QString& root) {
    if (const auto it = m_known.find(root); it != m_known.end()) it->fetched.invalidate();
    if (root == m_root) refresh();
}

void PullRequestModel::setRepository(const QString& root, const QString& branch) {
    if (root == m_root && branch == m_branch) return;
    const bool newRoot = root != m_root;
    m_root = root;
    m_branch = branch;
    ++m_generation;
    m_snapshot = gh::Snapshot{};
    if (newRoot) {
        m_repo.reset();
        m_repoRoot.clear();
    } else {
        m_snapshot.isGitHub = m_repo.has_value();
    }
    m_poll.stop();
    m_pollMs = kPollMs;
    m_lastRefresh.invalidate();
    m_stale = true;
    // A worktree seen before shows what it showed then, and fetches again
    // only when that is old.
    const auto known = m_known.constFind(root);
    if (known != m_known.constEnd() && known->branch == branch && !branch.isEmpty()) {
        m_snapshot = known->snapshot;
        m_repo = known->repo;
        m_repoRoot = known->repo ? root : QString();
        m_lastRefresh = known->fetched;
        m_stale = !m_lastRefresh.isValid();
        schedulePoll(pending());
    }
    emit changed();
    if (m_panelVisible) ensureFresh();
}

void PullRequestModel::ensureFresh() {
    if (state() == "hidden") return;
    if (m_stale || !m_lastRefresh.isValid() || m_lastRefresh.elapsed() > kFreshMs ||
        m_availability != gh::Availability::Ready)
        refresh();
}

void PullRequestModel::refresh() {
    if (m_root.isEmpty() || hiddenByBackend() || m_branch.isEmpty() || m_branch.startsWith('(')) return;
    if (m_inFlight) {
        m_againWhenDone = true;
        return;
    }
    m_stale = false;
    m_inFlight = true;
    // A manual refresh (or one after `gh auth login`) re-checks gh itself.
    const gh::Availability known =
        m_availability == gh::Availability::Ready && !m_recheckAvailability ? m_availability : gh::Availability::Unknown;
    m_recheckAvailability = false;
    const int generation = ++m_generation;
    const QString root = m_root;
    const std::optional<gh::RepoInfo> repo = m_repoRoot == root ? m_repo : std::nullopt;
    emit changed();
    inBackground(
        this, [root, known, repo] { return gh::fetch(root, known, repo); },
        [this, generation](const gh::Snapshot& s) {
            m_inFlight = false;
            if (generation == m_generation) applySnapshot(s);
            if (m_againWhenDone) {
                m_againWhenDone = false;
                refresh();
            } else {
                emit changed();
            }
            emit refreshed();
        });
}

void PullRequestModel::applySnapshot(const gh::Snapshot& s) {
    const int previousPending = pending();
    m_availability = s.availability;
    if (s.availability != gh::Availability::Ready) m_recheckAvailability = true;
    if (s.repo) {
        m_repo = s.repo;
        m_repoRoot = m_root;
    }
    m_snapshot = s;
    m_lastRefresh.start();
    if (s.availability == gh::Availability::Ready && s.error.isEmpty()) remember();
    schedulePoll(previousPending);
    emit changed();
}

void PullRequestModel::schedulePoll(int previousPending) {
    // Only a PR with checks still running is worth polling, and only on screen.
    // A closed or merged PR's leftover runs don't matter any more.
    const bool open = m_snapshot.pr && m_snapshot.pr->displayState() != QLatin1String("closed")
                      && m_snapshot.pr->displayState() != QLatin1String("merged");
    if (!open || pending() == 0 || !m_panelVisible) {
        m_poll.stop();
        m_pollMs = kPollMs;
        return;
    }
    if (pending() != previousPending) m_pollMs = kPollMs;
    m_poll.start(m_pollMs);
    m_pollMs = std::min(m_pollMs * 2, kMaxPollMs);
}

void PullRequestModel::openInBrowser() {
    const QString u = !url().isEmpty() ? url() : (m_repo ? m_repo->url : QString());
    if (!u.isEmpty() && m_env.openUrl) m_env.openUrl(u);
}

void PullRequestModel::prepareCreate() {
    if (m_root.isEmpty() || !operation().isEmpty()) return;
    setOperation(m_root, "prepare");
    const QString root = m_root, base = defaultBranch(), branch = m_branch;
    inBackground(
        this, [root, base, branch] { return gh::draftFor(root, base, branch); },
        [this, root](const gh::Draft& d) {
            setOperation(root, {});
            emit createDraftReady(d.title, d.body, root);
        });
}

void PullRequestModel::create(const QString& title, const QString& body, bool draft, const QString& in,
                              const QString& into) {
    const QString root = in.isEmpty() ? m_root : in;
    const QString base = in.isEmpty() ? defaultBranch() : into;
    if (root.isEmpty()) return;
    if (const QString op = m_operations.value(root); !op.isEmpty()) {
        // The dialog waits for an answer.
        if (op != QLatin1String("create")) emit createFailed(tr("Still busy with this branch. Try again in a moment."), root);
        return;
    }
    if (title.trimmed().isEmpty()) {
        emit createFailed(tr("A pull request needs a title."), root);
        return;
    }
    setOperation(root, "create");
    const QString t = title.trimmed();
    inBackground(
        this, [root, base, t, body, draft] { return gh::createPullRequest(root, base, t, body, draft); },
        [this, root](const gh::CreateResult& r) {
            setOperation(root, {});
            if (r.error.isEmpty()) emit created(r.url, root);
            else emit createFailed(r.error, root);
            if (root == m_root) m_stale = true;
            invalidate(root);
        });
}

// To an agent in `root`, the worktree the prompt is about, even when another
// is shown by now.
void PullRequestModel::deliver(const QString& root, const QString& text, const QString& what) {
    const QList<reviewcomments::AgentPane> panes = m_env.agentPanes ? m_env.agentPanes() : QList<reviewcomments::AgentPane>{};
    const QString target = gh::pickAgentPane(panes, root, m_focusedPane);
    if (!target.isEmpty() && m_env.sendToAgent && m_env.sendToAgent(target, text)) {
        QString label;
        for (const auto& p : panes)
            if (p.id == target) label = p.label;
        emit handedOff(tr("Sent %1 to %2.").arg(what, label.isEmpty() ? tr("the agent") : label), root);
        return;
    }
    if (m_env.copyToClipboard) m_env.copyToClipboard(text);
    emit handedOff(tr("No agent is running in this repository, so %1 were copied to the clipboard.").arg(what), root);
}

void PullRequestModel::sendFailuresToAgent() {
    if (!m_snapshot.pr || failed() == 0 || !operation().isEmpty()) return;
    setOperation(m_root, "failures");
    const QString root = m_root;
    const gh::PullRequest pr = *m_snapshot.pr;
    inBackground(
        this, [root, pr] { return gh::fetchFailurePrompt(root, pr); },
        [this, root](const QString& prompt) {
            setOperation(root, {});
            deliver(root, prompt, tr("the CI failures"));
        });
}

void PullRequestModel::sendReviewCommentsToAgent() {
    if (!m_snapshot.pr || !operation().isEmpty()) return;
    setOperation(m_root, "reviews");
    const QString root = m_root;
    const gh::PullRequest pr = *m_snapshot.pr;
    inBackground(
        this,
        [root, pr] {
            QString error;
            QString prompt = gh::fetchReviewPrompt(root, pr, &error);
            return std::pair{prompt, error};
        },
        [this, root](const std::pair<QString, QString>& r) {
            setOperation(root, {});
            if (!r.second.isEmpty()) emit handedOff(r.second, root);
            else if (r.first.isEmpty()) emit handedOff(tr("This pull request has no review comments yet."), root);
            else deliver(root, r.first, tr("the review comments"));
        });
}
