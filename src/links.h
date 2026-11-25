#pragma once

#include <QString>

#include <functional>
#include <optional>

// What Ctrl+click does with the text under the pointer in a terminal pane,
// ported from the Mac app's TerminalLinkNormalizer: open a file in the
// editor, hand a URL to the browser, or nothing at all.
namespace links {

struct Target {
    enum Kind { File, Url };
    Kind kind = File;
    // File: an absolute, cleaned path, and the `:line[:column]` it was
    // printed with (0 when there was none).
    QString path;
    int line = 0;
    int column = 0;
    // Url: what to open.
    QString url;
    bool operator==(const Target&) const = default;
};

// The run of path-or-URL characters around `offset` in `text`: bounded by
// whitespace, quotes, and brackets, with prose punctuation trimmed off its
// end. Empty when `offset` sits on a boundary.
QString tokenAt(const QString& text, int offset);

// The one decision behind a clicked token. Files win over URLs: when a
// file by that name exists (relative to `cwd`, `~`, absolute, or a
// file:// URL) the click meant the file. A `:line[:column]` suffix comes
// off only when the path without it exists, so a name ending in `:12`
// still opens. Then http(s) URLs, schemeless ones whose first segment
// reads as a hostname (promoted to https), and other real schemes
// (mailto:, ssh://). Anything else is nothing.
std::optional<Target> target(const QString& raw, const QString& cwd,
                             const std::function<bool(const QString&)>& isFile);

// Tries the clicked token, then narrower readings of it: split at `=` and
// `,` (`--out=src/a.c`), and without git's `a/`/`b/` diff prefixes.
std::optional<Target> targetAt(const QString& text, int offset, const QString& cwd,
                               const std::function<bool(const QString&)>& isFile);

// Whether `url` opens without asking: web and mail links only. Program
// output picks the link, so anything else is confirmed first.
bool opensWithoutConfirmation(const QString& url);

// A regular file that exists (not a folder).
bool isRegularFile(const QString& path);

}  // namespace links
