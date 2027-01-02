#include "agenthooks.h"

#include "grokgate.h"

#include <QHash>
#include <QJsonArray>
#include <QJsonDocument>
#include <QRegularExpression>

namespace agenthooks {
namespace {

void addClaudeHook(QJsonObject& hooks, const QString& event, const QString& command, const QString& matcher = {},
                   int timeoutSeconds = 0) {
    QJsonArray groups = hooks.value(event).toArray();
    QString unquoted = command;
    unquoted.remove(QLatin1Char('\''));
    const QString signature = unquoted.section(QLatin1Char('/'), -1);
    for (const QJsonValue& g : groups) {
        for (const QJsonValue& h : g.toObject().value(QStringLiteral("hooks")).toArray()) {
            QString existing = h.toObject().value(QStringLiteral("command")).toString();
            if (existing == command) return;
            existing.remove(QLatin1Char('\''));
            if (existing.endsWith(signature)) return;
        }
    }
    QJsonObject hook{{QStringLiteral("type"), QStringLiteral("command")}, {QStringLiteral("command"), command}};
    if (timeoutSeconds > 0) hook[QStringLiteral("timeout")] = timeoutSeconds;
    QJsonObject group{{QStringLiteral("hooks"), QJsonArray{hook}}};
    if (!matcher.isEmpty()) group[QStringLiteral("matcher")] = matcher;
    groups.append(group);
    hooks[event] = groups;
}

QString shellSingleQuote(QString s) {
    s.replace(QLatin1Char('\''), QStringLiteral("'\\''"));
    return QLatin1Char('\'') + s + QLatin1Char('\'');
}

QString helperPath(const QString& helperDir, const QString& name) {
    if (helperDir.endsWith(QLatin1Char('/'))) return helperDir + name;
    return helperDir + QLatin1Char('/') + name;
}

} // namespace

QList<StatusHook> sharedStatusHooks() {
    return {
        {"UserPromptSubmit", "busy"},
        {"Stop", "done"},
        {"PreToolUse", "busy"},
        {"PermissionRequest", "ready"},
    };
}

QList<StatusHook> claudeOnlyStatusHooks() {
    return {
        {"Notification", "ready"},
        {"PostToolUse", "busy"},
        {"PostToolUseFailure", "busy"},
        {"SessionEnd", "idle"},
        // A turn that ends on an API error (no network, a 5xx) fires this
        // and not Stop.
        {"StopFailure", "done"},
    };
}

QList<StatusHook> grokStatusHooks() {
    return {
        {"UserPromptSubmit", "busy"},
        {"PreToolUse", "busy"},
        {"PostToolUse", "busy"},
        {"PostToolUseFailure", "busy"},
        // A permission, a question; the helper leaves the others out.
        {"Notification", "ready"},
        // Grok runs one of these three at the end of a turn.
        {"Stop", "done"},
        {"StopCancelled", "done"},
        {"StopFailure", "done"},
        {"SessionEnd", "idle"},
    };
}

QString shellQuotedIfNeeded(const QString& path) {
    static const QRegularExpression plain(QStringLiteral("^[A-Za-z0-9/._+\\-@%:,=]*$"));
    if (plain.match(path).hasMatch()) return path;
    return shellSingleQuote(path);
}

QByteArray twoSpaceJson(const QJsonObject& obj) {
    const QList<QByteArray> lines = QJsonDocument(obj).toJson(QJsonDocument::Indented).split('\n');
    QByteArray out;
    for (const QByteArray& line : lines) {
        int spaces = 0;
        while (spaces < line.size() && line[spaces] == ' ') ++spaces;
        out += QByteArray(spaces / 2, ' ') + line.mid(spaces) + '\n';
    }
    while (out.endsWith("\n\n")) out.chop(1);
    return out;
}

QString tomlString(QString value) {
    value.replace(QStringLiteral("\\"), QStringLiteral("\\\\")).replace(QStringLiteral("\""), QStringLiteral("\\\""));
    return QLatin1Char('"') + value + QLatin1Char('"');
}

void addClaudeHooks(QJsonObject& hooks, const QString& statusBin, const QString& telemetryBin) {
    const QString status = shellQuotedIfNeeded(statusBin);
    const QString telemetry = shellQuotedIfNeeded(telemetryBin);
    for (const StatusHook& h : sharedStatusHooks()) {
        addClaudeHook(hooks, QString::fromLatin1(h.event), status + QLatin1Char(' ') + QString::fromLatin1(h.state));
    }
    for (const StatusHook& h : claudeOnlyStatusHooks()) {
        addClaudeHook(hooks, QString::fromLatin1(h.event), status + QLatin1Char(' ') + QString::fromLatin1(h.state));
    }
    addClaudeHook(hooks, QStringLiteral("Stop"), telemetry);
    addClaudeHook(hooks, QStringLiteral("SessionStart"), telemetry);
    // The edit gate answers Claude's permission question with the desk's
    // verdict; 600 s is the human-review budget, written out so it's visible.
    addClaudeHook(hooks, QStringLiteral("PreToolUse"), status + QStringLiteral(" edit-gate"),
                  QStringLiteral("Edit|Write"), 600);
}

void addGrokHooks(QJsonObject& hooks, const QString& statusBin, const QString& telemetryBin) {
    const QString status = shellQuotedIfNeeded(statusBin);
    for (const StatusHook& h : grokStatusHooks())
        addClaudeHook(hooks, QString::fromLatin1(h.event), status + QLatin1Char(' ') + QString::fromLatin1(h.state) + QStringLiteral(" grok"));
    const QString telemetry = shellQuotedIfNeeded(telemetryBin) + QStringLiteral(" grok");
    addClaudeHook(hooks, QStringLiteral("Stop"), telemetry);
    addClaudeHook(hooks, QStringLiteral("SessionStart"), telemetry);
    // Put back when it was edited: the launchers count only this one.
    const QJsonObject gate = grokgate::group(status);
    QJsonArray groups;
    for (const QJsonValue& g : hooks.value(QStringLiteral("PreToolUse")).toArray()) {
        const QJsonArray inner = g.toObject().value(QStringLiteral("hooks")).toArray();
        const QString command = inner.first().toObject().value(QStringLiteral("command")).toString();
        const bool old = inner.size() == 1 && command.contains(QLatin1String("cortland-agent-status")) &&
                         command.endsWith(grokgate::kArguments);
        if (!old) groups.append(g);
    }
    groups.append(gate);
    hooks[QStringLiteral("PreToolUse")] = groups;
}

QByteArray claudeSettingsJson(const QString& helperDir) {
    QJsonObject hooks;
    addClaudeHooks(hooks, helperPath(helperDir, QStringLiteral("cortland-agent-status")),
                   helperPath(helperDir, QStringLiteral("cortland-telemetry")));
    QJsonObject settings;
    settings[QStringLiteral("hooks")] = hooks;
    return twoSpaceJson(settings);
}

QList<CommandHook> codexHooks(const QString& statusBin, const QString& telemetryBin) {
    const QString status = shellQuotedIfNeeded(statusBin);
    const QString telemetry = shellQuotedIfNeeded(telemetryBin);
    QList<CommandHook> out;
    // Codex deliberately has no edit gate: its PreToolUse hook can veto an
    // edit but not allow one (protocol §7.2).
    for (const StatusHook& h : sharedStatusHooks()) {
        out.append({QString::fromLatin1(h.event), status + QLatin1Char(' ') + QString::fromLatin1(h.state), {}, 0});
    }
    out.append({QStringLiteral("Stop"), telemetry + QStringLiteral(" codex"), {}, 0});
    return out;
}

QStringList codexConfigOverrideArgs(const QString& helperDir) {
    const QList<CommandHook> hooks = codexHooks(helperPath(helperDir, QStringLiteral("cortland-agent-status")),
                                                helperPath(helperDir, QStringLiteral("cortland-telemetry")));
    QStringList eventOrder;
    QHash<QString, QStringList> grouped;
    for (const CommandHook& h : hooks) {
        if (!grouped.contains(h.event)) eventOrder.append(h.event);
        grouped[h.event].append(
            QStringLiteral("{hooks=[{type=\"command\",command=%1}]}").arg(tomlString(h.command)));
    }

    QStringList args;
    args << QStringLiteral("-c") << QStringLiteral("features.hooks=true");
    for (const QString& event : eventOrder) {
        args << QStringLiteral("-c")
             << QStringLiteral("hooks.%1=[%2]").arg(event, grouped.value(event).join(QLatin1Char(',')));
    }
    return args;
}

QString codexHooksShellSnippet(const QString& helperDir) {
    const QStringList args = codexConfigOverrideArgs(helperDir);
    QString out = QStringLiteral("# Generated by Cortland from the shared agent hook table.\nset -- \\\n");
    for (const QString& arg : args) {
        out += QStringLiteral("  %1 \\\n").arg(shellSingleQuote(arg));
    }
    out += QStringLiteral("  \"$@\"\n");
    return out;
}

} // namespace agenthooks
