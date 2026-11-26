#pragma once

#include <QColor>
#include <QFont>
#include <QPointer>
#include <QQuickPaintedItem>
#include <QQuickTextDocument>

// The editor's line numbers: drawn beside the text from the document's own
// layout, so a wrapped line keeps one number on its first row. Only the
// rows on screen are painted.
class LineGutter : public QQuickPaintedItem {
    Q_OBJECT
    Q_PROPERTY(QQuickTextDocument* document READ document WRITE setDocument NOTIFY documentChanged)
    // The text's scroll offset, and where the text starts inside the
    // TextEdit (its top padding).
    Q_PROPERTY(qreal contentY READ contentY WRITE setContentY NOTIFY contentYChanged)
    Q_PROPERTY(qreal textTop READ textTop WRITE setTextTop NOTIFY textTopChanged)
    Q_PROPERTY(QFont font READ font WRITE setFont NOTIFY fontChanged)
    Q_PROPERTY(QColor color READ color WRITE setColor NOTIFY colorChanged)
    Q_PROPERTY(QColor currentColor READ currentColor WRITE setCurrentColor NOTIFY currentColorChanged)
    // 0-based block of the caret, drawn in currentColor.
    Q_PROPERTY(int currentLine READ currentLine WRITE setCurrentLine NOTIFY currentLineChanged)
    // Enough room for the widest number, plus margins.
    Q_PROPERTY(qreal neededWidth READ neededWidth NOTIFY neededWidthChanged)

public:
    explicit LineGutter(QQuickItem* parent = nullptr);

    QQuickTextDocument* document() const { return m_document; }
    void setDocument(QQuickTextDocument* d);
    qreal contentY() const { return m_contentY; }
    void setContentY(qreal y);
    qreal textTop() const { return m_textTop; }
    void setTextTop(qreal y);
    QFont font() const { return m_font; }
    void setFont(const QFont& f);
    QColor color() const { return m_color; }
    void setColor(const QColor& c);
    QColor currentColor() const { return m_currentColor; }
    void setCurrentColor(const QColor& c);
    int currentLine() const { return m_currentLine; }
    void setCurrentLine(int line);
    qreal neededWidth() const;

    void paint(QPainter* painter) override;

signals:
    void documentChanged();
    void contentYChanged();
    void textTopChanged();
    void fontChanged();
    void colorChanged();
    void currentColorChanged();
    void currentLineChanged();
    void neededWidthChanged();

private:
    QPointer<QQuickTextDocument> m_document;
    qreal m_contentY = 0;
    qreal m_textTop = 0;
    QFont m_font;
    QColor m_color{Qt::gray};
    QColor m_currentColor{Qt::white};
    int m_currentLine = -1;
    int m_digits = 1;
};
