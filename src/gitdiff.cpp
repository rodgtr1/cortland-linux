#include "gitdiff.h"

#include "gitservice.h"

#include <QFileInfo>
#include <algorithm>

namespace gitdiff {
namespace {

// "@@ -oldStart,oldCount +newStart,newCount @@ section": the number after
// `sign`, and the count after its comma (1 when omitted, as git does).
bool parseRange(const QString& header, QChar sign, int& start, int& count) {
    const int at = header.indexOf(sign, 2);
    if (at < 0) return false;
    int i = at + 1;
    int value = 0;
    bool any = false;
    while (i < header.size() && header[i].isDigit()) {
        value = value * 10 + header[i].digitValue();
        ++i;
        any = true;
    }
    if (!any) return false;
    start = value;
    count = 1;
    if (i < header.size() && header[i] == ',') {
        ++i;
        int c = 0;
        while (i < header.size() && header[i].isDigit()) {
            c = c * 10 + header[i].digitValue();
            ++i;
        }
        count = c;
    }
    return true;
}

// The text git puts after a hunk header's closing @@, trimmed.
QString hunkSection(const QString& header) {
    if (header.size() <= 2) return {};
    // A combined diff's header is "@@@ ... @@@"; find the closer of the same width.
    int width = 0;
    while (width < header.size() && header[width] == '@') ++width;
    const int close = header.indexOf(QString(width, '@'), width);
    if (close < 0) return {};
    return header.mid(close + width).trimmed();
}

// The path in a ---/+++ line, without its a/ or b/ prefix; empty for /dev/null.
QString headerPath(const QString& rest) {
    QString p = rest;
    // git appends a tab after a path holding spaces in some versions.
    if (!p.startsWith('"')) {
        const int tab = p.indexOf('\t');
        if (tab >= 0) p.truncate(tab);
    }
    p = git::unquotePath(p);
    if (p == "/dev/null") return {};
    if (p.startsWith("a/") || p.startsWith("b/")) p = p.mid(2);
    return p;
}

// The a/ path of a `diff --git` header, when it can be split unambiguously.
QString oldPathFromHeader(const QString& line) {
    const QString rest = line.mid(QStringLiteral("diff --git ").size());
    if (rest.startsWith(QStringLiteral("\"a/"))) {
        const int close = [&] {
            for (int i = 1; i < rest.size(); ++i) {
                if (rest[i] == '\\') { ++i; continue; }
                if (rest[i] == '"') return i;
            }
            return -1;
        }();
        if (close > 0) return git::unquotePath(rest.left(close + 1)).mid(2);
    }
    if (rest.startsWith(QStringLiteral("a/"))) {
        const int b = rest.lastIndexOf(QStringLiteral(" b/"));
        if (b > 2) return rest.mid(2, b - 2);
    }
    return {};
}

bool isFileStart(const QString& line) {
    return line.startsWith(QStringLiteral("diff --git")) || line.startsWith(QStringLiteral("diff --cc "))
           || line.startsWith(QStringLiteral("diff --combined "));
}

} // namespace

QList<FileDiff> parse(const QString& unifiedDiff) {
    QList<FileDiff> files;
    QStringList lines = unifiedDiff.split('\n');
    if (!lines.isEmpty() && lines.last().isEmpty()) lines.removeLast();

    FileDiff* file = nullptr;
    Hunk* hunk = nullptr;
    int oldNo = 0, newNo = 0;
    auto finishFile = [&] {
        if (!file) return;
        if (file->path.isEmpty()) file->path = file->newPath.isEmpty() ? file->oldPath : file->newPath;
        if (file->change == FileDiff::Deleted && !file->oldPath.isEmpty()) file->path = file->oldPath;
    };

    for (const QString& line : lines) {
        if (isFileStart(line)) {
            finishFile();
            files.append(FileDiff{});
            file = &files.last();
            hunk = nullptr;
            if (line.startsWith(QStringLiteral("diff --git"))) {
                file->oldPath = oldPathFromHeader(line);
                file->newPath = git::pathFromDiffHeader(line).value_or(QString());
            } else {
                file->isCombined = true;
                file->path = git::unquotePath(line.section(' ', 2));
                file->oldPath = file->newPath = file->path;
            }
            continue;
        }
        if (!file) continue;  // anything before the first header

        if (line.startsWith(QStringLiteral("@@"))) {
            if (file->isCombined) continue;
            file->hunks.append(Hunk{});
            hunk = &file->hunks.last();
            parseRange(line, '-', hunk->oldStart, hunk->oldCount);
            parseRange(line, '+', hunk->newStart, hunk->newCount);
            hunk->section = hunkSection(line);
            oldNo = hunk->oldStart;
            newNo = hunk->newStart;
            continue;
        }

        if (!hunk) {
            // Metadata between the header and the first hunk.
            if (line.startsWith(QStringLiteral("old mode "))) file->oldMode = line.mid(9).trimmed();
            else if (line.startsWith(QStringLiteral("new mode "))) file->newMode = line.mid(9).trimmed();
            else if (line.startsWith(QStringLiteral("new file mode "))) {
                file->change = FileDiff::Added;
                file->newMode = line.mid(14).trimmed();
            } else if (line.startsWith(QStringLiteral("deleted file mode "))) {
                file->change = FileDiff::Deleted;
                file->oldMode = line.mid(18).trimmed();
            } else if (line == QStringLiteral("new file")) {
                file->change = FileDiff::Added;  // GitService's synthetic untracked patch
            } else if (line == QStringLiteral("conflict")) {
                file->isConflict = true;
            } else if (line.startsWith(QStringLiteral("similarity index "))) {
                file->similarity = line.mid(17).chopped(1).toInt();
            } else if (line.startsWith(QStringLiteral("rename from "))) {
                file->change = FileDiff::Renamed;
                file->oldPath = git::unquotePath(line.mid(12));
            } else if (line.startsWith(QStringLiteral("rename to "))) {
                file->change = FileDiff::Renamed;
                file->newPath = git::unquotePath(line.mid(10));
            } else if (line.startsWith(QStringLiteral("copy from "))) {
                file->change = FileDiff::Copied;
                file->oldPath = git::unquotePath(line.mid(10));
            } else if (line.startsWith(QStringLiteral("copy to "))) {
                file->change = FileDiff::Copied;
                file->newPath = git::unquotePath(line.mid(8));
            } else if (line.startsWith(QStringLiteral("index "))) {
                // "index abc..def 100644": the mode of an unchanged-mode file.
                const QString mode = line.section(' ', 2, 2);
                if (!mode.isEmpty() && file->oldMode.isEmpty() && file->newMode.isEmpty()) file->oldMode = file->newMode = mode;
            } else if (line.startsWith(QStringLiteral("Binary files ")) || line == QStringLiteral("GIT binary patch")) {
                file->isBinary = true;
            } else if (line.startsWith(QStringLiteral("--- "))) {
                const QString p = headerPath(line.mid(4));
                if (p.isEmpty()) file->change = FileDiff::Added;
                else if (file->oldPath.isEmpty()) file->oldPath = p;
            } else if (line.startsWith(QStringLiteral("+++ "))) {
                const QString p = headerPath(line.mid(4));
                if (p.isEmpty()) file->change = FileDiff::Deleted;
                else file->newPath = p;
            }
            continue;
        }

        if (line.startsWith('\\')) {
            if (!hunk->lines.isEmpty()) hunk->lines.last().noNewlineAtEnd = true;
            continue;
        }
        Line l;
        if (line.startsWith('+')) {
            l.kind = Line::Added;
            l.newNumber = newNo++;
            ++file->added;
        } else if (line.startsWith('-')) {
            l.kind = Line::Removed;
            l.oldNumber = oldNo++;
            ++file->removed;
        } else {
            l.kind = Line::Context;
            l.oldNumber = oldNo++;
            l.newNumber = newNo++;
        }
        l.text = (line.startsWith('+') || line.startsWith('-') || line.startsWith(' ')) ? line.mid(1) : line;
        hunk->lines.append(l);
    }
    finishFile();
    // An added file's "a/" side names nothing real.
    for (FileDiff& f : files) {
        if (f.change == FileDiff::Added) f.oldPath.clear();
        if (f.change == FileDiff::Deleted) f.newPath.clear();
        if (f.path.isEmpty()) f.path = f.newPath.isEmpty() ? f.oldPath : f.newPath;
    }
    return files;
}

Totals totals(const QList<FileDiff>& files) {
    Totals t;
    t.files = files.size();
    for (const FileDiff& f : files) {
        t.added += f.added;
        t.removed += f.removed;
    }
    return t;
}

Counts changeCounts(const QString& diff) {
    Counts c;
    bool inside = false;
    for (const QString& line : diff.split('\n')) {
        if (line.startsWith(QStringLiteral("diff --git"))) inside = false;
        else if (line.startsWith(QStringLiteral("@@"))) inside = true;
        else if (inside && line.startsWith('+')) ++c.added;
        else if (inside && line.startsWith('-')) ++c.removed;
    }
    return c;
}

Intraline intralineDifference(const QString& oldLine, const QString& newLine) {
    if (oldLine.isEmpty() || newLine.isEmpty()) return {};
    const int minCount = std::min(oldLine.size(), newLine.size());
    int prefix = 0;
    while (prefix < minCount && oldLine[prefix] == newLine[prefix]) ++prefix;
    int suffix = 0;
    while (suffix < minCount - prefix && oldLine[oldLine.size() - 1 - suffix] == newLine[newLine.size() - 1 - suffix])
        ++suffix;
    const int oldLength = oldLine.size() - prefix - suffix;
    const int newLength = newLine.size() - prefix - suffix;
    // When most of the line changed, whole-line tinting reads better than a
    // giant emphasis blob.
    const int longest = std::max(oldLine.size(), newLine.size());
    if (std::max(oldLength, newLength) > int(double(longest) * 0.7)) return {};
    Intraline r;
    if (oldLength > 0) r.oldRange = std::make_pair(prefix, oldLength);
    if (newLength > 0) r.newRange = std::make_pair(prefix, newLength);
    return r;
}

Rows rows(const QString& diff, int limit) {
    Rows out;
    QStringList lines = diff.split('\n');
    if (!lines.isEmpty() && lines.last().isEmpty()) lines.removeLast();

    int newNo = 0, oldNo = 0;
    bool insideHunk = false, renderedAnyHunk = false, conflictMode = false;
    Row::ConflictPart section = Row::NotConflict;
    int& count = out.total;
    auto fits = [&] { return limit < 0 || count < limit; };

    int index = 0;
    while (index < lines.size()) {
        const QString& line = lines[index];

        if (isFileStart(line)) {
            insideHunk = false;
            conflictMode = false;
            section = Row::NotConflict;
            ++index;
            continue;
        }

        if (line.startsWith(QStringLiteral("@@"))) {
            int s = 0, c = 0;
            if (parseRange(line, '+', s, c)) newNo = s;
            if (parseRange(line, '-', s, c)) oldNo = s;
            const QString header = hunkSection(line);
            if (!header.isEmpty()) {
                if (fits()) out.rows.append(Row{Row::HunkHeader, 0, 0, header});
                ++count;
            } else if (renderedAnyHunk) {
                if (fits()) out.rows.append(Row{Row::Separator, 0, 0, QStringLiteral("⋯")});
                ++count;
            }
            insideHunk = true;
            renderedAnyHunk = true;
            ++index;
            continue;
        }

        if (!insideHunk) {
            // Metadata; a bare "conflict" line flags the synthetic conflict view.
            if (line == QStringLiteral("conflict")) conflictMode = true;
            ++index;
            continue;
        }

        if (line.startsWith('-') || line.startsWith('+')) {
            QStringList removed, added;
            while (index < lines.size() && lines[index].startsWith('-')) removed << lines[index++].mid(1);
            while (index < lines.size() && lines[index].startsWith('+')) added << lines[index++].mid(1);
            const int pairs = std::min(removed.size(), added.size());
            const int rowLimit = limit < 0 ? -1 : std::max(0, limit - count);
            auto rowFits = [&](int row) { return rowLimit < 0 || row < rowLimit; };
            // Removed lines first (the "before" block), emphasized against
            // their paired replacement.
            for (int i = 0; i < removed.size(); ++i) {
                if (rowFits(i)) {
                    Row r{Row::Removed, 0, oldNo, removed[i]};
                    if (i < pairs)
                        if (auto range = intralineDifference(removed[i], added[i]).oldRange) {
                            r.emphasisStart = range->first;
                            r.emphasisLength = range->second;
                        }
                    out.rows.append(r);
                }
                ++oldNo;
            }
            for (int i = 0; i < added.size(); ++i) {
                // Rows past the limit are skipped; numbers still advance.
                if (rowFits(removed.size() + i)) {
                    Row r{Row::Added, newNo, 0, added[i]};
                    if (i < pairs)
                        if (auto range = intralineDifference(removed[i], added[i]).newRange) {
                            r.emphasisStart = range->first;
                            r.emphasisLength = range->second;
                        }
                    out.rows.append(r);
                }
                ++newNo;
            }
            count += removed.size() + added.size();
            continue;
        }

        if (line.startsWith('\\')) {
            ++index;  // "\ No newline at end of file"
            continue;
        }

        // A context line (leading space in unified format).
        if (fits()) {
            Row r{Row::Context, newNo, oldNo, line.startsWith(' ') ? line.mid(1) : line};
            if (conflictMode) {
                const QString& t = r.text;
                bool marker = false;
                if (t.startsWith(QStringLiteral("<<<<<<<"))) {
                    section = Row::Ours;
                    marker = true;
                } else if (t.startsWith(QStringLiteral("|||||||")) && section == Row::Ours) {
                    section = Row::Base;
                    marker = true;
                } else if (t.startsWith(QStringLiteral("=======")) && (section == Row::Ours || section == Row::Base)) {
                    section = Row::Theirs;
                    marker = true;
                } else if (t.startsWith(QStringLiteral(">>>>>>>")) && section == Row::Theirs) {
                    section = Row::NotConflict;
                    marker = true;
                }
                r.conflict = marker ? Row::Marker : section;
            }
            out.rows.append(r);
        }
        ++count;
        ++newNo;
        ++oldNo;
        ++index;
    }
    return out;
}

QList<std::pair<int, int>> changeBlocks(const QList<Row>& rows) {
    QList<std::pair<int, int>> blocks;
    int start = -1;
    for (int i = 0; i < rows.size(); ++i) {
        if (rows[i].isChange()) {
            if (start < 0) start = i;
        } else if (start >= 0) {
            blocks << std::make_pair(start, i);
            start = -1;
        }
    }
    if (start >= 0) blocks << std::make_pair(start, int(rows.size()));
    return blocks;
}

RenderedLines renderedDiffLines(int totalLines, bool fullyShown, int cap) {
    if (fullyShown || totalLines <= cap) return {totalLines, 0};
    return {cap, totalLines - cap};
}

const QSet<QString>& lockfileNames() {
    static const QSet<QString> names{"package-lock.json", "yarn.lock",    "pnpm-lock.yaml", "bun.lock",
                                     "bun.lockb",         "Package.resolved", "Cargo.lock", "Gemfile.lock",
                                     "Podfile.lock",      "poetry.lock",  "uv.lock",        "composer.lock",
                                     "go.sum"};
    return names;
}

bool startsCollapsed(const QString& relativePath, int changedLines) {
    return lockfileNames().contains(relativePath.mid(relativePath.lastIndexOf('/') + 1)) || changedLines > kLargeDiffLineCount;
}

QString totalText(int fileCount, int added, int removed) {
    return QStringLiteral("%1, +%2 -%3")
        .arg(fileCount == 1 ? QStringLiteral("1 file") : QStringLiteral("%1 files").arg(fileCount))
        .arg(added)
        .arg(removed);
}

} // namespace gitdiff
