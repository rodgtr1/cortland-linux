#pragma once

#include "gitservice.h"
#include "reviewcomments.h"

#include <QByteArray>
#include <QDateTime>
#include <QElapsedTimer>
#include <QHash>
#include <QList>
#include <QObject>
#include <QString>
#include <QStringList>
#include <QTimer>
#include <QVariantList>
#include <QVariantMap>
#include <functional>
#include <optional>

// GitHub pull requests through the GitHub CLI (`gh`), as Claude Code's
// desktop app, vibe-kanban and emdash do it: gh owns the login and the token,
// Cortland only runs it (always with the worktree root as the working
// directory, so the branch gh sees is the pane's) and reads its --json output.
//
// The free functions are pure parsing and prompt building, testable without
// gh; runGh and the fetch functions block and run on a worker thread.
namespace gh {

// What a check's result means for the summary counts.
enum class CheckState { Passed, Failed, Pending, Skipped };

struct Check {
    QString name;      // a CheckRun's name or a StatusContext's context
    QString workflow;  // a CheckRun's workflowName; empty for a status
    CheckState state = CheckState::Pending;
    QString url;       // detailsUrl / targetUrl
    qint64 runId = 0;  // GitHub Actions run id from the url, 0 when none
    QDateTime startedAt;
};

struct PullRequest {
    int number = 0;
    QString url;
    QString state;  // OPEN, MERGED, CLOSED
    bool draft = false;
    QString title;
    QString base;
    QString head;
    QString reviewDecision;  // APPROVED, CHANGES_REQUESTED, REVIEW_REQUIRED, or empty
    QList<Check> checks;

    int count(CheckState s) const;
    // "open", "draft", "merged" or "closed".
    QString displayState() const;
};

struct RepoInfo {
    QString url;
    QString nameWithOwner;
    QString defaultBranch;
};

struct Review {
    QString author;
    QString state;  // APPROVED, CHANGES_REQUESTED, COMMENTED, ...
    QString body;
};

struct Comment {
    QString author;
    QString body;
};

struct InlineComment {
    QString author;
    QString path;
    int line = 0;
    bool outdated = false;  // `line` is null: the code moved, original_line is shown
    QString body;
};

struct FailedLog {
    QString checkName;
    qint64 runId = 0;
    QString log;  // gh run view --log-failed, already trimmed
};

// --- pure parsing --------------------------------------------------------------------

// One statusCheckRollup entry: a CheckRun (status + conclusion) or a
// StatusContext (state), mapped as `gh pr checks` does.
CheckState checkRunState(const QString& status, const QString& conclusion);
CheckState statusContextState(const QString& state);
// The Actions run id in a check's detailsUrl
// (https://github.com/o/r/actions/runs/<id>/job/<job>), 0 when there is none.
qint64 runIdFromUrl(const QString& url);
// `gh pr view --json number,url,state,isDraft,title,baseRefName,headRefName,
// reviewDecision,statusCheckRollup`. Re-runs of one check keep only the
// latest. nullopt for anything that is not that object.
std::optional<PullRequest> parsePullRequest(const QByteArray& json);
// `gh repo view --json url,nameWithOwner,defaultBranchRef`.
std::optional<RepoInfo> parseRepoInfo(const QByteArray& json);
// `gh pr view --json reviews,comments`.
QList<Review> parseReviews(const QByteArray& json);
QList<Comment> parseComments(const QByteArray& json);
// `gh api repos/{owner}/{repo}/pulls/N/comments`.
QList<InlineComment> parseInlineComments(const QByteArray& json);
// The PR url `gh pr create` prints (its last https:// line), or empty.
QString urlFromCreateOutput(const QString& output);
// Whether `gh pr view` failed only because the branch has no PR.
bool isNoPullRequest(const QString& stderrText);
// Whether gh failed because it is not logged in.
bool isAuthFailure(const QString& stderrText);

// The last `maxLines` lines of `gh run view --log-failed` output, readable:
// ANSI colour and per-line timestamps stripped, the job/step columns turned
// into a "[job / step]" header where they change.
QString tidyFailedLog(const QString& log, int maxLines);

// --- prompts -------------------------------------------------------------------------

// Asks the agent to fix the failed checks: each failed check with its link,
// then the logs' tails.
QString failurePrompt(const PullRequest& pr, const QList<FailedLog>& logs);
// Asks the agent to address the PR's review feedback. Empty when there is none.
QString reviewPrompt(const PullRequest& pr, const QList<Review>& reviews, const QList<Comment>& comments,
                     const QList<InlineComment>& inline_);

// The pane to hand a prompt to: the focused pane when it runs an agent in
// `root`, else the first agent pane in `root`; empty for none.
QString pickAgentPane(const QList<reviewcomments::AgentPane>& panes, const QString& root, const QString& focused);

// The PR draft the Open PR dialog starts from: one commit gives its subject
// and no body; several give the last subject and a bullet list of all of them;
// none gives the branch name.
struct Draft {
    QString title;
    QString body;
};
Draft draftFrom(const QStringList& subjectsOldestFirst, const QString& branch);

// --- running gh (blocking; worker threads) -------------------------------------------

constexpr int kDefaultTimeoutMs = 60 * 1000;
constexpr int kLogTailLines = 150;

// Whether a `gh` executable is on PATH.
bool installed();
// Runs `gh <args>` in `root` without prompts, colour, pager or update notices.
git::ProcessResult run(const QString& root, const QStringList& args, int timeoutMs = kDefaultTimeoutMs);

enum class Availability { Unknown, Missing, Unauthenticated, Ready };
Availability checkAvailability();

// One refresh: the repository's GitHub info (unless already known) and the
// branch's pull request.
struct Snapshot {
    Availability availability = Availability::Unknown;
    bool isGitHub = false;
    std::optional<RepoInfo> repo;
    std::optional<PullRequest> pr;  // nullopt: no PR for the branch (or an error)
    QString error;                  // a failure worth a line in the panel
};
Snapshot fetch(const QString& root, Availability known, const std::optional<RepoInfo>& knownRepo);

struct CreateResult {
    QString url;
    QString error;
};
// Pushes the branch first when it has no upstream (`git push -u origin HEAD`)
// or unpushed commits, then `gh pr create`.
CreateResult createPullRequest(const QString& root, const QString& base, const QString& title, const QString& body,
                               bool draft);
// Commit subjects since `base` (oldest first) for the dialog.
Draft draftFor(const QString& root, const QString& base, const QString& branch);
// The prompts, fetching logs or review comments first.
QString fetchFailurePrompt(const QString& root, const PullRequest& pr);
QString fetchReviewPrompt(const QString& root, const PullRequest& pr, QString* error);

} // namespace gh

// The Changes panel's PR section (and the changes pane's PR button): the PR
// for the selected worktree's branch, its checks, and handing CI
// failures or review comments to an agent.
//
// One `gh pr view --json` per refresh. It refreshes when the repository or
// branch changes while the panel shows, when the panel is shown, after a
// push or commit, and when the window regains focus; it polls only while
// checks are pending and the panel is visible (30 s, backing off to 2 min).
// What it learned about a worktree is kept, so going back to one shows its PR
// at once. An operation keeps the worktree it was started for, whatever is
// shown when it finishes; its signals carry that root.
class PullRequestModel : public QObject {
    Q_OBJECT
    Q_PROPERTY(QString repositoryRoot READ repositoryRoot NOTIFY changed)
    Q_PROPERTY(QString branch READ branch NOTIFY changed)
    // hidden (no repo, remote workspace, detached HEAD), missing (no gh),
    // unauthenticated, notGitHub, defaultBranch, loading, none (no PR yet),
    // pullRequest, error.
    Q_PROPERTY(QString state READ state NOTIFY changed)
    Q_PROPERTY(QString hint READ hint NOTIFY changed)
    Q_PROPERTY(QString error READ error NOTIFY changed)
    Q_PROPERTY(bool loading READ loading NOTIFY changed)
    // "create", "prepare", "failures", "reviews", or empty.
    Q_PROPERTY(QString operation READ operation NOTIFY changed)
    Q_PROPERTY(QString defaultBranch READ defaultBranch NOTIFY changed)
    Q_PROPERTY(int number READ number NOTIFY changed)
    Q_PROPERTY(QString title READ title NOTIFY changed)
    Q_PROPERTY(QString url READ url NOTIFY changed)
    // open, draft, merged, closed
    Q_PROPERTY(QString prState READ prState NOTIFY changed)
    Q_PROPERTY(QString reviewDecision READ reviewDecision NOTIFY changed)
    Q_PROPERTY(int passed READ passed NOTIFY changed)
    Q_PROPERTY(int failed READ failed NOTIFY changed)
    Q_PROPERTY(int pending READ pending NOTIFY changed)
    // [{name, state ("passed"/"failed"/"pending"/"skipped"), url}]
    Q_PROPERTY(QVariantList checks READ checks NOTIFY changed)
    // {worktree root: {number, branch}} for the pull requests seen so far.
    Q_PROPERTY(QVariantMap known READ known NOTIFY changed)
    Q_PROPERTY(bool panelVisible READ panelVisible WRITE setPanelVisible NOTIFY changed)
    // The window's active pane, preferred when handing a prompt to an agent.
    Q_PROPERTY(QString focusedPane READ focusedPane WRITE setFocusedPane NOTIFY changed)

public:
    struct Environment {
        std::function<QList<reviewcomments::AgentPane>()> agentPanes;
        std::function<bool(const QString& paneId, const QString& text)> sendToAgent;
        std::function<void(const QString& text)> copyToClipboard;
        std::function<void(const QString& url)> openUrl;
    };
    explicit PullRequestModel(QObject* parent = nullptr);
    void setEnvironment(const Environment& environment) { m_env = environment; }

    QString repositoryRoot() const { return m_root; }
    QString branch() const { return m_branch; }
    QString state() const;
    QString hint() const;
    QString error() const { return m_snapshot.error; }
    bool loading() const { return m_inFlight; }
    QString operation() const { return m_operations.value(m_root); }
    QString defaultBranch() const { return m_repo ? m_repo->defaultBranch : QString(); }
    int number() const { return m_snapshot.pr ? m_snapshot.pr->number : 0; }
    QString title() const { return m_snapshot.pr ? m_snapshot.pr->title : QString(); }
    QString url() const { return m_snapshot.pr ? m_snapshot.pr->url : QString(); }
    QString prState() const { return m_snapshot.pr ? m_snapshot.pr->displayState() : QString(); }
    QString reviewDecision() const { return m_snapshot.pr ? m_snapshot.pr->reviewDecision : QString(); }
    int passed() const { return m_snapshot.pr ? m_snapshot.pr->count(gh::CheckState::Passed) : 0; }
    int failed() const { return m_snapshot.pr ? m_snapshot.pr->count(gh::CheckState::Failed) : 0; }
    int pending() const { return m_snapshot.pr ? m_snapshot.pr->count(gh::CheckState::Pending) : 0; }
    QVariantList checks() const;
    QVariantMap known() const;
    bool panelVisible() const { return m_panelVisible; }
    void setPanelVisible(bool visible);
    QString focusedPane() const { return m_focusedPane; }
    void setFocusedPane(const QString& paneId);
    int pollIntervalMs() const { return m_pollMs; }
    bool polling() const { return m_poll.isActive(); }

    // Follows the Changes panel's repository and branch. A change refreshes when
    // the panel shows, else marks the model stale.
    Q_INVOKABLE void setRepository(const QString& root, const QString& branch);
    // `root`'s pull request may have changed (a push there): fetched again now
    // if it is the one shown, else when it next is.
    void invalidate(const QString& root);
    // Refreshes now; also re-checks gh's install and login.
    Q_INVOKABLE void refresh();
    // Refreshes when stale or older than a minute (the changes pane calls
    // this when it shows).
    Q_INVOKABLE void ensureFresh();
    Q_INVOKABLE void openInBrowser();
    // Builds the Open PR dialog's title and body; createDraftReady answers.
    Q_INVOKABLE void prepareCreate();
    // `root` and `base`: the worktree and default branch the dialog was opened
    // for; empty for the ones shown.
    Q_INVOKABLE void create(const QString& title, const QString& body, bool draft, const QString& root = {},
                            const QString& base = {});
    Q_INVOKABLE void sendFailuresToAgent();
    Q_INVOKABLE void sendReviewCommentsToAgent();

    static constexpr int kPollMs = 30'000;
    static constexpr int kMaxPollMs = 120'000;
    static constexpr int kFreshMs = 60'000;

signals:
    void changed();
    // A refresh landed (tests wait on it).
    void refreshed();
    void createDraftReady(const QString& title, const QString& body, const QString& root);
    void created(const QString& url, const QString& root);
    void createFailed(const QString& error, const QString& root);
    // A prompt went to an agent or the clipboard; `note` says which.
    void handedOff(const QString& note, const QString& root);

private:
    void applySnapshot(const gh::Snapshot& s);
    void schedulePoll(int previousPending);
    void deliver(const QString& root, const QString& text, const QString& what);
    void setOperation(const QString& root, const QString& op);
    void remember();
    bool hiddenByBackend() const;

    Environment m_env;
    QString m_root;
    QString m_branch;
    QString m_focusedPane;
    bool m_panelVisible = false;
    bool m_stale = false;
    bool m_inFlight = false;
    bool m_againWhenDone = false;
    bool m_recheckAvailability = true;
    int m_generation = 0;
    QHash<QString, QString> m_operations;  // by root
    struct Known {
        QString branch;
        gh::Snapshot snapshot;
        std::optional<gh::RepoInfo> repo;
        QElapsedTimer fetched;
    };
    QHash<QString, Known> m_known;  // by root
    gh::Availability m_availability = gh::Availability::Unknown;
    std::optional<gh::RepoInfo> m_repo;
    QString m_repoRoot;  // the root m_repo belongs to
    gh::Snapshot m_snapshot;
    QElapsedTimer m_lastRefresh;
    QTimer m_poll;
    int m_pollMs = kPollMs;
};
