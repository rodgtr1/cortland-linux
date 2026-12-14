#include "agentinstaller.h"

#include "agenthooks.h"
#include "portableruntime.h"

#include <QCoreApplication>
#include <QCryptographicHash>
#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QRegularExpression>
#include <QSaveFile>
#include <QStandardPaths>

namespace {

const QStringList kHelpers = {"cortland-agent-status", "cortland-telemetry", "cortland-ctl"};

// The block of ~/.gemini/config/hooks.json that Cortland owns. Antigravity's
// file holds named hook sets side by side, so Cortland rewrites only its own.
const QString kAgyHookSet = QStringLiteral("cortland");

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

QStringList AgentInstaller::agentIds() { return {"claude", "codex", "pi", "agy"}; }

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
    return false;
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
                           {"onPath", !exe.isEmpty()},
                           {"executable", exe},
                           {"configDir", configDirectory(a.id)},
                           {"status", status(a.id)},
                           {"guidance", guidance(a.id)}};
    }
    return out;
}

bool AgentInstaller::isUserDelegateSkill(const QString& agent) const {
    const QString dir = skillRoot(agent) + "/delegate";
    const QFileInfo info(dir);
    if (info.isSymLink()) return true;
    return info.exists() && !QFileInfo::exists(dir + "/" + kManagedMarker);
}

QStringList AgentInstaller::userDelegateAgents() const {
    QStringList out;
    for (const AgentInfo& a : kAgents)
        if (isUserDelegateSkill(a.id)) out << QString::fromLatin1(a.name);
    return out;
}

void AgentInstaller::setDelegateSkillEnabled(bool enabled) {
    m_delegateSkillEnabled = enabled;
    for (const QString& agent : agentIds()) syncDelegateSkill(agent);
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

bool AgentInstaller::installPi() {
    QFile res(":/agents/cortland-status.ts");
    if (!res.open(QIODevice::ReadOnly)) {
        m_lastError = tr("The Pi extension is missing from this build.");
        return false;
    }
    QString telemetry = helper("cortland-telemetry");
    telemetry.replace("\\", "\\\\").replace("\"", "\\\"");
    const QByteArray source = QString::fromUtf8(res.readAll()).replace("__CORTLAND_TELEMETRY_BIN__", telemetry).toUtf8();
    return writeIfChanged(m_home + "/.pi/agent/extensions/cortland-status.ts", source);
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
    file[kAgyHookSet] = QJsonObject{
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
    if (!raw.trimmed().isEmpty() && QJsonDocument::fromJson(raw).object() == file) return true;
    return writeIfChanged(path, agenthooks::twoSpaceJson(file));
}

QString AgentInstaller::skillRoot(const QString& agent) const {
    if (agent == "codex") return m_home + "/.codex/skills";
    if (agent == "pi") return m_home + "/.pi/agent/skills";
    if (agent == "agy") return m_home + "/.gemini/config/skills";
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
        else
            qWarning().noquote() << "Could not install the" << skillName << "skill:" << m_lastError;
    }
    return wroteAny;
}

void AgentInstaller::installSkill(const QString& agent, bool refreshOnly) {
    const QString root = skillRoot(agent);
    const QString dir = root + "/cortland-panes";
    // A symlinked skill is the person pointing the agent at their own copy;
    // replacing it would quietly undo that.
    if (QFileInfo(dir).isSymLink()) return;
    // A refresh is not an install: only maintain a copy an install put there.
    if (refreshOnly && !QFileInfo(dir).isDir()) return;
    copySkillFiles("cortland-panes", dir);
    // The queue's skill (docs/queue.md) goes with it: planners write specs,
    // workers learn when to ask and when to add a fix item.
    const QString queueDir = root + "/cortland-queue";
    if (!QFileInfo(queueDir).isSymLink()) copySkillFiles("cortland-queue", queueDir);
    // The skill's name before the Cortland rename; two skills describing the
    // same panes, one naming binaries that no longer exist, is worse than one.
    const QString legacy = root + "/sidekick-panes";
    if (QFileInfo(legacy).isDir() && !QFileInfo(legacy).isSymLink()) QDir(legacy).removeRecursively();
}

void AgentInstaller::syncDelegateSkill(const QString& agent) {
    const QString dir = skillRoot(agent) + "/delegate";
    const QFileInfo info(dir);
    // Never overwrite or remove a symlinked or unmarked user skill directory.
    if (info.isSymLink()) return;
    const bool managed = info.isDir() && QFileInfo::exists(dir + "/" + kManagedMarker);
    if (info.exists() && !managed) return;

    if (!m_delegateSkillEnabled) {
        if (managed) QDir(dir).removeRecursively();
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
        qWarning().noquote() << "Could not mark the delegate skill:" << m_lastError;
        return;
    }
    copySkillFiles("delegate", dir);
}

bool AgentInstaller::install(const QString& agent) {
    m_lastError.clear();
    bool ok = installHelpers();
    if (ok) {
        if (agent == "claude") ok = installClaude();
        else if (agent == "codex") ok = installCodex();
        else if (agent == "pi") ok = installPi();
        else if (agent == "agy") ok = installAgy();
        else {
            m_lastError = tr("Unknown agent %1").arg(agent);
            ok = false;
        }
        if (ok) {
            installSkill(agent, false);
            syncDelegateSkill(agent);
        }
    }
    if (ok) m_lastError.clear();  // a skill copy failure is only logged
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
    for (const QString& agent : agentIds()) {
        if (installed(agent)) {
            installSkill(agent, true);
            syncDelegateSkill(agent);
        }
    }
    emit changed();
}
