#include "changes.h"
#include "workspacebackend.h"

#include <QFileInfo>
#include <QImageReader>
#include <QLocale>
#include <algorithm>

namespace changes {

QString Source::tabTitle() const {
    switch (kind) {
    case Uncommitted: return QStringLiteral("Uncommitted Changes");
    case Branch: return QStringLiteral("Changes vs %1").arg(defaultBranch);
    case ThisTurn: return QStringLiteral("Changes This Turn");
    case ThisSession: return QStringLiteral("Changes This Session");
    }
    return {};
}

QString Source::loadSubject() const {
    switch (kind) {
    case Uncommitted: return QStringLiteral("uncommitted changes");
    case Branch: return QStringLiteral("the changes on this branch");
    case ThisTurn: return QStringLiteral("the changes in this turn");
    case ThisSession: return QStringLiteral("the changes in this session");
    }
    return {};
}

QString Source::commentIntro() const {
    switch (kind) {
    case Uncommitted:
        return QStringLiteral("Review comments on the uncommitted changes in this repository. Please address each one.");
    case Branch:
        return QStringLiteral("Review comments on the changes committed on this branch (compared with %1). Please address each one.")
            .arg(defaultBranch);
    case ThisTurn:
        return QStringLiteral(
            "Review comments on the changes made in this repository since the latest agent turn started. Please address each one.");
    case ThisSession:
        return QStringLiteral(
            "Review comments on the changes made in this repository since the agent session started. Please address each one.");
    }
    return {};
}

QList<Scope> allScopes() { return {Scope::Uncommitted, Scope::ThisTurn, Scope::ThisSession}; }

QString title(Scope scope) {
    switch (scope) {
    case Scope::Uncommitted: return QStringLiteral("Uncommitted");
    case Scope::ThisTurn: return QStringLiteral("This turn");
    case Scope::ThisSession: return QStringLiteral("This session");
    }
    return {};
}

Source source(Scope scope) {
    switch (scope) {
    case Scope::Uncommitted: return {Source::Uncommitted, {}};
    case Scope::ThisTurn: return {Source::ThisTurn, {}};
    case Scope::ThisSession: return {Source::ThisSession, {}};
    }
    return {};
}

std::optional<turns::Snapshot> snapshot(Scope scope, const QList<turns::Snapshot>& snapshots, const QString& followedPane,
                                        const QSet<QString>& tabPanes, const QSet<QString>& workingPanes) {
    switch (scope) {
    case Scope::Uncommitted: return std::nullopt;
    case Scope::ThisTurn: return turns::turnSnapshot(snapshots, followedPane, tabPanes, workingPanes);
    case Scope::ThisSession: return turns::sessionSnapshot(snapshots, followedPane, tabPanes, workingPanes);
    }
    return std::nullopt;
}

Source shownSource(const Source& created, Scope scope) { return created.offersScopes() ? source(scope) : created; }

const QSet<QString>& previewableImageExtensions() {
    static const QSet<QString> extensions{"png",  "jpg", "jpeg", "gif", "heic", "heif", "webp",
                                          "tiff", "tif", "bmp",  "ico", "icns", "svg"};
    return extensions;
}

std::optional<ImagePreview> imagePreview(const Section& section, const QString& repositoryRoot) {
    if (WorkspaceBackend* b = WorkspaceBackend::current(); b && b->isRemote()) return std::nullopt;
    if (section.isConflicted) return std::nullopt;
    const QString suffix = QFileInfo(section.path).suffix().toLower();
    if (!previewableImageExtensions().contains(suffix)) return std::nullopt;
    const QFileInfo info(section.absolutePath(repositoryRoot));
    if (!info.isFile()) return std::nullopt;
    QImageReader reader(info.filePath());
    const QSize size = reader.size();
    if (!reader.canRead() || !size.isValid() || size.isEmpty()) return std::nullopt;
    return ImagePreview{size.width(), size.height(), info.size(), suffix.toUpper()};
}

QString imageCaption(const ImagePreview& preview) {
    return QStringLiteral("%1 \u00B7 %2\u00D7%3 \u00B7 %4")
        .arg(preview.format)
        .arg(preview.width)
        .arg(preview.height)
        .arg(QLocale().formattedDataSize(preview.bytes, 1, QLocale::DataSizeSIFormat));
}

namespace {

// Builds a section, stamping it with the file's time and size when the view
// is built from the file itself rather than the patch.
Section makeSection(const QString& root, const QString& path, const QString& diff, bool conflicted,
                    git::FileStatus status, bool fullyStaged = false, const QString& originalPath = {}) {
    Section s;
    s.path = path;
    s.originalPath = originalPath;
    s.diff = diff;
    s.isConflicted = conflicted;
    s.status = status;
    s.isFullyStaged = fullyStaged;
    if (conflicted || previewableImageExtensions().contains(QFileInfo(path).suffix().toLower())) {
        if (WorkspaceBackend* b = WorkspaceBackend::current(); b && b->isRemote()) {
            const workspace::StatResult st = b->stat(root, root + '/' + path, false);
            if (st.ok && st.exists) {
                s.fileModified = QDateTime::fromMSecsSinceEpoch(st.mtimeMs);
                s.fileSize = st.size;
            }
        } else {
            const QFileInfo info(root + '/' + path);
            if (info.exists()) {
                s.fileModified = info.lastModified();
                s.fileSize = info.size();
            }
        }
    }
    return s;
}

} // namespace

git::Result<QList<Section>> uncommittedSections(const QString& root, const git::Service& service) {
    using R = git::Result<QList<Section>>;
    const auto status = service.status(root);
    if (!status.ok()) return R::failure(status.error);
    // A stable order by path; the focused file is scrolled to, not moved up.
    const QList<git::StatusEntry> entries = git::sortedByPath(*status);
    const auto diffs = service.diffsByPath(entries, root);
    if (!diffs.ok()) return R::failure(diffs.error);
    QList<Section> out;
    for (const git::StatusEntry& e : entries)
        out << makeSection(root, e.path, diffs->value(e.path, QStringLiteral("No changes")), e.isConflicted(),
                           e.displayStatus(), e.isFullyStaged(), e.originalPath);
    return R::success(out);
}

git::Result<QList<Section>> branchSections(const QString& root, const git::Service& service) {
    using R = git::Result<QList<Section>>;
    const auto base = service.defaultBranch(root);
    if (!base.ok()) return R::failure(base.error);
    if (!base->has_value()) return R::success({});
    const auto entries = service.changedFilesAgainstDefaultBranch(root, **base);
    if (!entries.ok()) return R::failure(entries.error);
    const auto diffs = service.diffsAgainstDefaultBranchByPath(root, **base);
    if (!diffs.ok()) return R::failure(diffs.error);
    QList<Section> out;
    for (const git::BranchDiffEntry& e : *entries)
        out << makeSection(root, e.path, diffs->value(e.path, QStringLiteral("No changes")), false, e.fileStatus());
    return R::success(out);
}

QList<Section> snapshotSections(const QString& root, const QList<turns::Change>& changes) {
    QList<Section> out;
    for (const turns::Change& c : changes) out << makeSection(root, c.path, c.diff, false, c.status);
    return out;
}

git::Result<Load> load(const QString& root, const Source& created, Scope scope, const QString& followedPane,
                       const QSet<QString>& tabPanes, const QSet<QString>& workingPanes,
                       const turns::SnapshotService& snapshots, const git::Service& service) {
    using R = git::Result<Load>;
    Load result;
    const Source shown = shownSource(created, scope);
    if (shown.kind == Source::Branch) {
        const auto sections = branchSections(root, service);
        if (!sections.ok()) return R::failure(sections.error);
        result.sections = *sections;
    } else if (shown.kind == Source::Uncommitted) {
        const auto sections = uncommittedSections(root, service);
        if (!sections.ok()) return R::failure(sections.error);
        result.sections = *sections;
    } else {
        const auto listed = snapshots.list(root);
        if (!listed.ok()) return R::failure(listed.error);
        result.snapshot = snapshot(scope, *listed, followedPane, tabPanes, workingPanes);
        if (!result.snapshot) {
            result.noSnapshot = true;
        } else {
            const auto changed = snapshots.changesSinceSnapshot(result.snapshot->commit, root);
            if (!changed.ok()) return R::failure(changed.error);
            result.sections = snapshotSections(root, *changed);
        }
    }
    // Only a pane with a scope bar has an Undo Rewind button to show.
    if (created.offersScopes()) {
        const auto undo = snapshots.rewindUndoCommit(root);
        result.hasRewindUndo = undo.ok() && undo->has_value();
    }
    return R::success(result);
}

// MARK: - Rewind

namespace rewind {
namespace {

QString fileCount(int n) { return n == 1 ? QStringLiteral("1 file") : QStringLiteral("%1 files").arg(n); }

QString startText(Scope scope) {
    return scope == Scope::ThisSession ? QStringLiteral("this session started") : QStringLiteral("this turn started");
}

QString pathList(const QStringList& paths) {
    QStringList lines;
    for (int i = 0; i < std::min(int(paths.size()), kPromptPathLimit); ++i) lines << QStringLiteral("- ") + paths[i];
    if (paths.size() > kPromptPathLimit) lines << QStringLiteral("- and %1 more").arg(paths.size() - kPromptPathLimit);
    return lines.join('\n');
}

} // namespace

Counts counts(const QList<git::FileStatus>& statuses) {
    const int deleted = int(std::count(statuses.begin(), statuses.end(), git::FileStatus::Added));
    return {int(statuses.size()) - deleted, deleted};
}

Counts counts(const QList<Section>& sections) {
    QList<git::FileStatus> statuses;
    for (const Section& s : sections) statuses << s.status;
    return counts(statuses);
}

bool showsRewind(Scope scope, bool hasSnapshot, int changedFileCount) {
    return scope != Scope::Uncommitted && hasSnapshot && changedFileCount > 0;
}

QString confirmationTitle(Scope scope) {
    return scope == Scope::ThisSession ? QStringLiteral("Rewind This Session?") : QStringLiteral("Rewind This Turn?");
}

QString confirmationMessage(const Counts& c, Scope scope) {
    return QStringLiteral(
               "%1 will be restored and %2 will be deleted, putting the working tree back to how it was when %3.\n\n"
               "Commits made since are not undone: the reverted content shows as uncommitted changes.\n\n"
               "The agent's conversation still assumes its edits exist, so it should be told.\n\n"
               "You can undo this once with Undo Rewind.")
        .arg(fileCount(c.restored), fileCount(c.deleted), startText(scope));
}

QString agentPrompt(Scope scope, const QStringList& restored, const QStringList& deleted) {
    QStringList parts{QStringLiteral("The user rewound the working tree to how it was when %1.").arg(startText(scope))};
    if (!restored.isEmpty()) parts << QStringLiteral("Files restored to how they were then:\n") + pathList(restored);
    if (!deleted.isEmpty()) parts << QStringLiteral("Files deleted (created since then):\n") + pathList(deleted);
    parts << QStringLiteral("Commits made since were not undone, so reverted content shows as uncommitted changes.");
    parts << QStringLiteral("Do not assume your earlier edits exist. Re-read files before continuing.");
    return parts.join(QStringLiteral("\n\n"));
}

QString undoAgentPrompt() {
    return QStringLiteral(
        "The user undid the rewind. The working tree is back to how it was just before the rewind. "
        "Re-read files before continuing.");
}

QString undoPromptPane(const std::optional<Record>& rewind) {
    if (!rewind || !rewind->updatedAgent) return {};
    return rewind->paneId;
}

Availability availability(Action action, std::optional<turns::AgentState> agentState) {
    const QString name = action == Action::Rewind ? QStringLiteral("Rewind") : QStringLiteral("Undo Rewind");
    // A working agent (gated included) or one waiting on input is mid-turn
    // and would keep writing over what the rewind restores.
    if (agentState == turns::AgentState::Working)
        return {false, QStringLiteral("The agent is still working. %1 is available when it stops.").arg(name)};
    if (agentState == turns::AgentState::Ready)
        return {false, QStringLiteral("The agent is waiting for input. %1 is available when it stops.").arg(name)};
    return {true, action == Action::Rewind ? QStringLiteral("Put the working tree back to how it was at this scope's start")
                                           : QStringLiteral("Restore the working tree as it was before the last rewind")};
}

} // namespace rewind

// MARK: - Section states

void SectionStates::update(const QList<Section>& sections, const QSet<QString>& contentChanged) {
    QSet<QString> incoming;
    for (const Section& s : sections) incoming.insert(s.path);
    for (auto it = m_states.begin(); it != m_states.end();)
        it = incoming.contains(it.key()) ? std::next(it) : m_states.erase(it);
    for (auto it = m_fullyShown.begin(); it != m_fullyShown.end();)
        it = incoming.contains(*it) ? std::next(it) : m_fullyShown.erase(it);
    for (const Section& s : sections) {
        const auto existing = m_states.constFind(s.path);
        if (existing != m_states.constEnd()) {
            if (existing->isViewed && contentChanged.contains(s.path)) m_states.insert(s.path, State{false, false});
        } else {
            const gitdiff::Counts c = s.counts();
            m_states.insert(s.path, State{gitdiff::startsCollapsed(s.path, c.added + c.removed), false});
        }
    }
}

void SectionStates::toggleCollapsed(const QString& path) {
    State s = state(path);
    s.isCollapsed = !s.isCollapsed;
    m_states.insert(path, s);
}

void SectionStates::setViewed(bool viewed, const QString& path) { m_states.insert(path, State{viewed, viewed}); }

void SectionStates::expand(const QString& path) {
    State s = state(path);
    s.isCollapsed = false;
    m_states.insert(path, s);
}

void SectionStates::collapse(const QString& path) {
    State s = state(path);
    s.isCollapsed = true;
    m_states.insert(path, s);
}

QSet<QString> SectionStates::contentChangedPaths(const QList<Section>& displayed, const QList<Section>& incoming) {
    QHash<QString, const Section*> previous;
    for (const Section& s : displayed)
        if (!previous.contains(s.path)) previous.insert(s.path, &s);
    QSet<QString> out;
    for (const Section& s : incoming) {
        const Section* old = previous.value(s.path);
        if (!old) continue;
        // A stamp that appears or vanishes only tracks the conflict flag.
        const bool stampChanged = old->hasFileStamp() && s.hasFileStamp()
                                  && (old->fileModified != s.fileModified || old->fileSize != s.fileSize);
        if (old->diff != s.diff || stampChanged) out.insert(s.path);
    }
    return out;
}

bool ReconcilePlan::isNoOp() const {
    return removed.isEmpty() && std::all_of(steps.begin(), steps.end(), [](const Step& s) { return s.kind == Keep; });
}

ReconcilePlan ReconcilePlan::make(const QList<Section>& displayed, const QList<Section>& incoming) {
    QHash<QString, const Section*> current;
    for (const Section& s : displayed)
        if (!current.contains(s.path)) current.insert(s.path, &s);
    ReconcilePlan plan;
    QSet<QString> incomingPaths;
    for (const Section& s : incoming) {
        incomingPaths.insert(s.path);
        const Section* existing = current.value(s.path);
        plan.steps << Step{!existing ? Insert : (*existing == s ? Keep : Rebuild), s.path};
    }
    for (const Section& s : displayed)
        if (!incomingPaths.contains(s.path)) plan.removed << s.path;
    return plan;
}

std::optional<gitdiff::Counts> listCounts(const Section& section, bool showsImagePreview) {
    if (section.isConflicted || showsImagePreview) return std::nullopt;
    return section.counts();
}

std::optional<QString> fileListTotal(const QList<FileListRow>& rows) {
    if (rows.size() < 2) return std::nullopt;
    int added = 0, removed = 0;
    for (const FileListRow& r : rows)
        if (r.counts) {
            added += r.counts->added;
            removed += r.counts->removed;
        }
    return gitdiff::totalText(rows.size(), added, removed);
}

StageAction stageAction(const Section& section, const Source& source) {
    if (!source.allowsStaging() || section.isConflicted) return StageAction::None;
    return section.isFullyStaged ? StageAction::Unstage : StageAction::Stage;
}

ShowOnAgentDone showOnAgentDone(const QString& configValue) {
    const QString v = configValue.toLower();
    if (v == QStringLiteral("tab")) return ShowOnAgentDone::Tab;
    if (v == QStringLiteral("off")) return ShowOnAgentDone::Off;
    return ShowOnAgentDone::Split;
}

Placement placement(ShowOnAgentDone setting, bool hasOpenPane, int panesInAgentTab, int maxPanesPerTab) {
    if (setting == ShowOnAgentDone::Off) return Placement::None;
    if (hasOpenPane) return Placement::Reuse;
    if (setting == ShowOnAgentDone::Split) return panesInAgentTab < maxPanesPerTab ? Placement::Split : Placement::Tab;
    return Placement::Tab;
}

} // namespace changes
