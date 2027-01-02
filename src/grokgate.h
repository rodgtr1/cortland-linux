#pragma once

#include <QFile>
#include <QFileInfo>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QRegularExpression>
#include <QString>

// Cortland's edit gate in Grok's hooks, and whether Grok will run it. In ask
// mode the launchers turn Grok's own prompt for edits off (`--allow Edit`)
// only when this says the gate asks in its place (docs/protocol.md §7.6), so
// anything unclear counts as "not installed": Grok then asks by itself.
namespace grokgate {

// Delete is in no card: the gate hands it back to Grok. It has to be seen all
// the same, as `--allow Edit` covers the one tool of that name Grok has.
inline const QString kMatcher = QStringLiteral("Edit|Write|Delete");
constexpr int kTimeoutSeconds = 600;
inline const QString kArguments = QStringLiteral(" edit-gate grok");

// The PreToolUse group, as written to ~/.grok/hooks/cortland.json. `status` is
// cortland-agent-status as a shell command.
inline QJsonObject group(const QString& status) {
    return {{QStringLiteral("matcher"), kMatcher},
            {QStringLiteral("hooks"),
             QJsonArray{QJsonObject{{QStringLiteral("type"), QStringLiteral("command")},
                                    {QStringLiteral("command"), status + kArguments},
                                    {QStringLiteral("timeout"), kTimeoutSeconds},
                                    // A gate that crashes or is killed denies the edit.
                                    {QStringLiteral("failClosed"), true}}}}};
}

// Whether `path` is there and holds one of `words`, or can't be read.
inline bool mentions(const QString& path, const QStringList& words) {
    const QFileInfo info(path);
    if (!info.exists() && !info.isSymLink()) return false;
    QFile f(path);
    if (!f.open(QIODevice::ReadOnly)) return true;
    const QString text = QString::fromUtf8(f.readAll());
    for (const QString& word : words)
        if (text.contains(word)) return true;
    return false;
}

// `system` is where the machine's own policies are; a test's folder otherwise.
inline bool installed(const QString& home, const QString& system = QStringLiteral("/etc")) {
    const QString grok = home + QStringLiteral("/.grok");
    const QString other = qEnvironmentVariable("GROK_HOME");
    if (!other.isEmpty() && QFileInfo(other).canonicalFilePath() != QFileInfo(grok).canonicalFilePath()) return false;

    // Turned off in Grok's /hooks.
    if (mentions(grok + QStringLiteral("/disabled-hooks"), {QStringLiteral("cortland:pre_tool_use")})) return false;
    // An organization that lets only its own hooks run.
    for (const QString& policy : {system + QStringLiteral("/grok/requirements.toml"), system + QStringLiteral("/grok/managed_config.toml"),
                                  grok + QStringLiteral("/requirements.toml"), grok + QStringLiteral("/managed_config.toml"),
                                  system + QStringLiteral("/claude-code/managed-settings.json")})
        if (mentions(policy, {QStringLiteral("allow_managed_hooks_only"), QStringLiteral("allowManagedHooksOnly")})) return false;

    QFile f(grok + QStringLiteral("/hooks/cortland.json"));
    if (!f.open(QIODevice::ReadOnly)) return false;
    const QJsonArray groups = QJsonDocument::fromJson(f.readAll()).object()
                                  .value(QStringLiteral("hooks")).toObject().value(QStringLiteral("PreToolUse")).toArray();
    // The helper's path as agenthooks::shellQuotedIfNeeded writes it.
    static const QRegularExpression command(QStringLiteral("^(?:'(/[^']*)'|(/[A-Za-z0-9/._+\\-@%:,=]*)) edit-gate grok$"));
    for (const QJsonValue& v : groups) {
        const QString text = v.toObject().value(QStringLiteral("hooks")).toArray().first().toObject()
                                 .value(QStringLiteral("command")).toString();
        const QRegularExpressionMatch m = command.match(text);
        // Exactly as Cortland writes it: another matcher would miss edits.
        if (!m.hasMatch() || v.toObject() != group(text.chopped(kArguments.size()))) continue;
        const QFileInfo helper(m.captured(1).isEmpty() ? m.captured(2) : m.captured(1));
        if (helper.isFile() && helper.isExecutable()) return true;
    }
    return false;
}

}  // namespace grokgate
