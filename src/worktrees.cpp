#include "worktrees.h"

#include <QCoreApplication>

#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QFutureWatcher>
#include <QPointer>
#include <QProcess>
#include <QSet>
#include <QtConcurrent/QtConcurrentRun>

namespace worktree {
namespace {

struct Git {
    bool ok = false;
    QString out;
    QString err;
};

Git git(const QString& directory, const QStringList& args, int timeoutMs = 30 * 60 * 1000) {
    QProcess p;
    p.setWorkingDirectory(directory);
    // Plain, untranslated output, and never a prompt that would hang us.
    QProcessEnvironment env = QProcessEnvironment::systemEnvironment();
    env.insert("LC_ALL", "C");
    env.insert("GIT_TERMINAL_PROMPT", "0");
    p.setProcessEnvironment(env);
    p.start("git", QStringList{"-c", "color.ui=never"} + args);
    if (!p.waitForFinished(timeoutMs)) {
        p.kill();
        p.waitForFinished(1000);
        return {false, {}, QStringLiteral("git timed out")};
    }
    return {p.exitStatus() == QProcess::NormalExit && p.exitCode() == 0, QString::fromUtf8(p.readAllStandardOutput()),
            QString::fromUtf8(p.readAllStandardError())};
}

QStringList untracked(const QString& root, const QString& excludeArg) {
    const Git g = git(root, {"ls-files", "-z", "--others", "--ignored", excludeArg});
    if (!g.ok) return {};
    return g.out.split(QChar(0), Qt::SkipEmptyParts);
}

// A fresh checkout leaves out gitignored files (.env, local caches). Like
// `claude --worktree`, copy those a .worktreeinclude at the repo root names,
// but only ones git ignores, so tracked files are never duplicated.
void copyIncluded(const QString& root, const QString& worktreePath) {
    const QString includeFile = root + "/.worktreeinclude";
    if (!QFileInfo::exists(includeFile)) return;
    const QStringList matched = untracked(root, "--exclude-from=" + includeFile);
    if (matched.isEmpty()) return;
    const QStringList ignoredList = untracked(root, "--exclude-standard");
    const QSet<QString> ignored(ignoredList.begin(), ignoredList.end());
    for (const QString& rel : matched) {
        if (!ignored.contains(rel)) continue;
        const QString to = worktreePath + "/" + rel;
        if (QFileInfo::exists(to)) continue;  // never clobber the checkout
        QDir().mkpath(QFileInfo(to).absolutePath());
        QFile::copy(root + "/" + rel, to);
    }
}

QString trimmedOr(const QString& s, const QString& fallback) {
    const QString t = s.trimmed();
    return t.isEmpty() ? fallback : t;
}

} // namespace

QString repositoryRoot(const QString& directory) {
    if (directory.isEmpty() || !QFileInfo(directory).isDir()) return {};
    const Git g = git(directory, {"rev-parse", "--show-toplevel"}, 10000);
    return g.ok ? g.out.trimmed() : QString();
}

bool isValidBranchName(const QString& b) {
    if (b.isEmpty() || b.size() > 255 || b.startsWith('-')) return false;
    if (b.startsWith('/') || b.endsWith('/') || b.contains("//") || b.contains("..")) return false;
    for (const QChar c : b)
        if (c.unicode() < 0x20 || c == ' ' || c.unicode() == 0x7f || QStringLiteral("~^:?*[\\").contains(c)) return false;
    return true;
}

QList<Info> parsePorcelain(const QString& output) {
    QList<Info> out;
    Info cur;
    bool have = false;
    auto flush = [&] {
        if (have) out << cur;
        cur = Info{};
        have = false;
    };
    for (const QString& line : output.split('\n')) {
        if (line.startsWith("worktree ")) {
            flush();
            cur.path = line.mid(9);
            have = true;
        } else if (line.startsWith("HEAD ")) {
            cur.head = line.mid(5);
        } else if (line.startsWith("branch ")) {
            cur.branch = line.mid(7);
            if (cur.branch.startsWith("refs/heads/")) cur.branch = cur.branch.mid(11);
        } else if (line == "detached") {
            cur.detached = true;
        } else if (line == "bare") {
            cur.bare = true;
        } else if (line == "locked" || line.startsWith("locked ")) {
            cur.locked = true;
        } else if (line.isEmpty()) {
            flush();
        }
    }
    flush();
    return out;
}

QString pathForBranch(const QString& branch, const QString& repoRoot) {
    const QFileInfo repo(repoRoot);
    return repo.absolutePath() + "/" + repo.fileName() + ".worktrees/" + QString(branch).replace('/', '-');
}

Result<QList<Info>> list(const QString& directory) {
    const QString root = repositoryRoot(directory);
    if (root.isEmpty()) return Result<QList<Info>>::fail(kNotARepository);
    const Git g = git(root, {"worktree", "list", "--porcelain"});
    return Result<QList<Info>>::ok(g.ok ? parsePorcelain(g.out) : QList<Info>{});
}

Result<QString> ensure(const QString& branch, const QString& directory) {
    if (!isValidBranchName(branch)) return Result<QString>::fail("git worktree failed: invalid branch name: " + branch);
    const QString root = repositoryRoot(directory);
    if (root.isEmpty()) return Result<QString>::fail(kNotARepository);
    // An existing worktree for the branch is reused, so the same split can be
    // issued again safely.
    const Git listing = git(root, {"worktree", "list", "--porcelain"});
    if (listing.ok)
        for (const Info& i : parsePorcelain(listing.out))
            if (i.branch == branch) return Result<QString>::ok(i.path);
    const QString path = pathForBranch(branch, root);
    QDir().mkpath(QFileInfo(path).absolutePath());
    const bool exists = git(root, {"rev-parse", "--verify", "--quiet", "refs/heads/" + branch}).ok;
    const Git add = exists ? git(root, {"worktree", "add", path, branch})
                           : git(root, {"worktree", "add", "-b", branch, path});
    if (!add.ok) return Result<QString>::fail("git worktree failed: " + trimmedOr(add.err, "git worktree add failed"));
    copyIncluded(root, path);
    return Result<QString>::ok(path);
}

Result<QString> remove(const QString& branch, const QString& directory, bool force) {
    if (!isValidBranchName(branch)) return Result<QString>::fail("git worktree failed: invalid branch name: " + branch);
    const QString root = repositoryRoot(directory);
    if (root.isEmpty()) return Result<QString>::fail(kNotARepository);
    QString path;
    const Git listing = git(root, {"worktree", "list", "--porcelain"});
    for (const Info& i : parsePorcelain(listing.out))
        if (i.branch == branch) path = i.path;
    if (path.isEmpty()) return Result<QString>::fail(QStringLiteral("No worktree registered for branch '%1'").arg(branch));
    QStringList args{"worktree", "remove"};
    if (force) args << "--force";
    args << path;
    const Git g = git(root, args);
    if (!g.ok) return Result<QString>::fail("git worktree failed: " + trimmedOr(g.err, "git worktree remove failed"));
    return Result<QString>::ok(path);
}

Result<QString> prune(const QString& directory) {
    const QString root = repositoryRoot(directory);
    if (root.isEmpty()) return Result<QString>::fail(kNotARepository);
    const Git g = git(root, {"worktree", "prune", "-v"});
    if (!g.ok) return Result<QString>::fail("git worktree failed: " + trimmedOr(g.err, "git worktree prune failed"));
    // git prints the -v summary on stderr in recent versions; take either.
    return Result<QString>::ok((g.out + g.err).trimmed());
}

Result<QString> merge(const QString& branch, const QString& directory) {
    if (!isValidBranchName(branch)) return Result<QString>::fail("invalid branch name: " + branch);
    const QString root = repositoryRoot(directory);
    if (root.isEmpty()) return Result<QString>::fail(kNotARepository);
    // The merge lands in the primary checkout (the first non-bare entry),
    // even when `directory` is inside a linked worktree.
    QString primary;
    for (const Info& i : parsePorcelain(git(root, {"worktree", "list", "--porcelain"}).out))
        if (!i.bare) { primary = i.path; break; }
    if (primary.isEmpty()) return Result<QString>::fail(kNotARepository);
    if (isDirty(primary))
        return Result<QString>::fail(QStringLiteral("The main checkout has uncommitted changes; commit or stash them first."));
    const Git g = git(primary, {"merge", "--no-stat", branch});
    if (!g.ok) {
        git(primary, {"merge", "--abort"});
        return Result<QString>::fail(trimmedOr(g.out + "\n" + g.err, "git merge failed"));
    }
    return Result<QString>::ok(g.out.trimmed());
}

bool isDirty(const QString& path) {
    const Git g = git(path, {"status", "--porcelain"}, 60000);
    return !g.ok || !g.out.trimmed().isEmpty();
}

std::optional<StatusSummary> statusSummary(const QString& path) {
    const Git g = git(path, {"status", "--porcelain"}, 60000);
    if (!g.ok) return std::nullopt;
    StatusSummary s;
    static const QStringList conflictCodes{"DD", "AU", "UD", "UA", "DU", "AA", "UU"};
    for (const QString& line : g.out.split('\n', Qt::SkipEmptyParts)) {
        if (conflictCodes.contains(line.left(2))) ++s.conflicted;
        else ++s.changed;
    }
    return s;
}

QString removeMessage(const QString& name, const std::optional<StatusSummary>& summary, bool hasPane) {
    if (!summary) return QCoreApplication::translate("Worktrees", "%1's status could not be read. Removing it may delete local work.").arg(name);
    QStringList clauses;
    if (summary->changed > 0)
        clauses << (summary->changed == 1 ? QCoreApplication::translate("Worktrees", "1 changed file")
                                          : QCoreApplication::translate("Worktrees", "%1 changed files").arg(summary->changed));
    if (summary->conflicted > 0) clauses << QCoreApplication::translate("Worktrees", "%1 conflicted").arg(summary->conflicted);
    if (hasPane) clauses << QCoreApplication::translate("Worktrees", "an active agent pane");
    if (clauses.isEmpty()) return QCoreApplication::translate("Worktrees", "%1 is clean. Remove its worktree?").arg(name);
    QString joined;
    if (clauses.size() == 1) joined = clauses[0];
    else if (clauses.size() == 2) joined = clauses[0] + QCoreApplication::translate("Worktrees", " and ") + clauses[1];
    else joined = clauses.mid(0, clauses.size() - 1).join(", ") + QCoreApplication::translate("Worktrees", ", and ") + clauses.last();
    return QCoreApplication::translate("Worktrees", "%1 has %2. Removing it may delete local work.").arg(name, joined);
}

} // namespace worktree

// --- model --------------------------------------------------------------------------------

template <typename Work, typename Done>
void WorktreeModel::runInBackground(Work work, Done done, const QString& activity) {
    ++m_busy;
    if (!activity.isEmpty()) m_activity = activity;
    emit busyChanged();
    using R = decltype(work());
    auto* watcher = new QFutureWatcher<R>(this);
    connect(watcher, &QFutureWatcher<R>::finished, this, [this, watcher, done] {
        if (--m_busy == 0) m_activity.clear();
        emit busyChanged();
        done(watcher->result());
        watcher->deleteLater();
    });
    watcher->setFuture(QtConcurrent::run(work));
}

void WorktreeModel::setMessage(const QString& m, const QString& root, const QString& kind, const QString& detail) {
    m_messageRoot = root;
    if (m == m_message && kind == m_messageKind && detail == m_messageDetail) return;
    m_message = m;
    m_messageKind = kind;
    m_messageDetail = detail;
    emit messageChanged();
}

void WorktreeModel::clearMessage() { setMessage({}, {}); }

void WorktreeModel::refresh(const QString& directory) {
    if (!directory.isEmpty()) m_directory = directory;
    const QString dir = m_directory;
    struct Listing {
        QString root;
        QVariantList items;
    };
    runInBackground(
        [dir] {
            Listing l;
            l.root = worktree::repositoryRoot(dir);
            if (l.root.isEmpty()) return l;
            const auto r = worktree::list(dir);
            bool first = true;
            for (const worktree::Info& i : r.value.value_or(QList<worktree::Info>{})) {
                if (i.bare) continue;
                const auto summary = worktree::statusSummary(i.path);
                l.items << QVariantMap{{"path", i.path}, {"branch", i.branch}, {"head", i.head.left(8)},
                                       {"detached", i.detached}, {"locked", i.locked}, {"primary", first},
                                       {"dirty", !summary || !summary->clean()},
                                       {"changed", summary ? summary->changed : 0},
                                       {"conflicted", summary ? summary->conflicted : 0},
                                       {"name", QFileInfo(i.path).fileName()}};
                first = false;
            }
            return l;
        },
        [this](const Listing& l) {
            m_root = l.root;
            m_items = l.items;
            if (!m_message.isEmpty() && m_root != m_messageRoot) clearMessage();
            emit changed();
        });
}

void WorktreeModel::create(const QString& branch, const QString& agent) {
    const QString dir = m_root.isEmpty() ? m_directory : m_root;
    const QString root = m_root;
    runInBackground([branch, dir] { return worktree::ensure(branch.trimmed(), dir); },
                    [this, agent, root](const worktree::Result<QString>& r) {
                        if (!r.value) return setMessage(r.error, root);
                        setMessage({}, root);
                        emit openRequested(*r.value, agent);
                        refresh({});
                    });
}

void WorktreeModel::remove(const QString& branch, bool force) {
    const QString dir = m_root.isEmpty() ? m_directory : m_root;
    const QString root = m_root;
    runInBackground([branch, dir, force] { return worktree::remove(branch, dir, force); },
                    [this, root](const worktree::Result<QString>& r) {
                        setMessage(r.value ? QString() : r.error, root);
                        refresh({});
                    });
}

void WorktreeModel::merge(const QString& branch) {
    const QString dir = m_root.isEmpty() ? m_directory : m_root;
    const QString root = m_root;
    QString target = QStringLiteral("main");
    for (const QVariant& v : std::as_const(m_items)) {
        const QVariantMap w = v.toMap();
        if (w.value("primary").toBool() && !w.value("branch").toString().isEmpty()) {
            target = w.value("branch").toString();
            break;
        }
    }
    setMessage({}, root);
    runInBackground([branch, dir] { return worktree::merge(branch, dir); },
                    [this, branch, target, root](const worktree::Result<QString>& r) {
                        if (r.value)
                            setMessage(tr("✓ Merged '%1' into '%2'").arg(branch, target), root, QStringLiteral("ok"),
                                       *r.value);
                        else
                            setMessage(tr("✗ Merge of '%1' into '%2' failed").arg(branch, target), root,
                                       QStringLiteral("error"), r.error);
                        refresh({});
                    },
                    tr("Merging '%1' into '%2'…").arg(branch, target));
}

void WorktreeModel::prune() {
    const QString dir = m_root.isEmpty() ? m_directory : m_root;
    const QString root = m_root;
    runInBackground([dir] { return worktree::prune(dir); },
                    [this, root](const worktree::Result<QString>& r) {
                        setMessage(r.value ? (r.value->isEmpty() ? tr("Nothing to prune.") : *r.value) : r.error, root);
                        refresh({});
                    });
}

QVariantMap WorktreeModel::removeCheck(const QString& path, const QString& name, bool hasPane) const {
    const auto summary = worktree::statusSummary(path);
    return {{"message", worktree::removeMessage(name, summary, hasPane)}, {"force", !summary || !summary->clean()}};
}
