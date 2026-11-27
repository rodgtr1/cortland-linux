#include "worktrees.h"

#include <QCoreApplication>

#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QFutureWatcher>
#include <QPointer>
#include <QProcess>
#include <QRegularExpression>
#include <QSet>
#include <QStandardPaths>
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

Result<QString> commitAll(const QString& path, const QString& message) {
    const QString trimmed = message.trimmed();
    if (trimmed.isEmpty()) return Result<QString>::fail(QStringLiteral("Commit message cannot be empty."));
    const Git add = git(path, {"add", "-A"});
    if (!add.ok) return Result<QString>::fail(trimmedOr(add.err, "git add failed"));
    const Git c = git(path, {"commit", "-m", trimmed});
    if (!c.ok) return Result<QString>::fail(trimmedOr(c.out + "\n" + c.err, "git commit failed"));
    return Result<QString>::ok(c.out.trimmed());
}

namespace {

QString cleanCommitMessage(QString raw) {
    // Strip ANSI CSI/OSC sequences, code fences, and surrounding quotes.
    static const QRegularExpression ansi(QStringLiteral("\x1b\\[[0-9;?]*[ -/]*[@-~]|\x1b\\][^\x07\x1b]*(?:\x07|\x1b\\\\)"));
    raw.remove(ansi);
    for (QString line : raw.split('\n')) {
        line = line.trimmed();
        if (line.isEmpty() || line.startsWith("```")) continue;
        static const QRegularExpression prefix(QStringLiteral("^(?:commit\\s+message\\s*:\\s*)"), QRegularExpression::CaseInsensitiveOption);
        line.remove(prefix);
        line = line.trimmed();
        while (line.size() >= 2 && ((line.front() == '"' && line.back() == '"') ||
                                    (line.front() == '\'' && line.back() == '\'') ||
                                    (line.front() == '`' && line.back() == '`'))) {
            line = line.mid(1, line.size() - 2).trimmed();
        }
        while (line.endsWith('.')) line.chop(1);
        line = line.trimmed();
        if (!line.isEmpty()) return line;
    }
    return {};
}

QString findTool(const QString& name) {
    const QString onPath = QStandardPaths::findExecutable(name);
    if (!onPath.isEmpty()) return onPath;
    const QString home = QDir::homePath();
    return QStandardPaths::findExecutable(
        name, {home + "/.local/share/mise/shims", home + "/.local/bin", QStringLiteral("/usr/local/bin"),
               QStringLiteral("/usr/bin")});
}

std::optional<QString> runWithStdin(const QString& binary, const QStringList& args, const QByteArray& input,
                                    int timeoutMs) {
    QProcess p;
    p.start(binary, args);
    if (!p.waitForStarted(5000)) return std::nullopt;
    p.write(input);
    p.closeWriteChannel();
    if (!p.waitForFinished(timeoutMs)) {
        p.kill();
        p.waitForFinished(1000);
        return std::nullopt;
    }
    if (p.exitStatus() != QProcess::NormalExit || p.exitCode() != 0) return std::nullopt;
    const QString cleaned = cleanCommitMessage(QString::fromUtf8(p.readAllStandardOutput()));
    return cleaned.isEmpty() ? std::nullopt : std::optional<QString>(cleaned);
}

QString firstOllamaModel(const QString& ollamaBin) {
    QProcess p;
    p.start(ollamaBin, {QStringLiteral("list")});
    if (!p.waitForFinished(3000) || p.exitCode() != 0) return {};
    const QStringList lines = QString::fromUtf8(p.readAllStandardOutput()).split('\n', Qt::SkipEmptyParts);
    for (int i = 1; i < lines.size(); ++i) {
        const QString name = lines[i].section(' ', 0, 0, QString::SectionSkipEmpty).trimmed();
        if (!name.isEmpty()) return name;
    }
    return {};
}

} // namespace

Result<QString> generateCommitMessage(const QString& directory, bool stagedOnly) {
    const Git status = git(directory, {"status", "--short"}, 15000);
    const Git diff = stagedOnly ? git(directory, {"diff", "--cached", "--stat", "-p"}, 15000)
                                : git(directory, {"diff", "HEAD", "--stat", "-p"}, 15000);
    const QString statusText = status.out.trimmed();
    QString diffText = diff.out.trimmed();
    if (statusText.isEmpty() && diffText.isEmpty())
        return Result<QString>::fail(QStringLiteral("No changes to summarize."));
    if (diffText.size() > 10000) diffText = diffText.left(10000) + QStringLiteral("\n…(truncated)");

    const QByteArray prompt =
        QStringLiteral("Write a concise, single-line imperative git commit message (max 72 chars, no quotes, "
                       "no markdown, no explanation) summarizing these changes:\n\n"
                       "git status:\n%1\n\ngit diff:\n%2\n")
            .arg(statusText, diffText)
            .toUtf8();

    if (const QString ollama = findTool(QStringLiteral("ollama")); !ollama.isEmpty()) {
        if (const QString model = firstOllamaModel(ollama); !model.isEmpty()) {
            if (const auto msg = runWithStdin(ollama, {QStringLiteral("run"), model, QStringLiteral("--think=false")},
                                              prompt, 45000))
                return Result<QString>::ok(*msg);
        }
    }
    if (const QString claude = findTool(QStringLiteral("claude")); !claude.isEmpty()) {
        if (const auto msg = runWithStdin(claude, {QStringLiteral("-p"), QStringLiteral("--model"), QStringLiteral("haiku")},
                                          prompt, 45000))
            return Result<QString>::ok(*msg);
        // Fall back to Claude's default model if the `haiku` alias ever changes.
        if (const auto msg = runWithStdin(claude, {QStringLiteral("-p")}, prompt, 45000))
            return Result<QString>::ok(*msg);
    }
    if (const QString gemini = findTool(QStringLiteral("gemini")); !gemini.isEmpty()) {
        if (const auto msg = runWithStdin(gemini, {QStringLiteral("-p"), QStringLiteral("")}, prompt, 45000))
            return Result<QString>::ok(*msg);
    }
    if (const QString codex = findTool(QStringLiteral("codex")); !codex.isEmpty()) {
        if (const auto msg = runWithStdin(codex, {QStringLiteral("exec"), QStringLiteral("-")}, prompt, 45000))
            return Result<QString>::ok(*msg);
    }
    return Result<QString>::fail(
        QStringLiteral("Could not generate a commit message (tried Ollama, Claude, Gemini, and Codex CLIs)."));
}

int commitsAhead(const QString& directory, const QString& target, const QString& branch) {
    if (target.isEmpty() || branch.isEmpty() || target == branch) return 0;
    const Git g = git(directory, {"rev-list", "--count", target + ".." + branch});
    if (!g.ok) return 0;
    bool ok = false;
    const int n = g.out.trimmed().toInt(&ok);
    return ok ? n : 0;
}

Result<QString> merge(const QString& branch, const QString& directory) {
    if (!isValidBranchName(branch)) return Result<QString>::fail("invalid branch name: " + branch);
    const QString root = repositoryRoot(directory);
    if (root.isEmpty()) return Result<QString>::fail(kNotARepository);
    // The merge lands in the primary checkout (the first non-bare entry),
    // even when `directory` is inside a linked worktree.
    QString primary;
    QString primaryBranch;
    QString sourcePath;
    for (const Info& i : parsePorcelain(git(root, {"worktree", "list", "--porcelain"}).out)) {
        if (!i.bare && primary.isEmpty()) {
            primary = i.path;
            primaryBranch = i.branch;
        }
        if (i.branch == branch) sourcePath = i.path;
    }
    if (primary.isEmpty()) return Result<QString>::fail(kNotARepository);
    if (isDirty(primary))
        return Result<QString>::fail(QStringLiteral("The main checkout has uncommitted changes; commit or stash them first."));
    const QString targetRef = primaryBranch.isEmpty() ? QStringLiteral("HEAD") : primaryBranch;
    if (commitsAhead(primary, targetRef, branch) == 0) {
        const auto s = sourcePath.isEmpty() ? std::nullopt : statusSummary(sourcePath);
        const int dirty = s ? (s->changed + s->conflicted) : 0;
        if (dirty > 0)
            return Result<QString>::fail(
                QStringLiteral("'%1' has %2 uncommitted %3 and no new commits to merge. Commit your changes in '%1' first.")
                    .arg(branch)
                    .arg(dirty)
                    .arg(dirty == 1 ? QStringLiteral("file") : QStringLiteral("files")));
        return Result<QString>::fail(
            QStringLiteral("Nothing to merge: '%1' has no new commits ahead of '%2'.").arg(branch, targetRef));
    }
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
            const QList<worktree::Info> infos = r.value.value_or(QList<worktree::Info>{});
            QString primaryBranch;
            for (const worktree::Info& i : infos) {
                if (!i.bare) { primaryBranch = i.branch.isEmpty() ? QStringLiteral("HEAD") : i.branch; break; }
            }
            bool first = true;
            for (const worktree::Info& i : infos) {
                if (i.bare) continue;
                const auto summary = worktree::statusSummary(i.path);
                const int ahead = first ? 0 : worktree::commitsAhead(l.root, primaryBranch, i.branch);
                l.items << QVariantMap{{"path", i.path}, {"branch", i.branch}, {"head", i.head.left(8)},
                                       {"detached", i.detached}, {"locked", i.locked}, {"primary", first},
                                       {"dirty", !summary || !summary->clean()},
                                       {"changed", summary ? summary->changed : 0},
                                       {"conflicted", summary ? summary->conflicted : 0},
                                       {"ahead", ahead},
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

void WorktreeModel::create(const QString& branch, const QString& agent, bool sandbox) {
    const QString dir = m_root.isEmpty() ? m_directory : m_root;
    const QString root = m_root;
    runInBackground([branch, dir] { return worktree::ensure(branch.trimmed(), dir); },
                    [this, agent, sandbox, root](const worktree::Result<QString>& r) {
                        if (!r.value) return setMessage(r.error, root);
                        setMessage({}, root);
                        emit openRequested(*r.value, agent, sandbox);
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

void WorktreeModel::commitAndMerge(const QString& path, const QString& branch, const QString& message) {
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
    runInBackground(
        [path, branch, dir, message]() -> worktree::Result<QString> {
            const auto committed = worktree::commitAll(path, message);
            if (!committed.value) return worktree::Result<QString>::fail(committed.error);
            return worktree::merge(branch, dir);
        },
        [this, branch, target, root](const worktree::Result<QString>& r) {
            if (r.value)
                setMessage(tr("✓ Committed & merged '%1' into '%2'").arg(branch, target), root, QStringLiteral("ok"),
                           *r.value);
            else
                setMessage(tr("✗ Commit & merge of '%1' failed").arg(branch), root, QStringLiteral("error"), r.error);
            refresh({});
        },
        tr("Committing & merging '%1'…").arg(branch));
}

void WorktreeModel::generateCommitMessage(const QString& path) {
    if (m_generatingMessage || path.isEmpty()) return;
    m_generatingMessage = true;
    emit generatingMessageChanged();
    auto* watcher = new QFutureWatcher<worktree::Result<QString>>(this);
    connect(watcher, &QFutureWatcher<worktree::Result<QString>>::finished, this, [this, watcher] {
        m_generatingMessage = false;
        emit generatingMessageChanged();
        const auto r = watcher->result();
        emit commitMessageGenerated(r.value.value_or(QString()), r.error);
        watcher->deleteLater();
    });
    watcher->setFuture(QtConcurrent::run([path] { return worktree::generateCommitMessage(path, false); }));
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

QVariantMap WorktreeModel::mergeCheck(const QString& path, const QString& branch, const QString& target) const {
    const QString root = m_root.isEmpty() ? m_directory : m_root;
    const int ahead = worktree::commitsAhead(root, target, branch);
    const auto summary = worktree::statusSummary(path);
    const int uncommitted = summary ? (summary->changed + summary->conflicted) : 0;
    const QString commitsText = ahead == 1 ? tr("1 commit") : tr("%1 commits").arg(ahead);
    const QString filesText = uncommitted == 1 ? tr("1 uncommitted file") : tr("%1 uncommitted files").arg(uncommitted);
    QString message;
    if (ahead == 0 && uncommitted > 0) {
        message = tr("'%1' has %2 and no new commits ahead of '%3'. Git merge only merges committed changes — commit them in '%1' first.")
                      .arg(branch, filesText, target);
    } else if (ahead == 0) {
        message = tr("Nothing to merge: '%1' has no new commits ahead of '%2'.").arg(branch, target);
    } else if (uncommitted > 0) {
        message = tr("This merges %1 from '%2' into '%3'. '%2' also has %4 that will not be included in the merge.")
                      .arg(commitsText, branch, target, filesText);
    } else {
        message = tr("This runs git merge %1 (%2) in the main checkout. It's refused if '%3' has uncommitted changes, and aborted (leaving '%3' clean) if the merge conflicts.")
                      .arg(branch, commitsText, target);
    }
    return {{"canMerge", ahead > 0}, {"message", message}, {"ahead", ahead}, {"uncommitted", uncommitted}};
}
