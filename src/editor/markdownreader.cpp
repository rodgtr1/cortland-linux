#include "markdownreader.h"

#include <QAbstractTextDocumentLayout>
#include <QDir>
#include <QFileInfo>
#include <QImageReader>
#include <QRegularExpression>
#include <QTextBlock>
#include <QTextCursor>
#include <QTextDocument>
#include <QTextFragment>
#include <QTextLayout>

namespace markdownreader {

bool isMarkdown(const QString& extension) {
    const QString e = extension.toLower();
    return e == "md" || e == "markdown" || e == "mdx";
}

void splitFrontMatter(const QString& markdown, QString& frontMatter, QString& body) {
    frontMatter.clear();
    body = markdown;
    const QStringList lines = markdown.split('\n');
    if (lines.size() < 2 || lines[0].trimmed() != "---") return;
    for (int i = 1; i < lines.size(); ++i) {
        const QString t = lines[i].trimmed();
        if (t == "---" || t == "...") {
            frontMatter = lines.mid(1, i - 1).join('\n');
            body = lines.mid(i + 1).join('\n');
            return;
        }
    }
}

QString expandWikilinks(const QString& markdown) {
    if (!markdown.contains("[[")) return markdown;
    static const QRegularExpression re(R"(\[\[([^\]\|#]+)(?:#[^\]\|]*)?(?:\|([^\]]+))?\]\])");
    QStringList out;
    bool inFence = false;
    for (const QString& line : markdown.split('\n')) {
        const QString t = line.trimmed();
        if (t.startsWith("```") || t.startsWith("~~~")) {
            inFence = !inFence;
            out << line;
            continue;
        }
        if (inFence) {
            out << line;
            continue;
        }
        QString rewritten;
        qsizetype cursor = 0;
        auto it = re.globalMatch(line);
        while (it.hasNext()) {
            const auto m = it.next();
            rewritten += line.mid(cursor, m.capturedStart() - cursor);
            const QString target = m.captured(1).trimmed();
            const QString label = m.capturedLength(2) > 0 ? m.captured(2).trimmed() : target;
            const QString file = QFileInfo(target).suffix().isEmpty() ? target + ".md" : target;
            const QString encoded = QString::fromUtf8(QUrl::toPercentEncoding(file, "/"));
            rewritten += "[" + label + "](" + encoded + ")";
            cursor = m.capturedEnd();
        }
        rewritten += line.mid(cursor);
        out << rewritten;
    }
    return out.join('\n');
}

// Marks a block that gets a fill behind it.
static constexpr int kFill = QTextFormat::UserProperty + 7;

static constexpr qreal kHeadingScale[] = {1.0, 1.9, 1.5, 1.25, 1.1, 1.0, 1.0};
static constexpr qreal kCompactHeadingScale[] = {1.0, 1.35, 1.2, 1.08, 1.0, 1.0, 1.0};
static constexpr int kMaxImageWidth = 640;
static constexpr int kMaxImageHeight = 480;

void render(QTextDocument* document, const QString& markdown, const QString& baseDirectory, const Style& style) {
    QString frontMatter, body;
    splitFrontMatter(markdown, frontMatter, body);
    const QUrl base = QUrl::fromLocalFile(baseDirectory.endsWith('/') ? baseDirectory : baseDirectory + '/');
    document->setBaseUrl(base);
    document->setDefaultFont(style.body);
    document->setDocumentMargin(0);
    document->setMarkdown(expandWikilinks(body), QTextDocument::MarkdownDialectGitHub);
    if (style.compact) {
        const qreal px = style.body.pixelSize() > 0 ? style.body.pixelSize() : style.body.pointSizeF();
        document->setIndentWidth(px * 1.4);
    }

    const qreal size = style.body.pointSizeF() > 0 ? style.body.pointSizeF() : style.body.pixelSize();
    const bool pixels = style.body.pointSizeF() <= 0;
    const auto sized = [pixels](QFont f, qreal s) {
        if (pixels) f.setPixelSize(int(std::round(s)));
        else f.setPointSizeF(s);
        return f;
    };

    QTextCursor cursor(document);
    cursor.beginEditBlock();
    for (QTextBlock block = document->begin(); block.isValid(); block = block.next()) {
        QTextBlockFormat bf = block.blockFormat();
        const int level = bf.headingLevel();
        const bool codeBlock = bf.hasProperty(QTextFormat::BlockCodeFence) ||
                               bf.hasProperty(QTextFormat::BlockCodeLanguage) ||
                               block.charFormat().fontFixedPitch();
        const int quote = bf.intProperty(QTextFormat::BlockQuoteLevel);
        QTextCursor bc(block);
        bc.setPosition(block.position());
        bc.setPosition(block.position() + block.length() - 1, QTextCursor::KeepAnchor);

        bf.setLineHeight(level > 0 ? 115 : 135, QTextBlockFormat::ProportionalHeight);
        if (level > 0) {
            const bool first = style.compact && block == document->begin();
            bf.setTopMargin(first ? 0 : size * (style.compact ? 0.8 : (level == 1 ? 1.2 : 0.9)));
            bf.setBottomMargin(size * (style.compact ? 0.3 : 0.4));
            QTextCharFormat cf;
            const qreal* scale = style.compact ? kCompactHeadingScale : kHeadingScale;
            QFont f = sized(style.body, size * scale[std::clamp(level, 1, 6)]);
            f.setBold(true);
            cf.setFont(f);
            if (level >= 6) cf.setForeground(style.secondary);
            else if (style.heading.isValid()) cf.setForeground(style.heading);
            if (style.compact) {
                // Qt's import grows headings on its own too (a size adjustment,
                // which would win over a pixel size): the scale is all here.
                for (auto it = block.begin(); !it.atEnd(); ++it) {
                    const QTextFragment frag = it.fragment();
                    QTextCharFormat f = frag.charFormat();
                    f.clearProperty(QTextFormat::FontSizeAdjustment);
                    f.merge(cf);
                    QTextCursor fc(document);
                    fc.setPosition(frag.position());
                    fc.setPosition(frag.position() + frag.length(), QTextCursor::KeepAnchor);
                    fc.setCharFormat(f);
                }
            } else {
                bc.mergeCharFormat(cf);
            }
        } else if (codeBlock) {
            bf.setBackground(style.codeBackground);
            bf.setProperty(kFill, true);
            bf.setLeftMargin(bf.leftMargin() + 10);
            bf.setLineHeight(115, QTextBlockFormat::ProportionalHeight);
            if (style.compact) {
                // Room around a block's tint: space before its first line and after its last.
                const auto isCode = [](const QTextBlock& b) {
                    return b.isValid() && (b.blockFormat().hasProperty(QTextFormat::BlockCodeFence) ||
                                           b.blockFormat().hasProperty(QTextFormat::BlockCodeLanguage) ||
                                           b.charFormat().fontFixedPitch());
                };
                // (The previous block is styled already: its fill mark says.)
                const bool afterCode = block.previous().isValid() && block.previous().blockFormat().boolProperty(kFill);
                bf.setTopMargin(afterCode ? 0 : size * 0.6);
                bf.setBottomMargin(isCode(block.next()) ? 0 : size * 0.9);
            }
            QTextCharFormat cf;
            cf.setFont(sized(style.code, std::max(size - 1, 9.0)));
            bc.mergeCharFormat(cf);
        } else if (block.textList()) {
            bf.setBottomMargin(size * 0.2);
        } else {
            bf.setBottomMargin(std::max(bf.bottomMargin(), size * 0.5));
        }
        if (quote > 0) {
            QTextCharFormat cf;
            cf.setForeground(style.secondary);
            bc.mergeCharFormat(cf);
        }
        bc.setBlockFormat(bf);

        // Inline styling: links in the accent, code spans on a tint, and
        // pictures scaled down to the reading column.
        for (auto it = block.begin(); !it.atEnd(); ++it) {
            const QTextFragment frag = it.fragment();
            if (!frag.isValid()) continue;
            QTextCharFormat f = frag.charFormat();
            QTextCursor fc(document);
            fc.setPosition(frag.position());
            fc.setPosition(frag.position() + frag.length(), QTextCursor::KeepAnchor);
            if (f.isImageFormat()) {
                QTextImageFormat img = f.toImageFormat();
                const QUrl url = base.resolved(QUrl(img.name()));
                const QSize natural = url.isLocalFile() ? QImageReader(url.toLocalFile()).size() : QSize();
                if (natural.isValid()) {
                    const qreal scale = std::min({1.0, qreal(kMaxImageWidth) / natural.width(),
                                                  qreal(kMaxImageHeight) / natural.height()});
                    img.setWidth(natural.width() * scale);
                    img.setHeight(natural.height() * scale);
                    fc.setCharFormat(img);
                }
                continue;
            }
            QTextCharFormat merge;
            bool changed = false;
            if (f.isAnchor()) {
                merge.setForeground(style.link);
                merge.setFontUnderline(false);
                changed = true;
            }
            if (!codeBlock && f.fontFixedPitch()) {
                merge.setFont(sized(style.code, std::max(size - 1, 9.0)), QTextCharFormat::FontPropertiesSpecifiedOnly);
                merge.setFontFamilies(style.code.families());
                merge.setBackground(style.codeBackground);
                changed = true;
            }
            if (changed) fc.mergeCharFormat(merge);
        }
    }

    // Front matter: dimmed, small, monospaced, at the top.
    if (!frontMatter.isEmpty()) {
        QTextCursor top(document);
        top.movePosition(QTextCursor::Start);
        QTextBlockFormat bf;
        bf.setBackground(style.codeBackground);
        bf.setProperty(kFill, true);
        bf.setLeftMargin(10);
        bf.setBottomMargin(size * 0.8);
        bf.setLineHeight(115, QTextBlockFormat::ProportionalHeight);
        QTextCharFormat cf;
        cf.setFont(sized(style.code, std::max(size - 3, 9.0)));
        cf.setForeground(style.muted);
        // A new first block; the document's own first block moves down intact.
        top.insertBlock();
        top.movePosition(QTextCursor::Start);
        top.setBlockFormat(bf);
        top.setBlockCharFormat(cf);
        const QStringList lines = frontMatter.split('\n');
        for (int i = 0; i < lines.size(); ++i) {
            if (i > 0) top.insertText(QString(QChar::LineSeparator), cf);
            top.insertText(lines[i], cf);
        }
    }
    cursor.endEditBlock();
}

QList<QRectF> fills(QTextDocument* document) {
    QList<QRectF> out;
    QAbstractTextDocumentLayout* layout = document->documentLayout();
    for (QTextBlock b = document->begin(); b.isValid(); b = b.next()) {
        if (!b.blockFormat().boolProperty(kFill)) continue;
        // The block's laid-out lines, without the margins around them.
        const QRectF r = layout->blockBoundingRect(b);
        QRectF lines;
        if (QTextLayout* tl = b.layout(); tl && tl->lineCount() > 0) {
            for (int i = 0; i < tl->lineCount(); ++i) lines |= tl->lineAt(i).rect();
            lines.translate(0, r.top());
        } else {
            lines = r;
        }
        const QRectF box(0, lines.top(), document->textWidth(), lines.height());
        if (!out.isEmpty() && b.previous().isValid() && b.previous().blockFormat().boolProperty(kFill))
            out.last().setBottom(box.bottom());
        else
            out << box;
    }
    return out;
}

QString localTarget(const QString& link, const QString& baseDirectory) {
    const QUrl base = QUrl::fromLocalFile(baseDirectory.endsWith('/') ? baseDirectory : baseDirectory + '/');
    QUrl url = base.resolved(QUrl(link));
    if (!url.isLocalFile()) return {};
    url.setFragment({});
    const QFileInfo info(url.toLocalFile());
    return info.isFile() ? info.absoluteFilePath() : QString();
}

} // namespace markdownreader
