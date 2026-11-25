#include "mergeconflicts.h"

namespace mergeconflict {
namespace {

QString labelAfterMarker(const QString& line) { return line.size() > 7 ? line.mid(7).trimmed() : QString(); }

Range unite(const QList<Range>& ranges) {
    if (ranges.isEmpty()) return {};
    return {ranges.first().start, ranges.last().end() - ranges.first().start};
}

} // namespace

QList<Conflict> conflicts(const QString& text) {
    QList<Conflict> result;
    // The block being parsed. section: 0 outside, 1 current (ours), 2 base
    // (3-way, ignored), 3 incoming.
    int section = 0;
    Conflict pending;
    QList<Range> currentLines, incomingLines;
    auto reset = [&] {
        section = 0;
        pending = Conflict{};
        currentLines.clear();
        incomingLines.clear();
    };

    int pos = 0;
    const int n = text.size();
    while (pos < n) {
        // One line: its content and its extent with the terminator (\n, \r\n, or \r).
        int contentEnd = pos;
        while (contentEnd < n && text[contentEnd] != '\n' && text[contentEnd] != '\r') ++contentEnd;
        int lineEnd = contentEnd;
        if (lineEnd < n) lineEnd += (text[lineEnd] == '\r' && lineEnd + 1 < n && text[lineEnd + 1] == '\n') ? 2 : 1;
        const Range content{pos, contentEnd - pos};
        const Range enclosing{pos, lineEnd - pos};
        const QString line = text.mid(pos, contentEnd - pos);

        if (line.startsWith(QStringLiteral("<<<<<<<"))) {
            // A new opener abandons any half-parsed block.
            reset();
            pending.openingMarker = content;
            pending.currentLabel = labelAfterMarker(line);
            section = 1;
        } else if (line.startsWith(QStringLiteral("|||||||")) && section == 1) {
            section = 2;
        } else if (line.startsWith(QStringLiteral("=======")) && (section == 1 || section == 2)) {
            pending.separatorMarker = content;
            section = 3;
        } else if (line.startsWith(QStringLiteral(">>>>>>>")) && section == 3) {
            pending.full = {pending.openingMarker.start, enclosing.end() - pending.openingMarker.start};
            pending.current = unite(currentLines);
            pending.incoming = unite(incomingLines);
            pending.closingMarker = content;
            pending.incomingLabel = labelAfterMarker(line);
            result << pending;
            reset();
        } else if (section == 1) {
            currentLines << enclosing;
        } else if (section == 3) {
            incomingLines << enclosing;
        }
        pos = lineEnd;
    }
    return result;
}

QString resolvedText(const Conflict& conflict, const QString& text, Resolution choice) {
    const QString current = text.mid(conflict.current.start, conflict.current.length);
    const QString incoming = text.mid(conflict.incoming.start, conflict.incoming.length);
    switch (choice) {
    case Resolution::Current: return conflict.current.length ? current : QString();
    case Resolution::Incoming: return conflict.incoming.length ? incoming : QString();
    case Resolution::Both:
        return (conflict.current.length ? current : QString()) + (conflict.incoming.length ? incoming : QString());
    }
    return {};
}

QString resolve(const QString& text, const Conflict& conflict, Resolution choice) {
    QString out = text;
    return out.replace(conflict.full.start, conflict.full.length, resolvedText(conflict, text, choice));
}

} // namespace mergeconflict
