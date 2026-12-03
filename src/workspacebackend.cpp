#include "workspacebackend.h"

#include "editor/editortext.h"
#include "gitbranch.h"

#include <QCryptographicHash>
#include <QDateTime>
#include <QDir>
#include <QElapsedTimer>
#include <QFile>
#include <QFileInfo>
#include <QFileSystemWatcher>
#include <QProcess>

#include <algorithm>
#include <unistd.h>

namespace {

std::atomic<WorkspaceBackend*> g_currentBackend{nullptr};

qint64 fileMtimeMs(const QFileInfo& info) {
    const QDateTime dt = info.lastModified();
    return dt.isValid() ? dt.toMSecsSinceEpoch() : 0;
}

QString sha256Hex(const QByteArray& bytes) {
    return QString::fromLatin1(QCryptographicHash::hash(bytes, QCryptographicHash::Sha256).toHex());
}

QString sha256File(const QString& path, qint64 maxBytes = workspace::kMaxFileBytes) {
    QFile f(path);
    if (!f.open(QIODevice::ReadOnly)) return {};
    QCryptographicHash hash(QCryptographicHash::Sha256);
    qint64 total = 0;
    char buf[65536];
    while (total < maxBytes) {
        const qint64 n = f.read(buf, std::min<qint64>(sizeof(buf), maxBytes - total));
        if (n <= 0) break;
        hash.addData(QByteArrayView(buf, qsizetype(n)));
        total += n;
    }
    return QString::fromLatin1(hash.result().toHex());
}

}  // namespace

WorkspaceBackend* WorkspaceBackend::current() {
    if (WorkspaceBackend* b = g_currentBackend.load(std::memory_order_acquire)) return b;
    static LocalWorkspaceBackend s_local;
    return &s_local;
}

WorkspaceBackendNotifier* WorkspaceBackend::notifier() {
    static WorkspaceBackendNotifier s_notifier;
    return &s_notifier;
}

void WorkspaceBackend::setCurrent(WorkspaceBackend* backend) {
    if (g_currentBackend.exchange(backend, std::memory_order_acq_rel) != backend) {
        emit notifier()->currentChanged();
    }
}

QString WorkspaceBackend::disconnectedMessage(const QString& action) const {
    const QString host = hostName().isEmpty() ? QStringLiteral("remote host") : hostName();
    if (action.isEmpty()) return QStringLiteral("Disconnected from %1. Reconnect to continue.").arg(host);
    return QStringLiteral("Disconnected from %1. Reconnect to %2.").arg(host, action);
}

QString WorkspaceBackend::gitMissingMessage() const {
    const QString host = hostName().isEmpty() ? QStringLiteral("remote host") : hostName();
    return QStringLiteral("git isn't installed on %1").arg(host);
}

// --- LocalWorkspaceBackend ---------------------------------------------------

LocalWorkspaceBackend::LocalWorkspaceBackend(QObject* parent) : WorkspaceBackend(parent) {}

LocalWorkspaceBackend::~LocalWorkspaceBackend() = default;

workspace::ListDirResult LocalWorkspaceBackend::listDir(const QString& /*root*/, const QString& path,
                                                        bool /*showHidden*/) {
    workspace::ListDirResult res;
    const QDir dir(path);
    if (!dir.exists()) {
        res.code = QStringLiteral("not_found");
        res.error = QStringLiteral("Directory does not exist");
        return res;
    }
    const QFileInfoList infos =
        dir.entryInfoList(QDir::AllEntries | QDir::NoDotAndDotDot | QDir::Hidden | QDir::System, QDir::NoSort);
    res.entries.reserve(infos.size());
    const QString prefix = path.endsWith(QLatin1Char('/')) ? path : (path + QLatin1Char('/'));
    for (const QFileInfo& info : infos) {
        workspace::DirEntry e;
        e.name = info.fileName();
        e.path = prefix + e.name;
        e.isDir = info.isDir();
        e.isSymlink = info.isSymLink();
        e.isHidden = e.name.startsWith(QLatin1Char('.'));
        e.size = info.size();
        e.mtimeMs = fileMtimeMs(info);
        res.entries.push_back(std::move(e));
    }
    res.ok = true;
    return res;
}

workspace::StatResult LocalWorkspaceBackend::stat(const QString& /*root*/, const QString& path, bool computeHash) {
    workspace::StatResult res;
    const QFileInfo info(path);
    res.ok = true;
    res.exists = info.exists();
    res.isFile = info.isFile();
    res.isDir = info.isDir();
    res.isSymlink = info.isSymLink();
    res.size = info.exists() ? info.size() : -1;
    res.mtimeMs = info.exists() ? fileMtimeMs(info) : 0;
    if (info.exists()) {
        res.writable = info.isWritable();
        res.owner = info.owner();
        const uint uid = info.ownerId();
        res.ownedByCurrentUser = (uid == uint(-2)) || (uid == uint(::geteuid()));
    }
    if (computeHash && info.isFile() && info.size() <= workspace::kMaxFileBytes) {
        res.sha256 = sha256File(path);
    }
    return res;
}

workspace::ReadFileResult LocalWorkspaceBackend::readFile(const QString& /*root*/, const QString& path, qint64 maxBytes,
                                                          bool allowBinary) {
    workspace::ReadFileResult res;
    const QFileInfo info(path);
    if (!info.isFile()) {
        res.code = info.exists() ? QStringLiteral("not_file") : QStringLiteral("not_found");
        res.error = QStringLiteral("%1 doesn't exist or isn't a file.").arg(path);
        return res;
    }
    if (info.size() > maxBytes) {
        res.code = QStringLiteral("too_large");
        res.size = info.size();
        res.error = QStringLiteral("%1 is too large to open here (over %2 MB).").arg(info.fileName()).arg(maxBytes >> 20);
        return res;
    }
    QFile f(path);
    if (!f.open(QIODevice::ReadOnly)) {
        res.code = QStringLiteral("io_error");
        res.error = QStringLiteral("Couldn't open %1: %2").arg(info.fileName(), f.errorString());
        return res;
    }
    const QByteArray bytes = f.read(maxBytes + 1);
    if (bytes.size() > maxBytes) {
        res.code = QStringLiteral("too_large");
        res.size = bytes.size();
        res.error = QStringLiteral("%1 is too large to open here (over %2 MB).").arg(info.fileName()).arg(maxBytes >> 20);
        return res;
    }
    res.binary = editorfile::looksBinary(bytes);
    res.size = bytes.size();
    res.mtimeMs = fileMtimeMs(info);
    res.sha256 = sha256Hex(bytes);
    res.writable = info.isWritable();
    res.owner = info.owner();
    {
        const uint uid = info.ownerId();
        res.ownedByCurrentUser = (uid == uint(-2)) || (uid == uint(::geteuid()));
    }
    if (!res.binary || allowBinary) res.bytes = bytes;
    res.ok = true;
    return res;
}

workspace::WriteFileResult LocalWorkspaceBackend::writeFile(const QString& /*root*/, const QString& path,
                                                            const QByteArray& bytes,
                                                            const workspace::WriteConflictCheck& check,
                                                            bool overwrite) {
    workspace::WriteFileResult res;
    if (!overwrite) {
        const QFileInfo existing(path);
        if (existing.exists()) {
            bool conflict = false;
            if (check.hasMtime && fileMtimeMs(existing) != check.expectedMtimeMs) conflict = true;
            if (check.hasSize && existing.size() != check.expectedSize) conflict = true;
            if (!check.expectedSha256.isEmpty() && sha256File(path) != check.expectedSha256) conflict = true;
            if (conflict) {
                res.code = QStringLiteral("conflict");
                res.error = QStringLiteral("File changed on disk");
                return res;
            }
        }
    }
    const QString err = editorfile::write(path, bytes);
    if (!err.isEmpty()) {
        res.code = QStringLiteral("io_error");
        res.error = err;
        return res;
    }
    const QFileInfo after(path);
    res.ok = true;
    res.size = after.size();
    res.mtimeMs = fileMtimeMs(after);
    res.sha256 = sha256Hex(bytes);
    return res;
}

workspace::SearchResult LocalWorkspaceBackend::search(const QString& /*root*/, const QString& directory,
                                                      const QString& query, int maxResults, int timeoutMs,
                                                      const std::shared_ptr<std::atomic<bool>>& cancel,
                                                      const QString& programOverride, bool programOverrideIsRipgrep) {
    workspace::SearchResult res;
    const QString trimmed = query.trimmed();
    if (trimmed.isEmpty()) {
        res.ok = true;
        res.outcome = search::Outcome::Complete;
        return res;
    }
    const search::CommandSpec cmd =
        search::buildCommand(directory, trimmed, programOverride, programOverrideIsRipgrep);
    if (!cmd.error.isEmpty()) {
        res.code = QStringLiteral("search_unavailable");
        res.error = cmd.error;
        res.outcome = search::Outcome::Failed;
        return res;
    }

    QProcess proc;
    proc.setWorkingDirectory(directory);
    proc.setStandardErrorFile(QProcess::nullDevice());
    proc.start(cmd.program, cmd.args);
    if (!proc.waitForStarted(3000)) {
        res.code = QStringLiteral("search_failed");
        res.error = proc.errorString();
        res.outcome = search::Outcome::Failed;
        return res;
    }

    QByteArray buffer;
    bool capped = false;
    bool timedOut = false;
    bool cancelled = false;
    QElapsedTimer timer;
    timer.start();

    const auto drain = [&]() {
        int from = 0;
        for (int nl = buffer.indexOf('\n'); nl >= 0 && !capped; nl = buffer.indexOf('\n', from)) {
            const QByteArray line = buffer.mid(from, nl - from);
            from = nl + 1;
            const auto m = cmd.ripgrep ? search::parseRipgrepLine(line) : search::parseGrepLine(line, trimmed);
            if (!m) continue;
            res.matches.push_back(*m);
            if (res.matches.size() >= maxResults) {
                capped = true;
                proc.kill();
                break;
            }
        }
        buffer.remove(0, from);
    };

    while (proc.state() != QProcess::NotRunning) {
        if (cancel && cancel->load(std::memory_order_acquire)) {
            cancelled = true;
            proc.kill();
            proc.waitForFinished(1000);
            break;
        }
        if (timer.elapsed() >= timeoutMs) {
            timedOut = true;
            proc.kill();
            proc.waitForFinished(1000);
            break;
        }
        proc.waitForReadyRead(25);
        buffer += proc.readAllStandardOutput();
        drain();
        if (capped) {
            proc.waitForFinished(1000);
            break;
        }
    }
    if (!cancelled) {
        buffer += proc.readAllStandardOutput();
        if (!buffer.isEmpty() && !buffer.endsWith('\n')) buffer.append('\n');
        drain();
    }

    if (cancelled) {
        res.code = QStringLiteral("cancelled");
        res.error = QStringLiteral("Search cancelled");
        res.outcome = search::Outcome::Failed;
        return res;
    }
    res.ok = true;
    if (capped) {
        res.outcome = search::Outcome::CappedAtLimit;
    } else if (timedOut) {
        res.outcome = search::Outcome::StoppedByTimeout;
    } else {
        const bool normal = proc.exitStatus() == QProcess::NormalExit;
        const int exitCode = proc.exitCode();
        res.outcome = (!normal || (exitCode != 0 && exitCode != 1 && res.matches.isEmpty()))
                          ? search::Outcome::Failed
                          : search::Outcome::Complete;
    }
    return res;
}

git::ProcessResult LocalWorkspaceBackend::runGit(const QString& root, const QStringList& args,
                                                 const git::RunOptions& options,
                                                 const std::shared_ptr<std::atomic<bool>>& /*cancel*/) {
    return git::runGit(root, args, options);
}

workspace::HeadResult LocalWorkspaceBackend::headAt(const QString& /*root*/, const QString& directory) {
    const git::HeadInfo info = git::headAtLocal(directory);
    workspace::HeadResult r;
    r.ok = true;
    r.root = info.root;
    r.branch = info.branch;
    r.linkedWorktree = info.linkedWorktree;
    return r;
}

quint64 LocalWorkspaceBackend::addWatch(workspace::WatchKind /*kind*/, const QString& /*root*/,
                                        const QStringList& paths, std::function<void(const QStringList&)> callback) {
    if (paths.isEmpty() || !callback) return 0;
    if (!m_watcher) {
        m_watcher = new QFileSystemWatcher(this);
        connect(m_watcher, &QFileSystemWatcher::fileChanged, this, &LocalWorkspaceBackend::onWatchedPathChanged);
        connect(m_watcher, &QFileSystemWatcher::directoryChanged, this, &LocalWorkspaceBackend::onWatchedPathChanged);
    }
    const quint64 id = m_nextWatchId++;
    LocalWatch entry;
    entry.callback = std::move(callback);
    for (const QString& p : paths) {
        if (p.isEmpty()) continue;
        if (!m_pathToWatches.contains(p)) m_watcher->addPath(p);
        m_pathToWatches[p].insert(id);
        entry.paths.append(p);
    }
    m_watches.insert(id, std::move(entry));
    return id;
}

void LocalWorkspaceBackend::removeWatch(quint64 watchId) {
    auto it = m_watches.find(watchId);
    if (it == m_watches.end()) return;
    const QStringList paths = it->paths;
    m_watches.erase(it);
    for (const QString& p : paths) {
        auto pit = m_pathToWatches.find(p);
        if (pit == m_pathToWatches.end()) continue;
        pit->remove(watchId);
        if (pit->isEmpty()) {
            m_pathToWatches.erase(pit);
            if (m_watcher) m_watcher->removePath(p);
        }
    }
}

void LocalWorkspaceBackend::onWatchedPathChanged(const QString& path) {
    const QSet<quint64> ids = m_pathToWatches.value(path);
    for (quint64 id : ids) {
        if (auto it = m_watches.constFind(id); it != m_watches.constEnd() && it->callback) {
            it->callback({path});
        }
    }
}
