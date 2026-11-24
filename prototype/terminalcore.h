#pragma once

#include <QByteArray>
#include <QObject>
#include <QRgb>
#include <QString>
#include <QVector>
#include <ghostty/vt.h>

// One cell of a frame, already resolved to colors and text so the renderer
// never touches the engine.
struct FrameCell {
    QString text;          // empty = blank cell
    QRgb fg = 0;
    QRgb bg = 0;
    bool hasBg = false;
    bool wide = false;     // first half of a double-width character
    bool spacer = false;   // second half of one; draw nothing
    bool selected = false;
    GhosttyStyleFlags flags = 0;
    bool underline = false;
};

struct Frame {
    int cols = 0;
    int rows = 0;
    QRgb background = 0;
    QRgb foreground = 0;
    QRgb cursorColor = 0;
    bool cursorVisible = false;
    int cursorX = 0;
    int cursorY = 0;
    GhosttyCursorStyle cursorStyle = GHOSTTY_CURSOR_STYLE_BLOCK;
    QVector<QVector<FrameCell>> cells;
};

// The seed of the app's TerminalCore interface: everything the rest of the
// app needs from a terminal engine, with libghostty-vt behind it. Not thread
// safe; use it from the main thread only.
class TerminalCore : public QObject {
    Q_OBJECT
public:
    TerminalCore(int cols, int rows, QObject* parent = nullptr);
    ~TerminalCore() override;

    void feed(const QByteArray& bytes);
    void resize(int cols, int rows, int cellWidth, int cellHeight);
    void setPalette(QRgb foreground, QRgb background, QRgb cursor, const QVector<QRgb>& sixteen);

    // Input. Returns the bytes to send to the pty (empty when the key
    // produces nothing in the current mode).
    QByteArray encodeKey(GhosttyKey key, GhosttyMods mods, GhosttyKeyAction action,
                         const QString& text, uint32_t unshiftedCodepoint);
    QByteArray encodePaste(const QString& text);
    bool mouseTracking() const;
    bool alternateScreen() const;

    // Viewport scrolling. delta < 0 scrolls up into scrollback.
    void scrollRows(int delta);
    void scrollPrompts(int delta);
    void scrollToBottom();

    // Text of the visible screen, for `pane read --source visible`.
    QString visibleText();
    QString title() const;
    QString pwd() const;

    // Copies the current state into `frame`. Returns false while the program
    // holds rendering (synchronized output), so the caller keeps the old frame.
    bool snapshot(Frame& frame);

signals:
    void writeToPty(const QByteArray& data);
    void titleChanged(const QString& title);
    void pwdChanged(const QString& pwd);
    void bell();
    void clipboardWrite(const QString& text);
    void unknownOsc(const QByteArray& content);
    void semanticPrompt(int kind);
    void renderHoldChanged(bool held);

private:
    static void onWritePty(GhosttyTerminal, void* self, const uint8_t* data, size_t len);
    static void onTitle(GhosttyTerminal, void* self);
    static void onPwd(GhosttyTerminal, void* self);
    static void onBell(GhosttyTerminal, void* self);
    static void onClipboardWrite(GhosttyTerminal, void* self, const GhosttyClipboardWrite* write);
    static void onUnknown(GhosttyTerminal, void* self, const GhosttyTerminalUnknownSequence* seq);
    static void onSemanticPrompt(GhosttyTerminal, void* self, const GhosttyTerminalSemanticPrompt* ev);
    static void onRenderHold(GhosttyTerminal, void* self, bool held);

    GhosttyTerminal m_term = nullptr;
    GhosttyRenderState m_render = nullptr;
    GhosttyRenderStateRowIterator m_rows = nullptr;
    GhosttyRenderStateRowCells m_cells = nullptr;
    GhosttyKeyEncoder m_keys = nullptr;
    GhosttyKeyEvent m_keyEvent = nullptr;
    bool m_held = false;
};
