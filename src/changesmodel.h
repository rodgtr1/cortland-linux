#pragma once

#include "changes.h"
#include "gitdiff.h"
#include "gitwatch.h"
#include "reviewcomments.h"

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
//   "image"      an image file's working-tree picture, in place of its diff
//   "conflict"   above a conflict's opening marker: "Conflict i/n" and the
//                Use current / incoming / both buttons
//   "resolved"   a conflicted file with no markers left: "Stage (mark resolved)"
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
    Q_PROPERTY(bool gone READ gone NOTIFY contentChanged)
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
    // Review comments waiting to be sent.
    Q_PROPERTY(int commentCount READ commentCount NOTIFY commentsChanged)
    Q_PROPERTY(QString commentCountText READ commentCountText NOTIFY commentsChanged)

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
        // Line rows: the comments that start here, [{id, text}], for the icon.
        CommentsRole,
        // Line rows: inside a comment's lines.
        CommentedRole,
        // Conflict rows: which conflict of how many, and the sides' labels.
        ConflictIndexRole,
        ConflictTotalRole,
        CurrentLabelRole,
        IncomingLabelRole,
        // File and list rows: whether +N -M shows (not for a conflicted file
        // or one shown as a picture, as on the Mac).
        CountsShownRole,
        // Image rows: the file's URL (with its stamp, so a changed picture
        // reloads) and its size in pixels; `text` is the caption.
        ImageUrlRole,
        ImageWidthRole,
        ImageHeightRole,
        // Line rows: the line a Show change from a risk warning asked for
        // (focusFile with a line), highlighted until the next focus.
        TargetRole,
    };

    explicit ChangesModel(QObject* parent = nullptr);
    ~ChangesModel() override;

    // What a pane needs from the rest of the app, set once by main().
    struct Environment {
        TurnCoordinator* turns = nullptr;  // snapshots, the snapshot queue, agent states
        std::function<bool(const QString& paneId)> paneExists;
        // Sends a prompt to an agent pane; false when it could not.
        std::function<bool(const QString& paneId, const QString& text)> sendToAgent;
        // Panes that may take review comments (reviewcomments::AgentPane).
        std::function<QList<reviewcomments::AgentPane>()> agentPanes;
        std::function<void(const QString& text)> copyToClipboard;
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
    // Its folder was removed (a queue item's worktree, after Accept): the
    // binding is dropped, and it says so instead of a git error.
    bool gone() const { return m_gone; }
    // Tests: runs on the load's thread just before git is asked, after the
    // folder was found (to remove it mid-load).
    static void setBeforeGitForTest(std::function<void(const QString& root)> hook);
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
    // Shows another worktree: the row clicked in the Changes panel. False, and
    // nothing changes, while review comments wait to be sent.
    Q_INVOKABLE bool retarget(const QString& root, const QString& followedPane);
    // Switches to This turn (or `scope`, when it's 1 or 2) following
    // `paneId`, focused as focusFile when `path` is given. One load, so the
    // focus lands on the scope asked for.
    Q_INVOKABLE void showTurn(const QString& paneId, const QString& path = {}, int line = -1, int scope = -1);
    // Expands `path` and scrolls to it, now or when the next load lands.
    // `line`, one-based in the file as it is now: reveals and highlights that
    // diff row (showing all of a capped diff to reach it). 0 is a warning
    // about the whole file, -1 none. A risk warning's file or line that the
    // diff doesn't show (stale, gone, or unchanged code) says so in the note
    // instead of pointing at other code.
    Q_INVOKABLE void focusFile(const QString& path, int line = -1);
    // The row focusFile highlights: {path, line}, or {} for none.
    QString targetPath() const { return m_targetPath; }
    int targetLine() const { return m_targetLine; }

    Q_INVOKABLE void toggleCollapsed(const QString& path);
    Q_INVOKABLE void setViewed(const QString& path, bool viewed);
    Q_INVOKABLE void showFullDiff(const QString& path);
    // Collapse All, or Expand All when everything already is.
    Q_INVOKABLE void toggleAllCollapsed();
    // `s`: stage, unstage, or nothing (see changes::stageAction).
    Q_INVOKABLE void stageToggle(const QString& path);
    // Rewrites conflict `index` of `path` with one side (0 current,
    // 1 incoming, 2 both), then refreshes.
    Q_INVOKABLE void resolveConflict(const QString& path, int index, int choice);
    // `git add` on a conflicted file whose markers are gone.
    Q_INVOKABLE void stageResolved(const QString& path);
    Q_INVOKABLE bool isViewed(const QString& path) const { return m_states.state(path).isViewed; }
    // A file with merge conflicts can't be marked Viewed, as on the Mac:
    // Viewed collapses it, which would hide its resolve buttons.
    Q_INVOKABLE bool isConflicted(const QString& path) const;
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
    // The change block holding display row `row` (or starting after it, when
    // `row` is a file header): {from, to} display rows, or {} for none.
    Q_INVOKABLE QVariantMap blockAt(int row) const;
    // The code of display rows from..to (either order), one line each,
    // leaving out hunk headers and separators: what Copy copies from a
    // selection of lines.
    Q_INVOKABLE QString linesText(int from, int to) const;

    // Review comments. A comment covers display rows `from..to` of one file,
    // trimmed to its diff lines; prepareComment says whether that works and
    // what it quotes ({path, quote}), or {} when it does not.
    Q_INVOKABLE QVariantMap prepareComment(int from, int to) const;
    Q_INVOKABLE void addComment(int from, int to, const QString& text);
    Q_INVOKABLE void updateComment(const QString& id, const QString& text);
    Q_INVOKABLE void deleteComment(const QString& id);
    Q_INVOKABLE void discardComments();
    int commentCount() const { return m_comments.size(); }
    QString commentCountText() const { return reviewcomments::countText(m_comments.size()); }
    // Who the comments would go to now: {kind: "copy"|"send"|"choose",
    // label (the button's), agents: [{id, label}]}.
    Q_INVOKABLE QVariantMap sendMode() const;
    // Sends to `agentId`, or copies when it is empty; the comments clear on success.
    Q_INVOKABLE bool deliverComments(const QString& agentId);
    // The prompt the comments make (tests and Copy).
    QString commentMessage() const;

signals:
    void configChanged();
    void activeChanged();
    void contentChanged();
    void rewindChanged();
    void noteChanged();
    // Scroll so `row` is at the top (a focused file after a load).
    void scrollRequested(int row);
    // Bring `row`, a focused line, into the middle of the view.
    void lineRequested(int row);
    void failed(const QString& title, const QString& message);
    void commentsChanged();

private:
    struct Item {
        enum Kind { ListTotal, ListFile, File, Line, More, Empty, Gap, Conflict, Resolved, Image };
        Kind kind;
        int section = -1;
        int row = -1;  // index into that section's rows for a Line or Conflict
        int conflict = -1;  // a Conflict's index
        int total = 0;      // a Conflict's count in its file
    };
    struct Loaded {
        git::Result<changes::Load> load;
        QHash<QString, gitdiff::Rows> rows;
        QHash<QString, changes::ImagePreview> images;
        bool gone = false;  // the folder is gone (a worktree Accept removed)
    };

    changes::Source shownSource() const { return changes::shownSource(m_created, m_scope); }
    void configure();
    void requestLoad();
    void applyLoad(const Loaded& loaded);
    void rebuildItems();
    void rowsFor(const changes::Section& section);
    void applyFocus();
    // The (section, diff row) of a display row; section -1 for none.
    std::pair<int, int> lineAt(int row) const;
    void reanchorComments();
    std::optional<turns::AgentState> agentState(const QString& paneId) const;
    // The panes in this pane's tab whose agents are working: This turn
    // follows their live turn (see turns::turnSnapshot).
    QSet<QString> workingTabPanes() const;
    void setNote(const QString& note);

    changes::Source m_created = changes::Source::uncommitted();
    changes::Scope m_scope = changes::Scope::Uncommitted;
    QString m_root;
    QString m_followedPane;
    QStringList m_tabPanes;
    QSet<QString> m_workingPanes;  // workingTabPanes() as the last load read it
    bool m_active = false;
    bool m_stale = false;
    QString m_focusPath;
    int m_focusLine = -1;
    QString m_targetPath;
    int m_targetLine = 0;
    bool m_scrollToTop = false;  // a new scope starts at the top

    QList<changes::Section> m_sections;
    QHash<QString, gitdiff::Rows> m_rows;
    QHash<QString, changes::ImagePreview> m_images;  // sections shown as pictures
    changes::SectionStates m_states;
    bool m_loadedOnce = false;
    bool m_noSnapshot = false;
    bool m_gone = false;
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
    QList<reviewcomments::Comment> m_comments;
    int m_nextCommentId = 1;

    gitwatch::RepositoryWatcher m_watcher;
    void connectToBackend();
    QMetaObject::Connection m_backendReconnectConn;
    QMetaObject::Connection m_backendGitMissingConn;
};
