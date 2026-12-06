#pragma once

#include "gitdiff.h"
#include "gitservice.h"
#include "turnsnapshots.h"

#include <QDateTime>
#include <QHash>
#include <QList>
#include <QSet>
#include <QString>
#include <optional>

// The changes pane's decisions, without the view: what a pane shows (its
// source and scope), loading one scope's sections, the Rewind wording and
// availability, which sections start collapsed or truncated, and how a
// refresh maps onto what is on screen. Ported from the value types in the
// Mac app's UncommittedChangesViewController.
namespace changes {

// Which changes a pane shows, fixed when the pane is created.
struct Source {
    enum Kind {
        Uncommitted,  // staged, unstaged, and untracked changes
        Branch,       // committed on this branch since it left defaultBranch
        ThisTurn,     // the working tree against the turn snapshot
        ThisSession,  // the working tree against the session's first snapshot
    };
    Kind kind = Uncommitted;
    QString defaultBranch;  // Branch only: labels the tab and the review message

    static Source uncommitted() { return {Uncommitted, {}}; }
    static Source branch(const QString& defaultBranch) { return {Branch, defaultBranch}; }

    QString tabTitle() const;     // "Uncommitted Changes", "Changes vs main", ...
    QString loadSubject() const;  // names the changes in a failed load's message
    QString commentIntro() const; // the first line of the review prompt
    bool allowsStaging() const { return kind == Uncommitted; }
    // Only a pane opened on uncommitted changes offers the scope control.
    bool offersScopes() const { return kind == Uncommitted; }
    bool operator==(const Source&) const = default;
};

// The scope control of a pane opened on uncommitted changes; starts at Uncommitted.
enum class Scope { Uncommitted, ThisTurn, ThisSession };
QList<Scope> allScopes();
QString title(Scope scope);  // "Uncommitted", "This turn", "This session"
Source source(Scope scope);
// The snapshot a scope compares with (see turns::turnSnapshot); nullopt for
// Uncommitted or when there is none.
std::optional<turns::Snapshot> snapshot(Scope scope, const QList<turns::Snapshot>& snapshots,
                                        const QString& followedPane = {}, const QSet<QString>& tabPanes = {},
                                        const QSet<QString>& workingPanes = {});
// What a pane created on `created` shows with `scope` picked.
Source shownSource(const Source& created, Scope scope);

// One file's section. Equality decides whether a refresh can keep the
// section already on screen.
struct Section {
    QString path;  // repository-relative
    QString originalPath;  // a rename's source; empty otherwise
    QString diff;  // the file's patch; "No changes" when git had none
    bool isConflicted = false;
    git::FileStatus status = git::FileStatus::Modified;
    bool isFullyStaged = false;  // staged with nothing unstaged left: `s` unstages
    // Modification time and size of files whose view is built from the file
    // itself (conflict blocks, image previews), where the patch text stays
    // the same while the bytes change. Invalid / -1 otherwise.
    QDateTime fileModified;
    qint64 fileSize = -1;

    gitdiff::Counts counts() const { return gitdiff::changeCounts(diff); }
    QString absolutePath(const QString& repositoryRoot) const { return repositoryRoot + '/' + path; }
    bool hasFileStamp() const { return fileSize >= 0 || fileModified.isValid(); }
    bool operator==(const Section&) const = default;
};

// Extensions the Mac pane previews as images instead of a text diff.
const QSet<QString>& previewableImageExtensions();

// The working-tree picture a section shows in place of its diff, as the Mac's
// makeImagePreview: git calls an image binary, so the pane shows the image
// itself. Only for a previewable extension whose file is there and decodes
// (a deleted image, or an SVG that won't render, keeps its text or "Binary
// file" row). Reads the file's header only, but still blocks on the disk:
// call it on the load's worker thread.
struct ImagePreview {
    int width = 0;   // pixels
    int height = 0;
    qint64 bytes = 0;
    QString format;  // "PNG", "SVG", ...
    bool operator==(const ImagePreview&) const = default;
};
std::optional<ImagePreview> imagePreview(const Section& section, const QString& repositoryRoot);
// The line under the picture: "PNG · 640×480 · 12.3 kB".
QString imageCaption(const ImagePreview& preview);

struct Load {
    QList<Section> sections;  // path order
    // A snapshot scope found no snapshot in this checkout: show "No agent
    // turn recorded in this repository yet." instead of an empty list.
    bool noSnapshot = false;
    // The snapshot a snapshot scope compared with (the Rewind target).
    std::optional<turns::Snapshot> snapshot;
    // An undo ref exists (only asked for a pane that offers scopes).
    bool hasRewindUndo = false;
};

// Everything one load of a changes pane needs, blocking on git: run it on a
// worker thread. `created` is the source the pane was opened with;
// `followedPane`, `tabPanes` and `workingPanes` (the tab's panes whose agents
// are working) pick the snapshot (see turns::turnSnapshot).
git::Result<Load> load(const QString& root, const Source& created, Scope scope, const QString& followedPane,
                       const QSet<QString>& tabPanes, const QSet<QString>& workingPanes,
                       const turns::SnapshotService& snapshots,
                       const git::Service& service = git::Service());
git::Result<QList<Section>> uncommittedSections(const QString& root, const git::Service& service = git::Service());
// The branch's committed files against the default branch; none when it
// cannot be resolved.
git::Result<QList<Section>> branchSections(const QString& root, const git::Service& service = git::Service());
QList<Section> snapshotSections(const QString& root, const QList<turns::Change>& changes);

// MARK: - Rewind

namespace rewind {

struct Counts {
    int restored = 0;  // modified or deleted since: put back
    int deleted = 0;   // created since: deleted
    bool operator==(const Counts&) const = default;
};
Counts counts(const QList<git::FileStatus>& statuses);
Counts counts(const QList<Section>& sections);
// Rewind shows only in a snapshot scope that has a snapshot and a changed file.
bool showsRewind(Scope scope, bool hasSnapshot, int changedFileCount);
QString confirmationTitle(Scope scope);
QString confirmationMessage(const Counts& counts, Scope scope);

// What the agent in the snapshot's pane is told after a rewind (when Notify
// the agent is on). An empty list is left out, heading and all.
QString agentPrompt(Scope scope, const QStringList& restored, const QStringList& deleted);
// Paths listed per section of that prompt before "and N more".
constexpr int kPromptPathLimit = 20;
// What the same agent is told after Undo Rewind.
QString undoAgentPrompt();

// A rewind this pane ran: whose snapshot, and whether that agent was told.
struct Record {
    QString paneId;
    bool updatedAgent = false;
};
// The pane an Undo Rewind tells: the one the rewind told, if it told one.
QString undoPromptPane(const std::optional<Record>& rewind);

enum class Action { Rewind, Undo };
struct Availability {
    bool isEnabled = true;
    QString toolTip;
    bool operator==(const Availability&) const = default;
};
// Rewind and Undo Rewind wait while the target pane's agent is working or
// waiting for input (nullopt: the pane is gone).
Availability availability(Action action, std::optional<turns::AgentState> agentState);

} // namespace rewind

// MARK: - Section states

// Which sections are collapsed, marked Viewed, or fully shown, keyed by path.
class SectionStates {
public:
    struct State {
        bool isCollapsed = false;
        bool isViewed = false;
        bool operator==(const State&) const = default;
    };

    State state(const QString& path) const { return m_states.value(path); }
    bool isFullyShown(const QString& path) const { return m_fullyShown.contains(path); }
    void showFullDiff(const QString& path) { m_fullyShown.insert(path); }
    // Brings the states in line with a new result: a new path gets its
    // default (lockfiles and diffs over 500 changed lines start collapsed),
    // a path that left is forgotten, and a Viewed file whose content changed
    // loses the mark and opens.
    void update(const QList<Section>& sections, const QSet<QString>& contentChanged);
    void toggleCollapsed(const QString& path);
    // Marking a file Viewed collapses it; clearing the mark opens it.
    void setViewed(bool viewed, const QString& path);
    void expand(const QString& path);
    void collapse(const QString& path);

    // Paths whose content differs between two results. A stage or unstage
    // changes only the status letter, which is not new content.
    static QSet<QString> contentChangedPaths(const QList<Section>& displayed, const QList<Section>& incoming);

private:
    QHash<QString, State> m_states;
    QSet<QString> m_fullyShown;
};

// How a refresh turns the displayed sections into the new ones; both lists
// are in path order, so kept sections never change relative order.
struct ReconcilePlan {
    enum StepKind { Keep, Rebuild, Insert };
    struct Step {
        StepKind kind;
        QString path;
        bool operator==(const Step&) const = default;
    };
    QList<Step> steps;    // one per incoming section, in display order
    QStringList removed;  // displayed paths absent from the new result
    bool isNoOp() const;
    static ReconcilePlan make(const QList<Section>& displayed, const QList<Section>& incoming);
};

// The file list above the sections (shown for two or more files).
struct FileListRow {
    QString path;
    git::FileStatus status = git::FileStatus::Modified;
    std::optional<gitdiff::Counts> counts;  // none for a conflicted file or an image preview
};
std::optional<gitdiff::Counts> listCounts(const Section& section, bool showsImagePreview);
// "7 files, +120 -34"; nullopt for fewer than two rows.
std::optional<QString> fileListTotal(const QList<FileListRow>& rows);

// `s` in the review keys: unstage a fully staged file, stage anything else,
// leave a conflict alone; nothing outside the uncommitted source.
enum class StageAction { None, Stage, Unstage };
StageAction stageAction(const Section& section, const Source& source);

// `[changes] show_on_agent_done`: how the pane appears when a turn finishes.
enum class ShowOnAgentDone { Split, Tab, Off };
ShowOnAgentDone showOnAgentDone(const QString& configValue);  // unknown reads as Split
enum class Placement { Reuse, Split, Tab, None };
Placement placement(ShowOnAgentDone setting, bool hasOpenPane, int panesInAgentTab, int maxPanesPerTab = 16);

} // namespace changes
