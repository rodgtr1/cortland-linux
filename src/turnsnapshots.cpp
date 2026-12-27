#include "turnsnapshots.h"

#include <QDir>
#include <QDirIterator>
#include <QFile>
#include <QFileInfo>
#include <QTimeZone>
#include <QUuid>
#include <algorithm>

#include <sys/stat.h>

namespace turns {
namespace {

// Pins the patch format the parsers read regardless of user config, and keeps
// a repository's external diff or textconv driver from running.
const QStringList kPatchFlags{"--no-color", "--no-ext-diff", "--no-textconv", "--src-prefix=a/", "--dst-prefix=b/"};
const QStringList kNameStatusFlags{"--no-color", "--no-ext-diff"};

// Snapshot commits carry a fixed identity so they never fail on a machine
// without user.name / user.email configured.
const QMap<QString, QString> kIdentity{{"GIT_AUTHOR_NAME", "Cortland"},
                                       {"GIT_AUTHOR_EMAIL", "cortland@localhost"},
                                       {"GIT_COMMITTER_NAME", "Cortland"},
                                       {"GIT_COMMITTER_EMAIL", "cortland@localhost"}};

bool lessByTime(const Snapshot& a, const Snapshot& b) {
    if (a.createdAt != b.createdAt) return a.createdAt < b.createdAt;
    return a.sequence < b.sequence;
}

QString canonicalPaneId(const QString& id) {
    const QUuid uuid = QUuid::fromString(id);
    return uuid.isNull() ? QString() : uuid.toString(QUuid::WithoutBraces).toLower();
}

// A throwaway index file, removed with its lock when this goes out of scope.
struct TempIndex {
    QString path = QDir::tempPath() + QStringLiteral("/cortland-turn-index-")
                   + QUuid::createUuid().toString(QUuid::WithoutBraces);
    ~TempIndex() {
        QFile::remove(path);
        QFile::remove(path + QStringLiteral(".lock"));
    }
    QMap<QString, QString> env() const { return {{"GIT_INDEX_FILE", path}}; }
};

// Copies the index with its modification time. Git compares a file's contents
// only when its recorded time isn't older than the index's: with a newer time
// on the copy, an edit of the same size made in the second the index was
// written would pass for unchanged.
bool copyIndex(const QString& from, const QString& to) {
    // Read first: should git replace the index meanwhile, an older time only
    // makes it compare more files.
    const QDateTime written = QFileInfo(from).lastModified();
    if (!written.isValid() || !QFile::copy(from, to)) return false;
    QFile copy(to);
    return copy.open(QIODevice::ReadWrite) && copy.setFileTime(written, QFileDevice::FileModificationTime);
}

// lstat: whether `path` exists (a dangling symlink counts) and is a real directory.
bool statNoFollow(const QString& path, bool& isDirectory) {
    struct stat st {};
    if (::lstat(QFile::encodeName(path).constData(), &st) != 0) return false;
    isDirectory = S_ISDIR(st.st_mode);
    return true;
}

// Whether every non-directory inside `directory` is a created file, so
// deleting them leaves nothing but empty directories.
bool holdsOnlyCreatedFiles(const QString& directory, const QSet<QString>& created, const QString& root) {
    const QString absolute = root + '/' + directory;
    // QDirIterator does not follow symlinked directories without FollowSymlinks.
    QDirIterator it(absolute, QDir::AllEntries | QDir::NoDotAndDotDot | QDir::Hidden | QDir::System,
                    QDirIterator::Subdirectories);
    while (it.hasNext()) {
        const QString path = it.next();
        bool isDir = false;
        if (statNoFollow(path, isDir) && isDir) continue;
        if (!created.contains(directory + '/' + path.mid(absolute.size() + 1))) return false;
    }
    return true;
}

QStringList splitNul(const QString& output) { return output.split(QChar(0), Qt::SkipEmptyParts); }

QStringList parents(const QString& path) {
    QStringList out;
    QStringList parts = path.split('/', Qt::SkipEmptyParts);
    parts.removeLast();
    while (!parts.isEmpty()) {
        out << parts.join('/');
        parts.removeLast();
    }
    return out;
}

} // namespace

// MARK: - Turn rules

bool startsTurn(AgentState previous, AgentState next, bool hookAuthoritative) {
    return hookAuthoritative && next == AgentState::Working
           && (previous == AgentState::Done || previous == AgentState::Idle);
}

bool isSessionStart(AgentState previous) { return previous == AgentState::Idle; }

std::optional<Snapshot> turnSnapshot(const QList<Snapshot>& snapshots, const QString& followedPane,
                                     const QSet<QString>& tabPanes, const QSet<QString>& workingPanes) {
    if (!workingPanes.contains(followedPane)) {
        // Each working pane's current turn (its newest snapshot), then the
        // one that began first.
        QSet<QString> seen;
        std::optional<Snapshot> first;
        for (auto it = snapshots.rbegin(); it != snapshots.rend(); ++it) {
            if (!workingPanes.contains(it->paneId) || seen.contains(it->paneId)) continue;
            seen.insert(it->paneId);
            if (!first || it->createdAt < first->createdAt) first = *it;
        }
        if (first) return first;
    }
    if (!followedPane.isEmpty())
        for (auto it = snapshots.rbegin(); it != snapshots.rend(); ++it)
            if (it->paneId == followedPane) return *it;
    for (auto it = snapshots.rbegin(); it != snapshots.rend(); ++it)
        if (tabPanes.contains(it->paneId)) return *it;
    if (snapshots.isEmpty()) return std::nullopt;
    return snapshots.last();
}

std::optional<Snapshot> sessionSnapshot(const QList<Snapshot>& snapshots, const QString& followedPane,
                                        const QSet<QString>& tabPanes, const QSet<QString>& workingPanes) {
    const auto turn = turnSnapshot(snapshots, followedPane, tabPanes, workingPanes);
    if (!turn) return std::nullopt;
    std::optional<Snapshot> first, lastStart;
    for (const Snapshot& s : snapshots) {
        if (s.paneId != turn->paneId) continue;
        if (!first) first = s;
        if (s.isSessionStart) lastStart = s;
    }
    return lastStart ? lastStart : first;
}

std::optional<Snapshot> currentTurnSnapshot(const QDateTime& turnStartedAt, const QList<Snapshot>& paneSnapshots) {
    if (!turnStartedAt.isValid() || paneSnapshots.isEmpty()) return std::nullopt;
    if (paneSnapshots.last().createdAt < turnStartedAt) return std::nullopt;
    return paneSnapshots.last();
}

std::optional<Snapshot> finishedTurnToShow(AgentState previous, AgentState next, const QDateTime& turnStartedAt,
                                           const QList<Snapshot>& paneSnapshots,
                                           const std::function<int(const Snapshot&)>& changeCount) {
    // A turn can end straight from needs-input (a denied permission prompt).
    if (next != AgentState::Done || (previous != AgentState::Working && previous != AgentState::Ready))
        return std::nullopt;
    const auto snapshot = currentTurnSnapshot(turnStartedAt, paneSnapshots);
    if (!snapshot) return std::nullopt;
    return changeCount(*snapshot) > 0 ? snapshot : std::nullopt;
}

QList<Snapshot> snapshotsToPrune(const QList<Snapshot>& snapshots, int keeping) {
    QList<Snapshot> sorted = snapshots;
    std::stable_sort(sorted.begin(), sorted.end(), lessByTime);
    return sorted.mid(0, std::max<qsizetype>(0, sorted.size() - keeping));
}

// MARK: - Pure helpers

QString refName(const QString& paneId, int sequence) {
    return kRefPrefix + paneId.toLower() + '/' + QString::number(sequence);
}

std::optional<std::pair<QString, int>> parseRefName(const QString& ref) {
    if (!ref.startsWith(kRefPrefix)) return std::nullopt;
    const QStringList parts = ref.mid(kRefPrefix.size()).split('/', Qt::SkipEmptyParts);
    if (parts.size() != 2) return std::nullopt;
    const QString pane = canonicalPaneId(parts[0]);
    bool ok = false;
    const int sequence = parts[1].toInt(&ok);
    if (pane.isEmpty() || !ok) return std::nullopt;
    return std::make_pair(pane, sequence);
}

QString commitMessage(const QString& paneId, int sequence, const QString& head, const QDateTime& createdAt,
                      bool isSessionStart) {
    QString message = QStringLiteral(
                          "Cortland turn snapshot\n\nCortland-Pane: %1\nCortland-Sequence: %2\nCortland-Head: %3\n"
                          "Cortland-Created: %4")
                          .arg(paneId.toLower())
                          .arg(sequence)
                          .arg(head.isEmpty() ? QStringLiteral("none") : head)
                          .arg(QString::number(double(createdAt.toMSecsSinceEpoch()) / 1000.0, 'f', 6));
    if (isSessionStart) message += QStringLiteral("\nCortland-Session-Start: true");
    return message;
}

std::optional<Metadata> parseMetadata(const QString& message) {
    QHash<QString, QString> fields;
    for (const QString& line : message.split('\n', Qt::SkipEmptyParts)) {
        const int colon = line.indexOf(':');
        if (colon < 0) continue;
        fields.insert(line.left(colon).trimmed(), line.mid(colon + 1).trimmed());
    }
    Metadata m;
    m.paneId = canonicalPaneId(fields.value("Cortland-Pane"));
    bool okSequence = false, okCreated = false;
    m.sequence = fields.value("Cortland-Sequence").toInt(&okSequence);
    const double created = fields.value("Cortland-Created").toDouble(&okCreated);
    if (m.paneId.isEmpty() || !okSequence || !okCreated || !fields.contains("Cortland-Head")) return std::nullopt;
    const QString head = fields.value("Cortland-Head");
    m.head = head == QStringLiteral("none") ? QString() : head;
    m.createdAt = QDateTime::fromMSecsSinceEpoch(qRound64(created * 1000.0), QTimeZone::UTC);
    m.isSessionStart = fields.value("Cortland-Session-Start") == QStringLiteral("true");
    return m;
}

QList<Snapshot> parseSnapshotList(const QString& output) {
    QList<Snapshot> snapshots;
    for (const QString& record : output.split(QChar(0x1E), Qt::SkipEmptyParts)) {
        const int a = record.indexOf(QChar(0x1F));
        const int b = a < 0 ? -1 : record.indexOf(QChar(0x1F), a + 1);
        if (b < 0) continue;
        const QString ref = record.left(a).trimmed();
        const auto parsed = parseRefName(ref);
        if (!parsed) continue;
        const auto metadata = parseMetadata(record.mid(b + 1));
        if (!metadata) continue;
        Snapshot s;
        s.paneId = parsed->first;
        s.sequence = parsed->second;
        s.refName = ref;
        s.commit = record.mid(a + 1, b - a - 1).trimmed();
        s.head = metadata->head;
        s.createdAt = metadata->createdAt;
        s.isSessionStart = metadata->isSessionStart;
        snapshots << s;
    }
    std::stable_sort(snapshots.begin(), snapshots.end(), lessByTime);
    return snapshots;
}

QStringList skipOrAssumeUnchangedPaths(const QString& lsFilesOutput) {
    QStringList out;
    for (const QString& entry : splitNul(lsFilesOutput)) {
        if (entry.size() <= 2) continue;
        const QChar tag = entry[0];
        if (tag.isLower() || tag == 'S') out << entry.mid(2);
    }
    return out;
}

QSet<QString> createdPathsInTheWay(const QStringList& created, const QStringList& restored) {
    const QSet<QString> restoredSet(restored.begin(), restored.end());
    QSet<QString> restoredDirectories;
    for (const QString& path : restored)
        for (const QString& parent : parents(path)) restoredDirectories.insert(parent);
    QSet<QString> out;
    for (const QString& path : created) {
        if (restoredDirectories.contains(path)) {
            out.insert(path);
            continue;
        }
        for (const QString& parent : parents(path))
            if (restoredSet.contains(parent)) {
                out.insert(path);
                break;
            }
    }
    return out;
}

std::optional<RestoreBlocker> restoreBlocker(const QStringList& restored, const QStringList& created,
                                             const QString& repositoryRoot) {
    const QString root = QDir::cleanPath(repositoryRoot);
    const QSet<QString> createdSet(created.begin(), created.end());
    QSet<QString> checked;
    for (const QString& path : restored) {
        const QStringList parts = path.split('/', Qt::SkipEmptyParts);
        for (int depth = 0; depth < parts.size(); ++depth) {
            const QString prefix = parts.mid(0, depth + 1).join('/');
            if (checked.contains(prefix)) continue;
            checked.insert(prefix);
            bool isDirectory = false;
            if (!statNoFollow(root + '/' + prefix, isDirectory)) break;
            if (depth < parts.size() - 1) {
                if (isDirectory) continue;
                if (!createdSet.contains(prefix)) return RestoreBlocker{prefix, false};
                break;
            }
            if (isDirectory && !holdsOnlyCreatedFiles(prefix, createdSet, root)) return RestoreBlocker{prefix, true};
        }
    }
    return std::nullopt;
}

// MARK: - Service

SnapshotService::SnapshotService(git::Runner runner, int checkoutBatchSize)
    : m_runner(runner ? std::move(runner) : git::Runner(git::runGit)), m_batchSize(std::max(1, checkoutBatchSize)) {}

QString SnapshotService::markKey(const QString& paneId, const QString& root) {
    const QString canonical = QFileInfo(root).canonicalFilePath();
    return (canonical.isEmpty() ? QDir::cleanPath(root) : canonical) + '\n' + paneId.toLower();
}

void SnapshotService::markRewindUpdateTurn(const QString& paneId, const QString& root) {
    QMutexLocker lock(&m_marksLock);
    m_rewindUpdateTurns.insert(markKey(paneId, root));
}

void SnapshotService::clearRewindUpdateTurn(const QString& paneId, const QString& root) {
    QMutexLocker lock(&m_marksLock);
    m_rewindUpdateTurns.remove(markKey(paneId, root));
}

bool SnapshotService::consumeRewindUpdateTurn(const QString& paneId, const QString& root) {
    QMutexLocker lock(&m_marksLock);
    return m_rewindUpdateTurns.remove(markKey(paneId, root));
}

git::ProcessResult SnapshotService::runGit(const QString& root, const QStringList& args,
                                           const QMap<QString, QString>& env) const {
    git::RunOptions o;
    o.env = env;
    // Nothing here refreshes or locks the real index the agent is about to
    // `git add` into, and internal temp-index operations never run repo hooks
    // (such as .githooks/post-index-change).
    o.optionalLocks = false;
    o.env.insert(QStringLiteral("GIT_CONFIG_COUNT"), QStringLiteral("1"));
    o.env.insert(QStringLiteral("GIT_CONFIG_KEY_0"), QStringLiteral("core.hooksPath"));
    o.env.insert(QStringLiteral("GIT_CONFIG_VALUE_0"), QStringLiteral("/dev/null"));
    return m_runner(root, args, o);
}

git::Result<QString> SnapshotService::gitOut(const QString& root, const QStringList& args,
                                          const QMap<QString, QString>& env, bool trimmed) const {
    const git::ProcessResult r = runGit(root, args, env);
    if (!r.succeeded()) return git::Result<QString>::failure(git::failureOf(args, r));
    return git::Result<QString>::success(trimmed ? r.out().trimmed() : r.out());
}

git::Result<QString> SnapshotService::currentHead(const QString& root) const {
    const git::ProcessResult r = runGit(root, {"rev-parse", "--verify", "--quiet", "HEAD^{commit}"});
    if (!r.started || r.timedOut) return git::Result<QString>::failure(git::failureOf({"rev-parse"}, r));
    // An unborn HEAD is an answer: the repository has no commits yet.
    return git::Result<QString>::success(r.succeeded() ? r.out().trimmed() : QString());
}

git::Result<QStringList> SnapshotService::recordNestedCommits(const QString& root, const QMap<QString, QString>& index) const {
    using R = git::Result<QStringList>;
    const auto entries = gitOut(root, {"ls-files", "-s", "-z"}, index, false);
    if (!entries.ok()) return R::failure(entries.error);
    QStringList except;
    for (const QString& entry : splitNul(*entries)) {
        // "<mode> <id> <stage>\t<path>"
        if (!entry.startsWith(QLatin1String("160000 "))) continue;
        const QString path = entry.section('\t', 1), absolute = root + '/' + path;
        const QFileInfo there(absolute);
        if (there.isDir() && !there.isSymLink()) {
            except << ":(exclude,top,literal)" + path;
            // An empty first line: it's a repository of its own, not a plain
            // folder of this one. Without a commit it stays as it was.
            const git::ProcessResult head = runGit(absolute, {"rev-parse", "--show-cdup", "HEAD"});
            if (!head.succeeded() || !head.out().startsWith('\n')) continue;
            const auto set = gitOut(root, {"update-index", "--cacheinfo", "160000," + head.out().trimmed() + ',' + path}, index);
            if (!set.ok()) return R::failure(set.error);
        } else if (const auto gone = gitOut(root, {"update-index", "--force-remove", "--", path}, index); !gone.ok()) {
            return R::failure(gone.error);
        }
    }
    return R::success(except);
}

git::Result<QString> SnapshotService::writeWorkingTree(const QString& root) const {
    using R = git::Result<QString>;
    // The real index, resolved through git so a linked worktree's own index is found.
    const auto indexPath = gitOut(root, {"rev-parse", "--git-path", "index"});
    if (!indexPath.ok()) return indexPath;
    const QString realIndex = indexPath->startsWith('/') ? *indexPath : root + '/' + *indexPath;

    TempIndex temp;
    // Seeding from the real index keeps `add -A` fast: unchanged files keep
    // their cached stat data and are not rehashed. A repository that never
    // staged anything has no index yet, and git builds one from scratch.
    if (QFileInfo::exists(realIndex) && !copyIndex(realIndex, temp.path))
        return R::failure(git::Error::io(QStringLiteral("Could not copy the index to %1.").arg(temp.path)));

    // The copy keeps skip-worktree and assume-unchanged bits, and `add -A`
    // skips those entries, so the tree would hold the index version instead
    // of the local edit. Clear them in the temporary index only.
    const auto listed = gitOut(root, {"ls-files", "-v", "-z"}, temp.env(), false);
    if (!listed.ok()) return listed;
    const QStringList flagged = skipOrAssumeUnchangedPaths(*listed);
    // update-index applies only the first of these flags per call, so each
    // runs on its own; a path without that bit is left as it is.
    for (const QString& flag : {QStringLiteral("--no-skip-worktree"), QStringLiteral("--no-assume-unchanged")}) {
        for (int start = 0; start < flagged.size(); start += m_batchSize) {
            const auto done = gitOut(root, QStringList{"update-index", flag, "--"} + flagged.mid(start, m_batchSize), temp.env());
            if (!done.ok()) return done;
        }
    }
    QStringList addArgs{"add", "-A"};
    if (gitguard::isSandboxed(root)) {
        const auto nested = recordNestedCommits(root, temp.env());
        if (!nested.ok()) return R::failure(nested.error);
        if (!nested->isEmpty()) addArgs << "--" << "." << *nested;
    }
    const auto added = gitOut(root, addArgs, temp.env());
    if (!added.ok()) return added;
    return gitOut(root, {"write-tree"}, temp.env());
}

git::Result<std::optional<Snapshot>> SnapshotService::snapshotTurn(const QString& paneId, const QString& workingDirectory,
                                                                   bool isSessionStart) {
    using R = git::Result<std::optional<Snapshot>>;
    const QString root = git::Service(m_runner).repositoryRoot(workingDirectory);
    if (root.isEmpty()) return R::success(std::nullopt);
    const auto snapshot = takeSnapshot(paneId, root, isSessionStart);
    if (!snapshot.ok()) return R::failure(snapshot.error);
    return R::success(*snapshot);
}

git::Result<Snapshot> SnapshotService::takeSnapshot(const QString& paneId, const QString& root, bool isSessionStart) {
    using R = git::Result<Snapshot>;
    const QString pane = canonicalPaneId(paneId);
    if (pane.isEmpty()) return R::failure(git::Error::invalid(QStringLiteral("Pane id %1 is not a UUID.").arg(paneId)));
    QMutexLocker lock(&m_writeLock);

    const auto tree = writeWorkingTree(root);
    if (!tree.ok()) return R::failure(tree.error);
    const auto head = currentHead(root);
    if (!head.ok()) return R::failure(head.error);
    const auto existing = list(root, pane);
    if (!existing.ok()) return R::failure(existing.error);
    int sequence = 0;
    for (const Snapshot& s : *existing) sequence = std::max(sequence, s.sequence);
    ++sequence;

    const QDateTime createdAt = QDateTime::currentDateTimeUtc();
    const QString message = commitMessage(pane, sequence, *head, createdAt, isSessionStart);
    // A signing config (commit.gpgSign) would make every snapshot wait on a
    // pinentry; these commits are private bookkeeping, never pushed.
    QStringList commitArgs{"-c", "commit.gpgSign=false", "commit-tree", *tree, "-m", message};
    if (!head->isEmpty()) commitArgs << "-p" << *head;
    const auto commit = gitOut(root, commitArgs, kIdentity);
    if (!commit.ok()) return R::failure(commit.error);

    const QString ref = refName(pane, sequence);
    // The empty old value makes update-ref refuse to overwrite an existing ref.
    const auto updated = gitOut(root, {"update-ref", ref, *commit, ""});
    if (!updated.ok()) return R::failure(updated.error);

    const auto pruned = pruneLocked(root);
    if (!pruned.ok()) return R::failure(pruned.error);
    // The tree has moved on, so a rewind from before this turn has nothing
    // worth undoing to (deleting a missing ref succeeds). The one turn a
    // rewind update prompt starts is not the tree moving on.
    if (!consumeRewindUpdateTurn(pane, root)) {
        const auto deleted = gitOut(root, {"update-ref", "-d", kRewindUndoRef});
        if (!deleted.ok()) return R::failure(deleted.error);
    }

    Snapshot s;
    s.paneId = pane;
    s.sequence = sequence;
    s.refName = ref;
    s.commit = *commit;
    s.head = *head;
    s.createdAt = parseMetadata(message).value_or(Metadata{}).createdAt;
    s.isSessionStart = isSessionStart;
    return R::success(s);
}

git::Result<QList<Snapshot>> SnapshotService::list(const QString& root, const QString& paneId) const {
    const QString prefix = paneId.isEmpty() ? kRefPrefix : kRefPrefix + paneId.toLower() + '/';
    const auto output = gitOut(root, {"for-each-ref", "--format=%(refname)%1f%(objectname)%1f%(contents)%1e", prefix}, {}, false);
    if (!output.ok()) return git::Result<QList<Snapshot>>::failure(output.error);
    return git::Result<QList<Snapshot>>::success(parseSnapshotList(*output));
}

git::Result<QList<Change>> SnapshotService::changesSinceSnapshot(const QString& commit, const QString& root) const {
    using R = git::Result<QList<Change>>;
    TempIndex temp;
    const auto read = gitOut(root, {"read-tree", commit}, temp.env());
    if (!read.ok()) return R::failure(read.error);
    // read-tree leaves no stat data, so record it once: the diffs below then
    // skip unchanged files without rehashing each one. It exits non-zero when
    // files differ, which is the expected case.
    const git::ProcessResult refresh = runGit(root, {"update-index", "-q", "--refresh"}, temp.env());
    if (!refresh.started || refresh.timedOut) return R::failure(git::failureOf({"update-index"}, refresh));

    // Never into a nested repository where a sandboxed agent works: its own
    // config names what git runs there. A changed commit still shows.
    const QStringList outside = gitguard::isSandboxed(root) ? QStringList{"--ignore-submodules=dirty"} : QStringList();
    const auto nameStatus = gitOut(root, QStringList{"diff"} + kNameStatusFlags + outside + QStringList{"--no-renames", "--name-status"},
                                temp.env(), false);
    if (!nameStatus.ok()) return R::failure(nameStatus.error);
    const auto patches = gitOut(root, QStringList{"diff"} + kPatchFlags + outside + QStringList{"--no-renames"}, temp.env(), false);
    if (!patches.ok()) return R::failure(patches.error);
    const QHash<QString, QString> byPath = git::splitDiffByFile(*patches);

    QList<Change> changes;
    for (const git::BranchDiffEntry& e : git::parseNameStatusOutput(*nameStatus))
        changes << Change{e.path, e.status == 'D' ? git::FileStatus::Deleted : git::FileStatus::Modified,
                          byPath.value(e.path, QStringLiteral("No changes"))};

    const auto created = gitOut(root, {"ls-files", "-z", "--others", "--exclude-standard"}, temp.env(), false);
    if (!created.ok()) return R::failure(created.error);
    const git::Service service(m_runner);
    for (const QString& path : splitNul(*created)) {
        const auto diff = service.untrackedFileDiff(path, root);
        changes << Change{path, git::FileStatus::Added, diff.ok() ? *diff : QStringLiteral("No changes")};
    }
    std::stable_sort(changes.begin(), changes.end(), [](const Change& a, const Change& b) { return a.path < b.path; });
    return R::success(changes);
}

git::VoidResult SnapshotService::dropUnchangedFiltered(QList<Change>& changes, const QString& commit, const QString& root) const {
    QStringList modified;
    for (const Change& c : changes)
        if (c.status == git::FileStatus::Modified) modified << c.path;
    const auto filtered = gitguard::filteredFiles(root, modified, commit);
    if (!filtered || filtered->isEmpty()) return git::succeeded();
    const auto now = writeWorkingTree(root);
    if (!now.ok()) return git::VoidResult::failure(now.error);
    const auto listed = gitOut(root, {"diff-tree", "-r", "-z", "--name-only", "--no-renames", commit, *now}, {}, false);
    if (!listed.ok()) return git::VoidResult::failure(listed.error);
    const QStringList differ = splitNul(*listed);
    changes.removeIf([&](const Change& c) {
        return c.status == git::FileStatus::Modified && filtered->contains(c.path) && !differ.contains(c.path);
    });
    return git::succeeded();
}

git::VoidResult SnapshotService::checkRestoreIsUnblocked(const QList<Change>& changes, const QString& commit,
                                                         const QString& root) const {
    QStringList restored, created;
    for (const Change& c : changes) {
        if (c.status != git::FileStatus::Added) restored << c.path;
        else if (!c.path.endsWith('/')) created << c.path;
    }
    // checkout-index -f would otherwise remove the obstacle, ignored files and all.
    if (const auto blocker = restoreBlocker(restored, created, root)) {
        git::Error e;
        e.kind = git::Error::RestoreBlocked;
        e.path = blocker->path;
        e.isDirectory = blocker->isDirectory;
        return git::VoidResult::failure(e);
    }
    // Nor can a file be put back as it was with its filter off, whether the
    // snapshot's .gitattributes name it or the ones there now.
    const auto filtered = gitguard::filteredFiles(root, restored, commit);
    if (!filtered) {
        const QString why = gitguard::forCommand(root, {"checkout-index"}).refusal;
        return git::VoidResult::failure(git::Error::io(
            why.isEmpty() ? QStringLiteral("Couldn't tell which git filters the files use. Nothing was changed.") : why));
    }
    if (!filtered->isEmpty()) return git::VoidResult::failure(git::Error::io(gitguard::filesRefusal(*filtered)));
    return git::succeeded();
}

namespace {

// Deletes one created file, then each directory up to the root it leaves empty.
git::VoidResult deleteCreatedFile(const QString& path, const QString& root) {
    const QString absolute = root + '/' + path;
    bool isDirectory = false;
    if (statNoFollow(absolute, isDirectory)) {
        const bool removed = isDirectory ? QDir(absolute).removeRecursively() : QFile::remove(absolute);
        if (!removed) return git::VoidResult::failure(git::Error::io(QStringLiteral("Could not delete %1.").arg(path)));
    }
    QString directory = QFileInfo(absolute).absolutePath();
    while (directory.size() > root.size() && directory.startsWith(root + '/')) {
        QDir d(directory);
        if (!d.isEmpty(QDir::AllEntries | QDir::NoDotAndDotDot | QDir::Hidden | QDir::System)) break;
        if (!QDir().rmdir(directory)) break;
        directory = QFileInfo(directory).absolutePath();
    }
    return git::succeeded();
}

} // namespace

git::Result<QSet<QString>> SnapshotService::restoreWorkingTree(const QList<Change>& changes, const QString& commit,
                                                               const QString& rootPath) const {
    using R = git::Result<QSet<QString>>;
    const QString root = QDir::cleanPath(rootPath);
    QStringList restored, created;
    for (const Change& c : changes) {
        if (c.status != git::FileStatus::Added) restored << c.path;
        // `ls-files --others` names a nested repository as `dir/`: a whole
        // repository, not a file this turn created, so it stays.
        else if (!c.path.endsWith('/')) created << c.path;
    }
    const QSet<QString> inTheWay = createdPathsInTheWay(created, restored);

    // Created files go after the restore, so a git failure leaves them; only
    // one standing where a restored path goes is removed first.
    for (const QString& path : created)
        if (inTheWay.contains(path))
            if (auto done = deleteCreatedFile(path, root); !done.ok()) return R::failure(done.error);

    // nullopt: every created path goes, since no ignore file changed back.
    std::optional<QSet<QString>> stillUntracked;
    if (!restored.isEmpty()) {
        TempIndex temp;
        const auto read = gitOut(root, {"read-tree", commit}, temp.env());
        if (!read.ok()) return R::failure(read.error);
        // checkout-index writes each file with the snapshot's content and mode.
        for (int start = 0; start < restored.size(); start += m_batchSize) {
            const auto done = gitOut(root, QStringList{"checkout-index", "-f", "--"} + restored.mid(start, m_batchSize), temp.env());
            if (!done.ok()) return R::failure(done.error);
        }
        // "Created" was judged by the ignore rules as they are now; ask again
        // under the snapshot's rules, now restored, so a turn that dropped a
        // .gitignore line does not cost a file that predates it.
        const auto others = gitOut(root, {"ls-files", "-z", "--others", "--exclude-standard"}, temp.env(), false);
        if (!others.ok()) return R::failure(others.error);
        const QStringList list = splitNul(*others);
        stillUntracked = QSet<QString>(list.begin(), list.end());
    }

    QSet<QString> kept;
    for (const QString& path : created) {
        if (inTheWay.contains(path)) continue;
        if (stillUntracked && !stillUntracked->contains(path)) {
            kept.insert(path);
            continue;
        }
        if (auto done = deleteCreatedFile(path, root); !done.ok()) return R::failure(done.error);
    }
    return R::success(kept);
}

git::Result<QList<Change>> SnapshotService::rewind(const QString& commit, const QString& root) {
    using R = git::Result<QList<Change>>;
    QMutexLocker lock(&m_writeLock);
    auto changes = changesSinceSnapshot(commit, root);
    if (!changes.ok()) return changes;
    if (auto dropped = dropUnchangedFiltered(*changes, commit, root); !dropped.ok()) return R::failure(dropped.error);
    if (auto unblocked = checkRestoreIsUnblocked(*changes, commit, root); !unblocked.ok()) return R::failure(unblocked.error);

    // Save the tree as it is now, replacing any earlier undo, before touching it.
    const auto tree = writeWorkingTree(root);
    if (!tree.ok()) return R::failure(tree.error);
    const auto head = currentHead(root);
    if (!head.ok()) return R::failure(head.error);
    QStringList commitArgs{"-c", "commit.gpgSign=false", "commit-tree", *tree, "-m", "Cortland rewind undo"};
    if (!head->isEmpty()) commitArgs << "-p" << *head;
    const auto undo = gitOut(root, commitArgs, kIdentity);
    if (!undo.ok()) return R::failure(undo.error);
    if (auto saved = gitOut(root, {"update-ref", kRewindUndoRef, *undo}); !saved.ok()) return R::failure(saved.error);

    const auto kept = restoreWorkingTree(*changes, commit, root);
    if (!kept.ok()) return R::failure(kept.error);
    QList<Change> reverted;
    for (const Change& c : *changes)
        if (!kept->contains(c.path)) reverted << c;
    return R::success(reverted);
}

git::VoidResult SnapshotService::undoRewind(const QString& root) {
    QMutexLocker lock(&m_writeLock);
    const auto undo = rewindUndoCommit(root);
    if (!undo.ok()) return git::VoidResult::failure(undo.error);
    if (!undo->has_value()) {
        git::Error e;
        e.kind = git::Error::NoRewindUndo;
        return git::VoidResult::failure(e);
    }
    const QString commit = **undo;
    auto changes = changesSinceSnapshot(commit, root);
    if (!changes.ok()) return git::VoidResult::failure(changes.error);
    if (auto dropped = dropUnchangedFiltered(*changes, commit, root); !dropped.ok()) return dropped;
    if (auto unblocked = checkRestoreIsUnblocked(*changes, commit, root); !unblocked.ok()) return unblocked;
    if (auto restored = restoreWorkingTree(*changes, commit, root); !restored.ok())
        return git::VoidResult::failure(restored.error);
    if (auto deleted = gitOut(root, {"update-ref", "-d", kRewindUndoRef, commit}); !deleted.ok())
        return git::VoidResult::failure(deleted.error);
    return git::succeeded();
}

git::Result<std::optional<QString>> SnapshotService::rewindUndoCommit(const QString& root) const {
    using R = git::Result<std::optional<QString>>;
    const git::ProcessResult r = runGit(root, {"rev-parse", "--verify", "--quiet", kRewindUndoRef + "^{commit}"});
    if (!r.started || r.timedOut) return R::failure(git::failureOf({"rev-parse"}, r));
    const QString sha = r.out().trimmed();
    if (r.succeeded() && !sha.isEmpty()) return R::success(sha);
    return R::success(std::nullopt);
}

git::VoidResult SnapshotService::prune(const QString& root) {
    QMutexLocker lock(&m_writeLock);
    return pruneLocked(root);
}

git::VoidResult SnapshotService::pruneLocked(const QString& root) {
    const auto snapshots = list(root);
    if (!snapshots.ok()) return git::VoidResult::failure(snapshots.error);
    for (const Snapshot& s : snapshotsToPrune(*snapshots, kRetainedCount))
        if (auto deleted = gitOut(root, {"update-ref", "-d", s.refName, s.commit}); !deleted.ok())
            return git::VoidResult::failure(deleted.error);
    return git::succeeded();
}

// MARK: - ChangedFilesStore

ChangedFilesStore::Update ChangedFilesStore::update(AgentState previous, AgentState next) {
    switch (next) {
    case AgentState::Idle: return Update::Remove;
    case AgentState::Working:
        return previous == AgentState::Done || previous == AgentState::Idle ? Update::Remove : Update::None;
    case AgentState::Ready:
    case AgentState::Done: return Update::Recompute;
    }
    return Update::None;
}

void ChangedFilesStore::land(const PaneTurnFiles& result, const QString& paneId, AgentState currentState,
                             const QDateTime& currentTurnStartedAt) {
    if (currentState != AgentState::Ready && currentState != AgentState::Done) return;
    if (currentTurnStartedAt != result.turnStartedAt) return;
    m_entries.insert(paneId, result);
}

void ChangedFilesStore::keepOnly(const QSet<QString>& paneIds) {
    for (auto it = m_entries.begin(); it != m_entries.end();)
        it = paneIds.contains(it.key()) ? std::next(it) : m_entries.erase(it);
}

PaneTurnFiles ChangedFilesStore::compute(const QString& paneId, const QString& workingDirectory,
                                         const QDateTime& turnStartedAt, const QDateTime& finishedAt,
                                         const SnapshotService& service, const git::Service& gitService) {
    PaneTurnFiles out;
    out.finishedAt = finishedAt;
    out.turnStartedAt = turnStartedAt;
    out.repositoryRoot = gitService.repositoryRoot(workingDirectory);
    if (out.repositoryRoot.isEmpty()) return out;
    const auto snapshots = service.list(out.repositoryRoot, paneId);
    if (!snapshots.ok()) {
        out.error = snapshots.error.message();
        return out;
    }
    const auto snapshot = currentTurnSnapshot(turnStartedAt, *snapshots);
    if (!snapshot) return out;
    const auto changes = service.changesSinceSnapshot(snapshot->commit, out.repositoryRoot);
    if (!changes.ok()) {
        out.error = changes.error.message();
        return out;
    }
    for (const Change& c : *changes) out.files << ChangedFile{out.repositoryRoot, c.path, c.status};
    return out;
}

AgentRowFiles AgentRowFiles::make(const QStringList& paneIds, const ChangedFilesStore& store) {
    QSet<QString> paths;
    const PaneTurnFiles* latest = nullptr;
    QString latestPane;
    for (const QString& id : paneIds) {
        const auto it = store.entries().constFind(id);
        if (it == store.entries().constEnd() || it->files.isEmpty()) continue;
        for (const ChangedFile& f : it->files) paths.insert(f.absolutePath());
        if (!latest || latest->finishedAt < it->finishedAt) {
            latest = &*it;
            latestPane = id;
        }
    }
    if (!latest) return {};
    return {int(paths.size()), latestPane, latest->repositoryRoot};
}

git::Result<QStringList> paneChangedFiles(const SnapshotService& service, const QString& root, const QString& paneId) {
    using R = git::Result<QStringList>;
    const auto snapshots = service.list(root, paneId);
    if (!snapshots.ok()) return R::failure(snapshots.error);
    const QString base = snapshots->isEmpty() ? QStringLiteral("HEAD") : snapshots->first().commit;
    const auto changes = service.changesSinceSnapshot(base, root);
    if (!changes.ok()) return R::failure(changes.error);
    QStringList out;
    for (const Change& c : *changes) out << c.path;
    out.sort();
    out.removeDuplicates();
    return R::success(out);
}

} // namespace turns
