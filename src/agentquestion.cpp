#include "agentquestion.h"

#include <QStringList>
#include <algorithm>

namespace agentquestion {

namespace {

bool isBoxDrawing(QChar c) {
    const ushort u = c.unicode();
    return u >= 0x2500 && u <= 0x257F;
}

bool isHorizontalRule(QChar c) {
    const ushort u = c.unicode();
    return u == 0x2500 || u == 0x2501 || u == 0x2550 ||  // ─ ━ ═
           u == 0x2504 || u == 0x2505 || u == 0x2508 || u == 0x2509;
}

bool isCursorGlyph(QChar c) {
    const ushort u = c.unicode();
    return u == 0x276F || u == 0x203A || u == '>';  // ❯ › >
}

struct ScreenLine {
    QString text;
    bool horizontalBorder = false;
};

ScreenLine cleanLine(QString line) {
    if (line.endsWith(QLatin1Char('\r'))) line.chop(1);
    line = line.trimmed();
    if (line.isEmpty()) return {};

    bool onlyBorders = true;
    int ruleChars = 0;
    for (QChar c : line) {
        if (isHorizontalRule(c)) ++ruleChars;
        if (!c.isSpace() && !isBoxDrawing(c)) {
            onlyBorders = false;
            break;
        }
    }
    if (onlyBorders) return {{}, ruleChars >= 3};

    qsizetype start = 0;
    while (start < line.size() && (isBoxDrawing(line[start]) || line[start].isSpace())) ++start;
    qsizetype end = line.size();
    while (end > start && (isBoxDrawing(line[end - 1]) || line[end - 1].isSpace())) --end;
    return {line.mid(start, end - start).trimmed(), false};
}

struct ParsedChoice {
    int number = 0;
    bool hasCursor = false;
    QString label;
};

std::optional<ParsedChoice> parseChoiceLine(const QString& line) {
    if (line.isEmpty()) return std::nullopt;
    qsizetype i = 0;
    bool hasCursor = false;
    if (isCursorGlyph(line[i])) {
        hasCursor = true;
        ++i;
        while (i < line.size() && line[i].isSpace()) ++i;
    }
    if (i + 2 >= line.size()) return std::nullopt;
    const QChar digit = line[i];
    if (digit < QLatin1Char('1') || digit > QLatin1Char('9')) return std::nullopt;
    if (line[i + 1] != QLatin1Char('.')) return std::nullopt;
    if (!line[i + 2].isSpace()) return std::nullopt;
    const QString label = line.mid(i + 2).trimmed();
    if (label.isEmpty()) return std::nullopt;
    return ParsedChoice{digit.unicode() - '0', hasCursor, label};
}

// Collapses consecutive blank lines to one, trims leading/trailing blanks, and
// keeps at most `maxLines` lines.
QString formatDetail(const QStringList& raw, qsizetype maxLines) {
    QStringList out;
    bool prevBlank = true;
    for (const QString& s : raw) {
        if (s.isEmpty()) {
            if (!prevBlank) {
                out << QString();
                prevBlank = true;
            }
            continue;
        }
        out << s;
        prevBlank = false;
    }
    while (!out.isEmpty() && out.last().isEmpty()) out.removeLast();
    if (out.size() > maxLines) {
        out = out.mid(0, maxLines);
        while (!out.isEmpty() && out.last().isEmpty()) out.removeLast();
    }
    return out.join(QLatin1Char('\n')).trimmed();
}

} // namespace

std::optional<Question> parse(const QString& visibleText) {
    if (visibleText.isEmpty()) return std::nullopt;

    const QStringList rawLines = visibleText.split(QLatin1Char('\n'));
    QList<ScreenLine> lines;
    lines.reserve(rawLines.size());
    for (const QString& raw : rawLines) lines << cleanLine(raw);

    QList<std::optional<ParsedChoice>> parsed;
    parsed.reserve(lines.size());
    for (const ScreenLine& line : lines) parsed << parseChoiceLine(line.text);

    constexpr qsizetype kMaxFooterLines = 6;
    qsizetype bestStart = -1;
    qsizetype bestEnd = -1;

    for (qsizetype i = 0; i < parsed.size(); ++i) {
        if (!parsed[i] || parsed[i]->number != 1) continue;
        qsizetype j = i + 1;
        while (j < parsed.size() && parsed[j] && parsed[j]->number == (j - i) + 1) ++j;
        if (j - i >= 2) {
            int cursors = 0;
            for (qsizetype k = i; k < j; ++k)
                if (parsed[k]->hasCursor) ++cursors;
            qsizetype nonEmptyBelow = 0;
            for (qsizetype k = j; k < lines.size(); ++k)
                if (!lines[k].text.isEmpty()) ++nonEmptyBelow;
            if (cursors == 1 && nonEmptyBelow <= kMaxFooterLines) {
                bestStart = i;
                bestEnd = j;
            }
        }
        i = j - 1;
    }

    if (bestStart < 0) return std::nullopt;

    // Must have non-empty prompt content above the choice block (within 3 blank lines).
    qsizetype lastContent = bestStart - 1;
    qsizetype blankGap = 0;
    while (lastContent >= 0 && !lines[lastContent].horizontalBorder && lines[lastContent].text.isEmpty()) {
        --lastContent;
        ++blankGap;
    }
    if (lastContent < 0 || lines[lastContent].horizontalBorder || blankGap > 3) return std::nullopt;

    constexpr qsizetype kMaxPromptLines = 6;
    constexpr qsizetype kMaxDetailLines = 12;

    // Search upward from `lastContent` (stopping at a horizontal border or after
    // kMaxDetailLines + 2 lines) for the nearest question line ending in '?'.
    qsizetype qEnd = -1;
    for (qsizetype k = lastContent; k >= 0 && (lastContent - k) <= kMaxDetailLines + 2; --k) {
        if (lines[k].horizontalBorder) break;
        if (lines[k].text.endsWith(QLatin1Char('?'))) {
            qEnd = k;
            break;
        }
    }

    QString questionText;
    QString detailText;

    if (qEnd >= 0) {
        // Collect the contiguous non-empty question paragraph ending at qEnd.
        QStringList qLines;
        qsizetype qStart = qEnd;
        while (qStart >= 0 && !lines[qStart].horizontalBorder && !lines[qStart].text.isEmpty() &&
               qLines.size() < kMaxPromptLines) {
            qLines << lines[qStart].text;
            --qStart;
        }
        ++qStart;
        std::reverse(qLines.begin(), qLines.end());
        questionText = qLines.join(QLatin1Char('\n')).trimmed();

        // Check for detail between the question and the choices (Codex layout).
        QStringList between;
        for (qsizetype k = qEnd + 1; k < bestStart; ++k) {
            if (lines[k].horizontalBorder) break;
            between << lines[k].text;
        }
        detailText = formatDetail(between, kMaxDetailLines);

        // If the question sits directly on the choices (Claude Code layout),
        // collect the context block above the question, stopping at a horizontal
        // border, a double blank gap, or after kMaxDetailLines lines.
        if (detailText.isEmpty()) {
            qsizetype d = qStart - 1;
            qsizetype leadBlank = 0;
            while (d >= 0 && !lines[d].horizontalBorder && lines[d].text.isEmpty()) {
                --d;
                ++leadBlank;
            }
            if (d >= 0 && !lines[d].horizontalBorder && leadBlank <= 2) {
                QStringList above;
                bool prevBlank = false;
                for (; d >= 0; --d) {
                    if (lines[d].horizontalBorder) break;
                    if (lines[d].text.isEmpty()) {
                        if (!prevBlank && above.size() < kMaxDetailLines) above << QString();
                        prevBlank = true;
                        continue;
                    }
                    prevBlank = false;
                    if (above.size() >= kMaxDetailLines) break;
                    above << lines[d].text;
                }
                while (!above.isEmpty() && above.last().isEmpty()) above.removeLast();
                std::reverse(above.begin(), above.end());
                detailText = formatDetail(above, kMaxDetailLines);
            }
        }
    } else {
        // Fallback when the prompt above the choices doesn't end with '?': take
        // only the nearest contiguous non-empty paragraph as text, no detail.
        QStringList promptLines;
        for (qsizetype k = lastContent;
             k >= 0 && !lines[k].horizontalBorder && !lines[k].text.isEmpty() && promptLines.size() < kMaxPromptLines;
             --k) {
            promptLines << lines[k].text;
        }
        std::reverse(promptLines.begin(), promptLines.end());
        questionText = promptLines.join(QLatin1Char('\n')).trimmed();
    }

    if (questionText.isEmpty()) return std::nullopt;

    Question q;
    q.text = questionText;
    q.detail = detailText;
    q.choices.reserve(bestEnd - bestStart);
    for (qsizetype m = bestStart; m < bestEnd; ++m)
        q.choices.append({QString::number(parsed[m]->number), parsed[m]->label});
    return q;
}

} // namespace agentquestion
