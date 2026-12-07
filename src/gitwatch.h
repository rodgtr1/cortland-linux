#pragma once

#include "gitservice.h"

#include <QDateTime>
#include <QElapsedTimer>
#include <QFutureWatcher>
#include <QHash>
#include <QObject>
#include <QSet>
#include <QString>
#include <QTimer>
#include <functional>
#include <memory>

class QSocketNotifier;
class WorkspaceBackend;

// Which file events can change what the Changes panel, the changes pane, or a
// pane's branch label read from git, and an inotify watcher that applies
// those rules. Ported from the Mac app's GitWatchFilter and
// RepositoryWatcher. The decisions are pure so they can be tested without a
// file system.
namespace gitwatch {

enum class StatusDecision {
    Drop,
    Pass,
    // Relevant, and the ignored-directory list may now be stale.
    PassAndReloadIgnores,
};

// Whether an event under `gitDir` can change a pane's branch label. Checkout,
// `switch -c`, a detached commit, and every rebase step rewrite HEAD; a
// commit on a branch writes only its ref. A reftable repository keeps HEAD
// in reftable/, so that directory counts too.
bool isBranchEvent(const QString& path, const QString& gitDir);

// Whether an event under `root` (or a linked worktree's `linkedGitDir`) can
// change what `git status` and the diffs report: .gitignore and info/exclude
// pass and reload the ignore list, git's object and reflog writes are
// dropped (another write always reports the same change), and so is
// anything under an ignored directory (node_modules/, build output).
StatusDecision statusDecision(const QString& path, const QString& root, const QString& linkedGitDir,
                              const std::function<bool(const QString&)>& isUnderIgnoredDirectory);

// `path` lies under one of `directories` (root-relative, each ending in '/').
bool isUnderIgnoredDirectory(const QString& path, const QString& root, const QSet<QString>& directories);

// The untracked ignored entries of `root` (`git ls-files --ignored
// --exclude-standard --others --directory`); a wholly ignored directory is
// one entry ending in '/'.
git::Result<QSet<QString>> loadIgnoredEntries(const QString& root, const git::Service& service = git::Service());

// The directories under `start` (itself included) a status watcher would
// watch: depth first, no symlinks, nothing `statusDecision` drops (ignored
// directories, git's objects/ and logs/), at most `limit` of them. Sets
// `*truncated` when it stopped at the limit. Pure file-system reads, so it
// can run on any thread.
QStringList statusDirectories(const QString& start, const QString& root, const QString& linkedGitDir,
                              const QSet<QString>& ignoredDirectories, int limit, bool* truncated = nullptr);

// For a linked worktree whose `.git` is a file, the git directory it points
// at; empty for a normal repository.
QString linkedWorktreeGitDir(const QString& root);
// `<root>/.git` when that is a directory, else the linked worktree's git
// directory; empty when neither resolves.
QString gitDirectory(const QString& root);

// Watches a repository with inotify and emits `changed` on the thread it
// lives on, debounced, and never more than once per `minimumIntervalMs`
// however steady the writes (a build, an `npm install`).
class RepositoryWatcher : public QObject {
    Q_OBJECT
public:
    explicit RepositoryWatcher(QObject* parent = nullptr, int debounceMs = 300, int minimumIntervalMs = 1000);
    ~RepositoryWatcher() override;

    // For the Changes panel and the changes pane: the whole working tree, minus
    // ignored directories and git's object writes, plus a linked worktree's
    // git directory. Watching starts once the ignore list has loaded and the
    // tree has been walked, both off the GUI thread (`ready`), so a large
    // node_modules/ is never walked. At most watchLimit() directories are
    // watched; past it the rest go unwatched (watchesTruncated()) and the
    // panel's own refreshes cover them.
    void watchStatus(const QString& root);
    // For a pane's branch label: the git directory's HEAD (and reftable/) only.
    void watchBranch(const QString& root);
    void stop();

    QString root() const { return m_root; }
    bool isWatching() const { return (m_fd >= 0 && !m_watches.isEmpty()) || m_remoteWatchId != 0; }
    void setBackend(WorkspaceBackend* backend) { m_backend = backend; }
    void setForceLocal(bool on) { m_forceLocal = on; }
    // How many directories are watched, for diagnostics.
    int watchedDirectoryCount() const { return m_watches.size(); }
    // The watched directories, for tests.
    QSet<QString> watchedDirectories() const { return m_watchedPaths; }
    // Whether the watch limit (or the system's inotify limit) left some
    // directories unwatched.
    bool watchesTruncated() const { return m_truncated; }
    static constexpr int kDefaultWatchLimit = 8192;
    int watchLimit() const { return m_watchLimit; }
    void setWatchLimit(int limit) { m_watchLimit = std::max(1, limit); }
    // The ignored directories in use (root-relative), for tests.
    QSet<QString> ignoredDirectories() const { return m_ignoredDirectories; }

    // Schedules a firing as an event would; public for tests.
    void scheduleChange();

    // How old a loaded ignore list may be before a firing reloads it, so a
    // directory that becomes ignored later (a first build's output) is
    // learned from its first burst.
    static constexpr int kIgnoresStaleAfterMs = 10'000;

signals:
    void changed();
    // The initial watches are in place.
    void ready();

private:
    enum class Mode { None, Status, Branch };
    bool openInotify();
    void addTree(const QString& directory, bool recursive);
    void addDirectory(const QString& directory);
    void forgetTree(const QString& directory);
    void readEvents();
    bool accepts(const QString& path);
    void reloadIgnores();
    void ignoresLoaded();
    void startInitialWalk();
    void initialWalkDone();
    void noteTruncated();
    void fire();

    Mode m_mode = Mode::None;
    QString m_root;
    QString m_gitDir;
    QString m_linkedGitDir;
    int m_fd = -1;
    QSocketNotifier* m_notifier = nullptr;
    QHash<int, QString> m_watches;  // watch descriptor -> directory
    QSet<QString> m_watchedPaths;
    QSet<QString> m_ignoredDirectories;
    bool m_ignoresLoaded = false;
    bool m_reloadPending = false;
    QElapsedTimer m_ignoresLoadedAt;
    QFutureWatcher<QSet<QString>> m_ignoreLoad;
    struct Walk {
        QStringList directories;
        bool truncated = false;
    };
    QFutureWatcher<Walk> m_walk;
    quint64 m_walkGeneration = 0;
    int m_watchLimit = kDefaultWatchLimit;
    bool m_truncated = false;
    // Bumped by stop(), so an ignore list loaded for the previous root is
    // never applied to the next one.
    quint64 m_generation = 0;
    quint64 m_ignoreLoadGeneration = 0;
    int m_debounceMs;
    int m_minimumIntervalMs;
    QTimer m_pending;
    QElapsedTimer m_lastFired;
    WorkspaceBackend* m_backend = nullptr;
    quint64 m_remoteWatchId = 0;
    bool m_forceLocal = false;
};

} // namespace gitwatch
