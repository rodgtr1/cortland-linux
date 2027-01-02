#include "sandbox.h"

#include "groksandbox.h"
#include "pathutil.h"
#include "sandboxnet.h"

#include <QCoreApplication>
#include <QCryptographicHash>
#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QSaveFile>
#include <QMap>
#include <QProcess>
#include <QProcessEnvironment>
#include <QSet>
#include <QStandardPaths>
#include <QVariantMap>

#include <algorithm>
#include <filesystem>
#include <sys/un.h>
#include <unistd.h>

namespace Sandbox {
namespace {

QString g_bwrapOverride;
std::function<QString()> g_netHelperFolder;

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

// Files in the folders above that hold nothing but logins and tokens, or (an
// npmrc) are where a login is saved: never readable inside, unless the
// person's extra_ro / extra_rw names the file itself. `*` is any one folder.
// Settings files that may also hold a token (~/.cargo/config.toml, git's
// config) aren't here: the tools don't work as the person set them up
// without those.
const char* const kHomeCredentials[] = {
    ".cargo/credentials.toml", ".cargo/credentials",
    ".config/git/credentials",
    // mise's own tokens, and the key that decrypts secrets in its settings.
    ".config/mise/github_tokens.toml", ".config/mise/gitlab_tokens.toml", ".config/mise/forgejo_tokens.toml",
    ".config/mise/age.txt",
    // Cargo's home when asdf installs Rust.
    ".asdf/installs/rust/*/credentials.toml", ".asdf/installs/rust/*/credentials",
    // `npm login --location=global`, for each installed Node.
    ".npm-global/etc/npmrc", ".nvm/versions/node/*/etc/npmrc", ".local/share/mise/installs/node/*/etc/npmrc",
    ".local/share/fnm/node-versions/*/installation/etc/npmrc", ".fnm/node-versions/*/installation/etc/npmrc",
    ".volta/tools/image/node/*/etc/npmrc", ".asdf/installs/nodejs/*/etc/npmrc",
    ".local/share/pnpm/nodejs/*/etc/npmrc",
};

// Agent state and auth: read-write, or the agents can't run. (Their
// configuration inside is mounted back read-only: kAgentConfig.) ~/.cache
// and ~/.npm aren't here: what a sandbox caches is discarded with it (home is
// a tmpfs), so it can't leave anything behind, such as a poisoned npx cache
// entry, that a tool outside would load or run.
const char* const kHomeReadWrite[] = {
    ".claude", ".pi", ".gemini", ".antigravity",
};
// Codex keeps every project's conversations, prompts and databases together,
// so its folder isn't mounted: the workspace's own takes its place
// (codexsandbox.h), with only the settings of kAgentConfig and codexSettings.
const char* const kCodex = ".codex";
// So does agy, in its folder (agysandbox.h).
const char* const kAgy = ".gemini/antigravity-cli";
// And Grok, in its folder (groksandbox.h, which has its settings too).
const char* const kGrok = ".grok";
// Where bwrap finds the lock it holds while a sandbox has agy's folder.
const char* const kAgyLockInside = "/.cortland-agy/lock";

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
    {".codex/plugins", Kind::NoStandIn},
    {".codex/vendor_imports", Kind::NoStandIn},
    {".codex/.tmp/marketplaces", Kind::NoStandIn},
    {".codex/.tmp/bundled-marketplaces", Kind::NoStandIn},
    {".codex/agents", Kind::NoStandIn},
    {".codex/themes", Kind::NoStandIn},
    {".codex/hooks", Kind::NoStandIn},
    {".codex/bin", Kind::NoStandIn},
    {".codex/scripts", Kind::NoStandIn},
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
// Folders inside kHomeReadWrite whose only protected parts are in them. Each is
// created when missing, or the sandbox could make it with its own settings in
// it, and is a mount of its own, so it can't be renamed away and replaced.
const char* const kAgentConfigParents[] = {".gemini/config", ".pi/agent"};
// Inside those agent folders: what the agent itself runs or acts on later
// without asking anyone, and that's only ever its own. Claude Code sources a
// file from shell-snapshots before each Bash command, and the scripts hooks
// leave in session-env; it starts what jobs and daemon describe as
// background sessions; Codex sources its shell_snapshots the same way.
// Shared with the person's own sessions outside, a sandbox could have one of
// those run its commands, so each sandbox gets a private, empty, writable
// tmpfs there instead: its agents still work, and it never sees or touches
// the host's. (Auth stays shared; so do the workspace's own conversations,
// kSessionHistory and sandboxsessions.h.)
// The rest is there because it holds other projects' content, and Claude Code
// runs without it: whole copies of ~/.claude.json, with every project that
// claudeStateCopy leaves out (backups); files as they were before edits, by
// conversation (file-history); large pastes and images; plans and task lists;
// running sessions and editors, with their folders and keys (sessions, ide);
// logs and reports.
const char* const kAgentPrivateState[] = {
    ".claude/shell-snapshots", ".claude/session-env", ".claude/jobs", ".claude/daemon", ".claude/backups",
    ".claude/file-history", ".claude/paste-cache", ".claude/image-cache", ".claude/plans", ".claude/tasks",
    ".claude/todos", ".claude/teams", ".claude/sessions", ".claude/ide", ".claude/debug", ".claude/telemetry",
    ".claude/usage-data",
};
// The same in Codex's folder: scripts its shells source, and the socket and
// state of the background server that its windows share. With one of those for
// a whole workspace, a pane's Codex would run in another pane's sandbox.
const char* const kCodexPrivateState[] = {".codex/shell_snapshots", ".codex/app-server-control", ".codex/app-server-daemon"};
// agy's own server and terminals, likewise. And the conversations of
// Antigravity's other apps, which agy doesn't use.
const char* const kAgyPrivateState[] = {".gemini/antigravity-cli/daemon", ".gemini/antigravity-cli/persistent_terminals"};
const char* const kAntigravityApps[] = {".gemini/antigravity", ".gemini/antigravity-ide"};
// Every prompt typed to Claude Code, whatever the project: a sandbox gets a
// copy with its workspace's (sandboxsessions::preparePane), and what it adds
// is discarded.
const char* const kSessionHistory = ".claude/history.jsonl";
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
    // A folder brought in entry by entry, without the credentials in it
    // (splitFolder), rather than whole.
    bool split = false;
    // Stands in for something hidden, which the person's extras can open.
    bool cover = false;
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
        else if (it->tmpfs || it->cover) *it = {p, writable};  // the person's extras can open it up again
        else {
            it->writable = it->writable || writable;
            it->split = false;  // asked for whole: the workspace, or the person's extras
        }
    }
    // Whether something else mounted brings `path` in too.
    bool enclosed(const QString& path) const {
        for (auto it = binds.cbegin(); it != binds.cend(); ++it)
            if (!it->tmpfs && it.key() != path && within(path, it.key())) return true;
        return false;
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
    void cover(const QString& source, const QString& destination, bool writable) {
        addFrom(source, destination, writable);
        if (const auto it = binds.find(QDir::cleanPath(destination)); it != binds.end()) it->cover = true;
    }
};

// The files a kHomeCredentials entry names, by their real paths.
void findCredentials(const QString& dir, const QStringList& parts, QSet<QString>& out) {
    if (parts.size() == 1) {
        const QFileInfo f(dir + '/' + parts.first());
        if (f.isFile()) out.insert(f.canonicalFilePath());
        return;
    }
    if (parts.first() != QLatin1String("*")) {
        findCredentials(dir + '/' + parts.first(), parts.mid(1), out);
        return;
    }
    for (const QString& name : QDir(dir).entryList(QDir::Dirs | QDir::Hidden | QDir::NoDotAndDotDot))
        findCredentials(dir + '/' + name, parts.mid(1), out);
}

// Whether credentials are kept right in this kHomeReadOnly folder.
bool holdsCredentials(const QString& rel) {
    for (const char* c : kHomeCredentials)
        if (QLatin1String(c).size() > rel.size() && QString::fromLatin1(c).section('/', 0, -2) == rel) return true;
    return false;
}

struct Mount {
    QString flag;
    QString source;  // for --symlink, what the link says
    QString destination;
};

// The entries of a folder in home, one mount each, but for the credentials.
// Mounting the folder and covering those isn't enough: a cover comes off when
// a tool outside replaces the file (git's credential store does so whenever it
// saves), and a login made later was never covered. An entry that goes away
// (a lock, a journal) mustn't stop the sandbox or its checks: --ro-bind-try.
// A link stays a link, so it reaches only what's there inside.
QList<Mount> splitFolder(const QString& path, const Mounts& m, const QSet<QString>& hidden) {
    QList<Mount> out;
    for (const QFileInfo& f : QDir(path).entryInfoList(QDir::AllEntries | QDir::Hidden | QDir::System | QDir::NoDotAndDotDot)) {
        const QString p = path + '/' + f.fileName();
        if (m.binds.contains(p)) continue;  // the person's extras
        if (f.isSymLink()) {
            std::error_code error;
            const auto target = std::filesystem::read_symlink(QFile::encodeName(p).toStdString(), error);
            if (!error) out.append({QStringLiteral("--symlink"), QFile::decodeName(target.c_str()), p});
        } else if (!hidden.contains(f.canonicalFilePath())) {
            out.append({QStringLiteral("--ro-bind-try"), p, p});
        }
    }
    return out;
}

// Where `mounts` would show a file of `hidden`, whatever path leads to it: a
// folder mounted under another name, or the file a link leads to.
QStringList exposures(const QList<Mount>& mounts, const QSet<QString>& hidden) {
    QSet<QString> out;
    if (hidden.isEmpty()) return {};
    for (const Mount& mount : mounts) {
        if (!mount.flag.contains(QLatin1String("bind"))) continue;
        const QString source = QFileInfo(mount.source).canonicalFilePath();
        if (source.isEmpty()) continue;
        for (const QString& file : hidden)
            if (within(file, source))
                out.insert(QDir::cleanPath(mount.destination + '/' + file.mid(source.size())));
    }
    QStringList sorted(out.cbegin(), out.cend());
    sorted.sort();
    return sorted;
}

bool isScript(const QFileInfo& f) {
    static const QStringList suffixes = {"sh", "bash", "zsh", "fish", "py", "js", "mjs", "cjs", "ts", "rb", "pl"};
    return f.isFile() && (f.isExecutable() || suffixes.contains(f.suffix().toLower()));
}

// Files right in ~/.codex that its settings name or are: profiles
// (<name>.config.toml), instructions, and scripts such as a notify command.
// Codex's own data there is never one of these.
QStringList codexSettings(const QString& home) {
    QStringList out;
    const QDir dir(home + '/' + QLatin1String(kCodex));
    for (const QFileInfo& f : dir.entryInfoList(QDir::Files | QDir::Hidden | QDir::NoDotAndDotDot))
        if (isScript(f) || f.suffix() == QLatin1String("toml") || f.suffix() == QLatin1String("md")) out << f.absoluteFilePath();
    return out;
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

// Where Claude Code keeps the rest of a conversation: the folder of its name.
QString besideTranscript(const QString& file) { return file.chopped(int(qstrlen(".jsonl"))); }

// Where Claude Code files what belongs to a linked worktree's repository: the
// main checkout, or a bare repository's own folder.
QString mainCheckoutOf(const QString& gitCommonDir) {
    const QFileInfo common(QDir::cleanPath(gitCommonDir));
    return common.fileName() == QLatin1String(".git") ? common.path() : common.filePath();
}

// The git directory of the linked worktree (or submodule) at `workspace`, when
// a sandbox may have it read-write; else empty. Only inside the common dir or
// the workspace: the .git file is the workspace's to write, and
// `gitdir: ~/.ssh` mustn't mount that.
QString ownGitDir(const QString& workspace, const QString& common, const QString& home) {
    const QString gitDir = QFileInfo(gitDirFromFile(workspace)).canonicalFilePath();
    const QString canonicalCommon = QFileInfo(common).canonicalFilePath();
    const bool contained = within(gitDir, canonicalCommon.isEmpty() ? common : canonicalCommon) || within(gitDir, workspace);
    return !gitDir.isEmpty() && contained && QFileInfo(gitDir).isDir() && !within(home, gitDir) ? gitDir : QString();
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

QStringList listedNetworkFolders() {
    QStringList out;
    const QString runtime = qEnvironmentVariable("XDG_RUNTIME_DIR");
    if (runtime.startsWith('/')) out << QDir::cleanPath(runtime) + QStringLiteral("/cortland-net");
    out << QStringLiteral("/tmp/cortland-net-%1").arg(::getuid());
    return out;
}

QString proxySocketPath(const QString& name) {
    const QString folder =
        QString::fromLatin1(QCryptographicHash::hash(name.toUtf8(), QCryptographicHash::Sha256).toHex().left(24));
    QString path;
    // The last one is always short enough.
    for (const QString& base : listedNetworkFolders()) {
        path = base + '/' + folder + '/' + QLatin1String(kSandboxProxySocket);
        if (size_t(QFile::encodeName(path).size()) < sizeof(sockaddr_un::sun_path)) break;
    }
    return path;
}

void setNetHelperFolder(std::function<QString()> folder) { g_netHelperFolder = std::move(folder); }

QString netHelperPath() {
    const QString folder = g_netHelperFolder ? g_netHelperFolder() : QCoreApplication::applicationDirPath();
    if (folder.isEmpty()) return {};
    const QString path = folder + '/' + QLatin1String(kSandboxNetHelper);
    return QFileInfo(path).isExecutable() ? path : QString();
}

QStringList listedNetworkArgs(const ListedNetwork& net) {
    const QString inside = QLatin1String(kSandboxNetInside);
    const QString proxy = QStringLiteral("http://127.0.0.1:%1").arg(kSandboxProxyPort);
    QStringList out{QStringLiteral("--ro-bind"), QFileInfo(net.socketPath).path(), inside + QStringLiteral("/proxy"),
                    QStringLiteral("--ro-bind"), net.helper, inside + '/' + QLatin1String(kSandboxNetHelper)};
    for (const char* name : {"HTTP_PROXY", "HTTPS_PROXY", "http_proxy", "https_proxy"})
        out << QStringLiteral("--setenv") << QLatin1String(name) << proxy;
    // The sandbox's own localhost, where a server started inside is: the proxy
    // takes no address.
    for (const char* name : {"NO_PROXY", "no_proxy"})
        out << QStringLiteral("--setenv") << QLatin1String(name) << QStringLiteral("localhost,127.0.0.1,::1");
    out << QStringLiteral("--setenv") << QLatin1String(kSandboxHostsVariable) << net.hosts.join(' ');
    return out;
}

QStringList listedNetworkCommand() {
    const QString inside = QLatin1String(kSandboxNetInside);
    return {inside + '/' + QLatin1String(kSandboxNetHelper), inside + QStringLiteral("/proxy/") + QLatin1String(kSandboxProxySocket),
            QStringLiteral("--")};
}

namespace {

// How many operands follow a bwrap flag that buildArgs writes.
int operandsOf(const QString& flag) {
    static const QSet<QString> two = {"--bind", "--ro-bind", "--ro-bind-try", "--symlink", "--setenv"};
    static const QSet<QString> one = {"--tmpfs", "--dev", "--proc", "--chdir", "--unsetenv", "--lock-file"};
    return two.contains(flag) ? 2 : one.contains(flag) ? 1 : 0;
}

}  // namespace

std::optional<QStringList> listedHosts(const QStringList& a) {
    std::optional<QStringList> out;
    for (qsizetype i = 0; i < a.size() && a[i] != QLatin1String("--"); i += 1 + operandsOf(a[i]))
        if (a[i] == QLatin1String("--setenv") && a.value(i + 1) == QLatin1String(kSandboxHostsVariable))
            out = a.value(i + 2).split(' ', Qt::SkipEmptyParts);
    return out;
}

QStringList withoutListedNetwork(const QStringList& a) {
    static const QSet<QString> ours = {"HTTP_PROXY", "HTTPS_PROXY", "http_proxy",
                                       "https_proxy", "NO_PROXY",   "no_proxy", kSandboxHostsVariable};
    if (!listedHosts(a)) return a;
    QStringList out;
    for (qsizetype i = 0; i < a.size();) {
        const qsizetype size = 1 + operandsOf(a[i]);
        const bool mount = a[i] == QLatin1String("--ro-bind") &&
                           within(a.value(i + 2), QLatin1String(kSandboxNetInside));
        const bool variable = a[i] == QLatin1String("--setenv") && ours.contains(a.value(i + 1));
        if (!mount && !variable) out += a.mid(i, size);
        i += size;
    }
    return out;
}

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

sandboxsessions::Workspace sessionWorkspace(const Options& opts) {
    auto real = [](const QString& path) {
        const QString canonical = path.isEmpty() ? QString() : QFileInfo(path).canonicalFilePath();
        return canonical.isEmpty() ? path.isEmpty() ? QString() : QDir::cleanPath(path) : canonical;
    };
    sandboxsessions::Workspace w;
    w.home = QDir::cleanPath(opts.homeDir.isEmpty() ? QDir::homePath() : opts.homeDir);
    const bool mounted = mountsWorkspace(opts.workspaceRoot, w.home);
    if (mounted) w.root = real(opts.workspaceRoot);
    w.workingDirectory = !opts.workingDirectory.isEmpty() ? real(opts.workingDirectory) : mounted ? w.root : real(w.home);
    if (mounted && !opts.gitCommonDir.isEmpty()) {
        // A submodule's gitdir is a repository of its own; a linked worktree's
        // is inside the one it shares.
        const QString common = real(opts.gitCommonDir);
        if (real(gitDirFromFile(w.root)) != common) w.mainCheckout = mainCheckoutOf(common);
    }
    return w;
}

QList<codexsandbox::MountPoint> codexMounts(const QString& homeDir) {
    const QString home = QDir::cleanPath(homeDir.isEmpty() ? QDir::homePath() : homeDir);
    const QString prefix = QLatin1String(kCodex) + QLatin1Char('/');
    QList<codexsandbox::MountPoint> out;
    auto add = [&](const QString& rel) {
        if (const QFileInfo f(home + '/' + rel); rel.startsWith(prefix) && f.exists())
            out.append({rel.mid(prefix.size()), f.isDir()});
    };
    for (const QString& path : codexSettings(home)) add(path.mid(home.size() + 1));
    for (const AgentConfig& c : kAgentConfig) add(QLatin1String(c.path));
    for (const char* rel : kCodexPrivateState) out.append({QString::fromLatin1(rel).mid(prefix.size()), true});
    return out;
}

QList<codexsandbox::MountPoint> agyMounts(const QString& homeDir) {
    const QString home = QDir::cleanPath(homeDir.isEmpty() ? QDir::homePath() : homeDir);
    const QString prefix = QLatin1String(kAgy) + QLatin1Char('/');
    QList<codexsandbox::MountPoint> out;
    for (const AgentConfig& c : kAgentConfig)
        if (const QString rel = QLatin1String(c.path); rel.startsWith(prefix))
            if (const QFileInfo f(home + '/' + rel); f.exists()) out.append({rel.mid(prefix.size()), f.isDir()});
    for (const QFileInfo& f : QDir(home + '/' + QLatin1String(kAgy)).entryInfoList(QDir::Files | QDir::Hidden | QDir::NoDotAndDotDot))
        if (isScript(f)) out.append({f.fileName(), false});
    for (const char* rel : kAgyPrivateState) out.append({QString::fromLatin1(rel).mid(prefix.size()), true});
    return out;
}

QStringList withoutAgy(const QStringList& a) {
    QStringList out;
    for (qsizetype i = 0; i < a.size();) {
        const qsizetype size = 1 + operandsOf(a[i]);
        if (a[i] == QLatin1String("--bind") && a.value(i + 1).contains(QLatin1String("/sandbox-agents/")) &&
            a.value(i + 1).endsWith(QLatin1String(kAgy)))
            out << QStringLiteral("--tmpfs") << a.value(i + 2);
        else if (!(a[i] == QLatin1String("--lock-file") ||
                   (a[i] == QLatin1String("--ro-bind") && a.value(i + 2) == QLatin1String(kAgyLockInside))))
            out += a.mid(i, size);
        i += size;
    }
    return out;
}

QStringList buildArgs(const QString& program, const QStringList& args, const Options& opts) {
    const QString home = QDir::cleanPath(opts.homeDir.isEmpty() ? QDir::homePath() : opts.homeDir);
    QStringList out;
    QList<Mount> systemMounts, mounts;

    for (const char* root : kSystemRoots) {
        const QString path = QString::fromLatin1(root);
        const QFileInfo info(path);
        if (info.isSymLink()) out << "--symlink" << info.symLinkTarget() << path;
        else if (info.isDir()) {
            out << "--ro-bind" << path << path;
            systemMounts.append({QStringLiteral("--ro-bind"), path, path});
        }
    }
    out << "--dev" << "/dev" << "--proc" << "/proc" << "--tmpfs" << "/tmp";
    // Home starts empty; only what's listed below comes back into it.
    out << "--tmpfs" << home;

    Mounts m;
    if (opts.allowNetwork && !opts.listed) {
        // /etc/resolv.conf is often a link into /run (systemd-resolved,
        // NetworkManager); its target has to be there for DNS to work.
        const QString resolv = QFileInfo(QStringLiteral("/etc/resolv.conf")).canonicalFilePath();
        if (resolv.startsWith("/run/")) m.add(QFileInfo(resolv).absolutePath(), false);
        m.add(QStringLiteral("/run/systemd/resolve"), false);
    }
    for (const char* rel : kHomeReadOnly) {
        const QString path = home + '/' + QLatin1String(rel);
        m.add(path, false);
        if (const auto it = m.binds.find(path); it != m.binds.end())
            it->split = QFileInfo(path).isDir() && holdsCredentials(QLatin1String(rel));
    }
    for (const char* rel : kHomeReadWrite) m.add(home + '/' + QLatin1String(rel), true);
    for (const char* rel : kAgentConfigParents) {
        // bwrap can't mount over a link.
        const QFileInfo folder(home + '/' + QLatin1String(rel));
        if (folder.isDir() && !folder.isSymLink()) m.add(folder.filePath(), true);
    }
    if (const QString codex = home + '/' + QLatin1String(kCodex); QFileInfo(codex).isDir()) {
        if (!opts.codexDir.isEmpty()) m.cover(opts.codexDir, codex, true);
        else m.binds.insert(codex, {QString(), true, true});
        for (const QString& path : codexSettings(home)) m.protect(path);
        for (const char* rel : kCodexPrivateState) m.privateTmpfs(home + '/' + QLatin1String(rel));
    }
    if (const QString agy = home + '/' + QLatin1String(kAgy); QFileInfo(agy).isDir()) {
        // bwrap can't mount over a link: cover what it leads to.
        const QString path = QFileInfo(agy).isSymLink() ? QFileInfo(agy).canonicalFilePath() : agy;
        if (!opts.agyDir.isEmpty()) m.cover(opts.agyDir, path, true);
        else m.binds.insert(path, {QString(), true, true});
        for (const char* rel : kAgyPrivateState) m.privateTmpfs(home + '/' + QLatin1String(rel));
    }
    // By destination, the stand-ins among Grok's settings and its private folders.
    QStringList grokMade;
    const QString grok = home + '/' + QLatin1String(kGrok);
    if (QFileInfo(grok).isDir()) {
        if (!opts.grokDir.isEmpty()) m.cover(opts.grokDir, grok, true);
        else m.binds.insert(grok, {QString(), true, true});
        for (const groksandbox::Setting& s : groksandbox::settings(home, opts.grokStandIns)) {
            m.addFrom(s.source, grok + '/' + s.path, false);
            if (s.source != grok + '/' + s.path) grokMade << grok + '/' + s.path;
        }
        for (const QString& name : groksandbox::privateFolders()) {
            m.binds.insert(grok + '/' + name, {QString(), true, true});
            if (!QFileInfo(grok + '/' + name).isDir()) grokMade << grok + '/' + name;
        }
    }
    for (const char* rel : kAntigravityApps)
        if (QFileInfo::exists(home + '/' + QLatin1String(rel))) m.privateTmpfs(home + '/' + QLatin1String(rel));
    for (const AgentConfig& c : kAgentConfig) m.protect(home + '/' + QLatin1String(c.path));
    for (const char* rel : kAgentDirs) {
        const QDir dir(home + '/' + QLatin1String(rel));
        for (const QFileInfo& f : dir.entryInfoList(QDir::Files | QDir::Hidden | QDir::NoDotAndDotDot))
            if (isScript(f)) m.protect(f.absoluteFilePath());
    }
    for (const char* rel : kAgentPrivateState) m.privateTmpfs(home + '/' + QLatin1String(rel));

    // Claude Code's and Pi's conversations: the folder with every project's is
    // covered, and the workspace's own mounted back over that.
    const QList<sandboxsessions::Store> sessions =
        opts.agents ? sandboxsessions::stores(sessionWorkspace(opts)) : QList<sandboxsessions::Store>();
    for (const sandboxsessions::Store& store : sessions) {
        const QFileInfo parent(store.parent);
        // bwrap can't mount over a link: cover what it leads to.
        const QString path = parent.isSymLink() && parent.isDir() ? parent.canonicalFilePath() : store.parent;
        const QString own = opts.sessionsDir + '/' + store.name;
        if (!opts.sessionsDir.isEmpty() && QFileInfo(own).isDir()) m.cover(own, path, true);
        else m.privateTmpfs(path);
        for (const QString& folder : store.folders) m.add(folder, true);
        for (const QString& file : store.foreign) m.privateTmpfs(besideTranscript(file));
    }
    if (const QString history = home + '/' + QLatin1String(kSessionHistory); QFileInfo::exists(history)) {
        const QString copy = sandboxsessions::historyCopy(opts.sessionsDir);
        const bool copied = !opts.sessionsDir.isEmpty() && QFileInfo(copy).isFile();
        m.cover(copied ? copy : QStringLiteral("/dev/null"), history, copied);
    }

    // Before the workspace and the extras, which may be inside one of these.
    if (!opts.agents) {
        QStringList folders{home + '/' + QLatin1String(kCodex), grok};
        for (const char* rel : kHomeReadWrite) folders << home + '/' + QLatin1String(rel);
        for (const QString& folder : std::as_const(folders))
            m.binds.removeIf([&](const auto& bind) { return within(bind.key(), folder); });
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
        // The worktree's own gitdir, usually inside the common dir's
        // worktrees/ (read-only above): writable again, but not its pointers.
        if (const QString gitDir = ownGitDir(workspace, common, home); !gitDir.isEmpty()) {
            m.add(gitDir, true);
            for (const char* rel : {"commondir", "gitdir", "config.worktree"})
                m.protect(gitDir + '/' + QLatin1String(rel));
        }
    }

    if (!opts.claudeStateCopy.isEmpty()) m.addFrom(opts.claudeStateCopy, home + "/.claude.json", true);

    // The person's own additions, which may include anything, even what's
    // otherwise kept out. A credential file only when it's named itself: a
    // folder around it says nothing about wanting the login inside.
    QSet<QString> hidden;
    for (const char* rel : kHomeCredentials) findCredentials(home, QString::fromLatin1(rel).split('/'), hidden);
    QSet<QString> opened;
    QStringList foreign;
    for (const sandboxsessions::Store& store : sessions) foreign += store.foreign;
    auto addExtra = [&](const QString& extra, bool writable) {
        const QString path = QDir::cleanPath(expandHome(extra.trimmed(), home));
        // A conversation, its folder, or the folder with every project's.
        for (const sandboxsessions::Store& store : sessions)
            if (within(path, store.parent)) foreign.removeIf([&](const QString& file) {
                if (!within(file, path)) return false;
                m.binds.remove(besideTranscript(file));
                return true;
            });
        const QFileInfo info(path);
        const QString real = info.canonicalFilePath();
        if (!hidden.contains(real)) return m.add(path, writable);
        opened.insert(real);
        // For a link, what it leads to: bwrap can't mount over the link.
        if (info.isSymLink()) m.add(real, writable);
        if (!info.isSymLink() || !m.enclosed(path)) m.add(path, writable);
    };
    for (const QString& p : opts.extraReadOnly) addExtra(p, false);
    for (const QString& p : opts.extraReadWrite) addExtra(p, true);
    hidden -= opened;
    // The person's own ~/.grok was asked for: bwrap would make what's missing in it.
    if (const auto it = m.binds.constFind(grok); it != m.binds.cend() && !it->tmpfs && !it->cover)
        for (const QString& path : std::as_const(grokMade)) m.binds.remove(path);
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

    // Already there with its folder, but on a managed remote host.
    if (!opts.linkOpener.isEmpty() && !m.enclosed(opts.linkOpener)) m.add(opts.linkOpener, false);

    // The cortlandd PTY daemon socket must never be reachable from a sandboxed
    // pane, even if its parent directory is exposed via extra_rw/extra_ro.
    if (!opts.daemonSocketPath.isEmpty() && QFileInfo::exists(opts.daemonSocketPath))
        m.addFrom(QStringLiteral("/dev/null"), opts.daemonSocketPath, false);

    for (auto it = m.binds.cbegin(); it != m.binds.cend(); ++it) {
        // Split only where home's own tmpfs is around it: in a workspace that
        // holds the folder, what isn't mounted read-only could be written.
        if (it->tmpfs) mounts.append({QStringLiteral("--tmpfs"), QString(), it.key()});
        else if (it->split && !m.enclosed(it.key())) mounts += splitFolder(it.key(), m, hidden);
        else mounts.append({it->writable ? QStringLiteral("--bind") : QStringLiteral("--ro-bind"), it->source, it.key()});
    }
    for (const Mount& mount : std::as_const(mounts)) {
        if (mount.flag == QLatin1String("--tmpfs")) out << mount.flag << mount.destination;
        else out << mount.flag << mount.source << mount.destination;
    }
    // bwrap can't mount over a link, and a file outside the system's folders
    // isn't there to mount over. With -try, a check in this sandbox starts
    // without the script too.
    const QString xdgOpen = opts.linkOpener.isEmpty() ? QString() : QFileInfo(opts.xdgOpen).canonicalFilePath();
    if (QFileInfo::exists(opts.linkOpener) && QFileInfo(xdgOpen).isFile() &&
        std::any_of(systemMounts.cbegin(), systemMounts.cend(), [&](const Mount& s) { return within(xdgOpen, s.destination); }))
        out << "--ro-bind-try" << opts.linkOpener << xdgOpen;
    // Over everything mounted above, so nothing uncovers one. The -try tells
    // these from the sockets' covers (withoutVanishedProtects).
    for (const QString& path : exposures(systemMounts + mounts, hidden)) out << "--ro-bind-try" << "/dev/null" << path;
    for (const QString& path : std::as_const(foreign)) out << "--ro-bind-try" << "/dev/null" << path;
    // Nor the other sandboxes' proxies, which may allow more hosts than this one's.
    QSet<QString> proxies;
    for (const QString& folder : listedNetworkFolders())
        if (const QString real = QFileInfo(folder).canonicalFilePath(); !real.isEmpty()) proxies.insert(real);
    for (const QString& path : exposures(mounts, proxies)) out << "--tmpfs" << path;
    for (int i = 0; i + 1 < links.size(); i += 2) out << "--symlink" << links[i] << links[i + 1];

    for (const QString& name : opts.unsetEnv) out << "--unsetenv" << name;
    for (const QString& e : opts.setEnv) {
        const qsizetype eq = e.indexOf('=');
        if (eq > 0) out << "--setenv" << e.left(eq) << e.mid(eq + 1);
    }
    if (!opts.agyDir.isEmpty() && !opts.agyLock.isEmpty())
        out << "--ro-bind" << opts.agyLock << kAgyLockInside << "--lock-file" << kAgyLockInside;
    if (opts.listed) out += listedNetworkArgs(*opts.listed);
    if (!opts.allowNetwork || opts.listed) out << "--unshare-net";
    out << "--unshare-pid" << "--unshare-ipc" << "--die-with-parent";
    const QString chdir = !opts.workingDirectory.isEmpty() ? opts.workingDirectory
                        : mounted                          ? workspace
                                                           : home;
    out << "--chdir" << QDir::cleanPath(chdir);
    out << "--";
    if (opts.listed) out += listedNetworkCommand();
    out << program;
    out += args;
    return out;
}

namespace {

// With the folders above it, private like the agents' own.
void makeSessionFolder(const QString& path, QStringList& created) {
    if (QFileInfo::exists(path) || QFileInfo(path).isSymLink()) return;
    const QString parent = QFileInfo(path).path();
    makeSessionFolder(parent, created);
    if (!QDir().mkdir(path)) return;
    QFile::setPermissions(path, QFileDevice::ReadOwner | QFileDevice::WriteOwner | QFileDevice::ExeOwner);
    created << path;
}

}  // namespace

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
    for (const char* rel : kAgentConfigParents) make(home + '/' + QLatin1String(rel), nullptr);
    for (const AgentConfig& c : kAgentConfig) {
        if (c.kind == Kind::NoStandIn) continue;
        make(home + '/' + QLatin1String(c.path), c.kind == Kind::File ? c.content : nullptr);
    }
    // The mount points of the private tmpfs, so bwrap needn't make them
    // (inside a read-write folder, that would be on the host) and a sandbox
    // can't replace a missing one with a link.
    for (const char* rel : kAgentPrivateState) make(home + '/' + QLatin1String(rel), nullptr);
    // Or the sandbox's own would be created there, for every later one to read.
    make(home + '/' + QLatin1String(kSessionHistory), "");
    // What an agent writes in a folder that isn't mounted from here isn't kept.
    for (const sandboxsessions::Store& store : sandboxsessions::stores(sessionWorkspace(opts)))
        for (const QString& folder : QStringList{store.parent} + store.folders) makeSessionFolder(folder, created);
    const QString workspace = QDir::cleanPath(opts.workspaceRoot);
    if (mountsWorkspace(workspace, home)) {
        for (const char* rel : kWorkspaceConfigDirs) make(workspace + '/' + QLatin1String(rel), nullptr);
        for (const char* rel : kWorkspaceWritableDirs) make(workspace + '/' + QLatin1String(rel), nullptr);
        // Git's hooks folder, so a hook can't be added by creating it, its
        // worktree list, so a worktree can't be registered somewhere else, and
        // config.worktree, which git reads like config once
        // extensions.worktreeConfig is on.
        auto makeInGitDir = [&](const QString& gitDir) {
            for (const QString& dir : QStringList{gitDir} + submoduleGitDirs(gitDir)) {
                make(dir + "/hooks", nullptr);
                make(dir + "/worktrees", nullptr);
                make(dir + "/config.worktree", "");
                const QDir worktrees(dir + "/worktrees");
                // Not in one `git worktree add` is still making: it fails when
                // the file is there before its own. The index comes after that.
                for (const QString& name : worktrees.entryList(QDir::Dirs | QDir::NoDotAndDotDot | QDir::Hidden))
                    if (QFileInfo::exists(worktrees.filePath(name) + "/index"))
                        make(worktrees.filePath(name) + "/config.worktree", "");
            }
        };
        if (QFileInfo(workspace + "/.git").isDir()) makeInGitDir(workspace + "/.git");
        if (!opts.gitCommonDir.isEmpty()) {
            const QString common = QDir::cleanPath(opts.gitCommonDir);
            makeInGitDir(common);
            if (const QString own = ownGitDir(workspace, common, home); !own.isEmpty()) make(own + "/config.worktree", "");
        }
        for (const QString& nested : nestedDotGits(workspace))
            if (QFileInfo(nested).isDir()) makeInGitDir(nested);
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
    if (caller.network && caller.hosts && target.network &&
        !(target.hosts && AllowedHosts::parse(*target.hosts).allowsNoMoreThan(AllowedHosts::parse(*caller.hosts))))
        return false;
    if (target.root.isEmpty()) return true;  // reaches no workspace at all
    if (caller.root.isEmpty()) return false;
    return within(QDir::cleanPath(target.root), QDir::cleanPath(caller.root));
}

std::optional<QStringList> combineHosts(const std::optional<QStringList>& global,
                                        const std::optional<QStringList>& profile) {
    if (!global || !profile) return global ? global : profile;
    QStringList out = *global + *profile;
    out.removeDuplicates();
    return out;
}

std::optional<QStringList> hostsAtMost(const std::optional<QStringList>& hosts, const QStringList& most) {
    if (hosts && AllowedHosts::parse(*hosts).allowsNoMoreThan(AllowedHosts::parse(most))) return hosts;
    return most;
}

AllowHost allowHost(const RefusedHosts::Host& host, const QStringList& paneHosts,
                    const std::optional<QStringList>& global, const Profile* profile) {
    AllowHost out;
    const auto allows = [&](const QStringList& hosts) { return AllowedHosts::parse(hosts).allows(host.name, host.port); };
    if (!AllowedHosts::isHostName(host.name)) {
        out.note = QStringLiteral("An address can't be allowed, only a host name.");
        return out;
    }
    if (allows(paneHosts)) {
        out.note = QStringLiteral("It's on the list, but has no public address, so it can't be reached.");
        return out;
    }
    const std::optional<QStringList> now = combineHosts(global, profile ? profile->hosts : std::nullopt);
    if (!now || allows(*now)) {
        out.note = QStringLiteral("config.toml allows it now: panes started from here on can reach it.");
        return out;
    }
    // Where fewer panes get it, when both have a list.
    const bool inProfile = profile && profile->hosts;
    out.table = inProfile ? QStringLiteral("[[sandbox.profile]] with path = \"%1\"").arg(profile->path) : QStringLiteral("[sandbox]");
    QStringList quoted;
    for (QString entry : (inProfile ? *profile->hosts : *global) + QStringList{host.entry()})
        quoted << u'"' + entry.replace(u'\\', QLatin1String("\\\\")).replace(u'"', QLatin1String("\\\"")) + u'"';
    out.line = QStringLiteral("allow_hosts = [%1]").arg(quoted.join(QStringLiteral(", ")));
    return out;
}

QJsonArray describeRefused(const RefusedHosts& refused, const QStringList& paneHosts,
                           const std::optional<QStringList>& global, const Profile* profile) {
    QJsonArray out;
    for (const RefusedHosts::Host& h : refused.hosts()) {
        const AllowHost how = allowHost(h, paneHosts, global, profile);
        QJsonObject o{{QStringLiteral("host"), h.name}, {QStringLiteral("port"), h.port}, {QStringLiteral("count"), h.count}};
        if (how.note.isEmpty()) {
            o[QStringLiteral("config_line")] = how.line;
            o[QStringLiteral("config_table")] = how.table;
        } else {
            o[QStringLiteral("note")] = how.note;
        }
        out << o;
    }
    return out;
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
        p.hosts = hostList(map.value("allow_hosts"));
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
        if ((flag == "--bind" || flag == "--ro-bind" || flag == "--ro-bind-try") && i + 2 < a.size()) {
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

bool writeClaudeStateCopy(const QString& stateFile, const QString& copy, const Placement& placement,
                          const QString& homeDir, QString* problem) {
    if (problem) problem->clear();
    QJsonObject root;
    QFile in(stateFile);
    QJsonParseError parse{};
    if (!in.open(QIODevice::ReadOnly)) {
        if (problem) *problem = in.errorString();
    } else {
        const QJsonDocument doc = QJsonDocument::fromJson(in.readAll(), &parse);
        if (doc.isObject()) root = doc.object();
        else if (problem)
            *problem = parse.error == QJsonParseError::NoError ? QStringLiteral("not a JSON object") : parse.errorString();
    }

    // Claude Code files a repository's settings under its root, and a linked
    // worktree's under the main checkout's (a bare repository's own folder).
    const QString workspace = QDir::cleanPath(placement.workspaceRoot);
    QStringList own{workspace, QDir::cleanPath(placement.workingDirectory)};
    if (!placement.gitCommonDir.isEmpty()) own << mainCheckoutOf(placement.gitCommonDir);
    const bool mounted = mountsWorkspace(workspace, homeDir);
    auto isOwn = [&](const QString& path) {
        return own.contains(path) || (mounted && within(path, workspace));
    };
    const QString trusted = QStringLiteral("hasTrustDialogAccepted");
    QJsonObject projects;
    const QJsonObject all = root.value(QStringLiteral("projects")).toObject();
    for (auto it = all.begin(); it != all.end(); ++it) {
        if (isOwn(it.key())) {
            projects[it.key()] = it.value();
        } else if (it.value().toObject().value(trusted).toBool()) {
            // Trusting a folder covers what's in it: only that is kept.
            for (const QString& dir : std::as_const(own))
                if (within(dir, it.key())) projects[it.key()] = QJsonObject{{trusted, true}};
        }
    }
    if (root.contains(QStringLiteral("projects"))) root[QStringLiteral("projects")] = projects;

    // Where the person's GitHub repositories are checked out, here and on
    // other machines.
    const QString repoPaths = QStringLiteral("githubRepoPaths");
    if (root.contains(repoPaths)) {
        QJsonObject kept;
        const QJsonObject repos = root.value(repoPaths).toObject();
        for (auto it = repos.begin(); it != repos.end(); ++it) {
            QJsonArray paths;
            for (const QJsonValue& path : it.value().toArray())
                if (isOwn(path.toString())) paths.append(path);
            if (!paths.isEmpty()) kept[it.key()] = paths;
        }
        root[repoPaths] = kept;
    }
    root.remove(QStringLiteral("otherHostRepoPaths"));

    QFile::remove(copy);
    QSaveFile out(copy);
    if (!out.open(QIODevice::WriteOnly)) return false;
    out.setPermissions(QFileDevice::ReadOwner | QFileDevice::WriteOwner);
    out.write(QJsonDocument(root).toJson(QJsonDocument::Indented));
    return out.commit();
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
