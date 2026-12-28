#pragma once

#include "gitguard.h"

#include <QByteArray>
#include <QChar>
#include <QHash>
#include <QList>
#include <QMap>
#include <QString>
#include <QStringList>
#include <functional>
#include <optional>

// The git engine behind the Changes panel and the changes pane, ported from the
// Mac app's GitService and GitStatusModel. Everything here blocks on git and is
// meant to run on a worker thread: each call takes the repository root
// explicitly and nothing is shared between calls, so two threads can use the
// same Service at once.
namespace git {

// Backstop for git calls that are normally sub-second, so a wedged child
// (a stalled network filesystem, a prompt we could not suppress) cannot hang a
// worker thread forever.
constexpr int kDefaultTimeoutMs = 2 * 60 * 1000;
// Commit, pull, push, and fetch are started by the user and can run long (a
// big push on a slow link, a pre-commit hook running tests).
constexpr int kUserOperationTimeoutMs = 30 * 60 * 1000;

struct Error {
    enum Kind {
        None,
        GitFailed,       // git ran and exited non-zero
        TimedOut,        // git overran its timeout and was killed
        FailedToStart,   // git could not be run at all
        GitNotInstalled, // git binary is not installed on the host
        InvalidArgument, // the request itself was refused (an empty commit message)
        Io,              // a file operation outside git failed
        NoRewindUndo,    // undoRewind found no undo snapshot
        RestoreBlocked,  // something a rewind would not delete stands where a file goes back
    };
    Kind kind = None;
    QString command;  // the git subcommand, for GitFailed and TimedOut
    QString detail;   // git's stderr (trimmed) or an explanation
    QString path;     // RestoreBlocked: the repository-relative path in the way
    bool isDirectory = false;  // RestoreBlocked: whether that path is a directory

    bool isError() const { return kind != None; }
    // The sentence to show the user.
    QString message() const;

    static Error invalid(const QString& detail) { return {InvalidArgument, {}, detail, {}, false}; }
    static Error io(const QString& detail) { return {Io, {}, detail, {}, false}; }
};

// A value or the reason there is none. A failure is never an empty value.
template <typename T>
struct Result {
    std::optional<T> value;
    Error error;

    bool ok() const { return value.has_value(); }
    const T& operator*() const { return *value; }
    T& operator*() { return *value; }
    const T* operator->() const { return &*value; }
    static Result success(T v) { return {std::move(v), {}}; }
    static Result failure(Error e) { return {std::nullopt, std::move(e)}; }
};

// The value of an operation that only succeeds or fails.
struct Done {};
using VoidResult = Result<Done>;
inline VoidResult succeeded() { return VoidResult::success(Done{}); }

struct RunOptions {
    QMap<QString, QString> env;  // overlaid on the inherited environment
    int timeoutMs = kDefaultTimeoutMs;
    // False sets GIT_OPTIONAL_LOCKS=0, so a read never refreshes or locks the
    // index an agent is about to `git add` into (and never re-fires a watcher).
    bool optionalLocks = true;
    // Git commands the caller will run after this one: it isn't run when one
    // of them would be refused (gitguard.h), so that they don't stop halfway.
    QList<QStringList> next;
};

struct ProcessResult {
    bool started = false;
    bool timedOut = false;
    bool gitMissing = false;
    int exitCode = -1;
    QByteArray stdoutBytes;
    QByteArray stderrBytes;
    QString startError;
    bool refused = false;  // by Cortland (gitguard.h); startError says why
    // A status, in a checkout a sandboxed agent works in: the files it lists
    // as modified that use a filter that's off there, so may not be
    // (gitguard.h).
    QStringList unfiltered;
    // And the hooks a commit or push there would skip.
    gitguard::SkippedHooks skippedHooks;

    bool succeeded() const { return started && !timedOut && exitCode == 0; }
    // Decoded lossily: one byte that is not UTF-8 (a Latin-1 file in a diff)
    // becomes U+FFFD instead of blanking the whole stream.
    QString out() const { return QString::fromUtf8(stdoutBytes); }
    QString err() const { return QString::fromUtf8(stderrBytes); }
};

// Runs `git -C <repositoryRoot> <args>` and waits for it. Sets LC_ALL=C and
// GIT_TERMINAL_PROMPT=0 (and GIT_ASKPASS to `true` when none is set) so git
// never waits on a prompt; kills git when it overruns `options.timeoutMs`.
// Where a sandboxed agent has worked, its filters don't run, and it isn't
// started (startError says why) when that can't be ensured (gitguard.h).
ProcessResult runGit(const QString& repositoryRoot, const QStringList& args, const RunOptions& options = {});

// The files `git <args>`, a porcelain status, lists as modified in the work
// tree that use one of the filters `guard` turned off. `out`: what it printed.
QStringList unfilteredIn(const QString& root, const QStringList& args, const gitguard::Guard& guard, const QByteArray& out);

// The read-only query for the settings that say how `git pull` combines
// commits. cortlandd lets exactly these arguments through for remote windows,
// and no other `git config`.
QStringList pullConfigArgs();

// Whether pullConfigArgs' output has a setting that applies to `branch` (its
// full name): pull.rebase, pull.ff, or that
// branch's own rebase. Another branch's doesn't count.
bool pullIsConfigured(const QString& configOutput, const QString& branch);

// The signature of runGit, so tests can record or fail calls.
using Runner = std::function<ProcessResult(const QString&, const QStringList&, const RunOptions&)>;

// The Error for a git call that did not succeed (the caller checked).
Error failureOf(const QStringList& args, const ProcessResult& result);

// MARK: - Status

enum class FileStatus { Modified, Added, Deleted, Renamed, Copied, Unmerged, Untracked, Ignored, Unmodified };

// The porcelain letter for a status, and back; an unknown letter reads as Unmodified.
FileStatus fileStatusFromChar(QChar c);
QChar statusChar(FileStatus s);
// "Modified", "Added", ..., "Conflict" for Unmerged, "" for Unmodified.
QString displayName(FileStatus s);

// One row of `git status --porcelain`, with the Changes panel's derived state.
struct StatusEntry {
    QString path;          // destination of a rename or copy; untracked dirs end in '/'
    QChar staged = ' ';    // X: index vs HEAD
    QChar unstaged = ' ';  // Y: worktree vs index
    QString originalPath;  // source of a rename or copy; empty otherwise

    bool isUntracked() const { return staged == '?' && unstaged == '?'; }
    bool hasStagedChanges() const { return staged != ' ' && staged != '?'; }
    bool hasUnstagedChanges() const { return unstaged != ' ' && unstaged != '?'; }
    // Unmerged entry from a conflicted merge, rebase, or cherry-pick:
    // UU, AU, UA, DU, UD, AA or DD.
    bool isConflicted() const;
    // What the panel's Stage/Unstage button reads: a conflicted file is never
    // "staged" (staging it marks it resolved).
    bool isStaged() const { return !isConflicted() && staged != ' ' && staged != '?'; }
    // Something staged and nothing unstaged or untracked left, so the review
    // key `s` unstages it.
    bool isFullyStaged() const { return !isConflicted() && !isUntracked() && hasStagedChanges() && !hasUnstagedChanges(); }
    // Porcelain marks an untracked directory (a nested repository) with a
    // trailing slash; discarding it removes the whole subtree.
    bool isDirectory() const { return path.endsWith('/'); }
    QString fileName() const;
    FileStatus stagedStatus() const { return fileStatusFromChar(staged); }
    FileStatus unstagedStatus() const { return fileStatusFromChar(unstaged); }
    // The one status a row shows: Unmerged for a conflict, else the staged
    // status when there is one, else the unstaged one.
    FileStatus displayStatus() const;

    bool operator==(const StatusEntry&) const = default;
};

// Dirty/clean/conflicted at a glance, for a worktree row.
struct StatusSummary {
    int changed = 0;
    int conflicted = 0;
    bool clean() const { return changed == 0 && conflicted == 0; }
    static StatusSummary of(const QList<StatusEntry>& entries);
};

// The porcelain letters a row takes on right after a successful stage
// (`staged` true) or unstage, so a button can flip before the confirming
// status lands. nullopt for a conflicted entry, which only git can answer.
std::optional<std::pair<QChar, QChar>> optimisticStatusChars(const StatusEntry& entry, bool staged);

// One file committed on this branch since it left the default branch.
struct BranchDiffEntry {
    QString path;
    QChar status = 'M';  // M/A/D/R/C..., the similarity score dropped
    FileStatus fileStatus() const;
    bool operator==(const BranchDiffEntry&) const = default;
};

struct Upstream {
    QString name;  // e.g. "origin/main"
    int ahead = 0;
    int behind = 0;
};

// Everything the Changes panel shows for one refresh.
struct RepositoryState {
    QString repositoryRoot;
    QString branch;                  // "(abc1234)" when detached
    std::optional<Upstream> upstream;  // nullopt when the branch has none
    QList<StatusEntry> files;        // full-path order
    // The default branch the "Changes vs" section compares with; empty when
    // the section is hidden (HEAD is the default branch, none was found, or
    // there are no committed changes).
    QString branchDiffBase;
    QList<BranchDiffEntry> branchDiffFiles;  // full-path order
    // Failures that do not stop the panel (branch name, upstream, branch
    // diff), as sentences. A failed status fails the whole refresh instead.
    QStringList warnings;
    QStringList unfiltered;  // ProcessResult::unfiltered of its status
    gitguard::SkippedHooks skippedHooks;  // and its skippedHooks
};

// MARK: - Pure parsing (exposed for tests)

QList<StatusEntry> parseStatusOutput(const QString& output);
std::optional<StatusEntry> parseStatusLine(const QString& line);
// The halves of a rename's `old -> new` field; a name holding " -> " always
// arrives C-quoted, so only an arrow outside the quoted source counts.
QString renameDestination(const QString& rawPath);
std::optional<QString> renameSource(const QString& rawPath);
// Undoes git's C-style quoting ("caf\303\251.txt" -> café.txt).
QString unquotePath(const QString& raw);
QList<BranchDiffEntry> parseNameStatusOutput(const QString& output);
std::optional<BranchDiffEntry> parseNameStatusLine(const QString& line);
// Splits a multi-file patch into per-file patches keyed by the b/ path.
QHash<QString, QString> splitDiffByFile(const QString& output);
std::optional<QString> pathFromDiffHeader(const QString& line);
// A synthetic patch showing a conflicted file's working copy around its
// conflict markers (or whole, when there are none), flagged by a bare
// "conflict" metadata line.
QString conflictMarkerDiff(const QString& relativePath, const QString& content, int contextLines = 3);
// The gitdir a linked worktree's `.git` file points at, verbatim.
std::optional<QString> gitdirPointer(const QString& gitFileContents);
// Sorts by full relative path, so files group by directory.
QList<StatusEntry> sortedByPath(QList<StatusEntry> entries);

class Service {
public:
    explicit Service(Runner runner = {});

    // The working tree root containing `path`; empty when it is not in one.
    QString repositoryRoot(const QString& path) const;

    // Reading
    Result<QList<StatusEntry>> status(const QString& root, QStringList* unfiltered = nullptr,
                                     gitguard::SkippedHooks* skippedHooks = nullptr) const;
    Result<StatusSummary> statusSummary(const QString& root) const;
    Result<QString> currentBranch(const QString& root) const;
    // nullopt when the current branch has no upstream.
    Result<std::optional<Upstream>> upstream(const QString& root) const;
    // origin/HEAD's target, else a local main, else master; nullopt for none.
    Result<std::optional<QString>> defaultBranch(const QString& root) const;
    // `git diff --name-status <base>...HEAD`.
    Result<QList<BranchDiffEntry>> changedFilesAgainstDefaultBranch(const QString& root, const QString& base) const;
    // One Changes panel refresh: status, branch, upstream, and the branch diff.
    Result<RepositoryState> repositoryState(const QString& root) const;

    // Diffs. Every patch is pinned to the format the parsers read (no color,
    // a/ and b/ prefixes, no external diff or textconv driver) whatever the
    // user's config says, and none of them takes index.lock.
    Result<QString> unstagedDiff(const QString& root, const QStringList& paths = {}) const;
    Result<QString> stagedDiff(const QString& root, const QStringList& paths = {}) const;
    // `commit`'s tree against the working tree.
    Result<QString> diffAgainstCommit(const QString& root, const QString& commit, const QStringList& paths = {}) const;
    // The branch's committed work: `git diff <base>...HEAD`.
    Result<QString> diffAgainstDefaultBranch(const QString& root, const QString& base, const QStringList& paths = {}) const;
    // Staged plus unstaged patches keyed by path, from two repo-wide calls;
    // untracked files get a synthetic all-added patch and conflicted ones
    // the conflict-marker view. Every entry gets a key ("No changes" when
    // git has no patch for it).
    Result<QHash<QString, QString>> diffsByPath(const QList<StatusEntry>& entries, const QString& root) const;
    Result<QHash<QString, QString>> diffsAgainstDefaultBranchByPath(const QString& root, const QString& base) const;
    // A synthetic all-added patch for an untracked file (a stub for a
    // directory, a binary file, or one over 1 MB).
    Result<QString> untrackedFileDiff(const QString& relativePath, const QString& root) const;
    QString conflictedFileDiff(const QString& relativePath, const QString& root) const;

    // Changing the repository
    VoidResult stage(const QString& root, const QString& path) const;
    VoidResult unstage(const QString& root, const QString& path) const;
    VoidResult stageAll(const QString& root) const;
    VoidResult unstageAll(const QString& root) const;
    // Throws away the entry's changes: deletes an untracked file or
    // directory (nested repositories survive), unstages and deletes a staged
    // new file, removes a staged rename's or copy's destination (a rename
    // gets its source back), and restores anything else from HEAD (when
    // staged) or the index.
    VoidResult discard(const QString& root, const StatusEntry& entry) const;
    // What commit fails with when there are changes but none are staged.
    static QString nothingStagedMessage();
    // These four return git's output (stdout, then stderr) for the result
    // sheet, and time out after 30 minutes.
    Result<QString> commit(const QString& root, const QString& message) const;
    Result<QString> push(const QString& root) const;
    // Merges when the branch and its upstream both have new commits, unless
    // the person's git config says how to pull (see pullConfigArgs).
    Result<QString> pull(const QString& root) const;
    Result<QString> fetch(const QString& root) const;

    // Any other git command, unchanged.
    ProcessResult run(const QString& root, const QStringList& args, const RunOptions& options = {}) const;
    bool hasHead(const QString& root) const;

private:
    ProcessResult exec(const QString& root, const QStringList& args, int timeoutMs = kDefaultTimeoutMs,
                       bool optionalLocks = true) const;
    Result<QString> userOperation(const QString& root, const QStringList& args) const;
    static Result<QString> userOperationResult(const QStringList& args, const ProcessResult& r);
    Result<QString> patch(const QString& root, QStringList args, const QStringList& paths) const;
    Runner m_runner;
};

} // namespace git
