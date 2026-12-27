#include "gitguard.h"
#include "pathutil.h"

#include <QDateTime>
#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QHash>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QLockFile>
#include <QMutex>
#include <QProcess>
#include <QProcessEnvironment>
#include <QRegularExpression>
#include <QSaveFile>
#include <QSet>
#include <QTemporaryDir>

#include <algorithm>
#include <cerrno>
#include <filesystem>
#include <sys/stat.h>

namespace gitguard {

Git ask(const QString& directory, const QStringList& args, int timeoutMs, const QByteArray& input) {
    QProcess p;
    p.setWorkingDirectory(directory);
    QProcessEnvironment env = QProcessEnvironment::systemEnvironment();
    env.insert(QStringLiteral("LC_ALL"), QStringLiteral("C"));
    env.insert(QStringLiteral("GIT_TERMINAL_PROMPT"), QStringLiteral("0"));
    env.insert(QStringLiteral("GIT_OPTIONAL_LOCKS"), QStringLiteral("0"));
    p.setProcessEnvironment(env);
    p.start(QStringLiteral("git"), QStringList{"-c", "color.ui=never", "-c", "core.fsmonitor=false"} + args);
    if (!input.isEmpty()) p.write(input);
    p.closeWriteChannel();
    if (!p.waitForFinished(timeoutMs)) {
        p.kill();
        p.waitForFinished(1000);
        return {false, {}, QStringLiteral("git timed out"), -1};
    }
    const bool normal = p.exitStatus() == QProcess::NormalExit;
    return {normal && p.exitCode() == 0, QString::fromUtf8(p.readAllStandardOutput()),
            QString::fromUtf8(p.readAllStandardError()), normal ? p.exitCode() : -1};
}

// MARK: - The rule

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
    const QFileInfo repo(root);
    return resolved(repo.absolutePath() + QLatin1Char('/') + repo.fileName() + QStringLiteral(".worktrees"));
}

QString commonDirOf(const QString& root) {
    const Git g = ask(root, {QStringLiteral("rev-parse"), QStringLiteral("--path-format=absolute"), QStringLiteral("--git-common-dir")},
                      10000);
    return g.ok ? g.out.trimmed() : QString();
}

AgentPlaces::AgentPlaces(const QString& root, const QString& worktree) {
    const QString found = commonDirOf(root);
    common = found.isEmpty() ? QString() : resolved(found);
    // The main checkout too, when that's a worktree's.
    const QString main = QFileInfo(common).fileName() == QLatin1String(".git") ? QFileInfo(common).path() : QString();
    dirs << common << resolved(worktree);
    for (const QString& checkout : {resolved(root), main})
        if (!checkout.isEmpty()) dirs << checkout << worktreesFolder(checkout);
}

bool AgentPlaces::inside(const QString& p) const {
    return std::any_of(dirs.cbegin(), dirs.cend(), [&](const QString& d) { return within(p, d); });
}

bool AgentPlaces::isProtectedConfig(const QString& p) const {
    if (p == common + QStringLiteral("/config") || p == common + QStringLiteral("/config.worktree")) return true;
    const QString each = common + QStringLiteral("/worktrees/");
    return p.startsWith(each) && p.mid(each.size()).section(QLatin1Char('/'), 1) == QLatin1String("config.worktree");
}

bool AgentPlaces::holds(const QString& path) const {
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

bool ConfigView::has(const QString& section, const QString& subPrefix) const {
    return std::any_of(entries.cbegin(), entries.cend(),
                       [&](const ConfigEntry& e) { return e.section == section && e.sub.startsWith(subPrefix); });
}

ConfigView readConfig(const QString& dir, const QStringList& gitArgs) {
    ConfigView v{dir, gitArgs, {}, {}};
    // Of one file, or as git reads it all.
    const bool all = !gitArgs.contains(QLatin1String("--file"));
    const QStringList list{"--list", "--show-origin", "-z"};
    const Git g = ask(dir, all ? gitArgs + QStringList{"config"} + list : QStringList{"config"} + gitArgs + list, 30000);
    QStringList parts = g.out.split(QChar(0));
    parts.removeLast();
    if (!g.ok || parts.size() % 2) {
        const QString why = g.err.trimmed();
        v.error = QStringLiteral("couldn't read git's config: ") + (why.isEmpty() ? QStringLiteral("git config failed") : why);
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

namespace {

// The file an include names, or empty when git can't say.
QString includedFile(const ConfigView& v, const ConfigEntry& e) {
    if (e.value.startsWith(QLatin1Char('~')) || e.value.startsWith(QLatin1String("%(prefix)/"))) {
        const Git g = ask(v.dir, {"-c", "cortland.path=" + e.value, "config", "-z", "--path", "--get", "cortland.path"}, 10000);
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
    const Git g = ask(v.dir, v.gitArgs + QStringList{"-c", "includeIf." + condition + ".path=" + f.fileName(), "config", "--get",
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

}  // namespace

QString configRefusal(const ConfigView& v, const AgentPlaces& agent) {
    const QString file = agentConfigFile(v, agent);
    if (file.isEmpty()) return {};
    return QStringLiteral("git would read config from %1, which an agent can write, so Cortland doesn't run it. "
                          "Run it in a terminal.")
        .arg(file);
}

void Unsafe::add(const ConfigView& v, const AgentPlaces& agent, bool every, bool noHooks) {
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
            ok = !noHooks && !e.file.isEmpty() && onePath.match(e.value).hasMatch() && !agent.holds(e.value);
        }
        const QString key = e.section + QLatin1Char('.') + e.sub + QLatin1Char('.') + e.name;
        safe[key] = ok && (!every || safe.value(key, true));
        nameOf[key] = e.sub;
    }
    for (auto it = safe.cbegin(); it != safe.cend(); ++it) {
        QStringList& list = it.key().startsWith(QLatin1String("hook.")) ? hooks : filters;
        if (!it.value() && !list.contains(nameOf[it.key()])) list << nameOf[it.key()];
    }
    filters.sort();
    hooks.sort();
}

QString Unsafe::refusal() const {
    for (const QString& name : filters + hooks)
        if (name.contains(QLatin1Char('=')))
            return QStringLiteral("git's config has a filter or hook named \"%1\", which Cortland can't turn off. "
                                  "Run it in a terminal.")
                .arg(name);
    return {};
}

QStringList Unsafe::args(bool required) const {
    QStringList out;
    for (const QString& name : hooks) out << "-c" << "hook." + name + ".enabled=false";
    for (const QString& name : filters) {
        for (const char* key : {"clean", "smudge", "process"}) out << "-c" << "filter." + name + "." + key + "=";
        out << "-c" << "filter." + name + ".required=" + (required ? "true" : "false");
    }
    return out;
}

// MARK: - The checkouts sandboxed agents have worked in

namespace {

struct Entry {
    QString path;  // links resolved
    // A sandbox's workspace that was no repository: one made around it later
    // has files an agent wrote.
    bool around = false;
    qint64 at = 0;  // when a sandbox last started there (seconds)
};

struct Record {
    QList<Entry> entries;
    bool unreadable = false;  // it's there, but what it says isn't known
};

// Kept this long after its folder has gone: a worktree can be made again at
// the same path, for the same branch.
constexpr qint64 kKeepGoneSecs = 90 * 24 * 3600;

QMutex recordMutex;  // guards all four
QString recordFileOverride;
QList<Entry> unsaved;
Record cached;
QString cachedStamp;

Record parseRecord(const QByteArray& json) {
    const QJsonDocument doc = QJsonDocument::fromJson(json);
    Record r;
    if (!doc.isArray()) {
        r.unreadable = true;
        return r;
    }
    for (const QJsonValue& v : doc.array()) {
        const QJsonObject o = v.toObject();
        Entry e{o.value(QLatin1String("path")).toString(), o.value(QLatin1String("around")).toBool(),
                o.value(QLatin1String("at")).toInteger()};
        if (e.path.startsWith(QLatin1Char('/'))) r.entries << e;
        else r.unreadable = true;
    }
    return r;
}

// Both with recordMutex held.
QString fileNow() {
    return recordFileOverride.isEmpty() ? pathutil::stateDir() + QStringLiteral("/sandboxed-checkouts.json") : recordFileOverride;
}
Record readRecord() {
    const QString file = fileNow();
    struct stat st{};
    if (::stat(QFile::encodeName(file).constData(), &st) != 0) {
        if (errno != ENOENT && errno != ENOTDIR) return {unsaved, true};
        return {unsaved, false};
    }
    // Written anew each time, so another write is another file.
    const QString stamp = QStringLiteral("%1 %2 %3 %4.%5").arg(file).arg(st.st_ino).arg(st.st_size).arg(st.st_mtim.tv_sec).arg(st.st_mtim.tv_nsec);
    if (stamp != cachedStamp) {
        QFile f(file);
        cached = f.open(QIODevice::ReadOnly) ? parseRecord(f.readAll()) : Record{{}, true};
        cachedStamp = stamp;
    }
    Record r = cached;
    r.entries += unsaved;
    return r;
}

// The checkout holding `dir`, links resolved: the nearest folder with a .git.
QString checkoutAt(const QString& dir) {
    QString at = resolved(dir);
    while (true) {
        const QFileInfo git(at + QStringLiteral("/.git"));
        if (git.exists() || git.isSymLink()) return at;
        const QString parent = QFileInfo(at).path();
        if (parent == at) return {};
        at = parent;
    }
}

struct Match {
    bool sandboxed = false;
    QStringList roots;  // the recorded folders it's in
};
Match match(const QString& dir, const QString& top) {
    const QMutexLocker lock(&recordMutex);
    const Record r = readRecord();
    Match m;
    m.sandboxed = r.unreadable;
    const QString at = top.isEmpty() ? resolved(dir) : top;
    for (const Entry& e : r.entries) {
        if (within(at, e.path)) m.roots << e.path;
        else if (!e.around || top.isEmpty() || !within(e.path, top)) continue;
        m.sandboxed = true;
    }
    return m;
}

}  // namespace

void setRecordFile(const QString& path) {
    const QMutexLocker lock(&recordMutex);
    recordFileOverride = path;
    unsaved.clear();
    cachedStamp.clear();
}

QString recordFile() {
    const QMutexLocker lock(&recordMutex);
    return fileNow();
}

bool recordSandbox(const QString& path) {
    if (path.isEmpty()) return true;
    const QMutexLocker lock(&recordMutex);
    const QString file = fileNow();
    Entry entry{resolved(path), false, QDateTime::currentSecsSinceEpoch()};
    entry.around = !QFileInfo::exists(entry.path + QStringLiteral("/.git"));
    auto known = [&](const Entry& e) { return e.path == entry.path && (e.around || !entry.around); };
    const Record now = readRecord();
    if (!now.unreadable && std::any_of(now.entries.cbegin(), now.entries.cend(),
                                       [&](const Entry& e) { return known(e) && entry.at - e.at < 24 * 3600; }) &&
        unsaved.isEmpty())
        return true;
    auto keepHere = [&] {
        if (std::none_of(unsaved.cbegin(), unsaved.cend(), known)) unsaved << entry;
        return false;
    };
    QDir().mkpath(QFileInfo(file).path());
    // Windows and cortlandd write it too.
    QLockFile only(file + QStringLiteral(".lock"));
    if (!only.tryLock(5000)) return keepHere();
    cachedStamp.clear();
    const Record r = readRecord();
    // What can't be read isn't replaced: it says every checkout counts.
    if (r.unreadable) return keepHere();
    QJsonArray out;
    auto put = [&out](const Entry& e) {
        out << QJsonObject{{QStringLiteral("path"), e.path}, {QStringLiteral("around"), e.around}, {QStringLiteral("at"), e.at}};
    };
    for (const Entry& e : r.entries) {
        if (e.path == entry.path) entry.around = entry.around || e.around;
        else if (entry.at - e.at < kKeepGoneSecs || QFileInfo::exists(e.path)) put(e);
    }
    put(entry);
    QSaveFile f(file);
    const QByteArray json = QJsonDocument(out).toJson(QJsonDocument::Compact);
    if (!f.open(QIODevice::WriteOnly) || f.write(json) != json.size() || !f.commit()) return keepHere();
    QFile::setPermissions(file, QFileDevice::ReadOwner | QFileDevice::WriteOwner);
    unsaved.clear();
    return true;
}

bool isSandboxed(const QString& dir) { return match(dir, checkoutAt(dir)).sandboxed; }

// MARK: - Before a git command

namespace {

// Whether a sandbox that's running now could write the repository's own
// config, or have git find another repository there: true for one it made, or
// one in a folder inside its workspace, which it can move away. The
// workspace's own .git is mounted so that it can't (addGitDir in sandbox.cpp).
// Read from the arguments of the running bwraps, which is right whatever
// started them, and before and after a restart.
bool runningSandboxCanSwap(const QString& common, const QString& gitDir) {
    const QStringList pids = QDir(QStringLiteral("/proc")).entryList({QStringLiteral("[0-9]*")}, QDir::Dirs);
    for (const QString& pid : pids) {
        QFile comm(QStringLiteral("/proc/%1/comm").arg(pid)), cmdline(QStringLiteral("/proc/%1/cmdline").arg(pid));
        if (!comm.open(QIODevice::ReadOnly) || comm.readAll().trimmed() != "bwrap" || !cmdline.open(QIODevice::ReadOnly)) continue;
        const QList<QByteArray> argv = cmdline.readAll().split('\0');
        QSet<QString> writable, fixed;
        for (qsizetype i = 0; i + 2 < argv.size() && argv[i] != "--"; ++i) {
            if (argv[i] == "--bind") writable.insert(QFile::decodeName(argv[i + 2]));
            else if (argv[i] == "--ro-bind") fixed.insert(QFile::decodeName(argv[i + 2]));
        }
        bool reaches = false, movable = false;
        for (const QString& w : std::as_const(writable)) {
            const bool holdsCommon = within(common, w);
            reaches = reaches || holdsCommon || within(gitDir, w);
            movable = movable || (holdsCommon && common != w && !writable.contains(QFileInfo(common).path()));
        }
        if (reaches && (movable || !fixed.contains(common + QStringLiteral("/config")) || !within(gitDir, common))) return true;
    }
    return false;
}

// The config `v` with what every `includeIf.onbranch` adds, met or not: an
// agent can switch branches just before git runs.
QString addOtherBranches(ConfigView& v, const AgentPlaces& agent) {
    QSet<QString> seen;
    const qsizetype whole = v.entries.size();
    for (qsizetype i = 0; i < v.entries.size(); ++i) {
        const ConfigEntry e = v.entries[i];
        const bool onBranch = e.section == QLatin1String("includeif") && e.sub.startsWith(QLatin1String("onbranch:"));
        // What such a file includes in turn counts however it's included.
        const bool nested = i >= whole && (e.section == QLatin1String("include") || e.section == QLatin1String("includeif"));
        if ((!onBranch && !nested) || e.name != QLatin1String("path")) continue;
        const QString file = includedFile(v, e);
        if (file.isEmpty() || agent.holds(file)) {
            ConfigView one = v;
            one.entries = {ConfigEntry{e.file, QStringLiteral("include"), {}, e.name, e.value}};
            return configRefusal(one, agent);
        }
        if (seen.contains(file) || !QFileInfo::exists(file)) continue;
        seen.insert(file);
        const ConfigView more = readConfig(v.dir, {QStringLiteral("--file"), file, QStringLiteral("--no-includes")});
        if (!more.error.isEmpty()) return more.error;
        v.entries += more.entries;
    }
    return {};
}

struct Look {
    Guard guard;
    QString top;
    QStringList where;  // git's own options to find the repository there
};

Look look(const QString& dir, bool required = false) {
    Look l;
    l.top = checkoutAt(dir);
    const Match m = match(dir, l.top);
    if (!m.sandboxed) return l;
    if (l.top.isEmpty()) {
        // No repository, and git mustn't find one an agent makes this moment.
        l.guard.args = QStringList{QStringLiteral("--git-dir=/dev/null")};
        return l;
    }
    auto refuse = [&l](const QString& why) {
        l.guard = Guard{{}, why, {}};
        return l;
    };
    const Git dirs = ask(l.top, {"rev-parse", "--path-format=absolute", "--git-common-dir", "--absolute-git-dir"});
    const QStringList found = dirs.out.split(QLatin1Char('\n'), Qt::SkipEmptyParts);
    if (!dirs.ok || found.size() != 2) return refuse(QStringLiteral("couldn't find the repository's git directory: ") + dirs.err.trimmed());
    const QString common = resolved(found[0]), gitDir = resolved(found[1]);
    // A checkout inside a workspace: its .git is the agent's to change, so git
    // is told what it says now.
    if (!m.roots.contains(l.top))
        l.where = QStringList{QStringLiteral("--git-dir=") + gitDir, QStringLiteral("--work-tree=") + l.top};
    AgentPlaces agent(l.top, l.top);
    if (agent.common != common) return refuse(QStringLiteral("couldn't find the repository's git directory"));
    agent.dirs += m.roots;
    if (runningSandboxCanSwap(common, gitDir))
        return refuse(QStringLiteral("git would read config from %1/config, which an agent can write, so Cortland doesn't run it. "
                                     "Run it in a terminal.")
                          .arg(common));
    ConfigView v = readConfig(l.top, l.where);
    if (!v.error.isEmpty()) return refuse(v.error);
    if (const QString why = configRefusal(v, agent); !why.isEmpty()) return refuse(why);
    const bool every = v.has(QStringLiteral("includeif"), QStringLiteral("onbranch:"));
    if (const QString why = addOtherBranches(v, agent); !why.isEmpty()) return refuse(why);
    Unsafe unsafe;
    unsafe.add(v, agent, every);
    if (const QString why = unsafe.refusal(); !why.isEmpty()) return refuse(why);
    l.guard.args = l.where + unsafe.args(required);
    l.guard.filters = unsafe.filters;
    return l;
}

// Where the subcommand is in `args`; args.size() when there's none.
qsizetype subcommandAt(const QStringList& args) {
    qsizetype i = 0;
    while (i < args.size() && args[i].startsWith(QLatin1Char('-')))
        i += args[i] == QLatin1String("-c") || args[i] == QLatin1String("-C") ? 2 : 1;
    return std::min(i, args.size());
}

// These never look at a file of the work tree through a filter, nor write the
// index or a ref, for which git runs hooks its config names. Writing the index
// also reads again any file as new as it is. Any other subcommand is taken to
// do either, so that a new one is guarded.
bool readsNoFiles(const QString& sub, const QStringList& args) {
    static const QSet<QString> none{
        "cat-file", "check-attr", "check-ref-format", "cherry", "commit-tree", "config",    "diff-tree", "for-each-ref", "init",    "log",
        "ls-files", "ls-remote",  "ls-tree",          "merge-base", "push",    "reflog",    "remote",    "rev-list",     "rev-parse", "show-ref",
        "version"};
    // To read one, not to set or delete it.
    if (sub == QLatin1String("symbolic-ref"))
        return !args.contains(QLatin1String("-d")) && !args.contains(QLatin1String("--delete")) &&
               std::count_if(args.cbegin(), args.cend(), [](const QString& a) { return !a.startsWith(QLatin1Char('-')); }) < 2;
    if (sub == QLatin1String("ls-files")) return !args.contains(QLatin1String("-m")) && !args.contains(QLatin1String("--modified"));
    return none.contains(sub);
}

// These stage, commit or write the person's files: with a filter off, the
// wrong form would be stored or written.
bool writesFiles(const QString& sub) {
    static const QSet<QString> writes{"add",   "am",    "apply",  "checkout", "cherry-pick", "clean", "clone",   "commit", "merge",
                                      "pull",  "rebase", "reset", "restore",  "revert",      "rm",    "stash",   "switch"};
    return writes.contains(sub);
}

}  // namespace

Guard forCommand(const QString& dir, const QStringList& args, bool privateIndex) {
    const qsizetype at = subcommandAt(args);
    if (at == args.size()) return {};
    const QString& sub = args[at];
    const QStringList rest = args.mid(at + 1);
    if (readsNoFiles(sub, rest)) return {};
    if (sub == QLatin1String("worktree")) {
        // Without --force, `remove` runs a git status in that worktree, with
        // the settings given here.
        if (rest.value(0) != QLatin1String("remove") || rest.contains(QLatin1String("--force")) || rest.contains(QLatin1String("-f")))
            return {};
        const QString there = QDir(dir).absoluteFilePath(rest.last());
        if (!QFileInfo(there).isDir()) return {};
        const Look l = look(there);
        Guard g = l.guard;
        for (const QString& own : l.where) g.args.removeOne(own);
        return g;
    }
    if (writesFiles(sub) && !(privateIndex && sub == QLatin1String("add"))) return {};
    // Puts a snapshot's files back: never one in the wrong form.
    return look(dir, sub == QLatin1String("checkout-index")).guard;
}

QString guardEnvironment(const QString& dir, QProcessEnvironment& env) {
    const Look l = look(dir);
    if (!l.guard.refusal.isEmpty()) return l.guard.refusal;
    if (!isSandboxed(dir)) return {};
    QStringList settings;
    for (qsizetype i = l.where.size(); i + 1 < l.guard.args.size(); i += 2) settings << l.guard.args[i + 1];
    // Nor may its status go into a nested repository, whose own config names
    // what git runs there. .gitmodules can say otherwise, but not over these.
    settings << QStringLiteral("diff.ignoreSubmodules=dirty");
    if (const QString modules = l.top + QStringLiteral("/.gitmodules"); !l.top.isEmpty() && QFileInfo::exists(modules)) {
        const ConfigView v = readConfig(l.top, {QStringLiteral("--file"), modules, QStringLiteral("--no-includes")});
        if (!v.error.isEmpty()) return v.error;
        for (const ConfigEntry& e : v.entries) {
            if (e.section != QLatin1String("submodule") || e.name != QLatin1String("ignore")) continue;
            if (e.sub.contains(QLatin1Char('='))) return QStringLiteral("its .gitmodules names a submodule with a \"=\"");
            settings << QStringLiteral("submodule.%1.ignore=dirty").arg(e.sub);
        }
    }
    int n = env.value(QStringLiteral("GIT_CONFIG_COUNT")).toInt();
    for (const QString& setting : std::as_const(settings)) {
        const qsizetype eq = setting.indexOf(QLatin1Char('='));
        env.insert(QStringLiteral("GIT_CONFIG_KEY_%1").arg(n), setting.left(eq));
        env.insert(QStringLiteral("GIT_CONFIG_VALUE_%1").arg(n), setting.mid(eq + 1));
        env.insert(QStringLiteral("GIT_CONFIG_COUNT"), QString::number(++n));
    }
    return {};
}

namespace {

std::optional<QStringList> filteredAmong(const Look& l, const QByteArray& files) {
    if (!l.guard.refusal.isEmpty()) return std::nullopt;
    if (l.guard.filters.isEmpty() || files.isEmpty()) return QStringList();
    const Git g = ask(l.top, l.where + QStringList{"check-attr", "-z", "--stdin", "filter"}, 60000, files);
    const QStringList parts = g.out.split(QChar(0));  // file, "filter", its value
    if (!g.ok || parts.size() % 3 != 1) return std::nullopt;
    QStringList out;
    for (qsizetype i = 0; i + 2 < parts.size(); i += 3)
        if (l.guard.filters.contains(parts[i + 2]) && !out.contains(parts[i])) out << parts[i];
    return out;
}

QByteArray nulList(const QStringList& paths) {
    QByteArray out;
    for (const QString& p : paths) out += p.toUtf8() + '\0';
    return out;
}

}  // namespace

std::optional<QStringList> filteredFiles(const QString& dir, const QStringList& paths) {
    return paths.isEmpty() ? QStringList() : filteredAmong(look(dir), nulList(paths));
}

std::optional<QStringList> filteredFiles(const QString& dir) {
    const Look l = look(dir);
    if (!l.guard.refusal.isEmpty() || l.guard.filters.isEmpty()) return filteredAmong(l, {});
    const Git tracked = ask(l.top, l.where + QStringList{"ls-files", "-z"}, 60000);
    if (!tracked.ok) return std::nullopt;
    return filteredAmong(l, tracked.out.toUtf8());
}

QStringList maybeUnchanged(const QString& dir, const QStringList& modified) {
    if (modified.isEmpty()) return {};
    const Look l = look(dir);
    const QStringList files = filteredAmong(l, nulList(modified)).value_or(QStringList());
    if (files.isEmpty()) return {};
    const bool modes = ask(l.top, l.where + QStringList{"config", "--type=bool", "--get", "core.fileMode"}).out.trimmed() !=
                       QLatin1String("false");
    QStringList out;
    for (qsizetype from = 0; from < files.size(); from += 300) {
        // "<mode> <id> <stage>\t<path>\0", then lines of what git saw of the
        // file when it was staged, "  size: <n>\tflags: <x>" the last.
        const Git g = ask(l.top, l.where + QStringList{"--literal-pathspecs", "ls-files", "-s", "--debug", "-z", "--"} + files.mid(from, 300),
                          60000);
        static const QRegularExpression entry(QStringLiteral("(\\d{6}) ([0-9a-f]+) (\\d)\\t([^\\x{0}]+)\\x{0}(?:  [^\\n]*\\n)*?  size: (\\d+)\\t[^\\n]*\\n"));
        for (auto it = entry.globalMatch(g.out); it.hasNext();) {
            const QRegularExpressionMatch e = it.next();
            struct stat st{};
            const QString path = e.captured(4);
            if (::lstat(QFile::encodeName(l.top + QLatin1Char('/') + path).constData(), &st) != 0 || !S_ISREG(st.st_mode)) continue;
            if (e.captured(3) != QLatin1String("0")) continue;
            // git records no size for a file staged the moment it was written.
            const quint32 size = e.captured(5).toUInt();
            const bool noSize = size == 0 && !e.captured(2).startsWith(QLatin1String("e69de29bb2d1d643")) &&
                                !e.captured(2).startsWith(QLatin1String("473a0f4c3be8a936"));  // the empty file's ids
            if (!noSize && size != quint32(st.st_size)) continue;
            if (modes && (e.captured(1) == QLatin1String("100755")) != bool(st.st_mode & S_IXUSR)) continue;
            out << path;
        }
    }
    return out;
}

QString fileList(const QStringList& files) {
    const QString shown = files.mid(0, 5).join(QStringLiteral(", "));
    return files.size() > 5 ? QStringLiteral("%1 and %2 more").arg(shown).arg(files.size() - 5) : shown;
}

}  // namespace gitguard
