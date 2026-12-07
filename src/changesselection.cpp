#include "changesselection.h"
#include "gitpanelmodel.h"
#include "worktrees.h"

ChangesSelection::ChangesSelection(GitPanelModel* git, WorktreeModel* worktrees, QObject* parent)
    : QObject(parent), m_git(git), m_worktrees(worktrees) {
    // The worktree shown was removed: its main checkout is what's left of it,
    // even for a pane still sitting in the deleted folder.
    connect(worktrees, &WorktreeModel::removed, this, [this](const QString& path, const QString& primary) {
        if (m_git && (m_picked == path || m_git->repositoryRoot() == path)) select(primary);
    });
    // Removed outside Cortland: back to the focused pane's.
    connect(worktrees, &WorktreeModel::changed, this, [this] {
        if (m_picked.isEmpty() || !m_git || m_worktrees->worktrees().isEmpty()) return;
        for (const QVariant& v : m_worktrees->worktrees())
            if (v.toMap().value("path").toString() == m_picked) return;
        setPicked({});
        m_git->setDirectory(m_directory);
    });
}

// The listed worktree `directory` is in: the deepest, since one may be kept
// inside another's folder. Empty when none.
QString ChangesSelection::worktreeOf(const QString& directory) const {
    QString best;
    if (!m_worktrees) return best;
    for (const QVariant& v : m_worktrees->worktrees()) {
        const QString path = v.toMap().value("path").toString();
        if ((directory == path || directory.startsWith(path + '/')) && path.size() > best.size()) best = path;
    }
    return best;
}

void ChangesSelection::setPicked(const QString& root) {
    if (root == m_picked) return;
    m_picked = root;
    emit pickedChanged();
}

void ChangesSelection::follow(const QString& paneId, const QString& directory) {
    if (directory.isEmpty() || !m_git) return;
    const bool samePane = paneId == m_pane;
    if (samePane && directory == m_directory) return;
    const QString was = worktreeOf(m_directory);
    m_pane = paneId;
    m_directory = directory;
    if (picked() && samePane && !was.isEmpty() && worktreeOf(directory) == was) return;
    setPicked({});
    m_git->setDirectory(directory);
}

void ChangesSelection::promptReturned(const QString& paneId, const QString& directory) {
    follow(paneId, directory);
    if (m_git) m_git->onPromptReturned(picked() ? m_picked : directory);
}

void ChangesSelection::select(const QString& root) {
    if (root.isEmpty() || !m_git) return;
    setPicked(root);
    m_git->showRepository(root);
}
