#pragma once

#include "gitservice.h"
#include "gitwatch.h"
#include "worktrees.h"

#include <QHash>
#include <QObject>
#include <QString>
#include <QTimer>
#include <QVariantList>

#include <functional>

// The model behind the Changes panel's files and commit box, ported from the
// Mac app's GitStatusModel: the selected worktree (ChangesSelection), refreshed on a worker thread when the
// repository watcher fires (and every 30 seconds as a fallback), and the
// panel's stage, unstage, discard, commit, pull, push, and fetch.
//
// Refreshes never pile up: one runs at a time and requests that arrive
// meanwhile fold into a single trailing refresh. While the panel is hidden a
// watcher tick only marks the model stale, and showing the panel refreshes
// once. The panel's own git writes refresh explicitly when they finish, so the
// watcher events they cause are ignored until a short settle time after.
//
// The selected worktree can change while an operation runs or a dialog is
// open. Every operation therefore keeps the root it was started for: it runs
// there, its `operation` shows only there, and its signals carry that root.
class GitPanelModel : public QObject {
    Q_OBJECT
    // Empty when the focused pane is not in a repository.
    Q_PROPERTY(QString repositoryRoot READ repositoryRoot NOTIFY changed)
    Q_PROPERTY(QString branch READ branch NOTIFY changed)
    // "origin/main", or empty when the branch has no upstream.
    Q_PROPERTY(QString upstream READ upstream NOTIFY changed)
    Q_PROPERTY(int ahead READ ahead NOTIFY changed)
    Q_PROPERTY(int behind READ behind NOTIFY changed)
    // [{path, fileName, directory, status, statusName, staged, conflicted,
    //   untracked, isDirectory, originalPath}], in full-path order. `status`
    // is the one porcelain letter the row shows (U for a conflict).
    Q_PROPERTY(QVariantList files READ files NOTIFY changed)
    // The default branch the "Changes vs" section compares with; empty hides it.
    Q_PROPERTY(QString branchDiffBase READ branchDiffBase NOTIFY changed)
    // [{path, fileName, directory, status, statusName}]
    Q_PROPERTY(QVariantList branchDiffFiles READ branchDiffFiles NOTIFY changed)
    Q_PROPERTY(int stagedCount READ stagedCount NOTIFY changed)
    Q_PROPERTY(bool clean READ clean NOTIFY changed)
    Q_PROPERTY(bool loading READ loading NOTIFY loadingChanged)
    // The long-running operation in progress ("commit", "pull", "push",
    // "fetch") in the shown repository, or empty.
    Q_PROPERTY(QString operation READ operation NOTIFY operationChanged)
    // A failed refresh, as a sentence; the last good file list stays shown.
    Q_PROPERTY(QString error READ error NOTIFY changed)
    // Why some files may show as changed when they aren't: the filters they
    // use are off where a sandboxed agent works. Empty when there are none.
    Q_PROPERTY(QString filterNote READ filterNote NOTIFY changed)
    // Which hooks Commit and Push skip here, and why, when there are any.
    Q_PROPERTY(QString hooksNote READ hooksNote NOTIFY changed)
    Q_PROPERTY(QString gitMissingMessage READ gitMissingMessage NOTIFY changed)
    // Why the repository the focused pane is in isn't shown (one nested in a
    // sandboxed pane's workspace), as a sentence; empty otherwise.
    Q_PROPERTY(QString refusal READ refusal NOTIFY changed)
    Q_PROPERTY(bool panelVisible READ panelVisible WRITE setPanelVisible NOTIFY panelVisibleChanged)

public:
    explicit GitPanelModel(QObject* parent = nullptr, git::Service service = git::Service());

    QString repositoryRoot() const { return m_root; }
    QString branch() const { return m_state.branch; }
    QString upstream() const { return m_state.upstream ? m_state.upstream->name : QString(); }
    int ahead() const { return m_state.upstream ? m_state.upstream->ahead : 0; }
    int behind() const { return m_state.upstream ? m_state.upstream->behind : 0; }
    QVariantList files() const;
    QString branchDiffBase() const { return m_state.branchDiffBase; }
    QVariantList branchDiffFiles() const;
    int stagedCount() const;
    bool clean() const { return m_state.files.isEmpty(); }
    bool loading() const { return m_loading; }
    QString operation() const { return m_operations.value(m_root); }
    QString error() const { return m_error; }
    QString filterNote() const;
    QString hooksNote() const;
    QString gitMissingMessage() const;
    QString refusal() const { return m_refusal; }

    // The workspaces sandboxed panes can write, asked each time a repository
    // is picked. A repository nested in one is never shown, and no git runs
    // in it (worktree::sandboxWorkspaceHolding).
    void setSandboxRoots(std::function<worktree::SandboxRoots()> roots) { m_sandboxRoots = std::move(roots); }
    bool panelVisible() const { return m_panelVisible; }
    void setPanelVisible(bool visible);
    bool isStale() const { return m_stale; }

    // Follows the repository containing `directory` (the focused pane's
    // working directory). Moving within the same repository does nothing.
    Q_INVOKABLE void setDirectory(const QString& directory);
    // Shows the checkout whose top folder is `root` (a worktree's path, as git
    // lists it) at once: nothing is left showing, or acting on, the last one
    // while a lookup runs.
    Q_INVOKABLE void showRepository(const QString& root);
    // Called when the focused pane returns to its shell prompt (OSC 133;A/D).
    // Re-checks remote git availability when missing, and re-resolves the
    // repository root without cache so `git init` or `cd` into a different
    // repo updates the panel without reconnecting.
    Q_INVOKABLE void onPromptReturned(const QString& directory = {});
    Q_INVOKABLE void refresh();

    // `root`: the checkout a menu or dialog was opened for, when that may no
    // longer be the one shown; empty for the one shown.
    Q_INVOKABLE void stage(const QString& path, const QString& root = {});
    Q_INVOKABLE void unstage(const QString& path, const QString& root = {});
    Q_INVOKABLE void stageAll();
    Q_INVOKABLE void unstageAll();
    Q_INVOKABLE void discard(const QString& path, const QString& root = {});
    // Trimmed; one that is then empty fails with the service's message.
    Q_INVOKABLE void commit(const QString& message);
    Q_INVOKABLE QString nothingStagedMessage() const { return git::Service::nothingStagedMessage(); }
    Q_INVOKABLE void pull();
    Q_INVOKABLE void push();
    Q_INVOKABLE void fetch();

    // git's output as a terminal would leave it: progress lines rewritten
    // with carriage returns keep only their last state.
    static QString displayOutput(const QString& output);

    // The absolute path of a row, for opening it.
    Q_INVOKABLE QString absolutePath(const QString& path) const;

    // How long a fallback poll waits, and how long watcher events stay
    // ignored after the panel's own git write.
    static constexpr int kFallbackRefreshMs = 30'000;
    static constexpr int kWatcherSettleMs = 600;

signals:
    void changed();
    void loadingChanged();
    void operationChanged();
    void panelVisibleChanged();
    // A user operation (or a failed stage, unstage, or discard) finished.
    // `title` is "Commit", "Pull", "Push", "Fetch", "Stage", "Unstage", or
    // "Discard"; `output` is git's output on success, its error otherwise.
    // `root` is the checkout it ran in, here and below.
    void operationFinished(const QString& title, bool success, const QString& output, const QString& root);
    // A commit succeeded, so the panel can clear its message box.
    void committed(const QString& root);

private:
    void resolveDirectory(const QString& directory, bool bypassCache);
    void rootResolved(const QString& directory, const QString& root);
    QString sandboxWorkspaceHolding(const QString& root) const;
    void watcherFired();
    void requestRefresh();
    void applyState(const git::Result<git::RepositoryState>& result);
    void beginMutation(const QString& root);
    void endMutation(const QString& root);
    void runMutation(const QString& root, const QString& title, std::function<git::VoidResult()> work,
                     std::function<void()> onSuccess = {});
    void runUserOperation(const QString& name, const QString& title,
                          std::function<git::Result<QString>()> work, std::function<void()> onSuccess = {});
    const git::StatusEntry* entry(const QString& path) const;
    void setLoading(bool loading);
    void setOperation(const QString& root, const QString& op);
    void connectToBackend();

    git::Service m_service;
    QString m_directory;
    QString m_root;
    QHash<QString, QString> m_rootCache;  // directory -> repository root ("" for none)
    int m_resolveGeneration = 0;

    git::RepositoryState m_state;
    QString m_error;
    QString m_refusal;
    std::function<worktree::SandboxRoots()> m_sandboxRoots;
    bool m_loading = false;
    QHash<QString, QString> m_operations;  // by root

    int m_generation = 0;
    bool m_inFlight = false;
    bool m_againWhenDone = false;
    bool m_panelVisible = false;
    bool m_stale = false;

    QHash<QString, int> m_pendingMutations;  // by root
    bool m_watcherSuppressed = false;
    QTimer m_unsuppress;
    QTimer m_fallback;
    gitwatch::RepositoryWatcher m_watcher;
    QMetaObject::Connection m_backendReconnectConn;
    QMetaObject::Connection m_backendGitMissingConn;
};
