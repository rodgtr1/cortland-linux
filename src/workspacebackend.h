#pragma once

#include "gitservice.h"
#include "searchcore.h"

#include <QByteArray>
#include <QHash>
#include <QObject>
#include <QSet>
#include <QString>
#include <QStringList>
#include <QVector>

#include <atomic>
#include <functional>
#include <memory>

class QFileSystemWatcher;

namespace workspace {

constexpr qint64 kMaxFileBytes = 10 * 1024 * 1024;  // 10 MiB (matches editorfile::kMaxFileSize)

struct DirEntry {
    QString name;
    QString path;
    bool isDir = false;
    bool isSymlink = false;
    bool isHidden = false;
    qint64 size = 0;
    qint64 mtimeMs = 0;
};

struct ListDirResult {
    bool ok = false;
    QString code;
    QString error;
    QVector<DirEntry> entries;
    bool truncated = false;
};

struct StatResult {
    bool ok = false;
    QString code;
    QString error;
    bool exists = false;
    bool isFile = false;
    bool isDir = false;
    bool isSymlink = false;
    qint64 size = -1;
    qint64 mtimeMs = 0;
    QString sha256;
    bool writable = true;
    QString owner;
    bool ownedByCurrentUser = true;
};

struct ReadFileResult {
    bool ok = false;
    QString code;
    QString error;
    QByteArray bytes;
    qint64 size = -1;
    qint64 mtimeMs = 0;
    QString sha256;
    bool binary = false;
    bool truncated = false;
    bool writable = true;
    QString owner;
    bool ownedByCurrentUser = true;
};

struct WriteConflictCheck {
    bool hasMtime = false;
    qint64 expectedMtimeMs = 0;
    bool hasSize = false;
    qint64 expectedSize = -1;
    QString expectedSha256;
};

struct WriteFileResult {
    bool ok = false;
    QString code;  // "conflict", "disconnected", "path_escape", "too_large", "io_error", ...
    QString error;
    qint64 size = -1;
    qint64 mtimeMs = 0;
    QString sha256;
};

struct SearchResult {
    bool ok = false;
    QString code;
    QString error;
    search::Outcome outcome = search::Outcome::Complete;
    QVector<search::Match> matches;
};

struct HeadResult {
    bool ok = false;
    QString code;
    QString error;
    QString root;
    QString branch;
    bool linkedWorktree = false;
};

enum class WatchKind {
    Dir,
    File,
    GitStatus,
    GitBranch,
};

}  // namespace workspace

// Single abstraction for filesystem, search, git, and watch operations used by
// FileTreeModel, EditorDocument, SearchModel, and (Step 3b-2) Git/Changes.
// Local windows use LocalWorkspaceBackend (today's local disk code unchanged);
// remote windows use RemoteWorkspaceBackend over the existing SSH mux channel.
class WorkspaceBackendNotifier : public QObject {
    Q_OBJECT
public:
    using QObject::QObject;
signals:
    void currentChanged();
};

class WorkspaceBackend : public QObject {
    Q_OBJECT
public:
    explicit WorkspaceBackend(QObject* parent = nullptr) : QObject(parent) {}
    ~WorkspaceBackend() override = default;

    // Process-wide active backend; defaults to LocalWorkspaceBackend.
    static WorkspaceBackend* current();
    static void setCurrent(WorkspaceBackend* backend);
    static WorkspaceBackendNotifier* notifier();

    virtual bool isRemote() const = 0;
    virtual bool isSupported() const = 0;
    virtual bool isConnected() const = 0;
    virtual QString hostName() const = 0;
    virtual bool gitMissing() const { return false; }
    virtual void recheckToolsAsync() {}

    QString disconnectedMessage(const QString& action = {}) const;
    QString gitMissingMessage() const;

    virtual workspace::ListDirResult listDir(const QString& root, const QString& path, bool showHidden) = 0;
    virtual workspace::StatResult stat(const QString& root, const QString& path, bool computeHash = false) = 0;
    virtual workspace::ReadFileResult readFile(const QString& root, const QString& path,
                                               qint64 maxBytes = workspace::kMaxFileBytes,
                                               bool allowBinary = false) = 0;
    virtual workspace::WriteFileResult writeFile(const QString& root, const QString& path, const QByteArray& bytes,
                                                 const workspace::WriteConflictCheck& check = {},
                                                 bool overwrite = false) = 0;
    virtual workspace::SearchResult search(const QString& root, const QString& directory, const QString& query,
                                           int maxResults = search::kMaxResults, int timeoutMs = search::kTimeoutMs,
                                           const std::shared_ptr<std::atomic<bool>>& cancel = nullptr,
                                           const QString& programOverride = {},
                                           bool programOverrideIsRipgrep = true) = 0;
    virtual git::ProcessResult runGit(const QString& root, const QStringList& args,
                                      const git::RunOptions& options = {},
                                      const std::shared_ptr<std::atomic<bool>>& cancel = nullptr) = 0;
    virtual workspace::HeadResult headAt(const QString& root, const QString& directory) = 0;

    // Registers a watch and returns a non-zero watchId (or 0 on failure).
    // `callback` is invoked on the main thread with the changed paths.
    virtual quint64 addWatch(workspace::WatchKind kind, const QString& root, const QStringList& paths,
                             std::function<void(const QStringList&)> callback) = 0;
    virtual void removeWatch(quint64 watchId) = 0;

signals:
    void connectionChanged();
    void reconnected();
    void gitMissingChanged();
};

class LocalWorkspaceBackend : public WorkspaceBackend {
    Q_OBJECT
public:
    explicit LocalWorkspaceBackend(QObject* parent = nullptr);
    ~LocalWorkspaceBackend() override;

    bool isRemote() const override { return false; }
    bool isSupported() const override { return true; }
    bool isConnected() const override { return true; }
    QString hostName() const override { return {}; }

    workspace::ListDirResult listDir(const QString& root, const QString& path, bool showHidden) override;
    workspace::StatResult stat(const QString& root, const QString& path, bool computeHash = false) override;
    workspace::ReadFileResult readFile(const QString& root, const QString& path,
                                       qint64 maxBytes = workspace::kMaxFileBytes,
                                       bool allowBinary = false) override;
    workspace::WriteFileResult writeFile(const QString& root, const QString& path, const QByteArray& bytes,
                                         const workspace::WriteConflictCheck& check = {},
                                         bool overwrite = false) override;
    workspace::SearchResult search(const QString& root, const QString& directory, const QString& query,
                                   int maxResults = search::kMaxResults, int timeoutMs = search::kTimeoutMs,
                                   const std::shared_ptr<std::atomic<bool>>& cancel = nullptr,
                                   const QString& programOverride = {},
                                   bool programOverrideIsRipgrep = true) override;
    git::ProcessResult runGit(const QString& root, const QStringList& args, const git::RunOptions& options = {},
                              const std::shared_ptr<std::atomic<bool>>& cancel = nullptr) override;
    workspace::HeadResult headAt(const QString& root, const QString& directory) override;

    quint64 addWatch(workspace::WatchKind kind, const QString& root, const QStringList& paths,
                     std::function<void(const QStringList&)> callback) override;
    void removeWatch(quint64 watchId) override;

private:
    struct LocalWatch {
        QStringList paths;
        std::function<void(const QStringList&)> callback;
    };
    void onWatchedPathChanged(const QString& path);

    QFileSystemWatcher* m_watcher = nullptr;
    quint64 m_nextWatchId = 1;
    QHash<quint64, LocalWatch> m_watches;
    QHash<QString, QSet<quint64>> m_pathToWatches;
};
