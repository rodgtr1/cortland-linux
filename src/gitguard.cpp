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

void readRealCommits(QProcessEnvironment& env) {
    env.insert(QStringLiteral("GIT_NO_REPLACE_OBJECTS"), QStringLiteral("1"));
    // A path that can't exist, so there's no grafts file. Not /dev/null: git
    // reads that as an empty one, and says on stderr that grafts are deprecated.
    env.insert(QStringLiteral("GIT_GRAFT_FILE"), QStringLiteral("/dev/null/none"));
    // As `git -c` hands it on to the git commands it runs. Not GIT_CONFIG_COUNT,
    // whose settings are numbered: these would replace, or be replaced by, those
    // of others (guardEnvironment, turnsnapshots.cpp, a pane's own). Last, so it
    // wins over any there.
    const QString name = QStringLiteral("GIT_CONFIG_PARAMETERS");
    env.insert(name, (env.value(name) + QStringLiteral(" 'core.commitGraph=false'")).trimmed());
}

QStringList realCommitsEnv() {
    QProcessEnvironment env;
    readRealCommits(env);
    return env.toStringList();
}

Git ask(const QString& directory, const QStringList& args, int timeoutMs, const QByteArray& input) {
    QProcess p;
    p.setWorkingDirectory(directory);
    QProcessEnvironment env = QProcessEnvironment::systemEnvironment();
    env.insert(QStringLiteral("LC_ALL"), QStringLiteral("C"));
    env.insert(QStringLiteral("GIT_TERMINAL_PROMPT"), QStringLiteral("0"));
    env.insert(QStringLiteral("GIT_OPTIONAL_LOCKS"), QStringLiteral("0"));
    readRealCommits(env);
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
    const QByteArray out = p.readAllStandardOutput();
    return {normal && p.exitCode() == 0, QString::fromUtf8(out), QString::fromUtf8(p.readAllStandardError()),
            normal ? p.exitCode() : -1, out};
}

QByteArray treeFiles(const QByteArray& raw, bool old) {
    QByteArray out;
    const QList<QByteArray> parts = raw.split('\0');
    for (qsizetype i = 0; i < parts.size(); ++i) {
        const QByteArray& p = parts[i];
        if (p.startsWith(':')) {  // ":100644 100644 <sha> <sha> M", then the file
            if (++i < parts.size() && p.mid(old ? 1 : 8, 3) == "100") out += parts[i] + '\0';
        } else if (const qsizetype tab = p.indexOf('\t'); p.startsWith("100") && tab > 0) {
            out += p.mid(tab + 1) + '\0';
        }
    }
    return out;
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

namespace {
bool sandboxCouldMake(const QString& gitDir);
bool runningSandboxCanWrite(const QString& path);
}

AgentPlaces::AgentPlaces(const QString& root, const QString& worktree) {
    const QString found = commonDirOf(root);
    common = found.isEmpty() ? QString() : resolved(found);
    ownHooksSafe = !common.isEmpty() && !sandboxCouldMake(common);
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
    if (p == common + QStringLiteral("/config")) return true;
    const QString each = common + QStringLiteral("/worktrees/");
    if (p != common + QStringLiteral("/config.worktree") &&
        !(p.startsWith(each) && p.mid(each.size()).section(QLatin1Char('/'), 1) == QLatin1String("config.worktree")))
        return false;
    // Git makes this one only when it's used, so a sandbox that started
    // without its stand-in (ensureProtectedPlaceholders in sandbox.cpp) can.
    return !runningSandboxCanWrite(p);
}

bool AgentPlaces::isOwnHooks(const QString& p) const {
    return ownHooksSafe && within(p, common + QStringLiteral("/hooks"));
}

std::optional<QString> AgentPlaces::leadsTo(const QString& path, bool hooks) const {
    QStringList todo = path.split(QLatin1Char('/'), Qt::SkipEmptyParts);
    QString at;  // links resolved; empty for /
    int links = 0;
    while (!todo.isEmpty()) {
        const QString part = todo.takeFirst();
        if (part == QLatin1String(".")) continue;
        if (part == QLatin1String("..")) {
            // Out of a folder that could become a link to anywhere.
            if (inside(at) && !dirs.contains(at) && !within(at, common)) return std::nullopt;
            at = at.section(QLatin1Char('/'), 0, -2);
            continue;
        }
        const QString next = at + QLatin1Char('/') + part;
        if (!QFileInfo(next).isSymLink()) {
            at = next;
            continue;
        }
        if ((inside(next) && !(hooks && isOwnHooks(next))) || ++links > 40) return std::nullopt;
        std::error_code error;
        const QString to = QFile::decodeName(
            std::filesystem::read_symlink(QFile::encodeName(next).toStdString(), error).string().c_str());
        if (error || to.isEmpty()) return std::nullopt;
        if (to.startsWith(QLatin1Char('/'))) at.clear();
        todo = to.split(QLatin1Char('/'), Qt::SkipEmptyParts) + todo;
    }
    return at;
}

bool AgentPlaces::holds(const QString& path) const {
    const std::optional<QString> at = leadsTo(path);
    return !at || (inside(*at) && !isProtectedConfig(*at));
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

// A path as git's config has it, with ~ and %(prefix) filled in; empty when git
// can't say.
QString expanded(const ConfigView& v, const QString& path) {
    if (!path.startsWith(QLatin1Char('~')) && !path.startsWith(QLatin1String("%(prefix)/"))) return path;
    const Git g = ask(v.dir, {"-c", "cortland.path=" + path, "config", "-z", "--path", "--get", "cortland.path"}, 10000);
    return g.ok ? g.out.section(QChar(0), 0, 0) : QString();
}

// The file an include names, or empty when git can't say.
QString includedFile(const ConfigView& v, const ConfigEntry& e) {
    if (e.value.startsWith(QLatin1Char('~')) || e.value.startsWith(QLatin1String("%(prefix)/"))) return expanded(v, e.value);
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

// Whether git reads config.worktree there too.
bool readsWorktreeConfig(const ConfigView& v) {
    static const QSet<QString> off{"false", "no", "off", "0"};
    bool on = false;
    for (const ConfigEntry& e : v.entries)
        if (e.section == QLatin1String("extensions") && e.name == QLatin1String("worktreeconfig")) on = !off.contains(e.value.toLower());
    return on;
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
    if (readsWorktreeConfig(v)) {
        const Git g = ask(v.dir, v.gitArgs + QStringList{"rev-parse", "--path-format=absolute", "--git-path", "config.worktree"});
        const QString file = g.out.trimmed();
        if (!g.ok || file.isEmpty()) return agent.common + QStringLiteral("/config.worktree");
        if (!files.contains(file)) files << file;
    }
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

QStringList HookFolder::args() const {
    return safe ? QStringList() : QStringList{QStringLiteral("-c"), QStringLiteral("core.hooksPath=/dev/null")};
}

HookFolder hookFolder(const ConfigView& v, const AgentPlaces& agent, bool every) {
    auto look = [&agent](const QString& path) {
        HookFolder f{QDir::cleanPath(path), false, {}};
        const std::optional<QString> at = agent.leadsTo(path, true);
        auto agents = [&agent](const std::optional<QString>& p) { return !p || (agent.inside(*p) && !agent.isOwnHooks(*p)); };
        if (agents(at)) {
            if (agent.isOwnHooks(f.dir)) f.dir = resolved(f.dir);  // a link: where it leads says more
            return f;
        }
        // A hook's name has no dot: not pre-commit.sample, or a library.
        static const QRegularExpression hook(QStringLiteral("^[a-z0-9-]+$"));
        for (const QFileInfo& e : QDir(*at).entryInfoList(QDir::AllEntries | QDir::System | QDir::NoDotAndDotDot, QDir::Name)) {
            if (!e.isSymLink() || !hook.match(e.fileName()).hasMatch() || !agents(agent.leadsTo(e.filePath(), true))) continue;
            f.link = e.fileName();
            return f;
        }
        f.safe = true;
        return f;
    };
    QStringList values;
    for (const ConfigEntry& e : v.entries)
        if (e.section == QLatin1String("core") && e.name == QLatin1String("hookspath") && e.sub.isEmpty()) values << e.value;
    if (values.isEmpty()) return look(agent.common + QStringLiteral("/hooks"));
    HookFolder f;
    for (qsizetype i = values.size(); i-- > 0;) {  // the last one counts
        const QString path = expanded(v, values[i]);
        if (path.isEmpty()) f = HookFolder{{}, false, {}};
        else if (!path.startsWith(QLatin1Char('/'))) f = HookFolder{QDir::cleanPath(v.dir + QLatin1Char('/') + path), false, {}};
        else f = look(path);
        if (!f.safe || !every) break;
    }
    return f;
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

// Whether a sandbox could have written all of the git directory `gitDir`,
// hooks too: it's in a recorded workspace, and isn't the .git that workspace
// had when it was recorded, which is mounted with its hooks read-only. One
// below the workspace may have been too, but a folder around it can be moved
// away and another put there.
bool sandboxCouldMake(const QString& gitDir) {
    const QMutexLocker lock(&recordMutex);
    const Record r = readRecord();
    return std::any_of(r.entries.cbegin(), r.entries.cend(), [&](const Entry& e) {
        return within(gitDir, e.path) && (e.around || gitDir != e.path + QStringLiteral("/.git"));
    });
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

// What a running sandbox has mounted, by where it is inside.
struct SandboxMounts {
    QSet<QString> writable, fixed;
};

// Read from the arguments of the running bwraps, which is right whatever
// started them, and before and after a restart.
QList<SandboxMounts> runningSandboxes() {
    QList<SandboxMounts> out;
    const QStringList pids = QDir(QStringLiteral("/proc")).entryList({QStringLiteral("[0-9]*")}, QDir::Dirs);
    for (const QString& pid : pids) {
        QFile comm(QStringLiteral("/proc/%1/comm").arg(pid)), cmdline(QStringLiteral("/proc/%1/cmdline").arg(pid));
        if (!comm.open(QIODevice::ReadOnly) || comm.readAll().trimmed() != "bwrap" || !cmdline.open(QIODevice::ReadOnly)) continue;
        const QList<QByteArray> argv = cmdline.readAll().split('\0');
        SandboxMounts m;
        for (qsizetype i = 0; i + 2 < argv.size() && argv[i] != "--"; ++i) {
            if (argv[i] == "--bind") m.writable.insert(QFile::decodeName(argv[i + 2]));
            else if (argv[i] == "--ro-bind") m.fixed.insert(QFile::decodeName(argv[i + 2]));
        }
        out << m;
    }
    return out;
}

// Whether a sandbox that's running now could write the file at `path`, there
// or not: the innermost mount around it is a writable one.
bool runningSandboxCanWrite(const QString& path) {
    const QList<SandboxMounts> running = runningSandboxes();
    return std::any_of(running.cbegin(), running.cend(), [&path](const SandboxMounts& m) {
        for (QString at = path; at.startsWith(QLatin1Char('/')); at = QFileInfo(at).path()) {
            if (m.fixed.contains(at)) return false;
            if (m.writable.contains(at)) return true;
            if (at == QLatin1String("/")) break;
        }
        return false;
    });
}

// Whether a sandbox that's running now could write the repository's own
// config, or have git find another repository there: true for one it made, or
// one in a folder inside its workspace, which it can move away. The
// workspace's own .git is mounted so that it can't (addGitDir in sandbox.cpp).
bool runningSandboxCanSwap(const QString& common, const QString& gitDir) {
    for (const auto& [writable, fixed] : runningSandboxes()) {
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
    Unsafe unsafe;
    ConfigView config;
    HookFolder hooks;
    QString common;
    bool sandboxed = false;
    bool filtersOff() const { return guard.refusal.isEmpty() && !unsafe.filters.isEmpty(); }
    // Has git fail rather than store or write a file that uses one.
    void require() { guard.args = where + hooks.args() + unsafe.args(true); }
    // Which hooks for `events` there are that don't run.
    SkippedHooks skipped(const QStringList& events) const;
};

// `path` as people name it: from the top of the checkout, .git or home.
QString shown(const QString& path, const QString& top, const QString& common) {
    const QString home = QDir::homePath();
    for (const QString& p : {path, resolved(path)}) {
        if (within(p, common) && QFileInfo(common).fileName() == QLatin1String(".git"))
            return QStringLiteral(".git") + p.mid(common.size());
        if (p != top && within(p, top)) return p.mid(top.size() + 1);
    }
    return within(path, home) ? QStringLiteral("~") + path.mid(home.size()) : path;
}

SkippedHooks Look::skipped(const QStringList& events) const {
    SkippedHooks s;
    if (!sandboxed || !guard.refusal.isEmpty()) return s;
    if (!hooks.safe && !hooks.dir.isEmpty() && std::any_of(events.cbegin(), events.cend(), [this](const QString& event) {
            const QFileInfo f(hooks.dir + QLatin1Char('/') + event);
            return f.isFile() && f.isExecutable();
        })) {
        s.folder = shown(hooks.dir, top, common);
        s.link = hooks.link;
    }
    for (const QString& name : unsafe.hooks) {
        bool enabled = true;
        QStringList on;
        for (const ConfigEntry& e : config.entries) {
            if (e.section != QLatin1String("hook") || e.sub != name) continue;
            if (e.name == QLatin1String("enabled")) {
                const QString value = e.value.toLower();
                enabled = value != QLatin1String("false") && value != QLatin1String("no") && value != QLatin1String("off") &&
                          value != QLatin1String("0");
            } else if (e.name == QLatin1String("event")) {
                if (e.value.isEmpty()) on.clear();  // starts the list again
                else on << e.value;
            }
        }
        if (enabled && std::any_of(on.cbegin(), on.cend(), [&](const QString& event) { return events.contains(event); })) s.config << name;
    }
    return s;
}

Look look(const QString& dir, bool required = false) {
    Look l;
    l.top = checkoutAt(dir);
    const Match m = match(dir, l.top);
    if (!m.sandboxed) return l;
    l.sandboxed = true;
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
    l.unsafe.add(v, agent, every);
    if (const QString why = l.unsafe.refusal(); !why.isEmpty()) return refuse(why);
    l.hooks = hookFolder(v, agent, every);
    l.config = v;
    l.common = common;
    l.guard.args = l.where + l.hooks.args() + l.unsafe.args(required);
    l.guard.filters = l.unsafe.filters;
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
// index or a ref or push, for which git runs hooks. Writing the index also
// reads again any file as new as it is. Any other subcommand is taken to
// do either, so that a new one is guarded.
bool readsNoFiles(const QString& sub, const QStringList& args) {
    static const QSet<QString> none{
        "cat-file", "check-attr", "check-ref-format", "cherry", "commit-tree", "config",    "diff-tree", "for-each-ref", "init",    "log",
        "ls-files", "ls-remote",  "ls-tree",          "merge-base", "reflog",    "remote",    "rev-list",     "rev-parse", "show-ref",
        "version"};
    // To read one, not to set or delete it.
    if (sub == QLatin1String("symbolic-ref"))
        return !args.contains(QLatin1String("-d")) && !args.contains(QLatin1String("--delete")) &&
               std::count_if(args.cbegin(), args.cend(), [](const QString& a) { return !a.startsWith(QLatin1Char('-')); }) < 2;
    if (sub == QLatin1String("ls-files")) return !args.contains(QLatin1String("-m")) && !args.contains(QLatin1String("--modified"));
    return none.contains(sub);
}

// Commands that stage, commit or write the person's files.
bool writesFiles(const QString& sub) {
    static const QSet<QString> writes{"add",  "am",    "apply",   "checkout", "cherry-pick", "clean", "commit", "merge",
                                      "pull", "reset", "restore", "revert",   "rm",          "stash", "switch"};
    return writes.contains(sub);
}

// MARK: What a command would store or write

constexpr int kLookMs = 5 * 60 * 1000;

// Files a command would convert, one NUL after each, and whose .gitattributes
// say how: a commit or tree, or one of these two.
const QString kWorkTree, kIndex = QStringLiteral(":index");
struct Converted {
    QByteArray files;
    QStringList sources{kWorkTree};
    QString error;  // why it can't be told
};

// Asks git in `dir`, with the filters off.
Git askOff(const Look& l, const QString& dir, const QStringList& args, const QByteArray& input = {}) {
    return ask(dir, l.guard.args + args, kLookMs, input);
}

// The files of `files` that use a filter that's off, by any of `sources`.
std::optional<QStringList> filteredAmong(const Look& l, const QByteArray& files, const QStringList& sources = {kWorkTree}) {
    if (!l.guard.refusal.isEmpty()) return std::nullopt;
    if (l.guard.filters.isEmpty() || files.isEmpty()) return QStringList();
    QStringList out;
    QSet<QString> seen;
    for (const QString& source : sources) {
        QStringList args{"check-attr", "-z", "--stdin"};
        if (source == kIndex) args << "--cached";
        else if (!source.isEmpty()) args << "--source=" + source;
        const Git g = ask(l.top, l.where + (args << "filter"), kLookMs, files);
        const QStringList parts = g.out.split(QChar(0));  // file, "filter", its value
        if (!g.ok || parts.size() % 3 != 1) return std::nullopt;
        for (qsizetype i = 0; i + 2 < parts.size(); i += 3) {
            if (!l.guard.filters.contains(parts[i + 2]) || seen.contains(parts[i])) continue;
            seen.insert(parts[i]);
            out << parts[i];
        }
    }
    return out;
}

QString cantTell(const Git& g, const QString& what) {
    const QString why = g.err.trimmed();
    return QStringLiteral("couldn't tell which git filters its files use, so nothing was changed: ") +
           (why.isEmpty() ? QStringLiteral("git %1 failed").arg(what) : why);
}

// Settings that keep a status out of nested repositories, whose own config
// names what git runs there. .gitmodules can say otherwise, but not over these.
// Returns why there are none, or empty.
QString addStatusSettings(const Look& l, QStringList& settings) {
    settings << QStringLiteral("diff.ignoreSubmodules=dirty");
    const QString modules = l.top + QStringLiteral("/.gitmodules");
    if (l.top.isEmpty() || !QFileInfo::exists(modules)) return {};
    const ConfigView v = readConfig(l.top, {QStringLiteral("--file"), modules, QStringLiteral("--no-includes")});
    if (!v.error.isEmpty()) return v.error;
    for (const ConfigEntry& e : v.entries) {
        if (e.section != QLatin1String("submodule") || e.name != QLatin1String("ignore")) continue;
        if (e.sub.contains(QLatin1Char('='))) return QStringLiteral("its .gitmodules names a submodule with a \"=\"");
        settings << QStringLiteral("submodule.%1.ignore=dirty").arg(e.sub);
    }
    return {};
}

// The paths `git add <rest>` names; none: the whole checkout, wherever it's run.
QStringList addedPaths(const QStringList& rest) {
    const qsizetype dashes = rest.indexOf(QLatin1String("--"));
    if (dashes >= 0) return rest.mid(dashes + 1);
    QStringList paths;
    for (const QString& a : rest)
        if (!a.startsWith(QLatin1Char('-'))) paths << a;
    return paths;
}

// Has `git add <rest>` leave out nested repositories that are staged as a
// commit, as it runs a git status in each, and `after` stage the commit each is
// at. A new one is only read.
void keepOutOfNested(const Look& l, const QString& dir, const QStringList& rest, Guard& g) {
    const QStringList paths = addedPaths(rest);
    const QString at = paths.isEmpty() ? l.top : dir;
    const Git staged = askOff(l, at, QStringList{"ls-files", "-s", "-z", "--full-name", "--"} + paths);
    if (!staged.ok) {
        g = Guard{{}, cantTell(staged, QStringLiteral("ls-files")), {}};
        return;
    }
    QStringList leftOut, commits, gone;
    bool others = false;
    for (const QString& entry : staged.out.split(QChar(0), Qt::SkipEmptyParts)) {  // "<mode> <id> <stage>\t<path>"
        if (!entry.startsWith(QLatin1String("160000 "))) {
            others = true;
            continue;
        }
        const QString path = entry.section(QLatin1Char('\t'), 1), nested = l.top + QLatin1Char('/') + path;
        if (path.contains(QChar(QChar::ReplacementCharacter))) {
            g = Guard{{}, QStringLiteral("a nested repository's name isn't UTF-8, so Cortland can't stage it. Run it in a terminal."), {}};
            return;
        }
        leftOut << QStringLiteral(":(exclude,top,literal)") + path;
        const QFileInfo there(nested);
        if (!there.isDir() || there.isSymLink()) {
            gone << path;
            continue;
        }
        // An empty first line: it's a repository of its own, not a plain
        // folder of this one. Without a commit it stays as it was.
        const Git head = ask(nested, {"rev-parse", "--show-cdup", "HEAD"});
        if (head.ok && head.out.startsWith(QLatin1Char('\n')) && head.out.trimmed() != entry.section(QLatin1Char(' '), 1, 1))
            commits << QStringLiteral("--cacheinfo") << QStringLiteral("160000,") + head.out.trimmed() + QLatin1Char(',') + path;
    }
    if (leftOut.isEmpty()) return;
    if (!commits.isEmpty() || !gone.isEmpty()) g.after = QStringList{QStringLiteral("update-index")} + commits;
    if (!gone.isEmpty()) g.after += QStringList{QStringLiteral("--force-remove"), QStringLiteral("--")} + gone;
    if (!paths.isEmpty() && !others &&
        askOff(l, at, QStringList{"ls-files", "-o", "-z", "--exclude-standard", "--"} + paths).out.isEmpty()) {
        // Nothing else to stage: git would say that no path matches.
        g.instead = g.after.isEmpty() ? QStringList{QStringLiteral("update-index"), QStringLiteral("-q")} : g.after;
        g.after.clear();
        return;
    }
    const qsizetype dashes = rest.indexOf(QLatin1String("--"));
    g.instead = QStringList{QStringLiteral("add")} + (dashes < 0 ? rest : rest.mid(0, dashes));
    for (const QString& p : paths) g.instead.removeAll(p);
    g.instead << QStringLiteral("--") << (paths.isEmpty() ? QStringList{QStringLiteral(":/")} : paths) << leftOut;
}

// What `git add <rest>` would read through a filter: files that changed or are
// new. One that has gone, or a link, isn't.
Converted stagedBy(const Look& l, const QString& dir, const QStringList& rest) {
    Converted c;
    const QStringList paths = addedPaths(rest);
    const Git g = askOff(l, paths.isEmpty() ? l.top : dir,
                         QStringList{"ls-files", "-z", "--full-name", "-m", "-o", "--exclude-standard", "--"} + paths);
    if (!g.ok) c.error = cantTell(g, QStringLiteral("ls-files"));
    const QByteArray top = QFile::encodeName(l.top) + '/';
    for (const QByteArray& file : g.raw.split('\0')) {
        struct stat st{};
        if (!file.isEmpty() && ::lstat((top + file).constData(), &st) == 0 && S_ISREG(st.st_mode)) c.files += file + '\0';
    }
    return c;
}

// What `git checkout [<commit>] -- <paths>` would write: files that aren't as
// they are in the index, or in the commit.
Converted restoredBy(const Look& l, const QString& dir, const QStringList& rest) {
    Converted c;
    const qsizetype dashes = rest.indexOf(QLatin1String("--"));
    QString from;
    for (const QString& a : rest.mid(0, dashes))
        if (!a.startsWith(QLatin1Char('-'))) from = a;
    const QStringList paths = rest.mid(dashes);
    const Git g = from.isEmpty() ? askOff(l, dir, QStringList{"diff-files", "--raw", "-z", "--no-renames", "--ignore-submodules=dirty"} + paths)
                                 : askOff(l, dir, QStringList{"diff-index", "--raw", "-z", "--no-renames", "--ignore-submodules=dirty", from} + paths);
    if (!g.ok) c.error = cantTell(g, QStringLiteral("diff"));
    c.files = treeFiles(g.raw, true);
    c.sources << kIndex;
    return c;
}

QString commitOf(const Look& l, const QString& name) {
    return askOff(l, l.top, {"rev-parse", "--verify", "--quiet", name + "^{commit}"}).out.trimmed();
}

// What an automatic stash, when `setting` asks for one, would store and put back.
void addAutostash(const Look& l, const QString& setting, Converted& c) {
    if (askOff(l, l.top, {"config", "--type=bool", "--get", setting}).out.trimmed() != QLatin1String("true")) return;
    const Git g = askOff(l, l.top, {"diff-index", "--raw", "-z", "--no-renames", "--ignore-submodules=dirty", "HEAD", "--"});
    if (!g.ok) c.error = cantTell(g, QStringLiteral("diff-index"));
    c.files += treeFiles(g.raw) + treeFiles(g.raw, true);
}

// What merging the commit `theirs` would write: what differs between HEAD and
// the merge's outcome, conflicts and all, by the attributes that has.
void addMerged(const Look& l, const QString& theirs, Converted& c) {
    const QString head = commitOf(l, QStringLiteral("HEAD"));
    if (!c.sources.contains(kIndex)) c.sources << kIndex;
    if (head.isEmpty()) {  // no commit yet: all of theirs
        const Git g = askOff(l, l.top, {"ls-tree", "-r", "-z", "--full-tree", theirs});
        if (!g.ok) c.error = cantTell(g, QStringLiteral("ls-tree"));
        c.files += treeFiles(g.raw);
        c.sources << theirs;
        return;
    }
    // It touches no ref, index or file, and exits 1 for a conflict.
    const Git merged = askOff(l, l.top, {"merge-tree", "--write-tree", "-z", "--no-messages", head, theirs});
    const QString tree = merged.out.section(QChar(0), 0, 0);
    if ((merged.code != 0 && merged.code != 1) || tree.isEmpty()) {
        c.error = cantTell(merged, QStringLiteral("merge-tree"));
        return;
    }
    const Git g = askOff(l, l.top, {"diff-tree", "-r", "--raw", "-z", "--no-renames", head, tree});
    if (!g.ok) c.error = cantTell(g, QStringLiteral("diff-tree"));
    c.files += treeFiles(g.raw);
    c.sources << tree;
}

// What rebasing HEAD's commits since `upstream` onto `onto` would write: it
// goes to `onto`, then writes each commit in turn, so one undone later counts.
void addRebased(const Look& l, const QString& onto, const QString& upstream, Converted& c) {
    const QString range = upstream + QStringLiteral("..HEAD");
    const Git there = askOff(l, l.top, {"diff-tree", "-r", "--raw", "-z", "--no-renames", "HEAD", onto});
    const Git commits = askOff(l, l.top, {"rev-list", range, "--"});
    const Git changes = commits.raw.isEmpty()
                            ? commits
                            : askOff(l, l.top, {"diff-tree", "--stdin", "--root", "-m", "-r", "--raw", "-z", "--no-renames", "--no-commit-id"},
                                     commits.raw);
    const Git attributes = askOff(l, l.top, {"rev-list", "--full-history", range, "--", ":(top,glob)**/.gitattributes"});
    for (const Git* g : {&there, &commits, &changes, &attributes})
        if (!g->ok) c.error = cantTell(*g, QStringLiteral("diff-tree"));
    c.files += treeFiles(there.raw) + treeFiles(changes.raw);
    c.sources << kIndex << onto << QStringLiteral("HEAD") << attributes.out.split(QLatin1Char('\n'), Qt::SkipEmptyParts);
}

// `l.guard`, refused when a file of `c` uses a filter that's off.
Guard unlessFiltered(const Look& l, const Converted& c) {
    if (!c.error.isEmpty()) return {{}, c.error, {}};
    const auto files = filteredAmong(l, c.files, c.sources);
    if (!files) return {{}, cantTell({}, QStringLiteral("check-attr")), {}};
    if (!files->isEmpty()) return {{}, filesRefusal(*files), {}};
    return l.guard;
}

// The guard for `git merge <rest>` into a checkout no sandbox has been in, by
// whether one has been in the worktree of a branch it merges, there still or
// not: the hooks it would run after are then what the agent wrote. For an
// --abort, the branches of the merge that's going on. Only hooks are judged.
Guard forMergeOf(const QString& top, const QStringList& rest, bool ending) {
    if (top.isEmpty()) return {};
    QStringList branches;
    if (ending) {
        branches = ask(top, {"for-each-ref", "--points-at=MERGE_HEAD", "--format=%(refname)", "refs/heads"})
                       .out.split(QLatin1Char('\n'), Qt::SkipEmptyParts);
    } else {
        for (const QString& a : rest)
            if (!a.startsWith(QLatin1Char('-'))) branches << a;
    }
    for (QString& b : branches)
        if (b.startsWith(QLatin1String("refs/heads/"))) b.remove(0, 11);
    if (branches.isEmpty()) return {};
    QStringList places;
    QString path;
    for (const QString& line : ask(top, {"worktree", "list", "--porcelain"}).out.split(QLatin1Char('\n'))) {
        if (line.startsWith(QLatin1String("worktree "))) path = line.mid(9);
        else if (line.startsWith(QLatin1String("branch refs/heads/")) && branches.contains(line.mid(18))) places << path;
    }
    const QString common = resolved(commonDirOf(top));
    const QString main = QFileInfo(common).fileName() == QLatin1String(".git") ? QFileInfo(common).path() : top;
    for (QString b : std::as_const(branches)) places << worktreesFolder(main) + QLatin1Char('/') + b.replace(QLatin1Char('/'), QLatin1Char('-'));
    for (const QString& place : std::as_const(places)) {
        const Match m = match(place, QFileInfo::exists(place) ? checkoutAt(place) : QString());
        if (!m.sandboxed) continue;
        AgentPlaces agent(top, place);
        agent.dirs += m.roots;
        const ConfigView v = readConfig(top);
        HookFolder hooks = hookFolder(v, agent);
        if (!v.error.isEmpty() || agent.common.isEmpty()) hooks.safe = false;
        Unsafe unsafe;
        unsafe.add(v, agent);
        unsafe.filters.clear();
        Guard g;
        g.refusal = unsafe.refusal();
        g.args = hooks.args() + unsafe.args(false);
        return g;
    }
    return {};
}

// The guard for a command that stages, commits or writes the person's files.
Guard forWrite(const QString& dir, const QString& sub, const QStringList& rest) {
    Look l = look(dir);
    if (!l.sandboxed && sub == QLatin1String("merge"))
        return forMergeOf(l.top, rest, rest.contains(QLatin1String("--abort")) || rest.contains(QLatin1String("--continue")));
    if (!l.sandboxed || !l.guard.refusal.isEmpty() || l.top.isEmpty()) return l.guard;
    if (sub == QLatin1String("add")) {
        Guard g = l.filtersOff() ? unlessFiltered(l, stagedBy(l, dir, rest)) : l.guard;
        if (g.refusal.isEmpty()) keepOutOfNested(l, dir, rest, g);
        return g;
    }
    if (sub == QLatin1String("commit")) {
        // With nothing staged, it prints a status.
        QStringList settings;
        if (const QString why = addStatusSettings(l, settings); !why.isEmpty()) return {{}, why, {}};
        for (const QString& s : std::as_const(settings)) l.guard.args << QStringLiteral("-c") << s;
    }
    if (!l.filtersOff()) return l.guard;
    auto has = [&rest](std::initializer_list<const char*> any) {
        return std::any_of(any.begin(), any.end(), [&](const char* a) { return rest.contains(QLatin1String(a)); });
    };
    if (sub == QLatin1String("merge") && !has({"--abort", "--quit", "--continue"})) {
        Converted c;
        for (qsizetype i = 0; i < rest.size(); ++i) {
            if (rest[i] == QLatin1String("-m") || rest[i] == QLatin1String("-s") || rest[i] == QLatin1String("-X")) ++i;
            else if (!rest[i].startsWith(QLatin1Char('-')))
                if (const QString theirs = commitOf(l, rest[i]); !theirs.isEmpty()) addMerged(l, theirs, c);
        }
        addAutostash(l, QStringLiteral("merge.autoStash"), c);
        return unlessFiltered(l, c);
    }
    if (sub == QLatin1String("pull")) {
        if (!rest.isEmpty() && rest != QStringList{QStringLiteral("--no-rebase")})
            return {{}, QStringLiteral("Cortland can't tell what this pull would write. Run it in a terminal."), {}};
        // As pull does, before it fetches.
        const QString upstream = askOff(l, l.top, {"rev-parse", "--symbolic-full-name", "@{upstream}"}).out.trimmed();
        if (!upstream.isEmpty()) l.guard.forkPoint = askOff(l, l.top, {"merge-base", "--fork-point", upstream, "HEAD"}).out.trimmed();
        l.guard.fetchFirst = true;
        return l.guard;
    }
    // These convert no file: they delete, or change the index or a commit from
    // what git has stored. Aborting a merge puts back what was there.
    const bool plainCommit = sub == QLatin1String("commit") && !has({"-a", "-am", "--all", "-i", "--include", "-o", "--only", "--"});
    if (sub == QLatin1String("merge") || sub == QLatin1String("clean") || sub == QLatin1String("rm") || plainCommit ||
        (sub == QLatin1String("reset") && !has({"--hard", "--merge", "--keep"})))
        return l.guard;
    if (sub == QLatin1String("checkout") && rest.contains(QLatin1String("--"))) return unlessFiltered(l, restoredBy(l, dir, rest));
    // Another command, or form of one: git fails rather than store or write a
    // file that uses a filter. Not for those above: git also reads files they
    // have nothing to do with (one as new as the index), and would fail on them.
    l.require();
    return l.guard;
}

}  // namespace

Guard forCommand(const QString& dir, const QStringList& args, bool privateIndex) {
    const qsizetype at = subcommandAt(args);
    if (at == args.size()) return {};
    const QString& sub = args[at];
    const QStringList rest = args.mid(at + 1);
    if (readsNoFiles(sub, rest)) return {};
    if (sub == QLatin1String("worktree")) {
        if (rest.value(0) == QLatin1String("add")) {
            // It runs post-checkout. What it writes is the caller's to look at
            // (worktree::safeCheckoutArgs).
            Look l = look(dir);
            if (!l.sandboxed || l.top.isEmpty()) return {};
            if (!l.guard.refusal.isEmpty()) l.hooks.safe = false;
            l.unsafe.filters.clear();
            Guard g;
            g.args = l.hooks.args() + (l.unsafe.refusal().isEmpty() ? l.unsafe.args(false) : QStringList());
            return g;
        }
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
    // Each carries its own settings (worktree::safeCheckoutArgs), or makes a
    // checkout elsewhere.
    if (sub == QLatin1String("rebase") || sub == QLatin1String("clone")) return {};
    if (writesFiles(sub) && !(privateIndex && sub == QLatin1String("add"))) return forWrite(dir, sub, rest);
    // Puts a snapshot's files back: never one in the wrong form.
    Look l = look(dir, sub == QLatin1String("checkout-index"));
    // What a commit or a push runs, git's own housekeeping aside.
    static const QStringList events{"pre-commit",        "prepare-commit-msg",    "commit-msg", "post-commit",
                                    "post-index-change", "reference-transaction", "pre-push"};
    if (sub == QLatin1String("status")) l.guard.skipped = l.skipped(events);
    return l.guard;
}

SkippedHooks skippedHooks(const QString& dir, const QStringList& events) { return look(dir).skipped(events); }

QString SkippedHooks::said() const {
    QStringList out;
    if (!folder.isEmpty())
        out << (link.isEmpty() ? QStringLiteral("The hooks in %1 were skipped.").arg(folder)
                               : QStringLiteral("The hooks in %1 were skipped, as %1/%2 is a link an agent can change.").arg(folder, link));
    if (!config.isEmpty())
        out << (config.size() == 1 ? QStringLiteral("The hook \"%1\" in git's config was skipped.").arg(config.first())
                                   : QStringLiteral("These hooks in git's config were skipped: %1.").arg(fileList(config)));
    return out.join(QLatin1Char(' '));
}

QJsonObject SkippedHooks::toJson() const {
    if (isEmpty()) return {};
    return {{QStringLiteral("folder"), folder}, {QStringLiteral("link"), link}, {QStringLiteral("config"), QJsonArray::fromStringList(config)}};
}

SkippedHooks SkippedHooks::fromJson(const QJsonObject& o) {
    SkippedHooks s{o.value(QLatin1String("folder")).toString(), o.value(QLatin1String("link")).toString(), {}};
    for (const QJsonValue& v : o.value(QLatin1String("config")).toArray()) s.config << v.toString();
    return s;
}

Guard afterFetch(const QString& dir, const QStringList& args, const Guard& before) {
    Look l = look(dir);
    if (!l.filtersOff()) return l.guard;
    auto setting = [&l](const QString& key) { return askOff(l, l.top, {"config", "--get", key}); };
    // What a boolean setting says: "true", "false", or its own word.
    auto word = [](const QString& value) {
        const QString v = value.toLower();
        if (QStringList{"true", "yes", "on", "1"}.contains(v)) return QStringLiteral("true");
        if (QStringList{"false", "no", "off", "0", ""}.contains(v)) return QStringLiteral("false");
        return v;
    };
    // The commits to combine with, as pull reads them.
    const QString path = askOff(l, l.top, {"rev-parse", "--path-format=absolute", "--git-path", "FETCH_HEAD"}).out.trimmed();
    QFile f(path);
    if (!f.open(QIODevice::ReadOnly)) return {{}, QStringLiteral("couldn't read what was fetched, so nothing was changed"), {}};
    QStringList heads;
    for (const QByteArray& line : f.readAll().split('\n'))
        if (!line.isEmpty() && !line.contains("\tnot-for-merge\t")) heads << QString::fromLatin1(line.left(line.indexOf('\t')));

    // How, by its rules (builtin/pull.c).
    const bool noRebase = args.contains(QLatin1String("--no-rebase"));
    QString ff, rebase = QStringLiteral("false");
    if (const Git g = setting(QStringLiteral("pull.ff")); g.ok) {
        const QString v = word(g.out.trimmed());
        ff = v == QLatin1String("only") ? QStringLiteral("--ff-only") : v == QLatin1String("true") ? QStringLiteral("--ff") : QStringLiteral("--no-ff");
        if (noRebase && ff == QLatin1String("--ff-only")) ff = QStringLiteral("--ff");
    }
    bool said = noRebase;
    if (!noRebase) {
        const QString branch = askOff(l, l.top, {"symbolic-ref", "--quiet", "HEAD"}).out.trimmed().mid(11);
        Git g = branch.isEmpty() ? Git{} : setting("branch." + branch + ".rebase");
        if (!g.ok) g = setting(QStringLiteral("pull.rebase"));
        said = g.ok;
        if (g.ok) rebase = word(g.out.trimmed());
    }
    const QString head = commitOf(l, QStringLiteral("HEAD"));
    auto holds = [&l](const QString& newer, const QString& older) {
        return askOff(l, l.top, {"merge-base", "--is-ancestor", older, newer}).ok;
    };
    const bool forward = head.isEmpty() || (heads.size() == 1 && holds(heads.first(), head));
    const bool current = !head.isEmpty() && std::all_of(heads.cbegin(), heads.cend(), [&](const QString& h) { return holds(head, h); });
    if (ff == QLatin1String("--ff-only")) rebase = QStringLiteral("false");
    const bool rebases = rebase != QLatin1String("false");
    static const QHash<QString, QString> kinds{{"true", ""}, {"merges", "--rebase-merges"}, {"m", "--rebase-merges"},
                                               {"interactive", "--interactive"}, {"i", "--interactive"}};
    if (heads.isEmpty() || (ff.isEmpty() && !said && !forward && !current) || (rebases && (heads.size() > 1 || !kinds.contains(rebase)))) {
        // Pull stops here itself, and says why.
        return l.guard;
    }

    Converted c;
    Guard g;
    if (rebases && !forward) {
        const QString onto = heads.first();
        // Only the person's own commits, when the upstream was rewritten.
        const QString upstream = before.forkPoint.isEmpty() || holds(onto, before.forkPoint) ? onto : before.forkPoint;
        addRebased(l, onto, upstream, c);
        addAutostash(l, QStringLiteral("rebase.autoStash"), c);
        g = unlessFiltered(l, c);
        g.instead = QStringList{QStringLiteral("rebase")};
        if (const QString kind = kinds.value(rebase); !kind.isEmpty()) g.instead << kind;
        g.instead << QStringLiteral("--onto") << onto << upstream;
    } else {
        for (const QString& theirs : std::as_const(heads)) addMerged(l, theirs, c);
        if (!head.isEmpty()) addAutostash(l, QStringLiteral("merge.autoStash"), c);
        g = unlessFiltered(l, c);
        g.instead = QStringList{QStringLiteral("merge")};
        if (rebases) ff = QStringLiteral("--ff-only");
        if (!ff.isEmpty()) g.instead << ff;
        g.instead << QStringLiteral("FETCH_HEAD");
    }
    // The risk check knows by it that these commits came from a pull.
    g.reflogAction = args.mid(subcommandAt(args)).join(QLatin1Char(' '));
    return g;
}

QString guardEnvironment(const QString& dir, QProcessEnvironment& env) {
    const Look l = look(dir);
    if (!l.guard.refusal.isEmpty()) return l.guard.refusal;
    if (!isSandboxed(dir)) return {};
    QStringList settings;
    for (qsizetype i = l.where.size(); i + 1 < l.guard.args.size(); i += 2) settings << l.guard.args[i + 1];
    if (const QString why = addStatusSettings(l, settings); !why.isEmpty()) return why;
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

QByteArray nulList(const QStringList& paths) {
    QByteArray out;
    for (const QString& p : paths) out += p.toUtf8() + '\0';
    return out;
}

}  // namespace

std::optional<QStringList> filteredFiles(const QString& dir, const QStringList& paths, const QString& commit) {
    if (paths.isEmpty()) return QStringList();
    return filteredAmong(look(dir), nulList(paths), commit.isEmpty() ? QStringList{kWorkTree} : QStringList{kWorkTree, commit});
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

QString filesRefusal(const QStringList& files) {
    const QString more = files.size() > 5 ? QStringLiteral(", and %1 more").arg(files.size() - 5) : QString();
    return QStringLiteral("A sandboxed agent works in this checkout, so git's filters are off here, and these files use one: %1%2. "
                          "Run it in a terminal.")
        .arg(files.mid(0, 5).join(QStringLiteral(", ")), more);
}

}  // namespace gitguard
