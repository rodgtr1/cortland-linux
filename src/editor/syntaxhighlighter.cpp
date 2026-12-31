#include "syntaxhighlighter.h"

#include <QHash>
#include <QRegularExpression>
#include <QTextBlock>
#include <QTextCursor>
#include <QTextDocument>
#include <QTimer>

using syntax::Role;
using syntax::Span;

SyntaxHighlighter::SyntaxHighlighter(QObject* parent) : QSyntaxHighlighter(parent) {}

SyntaxHighlighter::~SyntaxHighlighter() {
    // QSyntaxHighlighter clears its formats on the way out, which reports a
    // change; the parse is gone by then.
    if (m_document) disconnect(m_document, nullptr, this, nullptr);
    m_tree.reset();
}

QString SyntaxHighlighter::plainText(const QTextDocument* document) {
    QString text = document->toRawText();
    for (QChar& c : text)
        if (c == QChar::ParagraphSeparator || c == QChar::LineSeparator) c = u'\n';
    return text;
}

void SyntaxHighlighter::attach(QTextDocument* document) {
    if (m_document == document) return;
    if (m_document) disconnect(m_document, nullptr, this, nullptr);
    m_document = document;
    // Ours is connected first, so the tree is up to date by the time
    // QSyntaxHighlighter recolors the edited lines.
    if (m_document) {
        // A document only reports its changes once it has a layout (a
        // TextEdit's always does).
        m_document->documentLayout();
        connect(m_document, &QTextDocument::contentsChange, this, &SyntaxHighlighter::onContentsChange);
    }
    resync();
    setDocument(document);
}

void SyntaxHighlighter::setExtension(const QString& extension) {
    const QString ext = extension.toLower();
    if (ext == m_extension) return;
    m_extension = ext;
    resync();
    recolor();
}

void SyntaxHighlighter::setColors(const Colors& colors) {
    m_colors = colors;
    recolor();
}

void SyntaxHighlighter::setSearchTerm(const QString& term) {
    const QString t = term.trimmed();
    if (t == m_searchTerm) return;
    m_searchTerm = t;
    recolor();
}

void SyntaxHighlighter::setSearchCaseSensitive(bool on) {
    const Qt::CaseSensitivity cs = on ? Qt::CaseSensitive : Qt::CaseInsensitive;
    if (cs == m_searchCase) return;
    m_searchCase = cs;
    if (!m_searchTerm.isEmpty()) recolor();
}

// Recolors every line, from one query over the document.
void SyntaxHighlighter::recolor() {
    if (!document()) return;
    if (m_tree && m_tree->parsed()) {
        m_bulkSpans = m_tree->spans(0, int(m_tree->text().size()));
        m_bulkValid = true;
    }
    rehighlight();
    m_bulkValid = false;
    m_bulkSpans.clear();
}

// Rebuilds the parse from the document as it is.
void SyntaxHighlighter::resync() {
    m_tree.reset();
    m_pendingChanged.clear();
    // Spans from the old parse (another grammar, or before a replace) would
    // color the next lines wrongly.
    m_bulkValid = false;
    m_bulkSpans.clear();
    if (!m_document) return;
    m_tooLarge = m_document->characterCount() > kMaxLength;
    if (m_tooLarge) return;
    if (const syntax::Grammar* g = syntax::grammarFor(m_extension)) {
        m_tree = std::make_unique<syntax::TreeSitterDocument>(g);
        m_tree->reset(plainText(m_document));
    }
}

void SyntaxHighlighter::onContentsChange(int position, int removed, int added) {
    const bool wasTooLarge = m_tooLarge;
    m_tooLarge = m_document->characterCount() > kMaxLength;
    if (m_tooLarge != wasTooLarge) {
        // Every line changes: past the limit the old colors go, back under
        // it the whole document is colored again. Not from inside this
        // notice; QSyntaxHighlighter is still working through it.
        resync();
        queueRehighlight();
        return;
    }
    if (!m_tree) return;
    const int length = m_document->characterCount() - 1;
    // Edits that touch the document's final paragraph mark report one
    // character more than the text holds.
    const int expectedOld = m_tree->text().size();
    QTextCursor cursor(m_document);
    cursor.setPosition(std::min(position, length));
    cursor.setPosition(std::min(position + added, length), QTextCursor::KeepAnchor);
    QString text = cursor.selectedText();
    for (QChar& c : text)
        if (c == QChar::ParagraphSeparator || c == QChar::LineSeparator) c = u'\n';
    // A format-only notice (the highlighter's own) changes no text.
    if (removed == added && m_tree->text().mid(position, removed) == text) return;
    const int removedClamped = std::min(removed, expectedOld - position);
    if (position > expectedOld || expectedOld - removedClamped + text.size() != length) {
        resync();
        queueRehighlight();
        return;
    }
    const QList<syntax::Range> changed = m_tree->edit(position, removedClamped, text);
    // QSyntaxHighlighter recolors the inserted lines right after this; for a
    // big insertion, one query over the document serves them all.
    if (text.size() > 20000) {
        m_bulkSpans = m_tree->spans(0, int(m_tree->text().size()));
        m_bulkValid = true;
        QTimer::singleShot(0, this, [this] {
            m_bulkValid = false;
            m_bulkSpans.clear();
        });
    }
    // QSyntaxHighlighter recolors the edited lines itself; the rest of what
    // the parse changed is recolored once this edit is through.
    for (const syntax::Range& r : changed)
        if (r.start < position || r.end > position + text.size()) m_pendingChanged << r;
    if (!m_pendingChanged.isEmpty() && !m_flushQueued) {
        m_flushQueued = true;
        QTimer::singleShot(0, this, &SyntaxHighlighter::flushChanged);
    }
}

void SyntaxHighlighter::queueRehighlight() {
    if (m_rehighlightQueued) return;
    m_rehighlightQueued = true;
    QTimer::singleShot(0, this, [this] {
        m_rehighlightQueued = false;
        recolor();
    });
}

void SyntaxHighlighter::flushChanged() {
    m_flushQueued = false;
    const QList<syntax::Range> ranges = std::exchange(m_pendingChanged, {});
    if (!m_document) return;
    for (const syntax::Range& r : ranges) {
        QTextBlock block = m_document->findBlock(r.start);
        while (block.isValid() && block.position() <= r.end) {
            rehighlightBlock(block);
            block = block.next();
        }
    }
}

QColor SyntaxHighlighter::colorFor(Role role) const {
    switch (role) {
    case Role::Keyword: return m_colors.keyword;
    case Role::String: return m_colors.string;
    case Role::Comment: return m_colors.comment;
    case Role::Number: return m_colors.number;
    case Role::Type: return m_colors.type;
    case Role::Function: return m_colors.function;
    case Role::None: break;
    }
    return m_colors.text;
}

void SyntaxHighlighter::highlightBlock(const QString& text) {
    if (m_tooLarge) return;
    const int base = currentBlock().position();
    QList<Span> spans;
    if (m_bulkValid) {
        // The spans touching this line, clipped to it.
        const int end = base + int(text.size());
        auto it = std::lower_bound(m_bulkSpans.cbegin(), m_bulkSpans.cend(), base,
                                   [](const Span& s, int pos) { return s.end <= pos; });
        for (; it != m_bulkSpans.cend() && it->start < end; ++it)
            spans << Span{std::max(it->start, base) - base, std::min(it->end, end) - base, it->role};
    } else if (m_tree && m_tree->parsed()) {
        spans = m_tree->spans(base, base + int(text.size()));
        for (Span& s : spans) {
            s.start -= base;
            s.end -= base;
        }
    } else {
        spans = regexSpans(text, m_extension);
    }
    for (const Span& s : spans) setFormat(s.start, s.end - s.start, colorFor(s.role));

    if (!m_searchTerm.isEmpty() && m_colors.search.isValid()) {
        int from = 0;
        while ((from = int(text.indexOf(m_searchTerm, from, m_searchCase))) >= 0) {
            for (int i = from; i < from + m_searchTerm.size(); ++i) {
                QTextCharFormat f = format(i);
                f.setBackground(m_colors.search);
                setFormat(i, 1, f);
            }
            from += std::max<int>(1, int(m_searchTerm.size()));
        }
    }
}

// --- regex rules (languages without a grammar) -----------------------------------------

namespace {

struct Rules {
    QStringList keywords, types;
    QString comment;  // a line-comment pattern
};

QString alternation(const QStringList& words) {
    QStringList escaped;
    for (const QString& w : words) escaped << QRegularExpression::escape(w);
    return "\\b(?:" + escaped.join('|') + ")\\b";
}

const QHash<QString, Rules>& rulesByExtension() {
    static const QHash<QString, Rules> rules = [] {
        const Rules c{{"auto", "break", "case", "char", "const", "continue", "default", "do", "double", "else", "enum",
                       "extern", "float", "for", "goto", "if", "inline", "int", "long", "register", "restrict",
                       "return", "short", "signed", "sizeof", "static", "struct", "switch", "typedef", "union",
                       "unsigned", "void", "volatile", "while", "_Bool", "_Complex", "_Imaginary", "true", "false"},
                      {"int", "char", "float", "double", "void", "long", "short", "unsigned", "signed", "bool",
                       "size_t", "ssize_t", "ptrdiff_t", "wchar_t"},
                      "//.*$"};
        const Rules java{{"abstract", "assert", "boolean", "break", "byte", "case", "catch", "char", "class", "const",
                          "continue", "default", "do", "double", "else", "enum", "extends", "final", "finally",
                          "float", "for", "goto", "if", "implements", "import", "instanceof", "int", "interface",
                          "long", "native", "new", "package", "private", "protected", "public", "return", "short",
                          "static", "strictfp", "super", "switch", "synchronized", "this", "throw", "throws",
                          "transient", "try", "void", "volatile", "while", "true", "false", "null"},
                         {"String", "Integer", "Double", "Float", "Boolean", "Character", "Byte", "Short", "Long",
                          "Object", "Class", "Array", "List", "Map", "Set", "Collection"},
                         "//.*$"};
        QHash<QString, Rules> out;
        for (const char* e : {"c", "cpp", "cc", "cxx", "h", "hpp"}) out.insert(e, c);
        out.insert("java", java);
        return out;
    }();
    return rules;
}

void addMatches(QList<Span>& out, const QString& pattern, const QString& line, Role role) {
    static QHash<QString, QRegularExpression> cache;
    auto it = cache.find(pattern);
    if (it == cache.end()) it = cache.insert(pattern, QRegularExpression(pattern));
    auto matches = it->globalMatch(line);
    while (matches.hasNext()) {
        const auto m = matches.next();
        if (m.capturedLength() > 0) out << Span{int(m.capturedStart()), int(m.capturedEnd()), role};
    }
}

} // namespace

QList<Span> SyntaxHighlighter::regexSpans(const QString& line, const QString& extension) {
    QList<Span> out;
    if (line.isEmpty()) return out;
    const QString ext = extension.toLower();
    static const QString number = "\\b\\d+(\\.\\d+)?([eE][+-]?\\d+)?\\b";
    static const QString dq = "\"([^\"\\\\]|\\\\.)*\"";
    static const QString sq = "'([^'\\\\]|\\\\.)*'";
    const auto& rules = rulesByExtension();
    // Applied weakest first: numbers, then keywords and types, comments, and
    // strings last, so a URL inside a string wins over the `//` pattern.
    if (auto it = rules.find(ext); it != rules.end()) {
        addMatches(out, number, line, Role::Number);
        addMatches(out, alternation(it->keywords), line, Role::Keyword);
        addMatches(out, alternation(it->types), line, Role::Type);
        addMatches(out, it->comment, line, Role::Comment);
        addMatches(out, dq, line, Role::String);
        addMatches(out, sq, line, Role::String);
    } else if (ext == "html" || ext == "htm") {
        addMatches(out, "<[^>]+>", line, Role::Keyword);
        addMatches(out, "<!--.*?-->", line, Role::Comment);
        addMatches(out, "\"[^\"]*\"", line, Role::String);
    } else if (ext == "css") {
        addMatches(out, "\\b[a-z-]+(?=\\s*:)", line, Role::Keyword);
        addMatches(out, "(?<=:)\\s*[^;]+", line, Role::String);
        addMatches(out, "/\\*.*?\\*/", line, Role::Comment);
    } else if (ext == "json") {
        addMatches(out, dq, line, Role::String);
        addMatches(out, number, line, Role::Number);
        addMatches(out, "\\b(?:true|false|null)\\b", line, Role::Keyword);
    } else {
        addMatches(out, "//.*$", line, Role::Comment);
        addMatches(out, dq, line, Role::String);
        addMatches(out, sq, line, Role::String);
        addMatches(out, number, line, Role::Number);
    }
    return out;
}
