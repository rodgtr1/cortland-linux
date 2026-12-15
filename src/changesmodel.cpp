#include "changesmodel.h"
#include "workspacebackend.h"

#include "mergeconflicts.h"
#include "turncoordinator.h"

#include <QFile>
#include <QFileInfo>
#include <QSaveFile>
#include <QUrl>

#include <QDir>
#include <QFutureWatcher>
#include <QtConcurrent>

namespace {

ChangesModel::Environment g_env;
QPointer<TurnCoordinator> g_turns;
// Every live model, so an agent state change reaches each pane's Rewind.
QSet<ChangesModel*> g_models;

// The snapshot service when there is no app (tests construct the model bare).
turns::SnapshotService& fallbackSnapshots() {
    static turns::SnapshotService service;
    return service;
}

turns::SnapshotService& snapshotService() { return g_turns ? g_turns->service() : fallbackSnapshots(); }

QString rowKindName(gitdiff::Row::Kind kind) {
    switch (kind) {
    case gitdiff::Row::HunkHeader: return QStringLiteral("hunk");
    case gitdiff::Row::Separator: return QStringLiteral("separator");
    case gitdiff::Row::Added: return QStringLiteral("added");
    case gitdiff::Row::Removed: return QStringLiteral("removed");
    case gitdiff::Row::Context: break;
    }
    return QStringLiteral("context");
}

QString conflictName(gitdiff::Row::ConflictPart part) {
    switch (part) {
    case gitdiff::Row::Marker: return QStringLiteral("marker");
    case gitdiff::Row::Ours: return QStringLiteral("ours");
    case gitdiff::Row::Base: return QStringLiteral("base");
    case gitdiff::Row::Theirs: return QStringLiteral("theirs");
    case gitdiff::Row::NotConflict: break;
    }
    return {};
}

// The rows a section draws: capped unless the person asked for all of them.
gitdiff::Rows computeRows(const changes::Section& section, bool fullyShown) {
    return gitdiff::rows(section.diff, fullyShown ? -1 : gitdiff::kMaxRenderedDiffLines);
}

} // namespace

void ChangesModel::setEnvironment(const Environment& environment) {
    g_env = environment;
    g_turns = environment.turns;
}

void ChangesModel::agentStatesChanged() {
    for (ChangesModel* m : std::as_const(g_models)) {
        emit m->rewindChanged();
        // An agent in the tab started or stopped working: This turn's
        // baseline may move to or from its live turn.
        if (m->m_scope == changes::Scope::Uncommitted || m->workingTabPanes() == m->m_workingPanes) continue;
        if (m->m_active) m->requestLoad();
        else m->m_stale = true;
    }
}

namespace {
std::function<void(const QString&)>& beforeGitForTest() {
    static std::function<void(const QString&)> hook;
    return hook;
}
}  // namespace

void ChangesModel::setBeforeGitForTest(std::function<void(const QString& root)> hook) {
    beforeGitForTest() = std::move(hook);
}

ChangesModel::ChangesModel(QObject* parent) : QAbstractListModel(parent), m_watcher(this) {
    connect(&m_watcher, &gitwatch::RepositoryWatcher::changed, this, [this] {
        // A local folder removed (a queue worktree Accept removed) loads even
        // in a tab not shown: a pane that closes once its folder is gone
        // (closeWhenGone) shouldn't wait to be looked at. Loading a gone
        // folder asks nothing of git.
        const bool local = !WorkspaceBackend::current() || !WorkspaceBackend::current()->isRemote();
        if (m_active || (local && !m_root.isEmpty() && !QFileInfo(m_root).isDir())) requestLoad();
        else m_stale = true;
    });
    if (g_turns) {
        // A new turn snapshot moves the This turn / This session baseline.
        connect(g_turns, &TurnCoordinator::snapshotFinished, this, [this] {
            if (m_scope == changes::Scope::Uncommitted) return;
            if (m_active) requestLoad();
            else m_stale = true;
        });
    }
    connectToBackend();
    connect(WorkspaceBackend::notifier(), &WorkspaceBackendNotifier::currentChanged, this, [this] {
        connectToBackend();
        emit contentChanged();
    });
    g_models.insert(this);
}

void ChangesModel::connectToBackend() {
    disconnect(m_backendReconnectConn);
    disconnect(m_backendGitMissingConn);
    if (WorkspaceBackend* b = WorkspaceBackend::current(); b && b->isRemote()) {
        m_backendGitMissingConn = connect(b, &WorkspaceBackend::gitMissingChanged, this, [this, b] {
            if (b->gitMissing()) {
                m_loadedOnce = true;
                m_error.clear();
                if (!m_sections.isEmpty()) {
                    m_sections.clear();
                    m_rows.clear();
                    m_images.clear();
                    rebuildItems();
                } else {
                    emit contentChanged();
                }
            } else {
                if (m_active) requestLoad();
                else m_stale = true;
            }
        });
        m_backendReconnectConn = connect(b, &WorkspaceBackend::reconnected, this, [this] {
            if (!m_root.isEmpty()) {
                if (m_active) requestLoad();
                else m_stale = true;
            }
        });
    }
}

ChangesModel::~ChangesModel() { g_models.remove(this); }

// --- configuration -------------------------------------------------------------------------

void ChangesModel::setRepositoryRoot(const QString& root) {
    if (root == m_root) return;
    if (!m_root.isEmpty()) {
        // Moved to another checkout: nothing of the last one stays to be acted
        // on here, and a load of it still running is dropped.
        ++m_generation;
        m_sections.clear();
        m_rows.clear();
        m_images.clear();
        m_states = {};
        m_snapshot.reset();
        m_noSnapshot = false;
        m_hasRewindUndo = false;
        m_lastRewind.reset();
        m_error.clear();
        m_gone = false;
        m_focusPath.clear();
        m_focusLine = -1;
        m_targetPath.clear();
        m_targetLine = 0;
        m_comments.clear();
        m_loadedOnce = false;
        m_scrollToTop = true;
        rebuildItems();
        emit commentsChanged();
        clearNote();
    }
    m_root = root;
    m_watcher.stop();
    if (!root.isEmpty()) m_watcher.watchStatus(root);
    configure();
}

void ChangesModel::setSourceKind(const QString& kind) {
    const changes::Source next = kind == "branch" ? changes::Source::branch(m_created.defaultBranch)
                                                  : changes::Source::uncommitted();
    if (next == m_created) return;
    m_created = next;
    configure();
}

void ChangesModel::setDefaultBranch(const QString& branch) {
    if (branch == m_created.defaultBranch) return;
    m_created.defaultBranch = branch;
    configure();
}

void ChangesModel::setFollowedPane(const QString& paneId) {
    if (paneId == m_followedPane) return;
    m_followedPane = paneId;
    configure();
}

void ChangesModel::setTabPanes(const QStringList& panes) {
    if (panes == m_tabPanes) return;
    m_tabPanes = panes;
    // Only the snapshot choice reads this, and only as a fallback.
    if (m_scope != changes::Scope::Uncommitted) configure();
}

void ChangesModel::setScope(int scope) {
    const auto next = changes::Scope(std::clamp(scope, 0, 2));
    if (next == m_scope) return;
    m_scope = next;
    m_snapshot.reset();
    m_noSnapshot = false;
    m_scrollToTop = true;
    configure();
}

void ChangesModel::setActive(bool active) {
    if (active == m_active) return;
    m_active = active;
    emit activeChanged();
    if (active) {
        if (WorkspaceBackend* b = WorkspaceBackend::current(); b && b->isRemote()) {
            b->recheckToolsAsync();
        }
        if (m_stale) requestLoad();
    }
}

void ChangesModel::configure() {
    emit configChanged();
    emit rewindChanged();
    requestLoad();
}

QStringList ChangesModel::scopeTitles() const {
    QStringList out;
    for (changes::Scope s : changes::allScopes()) out << changes::title(s);
    return out;
}

QString ChangesModel::title() const { return shownSource().tabTitle(); }

QString ChangesModel::message() const {
    if (WorkspaceBackend* b = WorkspaceBackend::current(); b && b->isRemote() && b->gitMissing()) {
        return b->gitMissingMessage();
    }
    if (m_gone) return tr("This folder was removed, so there are no changes to show.");
    if (!m_error.isEmpty()) return m_error;
    if (!m_loadedOnce) return tr("Loading changes…");
    if (m_noSnapshot) return tr("No agent turn recorded in this repository yet.");
    if (m_sections.isEmpty()) return tr("No changes");
    return {};
}

bool ChangesModel::allCollapsed() const {
    if (m_sections.isEmpty()) return false;
    for (const changes::Section& s : m_sections)
        if (!m_states.state(s.path).isCollapsed) return false;
    return true;
}

QString ChangesModel::absolutePath(const QString& path) const {
    QString p = path;
    if (p.endsWith('/')) p.chop(1);
    return QDir(m_root).filePath(p);
}

// --- loading -------------------------------------------------------------------------------

void ChangesModel::refresh() {
    if (WorkspaceBackend* b = WorkspaceBackend::current(); b && b->isRemote() && b->gitMissing()) {
        b->recheckToolsAsync();
    }
    requestLoad();
}

bool ChangesModel::retarget(const QString& root, const QString& followedPane) {
    if (!m_comments.isEmpty() || m_rewinding || root.isEmpty()) return false;
    if (root == m_root) return true;
    m_followedPane = followedPane;
    setRepositoryRoot(root);
    return true;
}

void ChangesModel::showTurn(const QString& paneId, const QString& path, int line, int scope) {
    m_focusPath = path;
    m_focusLine = path.isEmpty() ? -1 : line;
    m_followedPane = paneId;
    const changes::Scope next = scope == 1 || scope == 2 ? changes::Scope(scope) : changes::Scope::ThisTurn;
    if (m_scope != next) {
        m_scope = next;
        m_snapshot.reset();
        m_noSnapshot = false;
    }
    configure();
}

void ChangesModel::requestLoad() {
    if (m_root.isEmpty()) return;
    if (WorkspaceBackend* b = WorkspaceBackend::current(); b && b->isRemote() && b->gitMissing()) {
        m_loadedOnce = true;
        m_error.clear();
        m_stale = false;
        if (!m_sections.isEmpty()) {
            m_sections.clear();
            m_rows.clear();
            m_images.clear();
            rebuildItems();
        } else {
            emit contentChanged();
        }
        return;
    }
    m_stale = false;
    if (m_inFlight) {
        m_againWhenDone = true;
        return;
    }
    m_inFlight = true;
    emit contentChanged();
    const int generation = ++m_generation;
    const QString root = m_root;
    const changes::Source created = m_created;
    const changes::Scope scope = m_scope;
    const QString followed = m_followedPane;
    const QSet<QString> tabPanes(m_tabPanes.begin(), m_tabPanes.end());
    m_workingPanes = workingTabPanes();
    const QSet<QString> workingPanes = m_workingPanes;
    QSet<QString> fullyShown;
    for (const changes::Section& s : m_sections)
        if (m_states.isFullyShown(s.path)) fullyShown.insert(s.path);
    turns::SnapshotService* snapshots = &snapshotService();

    auto* watcher = new QFutureWatcher<Loaded>(this);
    connect(watcher, &QFutureWatcherBase::finished, this, [this, watcher, generation] {
        const Loaded loaded = watcher->result();
        watcher->deleteLater();
        m_inFlight = false;
        if (generation == m_generation) applyLoad(loaded);
        if (m_againWhenDone) {
            m_againWhenDone = false;
            requestLoad();
        }
        emit contentChanged();
    });
    // A local folder that's gone (a worktree removed under it) isn't asked
    // of git: its error would name a folder nobody can do anything about.
    const bool local = !WorkspaceBackend::current() || !WorkspaceBackend::current()->isRemote();
    watcher->setFuture(QtConcurrent::run([=] {
        if (local && !QFileInfo(root).isDir())
            return Loaded{git::Result<changes::Load>::failure({}), {}, {}, true};
        if (beforeGitForTest()) beforeGitForTest()(root);
        Loaded out{changes::load(root, created, scope, followed, tabPanes, workingPanes, *snapshots), {}, {}};
        // Removed while git ran: gone too, not git's error about it.
        if (!out.load.ok() && local && !QFileInfo(root).isDir())
            return Loaded{git::Result<changes::Load>::failure({}), {}, {}, true};
        if (out.load.ok())
            for (const changes::Section& s : out.load->sections) {
                out.rows.insert(s.path, computeRows(s, fullyShown.contains(s.path)));
                if (const auto image = changes::imagePreview(s, root)) out.images.insert(s.path, *image);
            }
        return out;
    }));
}

void ChangesModel::applyLoad(const Loaded& loaded) {
    m_loadedOnce = true;
    if (loaded.gone) {
        // The binding goes: nothing of the folder to show or act on, and no
        // turn of a pane that worked there to follow.
        const bool wasGone = std::exchange(m_gone, true);
        m_error.clear();
        m_snapshot.reset();
        m_noSnapshot = false;
        m_hasRewindUndo = false;
        m_lastRewind.reset();
        if (!m_sections.isEmpty()) {
            m_sections.clear();
            m_rows.clear();
            m_images.clear();
            rebuildItems();
        }
        if (!m_followedPane.isEmpty()) {
            m_followedPane.clear();
            emit configChanged();
        }
        m_watcher.stop();
        if (!wasGone) emit rewindChanged();
        return;
    }
    // The folder is back (recreated at the same path): watch it again.
    if (std::exchange(m_gone, false) && !m_root.isEmpty()) m_watcher.watchStatus(m_root);
    if (!loaded.load.ok()) {
        if (loaded.load.error.kind == git::Error::GitNotInstalled) {
            m_error.clear();
            if (!m_sections.isEmpty()) {
                m_sections.clear();
                m_rows.clear();
                m_images.clear();
                rebuildItems();
            }
            emit rewindChanged();
            return;
        }
        m_error = tr("Couldn't load %1: %2").arg(shownSource().loadSubject(), loaded.load.error.message());
        emit rewindChanged();
        return;
    }
    m_error.clear();
    const changes::Load& load = *loaded.load;
    const QSet<QString> changed = changes::SectionStates::contentChangedPaths(m_sections, load.sections);
    const changes::ReconcilePlan plan = changes::ReconcilePlan::make(m_sections, load.sections);
    const bool sameSnapshot = m_snapshot == load.snapshot && m_noSnapshot == load.noSnapshot;
    m_noSnapshot = load.noSnapshot;
    m_snapshot = load.snapshot;
    m_hasRewindUndo = load.hasRewindUndo;
    emit rewindChanged();
    // Nothing on screen would change: keep the rows (and the scroll position).
    const bool toTop = std::exchange(m_scrollToTop, false);
    if (plan.isNoOp() && sameSnapshot && !m_items.isEmpty()) return applyFocus();

    m_sections = load.sections;
    m_states.update(m_sections, changed);
    m_rows = loaded.rows;
    m_images = loaded.images;
    reanchorComments();
    rebuildItems();
    if (toTop && m_focusPath.isEmpty() && !m_items.isEmpty()) emit scrollRequested(0);
    applyFocus();
}

void ChangesModel::focusFile(const QString& path, int line) {
    m_focusPath = path;
    m_focusLine = path.isEmpty() ? -1 : line;
    if (m_loadedOnce && !m_inFlight) applyFocus();
}

void ChangesModel::applyFocus() {
    // A load for newer settings (another scope, say) follows: focus on that.
    if (m_focusPath.isEmpty() || m_againWhenDone) return;
    const QString path = m_focusPath;
    const int line = m_focusLine;
    m_focusPath.clear();
    m_focusLine = -1;
    const bool hadTarget = !m_targetPath.isEmpty();
    m_targetPath.clear();
    m_targetLine = 0;
    const changes::Section* section = nullptr;
    for (const changes::Section& s : m_sections)
        if (s.path == path) section = &s;
    if (!section) {
        // Only a risk warning's Show change asks with a line: say why
        // nothing moved, rather than leave the pane where it was unexplained.
        if (hadTarget) rebuildItems();
        if (line >= 0) setNote(tr("%1 isn't in these changes now: it may have been changed back or committed since.").arg(path));
        return;
    }
    m_states.expand(path);
    if (line <= 0) {
        rebuildItems();
        if (line == 0) setNote(tr("This warning is about all of %1, not one line.").arg(path));
        emit scrollRequested(fileRow(path));
        return;
    }
    auto find = [&] {
        const QList<gitdiff::Row>& rows = m_rows[path].rows;
        for (int r = 0; r < rows.size(); ++r)
            if (rows[r].kind != gitdiff::Row::Removed && rows[r].number == line) return r;
        return -1;
    };
    int diffRow = find();
    // Past the rows a long diff draws at first: draw them all.
    if (diffRow < 0 && !m_states.isFullyShown(path) && m_rows[path].rows.size() < m_rows[path].total) {
        m_states.showFullDiff(path);
        rowsFor(*section);
        diffRow = find();
    }
    if (diffRow >= 0) {
        m_targetPath = path;
        m_targetLine = line;
        clearNote();
    }
    rebuildItems();
    if (diffRow < 0) {
        setNote(tr("Line %1 of %2 isn't in this diff: it may have changed since. Showing the file.").arg(line).arg(path));
        emit scrollRequested(fileRow(path));
        return;
    }
    const int sectionIndex = int(section - m_sections.constData());
    for (int i = 0; i < m_items.size(); ++i)
        if (m_items[i].kind == Item::Line && m_items[i].section == sectionIndex && m_items[i].row == diffRow) {
            emit lineRequested(i);
            return;
        }
}

void ChangesModel::rowsFor(const changes::Section& section) {
    m_rows.insert(section.path, computeRows(section, m_states.isFullyShown(section.path)));
}

void ChangesModel::rebuildItems() {
    beginResetModel();
    m_items.clear();
    if (m_sections.size() >= 2) {
        m_items << Item{Item::ListTotal};
        for (int i = 0; i < m_sections.size(); ++i) m_items << Item{Item::ListFile, i};
        m_items << Item{Item::Gap, -1};
    }
    for (int i = 0; i < m_sections.size(); ++i) {
        const changes::Section& s = m_sections[i];
        m_items << Item{Item::File, i};
        if (!m_states.state(s.path).isCollapsed) {
            const gitdiff::Rows& rows = m_rows[s.path];
            int conflicts = 0;
            for (const gitdiff::Row& row : rows.rows)
                if (row.conflict == gitdiff::Row::Marker && row.text.startsWith("<<<<<<<")) ++conflicts;
            if (s.isConflicted && conflicts == 0) {
                m_items << Item{Item::Resolved, i};
            } else if (m_images.contains(s.path)) {
                m_items << Item{Item::Image, i};
            } else if (rows.rows.isEmpty()) {
                m_items << Item{Item::Empty, i};
            } else {
                int conflict = 0;
                for (int r = 0; r < rows.rows.size(); ++r) {
                    const gitdiff::Row& row = rows.rows[r];
                    if (s.isConflicted && row.conflict == gitdiff::Row::Marker && row.text.startsWith("<<<<<<<"))
                        m_items << Item{Item::Conflict, i, r, conflict++, conflicts};
                    m_items << Item{Item::Line, i, r};
                }
                const auto lines = gitdiff::renderedDiffLines(rows.total, m_states.isFullyShown(s.path));
                if (lines.remaining > 0) m_items << Item{Item::More, i};
            }
        }
        m_items << Item{Item::Gap, i};
    }
    endResetModel();
    emit contentChanged();
}

// --- the list model ------------------------------------------------------------------------

int ChangesModel::rowCount(const QModelIndex& parent) const { return parent.isValid() ? 0 : m_items.size(); }

QHash<int, QByteArray> ChangesModel::roleNames() const {
    return {{KindRole, "kind"},
            {PathRole, "path"},
            {SectionRole, "section"},
            {RowKindRole, "rowKind"},
            {NumberRole, "number"},
            {OldNumberRole, "oldNumber"},
            {TextRole, "text"},
            {ConflictRole, "conflict"},
            {EmphasisStartRole, "emphasisStart"},
            {EmphasisLengthRole, "emphasisLength"},
            {StatusRole, "status"},
            {StatusNameRole, "statusName"},
            {OriginalPathRole, "originalPath"},
            {AddedRole, "added"},
            {RemovedRole, "removed"},
            {CollapsedRole, "collapsed"},
            {ViewedRole, "viewed"},
            {FullyStagedRole, "fullyStaged"},
            {ConflictedRole, "conflicted"},
            {RemainingRole, "remaining"},
            {CommentsRole, "comments"},
            {CommentedRole, "commented"},
            {ConflictIndexRole, "conflictIndex"},
            {ConflictTotalRole, "conflictTotal"},
            {CurrentLabelRole, "currentLabel"},
            {IncomingLabelRole, "incomingLabel"},
            {CountsShownRole, "countsShown"},
            {ImageUrlRole, "imageUrl"},
            {ImageWidthRole, "imageWidth"},
            {ImageHeightRole, "imageHeight"},
            {TargetRole, "target"}};
}

QVariant ChangesModel::data(const QModelIndex& index, int role) const {
    if (!index.isValid() || index.row() >= m_items.size()) return {};
    const Item& item = m_items[index.row()];
    static const char* kinds[] = {"listTotal", "listFile", "file",     "line",     "more",
                                  "empty",     "gap",      "conflict", "resolved", "image"};
    if (role == KindRole) return QString::fromLatin1(kinds[item.kind]);
    if (role == SectionRole) return item.section;

    if (item.kind == Item::ListTotal) {
        if (role != TextRole) return {};
        QList<changes::FileListRow> rows;
        for (const changes::Section& s : m_sections)
            rows << changes::FileListRow{s.path, s.status, changes::listCounts(s, m_images.contains(s.path))};
        return changes::fileListTotal(rows).value_or(QString());
    }
    if (item.section < 0 || item.section >= m_sections.size()) return {};
    const changes::Section& s = m_sections[item.section];

    switch (role) {
    case PathRole: return s.path;
    case StatusRole: return QString(git::statusChar(s.isConflicted ? git::FileStatus::Unmerged : s.status));
    case StatusNameRole: return git::displayName(s.isConflicted ? git::FileStatus::Unmerged : s.status);
    case OriginalPathRole: return s.originalPath;
    case AddedRole: return s.isConflicted ? 0 : s.counts().added;
    case RemovedRole: return s.isConflicted ? 0 : s.counts().removed;
    case CollapsedRole: return m_states.state(s.path).isCollapsed;
    case ViewedRole: return m_states.state(s.path).isViewed;
    case FullyStagedRole: return s.isFullyStaged;
    case ConflictedRole: return s.isConflicted;
    case CountsShownRole: return changes::listCounts(s, m_images.contains(s.path)).has_value();
    default: break;
    }

    if (item.kind == Item::Image) {
        const changes::ImagePreview image = m_images.value(s.path);
        switch (role) {
        case TextRole: return changes::imageCaption(image);
        case ImageWidthRole: return image.width;
        case ImageHeightRole: return image.height;
        case ImageUrlRole: {
            QUrl url = QUrl::fromLocalFile(s.absolutePath(m_root));
            url.setQuery(QStringLiteral("stamp=%1-%2").arg(s.fileModified.toMSecsSinceEpoch()).arg(s.fileSize));
            return url;
        }
        default: return {};
        }
    }

    if (item.kind == Item::More && role == RemainingRole) {
        const gitdiff::Rows& rows = m_rows[s.path];
        return gitdiff::renderedDiffLines(rows.total, m_states.isFullyShown(s.path)).remaining;
    }
    if (item.kind == Item::Empty && role == TextRole) {
        const auto files = gitdiff::parse(s.diff);
        return !files.isEmpty() && files.first().isBinary ? tr("Binary file not shown") : tr("No changes");
    }
    if (item.kind == Item::Conflict) {
        const QList<gitdiff::Row>& rows = m_rows[s.path].rows;
        auto label = [&](const char* marker) {
            for (int r = item.row; r < rows.size(); ++r)
                if (rows[r].conflict == gitdiff::Row::Marker && rows[r].text.startsWith(marker))
                    return rows[r].text.mid(7).trimmed();
            return QString();
        };
        switch (role) {
        case ConflictIndexRole: return item.conflict;
        case ConflictTotalRole: return item.total;
        case CurrentLabelRole: { const QString l = label("<<<<<<<"); return l.isEmpty() ? tr("Current") : l; }
        case IncomingLabelRole: { const QString l = label(">>>>>>>"); return l.isEmpty() ? tr("Incoming") : l; }
        default: return {};
        }
    }
    if (item.kind != Item::Line) return {};
    const auto rowsIt = m_rows.constFind(s.path);
    if (rowsIt == m_rows.constEnd() || item.row >= rowsIt->rows.size()) return {};
    const gitdiff::Row& row = rowsIt->rows[item.row];
    if (role == CommentsRole || role == CommentedRole) {
        QVariantList starting;
        bool inside = false;
        for (const reviewcomments::Comment& c : m_comments) {
            if (c.path != s.path || c.anchor != reviewcomments::Anchor::Attached) continue;
            if (c.rows.first == item.row) starting << QVariantMap{{"id", c.id}, {"text", c.text}};
            inside = inside || (item.row >= c.rows.first && item.row < c.rows.end);
        }
        return role == CommentsRole ? QVariant(starting) : QVariant(inside);
    }
    switch (role) {
    case RowKindRole: return rowKindName(row.kind);
    case NumberRole: return row.number;
    case OldNumberRole: return row.oldNumber;
    case TextRole: return row.text;
    case ConflictRole: return conflictName(row.conflict);
    case EmphasisStartRole: return row.emphasisStart;
    case EmphasisLengthRole: return row.emphasisLength;
    case TargetRole:
        return m_targetLine > 0 && row.kind != gitdiff::Row::Removed && row.number == m_targetLine && s.path == m_targetPath;
    default: return {};
    }
}

// --- section actions -----------------------------------------------------------------------

void ChangesModel::toggleCollapsed(const QString& path) {
    m_states.toggleCollapsed(path);
    rebuildItems();
}

bool ChangesModel::isConflicted(const QString& path) const {
    for (const changes::Section& s : m_sections)
        if (s.path == path) return s.isConflicted;
    return false;
}

void ChangesModel::setViewed(const QString& path, bool viewed) {
    if (viewed && isConflicted(path)) return;
    m_states.setViewed(viewed, path);
    rebuildItems();
}

void ChangesModel::showFullDiff(const QString& path) {
    m_states.showFullDiff(path);
    for (const changes::Section& s : m_sections)
        if (s.path == path) rowsFor(s);
    rebuildItems();
}

void ChangesModel::toggleAllCollapsed() {
    const bool expand = allCollapsed();
    for (const changes::Section& s : m_sections) {
        if (expand) m_states.expand(s.path);
        else m_states.collapse(s.path);
    }
    rebuildItems();
}

void ChangesModel::stageToggle(const QString& path) {
    const changes::Section* section = nullptr;
    for (const changes::Section& s : m_sections)
        if (s.path == path) section = &s;
    if (!section) return;
    const changes::StageAction action = changes::stageAction(*section, shownSource());
    if (action == changes::StageAction::None) return;
    const QString root = m_root;
    const bool stage = action == changes::StageAction::Stage;
    auto* watcher = new QFutureWatcher<git::VoidResult>(this);
    connect(watcher, &QFutureWatcherBase::finished, this, [this, watcher, stage] {
        const git::VoidResult r = watcher->result();
        watcher->deleteLater();
        if (!r.ok()) emit failed(stage ? tr("Stage Failed") : tr("Unstage Failed"), r.error.message());
        requestLoad();
    });
    watcher->setFuture(QtConcurrent::run([root, path, stage] {
        git::Service service;
        return stage ? service.stage(root, path) : service.unstage(root, path);
    }));
}

void ChangesModel::resolveConflict(const QString& path, int index, int choice) {
    const QString root = m_root;
    const QString file = absolutePath(path);
    WorkspaceBackend* b = WorkspaceBackend::current();
    if (b && b->isRemote() && !b->isConnected()) {
        emit failed(tr("Couldn't Resolve the Conflict"), b->disconnectedMessage(QStringLiteral("resolve conflicts")));
        return;
    }
    auto* watcher = new QFutureWatcher<QString>(this);
    connect(watcher, &QFutureWatcherBase::finished, this, [this, watcher] {
        const QString error = watcher->result();
        watcher->deleteLater();
        if (!error.isEmpty()) emit failed(tr("Couldn't Resolve the Conflict"), error);
        requestLoad();
    });
    watcher->setFuture(QtConcurrent::run([b, root, file, index, choice]() -> QString {
        // Read fresh, so the choice applies to the file as it is now.
        constexpr qint64 kMaxSize = 10 * 1024 * 1024;
        if (b && b->isRemote()) {
            const workspace::ReadFileResult rf = b->readFile(root, file, kMaxSize, false);
            if (!rf.ok) return rf.error;
            if (rf.binary) return QObject::tr("The file is not UTF-8 text; use your editor.");
            const QString text = QString::fromUtf8(rf.bytes);
            if (text.toUtf8() != rf.bytes) return QObject::tr("The file is not UTF-8 text; use your editor.");
            const QList<mergeconflict::Conflict> found = mergeconflict::conflicts(text);
            if (index < 0 || index >= found.size()) return QObject::tr("That conflict is no longer in the file.");
            const QString resolved =
                mergeconflict::resolve(text, found[index], mergeconflict::Resolution(std::clamp(choice, 0, 2)));
            workspace::WriteConflictCheck check;
            check.hasMtime = true;
            check.expectedMtimeMs = rf.mtimeMs;
            check.hasSize = true;
            check.expectedSize = rf.size;
            check.expectedSha256 = rf.sha256;
            const workspace::WriteFileResult wf = b->writeFile(root, file, resolved.toUtf8(), check, false);
            return wf.ok ? QString() : wf.error;
        }
        QFile in(file);
        if (in.size() > kMaxSize) return QObject::tr("The file is too large to resolve here; use your editor.");
        if (!in.open(QIODevice::ReadOnly)) return in.errorString();
        const QByteArray bytes = in.readAll();
        const QString text = QString::fromUtf8(bytes);
        if (text.toUtf8() != bytes) return QObject::tr("The file is not UTF-8 text; use your editor.");
        const QList<mergeconflict::Conflict> found = mergeconflict::conflicts(text);
        if (index < 0 || index >= found.size()) return QObject::tr("That conflict is no longer in the file.");
        const QString resolved = mergeconflict::resolve(text, found[index], mergeconflict::Resolution(std::clamp(choice, 0, 2)));
        QSaveFile out(file);
        if (!out.open(QIODevice::WriteOnly)) return out.errorString();
        out.write(resolved.toUtf8());
        return out.commit() ? QString() : out.errorString();
    }));
}

void ChangesModel::stageResolved(const QString& path) {
    const QString root = m_root;
    auto* watcher = new QFutureWatcher<git::VoidResult>(this);
    connect(watcher, &QFutureWatcherBase::finished, this, [this, watcher] {
        const git::VoidResult r = watcher->result();
        watcher->deleteLater();
        if (!r.ok()) emit failed(tr("Stage Failed"), r.error.message());
        requestLoad();
    });
    watcher->setFuture(QtConcurrent::run([root, path] { return git::Service().stage(root, path); }));
}

// --- rewind --------------------------------------------------------------------------------

std::optional<turns::AgentState> ChangesModel::agentState(const QString& paneId) const {
    if (!g_env.paneExists || !g_env.paneExists(paneId)) return std::nullopt;
    return g_turns ? g_turns->state(paneId) : turns::AgentState::Idle;
}

QSet<QString> ChangesModel::workingTabPanes() const {
    QSet<QString> out;
    for (const QString& pane : m_tabPanes)
        if (agentState(pane) == turns::AgentState::Working) out.insert(pane);
    return out;
}

bool ChangesModel::showsRewind() const {
    return offersScopes() && changes::rewind::showsRewind(m_scope, m_snapshot.has_value(), m_sections.size());
}

bool ChangesModel::rewindEnabled() const {
    if (m_rewinding || !m_snapshot) return false;
    return changes::rewind::availability(changes::rewind::Action::Rewind, agentState(m_snapshot->paneId)).isEnabled;
}

QString ChangesModel::rewindToolTip() const {
    if (m_snapshot) {
        const auto a = changes::rewind::availability(changes::rewind::Action::Rewind, agentState(m_snapshot->paneId));
        if (!a.isEnabled) return a.toolTip;
    }
    return tr("Put the working tree back to how it was at this scope's start");
}

bool ChangesModel::undoRewindEnabled() const {
    if (m_rewinding) return false;
    const QString pane = m_lastRewind ? m_lastRewind->paneId : QString();
    return pane.isEmpty() || changes::rewind::availability(changes::rewind::Action::Undo, agentState(pane)).isEnabled;
}

QString ChangesModel::undoRewindToolTip() const {
    if (m_lastRewind && !m_lastRewind->paneId.isEmpty()) {
        const auto a = changes::rewind::availability(changes::rewind::Action::Undo, agentState(m_lastRewind->paneId));
        if (!a.isEnabled) return a.toolTip;
    }
    return tr("Restore the working tree as it was before the last rewind");
}

QVariantMap ChangesModel::rewindConfirmation() const {
    return {{"title", changes::rewind::confirmationTitle(m_scope)},
            {"message", changes::rewind::confirmationMessage(changes::rewind::counts(m_sections), m_scope)}};
}

void ChangesModel::setNote(const QString& note) {
    if (note == m_note) return;
    m_note = note;
    emit noteChanged();
}

void ChangesModel::clearNote() { setNote({}); }

void ChangesModel::rewind(bool notifyAgent) {
    if (!m_snapshot || !rewindEnabled()) {
        if (m_snapshot) emit failed(tr("Rewind Failed"), rewindToolTip());
        return;
    }
    const turns::Snapshot snapshot = *m_snapshot;
    const changes::Scope scope = m_scope;
    const QString root = m_root;
    turns::SnapshotService* service = &snapshotService();
    m_rewinding = true;
    emit rewindChanged();
    auto* watcher = new QFutureWatcher<git::Result<QList<turns::Change>>>(this);
    connect(watcher, &QFutureWatcherBase::finished, this, [=, this] {
        const auto r = watcher->result();
        watcher->deleteLater();
        m_rewinding = false;
        if (!r.ok()) {
            emit failed(tr("Rewind Failed"), r.error.message());
        } else {
            bool updated = false;
            if (notifyAgent) {
                QStringList restored, deleted;
                for (const turns::Change& c : *r) {
                    if (c.status != git::FileStatus::Added) restored << c.path;
                    else if (!c.path.endsWith('/')) deleted << c.path;
                }
                // The turn this prompt starts must keep the undo ref.
                service->markRewindUpdateTurn(snapshot.paneId, root);
                updated = g_env.sendToAgent &&
                          g_env.sendToAgent(snapshot.paneId, changes::rewind::agentPrompt(scope, restored, deleted));
                if (!updated) {
                    service->clearRewindUpdateTurn(snapshot.paneId, root);
                    setNote(tr("Rewound. The agent could not be told."));
                }
            }
            if (root == m_root) m_lastRewind = changes::rewind::Record{snapshot.paneId, updated};
        }
        emit rewindChanged();
        requestLoad();
    });
    auto work = [service, snapshot, root] { return service->rewind(snapshot.commit, root); };
    watcher->setFuture(g_turns ? QtConcurrent::run(g_turns->queue(), work) : QtConcurrent::run(work));
}

void ChangesModel::undoRewind() {
    if (!undoRewindEnabled()) return;
    const QString promptPane = changes::rewind::undoPromptPane(m_lastRewind);
    const QString root = m_root;
    turns::SnapshotService* service = &snapshotService();
    m_rewinding = true;
    emit rewindChanged();
    auto* watcher = new QFutureWatcher<git::VoidResult>(this);
    connect(watcher, &QFutureWatcherBase::finished, this, [=, this] {
        const git::VoidResult r = watcher->result();
        watcher->deleteLater();
        m_rewinding = false;
        if (!r.ok()) {
            emit failed(tr("Undo Rewind Failed"), r.error.message());
        } else {
            if (root == m_root) m_lastRewind.reset();
            if (!promptPane.isEmpty() &&
                !(g_env.sendToAgent && g_env.sendToAgent(promptPane, changes::rewind::undoAgentPrompt())))
                setNote(tr("Rewind undone. The agent could not be told."));
        }
        emit rewindChanged();
        requestLoad();
    });
    auto work = [service, root] { return service->undoRewind(root); };
    watcher->setFuture(g_turns ? QtConcurrent::run(g_turns->queue(), work) : QtConcurrent::run(work));
}

// --- keyboard review -----------------------------------------------------------------------

int ChangesModel::fileRow(const QString& path) const {
    for (int i = 0; i < m_items.size(); ++i)
        if (m_items[i].kind == Item::File && m_sections[m_items[i].section].path == path) return i;
    return -1;
}

QString ChangesModel::pathAt(int row) const {
    if (row < 0 || row >= m_items.size()) return {};
    const Item& item = m_items[row];
    if (item.kind == Item::ListTotal || item.kind == Item::ListFile || item.section < 0) {
        // Above the sections: the first file.
        return m_sections.isEmpty() ? QString() : m_sections.first().path;
    }
    return m_sections[item.section].path;
}

int ChangesModel::nextFileRow(int fromRow, bool forward) const {
    if (forward) {
        for (int i = std::max(fromRow + 1, 0); i < m_items.size(); ++i)
            if (m_items[i].kind == Item::File) return i;
    } else {
        for (int i = std::min<int>(fromRow - 1, m_items.size() - 1); i >= 0; --i)
            if (m_items[i].kind == Item::File) return i;
    }
    return -1;
}

int ChangesModel::nextBlockRow(int fromRow, bool forward) const {
    auto isChange = [this](int i) {
        if (i < 0 || i >= m_items.size() || m_items[i].kind != Item::Line) return false;
        const Item& item = m_items[i];
        return m_rows[m_sections[item.section].path].rows[item.row].isChange();
    };
    // A block starts at a changed row whose row above is not one.
    auto startsBlock = [&](int i) { return isChange(i) && !isChange(i - 1); };
    if (forward) {
        for (int i = std::max(fromRow + 1, 0); i < m_items.size(); ++i)
            if (startsBlock(i)) return i;
    } else {
        for (int i = std::min<int>(fromRow - 1, m_items.size() - 1); i >= 0; --i)
            if (startsBlock(i)) return i;
    }
    return -1;
}

int ChangesModel::nextUnviewedRow(const QString& path) const {
    bool after = false;
    for (const changes::Section& s : m_sections) {
        if (after && !m_states.state(s.path).isViewed && !s.isConflicted) return fileRow(s.path);
        if (s.path == path) after = true;
    }
    return -1;
}

// --- review comments -----------------------------------------------------------------------

std::pair<int, int> ChangesModel::lineAt(int row) const {
    if (row < 0 || row >= m_items.size() || m_items[row].kind != Item::Line) return {-1, -1};
    return {m_items[row].section, m_items[row].row};
}

QString ChangesModel::linesText(int from, int to) const {
    if (from > to) std::swap(from, to);
    QStringList out;
    for (int i = from; i <= to; ++i) {
        const auto [section, r] = lineAt(i);
        if (section < 0) continue;
        const auto rows = m_rows.constFind(m_sections[section].path);
        if (rows == m_rows.cend() || r < 0 || r >= rows->rows.size()) continue;
        const gitdiff::Row& row = rows->rows[r];
        if (row.kind == gitdiff::Row::HunkHeader || row.kind == gitdiff::Row::Separator) continue;
        out << row.text;
    }
    return out.join('\n');
}

QVariantMap ChangesModel::blockAt(int row) const {
    auto isChange = [this](int i) {
        const auto [section, r] = lineAt(i);
        return section >= 0 && m_rows[m_sections[section].path].rows[r].isChange();
    };
    int start = row;
    if (!isChange(start)) start = nextBlockRow(row, true);
    if (start < 0 || !isChange(start)) return {};
    while (isChange(start - 1)) --start;
    int end = start;
    while (isChange(end + 1)) ++end;
    return {{"from", start}, {"to", end}};
}

QVariantMap ChangesModel::prepareComment(int from, int to) const {
    if (from > to) std::swap(from, to);
    const auto [sa, ra] = lineAt(from);
    const auto [sb, rb] = lineAt(to);
    if (sa < 0 || sa != sb) return {};
    const QString path = m_sections[sa].path;
    const QList<gitdiff::Row>& rows = m_rows[path].rows;
    const auto range = reviewcomments::lineRange(rows, ra, rb);
    if (!range) return {};
    QStringList quote;
    for (const reviewcomments::Line& l : reviewcomments::lines(rows, *range))
        quote << (l.kind == gitdiff::Row::Added ? "+ " : l.kind == gitdiff::Row::Removed ? "- " : "  ") + l.text;
    return {{"path", path}, {"quote", quote.join('\n')}};
}

void ChangesModel::addComment(int from, int to, const QString& text) {
    if (from > to) std::swap(from, to);
    const auto [sa, ra] = lineAt(from);
    const auto [sb, rb] = lineAt(to);
    if (sa < 0 || sa != sb || text.trimmed().isEmpty()) return;
    const QString path = m_sections[sa].path;
    const QList<gitdiff::Row>& rows = m_rows[path].rows;
    const auto range = reviewcomments::lineRange(rows, ra, rb);
    if (!range) return;
    reviewcomments::Comment c;
    c.id = QString::number(m_nextCommentId++);
    c.path = path;
    c.text = text.trimmed();
    c.lines = reviewcomments::lines(rows, *range);
    c.location = reviewcomments::location(rows, *range);
    c.rows = *range;
    m_comments << c;
    rebuildItems();
    emit commentsChanged();
}

void ChangesModel::updateComment(const QString& id, const QString& text) {
    if (text.trimmed().isEmpty()) return deleteComment(id);
    for (reviewcomments::Comment& c : m_comments)
        if (c.id == id) c.text = text.trimmed();
    rebuildItems();
    emit commentsChanged();
}

void ChangesModel::deleteComment(const QString& id) {
    m_comments.removeIf([&](const reviewcomments::Comment& c) { return c.id == id; });
    rebuildItems();
    emit commentsChanged();
}

void ChangesModel::discardComments() {
    if (m_comments.isEmpty()) return;
    m_comments.clear();
    rebuildItems();
    emit commentsChanged();
}

void ChangesModel::reanchorComments() {
    for (reviewcomments::Comment& c : m_comments) {
        const auto rows = m_rows.constFind(c.path);
        if (rows == m_rows.constEnd()) c.anchor = reviewcomments::Anchor::Detached;
        else reviewcomments::reanchor(c, rows->rows);
    }
}

QVariantMap ChangesModel::sendMode() const {
    const QList<reviewcomments::AgentPane> panes = g_env.agentPanes ? g_env.agentPanes() : QList<reviewcomments::AgentPane>{};
    const auto mode = reviewcomments::SendMode::forAgents(reviewcomments::candidates(panes, m_root));
    QVariantList agents;
    for (const reviewcomments::Agent& a : mode.agents) agents << QVariantMap{{"id", a.id}, {"label", a.label}};
    QString label;
    switch (mode.kind) {
    case reviewcomments::SendMode::Copy: label = tr("Copy Comments"); break;
    case reviewcomments::SendMode::Send: label = tr("Send to %1").arg(mode.agents.first().label); break;
    case reviewcomments::SendMode::Choose: label = tr("Send to Agent"); break;
    }
    static const char* kinds[] = {"copy", "send", "choose"};
    return {{"kind", QString::fromLatin1(kinds[mode.kind])}, {"label", label}, {"agents", agents}};
}

QString ChangesModel::commentMessage() const {
    return reviewcomments::message(m_comments, shownSource().commentIntro());
}

bool ChangesModel::deliverComments(const QString& agentId) {
    if (m_comments.isEmpty()) return false;
    const QString count = reviewcomments::countText(m_comments.size());
    if (agentId.isEmpty()) {
        if (!g_env.copyToClipboard) return false;
        g_env.copyToClipboard(commentMessage());
        setNote(tr("Copied %1").arg(count));
    } else {
        if (!g_env.sendToAgent || !g_env.sendToAgent(agentId, commentMessage())) {
            setNote(tr("The comments could not be sent; they are still here."));
            return false;
        }
        setNote(tr("Sent %1").arg(count));
    }
    m_comments.clear();
    rebuildItems();
    emit commentsChanged();
    return true;
}
