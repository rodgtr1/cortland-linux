#include "headlessvt.h"

#include "daemonprotocol.h"
#include "streamscanner.h"

#include <QStringList>
#include <ghostty/vt.h>

#include <algorithm>
#include <vector>

namespace cortlandd {
namespace headlessvt {
namespace {

QString lastLines(const QString& text, int lines) {
    if (lines <= 0) return text;
    QStringList rows = text.split(QLatin1Char('\n'));
    if (rows.size() > lines) rows = rows.mid(rows.size() - lines);
    return rows.join(QLatin1Char('\n'));
}

QString dropTrailingBlank(QString s) {
    while (!s.isEmpty() && (s.endsWith(QLatin1Char('\n')) || s.endsWith(QLatin1Char(' ')))) s.chop(1);
    return s;
}

struct RenderedTerm {
    GhosttyTerminal term = nullptr;

    RenderedTerm(const QByteArray& replay, int cols, int rows) {
        const uint16_t c = uint16_t(std::clamp(cols > 0 ? cols : 80, 1, 500));
        const uint16_t r = uint16_t(std::clamp(rows > 0 ? rows : 24, 1, 500));
        if (ghostty_terminal_new(nullptr, &term, c, r) != GHOSTTY_SUCCESS) {
            term = nullptr;
            return;
        }
        feed(replay);
    }
    RenderedTerm(const RenderedTerm&) = delete;
    RenderedTerm& operator=(const RenderedTerm&) = delete;

    void feed(const QByteArray& data) {
        if (!term || data.isEmpty()) return;
        ghostty_terminal_vt_write(term, reinterpret_cast<const uint8_t*>(data.constData()), size_t(data.size()));
    }

    ~RenderedTerm() {
        if (term) ghostty_terminal_free(term);
    }

    bool alternateScreen() const {
        if (!term) return false;
        GhosttyTerminalScreen active = GHOSTTY_TERMINAL_SCREEN_PRIMARY;
        if (ghostty_terminal_get(term, GHOSTTY_TERMINAL_DATA_ACTIVE_SCREEN, &active) != GHOSTTY_SUCCESS) return false;
        return active == GHOSTTY_TERMINAL_SCREEN_ALTERNATE;
    }

    QString screenText() const {
        if (!term) return {};
        GhosttyFormatter formatter = nullptr;
        if (ghostty_formatter_terminal_new(nullptr, &formatter, term) != GHOSTTY_SUCCESS) return {};
        GhosttyFormatterFormat plain = GHOSTTY_FORMATTER_FORMAT_PLAIN;
        ghostty_formatter_set(formatter, GHOSTTY_FORMATTER_OPT_EMIT, &plain);
        bool trim = true;
        ghostty_formatter_set(formatter, GHOSTTY_FORMATTER_OPT_TRIM, &trim);
        uint8_t* buf = nullptr;
        size_t len = 0;
        QString out;
        if (ghostty_formatter_format_alloc(formatter, nullptr, &buf, &len) == GHOSTTY_SUCCESS) {
            out = QString::fromUtf8(reinterpret_cast<const char*>(buf), qsizetype(len));
            ghostty_free(nullptr, buf, len);
        }
        ghostty_formatter_free(formatter);
        return dropTrailingBlank(out);
    }

    QStringList visibleLines() const {
        if (!term) return {};
        GhosttyRenderState state = nullptr;
        GhosttyRenderStateRowIterator rowIt = nullptr;
        GhosttyRenderStateRowCells cellIt = nullptr;
        if (ghostty_render_state_new(nullptr, &state) != GHOSTTY_SUCCESS) return {};
        ghostty_render_state_row_iterator_new(nullptr, &rowIt);
        ghostty_render_state_row_cells_new(nullptr, &cellIt);

        QStringList lines;
        if (ghostty_render_state_update(state, term) == GHOSTTY_SUCCESS) {
            GhosttyRenderStateCursor cursor = GHOSTTY_INIT_SIZED(GhosttyRenderStateCursor);
            ghostty_render_state_get(state, GHOSTTY_RENDER_STATE_DATA_CURSOR, &cursor);
            uint16_t cols = 0, rows = 0;
            ghostty_render_state_get(state, GHOSTTY_RENDER_STATE_DATA_COLS, &cols);
            ghostty_render_state_get(state, GHOSTTY_RENDER_STATE_DATA_ROWS, &rows);

            ghostty_render_state_get(state, GHOSTTY_RENDER_STATE_DATA_ROW_ITERATOR, &rowIt);
            int y = 0;
            uint32_t cps[16];
            while (ghostty_render_state_row_iterator_next(rowIt) && y < rows) {
                struct CellInfo {
                    QString text;
                    bool spacer = false;
                    bool faint = false;
                };
                std::vector<CellInfo> cells;
                cells.reserve(cols);
                ghostty_render_state_row_get(rowIt, GHOSTTY_RENDER_STATE_ROW_DATA_CELLS, &cellIt);
                int x = 0;
                while (ghostty_render_state_row_cells_next(cellIt) && x < cols) {
                    CellInfo info;
                    GhosttyCell raw = 0;
                    ghostty_render_state_row_cells_get(cellIt, GHOSTTY_RENDER_STATE_ROW_CELLS_DATA_RAW, &raw);
                    GhosttyCellWide wide = GHOSTTY_CELL_WIDE_NARROW;
                    ghostty_cell_get(raw, GHOSTTY_CELL_DATA_WIDE, &wide);
                    info.spacer = (wide == GHOSTTY_CELL_WIDE_SPACER_TAIL || wide == GHOSTTY_CELL_WIDE_SPACER_HEAD);

                    uint32_t len = 0;
                    ghostty_render_state_row_cells_get(cellIt, GHOSTTY_RENDER_STATE_ROW_CELLS_DATA_GRAPHEMES_LEN, &len);
                    if (len > 0) {
                        GhosttyCodepointBuffer g{cps, 16, 0};
                        ghostty_render_state_row_cells_get(cellIt, GHOSTTY_RENDER_STATE_ROW_CELLS_DATA_GRAPHEMES_BUF,
                                                           &g);
                        const size_t n = std::min(g.len, g.cap);
                        info.text = QString::fromUcs4(reinterpret_cast<const char32_t*>(cps), qsizetype(n));
                    }

                    bool styled = false;
                    ghostty_render_state_row_cells_get(cellIt, GHOSTTY_RENDER_STATE_ROW_CELLS_DATA_HAS_STYLING,
                                                       &styled);
                    if (styled) {
                        GhosttyStyle style{};
                        ghostty_render_state_row_cells_get(cellIt, GHOSTTY_RENDER_STATE_ROW_CELLS_DATA_STYLE, &style);
                        info.faint = (style.flags & GHOSTTY_STYLE_FLAG_FAINT) != 0;
                    }
                    cells.push_back(std::move(info));
                    ++x;
                }

                int ghostStart = -1;
                if (cursor.visible && cursor.viewport_has_value && y == int(cursor.viewport_y)) {
                    int cx = int(cursor.viewport_x);
                    while (cx < int(cells.size()) && cells[size_t(cx)].text.isEmpty()) ++cx;
                    if (cx < int(cells.size()) && cells[size_t(cx)].faint) {
                        bool allFaint = true;
                        for (int k = cx; k < int(cells.size()); ++k) {
                            if (!cells[size_t(k)].text.isEmpty() && !cells[size_t(k)].faint) {
                                allFaint = false;
                                break;
                            }
                        }
                        if (allFaint) ghostStart = cx;
                    }
                }

                QString line, ghost;
                for (int cx = 0; cx < int(cells.size()); ++cx) {
                    const CellInfo& c = cells[size_t(cx)];
                    if (c.spacer) continue;
                    const QString t = c.text.isEmpty() ? QStringLiteral(" ") : c.text;
                    if (ghostStart >= 0 && cx >= ghostStart) ghost += t;
                    else line += t;
                }
                while (ghost.endsWith(QLatin1Char(' '))) ghost.chop(1);
                if (!ghost.isEmpty()) {
                    while (line.endsWith(QLatin1Char(' '))) line.chop(1);
                    line += QStringLiteral(" ⟦suggested, not typed: %1⟧").arg(ghost);
                }
                while (line.endsWith(QLatin1Char(' '))) line.chop(1);
                lines << line;
                ++y;
            }
        }

        if (cellIt) ghostty_render_state_row_cells_free(cellIt);
        if (rowIt) ghostty_render_state_row_iterator_free(rowIt);
        if (state) ghostty_render_state_free(state);
        return lines;
    }
};

QString visibleText(const RenderedTerm& term, int lines) {
    QStringList out = term.visibleLines();
    while (!out.isEmpty() && out.last().trimmed().isEmpty()) out.removeLast();
    if (out.size() > 12) out = out.mid(out.size() - 12);
    if (lines > 0 && out.size() > lines) out = out.mid(out.size() - lines);
    return out.join(QLatin1Char('\n'));
}

} // namespace

QString readVisible(const QByteArray& replay, int cols, int rows, int lines) {
    return visibleText(RenderedTerm(replay, cols, rows), lines);
}

struct ScreenTracker::Term {
    RenderedTerm screen;
};

ScreenTracker::ScreenTracker() = default;
ScreenTracker::~ScreenTracker() = default;

void ScreenTracker::reset() { m_term.reset(); }

QString ScreenTracker::readVisible(const ReplayBuffer& replay, quint64 totalBytes, int cols, int rows) {
    const bool follows = m_term && cols == m_cols && rows == m_rows && totalBytes >= m_at &&
                         totalBytes - m_at <= quint64(replay.size());
    if (follows) {
        const QByteArray news = replay.tail(qsizetype(totalBytes - m_at));
        m_term->screen.feed(news);
        m_bytesFed += quint64(news.size());
    } else {
        const QByteArray all = replay.snapshot();
        m_term.reset();
        m_term.reset(new Term{{all, cols, rows}});
        m_cols = cols;
        m_rows = rows;
        m_bytesFed += quint64(all.size());
    }
    m_at = totalBytes;
    const QString text = visibleText(m_term->screen, 0);
    if (!m_term->screen.term) reset();  // couldn't be made: try again next time
    return text;
}

RecentRead readRecent(const QByteArray& replay, quint64 totalBytes, const QString& generation, int cols, int rows,
                      int lines, const QString& since) {
    RecentRead out;
    out.cursor = generation + QLatin1Char(':') + QString::number(totalBytes);
    const quint64 dropped = totalBytes >= quint64(replay.size()) ? (totalBytes - quint64(replay.size())) : 0;

    bool valid = false;
    quint64 offset = 0;
    if (!since.isEmpty()) {
        const QString gen = since.section(QLatin1Char(':'), 0, 0);
        const QString off = since.section(QLatin1Char(':'), 1);
        bool okOff = false;
        offset = off.toULongLong(&okOff);
        valid = okOff && !gen.isEmpty() && gen == generation && offset >= dropped && offset <= totalBytes;
    }

    RenderedTerm term(replay, cols, rows);
    const bool alternate = term.alternateScreen();

    if (valid) {
        if (alternate) {
            out.text = offset >= totalBytes ? QString() : lastLines(term.screenText(), lines);
            return out;
        }
        const quint64 unread = totalBytes - offset;
        const qsizetype tailLen = std::min<qsizetype>(replay.size(), qsizetype(unread));
        const QByteArray tail = tailLen > 0 ? replay.right(tailLen) : QByteArray();
        out.text = lastLines(StreamScanner::transcript(QString::fromUtf8(tail)), lines);
        return out;
    }

    out.truncated = !since.isEmpty();
    out.text = lastLines(term.screenText(), lines);
    return out;
}

QList<CommandRecord> commandRecords(const QByteArray& replay, int lines) {
    StreamScanner scanner;
    const QVector<StreamScanner::Event> events = scanner.feed(replay);
    QList<CommandRecord> records;
    bool inCmd = false;
    QString curCmd;
    qsizetype outStart = 0;

    for (const StreamScanner::Event& ev : events) {
        if (ev.kind != StreamScanner::Event::ShellMark) continue;
        if (ev.value == QLatin1String("C")) {
            inCmd = true;
            curCmd = ev.param.isEmpty() ? QString() : QString::fromUtf8(QByteArray::fromBase64(ev.param.toUtf8()));
            outStart = ev.end;
        } else if (ev.value == QLatin1String("D") && inCmd) {
            CommandRecord rec;
            rec.command = curCmd;
            rec.exitCode = ev.param.isEmpty() ? 0 : ev.param.toInt();
            if (ev.start > outStart) {
                rec.output = StreamScanner::transcript(
                    QString::fromUtf8(replay.mid(outStart, ev.start - outStart))).trimmed();
            }
            records << rec;
            inCmd = false;
            curCmd.clear();
        }
    }
    if (lines > 0 && records.size() > lines) records = records.mid(records.size() - lines);
    return records;
}

bool outputContains(const QByteArray& replay, int cols, int rows, const QString& match) {
    if (match.isEmpty()) return false;
    if (StreamScanner::transcript(QString::fromUtf8(replay)).contains(match)) return true;
    return readVisible(replay, cols, rows).contains(match);
}

void BracketedPasteTracker::feed(const QByteArray& chunk) {
    const QByteArray data = m_carry + chunk;
    m_carry.clear();
    qsizetype i = 0;
    while (true) {
        const qsizetype start = data.indexOf("\x1b[?", i);
        if (start < 0) {
            // A read can end inside "ESC [ ?": keep that much for the next one.
            for (qsizetype k = std::max<qsizetype>(i, data.size() - 2); k < data.size(); ++k) {
                if (data[k] == '\x1b') {
                    m_carry = data.mid(k);
                    break;
                }
            }
            return;
        }
        qsizetype j = start + 3;
        while (j < data.size() && ((data[j] >= '0' && data[j] <= '9') || data[j] == ';')) ++j;
        if (j >= data.size()) {
            // Unfinished: a mode list is short, so anything longer isn't one.
            if (data.size() - start <= 64) m_carry = data.mid(start);
            return;
        }
        const char final = data[j];
        if (final == 'h' || final == 'l') {
            for (const QByteArray& param : data.mid(start + 3, j - start - 3).split(';'))
                if (param == "2004") m_enabled = final == 'h';
        }
        i = j;
    }
}

QByteArray encodePaste(const QString& text, bool bracketed) {
    QByteArray data = text.toUtf8();
    if (data.isEmpty()) return {};
    size_t needed = 0;
    ghostty_paste_encode(data.data(), size_t(data.size()), bracketed, nullptr, 0, &needed);
    QByteArray out(qsizetype(needed), Qt::Uninitialized);
    size_t written = 0;
    if (ghostty_paste_encode(data.data(), size_t(data.size()), bracketed, reinterpret_cast<uint8_t*>(out.data()),
                             needed, &written) != GHOSTTY_SUCCESS)
        return {};
    out.resize(qsizetype(written));
    return out;
}

} // namespace headlessvt
} // namespace cortlandd
