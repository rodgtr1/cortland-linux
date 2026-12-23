#pragma once

#include <QByteArray>
#include <QObject>
#include <QPoint>
#include <QRgb>
#include <QString>
#include <QVector>
#include <ghostty/vt.h>

#include "theme.h"

// One cell of a frame, resolved to colors and text, so the renderer never
// touches the engine.
struct FrameCell {
    QString text;          // empty = blank cell
    char32_t codepoint = 0;  // first codepoint, for procedural glyphs
    QRgb fg = 0;
    QRgb bg = 0;
    bool hasBg = false;
    bool wide = false;     // first half of a double-width character
    bool spacer = false;   // second half of one; draw nothing
    bool selected = false;
    bool hyperlink = false;
    GhosttyStyleFlags flags = 0;
    bool underline = false;
};

struct FrameRow {
    QVector<FrameCell> cells;
    quint64 hash = 0;  // content hash, so the renderer can reuse unchanged rows
};

struct Frame {
    int cols = 0;
    int rows = 0;
    QRgb background = 0;
    QRgb foreground = 0;
    QRgb cursorColor = 0;
    QRgb selection = 0;
    bool cursorVisible = false;
    bool cursorBlinking = false;
    int cursorX = 0;
    int cursorY = 0;
    bool cursorWide = false;
    GhosttyCursorStyle cursorStyle = GHOSTTY_CURSOR_STYLE_BLOCK;
    QVector<FrameRow> rows_;
};

struct ScrollState {
    quint64 total = 0;   // rows in scrollback plus the screen
    quint64 offset = 0;  // first visible row
    quint64 length = 0;  // visible rows
    bool atBottom() const { return offset + length >= total; }
};

// Everything the rest of the app needs from a terminal engine, with
// libghostty-vt behind it. Not thread safe; use it on the main thread only.
class TerminalCore : public QObject {
    Q_OBJECT
public:
    TerminalCore(int cols, int rows, QObject* parent = nullptr);
    ~TerminalCore() override;

    void feed(const QByteArray& bytes);
    void resize(int cols, int rows, int cellWidth, int cellHeight, int padding);
    void setPalette(const TerminalPalette& palette);
    // `[font] bold_is_bright`: bold text in one of the eight normal palette
    // colors draws in its bright twin, as in xterm and the Mac app.
    void setBoldIsBright(bool on) {
        if (on == m_boldIsBright) return;
        m_boldIsBright = on;
        m_forceFull = true;
    }
    void setScrollbackLines(qint64 lines);
    // The cursor programs reset to: "block", "ibeam" (a bar), or "underline".
    void setDefaultCursor(const QString& shape, bool blink);

    // Input. Each returns the bytes to send to the pty (empty when nothing
    // should be sent in the current mode).
    QByteArray encodeKey(GhosttyKey key, GhosttyMods mods, GhosttyKeyAction action,
                         const QString& text, uint32_t unshiftedCodepoint, bool composing = false,
                         GhosttyMods consumedMods = 0);
    QByteArray encodePaste(const QString& text);
    // Mouse reporting to the program, when it asked for it. Positions are in
    // device pixels relative to the view, the units resize() takes.
    QByteArray encodeMouse(GhosttyMouseAction action, GhosttyMouseButton button, GhosttyMods mods,
                           QPointF position, bool anyButtonPressed);
    QByteArray encodeFocus(bool focused);
    bool mouseTracking() const;
    bool alternateScreen() const;
    bool modeEnabled(GhosttyMode mode) const;

    // Viewport scrolling. delta < 0 scrolls up into scrollback.
    void scrollRows(int delta);
    void scrollPrompts(int delta);
    void scrollToBottom();
    void scrollToRow(quint64 row);
    ScrollState scrollState() const;

    // Selection, driven by pointer gestures. Cells are viewport coordinates.
    void selectionPress(QPoint cell, QPointF position, quint64 timeNs);
    void selectionDrag(QPoint cell, QPointF position, int cellWidth, int padding, int screenHeight);
    void selectionRelease(QPoint cell);
    void selectionClear();
    bool hasSelection() const;
    QString selectionText() const;
    // Bumped by every selection change made here (gestures, clear, find), so
    // a caller can keep a selection's text until it changes. Output can
    // still change what it covers.
    quint64 selectionGeneration() const { return m_selectionGeneration; }

    // Find in scrollback and screen. direction > 0 moves to the next match
    // upward from the bottom (newest first), < 0 back down; both wrap. The
    // match becomes the selection and is scrolled into view. Returns the
    // 1-based position of the selected match (0 when none) and the total.
    struct FindResult {
        int index = 0;
        int total = 0;
    };
    FindResult find(const QString& needle, int direction);
    void endFind();

    // The OSC 8 hyperlink under a viewport cell, if any.
    QString hyperlinkAt(QPoint cell) const;
    // The text of one viewport row, for URL detection. `cellStarts`, when
    // given, gets each cell's offset into the text: a wide character, an
    // emoji or a combining mark is not one QChar per cell.
    QString rowText(int row, QList<int>* cellStarts = nullptr) const;
    // Whether viewport row `row` soft-wraps into the next one.
    bool rowWraps(int row) const;

    // Text of the visible screen.
    QString visibleText() const;
    // The viewport's rows, trailing spaces trimmed, blank rows kept. With
    // `markGhost`, dim suggestion text after the cursor (a shell's or agent's
    // autosuggestion) is wrapped as ⟦suggested, not typed: …⟧.
    QStringList visibleLines(bool markGhost) const;
    // The active screen's scrollback and screen as plain text, one line per
    // row, trailing blank rows dropped.
    QString screenText() const;
    QString title() const;
    QString pwd() const;

    // Copies the current state into `frame`. Returns false while the program
    // holds rendering (synchronized output), so the caller keeps the old frame.
    bool snapshot(Frame& frame);
    bool renderHeld() const { return m_held; }

signals:
    void writeToPty(const QByteArray& data);
    void titleChanged(const QString& title);
    void pwdChanged(const QString& pwd);
    void bell();
    void clipboardWrite(const QString& text);
    void unknownOsc(const QByteArray& content);
    void semanticPrompt(int kind, int exitCode, bool hasExitCode);
    void renderHoldChanged(bool held);
    void desktopNotification(const QString& title, const QString& body);

private:
    static void onWritePty(GhosttyTerminal, void* self, const uint8_t* data, size_t len);
    static void onTitle(GhosttyTerminal, void* self);
    static void onPwd(GhosttyTerminal, void* self);
    static void onBell(GhosttyTerminal, void* self);
    static void onClipboardWrite(GhosttyTerminal, void* self, const GhosttyClipboardWrite* write);
    static void onUnknown(GhosttyTerminal, void* self, const GhosttyTerminalUnknownSequence* seq);
    static void onSemanticPrompt(GhosttyTerminal, void* self, const GhosttyTerminalSemanticPrompt* ev);
    static void onRenderHold(GhosttyTerminal, void* self, bool held);
    static void onNotification(GhosttyTerminal, void* self, const GhosttyTerminalDesktopNotification* n);

    bool gridRef(QPoint cell, GhosttyGridRef& out) const;
    // forPaint: copies only what changed since the last paint, and marks it
    // painted. Otherwise copies everything and leaves the marks alone.
    bool copyScreen(Frame& frame, bool forPaint);
    QString format(const GhosttySelection* selection) const;

    GhosttyTerminal m_term = nullptr;
    // The only one: an update clears the terminal's own changed-row marks, so
    // with a second, each would miss the rows the other took.
    GhosttyRenderState m_render = nullptr;
    GhosttyRenderStateRowIterator m_rows = nullptr;
    GhosttyRenderStateRowCells m_cells = nullptr;
    GhosttyKeyEncoder m_keys = nullptr;
    GhosttyKeyEvent m_keyEvent = nullptr;
    GhosttyMouseEncoder m_mouse = nullptr;
    GhosttyMouseEvent m_mouseEvent = nullptr;
    GhosttySelectionGesture m_gesture = nullptr;
    GhosttySelectionGestureEvent m_press = nullptr, m_drag = nullptr, m_release = nullptr;
    QRgb m_selectionColor = qRgb(0x29, 0x2e, 0x42);
    quint64 m_selectionGeneration = 0;
    bool m_boldIsBright = false;
    bool m_forceFull = false;
    bool m_held = false;
    GhosttySearch m_search = nullptr;
};
