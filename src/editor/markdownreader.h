#pragma once

#include <QColor>
#include <QFont>
#include <QList>
#include <QRectF>
#include <QString>
#include <QUrl>

class QTextDocument;

// The editor's Markdown read mode, as on the Mac: the buffer rendered for
// reading, with front matter shown dimmed at the top, Obsidian wikilinks
// turned into links to the neighbouring notes, and local images inline.
// Qt's own Markdown reader (GitHub dialect) does the parsing; this styles
// the result with the theme's colors.
namespace markdownreader {

struct Style {
    QFont body;
    QFont code;
    QColor text, secondary, muted, link, codeBackground;
    // Headings in this color when set (else the text's own).
    QColor heading;
    // Smaller headings and tighter spacing, for a panel rather than a page.
    bool compact = false;
};

bool isMarkdown(const QString& extension);
// Splits a leading YAML front matter block (`---` fences, `...` accepted as
// the closer) off the document, so its closing `---` doesn't turn the whole
// block into a heading. `frontMatter` is empty when there is none.
void splitFrontMatter(const QString& markdown, QString& frontMatter, QString& body);
// `[[Note]]` and `[[Note|label]]` as ordinary links to `Note.md`, outside
// fenced code. A `#heading` suffix is dropped; a target with an extension
// keeps it.
QString expandWikilinks(const QString& markdown);
// Renders `markdown` into `document`, resolving relative links and images
// against `baseDirectory`.
void render(QTextDocument* document, const QString& markdown, const QString& baseDirectory, const Style& style);
// Where the full-width fills behind code blocks and front matter go, in
// document coordinates, adjacent blocks merged. A TextEdit draws no block
// backgrounds, so the reader paints these under the text.
QList<QRectF> fills(QTextDocument* document);
// The local file a link in the reader points at (relative links resolve
// against `baseDirectory`), or empty when it isn't an existing file.
QString localTarget(const QString& link, const QString& baseDirectory);

} // namespace markdownreader
