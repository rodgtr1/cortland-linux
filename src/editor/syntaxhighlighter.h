#pragma once

#include "treesitter.h"

#include <QColor>
#include <QSyntaxHighlighter>
#include <memory>

// The editor's syntax colors on a QTextDocument. Files with a tree-sitter
// grammar (treesitter.h) are colored from the parse, which is kept between
// edits: an edit reparses incrementally and also recolors the lines further
// down whose parse it changed. Other files get the Mac app's regex rules, a
// line at a time: keywords and types for C/C++ and Java, HTML, CSS, JSON,
// and comments, strings, and numbers for anything else.
class SyntaxHighlighter : public QSyntaxHighlighter {
    Q_OBJECT
public:
    struct Colors {
        QColor text, comment, keyword, string, number, function, type, search;
    };

    explicit SyntaxHighlighter(QObject* parent = nullptr);
    ~SyntaxHighlighter() override;

    // Attaches to `document` (nullptr detaches).
    void attach(QTextDocument* document);
    // The file's extension picks the grammar or rules; changing it recolors.
    void setExtension(const QString& extension);
    QString extension() const { return m_extension; }
    void setColors(const Colors& colors);
    // Occurrences of `term` get a background, as search results opened in the
    // editor do on the Mac; any case unless setSearchCaseSensitive(true).
    void setSearchTerm(const QString& term);
    QString searchTerm() const { return m_searchTerm; }
    void setSearchCaseSensitive(bool on);
    bool searchCaseSensitive() const { return m_searchCase == Qt::CaseSensitive; }

    // Documents longer than this (UTF-16 units) are not colored, as on the Mac.
    static constexpr int kMaxLength = 1'000'000;

    // The document's text with line breaks as '\n' (QTextDocument keeps
    // paragraph and line separators).
    static QString plainText(const QTextDocument* document);

    // Test hooks: whether the tree-sitter path is in use, and its parse.
    bool usesTreeSitter() const { return m_tree && m_tree->parsed(); }
    const syntax::TreeSitterDocument* tree() const { return m_tree.get(); }

    // The regex rules' spans for one line of `extension` (the fallback path),
    // later entries overriding earlier ones.
    static QList<syntax::Span> regexSpans(const QString& line, const QString& extension);

protected:
    void highlightBlock(const QString& text) override;

private:
    void onContentsChange(int position, int removed, int added);
    void resync();
    void recolor();
    void flushChanged();
    void queueRehighlight();
    QColor colorFor(syntax::Role role) const;

    QTextDocument* m_document = nullptr;
    QString m_extension;
    Colors m_colors;
    QString m_searchTerm;
    Qt::CaseSensitivity m_searchCase = Qt::CaseInsensitive;
    std::unique_ptr<syntax::TreeSitterDocument> m_tree;
    QList<syntax::Range> m_pendingChanged;
    bool m_flushQueued = false;
    bool m_rehighlightQueued = false;
    bool m_tooLarge = false;
    // For a big change (a file opening, the search term changing), the whole
    // document's spans from one query, which the recoloring that follows reads
    // line by line rather than querying each of thousands of lines. Dropped
    // once it has run.
    QList<syntax::Span> m_bulkSpans;
    bool m_bulkValid = false;
};
