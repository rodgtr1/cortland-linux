#include "gitpanelmodel.h"
#include "workspacebackend.h"

#include <QDir>
#include <QFileInfo>
#include <QFutureWatcher>
#include <QtConcurrent>

namespace {

// Runs `work` on the thread pool and hands its result to `done` on the
// receiver's thread; dropped if the receiver is gone by then.
template <typename Work, typename Done>
void inBackground(QObject* receiver, Work work, Done done) {
    using R = decltype(work());
    auto* watcher = new QFutureWatcher<R>(receiver);
    QObject::connect(watcher, &QFutureWatcher<R>::finished, receiver, [watcher, done] {
        done(watcher->result());
        watcher->deleteLater();
    });
    watcher->setFuture(QtConcurrent::run(std::move(work)));
}

QString directoryOf(const QString& path) {
    QString p = path;
    if (p.endsWith('/')) p.chop(1);
    const int slash = p.lastIndexOf('/');
    return slash < 0 ? QString() : p.left(slash);
}

QString fileNameOf(const QString& path) {
    QString p = path;
    if (p.endsWith('/')) p.chop(1);
    return p.mid(p.lastIndexOf('/') + 1) + (path.endsWith('/') ? "/" : "");
}

} // namespace

GitPanelModel::GitPanelModel(QObject* parent, git::Service service)
    : QObject(parent), m_service(std::move(service)), m_watcher(this) {
    m_unsuppress.setSingleShot(true);
    m_unsuppress.setInterval(kWatcherSettleMs);
    connect(&m_unsuppress, &QTimer::timeout, this, [this] { m_watcherSuppressed = false; });
    m_fallback.setInterval(kFallbackRefreshMs);
    connect(&m_fallback, &QTimer::timeout, this, &GitPanelModel::watcherFired);
    connect(&m_watcher, &gitwatch::RepositoryWatcher::changed, this, [this] {
        if (!m_watcherSuppressed) watcherFired();
    });
    connectToBackend();
    connect(WorkspaceBackend::notifier(), &WorkspaceBackendNotifier::currentChanged, this, [this] {
        connectToBackend();
        emit changed();
    });
}

void GitPanelModel::connectToBackend() {
    disconnect(m_backendReconnectConn);
    disconnect(m_backendGitMissingConn);
    if (WorkspaceBackend* b = WorkspaceBackend::current(); b && b->isRemote()) {
        m_backendReconnectConn = connect(b, &WorkspaceBackend::reconnected, this, [this] {
            m_rootCache.clear();
            if (!m_root.isEmpty()) {
                watcherFired();
            } else if (!m_directory.isEmpty()) {
                const QString dir = m_directory;
                m_directory.clear();
                setDirectory(dir);
            }
        });
        m_backendGitMissingConn = connect(b, &WorkspaceBackend::gitMissingChanged, this, [this, b] {
            if (b->gitMissing()) {
                m_rootCache.clear();
                m_root.clear();
                ++m_generation;
                m_state = git::RepositoryState{};
                m_error.clear();
                m_stale = false;
                m_watcher.stop();
                m_fallback.stop();
                setLoading(false);
                emit changed();
                emit operationChanged();
            } else {
                m_rootCache.clear();
                emit changed();
                if (!m_directory.isEmpty()) {
                    const QString dir = m_directory;
                    m_directory.clear();
                    setDirectory(dir);
                }
            }
        });
    }
}

// --- properties ----------------------------------------------------------------------------

QVariantList GitPanelModel::files() const {
    QVariantList out;
    out.reserve(m_state.files.size());
    for (const git::StatusEntry& e : m_state.files) {
        const git::FileStatus s = e.displayStatus();
        out << QVariantMap{{"path", e.path},
                           {"fileName", fileNameOf(e.path)},
                           {"directory", directoryOf(e.path)},
                           {"status", QString(git::statusChar(s))},
                           {"statusName", git::displayName(s)},
                           {"staged", e.isStaged()},
                           {"conflicted", e.isConflicted()},
                           {"untracked", e.isUntracked()},
                           {"isDirectory", e.isDirectory()},
                           {"originalPath", e.originalPath}};
    }
    return out;
}

QVariantList GitPanelModel::branchDiffFiles() const {
    QVariantList out;
    out.reserve(m_state.branchDiffFiles.size());
    for (const git::BranchDiffEntry& e : m_state.branchDiffFiles) {
        out << QVariantMap{{"path", e.path},
                           {"fileName", fileNameOf(e.path)},
                           {"directory", directoryOf(e.path)},
                           {"status", QString(git::statusChar(e.fileStatus()))},
                           {"statusName", git::displayName(e.fileStatus())}};
    }
    return out;
}

int GitPanelModel::stagedCount() const {
    int n = 0;
    for (const git::StatusEntry& e : m_state.files)
        if (e.isStaged()) ++n;
    return n;
}

QString GitPanelModel::gitMissingMessage() const {
    if (WorkspaceBackend* b = WorkspaceBackend::current(); b && b->isRemote() && b->gitMissing()) {
        return b->gitMissingMessage();
    }
    return {};
}

QString GitPanelModel::displayOutput(const QString& output) {
    QStringList lines = output.split('\n');
    for (QString& line : lines) {
        if (line.endsWith('\r')) line.chop(1);  // a CRLF line ending
        line = line.mid(line.lastIndexOf('\r') + 1);
    }
    return lines.join('\n');
}

QString GitPanelModel::absolutePath(const QString& path) const {
    if (m_root.isEmpty()) return {};
    QString p = path;
    if (p.endsWith('/')) p.chop(1);
    return QDir(m_root).filePath(p);
}

void GitPanelModel::setLoading(bool loading) {
    if (loading == m_loading) return;
    m_loading = loading;
    emit loadingChanged();
}

void GitPanelModel::setOperation(const QString& root, const QString& op) {
    if (op == m_operations.value(root)) return;
    if (op.isEmpty()) m_operations.remove(root);
    else m_operations.insert(root, op);
    if (root == m_root) emit operationChanged();
}

void GitPanelModel::setPanelVisible(bool visible) {
    if (visible == m_panelVisible) return;
    m_panelVisible = visible;
    emit panelVisibleChanged();
    if (visible) {
        if (WorkspaceBackend* b = WorkspaceBackend::current(); b && b->isRemote()) {
            b->recheckToolsAsync();
        }
        if (m_stale) requestRefresh();
        else if (m_root.isEmpty() && !m_directory.isEmpty()) resolveDirectory(m_directory, /*bypassCache=*/true);
    }
}

// --- following the selected worktree ---------------------------------------------------------

void GitPanelModel::resolveDirectory(const QString& directory, bool bypassCache) {
    if (directory.isEmpty()) return;
    if (WorkspaceBackend* b = WorkspaceBackend::current(); b && b->isRemote() && b->gitMissing()) {
        ++m_resolveGeneration;
        rootResolved(directory, {});
        emit changed();
        return;
    }
    // Every prompt re-reports the working directory, so a known directory
    // never forks another `git rev-parse` unless explicitly re-checked.
    if (!bypassCache) {
        const auto cached = m_rootCache.constFind(directory);
        if (cached != m_rootCache.constEnd()) {
            ++m_resolveGeneration;
            rootResolved(directory, *cached);
            return;
        }
    }
    const int generation = ++m_resolveGeneration;
    const git::Service service = m_service;
    inBackground(
        this, [service, directory] { return service.repositoryRoot(directory); },
        [this, generation, directory](const QString& root) {
            // Only a repository is remembered: a directory that becomes one
            // later (`git init`) is found by the next refresh or prompt return.
            if (!root.isEmpty()) m_rootCache.insert(directory, root);
            else m_rootCache.remove(directory);
            if (generation == m_resolveGeneration) rootResolved(directory, root);
        });
}

void GitPanelModel::setDirectory(const QString& directory) {
    if (directory.isEmpty() || directory == m_directory) return;
    m_directory = directory;
    resolveDirectory(directory, /*bypassCache=*/false);
}

void GitPanelModel::showRepository(const QString& root) {
    if (root.isEmpty()) return;
    if (WorkspaceBackend* b = WorkspaceBackend::current(); b && b->isRemote() && b->gitMissing()) return;
    m_directory = root;
    m_rootCache.insert(root, root);
    ++m_resolveGeneration;  // a lookup still running must not move it away again
    rootResolved(root, root);
}

void GitPanelModel::onPromptReturned(const QString& directory) {
    const QString target = directory.isEmpty() ? m_directory : directory;
    if (!target.isEmpty() && target != m_directory) m_directory = target;
    if (WorkspaceBackend* b = WorkspaceBackend::current(); b && b->isRemote() && b->gitMissing()) {
        b->recheckToolsAsync();
        return;
    }
    if (m_directory.isEmpty()) return;
    resolveDirectory(m_directory, /*bypassCache=*/true);
}

QString GitPanelModel::sandboxWorkspaceHolding(const QString& root) const {
    return worktree::sandboxWorkspaceHolding(root, m_sandboxRoots ? m_sandboxRoots() : worktree::SandboxRoots());
}

void GitPanelModel::rootResolved(const QString& directory, const QString& resolved) {
    Q_UNUSED(directory);
    QString root = resolved;
    QString refusal;
    if (const QString workspace = sandboxWorkspaceHolding(root); !workspace.isEmpty()) {
        refusal = QFileInfo(root).canonicalFilePath() == workspace
                      ? tr("%1 isn't shown: a sandboxed pane can write its git settings, which could run programs "
                           "outside the sandbox.")
                            .arg(root)
                      : tr("%1 isn't shown: it's a repository inside %2, which a sandboxed pane can write, so its git "
                           "settings could run programs outside the sandbox.")
                            .arg(root, workspace);
        root.clear();
    }
    if (refusal != m_refusal) {
        m_refusal = refusal;
        if (root == m_root) emit changed();
    }
    if (root == m_root) return;
    m_root = root;
    ++m_generation;  // a refresh of the old repository is dropped when it lands
    m_state = git::RepositoryState{};
    m_error.clear();
    m_stale = false;
    m_watcher.stop();
    m_fallback.stop();
    m_unsuppress.stop();
    m_watcherSuppressed = m_pendingMutations.value(root) > 0;
    if (!root.isEmpty()) {
        m_watcher.watchStatus(root);
        m_fallback.start();
        requestRefresh();
    } else {
        setLoading(false);
    }
    emit changed();
    emit operationChanged();
}

// --- refreshing ----------------------------------------------------------------------------

void GitPanelModel::refresh() {
    if (WorkspaceBackend* b = WorkspaceBackend::current(); b && b->isRemote() && b->gitMissing()) {
        b->recheckToolsAsync();
        emit changed();
        return;
    }
    if (m_root.isEmpty()) {
        // The directory may have become a repository since it was checked.
        resolveDirectory(m_directory, /*bypassCache=*/true);
        return;
    }
    requestRefresh();
}

void GitPanelModel::watcherFired() {
    if (!m_panelVisible) {
        m_stale = true;
        return;
    }
    requestRefresh();
}

void GitPanelModel::requestRefresh() {
    if (m_root.isEmpty()) return;
    // A sandboxed pane started in a workspace holding it since it was picked.
    if (!sandboxWorkspaceHolding(m_root).isEmpty()) return rootResolved(m_directory, m_root);
    if (WorkspaceBackend* b = WorkspaceBackend::current(); b && b->isRemote() && b->gitMissing()) {
        m_watcher.stop();
        m_fallback.stop();
        setLoading(false);
        emit changed();
        return;
    }
    m_stale = false;
    if (m_inFlight) {
        m_againWhenDone = true;
        return;
    }
    m_inFlight = true;
    setLoading(true);
    const int generation = ++m_generation;
    const QString root = m_root;
    const git::Service service = m_service;
    inBackground(
        this, [service, root] { return service.repositoryState(root); },
        [this, generation, root](const git::Result<git::RepositoryState>& result) {
            m_inFlight = false;
            if (generation == m_generation && root == m_root) applyState(result);
            if (m_againWhenDone) {
                m_againWhenDone = false;
                requestRefresh();
            } else {
                setLoading(false);
            }
        });
}

QString GitPanelModel::filterNote() const {
    if (m_state.unfiltered.isEmpty()) return {};
    return tr("A sandboxed agent works in this checkout, so git's filters are off here, and a file that uses one (%1) can show as "
              "changed when it isn't.")
        .arg(m_state.unfiltered.mid(0, 5).join(QStringLiteral(", ")));
}

QString GitPanelModel::hooksNote() const {
    const gitguard::SkippedHooks& s = m_state.skippedHooks;
    if (s.isEmpty()) return {};
    QStringList quoted;
    for (const QString& name : s.config) quoted << QLatin1Char('"') + name + QLatin1Char('"');
    const QString names = gitguard::fileList(quoted);
    const bool one = s.config.size() == 1;
    const QString config = one ? tr("the hook %1 in git's config").arg(names) : tr("these hooks in git's config: %1").arg(names);
    if (s.folder.isEmpty())
        return one ? tr("A sandboxed agent works here and can change %1, so Commit and Push skip it. To run it, commit in a terminal.").arg(config)
                   : tr("A sandboxed agent works here, so Commit and Push skip %1. To run them, commit in a terminal.").arg(config);
    // The hook that's a link is the reason; all in its folder are skipped.
    const QString folder = tr("the hooks in %1").arg(s.folder);
    QString changed = s.link.isEmpty() ? folder : tr("%1/%2, which is a link").arg(s.folder, s.link);
    QString skipped = s.link.isEmpty() ? tr("them") : folder;
    if (!s.config.isEmpty()) {
        if (!s.link.isEmpty()) skipped = tr("%1 and %2").arg(folder, names);
        changed = tr("%1 and %2").arg(changed, config);
    }
    return tr("A sandboxed agent works here and can change %1, so Commit and Push skip %2. To run them, commit in a terminal.")
        .arg(changed, skipped);
}

void GitPanelModel::applyState(const git::Result<git::RepositoryState>& result) {
    if (result.ok()) {
        m_state = *result;
        m_error.clear();
    } else if (result.error.kind == git::Error::GitNotInstalled) {
        m_root.clear();
        m_state = git::RepositoryState{};
        m_error.clear();
        m_watcher.stop();
        m_fallback.stop();
        emit operationChanged();
    } else if (result.error.kind == git::Error::GitFailed) {
        // git ran and refused (the repository was just deleted): show it as
        // empty, as the Mac app does, rather than an error.
        m_state = git::RepositoryState{};
        m_state.repositoryRoot = m_root;
        m_error.clear();
    } else {
        // A timeout or a git that would not start: keep the last good list
        // rather than flashing "clean".
        m_error = tr("Failed to get git status: %1").arg(result.error.message());
    }
    emit changed();
}

// --- changing the repository ---------------------------------------------------------------

void GitPanelModel::beginMutation(const QString& root) {
    ++m_pendingMutations[root];
    if (root != m_root) return;
    m_watcherSuppressed = true;
    m_unsuppress.stop();
}

void GitPanelModel::endMutation(const QString& root) {
    const int left = std::max(0, m_pendingMutations.value(root) - 1);
    if (left > 0) m_pendingMutations.insert(root, left);
    else m_pendingMutations.remove(root);
    // The mutation's own trailing inotify events are swallowed for a moment;
    // the explicit refresh after it covers the change.
    if (left == 0 && root == m_root) m_unsuppress.start();
}

const git::StatusEntry* GitPanelModel::entry(const QString& path) const {
    for (const git::StatusEntry& e : m_state.files)
        if (e.path == path) return &e;
    return nullptr;
}

void GitPanelModel::runMutation(const QString& root, const QString& title, std::function<git::VoidResult()> work,
                                std::function<void()> onSuccess) {
    if (root.isEmpty()) return;
    if (!sandboxWorkspaceHolding(root).isEmpty()) return;  // a menu opened before a sandbox started there
    if (WorkspaceBackend* b = WorkspaceBackend::current(); b && b->isRemote() && !b->isConnected()) {
        emit operationFinished(title, false, b->disconnectedMessage(title.toLower()), root);
        return;
    }
    beginMutation(root);
    inBackground(this, std::move(work), [this, title, root, onSuccess](const git::VoidResult& r) {
        endMutation(root);
        // A failure is reported wherever the panel is by now.
        if (!r.ok()) emit operationFinished(title, false, r.error.message(), root);
        if (root != m_root) return;
        if (r.ok() && onSuccess) onSuccess();
        requestRefresh();
    });
}

void GitPanelModel::stage(const QString& path, const QString& in) {
    const git::Service service = m_service;
    const QString root = in.isEmpty() ? m_root : in;
    runMutation(root, tr("Stage"), [service, root, path] { return service.stage(root, path); },
                [this, path] {
                    // Flip the row now; the confirming refresh may queue behind
                    // another and is the source of truth when it lands.
                    for (git::StatusEntry& e : m_state.files) {
                        if (e.path != path) continue;
                        if (const auto chars = git::optimisticStatusChars(e, true)) {
                            e.staged = chars->first;
                            e.unstaged = chars->second;
                            emit changed();
                        }
                        break;
                    }
                });
}

void GitPanelModel::unstage(const QString& path, const QString& in) {
    const git::Service service = m_service;
    const QString root = in.isEmpty() ? m_root : in;
    runMutation(root, tr("Unstage"), [service, root, path] { return service.unstage(root, path); },
                [this, path] {
                    for (git::StatusEntry& e : m_state.files) {
                        if (e.path != path) continue;
                        if (const auto chars = git::optimisticStatusChars(e, false)) {
                            e.staged = chars->first;
                            e.unstaged = chars->second;
                            emit changed();
                        }
                        break;
                    }
                });
}

void GitPanelModel::stageAll() {
    const git::Service service = m_service;
    const QString root = m_root;
    runMutation(root, tr("Stage"), [service, root] { return service.stageAll(root); });
}

void GitPanelModel::unstageAll() {
    const git::Service service = m_service;
    const QString root = m_root;
    runMutation(root, tr("Unstage"), [service, root] { return service.unstageAll(root); });
}

void GitPanelModel::discard(const QString& path, const QString& in) {
    const git::Service service = m_service;
    const QString root = in.isEmpty() ? m_root : in;
    if (root == m_root) {
        const git::StatusEntry* e = entry(path);
        if (!e) return;
        const git::StatusEntry copy = *e;
        runMutation(root, tr("Discard"), [service, root, copy] { return service.discard(root, copy); });
        return;
    }
    // Confirmed after the panel moved to another worktree: the entry is read
    // from the one the question was about.
    runMutation(root, tr("Discard"), [service, root, path] {
        const git::Result<git::RepositoryState> state = service.repositoryState(root);
        if (!state.ok()) return git::VoidResult::failure(state.error);
        for (const git::StatusEntry& e : state->files)
            if (e.path == path) return service.discard(root, e);
        return git::succeeded();  // nothing left to discard
    });
}

void GitPanelModel::runUserOperation(const QString& name, const QString& title,
                                     std::function<git::Result<QString>()> work, std::function<void()> onSuccess) {
    if (m_root.isEmpty() || !operation().isEmpty()) return;
    const QString root = m_root;
    if (!sandboxWorkspaceHolding(root).isEmpty()) return rootResolved(m_directory, root);
    if (WorkspaceBackend* b = WorkspaceBackend::current(); b && b->isRemote() && !b->isConnected()) {
        emit operationFinished(title, false, b->disconnectedMessage(title.toLower()), root);
        return;
    }
    setOperation(root, name);
    beginMutation(root);
    inBackground(this, std::move(work), [this, title, root, onSuccess](const git::Result<QString>& r) {
        endMutation(root);
        setOperation(root, {});
        if (r.ok() && onSuccess) onSuccess();
        emit operationFinished(title, r.ok(), displayOutput(r.ok() ? *r : r.error.message()), root);
        if (root == m_root) requestRefresh();
    });
}

void GitPanelModel::commit(const QString& message) {
    // The service refuses a message that is empty after trimming.
    const QString trimmed = message.trimmed();
    const git::Service service = m_service;
    const QString root = m_root;
    runUserOperation("commit", tr("Commit"), [service, root, trimmed] { return service.commit(root, trimmed); },
                     [this, root] { emit committed(root); });
}

void GitPanelModel::pull() {
    const git::Service service = m_service;
    const QString root = m_root;
    runUserOperation("pull", tr("Pull"), [service, root] { return service.pull(root); });
}

void GitPanelModel::push() {
    const git::Service service = m_service;
    const QString root = m_root;
    runUserOperation("push", tr("Push"), [service, root] { return service.push(root); });
}

void GitPanelModel::fetch() {
    const git::Service service = m_service;
    const QString root = m_root;
    runUserOperation("fetch", tr("Fetch"), [service, root] { return service.fetch(root); });
}
