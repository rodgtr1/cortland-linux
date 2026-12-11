#pragma once

#include <QColor>
#include <QObject>
#include <QPointer>
#include <QQuickTextDocument>
#include <QVariantList>

// Markdown rendered into a read-only TextEdit's document, styled like the
// editor's read mode (editor/markdownreader) but for a panel: the queue
// drawer's spec and report (QueueMarkdown.qml). Declarative: it renders again
// whenever the text, the base directory or any part of the style changes, so
// it follows theme changes.
class MarkdownText : public QObject {
    Q_OBJECT
    Q_PROPERTY(QQuickTextDocument* document READ document WRITE setDocument NOTIFY changed)
    Q_PROPERTY(QString markdown READ markdown WRITE setMarkdown NOTIFY changed)
    // Relative links and images resolve against it.
    Q_PROPERTY(QString baseDirectory MEMBER m_baseDirectory WRITE setBaseDirectory NOTIFY changed)
    Q_PROPERTY(QString fontFamily MEMBER m_fontFamily WRITE setFontFamily NOTIFY changed)
    Q_PROPERTY(QString codeFamily MEMBER m_codeFamily WRITE setCodeFamily NOTIFY changed)
    Q_PROPERTY(int pixelSize MEMBER m_pixelSize WRITE setPixelSize NOTIFY changed)
    Q_PROPERTY(QColor headingColor MEMBER m_heading WRITE setHeadingColor NOTIFY changed)
    Q_PROPERTY(QColor secondaryColor MEMBER m_secondary WRITE setSecondaryColor NOTIFY changed)
    Q_PROPERTY(QColor mutedColor MEMBER m_muted WRITE setMutedColor NOTIFY changed)
    Q_PROPERTY(QColor linkColor MEMBER m_link WRITE setLinkColor NOTIFY changed)
    Q_PROPERTY(QColor codeBackground MEMBER m_codeBackground WRITE setCodeBackground NOTIFY changed)
    // Where code blocks sit, [{y, height}] in document coordinates, for the
    // fills a TextEdit doesn't draw. Measure again with updateFills() once the
    // TextEdit has laid out (after a resize).
    Q_PROPERTY(QVariantList fills READ fills NOTIFY fillsChanged)

public:
    using QObject::QObject;

    QQuickTextDocument* document() const { return m_document; }
    void setDocument(QQuickTextDocument* d);
    QString markdown() const { return m_markdown; }
    void setMarkdown(const QString& m);
    void setBaseDirectory(const QString& v) { set(m_baseDirectory, v); }
    void setFontFamily(const QString& v) { set(m_fontFamily, v); }
    void setCodeFamily(const QString& v) { set(m_codeFamily, v); }
    void setPixelSize(int v) { set(m_pixelSize, v); }
    void setHeadingColor(const QColor& v) { set(m_heading, v); }
    void setSecondaryColor(const QColor& v) { set(m_secondary, v); }
    void setMutedColor(const QColor& v) { set(m_muted, v); }
    void setLinkColor(const QColor& v) { set(m_link, v); }
    void setCodeBackground(const QColor& v) { set(m_codeBackground, v); }
    QVariantList fills() const { return m_fills; }

    Q_INVOKABLE void updateFills();
    // The existing local file a link points at, relative links resolved
    // against `baseDirectory`; empty when it isn't one.
    Q_INVOKABLE QString localTarget(const QString& link, const QString& baseDirectory) const;
    // The rendered text as plain text (what a reader sees).
    Q_INVOKABLE QString plainText() const;

signals:
    void changed();
    void fillsChanged();
    void rendered();

private:
    template <typename T> void set(T& field, const T& value) {
        if (field == value) return;
        field = value;
        emit changed();
        scheduleRender();
    }
    void scheduleRender();
    void render();

    QPointer<QQuickTextDocument> m_document;
    QString m_markdown;
    QString m_baseDirectory;
    QString m_fontFamily;
    QString m_codeFamily = QStringLiteral("monospace");
    int m_pixelSize = 13;
    QColor m_heading, m_secondary, m_muted, m_link, m_codeBackground;
    QVariantList m_fills;
    bool m_pending = false;
};
