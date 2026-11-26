#include "linegutter.h"

#include <QAbstractTextDocumentLayout>
#include <QFontMetricsF>
#include <QPainter>
#include <QTextBlock>
#include <QTextDocument>
#include <QTextLayout>

LineGutter::LineGutter(QQuickItem* parent) : QQuickPaintedItem(parent) {
    setAntialiasing(true);
}

void LineGutter::setDocument(QQuickTextDocument* d) {
    if (d == m_document) return;
    if (m_document && m_document->textDocument()) disconnect(m_document->textDocument(), nullptr, this, nullptr);
    m_document = d;
    if (QTextDocument* doc = d ? d->textDocument() : nullptr) {
        const auto refresh = [this] {
            const int digits = int(QString::number(std::max(1, m_document->textDocument()->blockCount())).size());
            if (digits != m_digits) {
                m_digits = digits;
                emit neededWidthChanged();
            }
            update();
        };
        connect(doc, &QTextDocument::blockCountChanged, this, refresh);
        connect(doc, &QTextDocument::contentsChanged, this, [this] { update(); });
        connect(doc->documentLayout(), &QAbstractTextDocumentLayout::update, this, [this] { update(); });
        connect(doc->documentLayout(), &QAbstractTextDocumentLayout::documentSizeChanged, this, [this] { update(); });
        refresh();
    }
    emit documentChanged();
    update();
}

void LineGutter::setContentY(qreal y) {
    if (qFuzzyCompare(y, m_contentY)) return;
    m_contentY = y;
    emit contentYChanged();
    update();
}

void LineGutter::setTextTop(qreal y) {
    if (qFuzzyCompare(y, m_textTop)) return;
    m_textTop = y;
    emit textTopChanged();
    update();
}

void LineGutter::setFont(const QFont& f) {
    if (f == m_font) return;
    m_font = f;
    emit fontChanged();
    emit neededWidthChanged();
    update();
}

void LineGutter::setColor(const QColor& c) {
    if (c == m_color) return;
    m_color = c;
    emit colorChanged();
    update();
}

void LineGutter::setCurrentColor(const QColor& c) {
    if (c == m_currentColor) return;
    m_currentColor = c;
    emit currentColorChanged();
    update();
}

void LineGutter::setCurrentLine(int line) {
    if (line == m_currentLine) return;
    m_currentLine = line;
    emit currentLineChanged();
    update();
}

qreal LineGutter::neededWidth() const {
    QFont f = m_font;
    const QFontMetricsF fm(f);
    return std::ceil(fm.horizontalAdvance(QString(std::max(2, m_digits), u'9')) + 24);
}

void LineGutter::paint(QPainter* painter) {
    QTextDocument* doc = m_document ? m_document->textDocument() : nullptr;
    if (!doc) return;
    QAbstractTextDocumentLayout* layout = doc->documentLayout();
    painter->setFont(m_font);
    const qreal right = width() - 12;
    // The first block on screen: what sits at the top edge of the view.
    const qreal top = m_contentY - m_textTop;
    int position = layout->hitTest(QPointF(1, std::max<qreal>(0, top)), Qt::FuzzyHit);
    QTextBlock block = doc->findBlock(std::max(0, position));
    if (!block.isValid()) block = doc->begin();
    // A wrapped block above may still show its tail: step back one.
    if (block.previous().isValid()) block = block.previous();
    const QFontMetricsF fm(m_font);
    for (; block.isValid(); block = block.next()) {
        const QRectF r = layout->blockBoundingRect(block);
        const qreal y = r.top() + m_textTop - m_contentY;
        if (y > height()) break;
        if (y + r.height() < 0 || !block.isVisible()) continue;
        qreal baseline = y + fm.ascent();
        if (QTextLayout* tl = block.layout(); tl && tl->lineCount() > 0) {
            const QTextLine line = tl->lineAt(0);
            baseline = y + line.y() + line.ascent();
        }
        const QString number = QString::number(block.blockNumber() + 1);
        painter->setPen(block.blockNumber() == m_currentLine ? m_currentColor : m_color);
        painter->drawText(QPointF(right - fm.horizontalAdvance(number), baseline), number);
    }
}
