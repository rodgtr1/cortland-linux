#include "terminalcore.h"

#include <QDebug>
#include <vector>

namespace {

QRgb toRgb(GhosttyColorRgb c) { return qRgb(c.r, c.g, c.b); }

GhosttyColorRgb fromRgb(QRgb c) {
    GhosttyColorRgb out;
    out.r = uint8_t(qRed(c));
    out.g = uint8_t(qGreen(c));
    out.b = uint8_t(qBlue(c));
    return out;
}

TerminalCore* core(void* userdata) { return static_cast<TerminalCore*>(userdata); }

} // namespace

TerminalCore::TerminalCore(int cols, int rows, QObject* parent) : QObject(parent) {
    if (ghostty_terminal_new(nullptr, &m_term, uint16_t(cols), uint16_t(rows)) != GHOSTTY_SUCCESS)
        qFatal("ghostty_terminal_new failed");
    ghostty_render_state_new(nullptr, &m_render);
    ghostty_render_state_row_iterator_new(nullptr, &m_rows);
    ghostty_render_state_row_cells_new(nullptr, &m_cells);
    ghostty_key_encoder_new(nullptr, &m_keys);
    ghostty_key_event_new(nullptr, &m_keyEvent);

    ghostty_terminal_set(m_term, GHOSTTY_TERMINAL_OPT_USERDATA, this);
    ghostty_terminal_set(m_term, GHOSTTY_TERMINAL_OPT_WRITE_PTY, (const void*)&TerminalCore::onWritePty);
    ghostty_terminal_set(m_term, GHOSTTY_TERMINAL_OPT_TITLE_CHANGED, (const void*)&TerminalCore::onTitle);
    ghostty_terminal_set(m_term, GHOSTTY_TERMINAL_OPT_PWD_CHANGED, (const void*)&TerminalCore::onPwd);
    ghostty_terminal_set(m_term, GHOSTTY_TERMINAL_OPT_BELL, (const void*)&TerminalCore::onBell);
    ghostty_terminal_set(m_term, GHOSTTY_TERMINAL_OPT_CLIPBOARD_WRITE, (const void*)&TerminalCore::onClipboardWrite);
    ghostty_terminal_set(m_term, GHOSTTY_TERMINAL_OPT_UNKNOWN_SEQUENCE, (const void*)&TerminalCore::onUnknown);
    ghostty_terminal_set(m_term, GHOSTTY_TERMINAL_OPT_SEMANTIC_PROMPT, (const void*)&TerminalCore::onSemanticPrompt);
    ghostty_terminal_set(m_term, GHOSTTY_TERMINAL_OPT_RENDER_HOLD, (const void*)&TerminalCore::onRenderHold);

    // Unknown sequences are dropped unless a size limit is set. OSC 666 (the
    // Pi agent status report) is small; 64 KiB leaves room for anything else.
    size_t unknownMax = 64 * 1024;
    ghostty_terminal_set(m_term, GHOSTTY_TERMINAL_OPT_UNKNOWN_MAX_BYTES, &unknownMax);
    size_t scrollbackLines = 10000;
    ghostty_terminal_set(m_term, GHOSTTY_TERMINAL_OPT_SCROLLBACK_MAX_LINES, &scrollbackLines);
}

TerminalCore::~TerminalCore() {
    ghostty_key_event_free(m_keyEvent);
    ghostty_key_encoder_free(m_keys);
    ghostty_render_state_row_cells_free(m_cells);
    ghostty_render_state_row_iterator_free(m_rows);
    ghostty_render_state_free(m_render);
    ghostty_terminal_free(m_term);
}

void TerminalCore::feed(const QByteArray& bytes) {
    ghostty_terminal_vt_write(m_term, reinterpret_cast<const uint8_t*>(bytes.constData()),
                              size_t(bytes.size()));
}

void TerminalCore::resize(int cols, int rows, int cellWidth, int cellHeight) {
    ghostty_terminal_resize(m_term, uint16_t(cols), uint16_t(rows), uint32_t(cellWidth),
                            uint32_t(cellHeight));
}

void TerminalCore::setPalette(QRgb foreground, QRgb background, QRgb cursor,
                              const QVector<QRgb>& sixteen) {
    GhosttyColorRgb fg = fromRgb(foreground), bg = fromRgb(background), cur = fromRgb(cursor);
    ghostty_terminal_set(m_term, GHOSTTY_TERMINAL_OPT_COLOR_FOREGROUND, &fg);
    ghostty_terminal_set(m_term, GHOSTTY_TERMINAL_OPT_COLOR_BACKGROUND, &bg);
    ghostty_terminal_set(m_term, GHOSTTY_TERMINAL_OPT_COLOR_CURSOR, &cur);
    GhosttyColorRgb palette[256];
    ghostty_color_palette_default(palette);
    for (int i = 0; i < sixteen.size() && i < 16; ++i) palette[i] = fromRgb(sixteen[i]);
    ghostty_terminal_set(m_term, GHOSTTY_TERMINAL_OPT_COLOR_PALETTE, &palette);
}

QByteArray TerminalCore::encodeKey(GhosttyKey key, GhosttyMods mods, GhosttyKeyAction action,
                                   const QString& text, uint32_t unshiftedCodepoint) {
    // The encoder copies the terminal's keyboard modes (kitty flags, cursor
    // key mode, and so on) so the same key encodes correctly for every program.
    ghostty_key_encoder_set_from_terminal(m_keys, m_term);
    QByteArray utf8 = text.toUtf8();
    // C0 control characters must not be passed as text; the encoder derives
    // them from the key and modifiers.
    if (utf8.size() == 1 && (uint8_t(utf8[0]) < 0x20 || uint8_t(utf8[0]) == 0x7f)) utf8.clear();
    ghostty_key_event_set_action(m_keyEvent, action);
    ghostty_key_event_set_key(m_keyEvent, key);
    ghostty_key_event_set_mods(m_keyEvent, mods);
    ghostty_key_event_set_unshifted_codepoint(m_keyEvent, unshiftedCodepoint);
    GhosttyString s;
    s.ptr = reinterpret_cast<const uint8_t*>(utf8.constData());
    s.len = size_t(utf8.size());
    ghostty_key_event_set_utf8(m_keyEvent, s);

    uint8_t buf[128];
    size_t written = 0;
    GhosttyResult r = ghostty_key_encoder_encode(m_keys, m_keyEvent, buf, sizeof buf, &written);
    ghostty_key_event_set_utf8(m_keyEvent, GhosttyString{nullptr, 0});
    if (r != GHOSTTY_SUCCESS) return {};
    return QByteArray(reinterpret_cast<const char*>(buf), qsizetype(written));
}

QByteArray TerminalCore::encodePaste(const QString& text) {
    GhosttyTerminalModeConfig mode{GHOSTTY_MODE_BRACKETED_PASTE, false};
    ghostty_terminal_get(m_term, GHOSTTY_TERMINAL_DATA_MODE, &mode);
    QByteArray data = text.toUtf8();
    size_t needed = 0;
    ghostty_paste_encode(data.data(), size_t(data.size()), mode.value, nullptr, 0, &needed);
    QByteArray out(qsizetype(needed), Qt::Uninitialized);
    size_t written = 0;
    if (ghostty_paste_encode(data.data(), size_t(data.size()), mode.value,
                             reinterpret_cast<uint8_t*>(out.data()), needed, &written) != GHOSTTY_SUCCESS)
        return {};
    out.resize(qsizetype(written));
    return out;
}

bool TerminalCore::mouseTracking() const {
    bool tracking = false;
    ghostty_terminal_get(m_term, GHOSTTY_TERMINAL_DATA_MOUSE_TRACKING, &tracking);
    return tracking;
}

bool TerminalCore::alternateScreen() const {
    GhosttyTerminalScreen screen = GHOSTTY_TERMINAL_SCREEN_PRIMARY;
    ghostty_terminal_get(m_term, GHOSTTY_TERMINAL_DATA_ACTIVE_SCREEN, &screen);
    return screen == GHOSTTY_TERMINAL_SCREEN_ALTERNATE;
}

void TerminalCore::scrollRows(int delta) {
    GhosttyTerminalScrollViewport s{};
    s.tag = GHOSTTY_TERMINAL_SCROLL_VIEWPORT_DELTA;
    s.value.delta = delta;
    ghostty_terminal_scroll_viewport(m_term, s);
}

void TerminalCore::scrollPrompts(int delta) {
    GhosttyTerminalScrollViewport s{};
    s.tag = GHOSTTY_TERMINAL_SCROLL_VIEWPORT_DELTA_PROMPT;
    s.value.delta_prompt = delta;
    ghostty_terminal_scroll_viewport(m_term, s);
}

void TerminalCore::scrollToBottom() {
    GhosttyTerminalScrollViewport s{};
    s.tag = GHOSTTY_TERMINAL_SCROLL_VIEWPORT_BOTTOM;
    ghostty_terminal_scroll_viewport(m_term, s);
}

QString TerminalCore::visibleText() {
    Frame f;
    bool held = m_held;
    m_held = false;  // read the live state even during a render hold
    snapshot(f);
    m_held = held;
    QStringList lines;
    for (const auto& row : f.cells) {
        QString line;
        for (const FrameCell& c : row) {
            if (c.spacer) continue;
            line += c.text.isEmpty() ? QStringLiteral(" ") : c.text;
        }
        while (line.endsWith(' ')) line.chop(1);
        lines << line;
    }
    while (!lines.isEmpty() && lines.last().isEmpty()) lines.removeLast();
    return lines.join('\n');
}

static QString borrowed(GhosttyTerminal term, GhosttyTerminalData key) {
    GhosttyString s{nullptr, 0};
    if (ghostty_terminal_get(term, key, &s) != GHOSTTY_SUCCESS || !s.ptr) return {};
    return QString::fromUtf8(reinterpret_cast<const char*>(s.ptr), qsizetype(s.len));
}

QString TerminalCore::title() const { return borrowed(m_term, GHOSTTY_TERMINAL_DATA_TITLE); }
QString TerminalCore::pwd() const { return borrowed(m_term, GHOSTTY_TERMINAL_DATA_PWD); }

bool TerminalCore::snapshot(Frame& frame) {
    if (m_held) return false;
    if (ghostty_render_state_update(m_render, m_term) != GHOSTTY_SUCCESS) return false;

    GhosttyRenderStateColors colors = GHOSTTY_INIT_SIZED(GhosttyRenderStateColors);
    ghostty_render_state_get(m_render, GHOSTTY_RENDER_STATE_DATA_COLORS, &colors);
    GhosttyRenderStateCursor cursor = GHOSTTY_INIT_SIZED(GhosttyRenderStateCursor);
    ghostty_render_state_get(m_render, GHOSTTY_RENDER_STATE_DATA_CURSOR, &cursor);
    uint16_t cols = 0, rows = 0;
    ghostty_render_state_get(m_render, GHOSTTY_RENDER_STATE_DATA_COLS, &cols);
    ghostty_render_state_get(m_render, GHOSTTY_RENDER_STATE_DATA_ROWS, &rows);

    frame.cols = cols;
    frame.rows = rows;
    frame.background = toRgb(colors.background);
    frame.foreground = toRgb(colors.foreground);
    frame.cursorColor = colors.cursor_has_value ? toRgb(colors.cursor) : frame.foreground;
    frame.cursorVisible = cursor.visible && cursor.viewport_has_value;
    frame.cursorX = cursor.viewport_x;
    frame.cursorY = cursor.viewport_y;
    frame.cursorStyle = cursor.visual_style;
    frame.cells.resize(rows);

    ghostty_render_state_get(m_render, GHOSTTY_RENDER_STATE_DATA_ROW_ITERATOR, &m_rows);
    int y = 0;
    uint32_t cps[16];
    while (ghostty_render_state_row_iterator_next(m_rows) && y < rows) {
        QVector<FrameCell>& row = frame.cells[y++];
        row.resize(cols);
        ghostty_render_state_row_get(m_rows, GHOSTTY_RENDER_STATE_ROW_DATA_CELLS, &m_cells);
        int x = 0;
        while (ghostty_render_state_row_cells_next(m_cells) && x < cols) {
            FrameCell& c = row[x++];
            c = FrameCell{};
            GhosttyCell raw = 0;
            ghostty_render_state_row_cells_get(m_cells, GHOSTTY_RENDER_STATE_ROW_CELLS_DATA_RAW, &raw);
            GhosttyCellWide wide = GHOSTTY_CELL_WIDE_NARROW;
            ghostty_cell_get(raw, GHOSTTY_CELL_DATA_WIDE, &wide);
            c.wide = wide == GHOSTTY_CELL_WIDE_WIDE;
            c.spacer = wide == GHOSTTY_CELL_WIDE_SPACER_TAIL || wide == GHOSTTY_CELL_WIDE_SPACER_HEAD;

            uint32_t len = 0;
            ghostty_render_state_row_cells_get(m_cells, GHOSTTY_RENDER_STATE_ROW_CELLS_DATA_GRAPHEMES_LEN, &len);
            if (len > 0) {
                GhosttyCodepointBuffer g{cps, 16, 0};
                ghostty_render_state_row_cells_get(m_cells, GHOSTTY_RENDER_STATE_ROW_CELLS_DATA_GRAPHEMES_BUF, &g);
                size_t n = g.len < g.cap ? g.len : g.cap;
                c.text = QString::fromUcs4(reinterpret_cast<const char32_t*>(cps), qsizetype(n));
            }

            GhosttyColorRgb rgb;
            c.fg = ghostty_render_state_row_cells_get(m_cells, GHOSTTY_RENDER_STATE_ROW_CELLS_DATA_FG_COLOR, &rgb) == GHOSTTY_SUCCESS
                       ? toRgb(rgb) : frame.foreground;
            c.hasBg = ghostty_render_state_row_cells_get(m_cells, GHOSTTY_RENDER_STATE_ROW_CELLS_DATA_BG_COLOR, &rgb) == GHOSTTY_SUCCESS;
            c.bg = c.hasBg ? toRgb(rgb) : frame.background;

            bool styled = false;
            ghostty_render_state_row_cells_get(m_cells, GHOSTTY_RENDER_STATE_ROW_CELLS_DATA_HAS_STYLING, &styled);
            if (styled) {
                GhosttyStyle style{};
                ghostty_render_state_row_cells_get(m_cells, GHOSTTY_RENDER_STATE_ROW_CELLS_DATA_STYLE, &style);
                c.flags = style.flags;
                c.underline = GHOSTTY_STYLE_UNDERLINE(style);
                if (style.flags & GHOSTTY_STYLE_FLAG_INVERSE) {
                    std::swap(c.fg, c.bg);
                    c.hasBg = true;
                }
            }
            ghostty_render_state_row_cells_get(m_cells, GHOSTTY_RENDER_STATE_ROW_CELLS_DATA_SELECTED, &c.selected);
        }
    }
    ghostty_render_state_clean(m_render);
    return true;
}

// --- callbacks -------------------------------------------------------------

void TerminalCore::onWritePty(GhosttyTerminal, void* self, const uint8_t* data, size_t len) {
    emit core(self)->writeToPty(QByteArray(reinterpret_cast<const char*>(data), qsizetype(len)));
}

void TerminalCore::onTitle(GhosttyTerminal, void* self) { emit core(self)->titleChanged(core(self)->title()); }
void TerminalCore::onPwd(GhosttyTerminal, void* self) { emit core(self)->pwdChanged(core(self)->pwd()); }
void TerminalCore::onBell(GhosttyTerminal, void* self) { emit core(self)->bell(); }

void TerminalCore::onClipboardWrite(GhosttyTerminal, void* self, const GhosttyClipboardWrite* write) {
    for (size_t i = 0; i < write->contents_len; ++i) {
        const GhosttyClipboardContent& c = write->contents[i];
        QByteArray mime(reinterpret_cast<const char*>(c.mime.ptr), qsizetype(c.mime.len));
        if (mime.isEmpty() || mime.startsWith("text/plain")) {
            emit core(self)->clipboardWrite(QString::fromUtf8(
                reinterpret_cast<const char*>(c.data.ptr), qsizetype(c.data.len)));
            break;
        }
    }
    GhosttyClipboardWriteReply reply{};
    reply.size = sizeof reply;
    reply.result = GHOSTTY_CLIPBOARD_WRITE_RESULT_SUCCESS;
    reply.remember = false;
    write->reply(write, &reply);
}

void TerminalCore::onUnknown(GhosttyTerminal, void* self, const GhosttyTerminalUnknownSequence* seq) {
    if (seq->tag != GHOSTTY_TERMINAL_UNKNOWN_SEQUENCE_OSC) return;
    const auto& osc = seq->value.osc;
    emit core(self)->unknownOsc(QByteArray(reinterpret_cast<const char*>(osc.content.ptr),
                                           qsizetype(osc.content.len)));
}

void TerminalCore::onSemanticPrompt(GhosttyTerminal, void* self, const GhosttyTerminalSemanticPrompt* ev) {
    emit core(self)->semanticPrompt(int(ev->kind));
}

void TerminalCore::onRenderHold(GhosttyTerminal, void* self, bool held) {
    core(self)->m_held = held;
    emit core(self)->renderHoldChanged(held);
}
