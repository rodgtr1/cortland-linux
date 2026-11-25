#pragma once

#include <QElapsedTimer>
#include <QFont>
#include <QPointer>
#include <QQuickItem>
#include <QStringList>
#include <QSet>
#include <QTimer>

#include "terminalcore.h"

class Pty;
class Theme;
class QSGTextNode;

// A terminal pane: a pty, a TerminalCore, and a scene-graph renderer.
//
// Rendering: each frame the engine's render state is copied into a Frame on
// the GUI thread (updatePolish), then drawn in updatePaintNode. Text goes
// through Qt's QSGTextNode, so shaping, fallback fonts, and color emoji come
// from Qt. Each row has its own text node, rebuilt only when that row's
// content hash changes. Box-drawing glyphs, backgrounds, decorations, and
// the cursor are plain colored geometry.
class TerminalView : public QQuickItem {
    Q_OBJECT
    Q_PROPERTY(QString title READ title NOTIFY titleChanged)
    Q_PROPERTY(QString workingDirectory READ workingDirectory WRITE setWorkingDirectory NOTIFY workingDirectoryChanged)
    Q_PROPERTY(QString command READ command WRITE setCommand)
    Q_PROPERTY(QStringList environment READ environment WRITE setEnvironment)
    Q_PROPERTY(QString fontFamily READ fontFamily WRITE setFontFamily NOTIFY metricsChanged)
    Q_PROPERTY(qreal fontSize READ fontSize WRITE setFontSize NOTIFY metricsChanged)
    Q_PROPERTY(int padding READ padding WRITE setPadding NOTIFY metricsChanged)
    Q_PROPERTY(Theme* theme READ theme WRITE setTheme)
    Q_PROPERTY(int columns READ columns NOTIFY gridChanged)
    Q_PROPERTY(int rows READ rows NOTIFY gridChanged)
    Q_PROPERTY(qreal cellWidth READ cellWidth NOTIFY metricsChanged)
    Q_PROPERTY(qreal cellHeight READ cellHeight NOTIFY metricsChanged)
    Q_PROPERTY(qreal scrollPosition READ scrollPosition NOTIFY scrollChanged)
    Q_PROPERTY(qreal scrollSize READ scrollSize NOTIFY scrollChanged)
    Q_PROPERTY(bool scrolledBack READ scrolledBack NOTIFY scrollChanged)
    Q_PROPERTY(bool running READ running NOTIFY runningChanged)
    Q_PROPERTY(bool hasSelection READ hasSelection NOTIFY selectionChanged)
    Q_PROPERTY(qint64 scrollbackLines READ scrollbackLines WRITE setScrollbackLines)
    Q_PROPERTY(bool cursorBlink READ cursorBlink WRITE setCursorBlink)
    Q_PROPERTY(QString cursorShape READ cursorShape WRITE setCursorShape)
    Q_PROPERTY(qreal backgroundOpacity READ backgroundOpacity WRITE setBackgroundOpacity)
    Q_PROPERTY(bool clipboardWrite MEMBER m_clipboardWrite)
    Q_PROPERTY(bool allowHyperlinks MEMBER m_allowHyperlinks)
    Q_PROPERTY(QString shellProgram MEMBER m_shellProgram)
    Q_PROPERTY(QStringList shellArgs MEMBER m_shellArgs)
    Q_PROPERTY(bool dimmed READ dimmed WRITE setDimmed)

public:
    explicit TerminalView(QQuickItem* parent = nullptr);
    ~TerminalView() override;

    QString title() const { return m_title; }
    QString workingDirectory() const;
    void setWorkingDirectory(const QString& dir);
    QString command() const { return m_command; }
    void setCommand(const QString& c) { m_command = c; }
    QStringList environment() const { return m_environment; }
    void setEnvironment(const QStringList& e) { m_environment = e; }
    QString fontFamily() const { return m_font.family(); }
    void setFontFamily(const QString& f);
    qreal fontSize() const { return m_font.pointSizeF(); }
    void setFontSize(qreal s);
    int padding() const { return m_padding; }
    void setPadding(int p);
    Theme* theme() const { return m_theme; }
    void setTheme(Theme* theme);
    int columns() const { return m_cols; }
    int rows() const { return m_rows; }
    qreal cellWidth() const { return m_cellW; }
    qreal cellHeight() const { return m_cellH; }
    qreal scrollPosition() const;
    qreal scrollSize() const;
    bool scrolledBack() const { return !m_scroll.atBottom(); }
    bool running() const { return m_running; }
    bool hasSelection() const { return m_hasSelection; }
    qint64 scrollbackLines() const { return m_scrollbackLines; }
    void setScrollbackLines(qint64 lines);
    bool cursorBlink() const { return m_cursorBlinkEnabled; }
    void setCursorBlink(bool on);
    QString cursorShape() const { return m_cursorShape; }
    void setCursorShape(const QString& shape);
    qreal backgroundOpacity() const { return m_opacity; }
    void setBackgroundOpacity(qreal o);
    bool dimmed() const { return m_dimmed; }
    void setDimmed(bool d);

    TerminalCore* core() const { return m_core; }
    Pty* pty() const { return m_pty; }

    Q_INVOKABLE void sendText(const QString& text);
    Q_INVOKABLE void paste(const QString& text);
    Q_INVOKABLE void pasteClipboard();
    Q_INVOKABLE void copySelection();
    Q_INVOKABLE void scrollToFraction(qreal fraction);
    Q_INVOKABLE void scrollPage(int direction);
    Q_INVOKABLE void jumpToPrompt(int direction);
    Q_INVOKABLE QString visibleText() const;
    Q_INVOKABLE void zoom(qreal delta);
    Q_INVOKABLE void resetZoom();
    // True when something other than the shell is in the foreground, so
    // closing the pane would interrupt it.
    Q_INVOKABLE bool hasRunningProcess() const;
    Q_INVOKABLE QString foregroundProcess() const;

signals:
    void titleChanged();
    void workingDirectoryChanged();
    void metricsChanged();
    void gridChanged();
    void scrollChanged();
    void runningChanged();
    void selectionChanged();
    void finished(int exitCode);
    void bell();
    void unknownOsc(const QString& content);
    void semanticPrompt(int kind, int exitCode, bool hasExitCode);
    void desktopNotification(const QString& title, const QString& body);
    void outputReceived(const QByteArray& data);
    void linkActivated(const QString& url);

protected:
    void componentComplete() override;
    void geometryChange(const QRectF& newGeometry, const QRectF& oldGeometry) override;
    void itemChange(ItemChange change, const ItemChangeData& value) override;
    void updatePolish() override;
    QSGNode* updatePaintNode(QSGNode* old, UpdatePaintNodeData*) override;
    void releaseResources() override;

    void keyPressEvent(QKeyEvent* event) override;
    void keyReleaseEvent(QKeyEvent* event) override;
    void inputMethodEvent(QInputMethodEvent* event) override;
    QVariant inputMethodQuery(Qt::InputMethodQuery query) const override;
    void mousePressEvent(QMouseEvent* event) override;
    void mouseMoveEvent(QMouseEvent* event) override;
    void mouseReleaseEvent(QMouseEvent* event) override;
    void mouseDoubleClickEvent(QMouseEvent* event) override;
    void hoverMoveEvent(QHoverEvent* event) override;
    void wheelEvent(QWheelEvent* event) override;
    void focusInEvent(QFocusEvent* event) override;
    void focusOutEvent(QFocusEvent* event) override;

private:
    void start();
    void updateMetrics();
    void relayout();
    void requestFrame();
    void applyTheme();
    void resetBlink();
    void refreshScroll();
    bool sendKey(QKeyEvent* event, GhosttyKeyAction action);
    QPoint cellAt(QPointF pos) const;
    bool reportMouse(GhosttyMouseAction action, Qt::MouseButton button, Qt::KeyboardModifiers mods,
                     QPointF pos, Qt::MouseButtons held);
    QString linkAt(QPoint cell) const;
    bool isGridSafe(char32_t cp);

    TerminalCore* m_core = nullptr;
    Pty* m_pty = nullptr;
    QPointer<Theme> m_theme;
    Frame m_frame;
    bool m_frameDirty = true;
    quint64 m_renderGeneration = 1;  // bumps when fonts or colors change

    QFont m_font;
    qreal m_baseFontSize = 11;
    QString m_command;
    QStringList m_environment;
    QString m_startDirectory;
    QString m_oscDirectory;
    QString m_title;
    qreal m_cellW = 8, m_cellH = 16, m_ascent = 12, m_line = 1, m_underlineY = 14;
    qreal m_dpr = 1;
    int m_cols = 80, m_rows = 24;
    int m_padding = 8;
    bool m_running = false;
    bool m_started = false;
    bool m_hasSelection = false;
    qint64 m_scrollbackLines = 10000;
    ScrollState m_scroll;
    qreal m_wheelAccumulator = 0;

    bool m_selecting = false;
    bool m_cursorBlinkEnabled = true;
    bool m_blinkOn = true;
    QTimer m_blinkTimer;
    QString m_preedit;
    QHash<char32_t, bool> m_safeCache;
    // Keys whose press reached the program; a release is sent only for these,
    // so a key that triggered an app shortcut never reports a stray release.
    QSet<int> m_pressedKeys;
    quint64 m_cursorBlinkGeneration = 0;
    QString m_cursorShape = "block";
    qreal m_opacity = 1.0;
    bool m_dimmed = false;
    bool m_clipboardWrite = true;
    bool m_allowHyperlinks = true;
    QString m_shellProgram;
    QStringList m_shellArgs;
};
