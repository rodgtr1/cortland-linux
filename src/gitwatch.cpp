#include "gitwatch.h"
#ifndef CORTLANDD_DAEMON
#include "workspacebackend.h"
#endif

#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QPromise>
#include <QSocketNotifier>
#include <QThreadPool>

#include <cerrno>
#include <sys/inotify.h>
#include <unistd.h>

namespace gitwatch {

bool isBranchEvent(const QString& path, const QString& gitDir) {
    return path == gitDir + QStringLiteral("/HEAD") || path.startsWith(gitDir + QStringLiteral("/reftable/"));
}

StatusDecision statusDecision(const QString& path, const QString& root, const QString& linkedGitDir,
                              const std::function<bool(const QString&)>& isUnderIgnoredDirectory) {
    // Git reads these to decide what is ignored, so a change can reveal or
    // hide files and makes the cached directory list stale.
    if (path.startsWith(root + '/') && path.mid(path.lastIndexOf('/') + 1) == QStringLiteral(".gitignore"))
        return StatusDecision::PassAndReloadIgnores;
    QStringList gitDirs{root + QStringLiteral("/.git")};
    if (!linkedGitDir.isEmpty()) gitDirs << linkedGitDir;
    for (const QString& gitDir : gitDirs) {
        if (path == gitDir + QStringLiteral("/info/exclude")) return StatusDecision::PassAndReloadIgnores;
        // Object writes and reflogs follow some other write (a ref, the
        // index) that already reports the change.
        for (const QString& name : {QStringLiteral("objects"), QStringLiteral("logs")}) {
            const QString directory = gitDir + '/' + name;
            if (path == directory || path.startsWith(directory + '/')) return StatusDecision::Drop;
        }
    }
    return isUnderIgnoredDirectory && isUnderIgnoredDirectory(path) ? StatusDecision::Drop : StatusDecision::Pass;
}

bool isUnderIgnoredDirectory(const QString& path, const QString& root, const QSet<QString>& directories) {
    if (directories.isEmpty() || !path.startsWith(root + '/')) return false;
    QString prefix;
    for (const QString& component : path.mid(root.size() + 1).split('/', Qt::SkipEmptyParts)) {
        prefix += component + '/';
        if (directories.contains(prefix)) return true;
    }
    return false;
}

git::Result<QSet<QString>> loadIgnoredEntries(const QString& root, const git::Service& service) {
    const QStringList args{"ls-files", "-z", "--ignored", "--exclude-standard", "--others", "--directory"};
    git::RunOptions o;
    o.optionalLocks = false;
    const git::ProcessResult r = service.run(root, args, o);
    if (!r.succeeded()) return git::Result<QSet<QString>>::failure(git::failureOf(args, r));
    QSet<QString> out;
    for (const QString& entry : r.out().split(QChar(0), Qt::SkipEmptyParts)) out.insert(entry);
    return git::Result<QSet<QString>>::success(out);
}

QStringList statusDirectories(const QString& start, const QString& root, const QString& linkedGitDir,
                              const QSet<QString>& ignoredDirectories, int limit, bool* truncated) {
    QStringList out;
    if (truncated) *truncated = false;
    QStringList stack{start};
    while (!stack.isEmpty()) {
        const QString dir = stack.takeLast();
        if (dir != root && dir != linkedGitDir
            && statusDecision(dir, root, linkedGitDir,
                              [&](const QString& p) { return isUnderIgnoredDirectory(p, root, ignoredDirectories); })
                   == StatusDecision::Drop)
            continue;
        if (out.size() >= limit) {
            if (truncated) *truncated = true;
            break;
        }
        out << dir;
        // NoSymLinks: a link to a directory elsewhere is not part of the tree.
        const QStringList children =
            QDir(dir).entryList(QDir::Dirs | QDir::NoDotAndDotDot | QDir::Hidden | QDir::NoSymLinks | QDir::System);
        for (const QString& child : children) stack << dir + '/' + child;
    }
    return out;
}

QString linkedWorktreeGitDir(const QString& root) {
    const QFileInfo dotGit(root + QStringLiteral("/.git"));
    if (!dotGit.exists() || dotGit.isDir()) return {};
    QFile f(dotGit.filePath());
    if (!f.open(QIODevice::ReadOnly)) return {};
    const auto pointer = git::gitdirPointer(QString::fromUtf8(f.readAll()));
    if (!pointer) return {};
    if (pointer->startsWith('/')) return QDir::cleanPath(*pointer);
    return QDir::cleanPath(root + '/' + *pointer);
}

QString gitDirectory(const QString& root) {
    const QString dotGit = root + QStringLiteral("/.git");
    if (QFileInfo(dotGit).isDir()) return dotGit;
    return linkedWorktreeGitDir(root);
}

// MARK: - RepositoryWatcher

RepositoryWatcher::RepositoryWatcher(QObject* parent, int debounceMs, int minimumIntervalMs)
    : QObject(parent), m_debounceMs(debounceMs), m_minimumIntervalMs(minimumIntervalMs) {
    m_pending.setSingleShot(true);
    connect(&m_pending, &QTimer::timeout, this, &RepositoryWatcher::fire);
    connect(&m_ignoreLoad, &QFutureWatcher<QSet<QString>>::finished, this, &RepositoryWatcher::ignoresLoaded);
    connect(&m_walk, &QFutureWatcher<Walk>::finished, this, &RepositoryWatcher::initialWalkDone);
}

RepositoryWatcher::~RepositoryWatcher() {
    // A load still running only fills its own shared promise, so nothing
    // waits for it; its result just never arrives.
    m_ignoreLoad.disconnect(this);
    m_walk.disconnect(this);
    stop();
}

bool RepositoryWatcher::openInotify() {
    m_fd = inotify_init1(IN_NONBLOCK | IN_CLOEXEC);
    if (m_fd < 0) return false;
    m_notifier = new QSocketNotifier(m_fd, QSocketNotifier::Read, this);
    connect(m_notifier, &QSocketNotifier::activated, this, &RepositoryWatcher::readEvents);
    return true;
}

void RepositoryWatcher::stop() {
    m_pending.stop();
#ifndef CORTLANDD_DAEMON
    if (m_remoteWatchId != 0) {
        WorkspaceBackend* b = m_backend ? m_backend : WorkspaceBackend::current();
        if (b) b->removeWatch(m_remoteWatchId);
        m_remoteWatchId = 0;
    }
#endif
    if (m_notifier) {
        m_notifier->setEnabled(false);
        m_notifier->deleteLater();
        m_notifier = nullptr;
    }
    if (m_fd >= 0) {
        ::close(m_fd);
        m_fd = -1;
    }
    m_watches.clear();
    m_watchedPaths.clear();
    m_mode = Mode::None;
    m_root.clear();
    m_gitDir.clear();
    m_linkedGitDir.clear();
    m_ignoredDirectories.clear();
    m_ignoresLoaded = false;
    m_reloadPending = false;
    m_truncated = false;
    // A load still running belongs to the old repository: its result is
    // dropped when it lands (ignoresLoaded).
    ++m_generation;
}

void RepositoryWatcher::watchStatus(const QString& root) {
    stop();
    m_mode = Mode::Status;
    m_root = QDir::cleanPath(root);
#ifndef CORTLANDD_DAEMON
    if (!m_forceLocal) {
        WorkspaceBackend* b = m_backend ? m_backend : WorkspaceBackend::current();
        if (b && b->isRemote()) {
            m_remoteWatchId = b->addWatch(workspace::WatchKind::GitStatus, m_root, {m_root},
                                          [this](const QStringList&) { scheduleChange(); });
            emit ready();
            return;
        }
    }
#endif
    m_linkedGitDir = linkedWorktreeGitDir(m_root);
    if (!openInotify()) return;
    // The tree is walked only once ignored directories are known.
    reloadIgnores();
}

void RepositoryWatcher::watchBranch(const QString& root) {
    stop();
    m_mode = Mode::Branch;
    m_root = QDir::cleanPath(root);
#ifndef CORTLANDD_DAEMON
    if (!m_forceLocal) {
        WorkspaceBackend* b = m_backend ? m_backend : WorkspaceBackend::current();
        if (b && b->isRemote()) {
            m_remoteWatchId = b->addWatch(workspace::WatchKind::GitBranch, m_root, {m_root},
                                          [this](const QStringList&) { scheduleChange(); });
            emit ready();
            return;
        }
    }
#endif
    m_gitDir = gitDirectory(m_root);
    if (m_gitDir.isEmpty() || !openInotify()) return;
    addTree(m_gitDir, false);
    if (QFileInfo(m_gitDir + QStringLiteral("/reftable")).isDir()) addTree(m_gitDir + QStringLiteral("/reftable"), false);
    emit ready();
}

void RepositoryWatcher::reloadIgnores() {
    if (m_ignoreLoad.isRunning()) {
        m_reloadPending = true;
        return;
    }
    auto promise = std::make_shared<QPromise<QSet<QString>>>();
    QFuture<QSet<QString>> future = promise->future();
    promise->start();
    const QString root = m_root;
    m_ignoreLoadGeneration = m_generation;
    const bool forceLocal = m_forceLocal;
    QThreadPool::globalInstance()->start([promise, root, forceLocal] {
        const auto loaded = forceLocal ? loadIgnoredEntries(root, git::Service(git::runGit)) : loadIgnoredEntries(root);
        // A failed load forgets the old list rather than keep hiding
        // directories that may no longer be ignored.
        QSet<QString> directories;
        if (loaded.ok())
            for (const QString& entry : *loaded)
                if (entry.endsWith('/')) directories.insert(entry);
        promise->addResult(directories);
        promise->finish();
    });
    m_ignoreLoad.setFuture(future);
}

void RepositoryWatcher::ignoresLoaded() {
    if (m_mode != Mode::Status) return;
    // Loaded for a repository watched before this one: another root's list
    // would hide the wrong directories. The load this one asked for while
    // that ran starts now.
    if (m_ignoreLoadGeneration != m_generation) {
        m_reloadPending = false;
        reloadIgnores();
        return;
    }
    const QFuture<QSet<QString>> future = m_ignoreLoad.future();
    m_ignoredDirectories = future.resultCount() ? future.result() : QSet<QString>{};
    m_ignoresLoadedAt.restart();
    const bool first = !m_ignoresLoaded;
    m_ignoresLoaded = true;
    if (first) startInitialWalk();
    if (m_reloadPending) {
        m_reloadPending = false;
        reloadIgnores();
    }
}

// The first walk of the tree, which can be tens of thousands of directories,
// runs on the thread pool; only adding the watches (a syscall each, at most
// watchLimit()) happens here. Directories made later are walked where their
// event arrives: they are usually small, and the limit bounds them too.
void RepositoryWatcher::startInitialWalk() {
    auto promise = std::make_shared<QPromise<Walk>>();
    QFuture<Walk> future = promise->future();
    promise->start();
    const QString root = m_root, linked = m_linkedGitDir;
    const QSet<QString> ignored = m_ignoredDirectories;
    const int limit = m_watchLimit;
    m_walkGeneration = m_generation;
    QThreadPool::globalInstance()->start([promise, root, linked, ignored, limit] {
        Walk w;
        w.directories = statusDirectories(root, root, linked, ignored, limit, &w.truncated);
        if (!linked.isEmpty() && !w.truncated) {
            bool more = false;
            w.directories += statusDirectories(linked, root, linked, ignored, limit - int(w.directories.size()), &more);
            w.truncated = more;
        }
        promise->addResult(w);
        promise->finish();
    });
    m_walk.setFuture(future);
}

void RepositoryWatcher::initialWalkDone() {
    // Walked for a repository (or a watch) since stopped.
    if (m_mode != Mode::Status || m_walkGeneration != m_generation) return;
    const QFuture<Walk> future = m_walk.future();
    if (future.resultCount()) {
        const Walk w = future.result();
        for (const QString& dir : w.directories) addDirectory(dir);
        if (w.truncated) noteTruncated();
    }
    emit ready();
}

void RepositoryWatcher::noteTruncated() {
    if (m_truncated) return;
    m_truncated = true;
    qWarning("gitwatch: watching %lld directories of %s, the most allowed; changes deeper in go unnoticed until the "
             "next refresh",
             static_cast<long long>(m_watches.size()), qPrintable(m_root));
}

void RepositoryWatcher::addDirectory(const QString& directory) {
    if (m_fd < 0 || m_watchedPaths.contains(directory)) return;
    if (m_watches.size() >= m_watchLimit) {
        noteTruncated();
        return;
    }
    const uint32_t mask = IN_CREATE | IN_DELETE | IN_MODIFY | IN_CLOSE_WRITE | IN_MOVED_FROM | IN_MOVED_TO | IN_ATTRIB
                          | IN_DELETE_SELF | IN_MOVE_SELF | IN_ONLYDIR | IN_EXCL_UNLINK;
    const int wd = inotify_add_watch(m_fd, QFile::encodeName(directory).constData(), mask);
    // ENOSPC (the per-user watch limit) leaves the rest unwatched; the panel's
    // own refreshes still cover them.
    if (wd < 0) {
        if (errno == ENOSPC) noteTruncated();
        return;
    }
    // The same inode is the same watch: a directory that was renamed and
    // seen again under its new name gives back its old descriptor.
    const auto known = m_watches.constFind(wd);
    if (known != m_watches.constEnd() && *known != directory) m_watchedPaths.remove(*known);
    m_watches.insert(wd, directory);
    m_watchedPaths.insert(directory);
}

void RepositoryWatcher::forgetTree(const QString& directory) {
    const QString prefix = directory + '/';
    for (auto it = m_watches.begin(); it != m_watches.end();) {
        if (*it == directory || it->startsWith(prefix)) {
            inotify_rm_watch(m_fd, it.key());
            m_watchedPaths.remove(*it);
            it = m_watches.erase(it);
        } else {
            ++it;
        }
    }
}

void RepositoryWatcher::addTree(const QString& directory, bool recursive) {
    if (!recursive || m_mode != Mode::Status) {
        addDirectory(directory);
        return;
    }
    const int room = m_watchLimit - int(m_watches.size());
    if (room <= 0) {
        if (!m_watchedPaths.contains(directory)) noteTruncated();
        return;
    }
    bool truncated = false;
    for (const QString& dir :
         statusDirectories(directory, m_root, m_linkedGitDir, m_ignoredDirectories, room, &truncated))
        addDirectory(dir);
    if (truncated) noteTruncated();
}

bool RepositoryWatcher::accepts(const QString& path) {
    if (m_mode == Mode::Branch) return isBranchEvent(path, m_gitDir);
    switch (statusDecision(path, m_root, m_linkedGitDir,
                           [this](const QString& p) { return isUnderIgnoredDirectory(p, m_root, m_ignoredDirectories); })) {
    case StatusDecision::Drop: return false;
    case StatusDecision::Pass: return true;
    case StatusDecision::PassAndReloadIgnores:
        reloadIgnores();
        return true;
    }
    return true;
}

void RepositoryWatcher::readEvents() {
    alignas(inotify_event) char buffer[16 * 1024];
    bool relevant = false;
    for (;;) {
        const ssize_t n = ::read(m_fd, buffer, sizeof buffer);
        if (n <= 0) break;
        for (char* p = buffer; p < buffer + n;) {
            const auto* event = reinterpret_cast<const inotify_event*>(p);
            p += sizeof(inotify_event) + event->len;
            // The kernel dropped events: the paths say nothing reliable.
            if (event->mask & IN_Q_OVERFLOW) {
                relevant = true;
                continue;
            }
            const QString directory = m_watches.value(event->wd);
            if (event->mask & IN_IGNORED) {
                m_watches.remove(event->wd);
                m_watchedPaths.remove(directory);
                continue;
            }
            if (directory.isEmpty()) continue;
            const QString name = event->len ? QFile::decodeName(event->name) : QString();
            const QString path = name.isEmpty() ? directory : directory + '/' + name;
            // A new directory is watched from now on (its own contents
            // written before this point are covered by its creation event).
            // A directory moved away (renamed, or out of the tree) drops its
            // watches and paths: they would report under the old name, and
            // a new directory made at the old name would never be watched.
            // Its new name, if inside, arrives as IN_MOVED_TO.
            if (m_mode == Mode::Status && (event->mask & IN_ISDIR) && (event->mask & IN_MOVED_FROM))
                forgetTree(path);
            if (m_mode == Mode::Status && (event->mask & IN_ISDIR) && (event->mask & (IN_CREATE | IN_MOVED_TO)))
                addTree(path, true);
            // Every path goes through the filter, even after one passes,
            // because a .gitignore event must request a reload.
            if (accepts(path)) relevant = true;
        }
    }
    if (relevant) scheduleChange();
}

void RepositoryWatcher::scheduleChange() {
    // A firing already scheduled absorbs this event: inotify delivers each
    // write at once (no coalescing window), so pushing the deadline back on
    // every event would starve the firing during a long build.
    if (m_pending.isActive()) return;
    qint64 delay = m_debounceMs;
    if (m_lastFired.isValid()) delay = std::max<qint64>(delay, m_minimumIntervalMs - m_lastFired.elapsed());
    m_pending.start(int(std::max<qint64>(0, delay)));
}

void RepositoryWatcher::fire() {
    m_lastFired.restart();
    if (m_mode == Mode::Status && m_ignoresLoaded && m_ignoresLoadedAt.isValid()
        && m_ignoresLoadedAt.elapsed() >= kIgnoresStaleAfterMs)
        reloadIgnores();
    emit changed();
}

} // namespace gitwatch
