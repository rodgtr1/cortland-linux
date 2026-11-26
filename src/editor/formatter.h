#pragma once

#include <QList>
#include <QString>
#include <QStringList>

// Format Document for the built-in editor, as on the Mac. Cortland ships no
// formatter of its own: the buffer goes through the one the project already
// uses (Prettier, rustfmt, gofmt, ruff or black, swift-format), run from the
// file's folder so it finds the project's own config. Blocking functions;
// the editor calls them off the main thread.
namespace formatter {

struct Tool {
    QString name;  // looked up on the search path
    // Arguments that make it read stdin and write stdout; "{file}" stands
    // for the file's path, which picks the parser and finds the config.
    QStringList arguments;
    bool operator==(const Tool&) const = default;
};

struct Outcome {
    enum Kind { Formatted, NoFormatter, Failed } kind = Failed;
    QString text;        // the formatted text, or the failure message
    QStringList tools;   // NoFormatter: the tools that would have done it
};

// The formatters to try for an extension (lowercased), in order; empty
// when the editor has none for that file type.
QList<Tool> tools(const QString& extension);
// Where `tool` lives for the file at `filePath`: on `searchPath`, except
// that Prettier first looks in the nearest node_modules/.bin above the file
// (the project's pinned Prettier wins). Only Prettier: a cloned repository
// could otherwise ship its own `gofmt` and have it run on Format.
QString executable(const Tool& tool, const QString& filePath, const QString& searchPath);
// Runs the file's formatter over `text`.
Outcome format(const QString& text, const QString& filePath, const QString& searchPath);
// Whether Prettier would use only its built-in defaults for the file (no
// config anywhere above it). False when Prettier isn't the formatter.
bool prettierConfigMissing(const QString& filePath, const QString& searchPath);
// The PATH a login shell has, asked of $SHELL once; the app's own PATH when
// that fails. An app started from the launcher may lack ~/.cargo/bin and
// the like.
QString shellSearchPath();

// The smallest single replacement turning `oldText` into `newText`: the
// span between their common prefix and suffix, so the caret and scroll
// position stay put and undo is one small step.
struct MinimalEdit {
    int start = 0;
    int length = 0;
    QString replacement;
    bool operator==(const MinimalEdit&) const = default;
};
MinimalEdit minimalEdit(const QString& oldText, const QString& newText);
// Where a caret at `caret` lands after `edit`: before it unchanged, after it
// shifted, inside it clamped.
int caretAfter(const MinimalEdit& edit, int caret);

} // namespace formatter
