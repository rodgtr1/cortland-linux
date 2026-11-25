#pragma once

#include <QList>
#include <QString>

// Conflict blocks in a file's text, for the changes pane's per-conflict
// "Accept Current / Incoming / Both" actions. Ported from the Mac app's
// MergeConflictParser. Offsets are QString (UTF-16) indices, so they apply
// directly to the text they were found in.
namespace mergeconflict {

struct Range {
    int start = 0;
    int length = 0;
    int end() const { return start + length; }
    bool operator==(const Range&) const = default;
};

struct Conflict {
    // From the start of the <<<<<<< line through the end of the >>>>>>> line,
    // that line's newline included.
    Range full;
    // Ours: between <<<<<<< and ======= (or ||||||| in a 3-way conflict),
    // newlines included. Length 0 when that side is empty.
    Range current;
    // Theirs: between ======= and >>>>>>>.
    Range incoming;
    // The marker lines themselves, without their newlines.
    Range openingMarker;
    Range separatorMarker;
    Range closingMarker;
    QString currentLabel;   // text after <<<<<<<, e.g. "HEAD"
    QString incomingLabel;  // text after >>>>>>>, e.g. "703c621 (main)"
};

enum class Resolution { Current, Incoming, Both };

// Scans `text` for complete conflict blocks; an unterminated block is
// ignored, so a stray <<<<<<< in a string literal never half-matches.
QList<Conflict> conflicts(const QString& text);

// What replaces `conflict.full` for a choice. The sides keep their trailing
// newlines, so "both" keeps each on its own lines and the file stays intact.
QString resolvedText(const Conflict& conflict, const QString& text, Resolution choice);

// `text` with that conflict resolved.
QString resolve(const QString& text, const Conflict& conflict, Resolution choice);

} // namespace mergeconflict
