#pragma once

#include <QJsonObject>
#include <QString>

// Grok (xAI's `grok`) also runs the hooks in Claude Code's settings, so
// Cortland's helpers can be called twice for one event: by Cortland's own Grok
// hooks, which pass `grok` as an extra argument, and by Claude's, which don't.
// Only the first speaks (docs/protocol.md §7.6).
namespace grokpayload {

// Grok names the event twice: hookEventName in snake_case ("pre_tool_use")
// beside hook_event_name, which has Claude's name for it. agy's hookEventName
// is "PreToolUse", and Claude Code and Codex send none.
inline bool is(const QJsonObject& payload) {
    const QString event = payload.value(QLatin1String("hookEventName")).toString();
    return !event.isEmpty() && event.front().isLower();
}

// Sent by a subagent: its own events come through the same hooks.
inline bool fromSubagent(const QJsonObject& payload) { return payload.contains(QLatin1String("subagentType")); }

}  // namespace grokpayload
