#include "agentinstaller.h"

#include "agenthooks.h"
#include "grokgate.h"
#include "portableruntime.h"

#include <QCoreApplication>
#include <QCryptographicHash>
#include <QDir>
#include <QDirIterator>
#include <QFile>
#include <QFileInfo>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QRegularExpression>
#include <QSaveFile>
#include <QSet>
#include <QStandardPaths>

namespace {

const QStringList kHelpers = {"cortland-agent-status", "cortland-telemetry", "cortland-ctl"};

// The block of ~/.gemini/config/hooks.json that Cortland owns. Antigravity's
// file holds named hook sets side by side, so Cortland rewrites only its own.
const QString kAgyHookSet = QStringLiteral("cortland");

// Grok reads every file in ~/.grok/hooks; this one is Cortland's own.
const QString kGrokHooks = QStringLiteral("/.grok/hooks/cortland.json");

// Marker file written inside opt-in skill directories that Cortland created,
// so Cortland never overwrites or removes a user's own skill directory.
const QString kManagedMarker = QStringLiteral(".cortland-installed");
const QByteArray kManagedMarkerContent =
    "Installed by Cortland. Remove this file to keep Cortland from updating or removing this skill.\n";

struct AgentInfo {
    const char* id;
    const char* name;
};
const AgentInfo kAgents[] = {
    {"claude", "Claude Code"},
    {"codex", "Codex"},
    {"pi", "Pi"},
    {"agy", "Antigravity (Gemini)"},
    {"grok", "Grok"},
};

QByteArray fileHash(const QString& path) {
    QFile f(path);
    if (!f.open(QIODevice::ReadOnly)) return {};
    QCryptographicHash h(QCryptographicHash::Sha256);
    h.addData(&f);
    return h.result();
}

} // namespace

AgentInstaller::AgentInstaller(const QString& home, const QString& helperSource, QObject* parent)
    : QObject(parent), m_home(home.isEmpty() ? QDir::homePath() : home), m_helperSource(helperSource) {}

QStringList AgentInstaller::agentIds() { return {"claude", "codex", "pi", "agy", "grok"}; }

QString AgentInstaller::binDirectory() const { return m_home + "/.local/bin"; }

QString AgentInstaller::helper(const QString& name) const { return binDirectory() + "/" + name; }

QString AgentInstaller::readText(const QString& path) const {
    QFile f(path);
    return f.open(QIODevice::ReadOnly) ? QString::fromUtf8(f.readAll()) : QString();
}

bool AgentInstaller::detected(const QString& agent) const {
    if (agent == "claude") return QFileInfo(m_home + "/.claude").isDir();
    if (agent == "codex") return QFileInfo(m_home + "/.codex").isDir();
    if (agent == "pi") return QFileInfo(m_home + "/.pi").isDir();
    // ~/.gemini alone could be the retired Gemini CLI, which agy doesn't read.
    if (agent == "agy") return QFileInfo(m_home + "/.gemini/antigravity-cli").isDir();
    if (agent == "grok") return QFileInfo(m_home + "/.grok").isDir();
    return false;
}

bool AgentInstaller::installed(const QString& agent) const {
    if (agent == "claude") return readText(m_home + "/.claude/settings.json").contains("cortland-agent-status");
    if (agent == "codex") return readText(m_home + "/.codex/config.toml").contains("cortland-agent-status");
    if (agent == "pi") return QFileInfo::exists(m_home + "/.pi/agent/extensions/cortland-status.ts");
    if (agent == "agy") {
        const QJsonObject hooks = QJsonDocument::fromJson(readText(m_home + "/.gemini/config/hooks.json").toUtf8()).object();
        return QJsonDocument(hooks.value(kAgyHookSet).toObject()).toJson().contains("cortland-agent-status");
    }
    if (agent == "grok") return readText(m_home + kGrokHooks).contains("cortland-agent-status");
    return false;
}

QStringList AgentInstaller::missingSkills(const QString& agent) const {
    QStringList out;
    for (const QString& name : {QStringLiteral("cortland-panes"), QStringLiteral("cortland-queue")})
        if (!QFileInfo::exists(skillRoot(agent) + "/" + name + "/SKILL.md")) out << name;
    return out;
}

QString AgentInstaller::command(const QString& agent) {
    return agentIds().contains(agent) ? agent : QString();
}

QString AgentInstaller::executable(const QString& agent) const {
    const QString cmd = command(agent);
    // A PATH lookup only (an executable file of that name): nothing is run,
    // so nothing here can tell whether the agent is signed in.
    return cmd.isEmpty() ? QString() : QStandardPaths::findExecutable(cmd);
}

QString AgentInstaller::configDirectory(const QString& agent) {
    if (agent == "claude") return "~/.claude";
    if (agent == "codex") return "~/.codex";
    if (agent == "pi") return "~/.pi";
    if (agent == "agy") return "~/.gemini/antigravity-cli";
    if (agent == "grok") return "~/.grok";
    return {};
}

QString AgentInstaller::status(const QString& agent) const {
    const bool cli = onPath(agent), config = detected(agent), hooks = installed(agent);
    if (!cli) return config || hooks ? "stale" : "missing";
    if (hooks) return "connected";
    return config ? "ready" : "neverLaunched";
}

QString AgentInstaller::guidance(const QString& agent) const {
    QString name = agent;
    for (const AgentInfo& a : kAgents)
        if (agent == QLatin1String(a.id)) name = QString::fromLatin1(a.name);
    const QString cmd = command(agent), dir = configDirectory(agent);
    const QString s = status(agent);
    if (s == "missing")
        return tr("%1 isn't installed: there's no %2 command on PATH and no %3. Install it, run %2 once, then check again.")
            .arg(name, cmd, dir);
    if (s == "neverLaunched")
        return tr("%1 is installed (%2) but hasn't run here yet, so %3 doesn't exist. Run %4 once in a terminal "
                  "(signing in can wait), then check again.")
            .arg(name, executable(agent), dir, cmd);
    if (s == "ready")
        return tr("Found %1 and its settings in %2. Installing adds Cortland's hooks there.").arg(cmd, dir);
    if (s == "connected")
        return tr("Cortland's hooks are installed. Sessions started from now on report to Cortland.");
    if (s == "stale" && installed(agent))
        return tr("Cortland's hooks are installed, but there's no %1 command on PATH. If you uninstalled %2, %3 is "
                  "left over and the hooks do nothing. If it's installed somewhere else, add that folder to PATH "
                  "so new panes can start it.")
            .arg(cmd, name, dir);
    if (s == "stale")
        return tr("%1 exists, but there's no %2 command on PATH: it may be left over from an uninstall. If %3 is "
                  "installed somewhere else, you can still install the hooks; add its folder to PATH so new panes "
                  "can start it.")
            .arg(dir, cmd, name);
    return {};
}

QVariantList AgentInstaller::agents() const {
    QVariantList out;
    for (const AgentInfo& a : kAgents) {
        const QString exe = executable(a.id);
        out << QVariantMap{{"id", a.id},
                           {"name", a.name},
                           {"command", command(a.id)},
                           {"detected", detected(a.id)},
                           {"installed", installed(a.id)},
                           {"skills", skillsInstalled(a.id)},
                           {"onPath", !exe.isEmpty()},
                           {"executable", exe},
                           {"configDir", configDirectory(a.id)},
                           {"status", status(a.id)},
                           {"removable", removable(a.id)},
                           {"guidance", guidance(a.id)}};
    }
    return out;
}

bool AgentInstaller::isUserMarkedSkill(const QString& agent, const QString& name) const {
    const QString dir = skillRoot(agent) + "/" + name;
    const QFileInfo info(dir);
    if (info.isSymLink()) return true;
    return info.exists() && !QFileInfo::exists(dir + "/" + kManagedMarker);
}

QStringList AgentInstaller::userMarkedSkillAgents(const QString& name) const {
    QStringList out;
    for (const AgentInfo& a : kAgents)
        if (isUserMarkedSkill(a.id, name)) out << QString::fromLatin1(a.name);
    return out;
}

QStringList AgentInstaller::userDelegateAgents() const {
    return userMarkedSkillAgents(QStringLiteral("delegate"));
}

QStringList AgentInstaller::userSecondOpinionAgents() const {
    return userMarkedSkillAgents(QStringLiteral("second-opinion"));
}

void AgentInstaller::setDelegateSkillEnabled(bool enabled) {
    m_delegateSkillEnabled = enabled;
    for (const QString& agent : agentIds()) syncDelegateSkill(agent);
    emit changed();
}

void AgentInstaller::setSecondOpinionSkillEnabled(bool enabled) {
    m_secondOpinionSkillEnabled = enabled;
    for (const QString& agent : agentIds()) syncSecondOpinionSkill(agent);
    emit changed();
}

QString AgentInstaller::shellQuotedIfNeeded(const QString& path) {
    return agenthooks::shellQuotedIfNeeded(path);
}

bool AgentInstaller::writeIfChanged(const QString& path, const QByteArray& content) {
    QFile existing(path);
    if (existing.open(QIODevice::ReadOnly) && existing.readAll() == content) return true;
    // Through a symlink to its target, so a dotfiles repo keeps its link.
    const QFileInfo info(path);
    const QString target = info.isSymLink() ? info.canonicalFilePath() : path;
    QDir().mkpath(QFileInfo(target).absolutePath());
    QSaveFile f(target);
    if (!f.open(QIODevice::WriteOnly)) {
        m_lastError = tr("Can't write %1").arg(path);
        return false;
    }
    f.write(content);
    if (!f.commit()) {
        m_lastError = tr("Can't write %1").arg(path);
        return false;
    }
    return true;
}

bool AgentInstaller::installHelpers() {
    // This build's helpers: next to the app (packaged in /usr/bin) or in the
    // build tree's tools directory.
    QString source = m_helperSource;
    // From the AppImage: the stable, static copies (see portableruntime.h).
    if (source.isEmpty()) source = portableruntime::runtimeDirectory();
    if (source.isEmpty()) {
        const QString appDir = QCoreApplication::applicationDirPath();
        source = QFileInfo::exists(appDir + "/cortland-agent-status") ? appDir : appDir + "/tools";
    }
    QDir().mkpath(binDirectory());
    for (const QString& name : kHelpers) {
        const QString from = source + "/" + name, to = helper(name);
        if (!QFileInfo::exists(from)) {
            m_lastError = tr("The %1 helper is missing from this build (%2).").arg(name, source);
            return false;
        }
        if (QFileInfo(from).canonicalFilePath() == QFileInfo(to).canonicalFilePath()) continue;
        if (fileHash(from) == fileHash(to)) continue;
        // Copy beside the target and rename over it, so a hook firing mid-swap
        // never runs a partial binary.
        const QString tmp = to + ".cortland-new";
        QFile::remove(tmp);
        if (!QFile::copy(from, tmp) ||
            !QFile::setPermissions(tmp, QFile::ReadOwner | QFile::WriteOwner | QFile::ExeOwner | QFile::ReadGroup |
                                            QFile::ExeGroup | QFile::ReadOther | QFile::ExeOther) ||
            ::rename(QFile::encodeName(tmp).constData(), QFile::encodeName(to).constData()) != 0) {
            QFile::remove(tmp);
            m_lastError = tr("Can't install %1 to %2").arg(name, binDirectory());
            return false;
        }
    }
    return true;
}

bool AgentInstaller::installClaude() {
    const QString path = m_home + "/.claude/settings.json";
    QJsonObject settings;
    const QByteArray raw = readText(path).toUtf8();
    if (!raw.trimmed().isEmpty()) {
        const QJsonDocument doc = QJsonDocument::fromJson(raw);
        if (!doc.isObject()) {
            m_lastError = tr("~/.claude/settings.json is not a JSON object, so it was left alone.");
            return false;
        }
        settings = doc.object();
    }
    QJsonObject hooks = settings.value("hooks").toObject();
    agenthooks::addClaudeHooks(hooks, helper("cortland-agent-status"), helper("cortland-telemetry"));
    settings["hooks"] = hooks;
    // Unchanged entries mean an unchanged file: compare as JSON before
    // touching it, so a current install is never rewritten.
    if (!raw.trimmed().isEmpty() && QJsonDocument::fromJson(raw).object() == settings) return true;
    return writeIfChanged(path, agenthooks::twoSpaceJson(settings));
}

QString AgentInstaller::ensureCodexHooksEnabled(const QString& config) {
    QStringList lines = config.split('\n');
    int features = -1;
    for (int i = 0; i < lines.size(); ++i)
        if (lines[i].trimmed() == "[features]") features = i;
    if (features < 0) {
        // A new [features] table goes before the first table, so any
        // top-level keys above it stay top-level.
        const QStringList block{"[features]", "hooks = true", ""};
        int firstTable = -1;
        for (int i = 0; i < lines.size(); ++i)
            if (lines[i].trimmed().startsWith('[')) { firstTable = i; break; }
        if (firstTable >= 0)
            for (int k = int(block.size()) - 1; k >= 0; --k) lines.insert(firstTable, block[k]);
        else
            lines += block;
        return lines.join('\n');
    }
    int end = int(lines.size());
    for (int i = features + 1; i < lines.size(); ++i)
        if (lines[i].trimmed().startsWith('[')) { end = i; break; }
    for (int i = features + 1; i < end; ++i) {
        const QString t = lines[i].trimmed();
        if (t.startsWith("codex_hooks")) { lines.removeAt(i); --end; --i; continue; }
        if (t.startsWith("hooks")) {
            lines[i] = "hooks = true";
            return lines.join('\n');
        }
    }
    lines.insert(features + 1, "hooks = true");
    return lines.join('\n');
}

bool AgentInstaller::installCodex() {
    const QString path = m_home + "/.codex/config.toml";
    QString config = ensureCodexHooksEnabled(readText(path));
    auto append = [&config](const QString& event, const QString& command) {
        while (config.endsWith('\n')) config.chop(1);
        config += QStringLiteral("\n\n[[hooks.%1]]\n[[hooks.%1.hooks]]\ntype = \"command\"\ncommand = %2\n")
                      .arg(event, agenthooks::tomlString(command));
    };
    for (const agenthooks::CommandHook& h :
         agenthooks::codexHooks(helper("cortland-agent-status"), helper("cortland-telemetry"))) {
        QString unquoted = h.command;
        unquoted.remove(QLatin1Char('\''));
        const QString signature = unquoted.section(QLatin1Char('/'), -1);
        const bool alreadyPresent =
            h.command.contains(QStringLiteral("cortland-telemetry"))
                ? (config.contains(QStringLiteral("cortland-telemetry codex")) ||
                   config.contains(QStringLiteral("cortland-telemetry' codex")))
                : ((config.contains(signature) || config.contains(h.command)) &&
                   config.contains(QStringLiteral("[[hooks.%1]]").arg(h.event)));
        if (alreadyPresent) continue;
        append(h.event, h.command);
    }
    if (!config.endsWith('\n')) config += '\n';
    return writeIfChanged(path, config.toUtf8());
}

QByteArray AgentInstaller::piExtension() const {
    QFile res(":/agents/cortland-status.ts");
    if (!res.open(QIODevice::ReadOnly)) return {};
    QString telemetry = helper("cortland-telemetry");
    telemetry.replace("\\", "\\\\").replace("\"", "\\\"");
    return QString::fromUtf8(res.readAll()).replace("__CORTLAND_TELEMETRY_BIN__", telemetry).toUtf8();
}

bool AgentInstaller::installPi() {
    const QByteArray source = piExtension();
    if (source.isEmpty()) {
        m_lastError = tr("The Pi extension is missing from this build.");
        return false;
    }
    return writeIfChanged(m_home + "/.pi/agent/extensions/cortland-status.ts", source);
}

QJsonObject AgentInstaller::agyHookSet() const {
    // agy's hooks (protocol §7.5): every event is a list of handlers, and the
    // tool events wrap theirs in a matcher group. There is no prompt-submit
    // hook, so PreInvocation, before each model call, marks the pane busy;
    // nor a permission or notification hook, so the any-tool `busy` hook
    // reports `ready` when the tool is ask_question, and `done` reads Stop's
    // fullyIdle and terminationReason (cortland-agent-status).
    // Its PreToolUse can allow or deny, so file edits take the edit gate,
    // given the same 600 s human-review budget as Claude's.
    const QString status = shellQuotedIfNeeded(helper("cortland-agent-status"));
    const QString telemetry = shellQuotedIfNeeded(helper("cortland-telemetry")) + " agy";
    auto handler = [](const QString& command) { return QJsonObject{{"type", "command"}, {"command", command}}; };
    auto anyTool = [&](const QString& command) {
        return QJsonArray{QJsonObject{{"matcher", "*"}, {"hooks", QJsonArray{handler(command)}}}};
    };
    return QJsonObject{
        {"SessionStart", QJsonArray{handler(telemetry)}},
        {"PreInvocation", QJsonArray{handler(status + " busy")}},
        {"PreToolUse", QJsonArray{anyTool(status + " busy").first(),
                                  QJsonObject{{"matcher", "write_file|edit_file"},
                                              {"hooks", QJsonArray{QJsonObject{{"type", "command"},
                                                                               {"command", status + " edit-gate"},
                                                                               {"timeout", 600}}}}}}},
        {"PostToolUse", anyTool(status + " busy")},
        {"Stop", QJsonArray{handler(status + " done"), handler(telemetry)}},
    };
}

bool AgentInstaller::installAgy() {
    const QString path = m_home + "/.gemini/config/hooks.json";
    QJsonObject file;
    const QByteArray raw = readText(path).toUtf8();
    if (!raw.trimmed().isEmpty()) {
        const QJsonDocument doc = QJsonDocument::fromJson(raw);
        if (!doc.isObject()) {
            m_lastError = tr("~/.gemini/config/hooks.json is not a JSON object, so it was left alone.");
            return false;
        }
        file = doc.object();
    }
    file[kAgyHookSet] = agyHookSet();
    if (!raw.trimmed().isEmpty() && QJsonDocument::fromJson(raw).object() == file) return true;
    return writeIfChanged(path, agenthooks::twoSpaceJson(file));
}

bool AgentInstaller::installGrok() {
    const QString path = m_home + kGrokHooks;
    QJsonObject file;
    const QByteArray raw = readText(path).toUtf8();
    if (!raw.trimmed().isEmpty()) {
        const QJsonDocument doc = QJsonDocument::fromJson(raw);
        if (!doc.isObject()) {
            m_lastError = tr("~/.grok/hooks/cortland.json is not a JSON object, so it was left alone.");
            return false;
        }
        file = doc.object();
    }
    // Hooks someone added to the file stay.
    QJsonObject hooks = file.value("hooks").toObject();
    agenthooks::addGrokHooks(hooks, helper("cortland-agent-status"), helper("cortland-telemetry"));
    file["hooks"] = hooks;
    if (!raw.trimmed().isEmpty() && QJsonDocument::fromJson(raw).object() == file) return true;
    return writeIfChanged(path, agenthooks::twoSpaceJson(file));
}

QString AgentInstaller::skillRoot(const QString& agent) const {
    if (agent == "codex") return m_home + "/.codex/skills";
    if (agent == "pi") return m_home + "/.pi/agent/skills";
    if (agent == "agy") return m_home + "/.gemini/config/skills";
    if (agent == "grok") return m_home + "/.grok/skills";
    return m_home + "/.claude/skills";
}

bool AgentInstaller::copySkillFiles(const QString& skillName, const QString& dir) {
    bool wroteAny = false;
    for (const QString& file : {QStringLiteral("SKILL.md"), QStringLiteral("agents/openai.yaml")}) {
        QFile res(":/agents/" + skillName + "/" + file);
        if (!res.open(QIODevice::ReadOnly)) continue;
        // Best effort: the hooks are what the install promises, and a skill
        // that failed to copy must not undo wiring that landed.
        if (writeIfChanged(dir + "/" + file, res.readAll()))
            wroteAny = true;
        else {
            m_skillError = m_lastError;
            qWarning().noquote() << "Could not install the" << skillName << "skill:" << m_lastError;
        }
    }
    return wroteAny;
}

void AgentInstaller::installSkill(const QString& agent, bool refreshOnly) {
    const QString root = skillRoot(agent);
    const QString dir = root + "/cortland-panes";
    // A symlinked skill is the person pointing the agent at their own copy;
    // replacing it would quietly undo that. The queue's skill is still ours.
    const bool linked = QFileInfo(dir).isSymLink();
    // A refresh is not an install: only maintain a copy an install put there.
    if (refreshOnly && !QFileInfo(dir).isDir()) return;
    if (!linked) copySkillFiles("cortland-panes", dir);
    // The queue's skill (docs/queue.md) goes with it: planners write specs,
    // workers learn when to ask and when to add a fix item.
    const QString queueDir = root + "/cortland-queue";
    if (!QFileInfo(queueDir).isSymLink()) copySkillFiles("cortland-queue", queueDir);
}

// A familiar filename alone doesn't establish ownership. Allow partial
// installs, but keep the whole directory if any remaining entry is unknown.
static bool matchesBundledSkill(const QString& name, const QString& dir) {
    if (!QFileInfo(dir).isReadable()) return false;
    QDirIterator it(dir, QDir::AllEntries | QDir::Hidden | QDir::NoDotAndDotDot | QDir::System,
                    QDirIterator::Subdirectories);
    const QDir root(dir);
    while (it.hasNext()) {
        const QString rel = root.relativeFilePath(it.next());
        const QFileInfo fi = it.fileInfo();
        if (fi.isSymLink()) return false;
        if (rel == "agents" && fi.isDir() && fi.isReadable()) continue;
        if (!fi.isFile()) return false;
        QByteArray expected;
        if ((name == "delegate" || name == "second-opinion") && rel == kManagedMarker) {
            expected = kManagedMarkerContent;
        } else {
            if (rel != "SKILL.md" && rel != "agents/openai.yaml") return false;
            QFile res(":/agents/" + name + "/" + rel);
            if (!res.open(QIODevice::ReadOnly)) return false;
            expected = res.readAll();
        }
        QFile file(fi.filePath());
        if (fi.size() != expected.size() || !file.open(QIODevice::ReadOnly) ||
            file.readAll() != expected || file.error() != QFileDevice::NoError) return false;
    }
    return true;
}

void AgentInstaller::syncDelegateSkill(const QString& agent) {
    syncMarkedSkill(agent, QStringLiteral("delegate"), m_delegateSkillEnabled);
}

void AgentInstaller::syncSecondOpinionSkill(const QString& agent) {
    syncMarkedSkill(agent, QStringLiteral("second-opinion"), m_secondOpinionSkillEnabled);
}

void AgentInstaller::syncMarkedSkill(const QString& agent, const QString& name, bool enabled) {
    const QString dir = skillRoot(agent) + "/" + name;
    const QFileInfo info(dir);
    // Never overwrite or remove a symlinked or unmarked user skill directory.
    if (info.isSymLink()) return;
    const bool managed = info.isDir() && QFileInfo::exists(dir + "/" + kManagedMarker);
    if (info.exists() && !managed) return;

    if (!enabled) {
        if (managed && matchesBundledSkill(name, dir)) QDir(dir).removeRecursively();
        return;
    }
    // It goes with the integration: only beside cortland-panes, so an agent
    // that isn't set up gets nothing. A launch installs it there too, so an
    // integration made before it shipped picks it up.
    if (!installed(agent) || !QFileInfo::exists(skillRoot(agent) + "/cortland-panes")) return;
    // Write the marker first so a directory Cortland created is never left
    // unmarked (and mistaken for a user copy) if a later file copy fails.
    if (!writeIfChanged(dir + "/" + kManagedMarker, kManagedMarkerContent)) {
        if (!managed) QDir().rmdir(dir);
        m_skillError = m_lastError;
        qWarning().noquote() << "Could not mark the" << name << "skill:" << m_lastError;
        return;
    }
    copySkillFiles(name, dir);
}

bool AgentInstaller::install(const QString& agent) {
    m_lastError.clear();
    m_skillError.clear();
    bool ok = installHelpers();
    if (ok) {
        if (agent == "claude") ok = installClaude();
        else if (agent == "codex") ok = installCodex();
        else if (agent == "pi") ok = installPi();
        else if (agent == "agy") ok = installAgy();
        else if (agent == "grok") ok = installGrok();
        else {
            m_lastError = tr("Unknown agent %1").arg(agent);
            ok = false;
        }
        if (ok) {
            installSkill(agent, false);
            syncDelegateSkill(agent);
            syncSecondOpinionSkill(agent);
        }
    }
    if (ok) m_lastError.clear();  // a skill copy failure is skillError
    emit changed();
    return ok;
}

void AgentInstaller::refresh() {
    // Only for integrations that already exist: a launch never creates one.
    bool any = false;
    for (const QString& agent : agentIds())
        if (installed(agent)) any = true;
    if (!any) return;
    if (!installHelpers()) {
        qWarning().noquote() << "Agent helper refresh failed:" << m_lastError;
        return;
    }
    if (installed("claude")) installClaude();
    if (installed("codex")) installCodex();
    if (installed("pi")) installPi();
    if (installed("agy")) installAgy();
    if (installed("grok")) installGrok();
    for (const QString& agent : agentIds()) {
        if (installed(agent)) {
            installSkill(agent, true);
            syncDelegateSkill(agent);
            syncSecondOpinionSkill(agent);
        }
    }
    emit changed();
}

// --- Removal ------------------------------------------------------------------
//
// Ownership is decided from what install() writes, never guessed: a hook is
// Cortland's when its command is exactly one Cortland writes for that event
// (a helper path, quoted the way shellQuotedIfNeeded() quotes it, plus the
// arguments), and anything else that names a Cortland helper makes the
// removal refuse, changing nothing. That also guarantees installed() is false
// afterwards, which is what keeps refresh() from writing the hooks back.

namespace {

bool mentionsHelper(const QString& text) {
    return text.contains(QLatin1String("cortland-agent-status")) || text.contains(QLatin1String("cortland-telemetry"));
}

// "<helper path> <args>" as Cortland writes it: the path bare, or in single
// quotes with no quote inside. Returns "<helper name> <args>", or empty.
QString helperSignature(const QString& command) {
    static const QRegularExpression re(QStringLiteral("^(?:'([^']*)'|([A-Za-z0-9/._+\\-@%:,=]+))(?: (.*))?$"));
    const QRegularExpressionMatch m = re.match(command);
    if (!m.hasMatch()) return {};
    const QString path = m.captured(1).isEmpty() ? m.captured(2) : m.captured(1);
    const QString name = path.section(QLatin1Char('/'), -1);
    if (name != QLatin1String("cortland-agent-status") && name != QLatin1String("cortland-telemetry")) return {};
    const QString args = m.captured(3);
    return args.isEmpty() ? name : name + QLatin1Char(' ') + args;
}

// The (event, signature) pairs install() writes for an agent.
QSet<QString> ownedHooks(const QString& agent) {
    QSet<QString> out;
    if (agent == QLatin1String("grok")) {
        out << QStringLiteral("Stop\tcortland-telemetry grok") << QStringLiteral("SessionStart\tcortland-telemetry grok")
            << QStringLiteral("PreToolUse\tcortland-agent-status") + grokgate::kArguments;
        for (const agenthooks::StatusHook& h : agenthooks::grokStatusHooks())
            out << QStringLiteral("%1\tcortland-agent-status %2 grok").arg(QLatin1String(h.event), QLatin1String(h.state));
        return out;
    }
    const QString status = QStringLiteral("cortland-agent-status ");
    QList<agenthooks::StatusHook> table = agenthooks::sharedStatusHooks();
    if (agent == QLatin1String("claude")) {
        table += agenthooks::claudeOnlyStatusHooks();
        out << QStringLiteral("Stop\tcortland-telemetry") << QStringLiteral("SessionStart\tcortland-telemetry")
            << QStringLiteral("PreToolUse\tcortland-agent-status edit-gate");
    } else {
        out << QStringLiteral("Stop\tcortland-telemetry codex");
    }
    for (const agenthooks::StatusHook& h : table)
        out << QString::fromLatin1(h.event) + QLatin1Char('\t') + status + QString::fromLatin1(h.state);
    return out;
}

bool isOwnedHook(const QString& agent, const QString& event, const QString& command) {
    const QString sig = helperSignature(command);
    return !sig.isEmpty() && ownedHooks(agent).contains(event + QLatin1Char('\t') + sig);
}

QString eventList(QStringList events) {
    events.removeDuplicates();
    events.sort();
    return events.join(QStringLiteral(", "));
}

} // namespace

QString AgentInstaller::display(const QString& path) const {
    if (path == m_home) return QStringLiteral("~");
    if (path.startsWith(m_home + QLatin1Char('/'))) return QLatin1Char('~') + path.mid(m_home.size());
    return path;
}

void AgentInstaller::planClaudeRemoval(RemovalPlan& plan) const {
    const QString path = m_home + "/.claude/settings.json";
    const QByteArray raw = readText(path).toUtf8();
    if (raw.trimmed().isEmpty()) return;
    QJsonParseError err;
    const QJsonDocument doc = QJsonDocument::fromJson(raw, &err);
    if (err.error != QJsonParseError::NoError || !doc.isObject()) {
        plan.error = tr("%1 isn't a valid JSON object (%2), so nothing was changed. Fix it, then try again.")
                         .arg(display(path), err.error != QJsonParseError::NoError ? err.errorString() : tr("not an object"));
        return;
    }
    if (!mentionsHelper(QString::fromUtf8(raw))) return;
    QJsonObject settings = doc.object();
    QStringList removedEvents;
    int removed = 0, others = 0;
    if (settings.value("hooks").isObject()) {
        QJsonObject hooks = settings.value("hooks").toObject();
        for (const QString& event : hooks.keys()) {
            if (!hooks.value(event).isArray()) continue;
            QJsonArray groups;
            bool changed = false;
            for (const QJsonValue& g : hooks.value(event).toArray()) {
                const QJsonObject group = g.toObject();
                if (!g.isObject() || !group.value("hooks").isArray()) {
                    groups << g;
                    continue;
                }
                QJsonArray kept;
                for (const QJsonValue& h : group.value("hooks").toArray()) {
                    if (isOwnedHook("claude", event, h.toObject().value("command").toString())) {
                        ++removed;
                        removedEvents << event;
                        changed = true;
                    } else {
                        kept << h;
                        ++others;
                    }
                }
                // A group left with no handlers did nothing but hold ours.
                if (kept.isEmpty() && !group.value("hooks").toArray().isEmpty()) continue;
                QJsonObject g2 = group;
                g2["hooks"] = kept;
                groups << g2;
            }
            if (!changed) continue;
            if (groups.isEmpty())
                hooks.remove(event);
            else
                hooks[event] = groups;
        }
        if (hooks.isEmpty())
            settings.remove("hooks");
        else
            settings["hooks"] = hooks;
    }
    // Whatever still names a helper wasn't written by Cortland: say where.
    QStringList where;
    for (const QString& key : settings.keys()) {
        const QJsonValue v = settings.value(key);
        if (key == QLatin1String("hooks") && v.isObject()) {
            for (const QString& event : v.toObject().keys())
                if (mentionsHelper(QString::fromUtf8(QJsonDocument(QJsonObject{{event, v.toObject().value(event)}}).toJson())))
                    where << "hooks." + event;
        } else if (mentionsHelper(QString::fromUtf8(QJsonDocument(QJsonObject{{key, v}}).toJson()))) {
            where << key;
        }
    }
    if (!where.isEmpty()) {
        plan.error = tr("%1 runs a Cortland helper in a way Cortland didn't write (%2), so nothing was changed. "
                        "Edit or remove that entry yourself, then try again.")
                         .arg(display(path), where.join(", "));
        return;
    }
    if (removed == 0) return;
    plan.hooksPath = path;
    plan.hooksContent = agenthooks::twoSpaceJson(settings);
    plan.changes << (removed == 1 ? tr("Remove Cortland's hook from %1 (%2)")
                                  : tr("Remove Cortland's %1 hooks from %2 (%3)").arg(removed))
                        .arg(display(path), eventList(removedEvents));
    plan.keeps << (others == 0   ? tr("Your other settings in %1").arg(display(path))
                   : others == 1 ? tr("Your other settings in %1, and your other hook").arg(display(path))
                                 : tr("Your other settings in %1, and your %2 other hooks").arg(display(path)).arg(others));
    if (QFileInfo(path).isSymLink())
        plan.keeps << tr("%1 stays a link to %2").arg(display(path), QFileInfo(path).canonicalFilePath());
}

void AgentInstaller::planCodexRemoval(RemovalPlan& plan) const {
    const QString path = m_home + "/.codex/config.toml";
    const QString text = readText(path);
    if (!mentionsHelper(text)) return;
    const QStringList lines = text.split('\n');
    // The file as tables: each header line starts one, and its body runs to
    // the next header. That's all Cortland ever appends (installCodex()).
    static const QRegularExpression headerRe(QStringLiteral("^(\\[\\[[^\\[\\]]+\\]\\]|\\[[^\\[\\]]+\\])\\s*(#.*)?$"));
    QList<int> starts;
    for (int i = 0; i < lines.size(); ++i) {
        const QString t = lines[i].trimmed();
        if (!t.startsWith('[')) continue;
        if (!headerRe.match(t).hasMatch()) {
            plan.error = tr("Line %1 of %2 doesn't read as a TOML table header, so nothing was changed. "
                            "Fix it, then try again.")
                             .arg(i + 1).arg(display(path));
            return;
        }
        starts << i;
    }
    auto header = [&](int k) { return lines[starts[k]].trimmed(); };
    auto end = [&](int k) { return k + 1 < starts.size() ? starts[k + 1] : int(lines.size()); };
    auto bodyLines = [&](int k) {
        QStringList out;
        for (int i = starts[k] + 1; i < end(k); ++i) {
            const QString t = lines[i].trimmed();
            if (!t.isEmpty() && !t.startsWith('#')) out << t;
        }
        return out;
    };
    static const QRegularExpression outerRe(QStringLiteral("^\\[\\[hooks\\.([A-Za-z]+)\\]\\]$"));
    static const QRegularExpression commandRe(QStringLiteral("^command\\s*=\\s*\"((?:[^\"\\\\]|\\\\[\"\\\\])*)\"$"));
    QVector<bool> drop(lines.size(), false);
    QStringList removedEvents;
    int removed = 0;
    for (int k = 0; k < starts.size(); ++k) {
        const QRegularExpressionMatch om = outerRe.match(header(k));
        if (!om.hasMatch()) continue;
        const QString event = om.captured(1);
        const QString inner = QStringLiteral("[[hooks.%1.hooks]]").arg(event);
        int j = k + 1;
        int ours = 0, theirs = 0;
        for (; j < starts.size() && header(j) == inner; ++j) {
            const QStringList body = bodyLines(j);
            QString command;
            bool typed = false, other = false;
            for (const QString& t : body) {
                const QRegularExpressionMatch cm = commandRe.match(t);
                if (cm.hasMatch() && command.isNull()) {
                    command = cm.captured(1);
                    command.replace(QStringLiteral("\\\""), QStringLiteral("\"")).replace(QStringLiteral("\\\\"), QStringLiteral("\\"));
                } else if (QString(t).remove(' ') == QLatin1String("type=\"command\"") && !typed) {
                    typed = true;
                } else {
                    other = true;
                }
            }
            if (typed && !other && isOwnedHook("codex", event, command)) {
                for (int i = starts[j]; i < end(j); ++i) drop[i] = true;
                ++ours;
                ++removed;
                removedEvents << event;
            } else {
                ++theirs;
            }
        }
        // Subtables of this entry other than its handlers: not Cortland's shape.
        const bool sub = j < starts.size() && (header(j).startsWith("[hooks." + event + ".") ||
                                               header(j).startsWith("[[hooks." + event + "."));
        if (ours > 0 && theirs == 0 && !sub && bodyLines(k).isEmpty())
            for (int i = starts[k]; i < end(k); ++i) drop[i] = true;
    }
    QStringList kept;
    int firstStray = -1;
    for (int i = 0; i < lines.size(); ++i) {
        if (drop[i]) continue;
        kept << lines[i];
        if (firstStray < 0 && mentionsHelper(lines[i])) firstStray = i;
    }
    if (firstStray >= 0) {
        plan.error = tr("Line %1 of %2 runs a Cortland helper in a way Cortland didn't write, so nothing was "
                        "changed. Edit or remove it yourself, then try again.")
                         .arg(firstStray + 1).arg(display(path));
        return;
    }
    if (removed == 0) return;
    while (!kept.isEmpty() && kept.last().trimmed().isEmpty()) kept.removeLast();
    plan.hooksPath = path;
    plan.hooksContent = kept.isEmpty() ? QByteArray() : (kept.join('\n') + '\n').toUtf8();
    plan.changes << (removed == 1 ? tr("Remove Cortland's hook from %1 (%2)")
                                  : tr("Remove Cortland's %1 hooks from %2 (%3)").arg(removed))
                        .arg(display(path), eventList(removedEvents));
    plan.keeps << tr("Everything else in %1, including [features] hooks = true (your own hooks may need it)")
                      .arg(display(path));
    if (QFileInfo(path).isSymLink())
        plan.keeps << tr("%1 stays a link to %2").arg(display(path), QFileInfo(path).canonicalFilePath());
}

void AgentInstaller::planPiRemoval(RemovalPlan& plan) const {
    const QString path = m_home + "/.pi/agent/extensions/cortland-status.ts";
    const QFileInfo info(path);
    if (!info.exists() && !info.isSymLink()) return;
    if (info.isSymLink()) {
        plan.error = tr("%1 is a link to %2, which Cortland didn't make, so nothing was changed. Remove the link "
                        "yourself if you want the extension gone.")
                         .arg(display(path), info.symLinkTarget());
        return;
    }
    const QByteArray expected = piExtension();
    QFile f(path);
    if (expected.isEmpty() || !info.isFile() || !f.open(QIODevice::ReadOnly) ||
        f.readAll() != expected || f.error() != QFileDevice::NoError) {
        plan.error = tr("%1 doesn't look like the extension Cortland writes, so nothing was changed. "
                        "Delete it yourself if it's yours to remove.")
                         .arg(display(path));
        return;
    }
    plan.hooksPath = path;
    plan.deleteHooksFile = true;
    plan.changes << tr("Delete Cortland's Pi extension, %1").arg(display(path));
    plan.keeps << tr("Your other Pi extensions and settings");
}

void AgentInstaller::planAgyRemoval(RemovalPlan& plan) const {
    const QString path = m_home + "/.gemini/config/hooks.json";
    const QByteArray raw = readText(path).toUtf8();
    if (raw.trimmed().isEmpty()) return;
    QJsonParseError err;
    const QJsonDocument doc = QJsonDocument::fromJson(raw, &err);
    if (err.error != QJsonParseError::NoError || !doc.isObject()) {
        plan.error = tr("%1 isn't a valid JSON object (%2), so nothing was changed. Fix it, then try again.")
                         .arg(display(path), err.error != QJsonParseError::NoError ? err.errorString() : tr("not an object"));
        return;
    }
    QJsonObject file = doc.object();
    if (!file.contains(kAgyHookSet) && !mentionsHelper(QString::fromUtf8(raw))) return;
    const bool had = file.contains(kAgyHookSet);
    if (had && file.value(kAgyHookSet) != agyHookSet()) {
        plan.error = tr("The Cortland hook set in %1 differs from the installed template. "
                        "Review your changes before removing it. Nothing was changed.").arg(display(path));
        return;
    }
    file.remove(kAgyHookSet);
    QStringList where;
    for (const QString& key : file.keys())
        if (mentionsHelper(QString::fromUtf8(QJsonDocument(QJsonObject{{key, file.value(key)}}).toJson()))) where << key;
    if (!where.isEmpty()) {
        plan.error = tr("The %1 hook set in %2 runs a Cortland helper, and Cortland only writes its own \"%3\" set, "
                        "so nothing was changed. Edit it yourself, then try again.")
                         .arg(where.join(", "), display(path), kAgyHookSet);
        return;
    }
    if (!had) return;
    plan.hooksPath = path;
    plan.hooksContent = agenthooks::twoSpaceJson(file);
    plan.changes << tr("Remove Cortland's \"%1\" hook set from %2").arg(kAgyHookSet, display(path));
    plan.keeps << (file.isEmpty() ? tr("%1 itself, now with no hook sets").arg(display(path))
                                  : tr("Your other hook sets in %1 (%2)").arg(display(path), file.keys().join(", ")));
    if (QFileInfo(path).isSymLink())
        plan.keeps << tr("%1 stays a link to %2").arg(display(path), QFileInfo(path).canonicalFilePath());
}

// The whole file is Cortland's, so it's deleted; with anything in it that
// Cortland didn't write, it's someone else's too.
void AgentInstaller::planGrokRemoval(RemovalPlan& plan) const {
    const QString path = m_home + kGrokHooks;
    const QFileInfo info(path);
    const QByteArray raw = readText(path).toUtf8();
    if (!mentionsHelper(QString::fromUtf8(raw))) return;
    if (info.isSymLink()) {
        plan.error = tr("%1 is a link to %2, which Cortland didn't make, so nothing was changed. Remove the link "
                        "yourself if you want the hooks gone.")
                         .arg(display(path), info.symLinkTarget());
        return;
    }
    QJsonParseError err;
    const QJsonDocument doc = QJsonDocument::fromJson(raw, &err);
    if (err.error != QJsonParseError::NoError || !doc.isObject()) {
        plan.error = tr("%1 isn't a valid JSON object (%2), so nothing was changed. Fix it, then try again.")
                         .arg(display(path), err.error != QJsonParseError::NoError ? err.errorString() : tr("not an object"));
        return;
    }
    const auto onlyKeys = [](const QJsonValue& v, const QStringList& keys) { return v.isObject() && v.toObject().keys() == keys; };
    bool ours = onlyKeys(doc.object(), {"hooks"}) && doc.object().value("hooks").isObject();
    const QJsonObject hooks = doc.object().value("hooks").toObject();
    QStringList events;
    for (const QString& event : hooks.keys()) {
        ours = ours && hooks.value(event).isArray();
        for (const QJsonValue& group : hooks.value(event).toArray()) {
            const QJsonArray handlers = group.toObject().value("hooks").toArray();
            const QString first = handlers.first().toObject().value("command").toString();
            if (event == "PreToolUse" && first.endsWith(grokgate::kArguments) && isOwnedHook("grok", event, first) &&
                group.toObject() == grokgate::group(first.chopped(grokgate::kArguments.size()))) {
                events << event;
                continue;
            }
            ours = ours && onlyKeys(group, {"hooks"}) && group.toObject().value("hooks").isArray();
            for (const QJsonValue& h : group.toObject().value("hooks").toArray()) {
                ours = ours && onlyKeys(h, {"command", "type"}) && h.toObject().value("type") == QLatin1String("command") &&
                       isOwnedHook("grok", event, h.toObject().value("command").toString());
                events << event;
            }
        }
    }
    if (!ours || events.isEmpty()) {
        plan.error = tr("%1 has something in it that Cortland didn't write, so nothing was changed. Move your own "
                        "hooks to another file in ~/.grok/hooks, or delete this one yourself.")
                         .arg(display(path));
        return;
    }
    plan.hooksPath = path;
    plan.deleteHooksFile = true;
    plan.changes << tr("Delete Cortland's Grok hooks, %1 (%2)").arg(display(path), eventList(events));
    plan.keeps << tr("Your other Grok hooks and settings");
}

void AgentInstaller::planSkillRemoval(const QString& agent, RemovalPlan& plan) const {
    const QString root = skillRoot(agent);
    for (const QString& name : {QStringLiteral("cortland-panes"), QStringLiteral("cortland-queue"), QStringLiteral("delegate"),
                                QStringLiteral("second-opinion")}) {
        const QString dir = root + "/" + name;
        const QFileInfo info(dir);
        if (!info.exists() && !info.isSymLink()) continue;
        if (info.isSymLink()) {
            plan.keeps << tr("%1: a link you made").arg(display(dir));
            continue;
        }
        if (!info.isDir()) continue;
        // The delegate and second-opinion skills are Cortland's only when they
        // carry the marker.
        if ((name == QLatin1String("delegate") || name == QLatin1String("second-opinion"))
            && !QFileInfo::exists(dir + "/" + kManagedMarker)) {
            plan.keeps << tr("%1: your own copy").arg(display(dir));
            continue;
        }
        if (!matchesBundledSkill(name, dir)) {
            plan.keeps << tr("%1: it has files Cortland didn't write").arg(display(dir));
            continue;
        }
        plan.skillDirs << dir;
    }
    if (!plan.skillDirs.isEmpty()) {
        QStringList shown;
        for (const QString& d : plan.skillDirs) shown << d.section('/', -1);
        plan.changes << tr("Delete Cortland's skills from %1: %2").arg(display(root), shown.join(", "));
    }
}

AgentInstaller::RemovalPlan AgentInstaller::planRemoval(const QString& agent) const {
    RemovalPlan plan;
    if (agent == "claude") planClaudeRemoval(plan);
    else if (agent == "codex") planCodexRemoval(plan);
    else if (agent == "pi") planPiRemoval(plan);
    else if (agent == "agy") planAgyRemoval(plan);
    else if (agent == "grok") planGrokRemoval(plan);
    else {
        plan.error = tr("Unknown agent %1").arg(agent);
        return plan;
    }
    if (!plan.error.isEmpty()) return plan;
    planSkillRemoval(agent, plan);
    // Shared: cortland-ctl drives panes, and other agents run the hooks.
    plan.keeps << tr("cortland-ctl and the hook helpers in ~/.local/bin: Cortland's panes and any other "
                     "connected agent use them");
    return plan;
}

bool AgentInstaller::removable(const QString& agent) const {
    const RemovalPlan plan = planRemoval(agent);
    return !plan.error.isEmpty() || !plan.changes.isEmpty();
}

QVariantMap AgentInstaller::removalPreview(const QString& agent) const {
    const RemovalPlan plan = planRemoval(agent);
    QString name = agent;
    for (const AgentInfo& a : kAgents)
        if (agent == QLatin1String(a.id)) name = QString::fromLatin1(a.name);
    return {{"agent", agent},
            {"name", name},
            {"ok", plan.error.isEmpty()},
            {"error", plan.error},
            {"changes", plan.changes},
            {"keeps", plan.error.isEmpty() ? plan.keeps : QStringList()}};
}

bool AgentInstaller::remove(const QString& agent) {
    m_lastError.clear();
    const RemovalPlan plan = planRemoval(agent);
    if (!plan.error.isEmpty()) {
        m_lastError = plan.error;
        emit changed();
        return false;
    }
    // The hooks first: until they're gone nothing else is touched, and once
    // they are, installed() is false and refresh() leaves this agent alone.
    if (!plan.hooksPath.isEmpty()) {
        bool ok;
        if (plan.deleteHooksFile) {
            ok = QFile::remove(plan.hooksPath);
            if (!ok) m_lastError = tr("Can't delete %1").arg(display(plan.hooksPath));
        } else {
            ok = writeIfChanged(plan.hooksPath, plan.hooksContent);
        }
        if (!ok) {
            m_lastError = tr("%1, so nothing was removed.").arg(m_lastError);
            emit changed();
            return false;
        }
    }
    QStringList failed;
    for (const QString& dir : plan.skillDirs) {
        if (QFileInfo(dir).isSymLink()) continue;
        if (!QDir(dir).removeRecursively()) failed << display(dir);
    }
    if (!failed.isEmpty()) {
        m_lastError = tr("Cortland's hooks are removed, but %1 couldn't be deleted. Remove it again, or delete it "
                         "yourself; Cortland won't put it back.")
                          .arg(failed.join(", "));
        emit changed();
        return false;
    }
    emit changed();
    return true;
}
