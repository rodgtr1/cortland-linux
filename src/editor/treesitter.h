#pragma once

#include <QList>
#include <QString>
#include <memory>
#include <vector>

struct TSParser;
struct TSTree;

// Grammar-accurate highlighting for the built-in editor through tree-sitter,
// with the Mac app's grammars and highlight queries: Swift, Go, Rust, Python,
// JS/JSX/TS/TSX (all through the TSX grammar, a superset), and Markdown's
// block grammar. Other files use the regex rules in syntaxhighlighter.cpp.
//
// Offsets are UTF-16 code units, as QString and QTextDocument count them; the
// parser reads the text as UTF-16LE, so a tree byte offset is twice that.
namespace syntax {

// The theme colors a capture can take, as on the Mac.
enum class Role { None, Keyword, String, Comment, Number, Type, Function };

// The role for a capture name (nvim-treesitter's naming, e.g.
// "function.method"): keyed on its first component, and the second for
// Markdown's text.* family. Operators, punctuation, and plain variables stay
// the text color (None).
Role roleForCapture(const QString& name);

struct Span {
    int start = 0;  // [start, end), UTF-16 offsets into the document
    int end = 0;
    Role role = Role::None;
    bool operator==(const Span&) const = default;
};

struct Range {
    int start = 0;
    int end = 0;
    bool operator==(const Range&) const = default;
};

class Grammar;

// The grammar for a file extension (any case), or nullptr when there is
// none or its query failed to compile. Built once per language and kept.
const Grammar* grammarFor(const QString& extension);
bool hasGrammar(const QString& extension);

// The parse of one document, kept between edits so a reparse reuses the
// untouched subtrees and can say which regions it restructured.
class TreeSitterDocument {
public:
    explicit TreeSitterDocument(const Grammar* grammar);
    ~TreeSitterDocument();
    TreeSitterDocument(const TreeSitterDocument&) = delete;
    TreeSitterDocument& operator=(const TreeSitterDocument&) = delete;

    // Parses `text` from scratch.
    void reset(const QString& text);
    // Replaces `removed` characters at `position` with `added` and reparses
    // incrementally. Returns the ranges of the new text whose parse changed
    // (a quote opened or a brace deleted recolors everything after it),
    // always including the edit itself. An edit that doesn't fit the text
    // reparses everything and returns the whole document.
    QList<Range> edit(int position, int removed, const QString& added);

    const QString& text() const { return m_text; }
    bool parsed() const { return m_tree != nullptr; }

    // The row and UTF-16 column of `offset`, from the line-start table kept
    // up to date by edit() (a binary search, not a scan of the text).
    struct Point {
        int row = 0;
        int column = 0;
        bool operator==(const Point&) const = default;
    };
    Point pointAt(int offset) const;

    // The colored spans inside [start, end): each character takes the first
    // query pattern that captures it with a role, the tree-sitter convention
    // that earlier, more specific patterns win. Captures whose predicates
    // (#eq?, #match?, #any-of? and their negations) fail are skipped. Spans
    // are clipped to the range and sorted by start.
    QList<Span> spans(int start, int end) const;
    // Test hook: how many times spans() has queried the tree.
    int queries() const { return m_queries; }

    // The leading components of every capture with a role in the text, for
    // tests ("keyword", "string", ...).
    QList<QString> captureKinds() const;

private:
    void parse(TSTree* old);
    void rebuildLineStarts();
    // Applies the edit to m_lineStarts (before m_text changes).
    void editLineStarts(int position, int removed, const QString& added);

    const Grammar* m_grammar;
    TSParser* m_parser = nullptr;
    TSTree* m_tree = nullptr;
    QString m_text;
    mutable int m_queries = 0;
    // The offset each line starts at; [0] is 0.
    std::vector<int> m_lineStarts{0};
};

} // namespace syntax
