#pragma once

#include <QHash>
#include <QObject>
#include <QString>
#include <QStringList>
#include <QVariantList>
#include <functional>
#include <optional>

// Git worktrees for parallel agents (docs/protocol.md §3.12, §3.21–3.23).
// The functions in `worktree` block on git and are meant to run off the main
// thread; WorktreeModel runs them in the background for the Changes panel.
namespace worktree {

struct Info {
    QString path;
    QString branch;  // without refs/heads/; empty when detached
    QString head;
    bool detached = false;
    bool locked = false;
    bool bare = false;
};

// Either a value or the protocol's error message.
template <typename T>
struct Result {
    std::optional<T> value;
    QString error;
    static Result ok(T v) { return {std::move(v), {}}; }
    static Result fail(QString e) { return {std::nullopt, std::move(e)}; }
};

inline const QString kNotARepository =
    QStringLiteral("Not a git repository — worktree commands need a directory inside one");

QString repositoryRoot(const QString& directory);
// The workspace among `sandboxRoots` (those sandboxed panes can write) that
// holds the repository at `root` without being it, or empty. Such a nested
// repository's .git (config, hooks) is the sandbox's to write, so no git runs
// in it from out here: a clean filter or hook it chose would run unsandboxed.
// The workspace itself counts only when it's among `unprotected`: there the
// sandbox could write its git config (it became a repository after the pane
// started, say), elsewhere that's mounted read-only. A gitlink to the nested
// one is never recursed into.
struct SandboxRoots {
    SandboxRoots(const QStringList& all = {}, const QStringList& unprotected = {}) : all(all), unprotected(unprotected) {}
    QStringList all;
    QStringList unprotected;  // of `all`
};
QString sandboxWorkspaceHolding(const QString& root, const SandboxRoots& sandboxRoots);
// The main checkout of the repository holding `directory`, a worktree's too
// (canonical), or empty.
QString mainCheckout(const QString& directory);
bool isValidBranchName(const QString& branch);
QList<Info> parsePorcelain(const QString& output);
// <parent of repo>/<repo name>.worktrees/<branch with / as ->
QString pathForBranch(const QString& branch, const QString& repoRoot);

Result<QList<Info>> list(const QString& directory);
// The worktree for `branch`, created (with the branch, if it doesn't exist)
// when there isn't one yet.
// - Trusted: the person's own checkout and branch; hooks and links work as git
//   and .worktreeinclude normally do (but where a sandboxed agent has worked,
//   the hooks it can change are skipped, as everywhere: gitguard.h).
// - UntrustedBranch: the repository at `directory` is the person's own, but the
//   branch or worktree may hold content a sandboxed agent wrote (the queue's
//   worktrees). Hooks from inside the checkout or worktrees are skipped
//   (.git/hooks and an absolute core.hooksPath outside the checkout still run,
//   unless a hook there is a link into the checkout),
//   and .worktreeinclude never writes through a link the branch has. Git
//   filters are limited too: see safeCheckoutArgs.
// - SandboxWritable: a sandboxed agent can write the files at `directory`, and
//   git and the copying here run outside its sandbox. No hook runs at all,
//   filters are limited as for UntrustedBranch, and no link .worktreeinclude names is followed (it may lead to ~/.ssh).
enum class Source { Trusted, UntrustedBranch, SandboxWritable };
Result<QString> ensure(const QString& branch, const QString& directory, Source source = Source::Trusted);
// Extra git arguments (`-c core.hooksPath=/dev/null`, or empty) for running
// hook-executing git commands (rebase, worktree add) on a branch or worktree an
// agent can write: keeps .git/hooks and an absolute core.hooksPath outside the
// checkout and its worktrees working, and disables any hooksPath that resolves
// into content an agent can write, or whose folder has a hook that's a link into
// it, and .git/hooks of a repository a sandbox could have made
// (gitguard::hookFolder).
QStringList safeHookArgs(const QString& repoRoot, const QString& worktreePath = {});
// A git command that's about to write a branch an agent can write into a
// worktree: `worktree add` (`replays` empty, `existing` false), or a
// fast-forward or rebase of a worktree that's there.
struct Checkout {
    QString root;      // the checkout `worktree add` runs in
    QString worktree;  // where the files go
    QString branch;    // the new worktree's, made yet or not; empty: detached
    QString commit;    // what's written: a commit or ref
    bool existing = false;  // the command runs in `worktree`, which is there
    QString since;     // a rebase: the commits since this one are replayed onto `commit`
    bool noHooks = false;  // no hook at all, not even the person's own
};
// The git arguments (`-c …`) that keep it from running a program an agent
// supplied, or why it mustn't run at all (nothing was changed). They hold
// safeHookArgs, and:
// - turn off every filter but Git LFS's, git-crypt's and `cat`. If a file the
//   command could write or clean uses another, that's an error: such a file is
//   never written unfiltered. (Git refuses too if one turns up afterwards.)
// - turn off hooks defined in git config, but for a program outside the
//   checkout and its worktrees when hooks are allowed.
// The config is read as the worktree will see it (`includeIf` for its branch).
// An error too when git would read config from a file an agent can write, or
// can't answer. For `rebase --abort`, pass what the rebase got.
Result<QStringList> safeCheckoutArgs(const Checkout& checkout);
Result<QString> remove(const QString& branch, const QString& directory, bool force);
Result<QString> prune(const QString& directory);
// Merges `branch` into the primary checkout, which must be clean; a failed
// merge is aborted so the primary checkout is left as it was. One at a time
// per repository, whichever window or process asks (a lock file in its git
// folder, let go if its holder dies): a second one waits up to `waitMs`, then
// looks at the checkout as the first left it.
Result<QString> merge(const QString& branch, const QString& directory, int waitMs = 60000);
QString mergeLockPath(const QString& directory);  // that lock file; empty for a repository on another host
// Stages all changes in `path` (`git add -A`) and commits with `message`.
Result<QString> commitAll(const QString& path, const QString& message);
// Commits on `branch` not yet reachable from `target` (0 on error or equal).
int commitsAhead(const QString& directory, const QString& target, const QString& branch);
// commitsAhead for every local branch at once, by branch name; empty when
// git can't (before 2.41).
QHash<QString, int> commitsAheadOf(const QString& directory, const QString& target);
// The primary checkout's branch ("HEAD" when detached); empty outside a
// repository.
QString primaryBranch(const QString& directory);
// `git status --porcelain` lines for `path`, at most `limit`: what
// "Stage all" would take.
QStringList uncommittedFiles(const QString& path, int limit = 50);
// True when the checkout at `path` has uncommitted changes.
bool isDirty(const QString& path);
// Changed and conflicted file counts from `git status`; nothing when git
// can't read the checkout (which callers treat as dirty).
struct StatusSummary {
    int changed = 0;
    int conflicted = 0;
    bool clean() const { return changed == 0 && conflicted == 0; }
};
std::optional<StatusSummary> statusSummary(const QString& path);
// The Remove dialog's text and whether Remove Anyway forces, as on the Mac:
// only a worktree the dialog warned about is forced. `ahead` commits on the
// branch that `target` lacks are named, since the branch (and they) stay.
QString removeMessage(const QString& name, const std::optional<StatusSummary>& summary, bool hasPane,
                      int ahead = 0, const QString& target = {});

// A CLI's path: on PATH, else in the usual user and system bin folders (mise's
// shims, ~/.local/bin, /usr/local/bin, /usr/bin), as a desktop launch's PATH
// may lack them. Empty when it isn't installed.
QString findTool(const QString& name);

} // namespace worktree

// The Changes panel's list of worktrees. Which of them is selected is
// ChangesSelection's business; the operations here name the worktree and
// repository they are for, since either may no longer be the one shown.
class WorktreeModel : public QObject {
    Q_OBJECT
    Q_PROPERTY(QString repositoryRoot READ repositoryRoot NOTIFY changed)
    // [{path, branch, head, detached, locked, primary, dirty, name}]
    Q_PROPERTY(QVariantList worktrees READ worktrees NOTIFY changed)
    Q_PROPERTY(bool busy READ busy NOTIFY busyChanged)
    Q_PROPERTY(QString message READ message NOTIFY messageChanged)
    // Git's own output behind `message`, shown smaller beneath it.
    Q_PROPERTY(QString messageDetail READ messageDetail NOTIFY messageChanged)
    // "ok", "error", or "" for a plain note.
    Q_PROPERTY(QString messageKind READ messageKind NOTIFY messageChanged)
    // What the running command is doing, e.g. "Merging 'x' into 'main'…".
    Q_PROPERTY(QString activity READ activity NOTIFY busyChanged)
    Q_PROPERTY(QString gitMissingMessage READ gitMissingMessage NOTIFY changed)

public:
    explicit WorktreeModel(QObject* parent = nullptr);

    QString repositoryRoot() const { return m_root; }
    QVariantList worktrees() const { return m_items; }
    // The workspaces sandboxed panes can write, asked at each refresh: a
    // repository nested in one is never listed (worktree::sandboxWorkspaceHolding).
    void setSandboxRoots(std::function<worktree::SandboxRoots()> roots) { m_sandboxRoots = std::move(roots); }
    bool busy() const { return m_busy > 0; }
    QString message() const { return m_message; }
    QString messageDetail() const { return m_messageDetail; }
    QString messageKind() const { return m_messageKind; }
    QString activity() const { return m_activity; }
    QString gitMissingMessage() const;

    // Lists the worktrees of the repository containing `directory`.
    Q_INVOKABLE void refresh(const QString& directory);
    // `agent` is "", "claude", or "codex": the command the new tab runs.
    // `sandbox`: open it in a sandboxed tab; `network`: whether that keeps the
    // network.
    Q_INVOKABLE void create(const QString& branch, const QString& agent, bool sandbox = false, bool network = true);
    // `path` and `primary`: the worktree and its main checkout, as the list
    // gave them when the question was asked.
    Q_INVOKABLE void remove(const QString& path, const QString& branch, bool force, const QString& primary);
    // Merges into `target`, the branch of the checkout at `primary`.
    Q_INVOKABLE void merge(const QString& path, const QString& branch, const QString& primary, const QString& target);
    Q_INVOKABLE void commitAndMerge(const QString& path, const QString& branch, const QString& message,
                                    const QString& primary, const QString& target);
    Q_INVOKABLE void prune();
    // A fresh status read for the Remove dialog (the row's is from the
    // last refresh), off the GUI thread: emits
    // removeChecked({path, branch, message, force, warn}); `warn` is whether
    // the message is a warning (Remove Anyway) rather than a plain question.
    Q_INVOKABLE void removeCheck(const QString& path, const QString& name, bool hasPane, const QString& target = {});
    // A fresh status read for the Merge dialog, off the GUI thread: emits
    // mergeChecked({path, branch, canMerge, message, ahead, uncommitted, files}).
    Q_INVOKABLE void checkMerge(const QString& path, const QString& branch, const QString& target);
    Q_INVOKABLE void clearMessage();

signals:
    void changed();
    void busyChanged();
    void messageChanged();
    void mergeChecked(const QVariantMap& check);
    void removeChecked(const QVariantMap& check);
    // A merge landed; the panel offers to remove the worktree.
    // The worktree at `path` is gone.
    void removed(const QString& path, const QString& primary);
    void mergeSucceeded(const QString& branch, const QString& path);
    // A worktree to open in a tab, running `command` when it isn't empty.
    void openRequested(const QString& path, const QString& command, bool sandbox, bool network);

private:
    template <typename Work, typename Done>
    void runInBackground(Work work, Done done, const QString& activity = {});
    // `root` is the repository the message is about; the message is
    // dropped once the panel shows a different repository.
    void setMessage(const QString& m, const QString& root, const QString& kind = {}, const QString& detail = {});
    // The primary checkout's path: what a message's repository is known by,
    // so it stays up while the panel moves between worktrees.
    QString primaryPath() const;
    void connectToBackend();

    QString m_directory;
    QString m_root;
    std::function<worktree::SandboxRoots()> m_sandboxRoots;
    QVariantList m_items;
    int m_busy = 0;
    int m_refreshGeneration = 0;
    QString m_message;
    QString m_messageRoot;
    QString m_messageDetail;
    QString m_messageKind;
    QString m_activity;
    QMetaObject::Connection m_backendReconnectConn;
    QMetaObject::Connection m_backendGitMissingConn;
};
