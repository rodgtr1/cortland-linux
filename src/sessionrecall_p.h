#pragma once

// Helpers shared by the sessionrecall*.cpp files. Not part of the API.

#include <QByteArray>
#include <QJsonObject>
#include <QString>
#include <optional>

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

} // namespace sessionrecall::detail
