#pragma once

#include <QObject>
#include <QPointer>
#include <QString>

class GitPanelModel;
class WorktreeModel;

// Which worktree the Changes panel shows: the focused pane's, until a row of
// its list is clicked. That choice lasts until another pane gets the focus, or
// the focused pane moves to another worktree; its prompts and `cd`s inside
// the worktree it was in don't end it.
//
// The panel's git model is the one answer to which worktree that is (its
// repositoryRoot): the highlighted row, the files and everything the panel
// does come from it, so they can't disagree.
class ChangesSelection : public QObject {
    Q_OBJECT
    // A row was clicked, rather than following the focused pane.
    Q_PROPERTY(bool picked READ picked NOTIFY pickedChanged)

public:
    ChangesSelection(GitPanelModel* git, WorktreeModel* worktrees, QObject* parent = nullptr);

    bool picked() const { return !m_picked.isEmpty(); }

    // The focused pane and its working directory.
    Q_INVOKABLE void follow(const QString& paneId, const QString& directory);
    // The focused pane is back at its prompt: `git init`, `git switch` or `cd`
    // may have changed what it's in.
    Q_INVOKABLE void promptReturned(const QString& paneId, const QString& directory);
    // A row: `root` is its path in the list.
    Q_INVOKABLE void select(const QString& root);

signals:
    void pickedChanged();

private:
    QString worktreeOf(const QString& directory) const;
    void setPicked(const QString& root);

    QPointer<GitPanelModel> m_git;
    QPointer<WorktreeModel> m_worktrees;
    QString m_pane;
    QString m_directory;  // the focused pane's
    QString m_picked;     // the clicked row's path, empty while following
};
