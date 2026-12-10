#include "markdowntext.h"

#include "editor/markdownreader.h"

#include <QTextDocument>
#include <QTimer>

void MarkdownText::setDocument(QQuickTextDocument* d) {
    if (m_document == d) return;
    m_document = d;
    emit changed();
    scheduleRender();
}

void MarkdownText::setMarkdown(const QString& m) {
    if (m_markdown == m) return;
    m_markdown = m;
    emit changed();
    // Rendered at once, so the text never shows stale or raw for a frame.
    render();
}

// Many properties change together (a theme switch): render once after them.
void MarkdownText::scheduleRender() {
    if (m_pending) return;
    m_pending = true;
    QTimer::singleShot(0, this, [this] {
        if (m_pending) render();
    });
}

void MarkdownText::render() {
    m_pending = false;
    if (!m_document || !m_document->textDocument()) return;
    markdownreader::Style s;
    s.body = QFont(m_fontFamily);
    s.body.setPixelSize(std::max(1, m_pixelSize));
    s.code = QFont(m_codeFamily.isEmpty() ? QStringLiteral("monospace") : m_codeFamily);
    s.code.setStyleHint(QFont::Monospace);
    s.code.setPixelSize(std::max(1, m_pixelSize - 1));
    s.secondary = m_secondary;
    s.muted = m_muted;
    s.link = m_link;
    s.codeBackground = m_codeBackground;
    s.heading = m_heading;
    s.compact = true;
    markdownreader::render(m_document->textDocument(), m_markdown, m_baseDirectory, s);
    emit rendered();
    updateFills();
}

void MarkdownText::updateFills() {
    QVariantList out;
    if (m_document && m_document->textDocument())
        for (const QRectF& r : markdownreader::fills(m_document->textDocument()))
            out << QVariantMap{{"y", r.y()}, {"height", r.height()}};
    if (out == m_fills) return;
    m_fills = out;
    emit fillsChanged();
}

QString MarkdownText::localTarget(const QString& link, const QString& baseDirectory) const {
    if (baseDirectory.isEmpty() && !link.startsWith('/') && !link.startsWith("file:")) return {};
    return markdownreader::localTarget(link, baseDirectory);
}

QString MarkdownText::plainText() const {
    return m_document && m_document->textDocument() ? m_document->textDocument()->toPlainText() : QString();
}
