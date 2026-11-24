#pragma once

#include <QFont>
#include <QQuickPaintedItem>
#include <QStringList>
#include "terminalcore.h"

class Pty;

// A terminal pane: a pty, a TerminalCore, and a painter. The prototype draws
// with QPainter; the real renderer will be a scene-graph glyph atlas.
class TerminalItem : public QQuickPaintedItem {
    Q_OBJECT
    Q_PROPERTY(QString title READ title NOTIFY titleChanged)
    Q_PROPERTY(QString command READ command WRITE setCommand)
    Q_PROPERTY(QString fontFamily READ fontFamily WRITE setFontFamily)
    Q_PROPERTY(qreal fontSize READ fontSize WRITE setFontSize)
    Q_PROPERTY(QString themeDir READ themeDir WRITE setThemeDir)
public:
    explicit TerminalItem(QQuickItem* parent = nullptr);

    QString title() const { return m_title; }
    QString command() const { return m_command; }
    void setCommand(const QString& c) { m_command = c; }
    QString fontFamily() const { return m_font.family(); }
    void setFontFamily(const QString& f);
    qreal fontSize() const { return m_font.pointSizeF(); }
    void setFontSize(qreal s);
    QString themeDir() const { return m_themeDir; }
    void setThemeDir(const QString& d) { m_themeDir = d; }

    Q_INVOKABLE void typeText(const QString& text);
    Q_INVOKABLE QString visibleText();
    Q_INVOKABLE int columns() const { return m_cols; }
    Q_INVOKABLE int rows() const { return m_rows; }

    void paint(QPainter* painter) override;

    // Stats for the benchmark checklist.
    qint64 bytesProcessed() const { return m_bytes; }
    qint64 framesPainted() const { return m_frames; }

signals:
    void titleChanged();
    void unknownOsc(const QString& content);
    void finished(int exitCode);

protected:
    void componentComplete() override;
    void geometryChange(const QRectF& newGeometry, const QRectF& oldGeometry) override;
    void keyPressEvent(QKeyEvent* event) override;
    void keyReleaseEvent(QKeyEvent* event) override;
    void wheelEvent(QWheelEvent* event) override;
    void mousePressEvent(QMouseEvent* event) override;
    void focusInEvent(QFocusEvent* event) override;

private:
    void updateMetrics();
    void relayout();
    void scheduleFrame();
    void loadTheme();
    bool sendKey(QKeyEvent* event, GhosttyKeyAction action);

    TerminalCore* m_core = nullptr;
    Pty* m_pty = nullptr;
    Frame m_frame;
    QFont m_font;
    QFont m_boldFont;
    QString m_command;
    QString m_title;
    QString m_themeDir;
    qreal m_cellW = 8, m_cellH = 16, m_ascent = 12;
    int m_cols = 80, m_rows = 24;
    int m_padding = 8;
    bool m_framePending = false;
    qint64 m_bytes = 0;
    qint64 m_frames = 0;
};
