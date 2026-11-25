#include "filetreemodel.h"

#include "gitservice.h"

#include <QCoreApplication>
#include <QDir>
#include <QFileInfo>
#include <QFutureWatcher>
#include <QtConcurrent>

#include <algorithm>
#include <functional>

namespace filetree {

bool isIgnored(const IgnoredSet& ignored, const QString& relative) {
    if (ignored.isEmpty() || relative.isEmpty()) return false;
    if (ignored.contains(relative) || ignored.contains(relative + '/')) return true;
    // `--directory` collapses a wholly ignored folder into "dir/", so a path
    // under one is ignored too.
    for (int slash = relative.indexOf('/'); slash > 0; slash = relative.indexOf('/', slash + 1))
        if (ignored.contains(relative.left(slash + 1))) return true;
    return false;
}

std::optional<IgnoredSet> loadIgnored(const QString& root) {
    git::RunOptions options;
    options.optionalLocks = false;
    const git::ProcessResult r =
        git::runGit(root, {"ls-files", "--ignored", "--exclude-standard", "--others", "--directory"}, options);
    if (!r.succeeded()) return std::nullopt;
    IgnoredSet out;
    for (const QString& line : r.out().split('\n', Qt::SkipEmptyParts)) out.insert(line);
    return out;
}

QVector<Entry> scan(const QString& directory, const QString& root, bool showHidden, const IgnoredSet& ignored) {
    QVector<Entry> out;
    const QDir dir(directory);
    // isDir() follows links, so a link to a folder opens like one; a broken
    // link is a file.
    const QFileInfoList infos =
        dir.entryInfoList(QDir::AllEntries | QDir::NoDotAndDotDot | QDir::Hidden | QDir::System, QDir::NoSort);
    out.reserve(infos.size());
    const QString prefix = directory.endsWith('/') ? directory : directory + '/';
    const int rootLength = root.endsWith('/') ? int(root.size()) : int(root.size()) + 1;
    for (const QFileInfo& info : infos) {
        Entry e;
        e.name = info.fileName();
        // In the tree's own path space, not the link's target.
        e.path = prefix + e.name;
        e.directory = info.isDir();
        e.hidden = e.name.startsWith('.');
        if (e.hidden && !showHidden) continue;
        if (e.path.startsWith(root) && e.path.size() > rootLength)
            e.ignored = isIgnored(ignored, e.path.mid(rootLength));
        if (e.ignored && !showHidden) continue;
        out.push_back(std::move(e));
    }
    std::sort(out.begin(), out.end(), [](const Entry& a, const Entry& b) {
        if (a.directory != b.directory) return a.directory;
        const int c = a.name.compare(b.name, Qt::CaseInsensitive);
        return c != 0 ? c < 0 : a.name < b.name;
    });
    return out;
}

QVector<Row> build(const QString& root, const QSet<QString>& expanded, bool showHidden, const IgnoredSet& ignored) {
    QVector<Row> rows;
    // The depth cap stops a loop of links someone kept opening.
    std::function<void(const QString&, int)> add = [&](const QString& dir, int depth) {
        for (Entry& e : scan(dir, root, showHidden, ignored)) {
            const bool open = e.directory && depth < 64 && expanded.contains(e.path);
            const QString path = e.path;
            rows.push_back({std::move(e), depth, open});
            if (open) add(path, depth + 1);
        }
    };
    add(root, 0);
    return rows;
}

}  // namespace filetree

namespace {

constexpr int kFirstEventDelayMs = 750;
constexpr int kEventThrottleMs = 2000;

QString parentOf(const QString& path) {
    const int slash = path.lastIndexOf('/');
    return slash <= 0 ? QStringLiteral("/") : path.left(slash);
}

}  // namespace

FileTreeModel::FileTreeModel(QObject* parent) : QAbstractListModel(parent) {
    m_pool.setMaxThreadCount(1);
    m_eventTimer.setSingleShot(true);
    connect(&m_eventTimer, &QTimer::timeout, this, [this] {
        m_sinceEventRefresh.start();
        requestBuild(true);
    });
    connect(&m_watcher, &QFileSystemWatcher::directoryChanged, this, &FileTreeModel::fileEvent);
    connect(&m_watcher, &QFileSystemWatcher::fileChanged, this, &FileTreeModel::fileEvent);
}

FileTreeModel::~FileTreeModel() { m_pool.waitForDone(); }

int FileTreeModel::rowCount(const QModelIndex& parent) const { return parent.isValid() ? 0 : int(m_rows.size()); }

QVariant FileTreeModel::data(const QModelIndex& index, int role) const {
    if (!index.isValid() || index.row() >= m_rows.size()) return {};
    const filetree::Row& r = m_rows[index.row()];
    switch (role) {
    case PathRole: return r.entry.path;
    case Qt::DisplayRole:
    case NameRole: return r.entry.name;
    case DirectoryRole: return r.entry.directory;
    case HiddenRole: return r.entry.hidden;
    case IgnoredRole: return r.entry.ignored;
    case DepthRole: return r.depth;
    case ExpandedRole: return r.expanded;
    }
    return {};
}

QHash<int, QByteArray> FileTreeModel::roleNames() const {
    return {{PathRole, "path"},       {NameRole, "name"},   {DirectoryRole, "isDirectory"}, {HiddenRole, "hidden"},
            {IgnoredRole, "ignored"}, {DepthRole, "depth"}, {ExpandedRole, "expanded"}};
}

QString FileTreeModel::rootName() const {
    if (m_root.isEmpty()) return {};
    if (m_root == QDir::homePath()) return QStringLiteral("~");
    const QString name = QFileInfo(m_root).fileName();
    return name.isEmpty() ? m_root : name;
}

void FileTreeModel::setShowHidden(bool show) {
    if (show == m_showHidden) return;
    m_showHidden = show;
    emit showHiddenChanged();
    requestBuild(false);
}

void FileTreeModel::setPanelVisible(bool visible) {
    if (visible == m_panelVisible) return;
    m_panelVisible = visible;
    emit panelVisibleChanged();
    if (visible && m_stale) requestBuild(true);
}

// --- following the focused pane ------------------------------------------------------------

void FileTreeModel::setDirectory(const QString& directory) {
    if (directory.isEmpty() || directory == m_directory) return;
    m_directory = directory;
    const int generation = ++m_resolveGeneration;
    const auto cached = m_rootCache.constFind(directory);
    if (cached != m_rootCache.constEnd()) {
        setRoot(*cached);
        return;
    }
    auto* watcher = new QFutureWatcher<QString>(this);
    connect(watcher, &QFutureWatcherBase::finished, this, [this, watcher, generation, directory] {
        const QString repo = watcher->result();
        watcher->deleteLater();
        // Only a repository is remembered: a folder that becomes one later
        // (`git init`) is found the next time the pane reports it.
        if (!repo.isEmpty()) m_rootCache.insert(directory, repo);
        if (generation == m_resolveGeneration) setRoot(repo.isEmpty() ? directory : repo);
    });
    watcher->setFuture(QtConcurrent::run([directory] { return git::Service().repositoryRoot(directory); }));
}

void FileTreeModel::setRoot(const QString& root) {
    QString clean = QDir::cleanPath(root);
    if (clean == m_root) return;
    // Each project keeps its open folders, so coming back restores them.
    if (!m_root.isEmpty()) m_expandedByRoot.insert(m_root, m_expanded);
    m_root = clean;
    m_expanded = m_expandedByRoot.value(clean);
    m_ignored.clear();
    m_ignoredLoaded = false;
    m_pendingReveal.clear();
    ++m_generation;  // a build of the old root is dropped when it lands
    m_eventTimer.stop();
    emit rootChanged();
    if (m_root.isEmpty()) {
        apply({});
        updateWatches();
        return;
    }
    requestBuild(true);
}

// --- opening and closing folders -----------------------------------------------------------

void FileTreeModel::toggle(int row) {
    if (row < 0 || row >= m_rows.size() || !m_rows[row].entry.directory) return;
    if (m_rows[row].expanded)
        collapse(m_rows[row].entry.path);
    else
        expand(m_rows[row].entry.path);
}

void FileTreeModel::expand(const QString& path) {
    if (m_expanded.contains(path)) return;
    m_expanded.insert(path);
    requestBuild(false);
}

void FileTreeModel::collapse(const QString& path) {
    if (!m_expanded.remove(path)) return;
    // Closing needs no disk read, so it happens at once; a build already
    // running with the folder open is dropped and run again.
    const int row = rowOf(path);
    if (row >= 0) {
        QVector<filetree::Row> rows = m_rows;
        rows[row].expanded = false;
        int end = row + 1;
        while (end < rows.size() && rows[end].depth > rows[row].depth) ++end;
        rows.remove(row + 1, end - row - 1);
        apply(rows);
        updateWatches();
    }
    ++m_generation;
    if (m_building) m_againWhenDone = true;
}

void FileTreeModel::collapseAll() {
    if (m_expanded.isEmpty()) return;
    m_expanded.clear();
    QVector<filetree::Row> rows;
    for (const filetree::Row& r : std::as_const(m_rows))
        if (r.depth == 0) rows.push_back({r.entry, 0, false});
    apply(rows);
    updateWatches();
    ++m_generation;
    if (m_building) m_againWhenDone = true;
}

void FileTreeModel::refresh() { requestBuild(true); }

void FileTreeModel::reveal(const QString& path) {
    const QString clean = QDir::cleanPath(path);
    if (m_root.isEmpty() || !clean.startsWith(m_root + '/')) return;
    for (QString dir = parentOf(clean); dir.size() > m_root.size(); dir = parentOf(dir)) m_expanded.insert(dir);
    m_pendingReveal = clean;
    const int row = rowOf(clean);
    if (row >= 0) {
        bool allOpen = true;
        for (int p = parentRow(row); p >= 0; p = parentRow(p)) allOpen = allOpen && m_rows[p].expanded;
        if (allOpen) {
            tryReveal();
            return;
        }
    }
    requestBuild(false);
}

int FileTreeModel::rowOf(const QString& path) const {
    for (int i = 0; i < m_rows.size(); ++i)
        if (m_rows[i].entry.path == path) return i;
    return -1;
}

int FileTreeModel::parentRow(int row) const {
    if (row < 0 || row >= m_rows.size()) return -1;
    const int depth = m_rows[row].depth;
    for (int i = row - 1; i >= 0; --i)
        if (m_rows[i].depth < depth) return i;
    return -1;
}

QString FileTreeModel::relativePath(const QString& path) const {
    if (!m_root.isEmpty() && path.startsWith(m_root + '/')) return path.mid(m_root.size() + 1);
    return path;
}

// --- building ----------------------------------------------------------------------------

void FileTreeModel::requestBuild(bool reloadIgnored) {
    m_reloadIgnoredAgain = m_reloadIgnoredAgain || reloadIgnored;
    if (m_root.isEmpty()) return;
    // Hidden, the tree waits: showing the panel builds it once.
    if (!m_panelVisible) {
        m_stale = true;
        return;
    }
    if (m_building) {
        m_againWhenDone = true;
        return;
    }
    startBuild();
}

void FileTreeModel::startBuild() {
    m_stale = false;
    m_building = true;
    setLoading(true);
    const int generation = ++m_generation;
    const bool reload = m_reloadIgnoredAgain || !m_ignoredLoaded;
    m_reloadIgnoredAgain = false;
    const QString root = m_root;
    const QSet<QString> expanded = m_expanded;
    const bool showHidden = m_showHidden;
    const filetree::IgnoredSet ignored = m_ignored;

    auto* watcher = new QFutureWatcher<Result>(this);
    connect(watcher, &QFutureWatcherBase::finished, this, [this, watcher, generation] {
        const Result result = watcher->result();
        watcher->deleteLater();
        land(generation, result);
    });
    watcher->setFuture(QtConcurrent::run(&m_pool, [=] {
        Result r;
        r.root = root;
        filetree::IgnoredSet set = ignored;
        if (reload) {
            r.reloaded = true;
            r.ignored = filetree::loadIgnored(root);
            set = r.ignored.value_or(filetree::IgnoredSet{});
        }
        r.rows = filetree::build(root, expanded, showHidden, set);
        return r;
    }));
}

void FileTreeModel::land(int generation, const Result& result) {
    m_building = false;
    // A fresh ignore list is kept even from a build that was overtaken, as
    // long as it is for this root.
    if (result.reloaded && result.root == m_root) {
        m_ignored = result.ignored.value_or(filetree::IgnoredSet{});
        m_ignoredLoaded = true;
    }
    if (generation == m_generation) {
        apply(result.rows);
        updateWatches();
        tryReveal();
    }
    if (m_againWhenDone || generation != m_generation) {
        m_againWhenDone = false;
        if (m_panelVisible && !m_root.isEmpty()) {
            startBuild();
            return;
        }
        m_stale = true;
    }
    setLoading(false);
}

// Swaps in `rows` as one removal and one insertion around the unchanged
// rows at either end, so the list keeps its scroll position; a folder that
// only opened or closed is updated in place.
void FileTreeModel::apply(const QVector<filetree::Row>& rows) {
    const auto same = [](const filetree::Row& a, const filetree::Row& b) {
        return a.depth == b.depth && a.entry == b.entry;
    };
    const int oldN = int(m_rows.size()), newN = int(rows.size());
    int p = 0;
    while (p < oldN && p < newN && same(m_rows[p], rows[p])) ++p;
    int s = 0;
    while (s < oldN - p && s < newN - p && same(m_rows[oldN - 1 - s], rows[newN - 1 - s])) ++s;
    const int oldEnd = oldN - s, newEnd = newN - s;
    if (oldEnd > p) {
        beginRemoveRows({}, p, oldEnd - 1);
        m_rows.remove(p, oldEnd - p);
        endRemoveRows();
    }
    if (newEnd > p) {
        beginInsertRows({}, p, newEnd - 1);
        m_rows.insert(p, newEnd - p, filetree::Row{});
        std::copy(rows.begin() + p, rows.begin() + newEnd, m_rows.begin() + p);
        endInsertRows();
    }
    for (int i = 0; i < newN; ++i) {
        if (i == p) i = newEnd;
        if (i >= newN) break;
        if (m_rows[i].expanded != rows[i].expanded) {
            m_rows[i].expanded = rows[i].expanded;
            const QModelIndex at = index(i);
            emit dataChanged(at, at, {ExpandedRole});
        }
    }
    if (oldN != newN) emit countChanged();
}

void FileTreeModel::tryReveal() {
    if (m_pendingReveal.isEmpty()) return;
    const int row = rowOf(m_pendingReveal);
    // Not there once the folders opened: hidden or ignored, so give up.
    if (row < 0 && (m_building || m_againWhenDone)) return;
    m_pendingReveal.clear();
    if (row >= 0) emit revealed(row);
}

// --- watching ----------------------------------------------------------------------------

// The root and each open folder: an entry added, removed or renamed in one
// rebuilds the tree. A file's contents changing doesn't, which is what an
// agent mostly does. The home folder and `/` aren't watched, as on the Mac.
void FileTreeModel::updateWatches() {
    QStringList dirs, files;
    if (!m_root.isEmpty() && m_root != QDir::homePath() && m_root != "/") {
        dirs << m_root;
        for (const filetree::Row& r : std::as_const(m_rows))
            if (r.expanded) dirs << r.entry.path;
        for (const QString& f : {m_root + "/.gitignore", m_root + "/.git/info/exclude"})
            if (QFileInfo::exists(f)) files << f;
    }
    const QSet<QString> want(dirs.begin(), dirs.end());
    const QStringList haveDirs = m_watcher.directories();
    const QSet<QString> have(haveDirs.begin(), haveDirs.end());
    QStringList removeDirs, addDirs;
    for (const QString& d : have)
        if (!want.contains(d)) removeDirs << d;
    for (const QString& d : want)
        if (!have.contains(d)) addDirs << d;
    if (!removeDirs.isEmpty()) m_watcher.removePaths(removeDirs);
    if (!addDirs.isEmpty()) m_watcher.addPaths(addDirs);
    // A file saved by replacing it loses its watch, so files are re-added.
    const QStringList haveFiles = m_watcher.files();
    if (!haveFiles.isEmpty()) m_watcher.removePaths(haveFiles);
    if (!files.isEmpty()) m_watcher.addPaths(files);
}

// Leading edge 0.75s after the first event; inside two seconds of the last
// event refresh, one trailing refresh when that window ends.
void FileTreeModel::fileEvent(const QString&) {
    if (m_eventTimer.isActive()) return;
    int delay = kFirstEventDelayMs;
    if (m_sinceEventRefresh.isValid() && m_sinceEventRefresh.elapsed() < kEventThrottleMs)
        delay = int(kEventThrottleMs - m_sinceEventRefresh.elapsed());
    m_eventTimer.start(delay);
}

void FileTreeModel::setLoading(bool loading) {
    if (loading == m_loading) return;
    m_loading = loading;
    emit loadingChanged();
}

void FileTreeModel::waitForIdle() {
    while (m_building || m_againWhenDone) {
        m_pool.waitForDone();
        QCoreApplication::processEvents();
    }
}
