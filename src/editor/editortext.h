#pragma once

#include <QByteArray>
#include <QDateTime>
#include <QString>
#include <QStringList>
#include <optional>

// The built-in editor's text decisions, as plain functions so they are
// testable without a window: line editing (comment, indent), Send Selection
// to Agent's prompt, and reading and writing files. Ported from the Mac
// app's CodeTextView, EditorSelectionPrompt, and EditorViewController.
// Offsets are UTF-16 units into text whose line breaks are '\n'.

namespace lineops {

// A replacement of [start, end) with `text`, and the selection after it.
struct Edit {
    int start = 0;
    int end = 0;
    QString text;
    int selectionStart = 0;
    int selectionEnd = 0;
    bool operator==(const Edit&) const = default;
};

// The line-comment prefix for an extension, trailing space included ("// ").
QString commentPrefix(const QString& extension);

// Ctrl+/: comments every non-blank line the selection touches, or
// uncomments them when all already are. nullopt for only blank lines.
std::optional<Edit> toggleComment(const QString& text, int selStart, int selEnd, const QString& prefix);
// Ctrl+] / Ctrl+[: one indent level added to or taken from each line.
Edit reindent(const QString& text, int selStart, int selEnd, bool add, const QString& indent = "    ",
              int indentWidth = 4);
// Tab: an indent at the caret, or the lines indented when the selection
// spans a line break. Shift+Tab outdents.
Edit tab(const QString& text, int selStart, int selEnd, bool shift, const QString& indent = "    ",
         int indentWidth = 4);
// Enter: a line break carrying the current line's leading whitespace.
Edit newline(const QString& text, int selStart, int selEnd);

} // namespace lineops

namespace selectionprompt {

// 1-based, inclusive.
struct LineRange {
    int first = 1;
    int last = 1;
    bool operator==(const LineRange&) const = default;
};

constexpr int kMaxQuotedLines = 40;
inline const QString kUnsavedNote =
    QStringLiteral("The quoted code is from the unsaved editor buffer and may differ from the file on disk.");

// The 1-based line holding the character at `index`.
int lineNumber(const QString& text, int index);
// The whole lines a selection touches. One ending at column 0 of a line
// leaves that line out; an empty selection is the caret's line.
LineRange lineRange(const QString& text, int selStart, int selEnd);
// Lines `range.first..range.last` without line breaks; past the end, empty.
QStringList lines(const QString& text, LineRange range);
// The path relative to the repository root when the file is inside it,
// otherwise absolute, then ":line" or ":first-last".
QString reference(const QString& filePath, const QString& repositoryRoot, LineRange range);
// A backtick fence longer than any backtick run in the lines.
QString fence(const QStringList& lines);
// The prompt: instruction, reference, the quoted lines (at most 40), a note
// for lines left out, and one when the buffer has unsaved edits.
QString message(const QString& instruction, const QString& reference, const QStringList& lines, bool dirty);

} // namespace selectionprompt

namespace editorfile {

enum class Encoding { Utf8, Utf8Bom, Utf16LE, Utf16BE, Latin1 };

struct Contents {
    QString text;
    Encoding encoding = Encoding::Utf8;
    bool crlf = false;  // every line break was "\r\n"
};

constexpr qint64 kMaxFileSize = 10 * 1024 * 1024;

QString encodingName(Encoding encoding);
// Whether the bytes look binary: a NUL in the first 8 KB, outside UTF-16.
bool looksBinary(const QByteArray& bytes);
// Decodes, by BOM, else UTF-8 when it is valid, else Latin-1 (lossless for
// any bytes). CRLF files are read with '\n' and remembered as such.
Contents decode(const QByteArray& bytes);
QByteArray encode(const QString& text, Encoding encoding, bool crlf);
// Whether `encoding` can hold `text` (only Latin-1 can't hold everything).
bool canEncode(const QString& text, Encoding encoding);

// The file a write to `path` should land on: a symlink's final target, so
// an atomic replace keeps the link (dotfiles stowed from a repository).
QString writeTarget(const QString& path);
// What a file looked like when last read or written: modification time and
// size, through symlinks. Invalid for a missing file.
struct Stamp {
    QDateTime modified;
    qint64 size = -1;
    bool valid() const { return modified.isValid(); }
    bool operator==(const Stamp&) const = default;
};
Stamp stamp(const QString& path);
// Whether the file changed since `recorded`; nothing to compare when either
// side is missing.
bool changedSince(const Stamp& recorded, const Stamp& current);

// Writes atomically, keeping the file's permissions. Empty on success,
// otherwise the reason.
QString write(const QString& path, const QByteArray& bytes);

} // namespace editorfile
