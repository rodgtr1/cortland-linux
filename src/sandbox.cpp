#include "sandbox.h"

#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QMap>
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
    ".gitconfig", ".config/git", ".config/mise", ".config/cortland", ".config/direnv",
    // Where agents and their runtimes are installed.
    ".local/bin", ".local/share/mise", ".local/share/claude", ".local/share/pnpm", ".local/share/fnm",
    ".nvm", ".bun", ".volta", ".cargo", ".rustup", ".npm-global", ".pyenv", ".fnm", ".asdf", ".sdkman",
};

// Agent state and auth: read-write, or the agents can't run. (Their
// configuration inside is mounted back read-only: kAgentConfig.) ~/.cache
// isn't here: what a sandbox caches is discarded with it, so it can't leave
// anything behind that a tool outside would load.
const char* const kHomeReadWrite[] = {
    ".claude", ".codex", ".pi", ".gemini", ".antigravity", ".npm",
};

// Inside the agent folders above: settings, hooks, instructions, skills,
// plugins and installs, which an agent outside the sandbox would load or
// run. Read-only.
const char* const kAgentConfig[] = {
    ".claude/settings.json", ".claude/settings.local.json", ".claude/CLAUDE.md", ".claude/hooks",
    ".claude/commands", ".claude/agents", ".claude/skills", ".claude/plugins", ".claude/output-styles",
    ".claude/themes", ".claude/keybindings.json", ".claude/local", ".claude/bin",
    ".codex/config.toml", ".codex/AGENTS.md", ".codex/AGENTS.override.md", ".codex/prompts", ".codex/rules",
    ".codex/skills", ".codex/hooks.json", ".codex/packages",
    ".gemini/settings.json", ".gemini/GEMINI.md", ".gemini/commands", ".gemini/extensions", ".gemini/skills",
    ".gemini/config/config.json", ".gemini/config/hooks.json", ".gemini/config/mcp_config.json",
    ".gemini/config/skills", ".gemini/antigravity-cli/settings.json", ".gemini/antigravity-cli/bin",
    ".gemini/antigravity-cli/builtin", ".gemini/antigravity-cli/updater",
    ".pi/agent/settings.json", ".pi/agent/extensions", ".pi/agent/skills", ".pi/agent/prompts",
    ".pi/agent/themes", ".pi/agent/AGENTS.md", ".pi/agent/SYSTEM.md",
};
// Agent folders whose top-level scripts (a status line command, say) are
// read-only too.
const char* const kAgentDirs[] = {".claude", ".codex", ".gemini", ".gemini/antigravity-cli", ".pi/agent"};

// Stand-ins created when missing (ensureProtectedPlaceholders): files with
// their content, and folders.
struct Placeholder {
    const char* path;
    const char* content;  // nullptr for a folder
};
const Placeholder kAgentPlaceholders[] = {
    {".claude/settings.json", "{}\n"}, {".claude/CLAUDE.md", ""},     {".claude/skills", nullptr},
    {".claude/commands", nullptr},     {".claude/agents", nullptr},   {".claude/output-styles", nullptr},
    {".codex/config.toml", ""},        {".codex/AGENTS.md", ""},      {".codex/prompts", nullptr},
    {".codex/skills", nullptr},        {".codex/rules", nullptr},     {".gemini/settings.json", "{}\n"},
    {".gemini/GEMINI.md", ""},         {".gemini/commands", nullptr},
    // Hooks and MCP servers that an agent outside would run.
    {".claude/settings.local.json", "{}\n"}, {".codex/hooks.json", "{\"hooks\": {}}\n"},
    {".gemini/config/hooks.json", "{}\n"},   {".gemini/config/mcp_config.json", ""},
    {".gemini/config/skills", nullptr},      {".pi/agent/settings.json", "{}\n"},
    {".pi/agent/extensions", nullptr},       {".pi/agent/skills", nullptr},
};

// In the workspace: a project's agent settings and hooks, which an agent
// started there outside the sandbox would load. Read-only when present.
const char* const kWorkspaceConfig[] = {".mcp.json", ".envrc"};
// Whole folders of a project's agent configuration (settings, hooks, skills,
// commands), read-only. A missing one is created empty first
// (ensureProtectedPlaceholders; git doesn't see empty folders), or the
// sandbox could create it with hooks in it.
const char* const kWorkspaceConfigDirs[] = {".claude", ".codex", ".gemini", ".agents", ".pi"};

// The environment kept inside (envToUnset).
const char* const kEnvKeep[] = {
    "PATH", "HOME", "USER", "LOGNAME", "SHELL", "TERM", "COLORTERM", "LANG", "LANGUAGE", "TZ", "HOSTNAME",
    "EDITOR", "VISUAL", "PAGER", "MANPAGER", "LESS", "XDG_CONFIG_HOME", "XDG_DATA_HOME", "XDG_CACHE_HOME",
    "XDG_STATE_HOME", "XDG_DATA_DIRS", "XDG_CONFIG_DIRS", "NVM_DIR", "BUN_INSTALL", "CARGO_HOME", "RUSTUP_HOME",
    "PNPM_HOME", "VOLTA_HOME", "GOPATH", "GOROOT", "PYENV_ROOT", "JAVA_HOME", "MISE_DATA_DIR", "MISE_CONFIG_DIR",
    "MISE_SHELL", "ZDOTDIR", "STARSHIP_CONFIG",
};
const char* const kEnvKeepPrefixes[] = {"LC_", "CORTLAND_", "TERM_PROGRAM"};

QString expandHome(const QString& path, const QString& home) {
    if (path == "~") return home;
    if (path.startsWith("~/")) return home + path.mid(1);
    return path;
}

// Whether `path` is `root` or inside it, by whole components.
bool within(const QString& path, const QString& root) {
    if (root.isEmpty() || path.isEmpty()) return false;
    if (root == "/") return true;
    return path == root || path.startsWith(root + '/');
}

struct Bind {
    QString source;
    bool writable = false;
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
        else it->writable = it->writable || writable;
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
    const QString dotGit = QDir(workspaceRoot).filePath(".git");
    if (!QFileInfo(dotGit).isFile()) return {};
    const QString gitDir = gitDirFromFile(workspaceRoot);
    if (gitDir.isEmpty()) return {};
    // A linked worktree's gitdir names the shared directory in `commondir`
    // (usually ../..); a submodule's gitdir is its whole repository.
    QString common = gitDir;
    QFile cf(QDir(gitDir).filePath("commondir"));
    if (cf.open(QIODevice::ReadOnly)) {
        const QString rel = QString::fromUtf8(cf.readLine()).trimmed();
        if (!rel.isEmpty()) common = QDir::isRelativePath(rel) ? QDir(gitDir).filePath(rel) : rel;
    }
    const QString resolved = QFileInfo(common).canonicalFilePath();
    // Only something that looks like a git directory: a .git file pointing
    // at, say, ~/.ssh would otherwise have it mounted read-write.
    if (resolved.isEmpty() || !QFileInfo(resolved + "/HEAD").isFile() || !QFileInfo(resolved + "/objects").isDir())
        return {};
    return resolved;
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
    p.gitCommonDir = confine.contains(QStringLiteral("gitCommonDir"))
                         ? confine.value(QStringLiteral("gitCommonDir")).toString()
                         : resolveGitCommonDir(canonicalRoot);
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
    for (const char* rel : kAgentConfig) m.protect(home + '/' + QLatin1String(rel));
    for (const char* rel : kAgentDirs) {
        const QDir dir(home + '/' + QLatin1String(rel));
        for (const QFileInfo& f : dir.entryInfoList(QDir::Files | QDir::Hidden | QDir::NoDotAndDotDot))
            if (isScript(f)) m.protect(f.absoluteFilePath());
    }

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
    }
    if (mounted && !opts.gitCommonDir.isEmpty() && !within(home, QDir::cleanPath(opts.gitCommonDir))) {
        const QString common = QDir::cleanPath(opts.gitCommonDir);
        addGitDir(m, common);
        const QString gitDir = gitDirFromFile(workspace);
        // The worktree's own gitdir, usually inside the common dir's
        // worktrees/ (read-only above): writable again, but not its pointers.
        if (!gitDir.isEmpty() && QFileInfo(gitDir).isDir() && !within(home, gitDir)) {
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

    // The control socket: the restricted one, at the path programs inside
    // use. Without it, the real socket (in Cortland's folder, mounted
    // read-only above) is covered up, never left reachable.
    if (!opts.socketPath.isEmpty()) {
        if (!opts.sandboxSocketPath.isEmpty() && QFileInfo::exists(opts.sandboxSocketPath))
            m.addFrom(opts.sandboxSocketPath, opts.socketPath, false);
        else if (QFileInfo::exists(opts.socketPath))
            m.addFrom(QStringLiteral("/dev/null"), opts.socketPath, false);
    }

    for (auto it = m.binds.cbegin(); it != m.binds.cend(); ++it)
        out << (it->writable ? "--bind" : "--ro-bind") << it->source << it.key();

    for (const QString& name : opts.unsetEnv) out << "--unsetenv" << name;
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
    for (const Placeholder& p : kAgentPlaceholders) make(home + '/' + QLatin1String(p.path), p.content);
    const QString workspace = QDir::cleanPath(opts.workspaceRoot);
    if (mountsWorkspace(workspace, home)) {
        for (const char* rel : kWorkspaceConfigDirs) make(workspace + '/' + QLatin1String(rel), nullptr);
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
    QSet<QString> kept(keep.cbegin(), keep.cend());
    for (const char* name : kEnvKeep) kept.insert(QLatin1String(name));
    QStringList out;
    QSet<QString> seen;
    for (const QString& name : names) {
        if (name.isEmpty() || kept.contains(name) || seen.contains(name)) continue;
        bool prefixed = false;
        for (const char* prefix : kEnvKeepPrefixes) prefixed = prefixed || name.startsWith(QLatin1String(prefix));
        if (prefixed) continue;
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
        } else if ((flag == "--symlink") && i + 2 < a.size()) {
            i += 2;
        } else if ((flag == "--dev" || flag == "--proc" || flag == "--chdir" || flag == "--unsetenv") && i + 1 < a.size()) {
            i += 1;
        }
    }
    return out;
}

} // namespace Sandbox
