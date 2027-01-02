#pragma once

// Helpers shared by the sessionrecall*.cpp files. Not part of the API.

#include <QByteArray>
#include <QJsonObject>
#include <QString>
#include <QStringList>
#include <functional>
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

// `text`, if it reads as something the person asked for: not text put in front of
// a prompt, nor a slash command. Else empty.
QString askedFor(const QString& text);

// When a log line was written, or invalid when it doesn't say.
QDateTime lineTime(const QJsonObject& object);

// True for a line of an agy transcript (a step), whose shape is unlike
// Claude's and Codex's: a top-level `type` beside a `step_index`.
inline bool isAgyStep(const QJsonObject& object) { return object.contains(QLatin1String("step_index")); }

// True for a line of Grok's updates.jsonl: what happened is at `params.update`.
bool isGrokLine(const QJsonObject& object);

// Puts Grok's log back together: a message can be in several lines, and a tool
// call's title can change in a later one. Takes the lines one by one, from the
// log's start or `backwards` from its end.
class GrokTurns {
public:
    explicit GrokTurns(bool backwards = false) : m_backwards(backwards) {}
    void add(const QJsonObject& line);
    // Ends the message still open, when there are no more lines.
    void finish();
    // The whole messages and the tool calls so far, in the order read. Tool
    // calls are left out when reading backwards.
    QList<transcript::Turn> turns;
    // Whether the person sent anything, a picture alone included.
    bool prompted = false;

private:
    bool m_backwards;
    bool m_open = false;
    transcript::Role m_role = transcript::Role::User;
    std::optional<double> m_prompt;  // the open message's promptIndex
    QStringList m_pieces;            // in the order read
    QDateTime m_when;                // of its first line in the log
    QHash<QString, qsizetype> m_tools;  // toolCallId to its place in `turns`
};

// Whether a raw line of Grok's log can start, continue or end a message, told
// without parsing it: the others are mostly tool output.
bool mayMatterToGrokMessages(const QByteArray& line);

// A Grok log's messages, the last one first, until `handle` returns false. Reads
// back `byteBudget` bytes at most.
void forEachGrokMessageFromEnd(const QString& path, qint64 byteBudget,
                               const std::function<bool(const transcript::Turn&)>& handle);

} // namespace sessionrecall::detail
