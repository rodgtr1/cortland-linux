#pragma once

#include "gitservice.h"

#include <QDateTime>
#include <QHash>
#include <QList>
#include <QMutex>
#include <QSet>
#include <QString>
#include <functional>
#include <optional>

// Per-turn working tree snapshots, ported from the Mac app's
// TurnSnapshotService and TurnChangedFilesStore. When a hooked agent starts a
// turn, the pane's repository working tree (tracked changes staged or not,
// plus untracked files that are not ignored) is written through a temporary
// index to a commit under refs/worktree/cortland/turns/<pane>/<sequence>. The
// real index, HEAD, branches, and working tree are never touched. Refs under
// refs/worktree/ are private to each worktree, so one checkout never sees
// another's snapshots. The changes pane's This turn / This session scopes
// compare the working tree with these commits, and Rewind restores them.
namespace turns {

// The four agent states, in AgentStateDetector::State's order, so
// `turns::AgentState(int(detectorState))` converts.
enum class AgentState { Idle, Working, Ready, Done };

inline const QString kRefPrefix = QStringLiteral("refs/worktree/cortland/turns/");
// The working tree as it was before the last rewind. Outside kRefPrefix, so
// listing and retention never see it.
inline const QString kRewindUndoRef = QStringLiteral("refs/worktree/cortland/rewind-undo");
// Snapshots kept per checkout, across all its panes.
constexpr int kRetainedCount = 50;

struct Snapshot {
    QString paneId;  // lowercase UUID, as PaneLayout::newId makes them
    int sequence = 0;
    QString refName;
    QString commit;
    QString head;  // HEAD's commit when taken; empty for a repository with no commits
    QDateTime createdAt;  // UTC, millisecond precision
    // The turn began from idle (a session's first prompt), not from done.
    bool isSessionStart = false;
    bool operator==(const Snapshot&) const = default;
};

// One file that differs between a snapshot and the working tree now.
struct Change {
    QString path;
    git::FileStatus status = git::FileStatus::Modified;  // Modified, Deleted, or Added (created since)
    QString diff;  // the file's patch from the snapshot's content
    bool operator==(const Change&) const = default;
};

struct Metadata {
    QString paneId;
    int sequence = 0;
    QString head;
    QDateTime createdAt;
    bool isSessionStart = false;
    bool operator==(const Metadata&) const = default;
};

struct RestoreBlocker {
    QString path;
    bool isDirectory = false;
    bool operator==(const RestoreBlocker&) const = default;
};

// MARK: - Turn rules

// Whether an agent state change starts a new turn: the pane becomes working
// from done or idle. Working from ready is the same turn resuming after an
// approval, and a gated report maps to working, so it never starts one. Only
// a hook-authoritative pane starts turns: the text heuristics flip working
// and done after every quiet period, so one turn would look like many.
bool startsTurn(AgentState previous, AgentState next, bool hookAuthoritative);
// Whether that turn is also a session start (the pane came from idle).
bool isSessionStart(AgentState previous);

// The snapshot "This turn" compares with. While panes in `workingPanes` (the
// tab's agents mid-turn) are working and the followed pane isn't one of
// them, the turn that began first among them, so the pane shows what the
// running agents are doing live (a lead's short turn while its worker edits
// doesn't hide the worker's changes). Otherwise the newest `followedPane`
// took; when none is followed or it took none here, the newest taken by a
// pane in `tabPanes` (the changes pane's own tab); otherwise the newest in
// the checkout. `snapshots` is oldest first, as list() returns.
std::optional<Snapshot> turnSnapshot(const QList<Snapshot>& snapshots, const QString& followedPane = {},
                                     const QSet<QString>& tabPanes = {}, const QSet<QString>& workingPanes = {});
// The snapshot "This session" compares with: the newest session start of the
// pane turnSnapshot picks, or that pane's oldest retained snapshot when its
// session start was pruned.
std::optional<Snapshot> sessionSnapshot(const QList<Snapshot>& snapshots, const QString& followedPane = {},
                                        const QSet<QString>& tabPanes = {}, const QSet<QString>& workingPanes = {});
// The snapshot a pane's current turn took: its newest, when the turn asked
// for one at `turnStartedAt` (invalid = it did not) and that snapshot is no
// older, so never an earlier turn's.
std::optional<Snapshot> currentTurnSnapshot(const QDateTime& turnStartedAt, const QList<Snapshot>& paneSnapshots);
// The snapshot of a turn that just finished, when the changes pane should
// open on it: done from working or ready, this turn's snapshot exists, and
// the tree differs from it. `changeCount` is asked last, so it can diff lazily.
std::optional<Snapshot> finishedTurnToShow(AgentState previous, AgentState next, const QDateTime& turnStartedAt,
                                           const QList<Snapshot>& paneSnapshots,
                                           const std::function<int(const Snapshot&)>& changeCount);
// The oldest snapshots beyond the newest `keeping`.
QList<Snapshot> snapshotsToPrune(const QList<Snapshot>& snapshots, int keeping);

// MARK: - Pure helpers (exposed for tests)

QString refName(const QString& paneId, int sequence);
// Splits kRefPrefix<pane-uuid>/<sequence>; nullopt for anything else.
std::optional<std::pair<QString, int>> parseRefName(const QString& refName);
// The commit message, metadata as git-style trailers; a session start adds
// `Cortland-Session-Start: true`.
QString commitMessage(const QString& paneId, int sequence, const QString& head, const QDateTime& createdAt,
                      bool isSessionStart = false);
// nullopt when a required trailer is missing; the session start one defaults to false.
std::optional<Metadata> parseMetadata(const QString& message);
// `for-each-ref` output (fields split by 0x1F, records by 0x1E) to snapshots,
// oldest first. Refs outside the layout or without metadata are skipped, so
// one malformed ref cannot hide the rest.
QList<Snapshot> parseSnapshotList(const QString& output);
// Paths in `git ls-files -v -z` output marked skip-worktree (S/s) or
// assume-unchanged (a lowercase tag).
QStringList skipOrAssumeUnchangedPaths(const QString& lsFilesOutput);
// Created paths that block writing a restored one back: inside a restored
// path (a directory now stands where the snapshot had a file), or a parent
// of one (a file now stands where the snapshot had a directory).
QSet<QString> createdPathsInTheWay(const QStringList& created, const QStringList& restored);
// The first thing in the working tree that blocks restoring `restored` and
// is not among `created`: a non-directory where a parent directory goes
// back, or a directory where a file goes back that holds anything but
// created files. Reads the file system (without following symlinks).
std::optional<RestoreBlocker> restoreBlocker(const QStringList& restored, const QStringList& created,
                                             const QString& repositoryRoot);

// MARK: - The service

// Every call blocks on git and may run on any thread. Calls that write refs
// or the working tree (takeSnapshot, rewind, undoRewind, prune) are
// serialized inside one service, so per-pane sequence numbers and retention
// never race; give the whole app one SnapshotService.
class SnapshotService {
public:
    // `checkoutBatchSize` is how many paths one `checkout-index` gets, so a
    // large rewind stays under the argument length limit.
    explicit SnapshotService(git::Runner runner = {}, int checkoutBatchSize = 300);

    // Marks the next turn `paneId` starts in `root` as the one Cortland starts
    // by telling the agent about a rewind, so that snapshot keeps the undo ref.
    void markRewindUpdateTurn(const QString& paneId, const QString& root);
    // Drops a mark no turn will consume (the prompt was not sent).
    void clearRewindUpdateTurn(const QString& paneId, const QString& root);

    // Snapshots the repository containing `workingDirectory`: nullopt when it
    // is not inside one. Call this when startsTurn() says a turn began.
    git::Result<std::optional<Snapshot>> snapshotTurn(const QString& paneId, const QString& workingDirectory,
                                                      bool isSessionStart = false);
    // Writes the snapshot, prunes the checkout to kRetainedCount, and deletes
    // the undo ref (the tree has moved on) unless this turn was marked.
    git::Result<Snapshot> takeSnapshot(const QString& paneId, const QString& root, bool isSessionStart = false);
    // This checkout's snapshots, oldest first, optionally one pane's.
    git::Result<QList<Snapshot>> list(const QString& root, const QString& paneId = {}) const;
    // Every file that differs between `commit`'s tree and the working tree
    // now, in path order: modified and deleted files and files created since
    // (untracked included, ignored not). A change committed since still
    // counts. Works in a throwaway index; writes no objects or refs.
    git::Result<QList<Change>> changesSinceSnapshot(const QString& commit, const QString& root) const;
    // Puts the working tree back to `commit` for exactly those files:
    // modified and deleted files get their content and mode back, files
    // created since are deleted (with directories that leaves empty), except
    // ones the restored ignore rules cover. HEAD, branches, and the real
    // index stay as they are. Refuses (RestoreBlocked) when something it
    // would not delete is in the way, and saves the tree at kRewindUndoRef
    // first, so a refusal changes nothing. Returns the changes it reverted.
    git::Result<QList<Change>> rewind(const QString& commit, const QString& root);
    // Restores the tree the last rewind saved, then deletes the undo ref.
    // NoRewindUndo when there is none; on any other failure the ref stays.
    git::VoidResult undoRewind(const QString& root);
    // The undo ref's commit; nullopt when there is none.
    git::Result<std::optional<QString>> rewindUndoCommit(const QString& root) const;
    // Deletes the oldest snapshot refs beyond kRetainedCount.
    git::VoidResult prune(const QString& root);
    // The working tree as a git tree id, written through a copy of the index
    // (the real one is untouched), skip-worktree and assume-unchanged files as
    // they are on disk. Also the checks' fingerprint (VerifyModel).
    git::Result<QString> writeWorkingTree(const QString& root) const;

private:
    git::ProcessResult runGit(const QString& root, const QStringList& args, const QMap<QString, QString>& env = {}) const;
    git::Result<QString> gitOut(const QString& root, const QStringList& args, const QMap<QString, QString>& env = {},
                             bool trimmed = true) const;
    git::Result<QString> currentHead(const QString& root) const;
    // Records in `index` the commit each nested repository it holds is at, as
    // `add -A` would, but without the git status `add` runs in each, where a
    // sandboxed agent's own config names what runs. Returns the pathspecs that
    // keep `add` out of them.
    git::Result<QStringList> recordNestedCommits(const QString& root, const QMap<QString, QString>& index) const;
    git::Result<QSet<QString>> restoreWorkingTree(const QList<Change>& changes, const QString& commit,
                                                  const QString& root) const;
    git::VoidResult checkRestoreIsUnblocked(const QList<Change>& changes, const QString& commit, const QString& root) const;
    // Takes out of `changes` the files that only look modified, because their
    // filter is off (gitguard.h): a snapshot taken now has them as `commit` does.
    git::VoidResult dropUnchangedFiltered(QList<Change>& changes, const QString& commit, const QString& root) const;
    git::VoidResult pruneLocked(const QString& root);
    bool consumeRewindUpdateTurn(const QString& paneId, const QString& root);
    static QString markKey(const QString& paneId, const QString& root);

    git::Runner m_runner;
    int m_batchSize;
    QMutex m_writeLock;
    QMutex m_marksLock;
    QSet<QString> m_rewindUpdateTurns;
};

// MARK: - Files each agent changed this turn (the Agents panel)

struct ChangedFile {
    QString repositoryRoot;
    QString path;  // repository-relative
    git::FileStatus status = git::FileStatus::Modified;
    QString absolutePath() const { return repositoryRoot + '/' + path; }
    bool operator==(const ChangedFile&) const = default;
};

// What one pane's current turn changed, computed off the main thread.
struct PaneTurnFiles {
    QString repositoryRoot;  // empty when the pane is not in a repository
    QList<ChangedFile> files;
    // When the pane reached ready or done, so a file two panes changed
    // follows the one that finished last.
    QDateTime finishedAt;
    // The turn start the list was computed for, so a result landing after
    // the next turn began is dropped. Invalid when the turn took no snapshot.
    QDateTime turnStartedAt;
    // Why `files` is empty when listing or diffing failed; empty otherwise.
    QString error;
    bool operator==(const PaneTurnFiles&) const = default;
};

class ChangedFilesStore {
public:
    enum class Update {
        Recompute,  // the turn paused or ended
        Remove,     // a turn started (its files are not known yet), or the agent went idle
        None,
    };
    static Update update(AgentState previous, AgentState next);

    const QHash<QString, PaneTurnFiles>& entries() const { return m_entries; }
    void remove(const QString& paneId) { m_entries.remove(paneId); }
    // Stores a result unless the pane moved on while it ran.
    void land(const PaneTurnFiles& result, const QString& paneId, AgentState currentState,
              const QDateTime& currentTurnStartedAt);
    void keepOnly(const QSet<QString>& paneIds);

    // The working tree against the snapshot the pane's current turn took.
    // Blocks on git: run it on a worker thread.
    static PaneTurnFiles compute(const QString& paneId, const QString& workingDirectory, const QDateTime& turnStartedAt,
                                 const QDateTime& finishedAt, const SnapshotService& service,
                                 const git::Service& gitService = git::Service());

private:
    QHash<QString, PaneTurnFiles> m_entries;
};

// The "N files changed" line of one Agents panel row.
struct AgentRowFiles {
    int count = 0;  // files the tab's agents changed this turn; 0 for no line
    QString paneId;  // the pane that finished last, which the line opens
    QString repositoryRoot;
    static AgentRowFiles make(const QStringList& paneIds, const ChangedFilesStore& store);
    bool operator==(const AgentRowFiles&) const = default;
};

// Every file `paneId` changed in `root` since its oldest retained snapshot
// there (a task worker's whole work, committed or not), repository-relative
// and sorted; against HEAD when it took none. Blocks on git.
git::Result<QStringList> paneChangedFiles(const SnapshotService& service, const QString& root, const QString& paneId);

} // namespace turns
