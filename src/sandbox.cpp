#include "sandbox.h"

#include "pathutil.h"

#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QJsonDocument>
#include <QJsonObject>
#include <QSaveFile>
#include <QMap>
#include <QProcess>
#include <QProcessEnvironment>
#include <QSet>
#include <QStandardPaths>
#include <QVariantMap>

namespace Sandbox {
namespace {

QString g_bwrapOverride;

// The system, read-only. A merged-/usr link (/bin -> usr/bin) is recreated as
// the same link rather than mounted twice.
const char* const kSystemRoots[] = {"/usr", "/bin", "/sbin", "/lib", "/lib64", "/lib32", "/etc", "/opt"};

// Shell startup files, editor and tool configuration: read-only, so nothing
// in the sandbox can plant a command that runs later outside it.
const char* const kHomeReadOnly[] = {
    // Shells.
    ".bashrc", ".bash_profile", ".bash_login", ".bash_logout", ".profile", ".inputrc",
    ".zshrc", ".zshenv", ".zprofile", ".zlogin", ".zsh", ".config/zsh", ".p10k.zsh", ".oh-my-zsh",
    ".local/share/zinit", ".config/fish", ".config/starship.toml", ".terminfo",
    // Editors and multiplexers.
    ".config/nvim", ".config/helix", ".vimrc", ".vim", ".tmux.conf", ".config/tmux",
    // Tools.
    ".gitconfig", ".config/git", ".config/mise", ".config/direnv",
    // Of Cortland's folder, only what shells and agents inside use: never the
    // folder, which holds the real control socket (bound again in a takeover,
    // which would uncover it through a mount of the folder).
    ".config/cortland/shell-integration", ".config/cortland/shims", ".config/cortland/approval-mode-sandbox",
    // Where agents and their runtimes are installed.
    ".local/bin", ".local/share/mise", ".local/share/claude", ".local/share/pnpm", ".local/share/fnm",
    ".nvm", ".bun", ".volta", ".cargo", ".rustup", ".npm-global", ".pyenv", ".fnm", ".asdf", ".sdkman",
};

// Agent state and auth: read-write, or the agents can't run. (Their
// configuration inside is mounted back read-only: kAgentConfig.) ~/.cache
// and ~/.npm aren't here: what a sandbox caches is discarded with it (home is
// a tmpfs), so it can't leave anything behind, such as a poisoned npx cache
// entry, that a tool outside would load or run.
const char* const kHomeReadWrite[] = {
    ".claude", ".codex", ".pi", ".gemini", ".antigravity",
};

// Inside the agent folders above: settings, hooks, instructions, skills,
// plugins and installs, which an agent outside the sandbox would load or
// run. Read-only. One table, so a protected path and its stand-in can't
// drift apart: a missing one is created first (ensureProtectedPlaceholders)
// as a file with `content` or a folder, or else the sandbox could create it
// inside the read-write folder around it. `NoStandIn` is for the few whose
// mere presence changes what the agent does (an empty SYSTEM.md replaces the
// system prompt, an AGENTS.override.md hides AGENTS.md, an empty .claude/local
// looks like a broken local install) or that are installs: those are only
// protected when they already exist.
enum class Kind { File, Folder, NoStandIn };
struct AgentConfig {
    const char* path;
    Kind kind;
    const char* content = "";  // for a File
};
const AgentConfig kAgentConfig[] = {
    // Claude Code.
    {".claude/settings.json", Kind::File, "{}\n"},
    {".claude/settings.local.json", Kind::File, "{}\n"},
    {".claude/CLAUDE.md", Kind::File},
    {".claude/hooks", Kind::Folder},
    {".claude/commands", Kind::Folder},
    {".claude/agents", Kind::Folder},
    {".claude/skills", Kind::Folder},
    {".claude/plugins", Kind::Folder},
    {".claude/output-styles", Kind::Folder},
    {".claude/themes", Kind::Folder},
    {".claude/keybindings.json", Kind::NoStandIn},
    {".claude/local", Kind::NoStandIn},
    {".claude/bin", Kind::NoStandIn},
    // Codex.
    {".codex/config.toml", Kind::File},
    {".codex/AGENTS.md", Kind::File},
    {".codex/AGENTS.override.md", Kind::NoStandIn},
    {".codex/prompts", Kind::Folder},
    {".codex/rules", Kind::Folder},
    {".codex/skills", Kind::Folder},
    {".codex/hooks.json", Kind::File, "{\"hooks\": {}}\n"},
    {".codex/packages", Kind::NoStandIn},
    // Gemini and Antigravity's CLI.
    {".gemini/settings.json", Kind::File, "{}\n"},
    {".gemini/GEMINI.md", Kind::File},
    {".gemini/commands", Kind::Folder},
    {".gemini/extensions", Kind::Folder},
    {".gemini/skills", Kind::Folder},
    {".gemini/config/config.json", Kind::NoStandIn},
    {".gemini/config/hooks.json", Kind::File, "{}\n"},
    {".gemini/config/mcp_config.json", Kind::File},
    {".gemini/config/skills", Kind::Folder},
    {".gemini/antigravity-cli/settings.json", Kind::NoStandIn},
    {".gemini/antigravity-cli/bin", Kind::NoStandIn},
    {".gemini/antigravity-cli/builtin", Kind::NoStandIn},
    {".gemini/antigravity-cli/updater", Kind::NoStandIn},
    // Antigravity: its settings, hooks, MCP servers and extensions.
    {".antigravity/settings.json", Kind::File, "{}\n"},
    {".antigravity/hooks.json", Kind::File, "{}\n"},
    {".antigravity/mcp_config.json", Kind::File, "{}\n"},
    {".antigravity/argv.json", Kind::NoStandIn},
    {".antigravity/extensions", Kind::Folder},
    {".antigravity/skills", Kind::Folder},
    // Pi.
    {".pi/agent/settings.json", Kind::File, "{}\n"},
    {".pi/agent/extensions", Kind::Folder},
    {".pi/agent/skills", Kind::Folder},
    {".pi/agent/prompts", Kind::Folder},
    {".pi/agent/themes", Kind::Folder},
    {".pi/agent/AGENTS.md", Kind::File},
    {".pi/agent/SYSTEM.md", Kind::NoStandIn},
};
// Inside those agent folders: what the agent itself runs or acts on later
// without asking anyone, and that's only ever its own. Claude Code sources a
// file from shell-snapshots before each Bash command, and the scripts hooks
// leave in session-env; it starts what jobs and daemon describe as
// background sessions; Codex sources its shell_snapshots the same way.
// Shared with the person's own sessions outside, a sandbox could have one of
// those run its commands, so each sandbox gets a private, empty, writable
// tmpfs there instead: its agents still work, and it never sees or touches
// the host's. (Transcripts, history and auth stay shared.)
const char* const kAgentPrivateState[] = {
    ".claude/shell-snapshots", ".claude/session-env", ".claude/jobs", ".claude/daemon", ".codex/shell_snapshots",
};
// Agent folders whose top-level scripts (a status line command, say) are
// read-only too.
const char* const kAgentDirs[] = {".claude", ".codex", ".gemini", ".gemini/antigravity-cli", ".pi/agent", ".antigravity"};

// In the workspace: a project's agent settings and hooks, which an agent
// started there outside the sandbox would load. Read-only when present.
// Unlike the folders below, a missing one gets no stand-in: an untracked file
// would show up in `git status`, and a new .envrc makes direnv warn that it
// is blocked. What's left open is gated outside anyway: direnv runs a new or
// changed .envrc only after `direnv allow`, and Claude Code asks before
// starting a project's new .mcp.json servers.
const char* const kWorkspaceConfig[] = {".mcp.json", ".envrc"};
// Whole folders of a project's agent configuration (settings, hooks, skills,
// commands), read-only. A missing one is created empty first
// (ensureProtectedPlaceholders; git doesn't see empty folders), or the
// sandbox could create it with hooks in it.
// .cortland holds the task files Cortland itself writes (tasks/<id>.md): a
// sandboxed agent must not plant a symlink or a forged task there.
const char* const kWorkspaceConfigDirs[] = {".claude", ".codex", ".gemini", ".agents", ".pi", ".cortland"};
// Inside those, what an agent is asked to write itself: handoff documents
// (handoff.cpp). Writable again, with a stand-in like the folders above.
const char* const kWorkspaceWritableDirs[] = {".cortland/handoffs"};

// The environment kept inside (envToUnset).
const char* const kEnvKeep[] = {
    "PATH", "HOME", "USER", "LOGNAME", "SHELL", "TERM", "COLORTERM", "LANG", "LANGUAGE", "TZ", "HOSTNAME",
    "EDITOR", "VISUAL", "PAGER", "MANPAGER", "LESS", "XDG_CONFIG_HOME", "XDG_DATA_HOME", "XDG_CACHE_HOME",
    "XDG_STATE_HOME", "XDG_DATA_DIRS", "XDG_CONFIG_DIRS", "NVM_DIR", "BUN_INSTALL", "CARGO_HOME", "RUSTUP_HOME",
    "PNPM_HOME", "VOLTA_HOME", "GOPATH", "GOROOT", "PYENV_ROOT", "JAVA_HOME", "MISE_DATA_DIR", "MISE_CONFIG_DIR",
    "MISE_SHELL", "ZDOTDIR", "STARSHIP_CONFIG",
};
const char* const kEnvKeepPrefixes[] = {"LC_", "CORTLAND_", "TERM_PROGRAM"};

QString expandHome(const QString& path, const QString& home) { return pathutil::expandHome(path, home); }

// Whether `path` is `root` or inside it, by whole components.
bool within(const QString& path, const QString& root) { return pathutil::isWithin(path, root); }

struct Bind {
    QString source;
    bool writable = false;
    bool tmpfs = false;  // a private empty tmpfs (--tmpfs), no source
};

struct Mounts {
    // Bind mounts by destination. Sorted by path, a parent always comes
    // before what's mounted inside it, so a read-only file inside a
    // read-write folder is mounted over it.
    QMap<QString, Bind> binds;
    static QString usable(const QString& path) {
        const QString p = QDir::cleanPath(path);
        if (p.isEmpty() || !p.startsWith('/') || !QFileInfo::exists(p)) return {};
        return p;
    }
    // Same source and destination; read-write wins over read-only.
    void add(const QString& path, bool writable) {
        const QString p = usable(path);
        if (p.isEmpty()) return;
        auto it = binds.find(p);
        if (it == binds.end()) binds.insert(p, {p, writable});
        else if (it->tmpfs) *it = {p, writable};  // the person's extras can open it up again
        else it->writable = it->writable || writable;
    }
    // A private, empty, writable tmpfs at `path`, over whatever a folder
    // around it brings in. Only inside a folder that exists (anywhere else
    // home's own tmpfs already hides it), and only at a real folder or
    // nothing (bwrap makes the mount point): a file can't take the mount,
    // and bwrap would follow a link to wherever it leads.
    void privateTmpfs(const QString& path) {
        const QString p = QDir::cleanPath(path);
        const QFileInfo info(p);
        if (!QFileInfo(info.path()).isDir()) return;
        if (info.isSymLink() || (info.exists() && !info.isDir())) return;
        binds.insert(p, {QString(), true, true});
    }
    // Read-only, whatever was asked for it before (only a later add, the
    // person's extra_rw, can raise it again).
    void protect(const QString& path) {
        const QString p = usable(path);
        if (!p.isEmpty()) binds.insert(p, {p, false});
    }
    void addFrom(const QString& source, const QString& destination, bool writable) {
        if (!QFileInfo::exists(source)) return;
        binds.insert(QDir::cleanPath(destination), {source, writable});
    }
};

bool isScript(const QFileInfo& f) {
    static const QStringList suffixes = {"sh", "bash", "zsh", "fish", "py", "js", "mjs", "cjs", "ts", "rb", "pl"};
    return f.isFile() && (f.isExecutable() || suffixes.contains(f.suffix().toLower()));
}

// The git directories of a repository's submodules (.git/modules/..., nested
// for submodules of submodules): each has its own config and hooks.
QStringList submoduleGitDirs(const QString& gitDir) {
    QStringList out;
    QStringList pending{gitDir + "/modules"};
    int visited = 0;
    while (!pending.isEmpty() && visited < 2000) {
        const QDir dir(pending.takeFirst());
        for (const QFileInfo& f : dir.entryInfoList(QDir::Dirs | QDir::NoDotAndDotDot | QDir::Hidden | QDir::NoSymLinks)) {
            ++visited;
            if (QFileInfo(f.filePath() + "/HEAD").isFile()) {
                out << f.filePath();
                pending << f.filePath() + "/modules";
            } else {
                pending << f.filePath();  // a submodule name with slashes
            }
        }
    }
    return out;
}

// A git directory mounted read-write, as its own mount (so it can't be
// renamed away and replaced), with what git reads as configuration or runs
// read-only: config, hooks, the list of linked worktrees, and the same in
// each submodule's git directory.
void addGitDir(Mounts& m, const QString& gitDir) {
    if (!QFileInfo(gitDir).isDir()) return;
    m.add(gitDir, true);
    for (const QString& dir : QStringList{gitDir} + submoduleGitDirs(gitDir)) {
        for (const char* rel : {"config", "config.worktree", "hooks", "worktrees"})
            m.protect(dir + '/' + QLatin1String(rel));
        const QDir worktrees(dir + "/worktrees");
        for (const QString& name : worktrees.entryList(QDir::Dirs | QDir::NoDotAndDotDot | QDir::Hidden))
            for (const char* rel : {"commondir", "gitdir", "config.worktree"})
                m.protect(worktrees.filePath(name) + '/' + QLatin1String(rel));
    }
}

// Other repositories inside a workspace (vendored checkouts, a folder of
// repositories, submodule checkouts): their .git, a few levels down, skipping
// folders that only hold dependencies or build output.
QStringList nestedDotGits(const QString& workspace) {
    static const QSet<QString> skip = {"node_modules", ".git", "target", "dist", "build", ".venv", "venv",
                                       ".cache", "__pycache__", ".next", ".gradle"};
    QStringList out;
    QList<std::pair<QString, int>> pending{{workspace, 0}};
    int visited = 0;
    while (!pending.isEmpty() && visited < 5000) {
        const auto [path, depth] = pending.takeFirst();
        const QDir dir(path);
        for (const QFileInfo& f : dir.entryInfoList(QDir::Dirs | QDir::NoDotAndDotDot | QDir::Hidden | QDir::NoSymLinks)) {
            ++visited;
            if (skip.contains(f.fileName())) continue;
            if (QFileInfo::exists(f.filePath() + "/.git")) out << f.filePath() + "/.git";
            if (depth < 3) pending.append({f.filePath(), depth + 1});
        }
    }
    return out;
}

QString gitDirFromFile(const QString& workspace) {
    QFile f(QDir(workspace).filePath(".git"));
    if (!f.open(QIODevice::ReadOnly)) return {};
    const QString line = QString::fromUtf8(f.readLine()).trimmed();
    if (!line.startsWith("gitdir:")) return {};
    QString gitDir = line.mid(7).trimmed();
    if (QDir::isRelativePath(gitDir)) gitDir = QDir(workspace).filePath(gitDir);
    return QDir::cleanPath(gitDir);
}

QString resolvedFrom(const QString& dir, const QString& path) {
    return QDir::isRelativePath(path) ? dir + '/' + path : path;
}

// The path a git metadata file (`gitdir`, `commondir`) holds. Like git, only
// line ends are dropped from it.
QString pathFromFile(const QString& file) {
    QFile f(file);
    if (!QFileInfo(file).isFile() || !f.open(QIODevice::ReadOnly)) return {};
    QByteArray text = f.read(64 * 1024);
    while (text.endsWith('\n') || text.endsWith('\r')) text.chop(1);
    return QString::fromUtf8(text);
}

// Whether the repository at `common` lists `gitDir` as one of its linked
// worktrees, checked out at `workspace`. All three are real paths.
bool worktreePointsBack(const QString& gitDir, const QString& common, const QString& workspace) {
    // Metadata kept anywhere else is not the repository's own: a planted
    // folder can bring some that names both the repository and itself.
    if (QFileInfo(gitDir).path() != QFileInfo(common + "/worktrees").canonicalFilePath()) return false;
    const QString named = pathFromFile(gitDir + "/gitdir");
    if (named.isEmpty()) return false;
    // The folder's real path, not the file's: a planted .git that links to
    // the real worktree's .git file would have the same real path.
    const QFileInfo dotGit(resolvedFrom(gitDir, named));
    return dotGit.fileName() == QLatin1String(".git") && QFileInfo(dotGit.path()).canonicalFilePath() == workspace;
}

// One setting from one git config file, read by git itself so that quoting
// and the rest match; empty when it's not set or can't be read. Only that
// file is read: no includes, and no repository around it.
QString gitConfigValue(const QString& file, const QStringList& query) {
    if (!QFileInfo(file).isFile()) return {};
    QProcess p;
    QProcessEnvironment env = QProcessEnvironment::systemEnvironment();
    for (const char* name : {"GIT_DIR", "GIT_WORK_TREE", "GIT_COMMON_DIR"}) env.remove(QLatin1String(name));
    p.setProcessEnvironment(env);
    p.setWorkingDirectory(QStringLiteral("/"));
    p.start(QStringLiteral("git"), QStringList{"config", "--file", file, "--no-includes", "--null"} + query);
    if (!p.waitForFinished(5000)) {
        p.kill();
        p.waitForFinished(1000);
        return {};
    }
    if (p.exitStatus() != QProcess::NormalExit || p.exitCode() != 0) return {};
    QByteArray value = p.readAllStandardOutput();
    if (value.endsWith('\0')) value.chop(1);
    return QString::fromUtf8(value);
}

// Whether the submodule repository at `gitDir` is checked out at
// `workspace`: its core.worktree says so. Both are real paths.
bool submodulePointsBack(const QString& gitDir, const QString& workspace) {
    const QString config = gitDir + "/config";
    const QStringList query{"--get", "core.worktree"};
    QString named;
    // `git sparse-checkout set` moves it to config.worktree, which overrides
    // config once the extension is on.
    if (gitConfigValue(config, {"--type=bool", "--get", "extensions.worktreeConfig"}) == QLatin1String("true"))
        named = gitConfigValue(gitDir + "/config.worktree", query);
    if (named.isEmpty()) named = gitConfigValue(config, query);
    return !named.isEmpty() && QFileInfo(resolvedFrom(gitDir, named)).canonicalFilePath() == workspace;
}

} // namespace

void setBwrapPathOverride(const QString& path) { g_bwrapOverride = path; }

QString bwrapPath() {
    if (!g_bwrapOverride.isEmpty())
        return QFileInfo(g_bwrapOverride).isExecutable() ? g_bwrapOverride : QString();
    return QStandardPaths::findExecutable(QStringLiteral("bwrap"));
}

bool available() { return !bwrapPath().isEmpty(); }

const QStringList& sensitiveHomePaths() {
    static const QStringList paths = {
        ".ssh", ".aws", ".gnupg", ".kube", ".netrc", ".config/gh", ".docker", ".password-store",
        ".git-credentials", ".config/gcloud", ".azure", ".local/share/keyrings",
    };
    return paths;
}

QString resolveGitCommonDir(const QString& workspaceRoot) {
    const QString workspace = QFileInfo(workspaceRoot).canonicalFilePath();
    if (workspace.isEmpty() || !QFileInfo(workspace + "/.git").isFile()) return {};
    const QString named = gitDirFromFile(workspace);
    const QString gitDir = named.isEmpty() ? QString() : QFileInfo(named).canonicalFilePath();
    if (gitDir.isEmpty()) return {};
    // A linked worktree's gitdir names the shared directory in `commondir`
    // (usually ../..); a submodule's gitdir is its whole repository.
    QString common = gitDir;
    const QFileInfo commonFile(gitDir + "/commondir");
    const bool linked = commonFile.exists() || commonFile.isSymLink();
    if (linked) {
        const QString path = pathFromFile(commonFile.filePath());
        common = path.isEmpty() ? QString() : QFileInfo(resolvedFrom(gitDir, path)).canonicalFilePath();
    }
    // Only something that looks like a git directory: a .git file pointing
    // at, say, ~/.ssh would otherwise have it mounted read-write.
    if (common.isEmpty() || !QFileInfo(common + "/HEAD").isFile() || !QFileInfo(common + "/objects").isDir())
        return {};
    // And only one that points back here: anyone can write a .git file that
    // names somebody else's repository.
    if (!(linked ? worktreePointsBack(gitDir, common, workspace) : submodulePointsBack(gitDir, workspace))) return {};
    return common;
}

QString workspaceRootFor(const QString& directory) {
    const QString start = QFileInfo(directory).canonicalFilePath();
    if (start.isEmpty()) return QDir::cleanPath(directory);
    QDir dir(start);
    while (true) {
        if (QFileInfo::exists(dir.filePath(".git"))) return dir.absolutePath();
        if (!dir.cdUp()) return start;
    }
}

Placement place(const QString& startDirectory, const QVariantMap& confine, const QString& homeDir) {
    const QString home = QDir::cleanPath(homeDir.isEmpty() ? QDir::homePath() : homeDir);
    const QString start = startDirectory.isEmpty() ? home : startDirectory;
    const QString canonicalStart = QFileInfo(start).canonicalFilePath();
    Placement p;
    if (!confine.contains(QStringLiteral("root"))) {
        p.workspaceRoot = workspaceRootFor(start);
        p.gitCommonDir = resolveGitCommonDir(p.workspaceRoot);
        p.workingDirectory = canonicalStart.isEmpty() ? QDir::cleanPath(start) : canonicalStart;
        return p;
    }
    const QString root = confine.value(QStringLiteral("root")).toString();
    QString canonicalRoot = root.isEmpty() ? QString() : QFileInfo(root).canonicalFilePath();
    if (!canonicalRoot.isEmpty() && !mountsWorkspace(canonicalRoot, home)) canonicalRoot.clear();
    if (canonicalRoot.isEmpty()) {
        // No workspace: an empty home, starting there.
        p.workspaceRoot = home;
        p.workingDirectory = home;
        return p;
    }
    p.workspaceRoot = canonicalRoot;
    // A saved git directory is only ever taken away: kept while the workspace
    // still resolves to it, never replaced by what its .git says now.
    const QVariant saved = confine.value(QStringLiteral("gitCommonDir"));
    const bool hasSaved = confine.contains(QStringLiteral("gitCommonDir"));
    if (!hasSaved || !saved.toString().isEmpty()) {
        const QString found = resolveGitCommonDir(canonicalRoot);
        if (!hasSaved || QFileInfo(saved.toString()).canonicalFilePath() == found) p.gitCommonDir = found;
    }
    p.workingDirectory = within(canonicalStart, canonicalRoot) ? canonicalStart : canonicalRoot;
    return p;
}

bool mountsWorkspace(const QString& workspaceRoot, const QString& homeDir) {
    if (workspaceRoot.isEmpty()) return false;
    const QString workspace = QDir::cleanPath(workspaceRoot);
    const QString home = QDir::cleanPath(homeDir.isEmpty() ? QDir::homePath() : homeDir);
    if (workspace == "/" || within(home, workspace)) return false;
    const QString canonicalHome = QFileInfo(home).canonicalFilePath();
    return canonicalHome.isEmpty() || !within(canonicalHome, workspace);
}

QStringList buildArgs(const QString& program, const QStringList& args, const Options& opts) {
    const QString home = QDir::cleanPath(opts.homeDir.isEmpty() ? QDir::homePath() : opts.homeDir);
    QStringList out;

    for (const char* root : kSystemRoots) {
        const QString path = QString::fromLatin1(root);
        const QFileInfo info(path);
        if (info.isSymLink()) out << "--symlink" << info.symLinkTarget() << path;
        else if (info.isDir()) out << "--ro-bind" << path << path;
    }
    out << "--dev" << "/dev" << "--proc" << "/proc" << "--tmpfs" << "/tmp";
    // Home starts empty; only what's listed below comes back into it.
    out << "--tmpfs" << home;

    Mounts m;
    if (opts.allowNetwork) {
        // /etc/resolv.conf is often a link into /run (systemd-resolved,
        // NetworkManager); its target has to be there for DNS to work.
        const QString resolv = QFileInfo(QStringLiteral("/etc/resolv.conf")).canonicalFilePath();
        if (resolv.startsWith("/run/")) m.add(QFileInfo(resolv).absolutePath(), false);
        m.add(QStringLiteral("/run/systemd/resolve"), false);
    }
    for (const char* rel : kHomeReadOnly) m.add(home + '/' + QLatin1String(rel), false);
    for (const char* rel : kHomeReadWrite) m.add(home + '/' + QLatin1String(rel), true);
    for (const AgentConfig& c : kAgentConfig) m.protect(home + '/' + QLatin1String(c.path));
    for (const char* rel : kAgentDirs) {
        const QDir dir(home + '/' + QLatin1String(rel));
        for (const QFileInfo& f : dir.entryInfoList(QDir::Files | QDir::Hidden | QDir::NoDotAndDotDot))
            if (isScript(f)) m.protect(f.absoluteFilePath());
    }
    for (const char* rel : kAgentPrivateState) m.privateTmpfs(home + '/' + QLatin1String(rel));

    // The workspace, unless it is home itself or holds it: that would hand
    // the whole home back.
    const QString workspace = QDir::cleanPath(opts.workspaceRoot);
    const bool mounted = mountsWorkspace(workspace, home);
    if (mounted) {
        m.add(workspace, true);
        const QFileInfo dotGit(workspace + "/.git");
        if (dotGit.isDir()) addGitDir(m, dotGit.absoluteFilePath());
        else if (dotGit.isFile()) m.protect(dotGit.absoluteFilePath());  // where git finds the repository
        // Cortland's panels run git in nested repositories too.
        for (const QString& nested : nestedDotGits(workspace)) {
            if (QFileInfo(nested).isDir()) addGitDir(m, nested);
            else m.protect(nested);
        }
        for (const char* rel : kWorkspaceConfig) m.protect(workspace + '/' + QLatin1String(rel));
        for (const char* rel : kWorkspaceConfigDirs) m.protect(workspace + '/' + QLatin1String(rel));
        for (const char* rel : kWorkspaceWritableDirs) {
            // Only a real folder in a real .cortland: a symlink on the way
            // would mount wherever it points read-write.
            const QString dir = workspace + '/' + QLatin1String(rel);
            if (!QFileInfo(dir).isSymLink() && !QFileInfo(QFileInfo(dir).path()).isSymLink()) m.add(dir, true);
        }
    }
    if (mounted && !opts.gitCommonDir.isEmpty() && !within(home, QDir::cleanPath(opts.gitCommonDir))) {
        const QString common = QDir::cleanPath(opts.gitCommonDir);
        addGitDir(m, common);
        const QString gitDir = QFileInfo(gitDirFromFile(workspace)).canonicalFilePath();
        const QString canonicalCommon = QFileInfo(common).canonicalFilePath();
        // The worktree's own gitdir, usually inside the common dir's
        // worktrees/ (read-only above): writable again, but not its pointers.
        // Only inside the common dir or the workspace: the .git file is the
        // workspace's to write, and `gitdir: ~/.ssh` mustn't mount that.
        const bool contained = within(gitDir, canonicalCommon.isEmpty() ? common : canonicalCommon) ||
                               within(gitDir, workspace);
        if (!gitDir.isEmpty() && contained && QFileInfo(gitDir).isDir() && !within(home, gitDir)) {
            m.add(gitDir, true);
            for (const char* rel : {"commondir", "gitdir", "config.worktree"})
                m.protect(gitDir + '/' + QLatin1String(rel));
        }
    }

    if (!opts.claudeStateCopy.isEmpty()) m.addFrom(opts.claudeStateCopy, home + "/.claude.json", true);

    // The person's own additions, which may include anything, even what's
    // otherwise kept out.
    for (const QString& p : opts.extraReadOnly) m.add(expandHome(p.trimmed(), home), false);
    for (const QString& p : opts.extraReadWrite) m.add(expandHome(p.trimmed(), home), true);
    if (!opts.proofDir.isEmpty()) m.add(opts.proofDir, true);

    // The control socket: the restricted one, at the path programs inside
    // use. Its own folder is mounted (read-only), not the socket: cortlandd
    // binds it again in a takeover, and a mount of the old socket would then
    // reach nothing. The path inside is a link to it, made in the sandbox's
    // own home or /tmp. Where the path lies inside something mounted (the
    // person's extra_ro, say) no link can be made there: the socket is
    // mounted over it instead. Without a restricted socket, the real one is
    // covered up, never left reachable.
    QStringList links;
    if (!opts.socketPath.isEmpty()) {
        const QString inside = QDir::cleanPath(opts.socketPath);
        const QString restrictedSocket = QDir::cleanPath(opts.sandboxSocketPath);
        const QString restrictedDir = QFileInfo(restrictedSocket).absolutePath();
        bool covered = false;
        for (auto it = m.binds.cbegin(); it != m.binds.cend() && !covered; ++it)
            covered = inside == it.key() || within(inside, it.key());
        const bool onTmpfs = within(inside, home) || within(inside, QStringLiteral("/tmp"));
        // A restricted socket beside the real one (an older layout) can't
        // have its folder mounted: that would bring the real one in too.
        const bool ownFolder = restrictedDir != QFileInfo(inside).absolutePath();
        if (!opts.sandboxSocketPath.isEmpty() && QFileInfo::exists(restrictedSocket)) {
            if (!covered && onTmpfs && ownFolder) {
                m.add(restrictedDir, false);
                if (inside != restrictedSocket) links << restrictedSocket << inside;
            } else {
                m.addFrom(restrictedSocket, inside, false);
            }
        } else if (QFileInfo::exists(inside)) {
            m.addFrom(QStringLiteral("/dev/null"), inside, false);
        }
    }

    // The cortlandd PTY daemon socket must never be reachable from a sandboxed
    // pane, even if its parent directory is exposed via extra_rw/extra_ro.
    if (!opts.daemonSocketPath.isEmpty() && QFileInfo::exists(opts.daemonSocketPath))
        m.addFrom(QStringLiteral("/dev/null"), opts.daemonSocketPath, false);

    for (auto it = m.binds.cbegin(); it != m.binds.cend(); ++it) {
        if (it->tmpfs) out << "--tmpfs" << it.key();
        else out << (it->writable ? "--bind" : "--ro-bind") << it->source << it.key();
    }
    for (int i = 0; i + 1 < links.size(); i += 2) out << "--symlink" << links[i] << links[i + 1];

    for (const QString& name : opts.unsetEnv) out << "--unsetenv" << name;
    for (const QString& e : opts.setEnv) {
        const qsizetype eq = e.indexOf('=');
        if (eq > 0) out << "--setenv" << e.left(eq) << e.mid(eq + 1);
    }
    if (!opts.allowNetwork) out << "--unshare-net";
    out << "--unshare-pid" << "--unshare-ipc" << "--die-with-parent";
    const QString chdir = !opts.workingDirectory.isEmpty() ? opts.workingDirectory
                        : mounted                          ? workspace
                                                           : home;
    out << "--chdir" << QDir::cleanPath(chdir);
    out << "--" << program;
    out += args;
    return out;
}

QStringList ensureProtectedPlaceholders(const Options& opts) {
    const QString home = QDir::cleanPath(opts.homeDir.isEmpty() ? QDir::homePath() : opts.homeDir);
    QStringList created;
    auto make = [&](const QString& path, const char* content) {
        const QFileInfo info(path);
        if (info.exists() || info.isSymLink() || !info.dir().exists()) return;
        if (!content) {
            if (QDir().mkdir(path)) created << path;
            return;
        }
        QFile f(path);
        if (f.open(QIODevice::WriteOnly | QIODevice::NewOnly)) {
            f.write(content);
            created << path;
        }
    };
    for (const AgentConfig& c : kAgentConfig) {
        if (c.kind == Kind::NoStandIn) continue;
        make(home + '/' + QLatin1String(c.path), c.kind == Kind::File ? c.content : nullptr);
    }
    // The mount points of the private tmpfs, so bwrap needn't make them
    // (inside a read-write folder, that would be on the host) and a sandbox
    // can't replace a missing one with a link.
    for (const char* rel : kAgentPrivateState) make(home + '/' + QLatin1String(rel), nullptr);
    const QString workspace = QDir::cleanPath(opts.workspaceRoot);
    if (mountsWorkspace(workspace, home)) {
        for (const char* rel : kWorkspaceConfigDirs) make(workspace + '/' + QLatin1String(rel), nullptr);
        for (const char* rel : kWorkspaceWritableDirs) make(workspace + '/' + QLatin1String(rel), nullptr);
        // Git's hooks folder, so a hook can't be added by creating it, and its
        // worktree list, so a worktree can't be registered somewhere else.
        for (const QString& gitDir : {QFileInfo(workspace + "/.git").isDir() ? workspace + "/.git" : QString(),
                                      QDir::cleanPath(opts.gitCommonDir)}) {
            if (gitDir.isEmpty() || gitDir == ".") continue;
            for (const QString& dir : QStringList{gitDir} + submoduleGitDirs(gitDir)) {
                make(dir + "/hooks", nullptr);
                make(dir + "/worktrees", nullptr);
            }
        }
        for (const QString& nested : nestedDotGits(workspace))
            if (QFileInfo(nested).isDir()) {
                make(nested + "/hooks", nullptr);
                make(nested + "/worktrees", nullptr);
            }
    }
    return created;
}

QStringList envToUnset(const QStringList& names, const QStringList& keep) {
    static const QSet<QString> neverKeep = {
        QStringLiteral("CORTLAND_DAEMON_SOCKET"),
        QStringLiteral("CORTLAND_DAEMON_BIN"),
    };
    QSet<QString> kept(keep.cbegin(), keep.cend());
    for (const char* name : kEnvKeep) kept.insert(QLatin1String(name));
    QStringList out;
    QSet<QString> seen;
    for (const QString& name : names) {
        if (name.isEmpty() || seen.contains(name)) continue;
        if (!neverKeep.contains(name)) {
            if (kept.contains(name)) continue;
            bool prefixed = false;
            for (const char* prefix : kEnvKeepPrefixes) prefixed = prefixed || name.startsWith(QLatin1String(prefix));
            if (prefixed) continue;
        }
        seen.insert(name);
        out << name;
    }
    out.sort();
    return out;
}

bool mayDrive(const Confinement& caller, const Confinement& target) {
    if (!caller.sandboxed) return true;
    if (!target.sandboxed) return false;
    if (caller.network == false && target.network) return false;
    if (target.root.isEmpty()) return true;  // reaches no workspace at all
    if (caller.root.isEmpty()) return false;
    return within(QDir::cleanPath(target.root), QDir::cleanPath(caller.root));
}

QList<Profile> parseProfiles(const QVariantList& list, const QString& homeDir) {
    const QString home = QDir::cleanPath(homeDir.isEmpty() ? QDir::homePath() : homeDir);
    auto strings = [](const QVariant& v) {
        QStringList out;
        for (const QVariant& s : v.toList())
            if (s.typeId() == QMetaType::QString && !s.toString().trimmed().isEmpty()) out << s.toString().trimmed();
        return out;
    };
    QList<Profile> out;
    for (const QVariant& v : list) {
        const QVariantMap map = v.toMap();
        const QString path = expandHome(map.value("path").toString().trimmed(), home);
        if (!path.startsWith('/')) continue;
        Profile p;
        p.path = QDir::cleanPath(path);
        p.extraReadWrite = strings(map.value("extra_rw"));
        p.extraReadOnly = strings(map.value("extra_ro"));
        p.env = strings(map.value("env"));
        if (map.value("allow_network").typeId() == QMetaType::Bool) p.allowNetwork = map.value("allow_network").toBool();
        out << p;
    }
    return out;
}

const Profile* matchProfile(const QList<Profile>& profiles, const QString& workspaceRoot,
                            const QString& mainRepository) {
    const Profile* best = nullptr;
    const QString ws = QDir::cleanPath(workspaceRoot);
    const QString repo = mainRepository.isEmpty() ? QString() : QDir::cleanPath(mainRepository);
    for (const Profile& p : profiles) {
        if (!within(ws, p.path) && !within(repo, p.path)) continue;
        if (!best || p.path.size() > best->path.size()) best = &p;
    }
    return best;
}

QVariantList describeMounts(const QStringList& a) {
    QVariantList out;
    for (int i = 0; i < a.size(); ++i) {
        const QString& flag = a[i];
        if (flag == "--") break;
        if ((flag == "--bind" || flag == "--ro-bind") && i + 2 < a.size()) {
            QVariantMap m{{"path", a[i + 2]}, {"mode", flag == "--bind" ? "rw" : "ro"}};
            if (a[i + 1] != a[i + 2]) m["source"] = a[i + 1];
            out << m;
            i += 2;
        } else if (flag == "--tmpfs" && i + 1 < a.size()) {
            out << QVariantMap{{"path", a[i + 1]}, {"mode", "tmpfs"}};
            i += 1;
        } else if ((flag == "--symlink" || flag == "--setenv") && i + 2 < a.size()) {
            i += 2;
        } else if ((flag == "--dev" || flag == "--proc" || flag == "--chdir" || flag == "--unsetenv") && i + 1 < a.size()) {
            i += 1;
        }
    }
    return out;
}

bool trustInClaudeState(const QString& stateFile, const QStringList& dirs, QString* error) {
    auto fail = [error](const QString& why) {
        if (error) *error = why;
        return false;
    };
    QFile in(stateFile);
    if (!in.open(QIODevice::ReadOnly)) return fail(QStringLiteral("can't read %1").arg(stateFile));
    QJsonParseError parse{};
    QJsonDocument doc = QJsonDocument::fromJson(in.readAll(), &parse);
    in.close();
    if (!doc.isObject()) return fail(QStringLiteral("%1 isn't a JSON object: %2").arg(stateFile, parse.errorString()));
    QJsonObject root = doc.object();
    QJsonObject projects = root.value(QStringLiteral("projects")).toObject();
    bool changed = false;
    for (const QString& d : dirs) {
        const QString dir = QDir::cleanPath(d);
        if (d.isEmpty() || !dir.startsWith('/')) continue;
        QJsonObject project = projects.value(dir).toObject();
        if (project.value(QStringLiteral("hasTrustDialogAccepted")).toBool()) continue;
        project[QStringLiteral("hasTrustDialogAccepted")] = true;
        projects[dir] = project;
        changed = true;
    }
    if (!changed) return true;
    root[QStringLiteral("projects")] = projects;
    QSaveFile out(stateFile);
    if (!out.open(QIODevice::WriteOnly)) return fail(QStringLiteral("can't write %1").arg(stateFile));
    out.write(QJsonDocument(root).toJson(QJsonDocument::Indented));
    if (!out.commit()) return fail(QStringLiteral("can't write %1").arg(stateFile));
    // QSaveFile writes a new file: keep the copy private.
    QFile::setPermissions(stateFile, QFileDevice::ReadOwner | QFileDevice::WriteOwner);
    return true;
}

} // namespace Sandbox
