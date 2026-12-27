#include "worktrees.h"
#ifndef CORTLANDD_DAEMON
#include "workspacebackend.h"
#endif

#include <QCoreApplication>

#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QFutureWatcher>
#include <QLockFile>
#include <QMutex>
#include <QPointer>
#include <QProcess>
#include <QRegularExpression>
#include <QScopeGuard>
#include <QSet>
#include <QStandardPaths>
#include <QTemporaryDir>
#include <QtConcurrent/QtConcurrentRun>

#include <filesystem>
#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>

namespace worktree {
namespace {

struct Git {
    bool ok = false;
    QString out;
    QString err;
    int code = -1;
    QByteArray raw;  // `out` as git printed it: a file's name may not be UTF-8
};

// `input`: what git reads on its standard input (not on another host).
Git git(const QString& directory, const QStringList& args, int timeoutMs = 30 * 60 * 1000, const QByteArray& input = {}) {
#ifndef CORTLANDD_DAEMON
    if (WorkspaceBackend* b = WorkspaceBackend::current(); b && b->isRemote()) {
        if (!input.isEmpty()) return {false, {}, QStringLiteral("git can't be given input on another host"), -1, {}};
        if (!b->isConnected()) return {false, {}, b->disconnectedMessage(QStringLiteral("run git")), -1, {}};
        git::RunOptions opts;
        opts.timeoutMs = timeoutMs;
        opts.optionalLocks = false;
        const git::ProcessResult r = b->runGit(directory, QStringList{"-c", "color.ui=never", "-c", "core.fsmonitor=false"} + args, opts);
        if (!r.started) return {false, {}, r.startError.isEmpty() ? QStringLiteral("git failed to start") : r.startError, -1, {}};
        if (r.timedOut) return {false, {}, QStringLiteral("git timed out"), -1, {}};
        return {r.exitCode == 0, r.out(), r.err(), r.exitCode, r.stdoutBytes};
    }
#endif
    QProcess p;
    p.setWorkingDirectory(directory);
    // Plain, untranslated output, never a prompt that would hang us, and no
    // optional index refresh (which would lock against a worker or run a
    // worktree's post-index-change hook).
    QProcessEnvironment env = QProcessEnvironment::systemEnvironment();
    env.insert("LC_ALL", "C");
    env.insert("GIT_TERMINAL_PROMPT", "0");
    env.insert("GIT_OPTIONAL_LOCKS", "0");
    p.setProcessEnvironment(env);
    // core.fsmonitor names a program git runs: never one a repository's
    // config (written from inside a sandboxed pane, say) chose. For the same
    // reason each status here passes --ignore-submodules=dirty: a nested
    // repository's clean filter or fsmonitor never runs from it.
    p.start("git", QStringList{"-c", "color.ui=never", "-c", "core.fsmonitor=false"} + args);
    if (!input.isEmpty()) p.write(input);
    p.closeWriteChannel();
    if (!p.waitForFinished(timeoutMs)) {
        p.kill();
        p.waitForFinished(1000);
        return {false, {}, QStringLiteral("git timed out"), -1, {}};
    }
    const bool normal = p.exitStatus() == QProcess::NormalExit;
    const QByteArray out = p.readAllStandardOutput();
    return {normal && p.exitCode() == 0, QString::fromUtf8(out), QString::fromUtf8(p.readAllStandardError()),
            normal ? p.exitCode() : -1, out};
}

QStringList untracked(const QString& root, const QString& excludeArg) {
    const Git g = git(root, {"ls-files", "-z", "--others", "--ignored", excludeArg});
    if (!g.ok) return {};
    return g.out.split(QChar(0), Qt::SkipEmptyParts);
}

// Copies the regular file `rel` under `root` to `to`, following no link in
// `rel`: what's there may change under us, so each step is opened from the
// one before rather than checked first.
void copyWithoutLinks(const QString& root, const QString& rel, const QString& to) {
    int at = ::open(QFile::encodeName(root).constData(), O_PATH | O_DIRECTORY | O_CLOEXEC);
    const QStringList parts = rel.split('/', Qt::SkipEmptyParts);
    for (qsizetype i = 0; at >= 0 && i < parts.size(); ++i) {
        const bool last = i + 1 == parts.size();
        // O_NONBLOCK: a pipe put in the file's place mustn't hang the open.
        const int flags = O_NOFOLLOW | O_CLOEXEC | (last ? O_RDONLY | O_NONBLOCK : O_PATH | O_DIRECTORY);
        const int next = parts[i] == QLatin1String("..") ? -1 : ::openat(at, QFile::encodeName(parts[i]).constData(), flags);
        ::close(at);
        at = next;
    }
    if (at < 0) return;
    struct stat st{};
    QFile in;
    if (::fstat(at, &st) != 0 || !S_ISREG(st.st_mode) || !in.open(at, QIODevice::ReadOnly, QFileDevice::AutoCloseHandle)) {
        ::close(at);
        return;
    }
    QFile out(to);
    if (!out.open(QIODevice::WriteOnly | QIODevice::NewOnly, QFileDevice::ReadOwner | QFileDevice::WriteOwner)) return;
    while (!in.atEnd()) {
        const QByteArray chunk = in.read(1 << 20);
        if (chunk.isEmpty() || out.write(chunk) != chunk.size()) break;
    }
    out.setPermissions(in.permissions());
}

// A fresh checkout leaves out gitignored files (.env, local caches). Like
// `claude --worktree`, copy those a .worktreeinclude at the repo root names,
// but only ones git ignores, so tracked files are never duplicated.
void copyIncluded(const QString& root, const QString& worktreePath, Source source) {
#ifndef CORTLANDD_DAEMON
    if (WorkspaceBackend* b = WorkspaceBackend::current(); b && b->isRemote()) return;
#endif
    const QString includeFile = root + "/.worktreeinclude";
    if (!QFileInfo::exists(includeFile)) return;
    const QStringList matched = untracked(root, "--exclude-from=" + includeFile);
    if (matched.isEmpty()) return;
    const QStringList ignoredList = untracked(root, "--exclude-standard");
    const QSet<QString> ignored(ignoredList.begin(), ignoredList.end());
    const QString checkout = QFileInfo(worktreePath).canonicalFilePath();
    // A folder on the way that the branch has as a link would put the copy
    // wherever it leads.
    auto staysInside = [&](const QString& rel) {
        QString dir = checkout;
        const QStringList parts = rel.split('/', Qt::SkipEmptyParts);
        for (qsizetype i = 0; i + 1 < parts.size(); ++i) {
            dir += '/' + parts[i];
            if (QFileInfo(dir).isSymLink()) return false;
        }
        return !checkout.isEmpty();
    };
    for (const QString& rel : matched) {
        if (!ignored.contains(rel)) continue;
        const QString to = worktreePath + "/" + rel;
        if (QFileInfo::exists(to)) continue;  // never clobber the checkout
        if (source != Source::Trusted && !staysInside(rel)) continue;
        QDir().mkpath(QFileInfo(to).absolutePath());
        if (source == Source::SandboxWritable) copyWithoutLinks(root, rel, to);
        else QFile::copy(root + "/" + rel, to);
    }
}

QString trimmedOr(const QString& s, const QString& fallback) {
    const QString t = s.trimmed();
    return t.isEmpty() ? fallback : t;
}

} // namespace

QString sandboxWorkspaceHolding(const QString& root, const SandboxRoots& sandboxRoots) {
    if (root.isEmpty()) return {};
    auto canonical = [](const QString& path) {
        const QString c = QFileInfo(path).canonicalFilePath();
        return QDir::cleanPath(c.isEmpty() ? path : c);
    };
    const QString r = canonical(root);
    for (const QString& s : sandboxRoots.unprotected)
        if (!s.isEmpty() && canonical(s) == r) return r;
    for (const QString& s : sandboxRoots.all) {
        if (s.isEmpty()) continue;
        const QString w = canonical(s);
        if (w != r && r.startsWith(w.endsWith('/') ? w : w + '/')) return w;
    }
    return {};
}

QString repositoryRoot(const QString& directory) {
    if (directory.isEmpty()) return {};
#ifndef CORTLANDD_DAEMON
    if (WorkspaceBackend* b = WorkspaceBackend::current(); b && b->isRemote()) {
        const Git g = git(directory, {"rev-parse", "--show-toplevel"}, 10000);
        return g.ok ? g.out.trimmed() : QString();
    }
#endif
    if (!QFileInfo(directory).isDir()) return {};
    const Git g = git(directory, {"rev-parse", "--show-toplevel"}, 10000);
    return g.ok ? g.out.trimmed() : QString();
}

QString mainCheckout(const QString& directory) {
    if (directory.isEmpty() || !QFileInfo(directory).isDir()) return {};
    const Git g = git(directory, {"rev-parse", "--path-format=absolute", "--git-common-dir"}, 10000);
    if (!g.ok) return {};
    const QString common = QDir::cleanPath(g.out.trimmed());
    if (QFileInfo(common).fileName() != ".git") return {};
    return QFileInfo(QFileInfo(common).absolutePath()).canonicalFilePath();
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

namespace {

// `path` with its links resolved, those of the nearest existing folder when
// it isn't there yet.
QString resolved(const QString& path) {
    const QString clean = QDir::cleanPath(path);
    const QString canon = QFileInfo(clean).canonicalFilePath();
    if (!canon.isEmpty()) return canon;
    QString cur = clean;
    QStringList tail;
    while (true) {
        const QString parent = QFileInfo(cur).path();
        if (parent == cur) return clean;
        tail.prepend(QFileInfo(cur).fileName());
        cur = parent;
        const QString c = QFileInfo(cur).canonicalFilePath();
        if (!c.isEmpty()) return QDir::cleanPath(c + QLatin1Char('/') + tail.join(QLatin1Char('/')));
    }
}

bool within(const QString& p, const QString& dir) {
    if (dir.isEmpty()) return false;
    return p == dir || p.startsWith(dir.endsWith(QLatin1Char('/')) ? dir : dir + QLatin1Char('/'));
}

QString worktreesFolder(const QString& root) {
    return resolved(QFileInfo(pathForBranch(QStringLiteral("x"), root)).absolutePath());
}

QString commonDirOf(const QString& root) {
    const Git g = git(root, {QStringLiteral("rev-parse"), QStringLiteral("--path-format=absolute"), QStringLiteral("--git-common-dir")},
                      10000);
    return g.ok ? g.out.trimmed() : QString();
}

// Whether git, run in `dir` with `gitArgs`, takes hooks only from the
// repository's own hooks folder or an absolute one outside the checkout and
// its worktrees. `every`: whichever of the values set would count.
bool hooksPathIsSafe(const QString& dir, const QStringList& gitArgs, const QString& repoRoot, const QString& worktreePath, bool every) {
    const Git g = git(dir, gitArgs + QStringList{QStringLiteral("config"), QStringLiteral("-z"), QStringLiteral("--path"),
                                                 every ? QStringLiteral("--get-all") : QStringLiteral("--get"),
                                                 QStringLiteral("core.hooksPath")},
                      10000);
    // Exit 1: core.hooksPath is unset, so git uses <git-common-dir>/hooks,
    // which is mounted read-only inside sandboxed panes.
    if (g.code == 1) return true;
    if (!g.ok) return false;
    const QString common = commonDirOf(repoRoot), root = resolved(repoRoot);
    QStringList values = g.out.split(QChar(0));
    values.removeLast();  // after the last one's end
    for (const QString& raw : std::as_const(values)) {
        if (raw.isEmpty() || !QDir::isAbsolutePath(raw)) return false;
        const QString hooks = resolved(raw);
        if (!common.isEmpty() && hooks == resolved(common + QStringLiteral("/hooks"))) continue;
        if (within(hooks, root) || within(hooks, worktreesFolder(root))) return false;
        if (!worktreePath.isEmpty() && within(hooks, resolved(worktreePath))) return false;
    }
    return !values.isEmpty();
}

const QStringList kNoHooksPath{QStringLiteral("-c"), QStringLiteral("core.hooksPath=/dev/null")};

// Where an agent can write, as far as git's config and programs go.
struct AgentPlaces {
    QStringList dirs;  // links resolved
    QString common;    // the git directory, among them: its config is protected
    AgentPlaces(const QString& root, const QString& worktree) {
        common = resolved(commonDirOf(root));
        dirs << common << resolved(worktree);
        for (const QString& checkout : {resolved(root), mainCheckout(root)})
            if (!checkout.isEmpty()) dirs << checkout << worktreesFolder(checkout);
    }
    bool inside(const QString& p) const {
        return std::any_of(dirs.cbegin(), dirs.cend(), [&](const QString& d) { return within(p, d); });
    }
    // The config files sandboxes mount read-only (addGitDir in sandbox.cpp).
    bool isProtectedConfig(const QString& p) const {
        if (p == common + QStringLiteral("/config") || p == common + QStringLiteral("/config.worktree")) return true;
        const QString each = common + QStringLiteral("/worktrees/");
        return p.startsWith(each) && p.mid(each.size()).section(QLatin1Char('/'), 1) == QLatin1String("config.worktree");
    }
    // Whether an agent could choose what's at `path`, there now or not: it's
    // in one of these folders, or reached through something in them.
    bool holds(const QString& path) const {
        QStringList todo = path.split(QLatin1Char('/'), Qt::SkipEmptyParts);
        QString at;  // links resolved; empty for /
        int links = 0;
        while (!todo.isEmpty()) {
            const QString part = todo.takeFirst();
            if (part == QLatin1String(".")) continue;
            if (part == QLatin1String("..")) {
                // Out of a folder that could become a link to anywhere.
                if (inside(at) && !dirs.contains(at) && !within(at, common)) return true;
                at = at.section(QLatin1Char('/'), 0, -2);
                continue;
            }
            const QString next = at + QLatin1Char('/') + part;
            if (!QFileInfo(next).isSymLink()) {
                at = next;
                continue;
            }
            if (inside(next) || ++links > 40) return true;
            std::error_code error;
            const QString to = QFile::decodeName(
                std::filesystem::read_symlink(QFile::encodeName(next).toStdString(), error).string().c_str());
            if (error || to.isEmpty()) return true;
            if (to.startsWith(QLatin1Char('/'))) at.clear();
            todo = to.split(QLatin1Char('/'), Qt::SkipEmptyParts) + todo;
        }
        return inside(at) && !isProtectedConfig(at);
    }
};

struct ConfigEntry {
    QString file;     // absolute; empty when it's from no file (the environment)
    QString section;  // lower case, as is `name`
    QString sub;
    QString name;
    QString value;
};

// Git's config as a command run in `dir` with `gitArgs` reads it.
struct ConfigView {
    QString dir;
    QStringList gitArgs;
    QList<ConfigEntry> entries;
    QString error;
    bool has(const QString& section, const QString& subPrefix = {}) const {
        return std::any_of(entries.cbegin(), entries.cend(),
                           [&](const ConfigEntry& e) { return e.section == section && e.sub.startsWith(subPrefix); });
    }
};

ConfigView readConfig(const QString& dir, const QStringList& gitArgs = {}) {
    ConfigView v{dir, gitArgs, {}, {}};
    const Git g = git(dir, gitArgs + QStringList{"config", "--list", "--show-origin", "-z"}, 30000);
    QStringList parts = g.out.split(QChar(0));
    parts.removeLast();
    if (!g.ok || parts.size() % 2) {
        v.error = QStringLiteral("couldn't read git's config: ") + trimmedOr(g.err, QStringLiteral("git config failed"));
        return v;
    }
    for (qsizetype i = 0; i < parts.size(); i += 2) {
        ConfigEntry e;
        if (parts[i].startsWith(QLatin1String("file:"))) {
            e.file = parts[i].mid(5);
            if (!e.file.startsWith(QLatin1Char('/'))) e.file = dir + QLatin1Char('/') + e.file;
        }
        const QString key = parts[i + 1].section(QLatin1Char('\n'), 0, 0);
        e.value = parts[i + 1].mid(key.size() + 1);
        const qsizetype first = key.indexOf(QLatin1Char('.')), last = key.lastIndexOf(QLatin1Char('.'));
        e.section = key.left(first).toLower();
        e.name = key.mid(last + 1).toLower();
        if (last > first) e.sub = key.mid(first + 1, last - first - 1);
        v.entries << e;
    }
    return v;
}

// The git directory `worktree add` would make, with only what git needs to
// read config there as it will once the worktree is added. It has no `gitdir`
// file, so `git worktree list` doesn't show it, and `prune` clears away one a
// crash left. No branch or worktree is made, and nothing runs.
class FutureGitDir {
public:
    explicit FutureGitDir(const Checkout& c) : m_lock(&s_mutex) {
        const QString common = commonDirOf(c.root), worktrees = common + QStringLiteral("/worktrees");
        if (common.isEmpty()) return;
        m_madeFolder = QFileInfo::exists(worktrees) ? QString() : worktrees;
        if (!QDir().mkpath(worktrees)) return;
        // The name git would pick.
        const QString name = worktrees + QLatin1Char('/') + QFileInfo(c.worktree).fileName();
        for (int i = 0; m_dir.isEmpty() && i < 1000; ++i) {
            const QString dir = i ? name + QString::number(i) : name;
            if (QDir().mkdir(dir)) m_dir = dir;
            else if (!QFileInfo::exists(dir)) return;
        }
        if (m_dir.isEmpty()) return;
        const QString head = c.branch.isEmpty() ? git(c.root, {"rev-parse", "--verify", c.commit + "^{commit}"}, 10000).out.trimmed()
                                                : "ref: refs/heads/" + c.branch;
        auto write = [this](const char* file, const QString& text) {
            QFile f(m_dir + QLatin1Char('/') + QLatin1String(file));
            const QByteArray bytes = text.toUtf8() + '\n';
            return f.open(QIODevice::WriteOnly | QIODevice::NewOnly) && f.write(bytes) == bytes.size();
        };
        if (!write("HEAD", head) || !write("commondir", QStringLiteral("../.."))) return;
        // Git copies this one to a new worktree.
        const Git own = git(c.root, {"rev-parse", "--path-format=absolute", "--git-path", "config.worktree"}, 10000);
        if (!own.ok) return;
        if (const QString from = own.out.trimmed(); QFileInfo::exists(from) && !QFile::copy(from, m_dir + "/config.worktree")) return;
        // Whether git takes it for what it's meant to be.
        const QStringList args{"--git-dir=" + m_dir, "--work-tree=" + c.worktree};
        const Git at = c.branch.isEmpty() ? git(c.root, args + QStringList{"rev-parse", "--verify", "HEAD"}, 10000)
                                          : git(c.root, args + QStringList{"symbolic-ref", "HEAD"}, 10000);
        if (at.ok && at.out.trimmed() == (c.branch.isEmpty() ? head : head.mid(5))) m_args = args;
    }
    ~FutureGitDir() {
        if (!m_dir.isEmpty()) QDir(m_dir).removeRecursively();
        if (!m_madeFolder.isEmpty()) QDir().rmdir(m_madeFolder);
    }
    Q_DISABLE_COPY_MOVE(FutureGitDir)
    // Runs git as in the new worktree; empty when that can't be done.
    QStringList args() const { return m_args; }
    // `git worktree prune`, run by something else meanwhile, took it.
    bool pruned() const { return !m_dir.isEmpty() && !QFileInfo::exists(m_dir); }

private:
    static inline QMutex s_mutex;  // one at a time, so each gets the name git would pick
    QMutexLocker<QMutex> m_lock;
    QString m_dir, m_madeFolder;
    QStringList m_args;
};

// The file an include names, or empty when git can't say.
QString includedFile(const ConfigView& v, const ConfigEntry& e) {
    if (e.value.startsWith(QLatin1Char('~')) || e.value.startsWith(QLatin1String("%(prefix)/"))) {
        const Git g = git(v.dir, {"-c", "cortland.path=" + e.value, "config", "-z", "--path", "--get", "cortland.path"}, 10000);
        return g.ok ? g.out.section(QChar(0), 0, 0) : QString();
    }
    if (e.value.startsWith(QLatin1Char('/'))) return e.value;
    return e.file.isEmpty() || e.value.isEmpty() ? QString() : QFileInfo(e.file).path() + QLatin1Char('/') + e.value;
}

// Whether includeIf's `condition` is met there, asked of git; true when it
// can't be (one relative to its own file, or that `-c` can't carry).
bool conditionMet(const ConfigView& v, const QString& condition) {
    if (condition.contains(QLatin1Char('=')) || condition.section(QLatin1Char(':'), 1).startsWith(QLatin1String("./"))) return true;
    QTemporaryDir dir;
    QFile f(dir.filePath(QStringLiteral("met")));
    if (!dir.isValid() || !f.open(QIODevice::WriteOnly) || f.write("[cortland]\n\tmet = yes\n") < 0) return true;
    f.close();
    const Git g = git(v.dir, v.gitArgs + QStringList{"-c", "includeIf." + condition + ".path=" + f.fileName(), "config", "--get",
                                                     "cortland.met"},
                      10000);
    return g.code != 1;
}

// A config file git reads there, or would if it existed, that an agent can
// write; empty when there's none.
QString agentConfigFile(const ConfigView& v, const AgentPlaces& agent) {
    // The person's and the system's, which may have nothing in them yet.
    const QString home = QDir::homePath(), xdg = qEnvironmentVariable("XDG_CONFIG_HOME");
    QStringList files{qEnvironmentVariable("GIT_CONFIG_GLOBAL"), qEnvironmentVariable("GIT_CONFIG_SYSTEM"),
                      QStringLiteral("/etc/gitconfig")};
    if (files.first().isEmpty())
        files << home + QStringLiteral("/.gitconfig")
              << (xdg.isEmpty() ? home + QStringLiteral("/.config") : xdg) + QStringLiteral("/git/config");
    for (const ConfigEntry& e : v.entries)
        if (!files.contains(e.file)) files << e.file;
    for (const QString& f : std::as_const(files))
        if (!f.isEmpty() && agent.holds(f.startsWith(QLatin1Char('/')) ? f : v.dir + QLatin1Char('/') + f)) return QDir::cleanPath(f);
    for (const ConfigEntry& e : v.entries) {
        const bool conditional = e.section == QLatin1String("includeif");
        if ((!conditional && e.section != QLatin1String("include")) || e.name != QLatin1String("path")) continue;
        const QString file = includedFile(v, e);
        if (!file.isEmpty() && !agent.holds(file)) continue;
        if (!conditional || conditionMet(v, e.sub)) return file.isEmpty() ? e.value : QDir::cleanPath(file);
    }
    return {};
}

// Whether the shell git runs commands with finds `name` where no agent could
// have put it: nothing on PATH up to there is relative or an agent's.
bool foundOutside(const QString& name, const AgentPlaces& agent) {
    for (const QString& dir : qEnvironmentVariable("PATH").split(QLatin1Char(':'))) {
        const QString program = dir + QLatin1Char('/') + name;
        if (!dir.startsWith(QLatin1Char('/')) || agent.holds(program)) return false;
        if (const QFileInfo f(program); f.isFile() && f.isExecutable()) return true;
    }
    return true;  // nowhere: git fails to run it
}

// Whether a filter's command is one Git LFS or git-crypt installs, or `cat`.
// No other command is judged: `python -m tool` loads code from the checkout
// without looking like it.
bool isKnownFilterCommand(const QString& name, const QString& command, const AgentPlaces& agent) {
    if (command == QLatin1String("cat")) return name != QLatin1String("process") && foundOutside(command, agent);
    static const QRegularExpression split(QStringLiteral(R"re(^(?:"([^"$`\\!]+)"|'([^'!]+)'|([\w@%+:,./-]+)) (.+)$)re"));
    const QRegularExpressionMatch m = split.match(command);
    if (!m.hasMatch()) return false;
    const QString program = m.captured(1) + m.captured(2) + m.captured(3), rest = m.captured(4);
    const QString tool = program.section(QLatin1Char('/'), -1);
    static const QHash<QString, QStringList> lfs{
        {"clean", {"clean -- %f"}},
        {"smudge", {"smudge -- %f", "smudge --skip -- %f"}},
        {"process", {"filter-process", "filter-process --skip"}}};
    static const QHash<QString, QStringList> crypt{{"clean", {"clean"}}, {"smudge", {"smudge"}}};
    const bool known = (tool == QLatin1String("git-lfs") && lfs.value(name).contains(rest)) ||
                       (tool == QLatin1String("git-crypt") && crypt.value(name).contains(rest));
    if (!known) return false;
    if (program == tool) return foundOutside(tool, agent);
    return program.startsWith(QLatin1Char('/')) && !agent.holds(program);
}

// The files `ls-tree -r -z` or `diff-tree --raw -z` lists, one NUL after each;
// not links or submodules, which no filter is run for.
QByteArray treeFiles(const QByteArray& raw) {
    QByteArray out;
    const QList<QByteArray> parts = raw.split('\0');
    for (qsizetype i = 0; i < parts.size(); ++i) {
        const QByteArray& p = parts[i];
        if (p.startsWith(':')) {  // ":100644 100644 <sha> <sha> M", then the file
            if (++i < parts.size() && p.mid(8, 3) == "100") out += parts[i] + '\0';
        } else if (const qsizetype tab = p.indexOf('\t'); p.startsWith("100") && tab > 0) {
            out += p.mid(tab + 1) + '\0';
        }
    }
    return out;
}

// Why `c` mustn't run with the filters `off` turned off: a file it could
// write, or clean, uses one. Empty when none does.
QString filterInUse(const Checkout& c, const ConfigView& v, const QStringList& off) {
    const QString failed = QStringLiteral("couldn't tell which git filters its files use: ");
    auto run = [&](const QStringList& args, const QByteArray& input = {}) {
        return git(v.dir, v.gitArgs + args, 5 * 60 * 1000, input);
    };
    const Git tree = run({"ls-tree", "-r", "-z", "--full-tree", c.commit});
    if (!tree.ok) return failed + trimmedOr(tree.err, QStringLiteral("git ls-tree failed"));
    QByteArray files = treeFiles(tree.raw);
    // The commits whose .gitattributes count, and the files on disk.
    QStringList sources{c.commit};
    if (c.existing) {
        // Any file there may be cleaned, to see whether it changed.
        const Git own = run({"ls-files", "-z"});
        if (!own.ok) return failed + trimmedOr(own.err, QStringLiteral("git ls-files failed"));
        files += own.raw;
        sources << QString() << QStringLiteral("HEAD");
    }
    if (!c.since.isEmpty()) {
        // Each commit is written in turn, so one undone later counts too.
        const QString range = c.since + QStringLiteral("..HEAD");
        const Git commits = run({"rev-list", range, "--"});
        const Git changes = run({"diff-tree", "--stdin", "--root", "-m", "-r", "--raw", "-z", "--no-renames", "--no-abbrev", "--no-commit-id"},
                                commits.raw);
        const Git attributes = run({"rev-list", "--full-history", range, "--", ":(top,glob)**/.gitattributes"});
        if (!commits.ok || !changes.ok || !attributes.ok)
            return failed + trimmedOr(commits.err + changes.err + attributes.err, QStringLiteral("git diff-tree failed"));
        files += treeFiles(changes.raw);
        sources += attributes.out.split(QLatin1Char('\n'), Qt::SkipEmptyParts);
    }
    if (files.isEmpty()) return {};
    // check-attr wants a work tree that exists, which a new worktree's doesn't:
    // the checkout stands in for it, with the attributes file of the new one.
    QStringList attrArgs = v.gitArgs;
    if (!c.existing && !attrArgs.isEmpty()) {
        attrArgs << "--work-tree=" + c.root;
        for (const ConfigEntry& e : v.entries)
            if (e.section == QLatin1String("core") && e.name == QLatin1String("attributesfile"))
                attrArgs << "-c" << "core.attributesFile=" + e.value;
    }
    QString filter;
    QStringList users;
    for (const QString& source : std::as_const(sources)) {
        QStringList args{"check-attr", "-z", "--stdin"};
        if (!source.isEmpty()) args << "--source=" + source;
        const Git g = git(v.dir, attrArgs + (args << "filter"), 5 * 60 * 1000, files);
        const QStringList parts = g.out.split(QChar(0));  // file, "filter", its value
        if (!g.ok || parts.size() % 3 != 1) return failed + trimmedOr(g.err, QStringLiteral("git check-attr failed"));
        for (qsizetype i = 0; i + 2 < parts.size(); i += 3) {
            if (!off.contains(parts[i + 2]) || (!filter.isEmpty() && parts[i + 2] != filter)) continue;
            filter = parts[i + 2];
            if (!users.contains(parts[i])) users << parts[i];
            if (users.size() > 5) break;
        }
        if (users.size() > 5) break;
    }
    if (users.isEmpty()) return {};
    const QString named = users.mid(0, 5).join(QStringLiteral(", ")) + (users.size() > 5 ? QStringLiteral(" and others") : QString());
    return QStringLiteral("%1 use the git filter \"%2\", which Cortland doesn't run on a branch an agent can write. "
                          "Run it in a terminal.")
        .arg(named, filter);
}

Result<QStringList> checkoutArgs(const Checkout& c, bool* pruned);

} // namespace

QStringList safeHookArgs(const QString& repoRoot, const QString& worktreePath) {
    if (repoRoot.isEmpty() || !QFileInfo(repoRoot).isDir()) return kNoHooksPath;
    return hooksPathIsSafe(repoRoot, {}, repoRoot, worktreePath, false) ? QStringList() : kNoHooksPath;
}

Result<QStringList> safeCheckoutArgs(const Checkout& c) {
    for (int tries = 0;; ++tries) {
        bool pruned = false;
        const Result<QStringList> r = checkoutArgs(c, &pruned);
        if (r.value || !pruned || tries == 4) return r;
    }
}

namespace {

Result<QStringList> checkoutArgs(const Checkout& c, bool* pruned) {
    using R = Result<QStringList>;
    QList<ConfigView> views{readConfig(c.existing ? c.worktree : c.root)};
    if (!views.first().error.isEmpty()) return R::fail(views.first().error);
    // `worktree add` reads the config where it's run, then as the new worktree
    // has it. Only a conditional include makes those differ.
    std::optional<FutureGitDir> future;
    const auto looked = qScopeGuard([&] { *pruned = future && future->pruned(); });
    if (!c.existing && views.first().has(QStringLiteral("includeif"))) {
        future.emplace(c);
        if (future->args().isEmpty())
            return R::fail(QStringLiteral("couldn't read git's config as the new worktree would have it"));
        views << readConfig(c.root, future->args());
        if (!views.last().error.isEmpty()) return R::fail(views.last().error);
    }
    const AgentPlaces agent(c.root, c.worktree);
    if (agent.common.isEmpty()) return R::fail(QStringLiteral("couldn't find the repository's git directory"));
    QStringList off, hooks;
    bool safeHooksPath = !c.noHooks;
    for (const ConfigView& v : std::as_const(views)) {
        if (const QString file = agentConfigFile(v, agent); !file.isEmpty())
            return R::fail(QStringLiteral("git would read config from %1, which an agent can write, so Cortland doesn't run it. "
                                          "Run it in a terminal.")
                               .arg(file));
        // A rebase leaves its branch and comes back to it, so what's set only
        // for the branch doesn't hide what it overrides.
        const bool every = c.existing && v.has(QStringLiteral("includeif"), QStringLiteral("onbranch:"));
        safeHooksPath = safeHooksPath && hooksPathIsSafe(v.dir, v.gitArgs, c.root, c.worktree, every);
        QHash<QString, bool> safe;  // each command, by its key: the last one set counts
        QHash<QString, QString> nameOf;
        for (const ConfigEntry& e : v.entries) {
            const bool filter = e.section == QLatin1String("filter") &&
                                (e.name == QLatin1String("clean") || e.name == QLatin1String("smudge") || e.name == QLatin1String("process"));
            const bool hook = e.section == QLatin1String("hook") && e.name == QLatin1String("command");
            if (!filter && !hook) continue;
            bool ok = false;
            if (filter) {
                ok = e.value.isEmpty() || (!e.file.isEmpty() && isKnownFilterCommand(e.name, e.value, agent));
            } else {
                static const QRegularExpression onePath(QStringLiteral("^/[\\w@%+:,./-]+$"));
                ok = !c.noHooks && !e.file.isEmpty() && onePath.match(e.value).hasMatch() && !agent.holds(e.value);
            }
            const QString key = e.section + QLatin1Char('.') + e.sub + QLatin1Char('.') + e.name;
            safe[key] = ok && (!every || safe.value(key, true));
            nameOf[key] = e.sub;
        }
        for (auto it = safe.cbegin(); it != safe.cend(); ++it) {
            QStringList& list = it.key().startsWith(QLatin1String("hook.")) ? hooks : off;
            if (!it.value() && !list.contains(nameOf[it.key()])) list << nameOf[it.key()];
        }
    }
    QStringList args = safeHooksPath ? QStringList() : kNoHooksPath;
    off.sort();
    hooks.sort();
    for (const QString& name : off + hooks)
        if (name.contains(QLatin1Char('=')))
            return R::fail(QStringLiteral("git's config has a filter or hook named \"%1\", which Cortland can't turn off. "
                                          "Run it in a terminal.")
                               .arg(name));
    for (const QString& name : std::as_const(hooks)) args << "-c" << "hook." + name + ".enabled=false";
    for (const QString& name : std::as_const(off)) {
        for (const char* key : {"clean", "smudge", "process"}) args << "-c" << "filter." + name + "." + key + "=";
        // With nothing to run, git fails rather than write a file unfiltered.
        args << "-c" << "filter." + name + ".required=true";
    }
    if (off.isEmpty()) return R::ok(args);
    // As it is where the command runs: HEAD is something else in the new worktree.
    const Git commit = git(views.first().dir, {"rev-parse", "--verify", "--quiet", c.commit + "^{commit}"}, 10000);
    // A repository with no commit yet has no files to write.
    if (!c.existing && commit.code == 1) return R::ok(args);
    if (!commit.ok) return R::fail(QStringLiteral("couldn't find the commit %1").arg(c.commit));
    Checkout pinned = c;
    pinned.commit = commit.out.trimmed();
    if (const QString why = filterInUse(pinned, views.last(), off); !why.isEmpty()) return R::fail(why);
    return R::ok(args);
}

} // namespace

Result<QString> ensure(const QString& branch, const QString& directory, Source source) {
    if (!isValidBranchName(branch)) return Result<QString>::fail("git worktree failed: invalid branch name: " + branch);
    const QString root = repositoryRoot(directory);
    if (root.isEmpty()) return Result<QString>::fail(kNotARepository);
    // An existing worktree for the branch is reused, so the same split can be
    // issued again safely.
    const Git listing = git(root, {"worktree", "list", "--porcelain"});
    if (listing.ok)
        for (const Info& i : parsePorcelain(listing.out))
            if (i.branch == branch) return Result<QString>::ok(i.path);
    const QString path = pathForBranch(branch, root), folder = QFileInfo(path).absolutePath();
    const bool hadFolder = QFileInfo::exists(folder);
    QDir().mkpath(folder);
    const bool exists = git(root, {"rev-parse", "--verify", "--quiet", "refs/heads/" + branch}).ok;
    QStringList args;
    if (source != Source::Trusted) {
        Checkout c;
        c.root = root;
        c.worktree = path;
        c.branch = branch;
        c.commit = exists ? "refs/heads/" + branch : QStringLiteral("HEAD");
        c.noHooks = source == Source::SandboxWritable;
        const Result<QStringList> safe = safeCheckoutArgs(c);
        if (!safe.value) {
            if (!hadFolder) QDir().rmdir(folder);  // only if it's empty
            return Result<QString>::fail("git worktree failed: " + safe.error);
        }
        args << *safe.value;
    }
    args << "worktree" << "add";
    if (exists) args << path << branch;
    else args << "-b" << branch << path;
    const Git add = git(root, args);
    if (!add.ok) return Result<QString>::fail("git worktree failed: " + trimmedOr(add.err, "git worktree add failed"));
    copyIncluded(root, path, source);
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

QString findTool(const QString& name) {
    const QString onPath = QStandardPaths::findExecutable(name);
    if (!onPath.isEmpty()) return onPath;
    const QString home = QDir::homePath();
    return QStandardPaths::findExecutable(
        name, {home + "/.local/share/mise/shims", home + "/.local/bin", QStringLiteral("/usr/local/bin"),
               QStringLiteral("/usr/bin")});
}

int commitsAhead(const QString& directory, const QString& target, const QString& branch) {
    if (target.isEmpty() || branch.isEmpty() || target == branch) return 0;
    // Names that git would read as options aren't branches.
    if (target.startsWith('-') || branch.startsWith('-')) return 0;
    const Git g = git(directory, {"rev-list", "--count", "--end-of-options", target + ".." + branch});
    if (!g.ok) return 0;
    bool ok = false;
    const int n = g.out.trimmed().toInt(&ok);
    return ok ? n : 0;
}

QHash<QString, int> commitsAheadOf(const QString& directory, const QString& target) {
    QHash<QString, int> out;
    if (target.isEmpty()) return out;
    // One git call for every branch (git 2.41+); empty on older git, and
    // callers fall back to commitsAhead.
    const Git g = git(directory, {"for-each-ref", "--format=%(refname:short)%00%(ahead-behind:" + target + ")", "refs/heads"});
    if (!g.ok) return out;
    for (const QString& line : g.out.split('\n', Qt::SkipEmptyParts)) {
        const QStringList parts = line.split(QChar(0));
        if (parts.size() != 2) continue;
        bool ok = false;
        const int ahead = parts[1].section(' ', 0, 0).toInt(&ok);
        if (ok) out.insert(parts[0], ahead);
    }
    return out;
}

QString primaryBranch(const QString& directory) {
    const QString root = repositoryRoot(directory);
    if (root.isEmpty()) return {};
    for (const Info& i : parsePorcelain(git(root, {"worktree", "list", "--porcelain"}).out))
        if (!i.bare) return i.branch.isEmpty() ? QStringLiteral("HEAD") : i.branch;
    return {};
}

QStringList uncommittedFiles(const QString& path, int limit) {
    const Git g = git(path, {"status", "--porcelain", "--untracked-files=all", "--ignore-submodules=dirty"}, 15000);
    QStringList out;
    if (!g.ok) return out;
    for (const QString& line : g.out.split('\n', Qt::SkipEmptyParts)) {
        if (out.size() >= limit) break;
        out << line;
    }
    return out;
}

QString mergeLockPath(const QString& directory) {
#ifndef CORTLANDD_DAEMON
    if (WorkspaceBackend* b = WorkspaceBackend::current(); b && b->isRemote()) return {};
#endif
    const Git g = git(directory, {"rev-parse", "--path-format=absolute", "--git-common-dir"});
    return g.ok ? QDir(g.out.trimmed()).filePath(QStringLiteral("cortland-merge.lock")) : QString();
}

Result<QString> merge(const QString& branch, const QString& directory, int waitMs) {
    if (!isValidBranchName(branch)) return Result<QString>::fail("invalid branch name: " + branch);
    const QString root = repositoryRoot(directory);
    if (root.isEmpty()) return Result<QString>::fail(kNotARepository);
    // Held from the first look at the checkout to the end: a merge going on
    // elsewhere would read as uncommitted changes.
    const QString lockPath = mergeLockPath(root);
    QLockFile lock(lockPath);
    lock.setStaleLockTime(0);  // only its holder's death frees it, not its age
    if (!lockPath.isEmpty() && !lock.tryLock(waitMs))
        return Result<QString>::fail(
            lock.error() == QLockFile::LockFailedError
                ? QStringLiteral("Another merge is still going on in this repository; try again once it's done.")
                : QStringLiteral("Couldn't lock %1 to merge.").arg(lockPath));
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
    const Git g = git(primary, {"merge", "--no-stat", "--end-of-options", branch});
    if (!g.ok) {
        // Only this merge, never one somebody else has going there.
        const Git ours = git(primary, {"rev-parse", "--verify", "--quiet", branch + "^{commit}"});
        const Git merging = git(primary, {"rev-parse", "--verify", "--quiet", "MERGE_HEAD"});
        if (ours.ok && merging.ok && ours.out == merging.out) git(primary, {"merge", "--abort"});
        return Result<QString>::fail(trimmedOr(g.out + "\n" + g.err, "git merge failed"));
    }
    return Result<QString>::ok(g.out.trimmed());
}

bool isDirty(const QString& path) {
    const Git g = git(path, {"status", "--porcelain", "--ignore-submodules=dirty"}, 60000);
    return !g.ok || !g.out.trimmed().isEmpty();
}

std::optional<StatusSummary> statusSummary(const QString& path) {
    const Git g = git(path, {"status", "--porcelain", "--ignore-submodules=dirty"}, 60000);
    if (!g.ok) return std::nullopt;
    StatusSummary s;
    static const QStringList conflictCodes{"DD", "AU", "UD", "UA", "DU", "AA", "UU"};
    for (const QString& line : g.out.split('\n', Qt::SkipEmptyParts)) {
        if (conflictCodes.contains(line.left(2))) ++s.conflicted;
        else ++s.changed;
    }
    return s;
}

QString removeMessage(const QString& name, const std::optional<StatusSummary>& summary, bool hasPane, int ahead,
                      const QString& target) {
    // The worktree goes; the branch and its commits don't.
    QString kept;
    if (ahead > 0 && !target.isEmpty())
        kept = QLatin1Char(' ') +
               (ahead == 1 ? QCoreApplication::translate("Worktrees", "The branch keeps its 1 commit not in %1.").arg(target)
                           : QCoreApplication::translate("Worktrees", "The branch keeps its %1 commits not in %2.")
                                 .arg(ahead)
                                 .arg(target));
    if (!summary)
        return QCoreApplication::translate("Worktrees", "%1's status could not be read. Removing it may delete local work.").arg(name) + kept;
    QStringList clauses;
    if (summary->changed > 0)
        clauses << (summary->changed == 1 ? QCoreApplication::translate("Worktrees", "1 changed file")
                                          : QCoreApplication::translate("Worktrees", "%1 changed files").arg(summary->changed));
    if (summary->conflicted > 0) clauses << QCoreApplication::translate("Worktrees", "%1 conflicted").arg(summary->conflicted);
    if (hasPane) clauses << QCoreApplication::translate("Worktrees", "an active agent pane");
    if (clauses.isEmpty()) return QCoreApplication::translate("Worktrees", "%1 is clean. Remove its worktree?").arg(name) + kept;
    QString joined;
    if (clauses.size() == 1) joined = clauses[0];
    else if (clauses.size() == 2) joined = clauses[0] + QCoreApplication::translate("Worktrees", " and ") + clauses[1];
    else joined = clauses.mid(0, clauses.size() - 1).join(", ") + QCoreApplication::translate("Worktrees", ", and ") + clauses.last();
    return QCoreApplication::translate("Worktrees", "%1 has %2. Removing it may delete local work.").arg(name, joined) + kept;
}

} // namespace worktree

// --- model --------------------------------------------------------------------------------

WorktreeModel::WorktreeModel(QObject* parent) : QObject(parent) {
#ifndef CORTLANDD_DAEMON
    connectToBackend();
    connect(WorkspaceBackend::notifier(), &WorkspaceBackendNotifier::currentChanged, this, [this] {
        connectToBackend();
        emit changed();
    });
#endif
}

void WorktreeModel::connectToBackend() {
#ifndef CORTLANDD_DAEMON
    disconnect(m_backendReconnectConn);
    disconnect(m_backendGitMissingConn);
    if (WorkspaceBackend* b = WorkspaceBackend::current(); b && b->isRemote()) {
        m_backendGitMissingConn = connect(b, &WorkspaceBackend::gitMissingChanged, this, [this, b] {
            if (b->gitMissing()) {
                m_root.clear();
                m_items.clear();
                clearMessage();
                emit changed();
            } else {
                emit changed();
                if (!m_directory.isEmpty()) refresh(m_directory);
            }
        });
        m_backendReconnectConn = connect(b, &WorkspaceBackend::reconnected, this, [this] {
            if (!m_directory.isEmpty()) refresh(m_directory);
        });
    }
#endif
}

QString WorktreeModel::gitMissingMessage() const {
#ifndef CORTLANDD_DAEMON
    if (WorkspaceBackend* b = WorkspaceBackend::current(); b && b->isRemote() && b->gitMissing()) {
        return b->gitMissingMessage();
    }
#endif
    return {};
}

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
#ifndef CORTLANDD_DAEMON
    if (WorkspaceBackend* b = WorkspaceBackend::current(); b && b->isRemote()) {
        b->recheckToolsAsync();
        if (b->gitMissing()) {
            m_root.clear();
            m_items.clear();
            clearMessage();
            emit changed();
            return;
        }
    }
#endif
    const QString dir = m_directory;
    const worktree::SandboxRoots sandboxRoots = m_sandboxRoots ? m_sandboxRoots() : worktree::SandboxRoots();
    const int generation = ++m_refreshGeneration;
    struct Listing {
        QString root;
        QVariantList items;
    };
    runInBackground(
        [dir, sandboxRoots] {
            Listing l;
            l.root = worktree::repositoryRoot(dir);
            if (l.root.isEmpty()) return l;
            if (!worktree::sandboxWorkspaceHolding(l.root, sandboxRoots).isEmpty()) return Listing{};
            const auto r = worktree::list(dir);
            const QList<worktree::Info> infos = r.value.value_or(QList<worktree::Info>{});
            QString primaryBranch;
            for (const worktree::Info& i : infos) {
                if (!i.bare) { primaryBranch = i.branch.isEmpty() ? QStringLiteral("HEAD") : i.branch; break; }
            }
            bool first = true;
            const QHash<QString, int> aheadOf = worktree::commitsAheadOf(l.root, primaryBranch);
            for (const worktree::Info& i : infos) {
                if (i.bare) continue;
                const auto summary = worktree::statusSummary(i.path);
                const int ahead = first ? 0
                                  : aheadOf.contains(i.branch) ? aheadOf.value(i.branch)
                                                               : worktree::commitsAhead(l.root, primaryBranch, i.branch);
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
        [this, generation](const Listing& l) {
            if (generation != m_refreshGeneration) return;  // a newer one is on its way
            m_root = l.root;
            m_items = l.items;
            if (!m_message.isEmpty() && primaryPath() != m_messageRoot) clearMessage();
            emit changed();
        });
}

void WorktreeModel::create(const QString& branch, const QString& agent, bool sandbox, bool network) {
    const QString dir = m_root.isEmpty() ? m_directory : m_root;
    const QString root = primaryPath();
    runInBackground([branch, dir] { return worktree::ensure(branch.trimmed(), dir); },
                    [this, agent, sandbox, network, root](const worktree::Result<QString>& r) {
                        if (!r.value) return setMessage(r.error, root);
                        setMessage({}, root);
                        emit openRequested(*r.value, agent, sandbox, network);
                        refresh({});
                    },
                    tr("Creating '%1'…").arg(branch.trimmed()));
}

void WorktreeModel::remove(const QString& path, const QString& branch, bool force, const QString& primary) {
    runInBackground(
        [path, branch, force, primary] {
            // Run from the main checkout: the worktree's own folder goes away.
            const auto listed = worktree::list(primary);
            if (!listed.value) return worktree::Result<QString>::fail(listed.error);
            for (const worktree::Info& i : *listed.value)
                if (i.path == path && i.branch == branch) return worktree::remove(branch, primary, force);
            return worktree::Result<QString>::fail(tr("'%1' is no longer checked out in %2.").arg(branch, path));
        },
        [this, path, primary](const worktree::Result<QString>& r) {
            const bool ok = r.value.has_value();
            // The folder the list was read from may have gone with it.
            if (ok && (m_directory == path || m_directory.startsWith(path + '/'))) m_directory = primary;
            setMessage(ok ? QString() : r.error, primary);
            if (ok) emit removed(path, primary);
            refresh({});
        },
        tr("Removing '%1'…").arg(branch));
}

QString WorktreeModel::primaryPath() const {
    for (const QVariant& v : std::as_const(m_items))
        if (v.toMap().value("primary").toBool()) return v.toMap().value("path").toString();
    return m_root;
}

void WorktreeModel::merge(const QString& path, const QString& branch, const QString& primary, const QString& target) {
    setMessage({}, primary);
    runInBackground([branch, primary] { return worktree::merge(branch, primary); },
                    [this, branch, target, primary, path](const worktree::Result<QString>& r) {
                        if (r.value) {
                            setMessage(tr("✓ Merged '%1' into '%2'").arg(branch, target), primary, QStringLiteral("ok"),
                                       *r.value);
                            emit mergeSucceeded(branch, path);
                        } else
                            setMessage(tr("✗ Merge of '%1' into '%2' failed").arg(branch, target), primary,
                                       QStringLiteral("error"), r.error);
                        refresh({});
                    },
                    tr("Merging '%1' into '%2'…").arg(branch, target));
}

void WorktreeModel::commitAndMerge(const QString& path, const QString& branch, const QString& message,
                                   const QString& primary, const QString& target) {
    const QString dir = primary;
    const QString root = primary;
    setMessage({}, root);
    struct Outcome {
        bool committed = false;
        bool merged = false;
        QString output;
        QString error;
    };
    runInBackground(
        [path, branch, dir, message] {
            Outcome o;
            const auto committed = worktree::commitAll(path, message);
            if (!committed.value) {
                o.error = committed.error;
                return o;
            }
            o.committed = true;
            const auto merged = worktree::merge(branch, dir);
            o.merged = bool(merged.value);
            o.output = merged.value.value_or(QString());
            o.error = merged.error;
            return o;
        },
        [this, branch, target, root, path](const Outcome& o) {
            if (o.merged) {
                setMessage(tr("✓ Committed & merged '%1' into '%2'").arg(branch, target), root, QStringLiteral("ok"),
                           o.output);
                emit mergeSucceeded(branch, path);
            } else if (o.committed) {
                // The commit stays on the branch; only the merge needs redoing.
                setMessage(tr("✗ Committed in '%1', but merging into '%2' failed").arg(branch, target), root,
                           QStringLiteral("error"), o.error);
            } else {
                setMessage(tr("✗ Commit in '%1' failed; nothing was merged").arg(branch), root, QStringLiteral("error"),
                           o.error);
            }
            refresh({});
        },
        tr("Committing & merging '%1'…").arg(branch));
}

void WorktreeModel::prune() {
    const QString dir = m_root.isEmpty() ? m_directory : m_root;
    const QString root = primaryPath();
    runInBackground([dir] { return worktree::prune(dir); },
                    [this, root](const worktree::Result<QString>& r) {
                        setMessage(r.value ? (r.value->isEmpty() ? tr("Nothing to prune.") : *r.value) : r.error, root);
                        refresh({});
                    },
                    tr("Pruning…"));
}

void WorktreeModel::removeCheck(const QString& path, const QString& name, bool hasPane, const QString& target) {
    const QString root = m_root.isEmpty() ? m_directory : m_root;
    auto* watcher = new QFutureWatcher<QVariantMap>(this);
    connect(watcher, &QFutureWatcher<QVariantMap>::finished, this, [this, watcher] {
        emit removeChecked(watcher->result());
        watcher->deleteLater();
    });
    watcher->setFuture(QtConcurrent::run([root, path, name, hasPane, target] {
        const auto summary = worktree::statusSummary(path);
        const int ahead = worktree::commitsAhead(root, target, name);
        const bool dirty = !summary || !summary->clean();
        return QVariantMap{{"path", path},
                           {"branch", name},
                           {"message", worktree::removeMessage(name, summary, hasPane, ahead, target)},
                           {"force", dirty},
                           {"warn", dirty || hasPane}};
    }));
}

void WorktreeModel::checkMerge(const QString& path, const QString& branch, const QString& target) {
    const QString root = m_root.isEmpty() ? m_directory : m_root;
    auto* watcher = new QFutureWatcher<QVariantMap>(this);
    connect(watcher, &QFutureWatcher<QVariantMap>::finished, this, [this, watcher] {
        emit mergeChecked(watcher->result());
        watcher->deleteLater();
    });
    watcher->setFuture(QtConcurrent::run([root, path, branch, target] {
        const int ahead = worktree::commitsAhead(root, target, branch);
        const auto summary = worktree::statusSummary(path);
        const int uncommitted = summary ? (summary->changed + summary->conflicted) : 0;
        const QStringList files = uncommitted > 0 ? worktree::uncommittedFiles(path) : QStringList();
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
        return QVariantMap{{"path", path},       {"branch", branch},           {"canMerge", ahead > 0},
                           {"message", message}, {"ahead", ahead},             {"uncommitted", uncommitted},
                           {"files", files},     {"moreFiles", uncommitted > files.size()}};
    }));
}
