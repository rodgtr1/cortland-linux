#include "terminalcore.h"

#include <QHash>
#include <QStringList>

namespace {

QRgb toRgb(GhosttyColorRgb c) { return qRgb(c.r, c.g, c.b); }

GhosttyColorRgb fromColor(const QColor& c) {
    GhosttyColorRgb out;
    out.r = uint8_t(c.red());
    out.g = uint8_t(c.green());
    out.b = uint8_t(c.blue());
    return out;
}

TerminalCore* core(void* userdata) { return static_cast<TerminalCore*>(userdata); }

GhosttySelectionGestureEvent newGestureEvent(GhosttySelectionGestureEventType type) {
    GhosttySelectionGestureEvent e = nullptr;
    ghostty_selection_gesture_event_new(nullptr, &e, type);
    return e;
}

quint64 mix(quint64 h, quint64 v) {
    // splitmix-style combine; fast and good enough to detect row changes.
    h ^= v + 0x9e3779b97f4a7c15ULL + (h << 6) + (h >> 2);
    return h;
}

} // namespace

TerminalCore::TerminalCore(int cols, int rows, QObject* parent) : QObject(parent) {
    if (ghostty_terminal_new(nullptr, &m_term, uint16_t(cols), uint16_t(rows)) != GHOSTTY_SUCCESS)
        qFatal("ghostty_terminal_new failed");
    ghostty_render_state_new(nullptr, &m_render);
    ghostty_render_state_row_iterator_new(nullptr, &m_rows);
    ghostty_render_state_row_cells_new(nullptr, &m_cells);
    ghostty_key_encoder_new(nullptr, &m_keys);
    ghostty_key_event_new(nullptr, &m_keyEvent);
    ghostty_mouse_encoder_new(nullptr, &m_mouse);
    ghostty_mouse_event_new(nullptr, &m_mouseEvent);
    ghostty_selection_gesture_new(nullptr, &m_gesture);
    m_press = newGestureEvent(GHOSTTY_SELECTION_GESTURE_EVENT_TYPE_PRESS);
    m_drag = newGestureEvent(GHOSTTY_SELECTION_GESTURE_EVENT_TYPE_DRAG);
    m_release = newGestureEvent(GHOSTTY_SELECTION_GESTURE_EVENT_TYPE_RELEASE);

    ghostty_terminal_set(m_term, GHOSTTY_TERMINAL_OPT_USERDATA, this);
    ghostty_terminal_set(m_term, GHOSTTY_TERMINAL_OPT_WRITE_PTY, (const void*)&TerminalCore::onWritePty);
    ghostty_terminal_set(m_term, GHOSTTY_TERMINAL_OPT_TITLE_CHANGED, (const void*)&TerminalCore::onTitle);
    ghostty_terminal_set(m_term, GHOSTTY_TERMINAL_OPT_PWD_CHANGED, (const void*)&TerminalCore::onPwd);
    ghostty_terminal_set(m_term, GHOSTTY_TERMINAL_OPT_BELL, (const void*)&TerminalCore::onBell);
    ghostty_terminal_set(m_term, GHOSTTY_TERMINAL_OPT_CLIPBOARD_WRITE, (const void*)&TerminalCore::onClipboardWrite);
    ghostty_terminal_set(m_term, GHOSTTY_TERMINAL_OPT_UNKNOWN_SEQUENCE, (const void*)&TerminalCore::onUnknown);
    ghostty_terminal_set(m_term, GHOSTTY_TERMINAL_OPT_SEMANTIC_PROMPT, (const void*)&TerminalCore::onSemanticPrompt);
    ghostty_terminal_set(m_term, GHOSTTY_TERMINAL_OPT_RENDER_HOLD, (const void*)&TerminalCore::onRenderHold);
    ghostty_terminal_set(m_term, GHOSTTY_TERMINAL_OPT_DESKTOP_NOTIFICATION, (const void*)&TerminalCore::onNotification);

    // Unknown sequences are dropped unless a size limit is set. OSC 666 (the
    // agent status report) is small; 64 KiB leaves room for anything else.
    size_t unknownMax = 64 * 1024;
    ghostty_terminal_set(m_term, GHOSTTY_TERMINAL_OPT_UNKNOWN_MAX_BYTES, &unknownMax);
    // OSC 52 copies are capped at 1 MiB, as in the Mac app.
    size_t clipboardMax = 1024 * 1024;
    ghostty_terminal_set(m_term, GHOSTTY_TERMINAL_OPT_CLIPBOARD_WRITE_MAX_BYTES, &clipboardMax);
    setScrollbackLines(10000);

    // Grapheme clustering (mode 2027) on by default, as in Ghostty: an emoji
    // with a skin tone, a flag, or a ZWJ family is one character in one
    // (double-width) cell instead of several, so it draws as one glyph and the
    // cursor stays where the program expects.
    GhosttyTerminalModeConfig graphemes{GHOSTTY_MODE_GRAPHEME_CLUSTER, true};
    ghostty_terminal_set(m_term, GHOSTTY_TERMINAL_OPT_MODE_DEFAULT, &graphemes);
}

TerminalCore::~TerminalCore() {
    ghostty_search_free(m_search);
    ghostty_selection_gesture_event_free(m_release);
    ghostty_selection_gesture_event_free(m_drag);
    ghostty_selection_gesture_event_free(m_press);
    ghostty_selection_gesture_free(m_gesture, m_term);
    ghostty_mouse_event_free(m_mouseEvent);
    ghostty_mouse_encoder_free(m_mouse);
    ghostty_key_event_free(m_keyEvent);
    ghostty_key_encoder_free(m_keys);
    ghostty_render_state_row_cells_free(m_cells);
    ghostty_render_state_row_iterator_free(m_rows);
    ghostty_render_state_free(m_render);
    if (m_readState) ghostty_render_state_free(m_readState);
    ghostty_terminal_free(m_term);
}

void TerminalCore::feed(const QByteArray& bytes) {
    ghostty_terminal_vt_write(m_term, reinterpret_cast<const uint8_t*>(bytes.constData()),
                              size_t(bytes.size()));
}

void TerminalCore::resize(int cols, int rows, int cellWidth, int cellHeight, int padding) {
    ghostty_terminal_resize(m_term, uint16_t(cols), uint16_t(rows), uint32_t(cellWidth),
                            uint32_t(cellHeight));
    GhosttyMouseEncoderSize size = GHOSTTY_INIT_SIZED(GhosttyMouseEncoderSize);
    size.screen_width = uint32_t(cols * cellWidth + 2 * padding);
    size.screen_height = uint32_t(rows * cellHeight + 2 * padding);
    size.cell_width = uint32_t(cellWidth);
    size.cell_height = uint32_t(cellHeight);
    size.padding_left = size.padding_right = size.padding_top = size.padding_bottom = uint32_t(padding);
    ghostty_mouse_encoder_set(m_mouse, GHOSTTY_MOUSE_ENCODER_OPT_SIZE, &size);
}

void TerminalCore::setPalette(const TerminalPalette& p) {
    GhosttyColorRgb fg = fromColor(p.foreground), bg = fromColor(p.background), cur = fromColor(p.cursor);
    ghostty_terminal_set(m_term, GHOSTTY_TERMINAL_OPT_COLOR_FOREGROUND, &fg);
    ghostty_terminal_set(m_term, GHOSTTY_TERMINAL_OPT_COLOR_BACKGROUND, &bg);
    ghostty_terminal_set(m_term, GHOSTTY_TERMINAL_OPT_COLOR_CURSOR, &cur);
    GhosttyColorRgb palette[256];
    ghostty_color_palette_default(palette);
    for (int i = 0; i < p.ansi.size() && i < 16; ++i) palette[i] = fromColor(p.ansi[i]);
    ghostty_terminal_set(m_term, GHOSTTY_TERMINAL_OPT_COLOR_PALETTE, &palette);
    m_selectionColor = p.selection.rgb();
}

void TerminalCore::setScrollbackLines(qint64 lines) {
    if (lines < 0) {
        ghostty_terminal_set(m_term, GHOSTTY_TERMINAL_OPT_SCROLLBACK_MAX_LINES, nullptr);
        size_t unlimited = SIZE_MAX;
        ghostty_terminal_set(m_term, GHOSTTY_TERMINAL_OPT_SCROLLBACK_MAX_BYTES, &unlimited);
        return;
    }
    // The engine's byte cap (10,000 by default) would end scrollback long
    // before the line limit, so lift it: lines are the only limit.
    size_t n = size_t(lines);
    ghostty_terminal_set(m_term, GHOSTTY_TERMINAL_OPT_SCROLLBACK_MAX_LINES, &n);
    size_t unlimited = SIZE_MAX;
    ghostty_terminal_set(m_term, GHOSTTY_TERMINAL_OPT_SCROLLBACK_MAX_BYTES, &unlimited);
}

void TerminalCore::setDefaultCursor(const QString& shape, bool blink) {
    GhosttyCursorStyle style = shape == "ibeam" || shape == "bar" ? GHOSTTY_CURSOR_STYLE_BAR
                             : shape == "underline"              ? GHOSTTY_CURSOR_STYLE_UNDERLINE
                                                                 : GHOSTTY_CURSOR_STYLE_BLOCK;
    ghostty_terminal_set(m_term, GHOSTTY_TERMINAL_OPT_DEFAULT_CURSOR_STYLE, &style);
    ghostty_terminal_set(m_term, GHOSTTY_TERMINAL_OPT_DEFAULT_CURSOR_BLINK, &blink);
}

QByteArray TerminalCore::encodeKey(GhosttyKey key, GhosttyMods mods, GhosttyKeyAction action,
                                   const QString& text, uint32_t unshiftedCodepoint, bool composing,
                                   GhosttyMods consumedMods) {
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
    ghostty_key_event_set_consumed_mods(m_keyEvent, consumedMods);
    ghostty_key_event_set_composing(m_keyEvent, composing);
    ghostty_key_event_set_unshifted_codepoint(m_keyEvent, unshiftedCodepoint);
    GhosttyString s{reinterpret_cast<const uint8_t*>(utf8.constData()), size_t(utf8.size())};
    ghostty_key_event_set_utf8(m_keyEvent, s);

    uint8_t buf[256];
    size_t written = 0;
    GhosttyResult r = ghostty_key_encoder_encode(m_keys, m_keyEvent, buf, sizeof buf, &written);
    ghostty_key_event_set_utf8(m_keyEvent, GhosttyString{nullptr, 0});
    if (r != GHOSTTY_SUCCESS) return {};
    return QByteArray(reinterpret_cast<const char*>(buf), qsizetype(written));
}

QByteArray TerminalCore::encodePaste(const QString& text) {
    const bool bracketed = modeEnabled(GHOSTTY_MODE_BRACKETED_PASTE);
    QByteArray data = text.toUtf8();
    size_t needed = 0;
    ghostty_paste_encode(data.data(), size_t(data.size()), bracketed, nullptr, 0, &needed);
    QByteArray out(qsizetype(needed), Qt::Uninitialized);
    size_t written = 0;
    if (ghostty_paste_encode(data.data(), size_t(data.size()), bracketed,
                             reinterpret_cast<uint8_t*>(out.data()), needed, &written) != GHOSTTY_SUCCESS)
        return {};
    out.resize(qsizetype(written));
    return out;
}

QByteArray TerminalCore::encodeMouse(GhosttyMouseAction action, GhosttyMouseButton button,
                                     GhosttyMods mods, QPointF position, bool anyButtonPressed) {
    ghostty_mouse_encoder_set_from_terminal(m_mouse, m_term);
    ghostty_mouse_encoder_set(m_mouse, GHOSTTY_MOUSE_ENCODER_OPT_ANY_BUTTON_PRESSED, &anyButtonPressed);
    ghostty_mouse_event_set_action(m_mouseEvent, action);
    if (button == GHOSTTY_MOUSE_BUTTON_UNKNOWN) ghostty_mouse_event_clear_button(m_mouseEvent);
    else ghostty_mouse_event_set_button(m_mouseEvent, button);
    ghostty_mouse_event_set_mods(m_mouseEvent, mods);
    ghostty_mouse_event_set_position(m_mouseEvent, GhosttyMousePosition{float(position.x()), float(position.y())});
    uint8_t buf[64];
    size_t written = 0;
    if (ghostty_mouse_encoder_encode(m_mouse, m_mouseEvent, buf, sizeof buf, &written) != GHOSTTY_SUCCESS)
        return {};
    return QByteArray(reinterpret_cast<const char*>(buf), qsizetype(written));
}

QByteArray TerminalCore::encodeFocus(bool focused) {
    if (!modeEnabled(GHOSTTY_MODE_FOCUS_EVENT)) return {};
    uint8_t buf[16];
    size_t written = 0;
    if (ghostty_focus_encode(focused ? GHOSTTY_FOCUS_GAINED : GHOSTTY_FOCUS_LOST, buf, sizeof buf,
                             &written) != GHOSTTY_SUCCESS)
        return {};
    return QByteArray(reinterpret_cast<const char*>(buf), qsizetype(written));
}

bool TerminalCore::modeEnabled(GhosttyMode mode) const {
    GhosttyTerminalModeConfig cfg{mode, false};
    ghostty_terminal_get(m_term, GHOSTTY_TERMINAL_DATA_MODE, &cfg);
    return cfg.value;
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

void TerminalCore::scrollToRow(quint64 row) {
    GhosttyTerminalScrollViewport s{};
    s.tag = GHOSTTY_TERMINAL_SCROLL_VIEWPORT_ROW;
    s.value.row = size_t(row);
    ghostty_terminal_scroll_viewport(m_term, s);
}

ScrollState TerminalCore::scrollState() const {
    GhosttyTerminalScrollbar bar{};
    ScrollState s;
    if (ghostty_terminal_get(m_term, GHOSTTY_TERMINAL_DATA_SCROLLBAR, &bar) == GHOSTTY_SUCCESS) {
        s.total = bar.total;
        s.offset = bar.offset;
        s.length = bar.len;
    }
    return s;
}

// --- selection ---------------------------------------------------------------

bool TerminalCore::gridRef(QPoint cell, GhosttyGridRef& out) const {
    GhosttyPoint p{};
    p.tag = GHOSTTY_POINT_TAG_VIEWPORT;
    p.value.coordinate.x = uint16_t(std::max(0, cell.x()));
    p.value.coordinate.y = uint32_t(std::max(0, cell.y()));
    out = GhosttyGridRef{};
    return ghostty_terminal_grid_ref(m_term, p, &out) == GHOSTTY_SUCCESS;
}

void TerminalCore::selectionPress(QPoint cell, QPointF position, quint64 timeNs) {
    ++m_selectionGeneration;
    GhosttyGridRef ref;
    if (!gridRef(cell, ref)) return;
    GhosttySurfacePosition pos{position.x(), position.y()};
    ghostty_selection_gesture_event_set(m_press, GHOSTTY_SELECTION_GESTURE_EVENT_OPT_REF, &ref);
    ghostty_selection_gesture_event_set(m_press, GHOSTTY_SELECTION_GESTURE_EVENT_OPT_POSITION, &pos);
    ghostty_selection_gesture_event_set(m_press, GHOSTTY_SELECTION_GESTURE_EVENT_OPT_TIME_NS, &timeNs);
    // A press starts fresh: a single click clears the old selection, and a
    // double or triple click selects a word or line immediately.
    GhosttySelection sel{};
    GhosttyResult r = ghostty_selection_gesture_event(m_gesture, m_term, m_press, &sel);
    if (r == GHOSTTY_SUCCESS) ghostty_terminal_set(m_term, GHOSTTY_TERMINAL_OPT_SELECTION, &sel);
    else ghostty_terminal_set(m_term, GHOSTTY_TERMINAL_OPT_SELECTION, nullptr);
}

void TerminalCore::selectionDrag(QPoint cell, QPointF position, int cellWidth, int padding, int screenHeight) {
    ++m_selectionGeneration;
    GhosttyGridRef ref;
    if (!gridRef(cell, ref)) return;
    GhosttySurfacePosition pos{position.x(), position.y()};
    GhosttySelectionGestureGeometry geometry{};
    uint16_t cols = 0;
    ghostty_terminal_get(m_term, GHOSTTY_TERMINAL_DATA_COLS, &cols);
    geometry.columns = cols;
    geometry.cell_width = uint32_t(cellWidth);
    geometry.padding_left = uint32_t(padding);
    geometry.screen_height = uint32_t(screenHeight);
    ghostty_selection_gesture_event_set(m_drag, GHOSTTY_SELECTION_GESTURE_EVENT_OPT_REF, &ref);
    ghostty_selection_gesture_event_set(m_drag, GHOSTTY_SELECTION_GESTURE_EVENT_OPT_POSITION, &pos);
    ghostty_selection_gesture_event_set(m_drag, GHOSTTY_SELECTION_GESTURE_EVENT_OPT_GEOMETRY, &geometry);
    GhosttySelection sel{};
    if (ghostty_selection_gesture_event(m_gesture, m_term, m_drag, &sel) == GHOSTTY_SUCCESS)
        ghostty_terminal_set(m_term, GHOSTTY_TERMINAL_OPT_SELECTION, &sel);
}

void TerminalCore::selectionRelease(QPoint cell) {
    ++m_selectionGeneration;
    GhosttyGridRef ref;
    if (gridRef(cell, ref))
        ghostty_selection_gesture_event_set(m_release, GHOSTTY_SELECTION_GESTURE_EVENT_OPT_REF, &ref);
    else
        ghostty_selection_gesture_event_set(m_release, GHOSTTY_SELECTION_GESTURE_EVENT_OPT_REF, nullptr);
    ghostty_selection_gesture_event(m_gesture, m_term, m_release, nullptr);
}

void TerminalCore::selectionClear() {
    ++m_selectionGeneration;
    ghostty_terminal_set(m_term, GHOSTTY_TERMINAL_OPT_SELECTION, nullptr);
}

bool TerminalCore::hasSelection() const {
    GhosttySelection sel{};
    return ghostty_terminal_get(m_term, GHOSTTY_TERMINAL_DATA_SELECTION, &sel) == GHOSTTY_SUCCESS;
}

TerminalCore::FindResult TerminalCore::find(const QString& needle, int direction) {
    ++m_selectionGeneration;
    FindResult result;
    if (needle.isEmpty()) {
        endFind();
        return result;
    }
    if (!m_search && ghostty_search_new(nullptr, &m_search, m_term) != GHOSTTY_SUCCESS) return result;
    const QByteArray bytes = needle.toUtf8();
    // Resubmitting the same needle keeps the results, so each Enter only
    // catches up with what the terminal printed since.
    GhosttyString s{reinterpret_cast<const uint8_t*>(bytes.constData()), size_t(bytes.size())};
    ghostty_search_set(m_search, GHOSTTY_SEARCH_OPT_NEEDLE, &s);
    ghostty_search_run(m_search);
    const GhosttyResult moved =
        direction < 0 ? ghostty_search_select_prev(m_search) : ghostty_search_select_next(m_search);
    size_t total = 0;
    ghostty_search_get(m_search, GHOSTTY_SEARCH_DATA_TOTAL_MATCHES, &total);
    result.total = int(total);
    if (moved != GHOSTTY_SUCCESS) return result;
    GhosttySelection match{};
    if (ghostty_search_get(m_search, GHOSTTY_SEARCH_DATA_SELECTED_MATCH, &match) == GHOSTTY_SUCCESS)
        ghostty_terminal_set(m_term, GHOSTTY_TERMINAL_OPT_SELECTION, &match);
    size_t index = 0;
    if (ghostty_search_get(m_search, GHOSTTY_SEARCH_DATA_SELECTED_INDEX, &index) == GHOSTTY_SUCCESS)
        result.index = int(index) + 1;
    return result;
}

void TerminalCore::endFind() {
    ++m_selectionGeneration;
    // Freeing releases the search's tracked state inside the terminal; the
    // last match stays selected, so it can still be copied.
    ghostty_search_free(m_search);
    m_search = nullptr;
}

QString TerminalCore::format(const GhosttySelection* selection) const {
    GhosttyFormatter formatter = nullptr;
    if (ghostty_formatter_terminal_new(nullptr, &formatter, m_term) != GHOSTTY_SUCCESS) return {};
    GhosttyFormatterFormat plain = GHOSTTY_FORMATTER_FORMAT_PLAIN;
    ghostty_formatter_set(formatter, GHOSTTY_FORMATTER_OPT_EMIT, &plain);
    bool trim = true;
    ghostty_formatter_set(formatter, GHOSTTY_FORMATTER_OPT_TRIM, &trim);
    // Soft-wrapped lines copy as one line, the way they were printed.
    bool unwrap = true;
    ghostty_formatter_set(formatter, GHOSTTY_FORMATTER_OPT_UNWRAP, &unwrap);
    if (selection) ghostty_formatter_set(formatter, GHOSTTY_FORMATTER_OPT_SELECTION, selection);
    uint8_t* buf = nullptr;
    size_t len = 0;
    QString out;
    if (ghostty_formatter_format_alloc(formatter, nullptr, &buf, &len) == GHOSTTY_SUCCESS) {
        out = QString::fromUtf8(reinterpret_cast<const char*>(buf), qsizetype(len));
        ghostty_free(nullptr, buf, len);
    }
    ghostty_formatter_free(formatter);
    return out;
}

QString TerminalCore::selectionText() const {
    GhosttySelection sel{};
    if (ghostty_terminal_get(m_term, GHOSTTY_TERMINAL_DATA_SELECTION, &sel) != GHOSTTY_SUCCESS) return {};
    return format(&sel);
}

QString TerminalCore::hyperlinkAt(QPoint cell) const {
    GhosttyGridRef ref;
    if (!gridRef(cell, ref)) return {};
    size_t len = 0;
    if (ghostty_grid_ref_hyperlink_uri(&ref, nullptr, 0, &len) != GHOSTTY_OUT_OF_SPACE || len == 0) return {};
    QByteArray uri(qsizetype(len), Qt::Uninitialized);
    if (ghostty_grid_ref_hyperlink_uri(&ref, reinterpret_cast<uint8_t*>(uri.data()), len, &len) != GHOSTTY_SUCCESS)
        return {};
    return QString::fromUtf8(uri.left(qsizetype(len)));
}

QString TerminalCore::rowText(int row, QList<int>* cellStarts) const {
    uint16_t cols = 0;
    ghostty_terminal_get(m_term, GHOSTTY_TERMINAL_DATA_COLS, &cols);
    QString line;
    if (cellStarts) cellStarts->clear();
    uint32_t cps[16];
    for (int x = 0; x < cols; ++x) {
        GhosttyGridRef ref;
        if (!gridRef(QPoint(x, row), ref)) break;
        // A wide character's tail is part of its head: no text of its own,
        // and a click on it lands on the head.
        GhosttyCell cell = 0;
        GhosttyCellWide wide = GHOSTTY_CELL_WIDE_NARROW;
        if (ghostty_grid_ref_cell(&ref, &cell) == GHOSTTY_SUCCESS) ghostty_cell_get(cell, GHOSTTY_CELL_DATA_WIDE, &wide);
        if (wide == GHOSTTY_CELL_WIDE_SPACER_TAIL && cellStarts && !cellStarts->isEmpty()) {
            cellStarts->append(cellStarts->last());
            continue;
        }
        if (cellStarts) cellStarts->append(int(line.size()));
        if (wide == GHOSTTY_CELL_WIDE_SPACER_TAIL) continue;
        size_t n = 0;
        if (ghostty_grid_ref_graphemes(&ref, cps, 16, &n) != GHOSTTY_SUCCESS || n == 0) {
            line += QLatin1Char(' ');
            continue;
        }
        line += QString::fromUcs4(reinterpret_cast<const char32_t*>(cps), qsizetype(std::min<size_t>(n, 16)));
    }
    return line;
}

bool TerminalCore::rowWraps(int row) const {
    GhosttyGridRef ref;
    if (!gridRef(QPoint(0, row), ref)) return false;
    GhosttyRow r = 0;
    if (ghostty_grid_ref_row(&ref, &r) != GHOSTTY_SUCCESS) return false;
    bool wraps = false;
    ghostty_row_get(r, GHOSTTY_ROW_DATA_WRAP, &wraps);
    return wraps;
}

QString TerminalCore::visibleText() const {
    // Read the render state's cells rather than the formatter, so this is
    // exactly what the person sees (the viewport, including when scrolled).
    // A separate render state, so reading never consumes the renderer's dirty
    // rows, and a full copy, since this frame has no previous rows.
    Frame f;
    auto* self = const_cast<TerminalCore*>(this);
    if (!m_readState) ghostty_render_state_new(nullptr, &self->m_readState);
    self->snapshotInto(m_readState, f, false);
    QStringList lines;
    for (const FrameRow& row : f.rows_) {
        QString line;
        for (const FrameCell& c : row.cells) {
            if (c.spacer) continue;
            line += c.text.isEmpty() ? QStringLiteral(" ") : c.text;
        }
        while (line.endsWith(' ')) line.chop(1);
        lines << line;
    }
    while (!lines.isEmpty() && lines.last().isEmpty()) lines.removeLast();
    return lines.join('\n');
}

QStringList TerminalCore::visibleLines(bool markGhost) const {
    Frame f;
    auto* self = const_cast<TerminalCore*>(this);
    if (!m_readState) ghostty_render_state_new(nullptr, &self->m_readState);
    self->snapshotInto(m_readState, f, false);
    QStringList lines;
    for (int y = 0; y < f.rows_.size(); ++y) {
        const auto& cells = f.rows_[y].cells;
        int ghostStart = -1;
        if (markGhost && y == f.cursorY && f.cursorVisible) {
            // A run of faint text starting at the cursor and reaching the end
            // of the row's content is a suggestion, not input.
            int x = f.cursorX;
            while (x < cells.size() && cells[x].text.isEmpty()) ++x;
            if (x < cells.size() && (cells[x].flags & GHOSTTY_STYLE_FLAG_FAINT)) {
                bool allFaint = true;
                for (int k = x; k < cells.size(); ++k)
                    if (!cells[k].text.isEmpty() && !(cells[k].flags & GHOSTTY_STYLE_FLAG_FAINT)) allFaint = false;
                if (allFaint) ghostStart = x;
            }
        }
        QString line, ghost;
        for (int x = 0; x < cells.size(); ++x) {
            const FrameCell& c = cells[x];
            if (c.spacer) continue;
            const QString t = c.text.isEmpty() ? QStringLiteral(" ") : c.text;
            if (ghostStart >= 0 && x >= ghostStart) ghost += t;
            else line += t;
        }
        while (ghost.endsWith(' ')) ghost.chop(1);
        if (!ghost.isEmpty()) {
            while (line.endsWith(' ')) line.chop(1);
            line += QStringLiteral(" ⟦suggested, not typed: %1⟧").arg(ghost);
        }
        while (line.endsWith(' ')) line.chop(1);
        lines << line;
    }
    return lines;
}

QString TerminalCore::screenText() const {
    GhosttyFormatter formatter = nullptr;
    if (ghostty_formatter_terminal_new(nullptr, &formatter, m_term) != GHOSTTY_SUCCESS) return {};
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
    while (out.endsWith('\n') || out.endsWith(' ')) out.chop(1);
    return out;
}

static QString borrowed(GhosttyTerminal term, GhosttyTerminalData key) {
    GhosttyString s{nullptr, 0};
    if (ghostty_terminal_get(term, key, &s) != GHOSTTY_SUCCESS || !s.ptr) return {};
    return QString::fromUtf8(reinterpret_cast<const char*>(s.ptr), qsizetype(s.len));
}

QString TerminalCore::title() const { return borrowed(m_term, GHOSTTY_TERMINAL_DATA_TITLE); }
QString TerminalCore::pwd() const { return borrowed(m_term, GHOSTTY_TERMINAL_DATA_PWD); }

// --- snapshot ----------------------------------------------------------------

bool TerminalCore::snapshot(Frame& frame) {
    if (m_held) return false;
    return snapshotInto(m_render, frame, true);
}

bool TerminalCore::snapshotInto(GhosttyRenderState state, Frame& frame, bool incremental) {
    if (ghostty_render_state_update(state, m_term) != GHOSTTY_SUCCESS) return false;

    GhosttyRenderStateColors colors = GHOSTTY_INIT_SIZED(GhosttyRenderStateColors);
    ghostty_render_state_get(state, GHOSTTY_RENDER_STATE_DATA_COLORS, &colors);
    GhosttyRenderStateCursor cursor = GHOSTTY_INIT_SIZED(GhosttyRenderStateCursor);
    ghostty_render_state_get(state, GHOSTTY_RENDER_STATE_DATA_CURSOR, &cursor);
    uint16_t cols = 0, rows = 0;
    ghostty_render_state_get(state, GHOSTTY_RENDER_STATE_DATA_COLS, &cols);
    ghostty_render_state_get(state, GHOSTTY_RENDER_STATE_DATA_ROWS, &rows);
    GhosttyRenderStateDirty dirty = GHOSTTY_RENDER_STATE_DIRTY_FULL;
    ghostty_render_state_get(state, GHOSTTY_RENDER_STATE_DATA_DIRTY, &dirty);

    // Only rows the engine marks dirty are copied again; a frame of the same
    // size keeps every other row from the last copy. A size or color change
    // copies everything.
    const bool sameShape = frame.cols == cols && frame.rows == rows && frame.rows_.size() == rows &&
                           frame.background == toRgb(colors.background) &&
                           frame.foreground == toRgb(colors.foreground) && frame.selection == m_selectionColor;
    const bool full = !incremental || !sameShape || dirty == GHOSTTY_RENDER_STATE_DIRTY_FULL || m_forceFull;
    m_forceFull = false;

    frame.cols = cols;
    frame.rows = rows;
    frame.background = toRgb(colors.background);
    frame.foreground = toRgb(colors.foreground);
    frame.cursorColor = colors.cursor_has_value ? toRgb(colors.cursor) : frame.foreground;
    frame.selection = m_selectionColor;
    frame.cursorVisible = cursor.visible && cursor.viewport_has_value;
    frame.cursorBlinking = cursor.blinking;
    // viewport_x/y and wide_tail are undefined without viewport_has_value
    // (the cursor is scrolled out of view).
    const bool cursorTail = cursor.viewport_has_value && cursor.wide_tail;
    frame.cursorX = cursor.viewport_has_value ? cursor.viewport_x : 0;
    frame.cursorY = cursor.viewport_has_value ? cursor.viewport_y : 0;
    frame.cursorWide = false;
    frame.cursorStyle = cursor.visual_style;
    frame.rows_.resize(rows);

    // The cursor covers a whole wide character: two cells from its head,
    // whether it sits on the head or on the tail.
    auto resolveCursorWidth = [&] {
        if (!cursor.viewport_has_value) return;
        if (cursorTail && frame.cursorX > 0) {
            --frame.cursorX;
            frame.cursorWide = true;
            return;
        }
        if (frame.cursorY < frame.rows_.size()) {
            const auto& cells = frame.rows_[frame.cursorY].cells;
            frame.cursorWide = frame.cursorX < cells.size() && cells[frame.cursorX].wide;
        }
    };

    if (!full && dirty == GHOSTTY_RENDER_STATE_DIRTY_FALSE) {
        resolveCursorWidth();
        ghostty_render_state_clean(state);
        return true;
    }

    ghostty_render_state_get(state, GHOSTTY_RENDER_STATE_DATA_ROW_ITERATOR, &m_rows);
    int y = 0;
    uint32_t cps[16];
    while (ghostty_render_state_row_iterator_next(m_rows) && y < rows) {
        if (!full) {
            bool rowDirty = true;
            ghostty_render_state_row_get(m_rows, GHOSTTY_RENDER_STATE_ROW_DATA_DIRTY, &rowDirty);
            if (!rowDirty) {
                ++y;
                continue;
            }
        }
        FrameRow& row = frame.rows_[y++];
        row.cells.resize(cols);
        quint64 hash = 1469598103934665603ULL;
        ghostty_render_state_row_get(m_rows, GHOSTTY_RENDER_STATE_ROW_DATA_CELLS, &m_cells);
        int x = 0;
        while (ghostty_render_state_row_cells_next(m_cells) && x < cols) {
            FrameCell& c = row.cells[x++];
            c = FrameCell{};
            GhosttyCell raw = 0;
            ghostty_render_state_row_cells_get(m_cells, GHOSTTY_RENDER_STATE_ROW_CELLS_DATA_RAW, &raw);
            GhosttyCellWide wide = GHOSTTY_CELL_WIDE_NARROW;
            ghostty_cell_get(raw, GHOSTTY_CELL_DATA_WIDE, &wide);
            c.wide = wide == GHOSTTY_CELL_WIDE_WIDE;
            c.spacer = wide == GHOSTTY_CELL_WIDE_SPACER_TAIL || wide == GHOSTTY_CELL_WIDE_SPACER_HEAD;
            ghostty_cell_get(raw, GHOSTTY_CELL_DATA_HAS_HYPERLINK, &c.hyperlink);

            uint32_t len = 0;
            ghostty_render_state_row_cells_get(m_cells, GHOSTTY_RENDER_STATE_ROW_CELLS_DATA_GRAPHEMES_LEN, &len);
            if (len > 0) {
                GhosttyCodepointBuffer g{cps, 16, 0};
                ghostty_render_state_row_cells_get(m_cells, GHOSTTY_RENDER_STATE_ROW_CELLS_DATA_GRAPHEMES_BUF, &g);
                const size_t n = std::min(g.len, g.cap);
                c.codepoint = n ? char32_t(cps[0]) : 0;
                c.text = QString::fromUcs4(reinterpret_cast<const char32_t*>(cps), qsizetype(n));
                for (size_t i = 0; i < n; ++i) hash = mix(hash, cps[i]);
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
                if (m_boldIsBright && (style.flags & GHOSTTY_STYLE_FLAG_BOLD) &&
                    style.fg_color.tag == GHOSTTY_STYLE_COLOR_PALETTE && style.fg_color.value.palette < 8)
                    c.fg = toRgb(colors.palette[style.fg_color.value.palette + 8]);
                if (style.flags & GHOSTTY_STYLE_FLAG_INVERSE) {
                    std::swap(c.fg, c.bg);
                    c.hasBg = true;
                }
            }
            ghostty_render_state_row_cells_get(m_cells, GHOSTTY_RENDER_STATE_ROW_CELLS_DATA_SELECTED, &c.selected);
            hash = mix(hash, (quint64(c.fg) << 32) | c.bg);
            hash = mix(hash, quint64(c.flags) | (quint64(c.hasBg) << 16) | (quint64(c.selected) << 17) |
                                 (quint64(c.underline) << 18) | (quint64(c.wide) << 19) |
                                 (quint64(c.spacer) << 20) | (quint64(c.hyperlink) << 21));
        }
        row.hash = hash;
    }
    resolveCursorWidth();
    ghostty_render_state_clean(state);
    return true;
}

// --- callbacks ---------------------------------------------------------------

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
    emit core(self)->semanticPrompt(int(ev->kind), ev->has_exit_code ? ev->exit_code : 0, ev->has_exit_code);
}

void TerminalCore::onRenderHold(GhosttyTerminal, void* self, bool held) {
    core(self)->m_held = held;
    emit core(self)->renderHoldChanged(held);
}

void TerminalCore::onNotification(GhosttyTerminal, void* self, const GhosttyTerminalDesktopNotification* n) {
    auto str = [](const GhosttyString& s) {
        return QString::fromUtf8(reinterpret_cast<const char*>(s.ptr), qsizetype(s.len));
    };
    emit core(self)->desktopNotification(str(n->title), str(n->body));
}
