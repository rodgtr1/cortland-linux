#pragma once

#include <QByteArray>
#include <QJsonObject>
#include <QList>
#include <QString>
#include <QStringList>

// Canonical hook definitions shared by AgentInstaller (local ~/.claude and
// ~/.codex installs) and shellintegration (per-launch remote-managed hook
// injection under ~/.local/share/cortland/remote/shell/agents/).
namespace agenthooks {

struct StatusHook {
    const char* event;
    const char* state;
};

struct CommandHook {
    QString event;
    QString command;
    QString matcher;
    int timeoutSeconds = 0;
};

// Shared status hooks for Claude Code and Codex (docs/protocol.md §7).
QList<StatusHook> sharedStatusHooks();
// Additional status hooks supported by Claude Code.
QList<StatusHook> claudeOnlyStatusHooks();

// Grok's, in ~/.grok/hooks/cortland.json (docs/protocol.md §7.6).
QList<StatusHook> grokStatusHooks();

QString shellQuotedIfNeeded(const QString& path);
QByteArray twoSpaceJson(const QJsonObject& obj);
QString tomlString(QString value);

// Appends all Cortland hooks for Claude Code into `hooks` (deduplicating by
// helper basename + arguments so existing installs at another path count).
void addClaudeHooks(QJsonObject& hooks, const QString& statusBin, const QString& telemetryBin);

// The same for Grok, whose hook files have the same shape.
void addGrokHooks(QJsonObject& hooks, const QString& statusBin, const QString& telemetryBin);

// Builds a standalone Claude Code `--settings` JSON document containing all
// Cortland hooks pointing at helpers in `helperDir`.
QByteArray claudeSettingsJson(const QString& helperDir);

// Returns the ordered Codex hook entries (status hooks + Stop telemetry).
QList<CommandHook> codexHooks(const QString& statusBin, const QString& telemetryBin);

// Builds the `-c key=value` argument pairs for Codex (features.hooks=true +
// one hooks.<Event>=[...] override per event, matching installCodex()).
QStringList codexConfigOverrideArgs(const QString& helperDir);

// Builds a POSIX sh snippet (`set -- -c ... "$@"`) sourced by the remote codex
// shim to prepend Codex's per-launch hook overrides safely.
QString codexHooksShellSnippet(const QString& helperDir);

} // namespace agenthooks
