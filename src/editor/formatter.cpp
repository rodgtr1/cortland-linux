#include "formatter.h"

#include "pathutil.h"
#include "sandbox.h"

#include <QDir>
#include <QFileInfo>
#include <QHash>
#include <QMutex>
#include <QProcess>
#include <QProcessEnvironment>
#include <QScopeGuard>
#include <QSet>

#include <algorithm>
#include <cerrno>
#include <fcntl.h>
#include <sys/syscall.h>
#include <unistd.h>

namespace formatter {

QList<Tool> tools(const QString& extension) {
    static const QSet<QString> prettier{"js",  "jsx",  "mjs",  "cjs",      "ts",  "tsx", "mts",  "cts",
                                        "json", "jsonc", "json5", "css",    "scss", "less", "html", "htm",
                                        "vue", "md",   "markdown", "mdx", "yaml", "yml", "graphql", "gql"};
    const QString e = extension.toLower();
    if (prettier.contains(e)) return {Tool{"prettier", {"--stdin-filepath", "{file}"}}};
    // The Mac reaches swift-format through xcrun; here it is on PATH.
    if (e == "swift") return {Tool{"swift-format", {"format", "--assume-filename", "{file}", "-"}}};
    // rustfmt on stdin doesn't read the edition from Cargo.toml and defaults
    // to 2015, which rejects `async fn`.
    if (e == "rs") return {Tool{"rustfmt", {"--edition", "2021", "--emit", "stdout"}}};
    if (e == "go") return {Tool{"gofmt", {}}};
    if (e == "py")
        return {Tool{"ruff", {"format", "--stdin-filename", "{file}", "-"}},
                Tool{"black", {"--quiet", "--stdin-filename", "{file}", "-"}}};
    return {};
}

static bool isExecutable(const QString& path) {
    const QFileInfo info(path);
    return info.isFile() && info.isExecutable();
}

namespace {

// The config files that the formatters look for in the folders above a file.
const char* const kConfigFiles[] = {
    ".prettierrc", ".prettierrc.json", ".prettierrc.json5", ".prettierrc.yaml", ".prettierrc.yml", ".prettierrc.toml",
    ".prettierrc.js", ".prettierrc.cjs", ".prettierrc.mjs", ".prettierrc.ts", ".prettierrc.cts", ".prettierrc.mts",
    "prettier.config.js", "prettier.config.cjs", "prettier.config.mjs", "prettier.config.ts", "prettier.config.cts",
    "prettier.config.mts",
    ".editorconfig", "package.json", "rustfmt.toml", ".rustfmt.toml", "ruff.toml", ".ruff.toml", "pyproject.toml",
    ".swift-format",
};

// In home: where Cortland and other programs keep their sockets, or logins.
const char* const kPrivateFolders[] = {
    ".config/cortland", ".local/share", ".local/state", ".cache", ".ssh", ".gnupg",
    ".claude", ".codex", ".gemini", ".antigravity", ".pi",
};

QString homeDir() { return QDir::cleanPath(QDir::homePath()); }
QString folderOf(const QString& path) { return QFileInfo(path).path(); }

// With links resolved; as it is when it doesn't exist.
QString realPath(const QString& path) {
    const QString canonical = QFileInfo(path).canonicalFilePath();
    return canonical.isEmpty() ? QDir::cleanPath(path) : canonical;
}

// Whether a folder can be shown to a formatter whole. Not one that is or holds
// home or a place where sockets are: read-only, they can still be connected to.
bool canShowWhole(const QString& folder) {
    if (folder.trimmed() != folder) return false;  // buildArgs trims its extras, and would mount another one
    QStringList places{homeDir(), QStringLiteral("/tmp"), QStringLiteral("/run")};
    for (const char* rel : kPrivateFolders) places << homeDir() + '/' + QLatin1String(rel);
    for (const char* name : {"XDG_RUNTIME_DIR", "XDG_CONFIG_HOME", "XDG_DATA_HOME", "XDG_STATE_HOME", "XDG_CACHE_HOME"})
        places << qEnvironmentVariable(name);
    for (const char* name : {"CORTLAND_SOCKET_PATH", "CORTLAND_DAEMON_SOCKET"})
        if (const QString socket = qEnvironmentVariable(name); !socket.isEmpty()) places << folderOf(socket);
    const QString real = realPath(folder);
    return std::none_of(places.cbegin(), places.cend(), [&](const QString& place) {
        return !place.isEmpty() && (pathutil::isWithin(realPath(place), real) ||
                                    pathutil::isWithin(QDir::cleanPath(place), real));
    });
}

// What of the host a sandbox made with these bwrap arguments shows.
class View {
public:
    explicit View(const QStringList& bwrapArgs) {
        for (const QVariant& v : Sandbox::describeMounts(bwrapArgs)) {
            const QVariantMap mount = v.toMap();
            m_shown.insert(mount["path"].toString(), mount["mode"] != QLatin1String("tmpfs"));
        }
        // /bin, where it's a link into /usr.
        for (qsizetype i = 0; i + 2 < bwrapArgs.size() && bwrapArgs[i] != QLatin1String("--"); ++i)
            if (bwrapArgs[i] == QLatin1String("--symlink")) m_shown.insert(bwrapArgs[i + 2], true);
    }
    bool shows(QString path) const {
        for (path = QDir::cleanPath(path);; path = folderOf(path)) {
            if (const auto it = m_shown.constFind(path); it != m_shown.cend()) return *it;
            if (path == folderOf(path)) return false;
        }
    }

private:
    QHash<QString, bool> m_shown;  // by path; false for an empty tmpfs
};

Sandbox::Options sandboxOptions() {
    Sandbox::Options o;  // no workspace: that one is writable
    o.allowNetwork = false;
    o.agents = false;
    o.unsetEnv = Sandbox::envToUnset(QProcessEnvironment::systemEnvironment().keys());
    return o;
}

// What every formatter's sandbox shows, whatever the file.
View commonView() { return View(Sandbox::buildArgs({}, {}, sandboxOptions())); }

// A file's folder and the top of its repository, by the paths they have in the
// sandbox. No root outside a repository, or in one that can't be shown whole
// (home kept in git).
struct Place {
    QString root;
    QString directory;
};

Place placeOf(const QString& filePath, const View& common) {
    const QString directory = QDir::cleanPath(QFileInfo(filePath).absolutePath());
    const Place outside{{}, directory};
    const QString realDirectory = QFileInfo(directory).canonicalFilePath();
    if (realDirectory.isEmpty()) return outside;
    const QString realRoot = Sandbox::workspaceRootFor(realDirectory);
    if (!QFileInfo::exists(realRoot + "/.git") || !canShowWhole(realRoot)) return outside;
    // A project opened through a link stays at that path, so the config files
    // are those above the link. Not when the link is in a mounted folder, as
    // bwrap can't mount over it, or leads to a folder within the repository.
    for (QString d = directory;; d = folderOf(d)) {
        if (realPath(d) == realRoot) {
            if (d == realRoot || (!common.shows(d) && d.trimmed() == d)) return {d, directory};
            break;
        }
        if (d == folderOf(d)) break;
    }
    return {realRoot, realDirectory};
}

// The config files in the folders above the repository (or above the file,
// outside one), up to home, the nearest first.
QStringList configFilesAbove(const Place& place, const View& common) {
    QStringList out;
    const QString home = realPath(homeDir());
    for (QString d = place.root.isEmpty() ? place.directory : folderOf(place.root);; d = folderOf(d)) {
        const bool atHome = realPath(d) == home;
        for (const char* name : kConfigFiles) {
            const QFileInfo f(QDir(d).filePath(QLatin1String(name)));
            if (!f.isFile() || common.shows(f.filePath())) continue;
            // In home a link may lead anywhere, as dotfiles do. Elsewhere, in
            // an unpacked download say, it mustn't pass off ~/.ssh/id_rsa as one.
            if (f.isSymLink() && !atHome &&
                std::none_of(std::begin(kConfigFiles), std::end(kConfigFiles), [&](const char* config) {
                    return QFileInfo(f.canonicalFilePath()).fileName() == QLatin1String(config);
                }))
                continue;
            out << f.filePath();
        }
        if (atHome || d == folderOf(d)) return out;
    }
}

// Where a path leads, link by link.
struct Route {
    QStringList steps;  // the path, then the one that each link on it gives
    // A link on the way is the project's, or it ends there: the project says
    // where it leads, so nothing more may be mounted for it.
    bool viaProject = false;
    QString end() const { return steps.last(); }
};

Route follow(const QString& path, const QString& projectRoot) {
    Route route{{QDir::cleanPath(path)}};
    const QString project = projectRoot.isEmpty() ? QString() : realPath(projectRoot);
    while (route.steps.size() <= 40) {
        const QString current = route.end();
        QString next;
        for (qsizetype slash = current.indexOf('/', 1);; slash = current.indexOf('/', slash + 1)) {
            const QString part = current.left(slash);  // all of it for -1
            if (const QFileInfo f(part); f.isSymLink()) {
                route.viaProject = route.viaProject || pathutil::isWithin(part, project);
                next = QDir::cleanPath(f.symLinkTarget() + current.mid(part.size()));
                break;
            }
            if (slash < 0) break;
        }
        if (next.isEmpty()) break;
        route.steps << next;
    }
    // Not where the system says it ends (".." after a link, say): trust none of it.
    if (pathutil::isWithin(route.end(), project) || route.end() != realPath(path)) route.viaProject = true;
    return route;
}

// What a formatter on the search path needs besides its own folder: for a
// Python one its venv and that one's Python, for Prettier the node_modules it's
// in. `file` is the formatter's real file. Empty when it isn't laid out so.
QStringList installationOf(const Tool& tool, const QString& file, const QString& projectRoot, const View& common) {
    QStringList out;
    const auto add = [&](const QString& folder) {
        if (!common.shows(folder) && canShowWhole(folder)) out << folder;
    };
    const auto nearestAbove = [&](const auto& matches) {
        for (QString d = folderOf(file); d != folderOf(d); d = folderOf(d))
            if (matches(QFileInfo(d))) return d;
        return QString();
    };
    if (tool.name == QLatin1String("prettier")) {
        const QString modules =
            nearestAbove([](const QFileInfo& d) { return d.fileName() == QLatin1String("node_modules"); });
        if (!modules.isEmpty()) add(modules);
    } else if (tool.name == QLatin1String("ruff") || tool.name == QLatin1String("black")) {
        const QString venv =
            nearestAbove([](const QFileInfo& d) { return QFileInfo(d.filePath() + "/pyvenv.cfg").isFile(); });
        if (venv.isEmpty()) return out;
        add(venv);
        const Route python = follow(venv + "/bin/python", projectRoot);
        if (python.viaProject || !isExecutable(python.end())) return out;
        // Its bin/ is in the installation. uv reaches one through a link named
        // for the minor version, which has to be there too.
        const QString installation = folderOf(folderOf(python.end()));
        for (const QString& step : python.steps)
            if (folderOf(step).endsWith(QLatin1String("/bin")) && realPath(folderOf(folderOf(step))) == installation)
                add(folderOf(folderOf(step)));
    }
    return out;
}

} // namespace

QString executable(const Tool& tool, const QString& filePath, const QString& searchPath) {
    // Only Prettier: a project pins one in its node_modules, while a gofmt
    // there would be something posing as it.
    if (tool.name == QLatin1String("prettier")) {
        const Place place = placeOf(filePath, commonView());
        for (QString d = place.directory; !place.root.isEmpty(); d = folderOf(d)) {
            const QString candidate = QDir(d).filePath(QStringLiteral("node_modules/.bin/prettier"));
            if (isExecutable(candidate) && pathutil::isWithin(realPath(candidate), realPath(place.root))) return candidate;
            if (d == place.root || d == folderOf(d)) break;
        }
    }
    // Relative entries ("." or "bin") are skipped: they'd be the project's.
    for (const QString& entry : searchPath.split(':', Qt::SkipEmptyParts)) {
        if (!QDir::isAbsolutePath(entry)) continue;
        const QString candidate = QDir(entry).filePath(tool.name);
        if (isExecutable(candidate)) return candidate;
    }
    return {};
}

struct RunResult {
    int status = -1;
    bool started = false;
    QString out, err, startError;
};

// `program` is bwrap when `sandboxed`: then started says whether the program
// in the sandbox did, and startError is bwrap's.
static RunResult run(const QString& program, QStringList args, const QString& input, const QString& searchPath,
                     const QString& directory, int timeoutMs, bool sandboxed = false) {
    QProcess p;
    QProcessEnvironment env = QProcessEnvironment::systemEnvironment();
    // The child gets the search path the lookup used: Prettier's launcher is
    // an `env node` script and needs to find node.
    if (!searchPath.isEmpty()) env.insert("PATH", searchPath);
    p.setProcessEnvironment(env);
    if (!directory.isEmpty()) p.setWorkingDirectory(directory);
    RunResult r;
    // bwrap's own failures look like a formatter's (status 1 and a message),
    // but it reports an exit code here only for a program that ran.
    int statusPipe[2] = {-1, -1};
    if (sandboxed) {
        if (::pipe2(statusPipe, O_CLOEXEC) != 0) {
            r.startError = qt_error_string(errno);
            return r;
        }
        args = QStringList{QStringLiteral("--json-status-fd"), QString::number(statusPipe[1])} + args;
        p.setChildProcessModifier([fd = statusPipe[1]] {
            // Nothing else open in Cortland, such as a connection to
            // cortlandd, may be passed on into the sandbox.
            constexpr unsigned kCloseOnExec = 1u << 2;  // CLOSE_RANGE_CLOEXEC
#ifdef SYS_close_range
            const bool marked = ::syscall(SYS_close_range, 3u, ~0u, kCloseOnExec) == 0;
#else
            const bool marked = false;
#endif
            if (!marked)
                for (int other = 3, end = int(::sysconf(_SC_OPEN_MAX)); other < end; ++other)
                    ::fcntl(other, F_SETFD, FD_CLOEXEC);
            ::fcntl(fd, F_SETFD, 0);
        });
    }
    p.start(program, args);
    const bool launched = p.waitForStarted(5000);
    if (sandboxed) ::close(statusPipe[1]);
    const auto closeStatus = qScopeGuard([&] {
        if (sandboxed) ::close(statusPipe[0]);
    });
    if (!launched) {
        r.startError = p.errorString();
        return r;
    }
    r.started = true;
    p.write(input.toUtf8());
    p.closeWriteChannel();
    if (!p.waitForFinished(timeoutMs)) {
        p.kill();  // and bwrap's sandbox ends with it, and everything in that
        p.waitForFinished(2000);
        r.err = QStringLiteral("Timed out after %1 seconds.").arg(timeoutMs / 1000);
        return r;
    }
    r.status = p.exitStatus() == QProcess::NormalExit ? p.exitCode() : -1;
    r.out = QString::fromUtf8(p.readAllStandardOutput());
    r.err = QString::fromUtf8(p.readAllStandardError());
    if (sandboxed) {
        QByteArray report;
        char buffer[512];
        // Never waits: whoever had the other end is gone, or has nothing to say.
        ::fcntl(statusPipe[0], F_SETFL, O_NONBLOCK);
        for (ssize_t n; (n = ::read(statusPipe[0], buffer, sizeof buffer)) > 0;) report.append(buffer, n);
        if (!report.contains("\"exit-code\"")) {
            r.started = false;
            r.startError = r.err.trimmed();
            if (r.startError.isEmpty()) r.startError = QStringLiteral("bwrap exited with status %1.").arg(r.status);
        }
    }
    return r;
}

// Runs `tool`, which is at `exe`, for a file, in its sandbox. "{file}" in `args`
// is the file's path. When it doesn't start, startError is the whole message.
static RunResult runConfined(const Tool& tool, QString exe, const QStringList& args, const QString& input,
                             const QString& filePath, const QString& searchPath) {
    RunResult r;
    const QString bwrap = Sandbox::bwrapPath();
    if (bwrap.isEmpty()) {
        r.startError = QStringLiteral(
            "Format Document runs formatters in a sandbox, which needs bubblewrap. Install it and try again.");
        return r;
    }
    const View common = commonView();
    const Place place = placeOf(filePath, common);
    const QStringList configs = configFilesAbove(place, common);
    Sandbox::Options o = sandboxOptions();
    o.extraReadOnly = configs;
    if (!place.root.isEmpty()) o.extraReadOnly << place.root;
    // Nothing for the project's own Prettier, nor where one of its links leads.
    if (!follow(folderOf(exe), place.root).viaProject) {
        // Through a link to its folder (fnm has one for each shell), by the
        // folder's own path, which may be mounted.
        if (!common.shows(exe)) exe = realPath(folderOf(exe)) + '/' + QFileInfo(exe).fileName();
        const Route route = follow(exe, place.root);
        // The folder it's in, or only the file when that folder can't be shown.
        const auto show = [&](const QString& file) {
            if (common.shows(file)) return;
            if (canShowWhole(folderOf(file))) o.extraReadOnly << folderOf(file);
            else if (!route.viaProject) o.extraReadOnly << file;
        };
        show(exe);
        // uv, say, puts a link in ~/.local/bin to where the formatter is.
        if (!route.viaProject) {
            show(route.end());
            o.extraReadOnly += installationOf(tool, route.end(), place.root, common);
            // Homebrew's leads through a folder that isn't mounted.
            const View view(Sandbox::buildArgs({}, {}, o));
            if (!std::all_of(route.steps.cbegin(), route.steps.cend(), [&](const QString& s) { return view.shows(s); }))
                exe = route.end();
        }
    }
    const View view(Sandbox::buildArgs({}, {}, o));
    // In the file's folder, where rustfmt starts looking for its config. When
    // that isn't mounted, the nearest folder above with one finds the same.
    if (view.shows(place.directory)) o.workingDirectory = place.directory;
    else if (!configs.isEmpty()) o.workingDirectory = folderOf(configs.first());

    QStringList path;
    for (const QString& entry : searchPath.split(':', Qt::SkipEmptyParts)) {
        // One that is a link only outside (fnm's again), by what it leads to.
        const QString real = realPath(entry);
        path << (QDir::isAbsolutePath(entry) && !view.shows(entry) && view.shows(real) ? real : entry);
    }
    QStringList toolArgs;
    for (const QString& a : args)
        toolArgs << (a == "{file}" ? QDir(place.directory).filePath(QFileInfo(filePath).fileName()) : a);
    // --new-session: or it could type into the terminal Cortland was started from.
    r = run(bwrap, QStringList{QStringLiteral("--new-session")} + Sandbox::buildArgs(exe, toolArgs, o), input,
            path.join(':'), QStringLiteral("/"), 15000, true);
    if (!r.started)
        r.startError = QStringLiteral("Cortland couldn't start the formatter in its sandbox: %1").arg(r.startError);
    return r;
}

Outcome format(const QString& text, const QString& filePath, const QString& searchPath) {
    const QList<Tool> candidates = tools(QFileInfo(filePath).suffix());
    for (const Tool& tool : candidates) {
        const QString exe = executable(tool, filePath, searchPath);
        if (exe.isEmpty()) continue;
        const RunResult r = runConfined(tool, exe, tool.arguments, text, filePath, searchPath);
        if (!r.started) return {Outcome::Failed, r.startError, {}};
        if (r.status != 0) {
            const QString message = r.err.trimmed();
            return {Outcome::Failed,
                    message.isEmpty() ? QString("%1 exited with status %2.").arg(tool.name).arg(r.status) : message,
                    {}};
        }
        // Never trade a non-empty buffer for an empty one.
        if (r.out.isEmpty() && !text.isEmpty())
            return {Outcome::Failed, QString("%1 produced no output.").arg(tool.name), {}};
        return {Outcome::Formatted, r.out, {}};
    }
    QStringList names;
    for (const Tool& t : candidates) names << t.name;
    return {Outcome::NoFormatter, {}, names};
}

bool prettierConfigMissing(const QString& filePath, const QString& searchPath) {
    const QList<Tool> t = tools(QFileInfo(filePath).suffix());
    if (t.isEmpty() || t.first().name != "prettier") return false;
    const QString exe = executable(t.first(), filePath, searchPath);
    if (exe.isEmpty()) return false;
    // Prints the config's path and exits 0, or exits non-zero when there is none.
    const RunResult r = runConfined(t.first(), exe, {"--find-config-path", "{file}"}, {}, filePath, searchPath);
    return r.started && r.status != 0;
}

QString shellSearchPath() {
    static QMutex mutex;
    static QString cached;
    QMutexLocker lock(&mutex);
    if (!cached.isEmpty()) return cached;
    const QString inherited = qEnvironmentVariable("PATH", "/usr/local/bin:/usr/bin:/bin");
    const QString shell = qEnvironmentVariable("SHELL", "/bin/bash");
    // printenv rather than `echo $PATH`: fish holds PATH as a list.
    const RunResult r = run(shell, {"-ilc", "printenv PATH"}, {}, {}, {}, 5000);
    QString path;
    if (r.status == 0) {
        // Startup files can print; PATH is the last line.
        const QStringList lines = r.out.split('\n', Qt::SkipEmptyParts);
        if (!lines.isEmpty()) path = lines.last().trimmed();
    }
    cached = path.contains('/') ? path : inherited;
    return cached;
}

MinimalEdit minimalEdit(const QString& oldText, const QString& newText) {
    const int limit = int(std::min(oldText.size(), newText.size()));
    int prefix = 0;
    while (prefix < limit && oldText[prefix] == newText[prefix]) ++prefix;
    // Never cut between the halves of a surrogate pair.
    if (prefix > 0 && oldText[prefix - 1].isHighSurrogate()) --prefix;
    int suffix = 0;
    while (suffix < limit - prefix && oldText[oldText.size() - 1 - suffix] == newText[newText.size() - 1 - suffix])
        ++suffix;
    if (suffix > 0 && oldText[oldText.size() - suffix].isLowSurrogate()) --suffix;
    return {prefix, int(oldText.size()) - prefix - suffix, newText.mid(prefix, newText.size() - prefix - suffix)};
}

int caretAfter(const MinimalEdit& edit, int caret) {
    const int replaced = int(edit.replacement.size());
    if (caret <= edit.start) return caret;
    if (caret >= edit.start + edit.length) return caret + replaced - edit.length;
    return edit.start + std::min(caret - edit.start, replaced);
}

} // namespace formatter
