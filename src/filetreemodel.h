#pragma once

#include <QAbstractListModel>
#include <QElapsedTimer>
#include <QFileSystemWatcher>
#include <QHash>
#include <QSet>
#include <QThreadPool>
#include <QTimer>
#include <QVector>

#include <optional>

class WorkspaceBackend;

// The Files sidebar, as on the Mac: the project's tree, rooted at the focused
// pane's repository (or its directory outside one). Folders load when opened;
// hidden and gitignored entries are left out unless hidden files are shown,
// when they appear dimmed.
namespace filetree {

struct Entry {
    QString path;
    QString name;
    bool directory = false;
    bool hidden = false;
    bool ignored = false;
    bool operator==(const Entry&) const = default;
};

struct Row {
    Entry entry;
    int depth = 0;
    bool expanded = false;
    bool operator==(const Row&) const = default;
};

// Paths relative to the repository root that git ignores, as `git ls-files
// --ignored --exclude-standard --others --directory` prints them: a wholly
// ignored directory is one entry with a trailing slash.
using IgnoredSet = QSet<QString>;

// Whether `relative` is ignored: listed itself, listed as a directory, or
// under a listed directory.
bool isIgnored(const IgnoredSet& ignored, const QString& relative);

// The ignored set for `root`; nothing when git fails (not a repository).
std::optional<IgnoredSet> loadIgnored(const QString& root, WorkspaceBackend* backend = nullptr);

// One directory's entries: folders first, then names in case-insensitive
// order. A symlink to a directory counts as a directory. Hidden and ignored
// entries are dropped unless `showHidden`.
QVector<Entry> scan(const QString& directory, const QString& root, bool showHidden, const IgnoredSet& ignored,
                    WorkspaceBackend* backend = nullptr);

// The visible rows under `root`: its entries at depth 0, and the entries of
// every folder in `expanded` beneath their folder.
QVector<Row> build(const QString& root, const QSet<QString>& expanded, bool showHidden, const IgnoredSet& ignored,
                   WorkspaceBackend* backend = nullptr);

}  // namespace filetree

class FileTreeModel : public QAbstractListModel {
    Q_OBJECT
    Q_PROPERTY(QString root READ root NOTIFY rootChanged)
    Q_PROPERTY(QString rootName READ rootName NOTIFY rootChanged)
    Q_PROPERTY(bool showHidden READ showHidden WRITE setShowHidden NOTIFY showHiddenChanged)
    Q_PROPERTY(bool panelVisible READ panelVisible WRITE setPanelVisible NOTIFY panelVisibleChanged)
    Q_PROPERTY(bool loading READ loading NOTIFY loadingChanged)
    Q_PROPERTY(int count READ rowCount NOTIFY countChanged)

public:
    enum Role { PathRole = Qt::UserRole + 1, NameRole, DirectoryRole, HiddenRole, IgnoredRole, DepthRole, ExpandedRole };

    explicit FileTreeModel(QObject* parent = nullptr);
    ~FileTreeModel() override;

    int rowCount(const QModelIndex& parent = {}) const override;
    QVariant data(const QModelIndex& index, int role) const override;
    QHash<int, QByteArray> roleNames() const override;

    QString root() const { return m_root; }
    QString rootName() const;
    bool showHidden() const { return m_showHidden; }
    void setShowHidden(bool show);
    bool panelVisible() const { return m_panelVisible; }
    void setPanelVisible(bool visible);
    bool loading() const { return m_loading; }

    // Follows the focused pane: the tree shows `directory`'s repository root,
    // or `directory` itself outside a repository.
    Q_INVOKABLE void setDirectory(const QString& directory);
    // Shows `root` directly, skipping the repository lookup (tests, and a
    // pane whose root is already known).
    void setRoot(const QString& root);

    Q_INVOKABLE void toggle(int row);
    Q_INVOKABLE void expand(const QString& path);
    Q_INVOKABLE void collapse(const QString& path);
    Q_INVOKABLE void collapseAll();
    Q_INVOKABLE void refresh();
    // Opens the folders leading to `path`; `revealed(row)` follows once it shows.
    Q_INVOKABLE void reveal(const QString& path);
    Q_INVOKABLE int rowOf(const QString& path) const;
    // The row of `row`'s parent folder, or -1 at the top level.
    Q_INVOKABLE int parentRow(int row) const;
    Q_INVOKABLE QString relativePath(const QString& path) const;

    // Blocks until the running build lands (tests).
    void waitForIdle();

    // Optional override for tests; defaults to WorkspaceBackend::current().
    void setBackend(WorkspaceBackend* backend);
    WorkspaceBackend* backend() const;

signals:
    void rootChanged();
    void showHiddenChanged();
    void panelVisibleChanged();
    void loadingChanged();
    void countChanged();
    void revealed(int row);

private:
    struct Result {
        QVector<filetree::Row> rows;
        QString root;
        // Whether `ignored` was read again; nothing in it means not a repository.
        bool reloaded = false;
        std::optional<filetree::IgnoredSet> ignored;
        bool disconnected = false;
    };

    void requestBuild(bool reloadIgnored);
    void startBuild();
    void land(int generation, const Result& result);
    void apply(const QVector<filetree::Row>& rows);
    void updateWatches();
    void fileEvent(const QString& path);
    void setLoading(bool loading);
    void tryReveal();

    QString m_directory;
    QString m_root;
    bool m_showHidden = false;
    bool m_panelVisible = true;
    bool m_loading = false;
    bool m_stale = false;
    QVector<filetree::Row> m_rows;
    QSet<QString> m_expanded;
    QHash<QString, QSet<QString>> m_expandedByRoot;
    QHash<QString, QString> m_rootCache;
    filetree::IgnoredSet m_ignored;
    bool m_ignoredLoaded = false;

    int m_generation = 0;
    int m_resolveGeneration = 0;
    bool m_building = false;
    bool m_againWhenDone = false;
    bool m_reloadIgnoredAgain = false;
    QThreadPool m_pool;

    QString m_pendingReveal;

    QFileSystemWatcher m_watcher;
    QTimer m_eventTimer;
    QElapsedTimer m_sinceEventRefresh;
    WorkspaceBackend* m_backend = nullptr;
    quint64 m_remoteWatchId = 0;
};
