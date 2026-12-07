#pragma once

// Helpers shared by the sessionrecall*.cpp files. Not part of the API.

#include <QByteArray>
#include <QJsonObject>
#include <QString>
#include <optional>

#include "sessionrecall.h"

namespace sessionrecall::detail {

// One jsonl line's bytes as a top-level object, or nullopt when the line is
// blank, malformed, or not an object.
std::optional<QJsonObject> jsonObject(const QByteArray& line);

// All whitespace runs to single spaces, ends stripped.
inline QString collapse(const QString& text) { return text.simplified(); }

// True for text an agent or tool injected in front of the real prompt: markup
// wrappers (<command-name>, <permissions instructions>), resumed-session
// banners, interruption notices. Checked on the collapsed text, case-sensitively.
bool isWrapper(const QString& collapsedText);

// The first `n` characters of `text`, never cutting a grapheme cluster (an
// emoji, a letter and its combining accent) in half, so a cut never leaves
// half a character behind. May return fewer than `n` code units.
QString leftGraphemes(const QString& text, qsizetype n);

// What the person typed in an agy USER_INPUT step: agy wraps it as
// <USER_REQUEST>…</USER_REQUEST> followed by metadata blocks, so this is the
// text between those tags, or the whole content when they're missing.
QString agyUserText(const QString& content);

// What the person typed, if this log line is their prompt, with its line breaks;
// else empty. Stricter than the title's rule: what Claude marks as its own
// (isMeta, a compaction summary, a subagent's sidechain) and slash commands
// aren't the person asking for something either.
QString typedPrompt(const QJsonObject& object, Agent agent);

// When a log line was written, or invalid when it doesn't say.
QDateTime lineTime(const QJsonObject& object);

// True for a line of an agy transcript (a step), whose shape is unlike
// Claude's and Codex's: a top-level `type` beside a `step_index`.
inline bool isAgyStep(const QJsonObject& object) { return object.contains(QLatin1String("step_index")); }

} // namespace sessionrecall::detail
