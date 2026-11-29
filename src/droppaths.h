#pragma once

#include <QByteArray>
#include <QString>
#include <QStringList>

// Files and images arriving in a terminal pane, as on the Mac
// (TerminalDropPaths, ImagePasteStore): dropped files are typed as quoted
// paths, and an image with no file behind it (a screenshot on the
// clipboard, a picture dragged out of a browser) is saved as a PNG first
// and its path typed instead. Agents read the image from that path.
namespace droppaths {

// Single-quoted for a POSIX shell: `it's` → `'it'\''s'`.
QString quoted(const QString& path);
// Paths in order, quoted, one space apart, with a space after the last
// (as iTerm2 and Ghostty do) so a second drop is a separate argument.
QString typedText(const QStringList& paths);

// The folder pasted images go in, private to this user:
// $XDG_RUNTIME_DIR/cortland/pastes (else the cache folder).
QString pasteDirectory();
// Creates `directory` if needed and makes it owner-only; false if it can't,
// or it is a link or someone else's.
bool ensurePrivateDirectory(const QString& directory);
// Writes `png` there as paste-<8 hex>.png, a new file readable only by its
// owner in a folder only the owner can enter; the path, or empty on failure.
QString storePng(const QByteArray& png, const QString& directory = pasteDirectory());
// Deletes pastes older than `maxAgeSeconds` (a day by default), so they
// never pile up; run once at launch. Returns how many went.
int pruneOld(const QString& directory = pasteDirectory(), qint64 maxAgeSeconds = 24 * 60 * 60);

}  // namespace droppaths
