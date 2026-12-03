#pragma once

#include "workspacebackend.h"

#include <QJsonObject>

#include <atomic>
#include <condition_variable>
#include <memory>
#include <mutex>
#include <thread>
#include <unordered_map>

class RemoteTransport;

// WorkspaceBackend implementation that talks to remote `cortlandd` over one
// dedicated virtual channel on the existing RemoteTransport stdio mux.
// Thread-safe: callers on any thread (GUI or QThreadPool workers) may issue
// concurrent requests without deadlocking the Qt event loop.
class RemoteWorkspaceBackend : public WorkspaceBackend {
    Q_OBJECT
public:
    explicit RemoteWorkspaceBackend(RemoteTransport* transport, bool supported = true, QObject* parent = nullptr);
    ~RemoteWorkspaceBackend() override;

    void setSupported(bool supported);
    void setPaused(bool paused);
    bool isPaused() const { return m_paused.load(std::memory_order_acquire); }
    void setGitMissing(bool missing);
    void applyCapabilities(const QStringList& capabilities, const QJsonObject& tools);

    bool isRemote() const override { return true; }
    bool isSupported() const override { return m_supported.load(std::memory_order_acquire); }
    bool isConnected() const override;
    QString hostName() const override;
    bool gitMissing() const override { return m_gitMissing.load(std::memory_order_acquire); }
    void recheckToolsAsync() override;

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

    void stop();

private:
    struct PendingRequest {
        quint64 id = 0;
        bool done = false;
        QJsonObject response;
        QString transportErrorCode;
        QString transportError;
        std::mutex mu;
        std::condition_variable cv;
    };

    struct RemoteWatch {
        quint64 id = 0;
        workspace::WatchKind kind = workspace::WatchKind::Dir;
        QString root;
        QStringList paths;
        std::function<void(const QStringList&)> callback;
    };

    QJsonObject sendRequest(QJsonObject req, int timeoutMs, const std::shared_ptr<std::atomic<bool>>& cancel,
                            const QString& actionForDisconnect = {});
    void enqueueFrame(const QByteArray& encoded);
    void wakeIoThread();
    void runLoop();
    void failAllPending(const QString& code, const QString& error);
    bool ensureChannelOpen(int& fd, QByteArray& inbuf);
    void sendAllWatches(QByteArray& outbox);

    RemoteTransport* m_transport = nullptr;
    std::atomic<bool> m_supported{true};
    std::atomic<bool> m_paused{false};
    std::atomic<bool> m_stopping{false};
    std::atomic<bool> m_forceCloseChannel{false};
    std::atomic<bool> m_everConnected{false};
    std::atomic<bool> m_gitMissing{false};
    std::atomic<quint64> m_nextReqId{1};
    std::atomic<quint64> m_nextWatchId{1};

    int m_wakePipe[2] = {-1, -1};
    std::thread m_thread;

    std::mutex m_mu;
    QByteArray m_outQueue;
    quint64 m_toolsCheckReqId = 0;
    std::unordered_map<quint64, std::shared_ptr<PendingRequest>> m_pending;
    std::unordered_map<quint64, RemoteWatch> m_watches;
};
