#pragma once

#include "changes.h"
#include "gitdiff.h"
#include "gitwatch.h"

#include <QAbstractListModel>
#include <QHash>
#include <QPointer>
#include <QStringList>
#include <functional>
#include <optional>

class TurnCoordinator;

// One changes pane's content, ported from the Mac app's
// UncommittedChangesViewController: the sections of one source and scope,
// loaded on a worker thread and refreshed by the repository watcher, laid out
// as one flat list of display rows so the view stays virtual however long a
// diff is. Collapsing a file drops its rows; a file's rows stop at
// gitdiff::kMaxRenderedDiffLines with a "Show N more lines" row.
//
// Row kinds (the `kind` role):
//   "listTotal"  "7 files, +120 -34", above the file list (two or more files)
//   "listFile"   one file in that list
//   "file"       a file's header: status, path, counts, Viewed, collapse
//   "line"       one diff row; `rowKind` is hunk, separator, context, added, removed
//   "more"       "Show N more lines"
//   "empty"      a file with nothing to draw ("No changes", "Binary file")
//   "gap"        the space after a file
class ChangesModel : public QAbstractListModel {
    Q_OBJECT
    Q_PROPERTY(QString repositoryRoot READ repositoryRoot WRITE setRepositoryRoot NOTIFY configChanged)
    // "uncommitted" or "branch": what the pane was opened on.
    Q_PROPERTY(QString sourceKind READ sourceKind WRITE setSourceKind NOTIFY configChanged)
    Q_PROPERTY(QString defaultBranch READ defaultBranch WRITE setDefaultBranch NOTIFY configChanged)
    // The agent pane whose turns This turn / This session follow.
    Q_PROPERTY(QString followedPane READ followedPane WRITE setFollowedPane NOTIFY configChanged)
    // The panes of the changes pane's own tab, the fallback for that choice.
    Q_PROPERTY(QStringList tabPanes READ tabPanes WRITE setTabPanes NOTIFY configChanged)
    // 0 Uncommitted, 1 This turn, 2 This session.
    Q_PROPERTY(int scope READ scope WRITE setScope NOTIFY configChanged)
    // On screen; hidden, a watcher tick only marks the content stale.
    Q_PROPERTY(bool active READ active WRITE setActive NOTIFY activeChanged)

    Q_PROPERTY(bool offersScopes READ offersScopes NOTIFY configChanged)
    Q_PROPERTY(QStringList scopeTitles READ scopeTitles CONSTANT)
    Q_PROPERTY(QString title READ title NOTIFY configChanged)
    Q_PROPERTY(int fileCount READ fileCount NOTIFY contentChanged)
    // What the pane says when it has no files: loading, no changes, no turn.
    Q_PROPERTY(QString message READ message NOTIFY contentChanged)
    Q_PROPERTY(QString error READ error NOTIFY contentChanged)
    Q_PROPERTY(bool loading READ loading NOTIFY contentChanged)
    Q_PROPERTY(bool allCollapsed READ allCollapsed NOTIFY contentChanged)
    Q_PROPERTY(bool allowsStaging READ allowsStaging NOTIFY configChanged)

    Q_PROPERTY(bool showsRewind READ showsRewind NOTIFY rewindChanged)
    Q_PROPERTY(bool showsUndoRewind READ showsUndoRewind NOTIFY rewindChanged)
    Q_PROPERTY(bool rewindEnabled READ rewindEnabled NOTIFY rewindChanged)
    Q_PROPERTY(bool undoRewindEnabled READ undoRewindEnabled NOTIFY rewindChanged)
    Q_PROPERTY(QString rewindToolTip READ rewindToolTip NOTIFY rewindChanged)
    Q_PROPERTY(QString undoRewindToolTip READ undoRewindToolTip NOTIFY rewindChanged)
    // A short note under the bar ("Rewound. The agent could not be told.").
    Q_PROPERTY(QString note READ note NOTIFY noteChanged)

public:
    enum Role {
        KindRole = Qt::UserRole + 1,
        PathRole,
        SectionRole,
        RowKindRole,
        NumberRole,
        OldNumberRole,
        TextRole,
        ConflictRole,
        EmphasisStartRole,
        EmphasisLengthRole,
        StatusRole,
        StatusNameRole,
        OriginalPathRole,
        AddedRole,
        RemovedRole,
        CollapsedRole,
        ViewedRole,
        FullyStagedRole,
        ConflictedRole,
        RemainingRole,
    };

    explicit ChangesModel(QObject* parent = nullptr);
    ~ChangesModel() override;

    // What a pane needs from the rest of the app, set once by main().
    struct Environment {
        TurnCoordinator* turns = nullptr;  // snapshots, the snapshot queue, agent states
        std::function<bool(const QString& paneId)> paneExists;
        // Sends a prompt to an agent pane; false when it could not.
        std::function<bool(const QString& paneId, const QString& text)> sendToAgent;
    };
    static void setEnvironment(const Environment& environment);
    // An agent changed state somewhere: Rewind's availability may change.
    static void agentStatesChanged();

    int rowCount(const QModelIndex& parent = {}) const override;
    QVariant data(const QModelIndex& index, int role) const override;
    QHash<int, QByteArray> roleNames() const override;

    QString repositoryRoot() const { return m_root; }
    void setRepositoryRoot(const QString& root);
    QString sourceKind() const { return m_created.kind == changes::Source::Branch ? "branch" : "uncommitted"; }
    void setSourceKind(const QString& kind);
    QString defaultBranch() const { return m_created.defaultBranch; }
    void setDefaultBranch(const QString& branch);
    QString followedPane() const { return m_followedPane; }
    void setFollowedPane(const QString& paneId);
    QStringList tabPanes() const { return m_tabPanes; }
    void setTabPanes(const QStringList& panes);
    int scope() const { return int(m_scope); }
    void setScope(int scope);
    bool active() const { return m_active; }
    void setActive(bool active);

    bool offersScopes() const { return m_created.offersScopes(); }
    QStringList scopeTitles() const;
    QString title() const;
    int fileCount() const { return m_sections.size(); }
    QString message() const;
    QString error() const { return m_error; }
    bool loading() const { return m_inFlight; }
    bool allCollapsed() const;
    bool allowsStaging() const { return shownSource().allowsStaging(); }

    bool showsRewind() const;
    bool showsUndoRewind() const { return offersScopes() && m_hasRewindUndo; }
    bool rewindEnabled() const;
    bool undoRewindEnabled() const;
    QString rewindToolTip() const;
    QString undoRewindToolTip() const;
    QString note() const { return m_note; }

    Q_INVOKABLE void refresh();
    // Switches to This turn following `paneId`, scrolled to `path` when given.
    Q_INVOKABLE void showTurn(const QString& paneId, const QString& path = {});
    // Expands `path` and scrolls to it, now or when the next load lands.
    Q_INVOKABLE void focusFile(const QString& path);

    Q_INVOKABLE void toggleCollapsed(const QString& path);
    Q_INVOKABLE void setViewed(const QString& path, bool viewed);
    Q_INVOKABLE void showFullDiff(const QString& path);
    // Collapse All, or Expand All when everything already is.
    Q_INVOKABLE void toggleAllCollapsed();
    // `s`: stage, unstage, or nothing (see changes::stageAction).
    Q_INVOKABLE void stageToggle(const QString& path);
    Q_INVOKABLE bool isViewed(const QString& path) const { return m_states.state(path).isViewed; }
    Q_INVOKABLE QString absolutePath(const QString& path) const;

    // Rewind: the confirmation's {title, message}, then the rewind itself.
    Q_INVOKABLE QVariantMap rewindConfirmation() const;
    Q_INVOKABLE void rewind(bool notifyAgent);
    Q_INVOKABLE void undoRewind();
    Q_INVOKABLE void clearNote();

    // Keyboard review over the display rows: -1 when there is nowhere to go.
    Q_INVOKABLE int fileRow(const QString& path) const;
    Q_INVOKABLE QString pathAt(int row) const;
    Q_INVOKABLE int nextFileRow(int fromRow, bool forward) const;
    Q_INVOKABLE int nextBlockRow(int fromRow, bool forward) const;
    // The header row of the first file after `path` not marked Viewed.
    Q_INVOKABLE int nextUnviewedRow(const QString& path) const;

signals:
    void configChanged();
    void activeChanged();
    void contentChanged();
    void rewindChanged();
    void noteChanged();
    // Scroll so `row` is at the top (a focused file after a load).
    void scrollRequested(int row);
    void failed(const QString& title, const QString& message);

private:
    struct Item {
        enum Kind { ListTotal, ListFile, File, Line, More, Empty, Gap };
        Kind kind;
        int section = -1;
        int row = -1;  // index into that section's rows for a Line
    };
    struct Loaded {
        git::Result<changes::Load> load;
        QHash<QString, gitdiff::Rows> rows;
    };

    changes::Source shownSource() const { return changes::shownSource(m_created, m_scope); }
    void configure();
    void requestLoad();
    void applyLoad(const Loaded& loaded);
    void rebuildItems();
    void rowsFor(const changes::Section& section);
    void applyFocus();
    std::optional<turns::AgentState> agentState(const QString& paneId) const;
    void setNote(const QString& note);

    changes::Source m_created = changes::Source::uncommitted();
    changes::Scope m_scope = changes::Scope::Uncommitted;
    QString m_root;
    QString m_followedPane;
    QStringList m_tabPanes;
    bool m_active = false;
    bool m_stale = false;
    QString m_focusPath;
    bool m_scrollToTop = false;  // a new scope starts at the top

    QList<changes::Section> m_sections;
    QHash<QString, gitdiff::Rows> m_rows;
    changes::SectionStates m_states;
    bool m_loadedOnce = false;
    bool m_noSnapshot = false;
    std::optional<turns::Snapshot> m_snapshot;
    bool m_hasRewindUndo = false;
    QString m_error;

    QList<Item> m_items;

    int m_generation = 0;
    bool m_inFlight = false;
    bool m_againWhenDone = false;

    bool m_rewinding = false;
    std::optional<changes::rewind::Record> m_lastRewind;
    QString m_note;

    gitwatch::RepositoryWatcher m_watcher;
};
