#include "sandbox.h"

#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QMap>
#include <QStandardPaths>

namespace Sandbox {
namespace {

QString g_bwrapOverride;

// The system, read-only. A merged-/usr link (/bin -> usr/bin) is recreated as
// the same link rather than mounted twice.
const char* const kSystemRoots[] = {"/usr", "/bin", "/sbin", "/lib", "/lib64", "/lib32", "/etc", "/opt"};

// Shell startup files and tool configuration: read-only, so nothing in the
// sandbox can plant a command that runs later outside it.
const char* const kHomeReadOnly[] = {
    ".bashrc", ".bash_profile", ".bash_login", ".bash_logout", ".profile", ".inputrc",
    ".zshrc", ".zshenv", ".zprofile", ".zlogin", ".config/starship.toml",
    ".gitconfig", ".config/git", ".config/mise", ".config/cortland",
    // Where agents and their runtimes are installed.
    ".local/bin", ".local/share/mise", ".local/share/claude", ".local/share/pnpm",
    ".nvm", ".bun", ".volta", ".cargo", ".rustup", ".npm-global",
};

// Agent state and auth, and caches: read-write, or the agents can't run.
const char* const kHomeReadWrite[] = {
    ".claude", ".claude.json", ".codex", ".pi", ".gemini", ".antigravity", ".npm", ".cache",
};

QString expandHome(const QString& path, const QString& home) {
    if (path == "~") return home;
    if (path.startsWith("~/")) return home + path.mid(1);
    return path;
}

// Whether `path` is `root` or inside it, by whole components.
bool within(const QString& path, const QString& root) {
    if (root == "/") return true;
    return path == root || path.startsWith(root + '/');
}

struct Mounts {
    // Bind mounts by destination: true for read-write. Sorted by path, a
    // parent always comes before what's mounted inside it.
    QMap<QString, bool> binds;
    void add(const QString& path, bool writable) {
        const QString p = QDir::cleanPath(path);
        if (p.isEmpty() || !p.startsWith('/') || !QFileInfo::exists(p)) return;
        binds[p] = binds.value(p, false) || writable;
    }
};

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
    QFile f(dotGit);
    if (!f.open(QIODevice::ReadOnly)) return {};
    const QString line = QString::fromUtf8(f.readLine()).trimmed();
    if (!line.startsWith("gitdir:")) return {};
    QString gitDir = line.mid(7).trimmed();
    if (QDir::isRelativePath(gitDir)) gitDir = QDir(workspaceRoot).filePath(gitDir);
    gitDir = QDir::cleanPath(gitDir);
    // A linked worktree's gitdir names the shared directory in `commondir`
    // (usually ../..); a submodule's gitdir is its whole repository.
    QString common = gitDir;
    QFile cf(QDir(gitDir).filePath("commondir"));
    if (cf.open(QIODevice::ReadOnly)) {
        const QString rel = QString::fromUtf8(cf.readLine()).trimmed();
        if (!rel.isEmpty()) common = QDir::isRelativePath(rel) ? QDir(gitDir).filePath(rel) : rel;
    }
    const QString resolved = QFileInfo(common).canonicalFilePath();
    return resolved.isEmpty() ? QString() : resolved;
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

    // The control socket: its folder is Cortland's config folder (read-only;
    // connecting to a socket doesn't need a writable mount), or a private
    // folder of a test or scripted instance.
    if (!opts.socketPath.isEmpty()) {
        const QString dir = QFileInfo(opts.socketPath).absolutePath();
        if (dir != QDir::cleanPath(home + "/.config/cortland")) m.add(dir, true);
    }

    // The workspace, unless it is home itself or holds it: that would hand
    // the whole home back.
    const QString workspace = QDir::cleanPath(opts.workspaceRoot);
    if (!opts.workspaceRoot.isEmpty() && !within(home, workspace)) m.add(workspace, true);
    if (!opts.gitCommonDir.isEmpty() && !within(home, QDir::cleanPath(opts.gitCommonDir))) {
        m.add(opts.gitCommonDir, true);
        // The worktree's own gitdir normally sits inside the common dir.
        QFile f(QDir(workspace).filePath(".git"));
        if (f.open(QIODevice::ReadOnly)) {
            const QString line = QString::fromUtf8(f.readLine()).trimmed();
            if (line.startsWith("gitdir:")) {
                QString gitDir = line.mid(7).trimmed();
                if (QDir::isRelativePath(gitDir)) gitDir = QDir(workspace).filePath(gitDir);
                gitDir = QDir::cleanPath(gitDir);
                if (!within(gitDir, QDir::cleanPath(opts.gitCommonDir)) && !within(home, gitDir)) m.add(gitDir, true);
            }
        }
    }

    // The person's own additions, which may include anything, even what's
    // otherwise kept out.
    for (const QString& p : opts.extraReadOnly) m.add(expandHome(p.trimmed(), home), false);
    for (const QString& p : opts.extraReadWrite) m.add(expandHome(p.trimmed(), home), true);

    for (auto it = m.binds.cbegin(); it != m.binds.cend(); ++it)
        out << (it.value() ? "--bind" : "--ro-bind") << it.key() << it.key();

    if (!opts.allowNetwork) out << "--unshare-net";
    out << "--unshare-pid" << "--unshare-ipc" << "--die-with-parent";
    const QString chdir = !opts.workingDirectory.isEmpty() ? opts.workingDirectory
                        : !workspace.isEmpty()             ? workspace
                                                           : home;
    out << "--chdir" << QDir::cleanPath(chdir);
    out << "--" << program;
    out += args;
    return out;
}

} // namespace Sandbox
