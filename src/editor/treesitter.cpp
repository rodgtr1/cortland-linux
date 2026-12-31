#include "treesitter.h"

#include <QFile>
#include <QHash>
#include <QRegularExpression>
#include <QSet>
#include <QtDebug>

#include <tree_sitter/api.h>

#include <algorithm>
#include <cstdlib>
#include <vector>

// The grammars, built by bin/fetch-tree-sitter-grammars into libgrammars.a.
extern "C" {
const TSLanguage* tree_sitter_swift();
const TSLanguage* tree_sitter_go();
const TSLanguage* tree_sitter_rust();
const TSLanguage* tree_sitter_python();
const TSLanguage* tree_sitter_tsx();
const TSLanguage* tree_sitter_markdown();
}

namespace syntax {

Role roleForCapture(const QString& name) {
    const QStringList parts = name.split('.');
    const QString first = parts.value(0);
    if (first == "keyword" || first == "attribute" || first == "label") return Role::Keyword;
    if (first == "string" || first == "character" || first == "escape") return Role::String;
    if (first == "comment") return Role::Comment;
    if (first == "number" || first == "boolean" || first == "float") return Role::Number;
    if (first == "type" || first == "constructor") return Role::Type;
    if (first == "function") return Role::Function;
    // `nil` and builtins read as keywords in the regex rules; kept so.
    if (first == "constant") return Role::Keyword;
    if (first == "text") {
        // Markdown's block captures: headings, code, links.
        const QString second = parts.value(1);
        if (second == "title") return Role::Keyword;
        if (second == "literal") return Role::Function;
        if (second == "uri" || second == "reference") return Role::String;
    }
    return Role::None;
}

// One predicate of a pattern: `#eq? @a "x"`, `#match? @a "^re"`,
// `#any-of? @a "x" "y"`, or a negation. Others (#is-not? local, and
// directives like #set!) don't filter.
struct Predicate {
    enum Op { Eq, Match, AnyOf } op = Eq;
    bool negated = false;
    uint32_t capture = 0;
    // The right-hand side: another capture, or literal strings.
    bool otherIsCapture = false;
    uint32_t otherCapture = 0;
    QStringList values;
    QRegularExpression regex;
};

class Grammar {
public:
    const TSLanguage* language = nullptr;
    TSQuery* query = nullptr;
    QVector<Role> captureRoles;     // by capture id
    QVector<QString> captureNames;  // by capture id
    QVector<QVector<Predicate>> predicates;  // by pattern index

    ~Grammar() {
        if (query) ts_query_delete(query);
    }
};

static Grammar* build(const TSLanguage* language, const QString& queryName) {
    QFile f(":/editor/queries/" + queryName + ".scm");
    if (!f.open(QIODevice::ReadOnly)) return nullptr;
    const QByteArray source = f.readAll();
    uint32_t errorOffset = 0;
    TSQueryError error = TSQueryErrorNone;
    TSQuery* query = ts_query_new(language, source.constData(), uint32_t(source.size()), &errorOffset, &error);
    if (!query) {
        qWarning("editor: the %s highlight query doesn't compile (error %d at byte %u)", qPrintable(queryName),
                 int(error), errorOffset);
        return nullptr;
    }
    auto* g = new Grammar;
    g->language = language;
    g->query = query;
    const uint32_t captures = ts_query_capture_count(query);
    for (uint32_t i = 0; i < captures; ++i) {
        uint32_t length = 0;
        const char* name = ts_query_capture_name_for_id(query, i, &length);
        const QString n = QString::fromUtf8(name, int(length));
        g->captureNames << n;
        g->captureRoles << roleForCapture(n);
    }
    const auto stringValue = [query](uint32_t id) {
        uint32_t length = 0;
        const char* s = ts_query_string_value_for_id(query, id, &length);
        return QString::fromUtf8(s, int(length));
    };
    const uint32_t patterns = ts_query_pattern_count(query);
    g->predicates.resize(int(patterns));
    for (uint32_t p = 0; p < patterns; ++p) {
        uint32_t count = 0;
        const TSQueryPredicateStep* steps = ts_query_predicates_for_pattern(query, p, &count);
        uint32_t i = 0;
        while (i < count) {
            uint32_t end = i;
            while (end < count && steps[end].type != TSQueryPredicateStepTypeDone) ++end;
            // steps[i] is the name; then the arguments up to `end`.
            if (end > i && steps[i].type == TSQueryPredicateStepTypeString) {
                QString name = stringValue(steps[i].value_id);
                Predicate pred;
                bool known = true;
                if (name.startsWith("not-")) {
                    pred.negated = true;
                    name = name.mid(4);
                }
                if (name == "eq?") pred.op = Predicate::Eq;
                else if (name == "match?" || name == "vim-match?" || name == "lua-match?") pred.op = Predicate::Match;
                else if (name == "any-of?") pred.op = Predicate::AnyOf;
                else known = false;
                if (known && end - i >= 3 && steps[i + 1].type == TSQueryPredicateStepTypeCapture) {
                    pred.capture = steps[i + 1].value_id;
                    if (steps[i + 2].type == TSQueryPredicateStepTypeCapture) {
                        pred.otherIsCapture = true;
                        pred.otherCapture = steps[i + 2].value_id;
                    } else {
                        for (uint32_t k = i + 2; k < end; ++k)
                            if (steps[k].type == TSQueryPredicateStepTypeString) pred.values << stringValue(steps[k].value_id);
                    }
                    if (pred.op == Predicate::Match) pred.regex = QRegularExpression(pred.values.value(0));
                    g->predicates[int(p)] << pred;
                }
            }
            i = end + 1;
        }
    }
    return g;
}

static QString languageFor(const QString& ext) {
    const QString e = ext.toLower();
    if (e == "swift") return "swift";
    if (e == "go") return "go";
    if (e == "py" || e == "pyi") return "python";
    if (e == "rs") return "rust";
    static const QSet<QString> js{"js", "jsx", "mjs", "cjs", "ts", "mts", "cts", "tsx"};
    if (js.contains(e)) return "tsx";
    if (e == "md" || e == "markdown" || e == "mdx") return "markdown";
    return {};
}

const Grammar* grammarFor(const QString& extension) {
    static QHash<QString, Grammar*> cache;
    const QString lang = languageFor(extension);
    if (lang.isEmpty()) return nullptr;
    auto it = cache.find(lang);
    if (it != cache.end()) return it.value();
    const TSLanguage* language = nullptr;
    if (lang == "swift") language = tree_sitter_swift();
    else if (lang == "go") language = tree_sitter_go();
    else if (lang == "python") language = tree_sitter_python();
    else if (lang == "rust") language = tree_sitter_rust();
    else if (lang == "tsx") language = tree_sitter_tsx();
    else if (lang == "markdown") language = tree_sitter_markdown();
    Grammar* g = language ? build(language, lang) : nullptr;
    cache.insert(lang, g);
    return g;
}

bool hasGrammar(const QString& extension) { return grammarFor(extension) != nullptr; }

// --- document --------------------------------------------------------------------

TreeSitterDocument::TreeSitterDocument(const Grammar* grammar) : m_grammar(grammar) {
    if (!m_grammar) return;
    m_parser = ts_parser_new();
    if (!ts_parser_set_language(m_parser, m_grammar->language)) {
        ts_parser_delete(m_parser);
        m_parser = nullptr;
    }
}

TreeSitterDocument::~TreeSitterDocument() {
    if (m_tree) ts_tree_delete(m_tree);
    if (m_parser) ts_parser_delete(m_parser);
}

void TreeSitterDocument::parse(TSTree* old) {
    if (!m_parser) return;
    TSTree* tree = ts_parser_parse_string_encoding(m_parser, old, reinterpret_cast<const char*>(m_text.utf16()),
                                                   uint32_t(m_text.size()) * 2, TSInputEncodingUTF16LE);
    if (m_tree && m_tree != old) ts_tree_delete(m_tree);
    m_tree = tree;
}

void TreeSitterDocument::reset(const QString& text) {
    m_text = text;
    rebuildLineStarts();
    if (m_tree) {
        ts_tree_delete(m_tree);
        m_tree = nullptr;
    }
    parse(nullptr);
}

void TreeSitterDocument::rebuildLineStarts() {
    m_lineStarts.assign(1, 0);
    const QChar* data = m_text.constData();
    for (int i = 0, n = int(m_text.size()); i < n; ++i)
        if (data[i] == u'\n') m_lineStarts.push_back(i + 1);
}

TreeSitterDocument::Point TreeSitterDocument::pointAt(int offset) const {
    // The last line starting at or before `offset`.
    const auto after = std::upper_bound(m_lineStarts.begin(), m_lineStarts.end(), offset);
    const int row = int(after - m_lineStarts.begin()) - 1;
    return Point{row, offset - m_lineStarts[size_t(row)]};
}

void TreeSitterDocument::editLineStarts(int position, int removed, const QString& added) {
    // Lines starting inside the removed text go; those after it move by the
    // size change; the added text's newlines start new ones.
    auto first = std::upper_bound(m_lineStarts.begin(), m_lineStarts.end(), position);
    auto last = std::upper_bound(first, m_lineStarts.end(), position + removed);
    const int delta = int(added.size()) - removed;
    for (auto it = last; it != m_lineStarts.end(); ++it) *it += delta;
    std::vector<int> fresh;
    const QChar* data = added.constData();
    for (int i = 0, n = int(added.size()); i < n; ++i)
        if (data[i] == u'\n') fresh.push_back(position + i + 1);
    if (fresh.size() == size_t(last - first)) {
        std::copy(fresh.begin(), fresh.end(), first);  // the common case: as many as before
    } else {
        const auto at = m_lineStarts.erase(first, last);
        m_lineStarts.insert(at, fresh.begin(), fresh.end());
    }
}

// The tree-sitter point (row, byte column) of a UTF-16 offset: the parser
// reads UTF-16LE, so a column is twice the offset into its line.
static TSPoint toTs(TreeSitterDocument::Point p) { return TSPoint{uint32_t(p.row), uint32_t(p.column) * 2}; }

QList<Range> TreeSitterDocument::edit(int position, int removed, const QString& added) {
    if (position < 0 || removed < 0 || position + removed > m_text.size()) {
        QString text = m_text;
        reset(text);
        return {Range{0, int(m_text.size())}};
    }
    if (!m_tree) {
        m_text.replace(position, removed, added);
        rebuildLineStarts();
        parse(nullptr);
        return {Range{0, int(m_text.size())}};
    }
    TSInputEdit e;
    e.start_byte = uint32_t(position) * 2;
    e.old_end_byte = uint32_t(position + removed) * 2;
    e.new_end_byte = uint32_t(position + added.size()) * 2;
    e.start_point = toTs(pointAt(position));
    e.old_end_point = toTs(pointAt(position + removed));
    editLineStarts(position, removed, added);
    m_text.replace(position, removed, added);
    e.new_end_point = toTs(pointAt(position + int(added.size())));
    ts_tree_edit(m_tree, &e);

    TSTree* old = m_tree;
    TSTree* tree = ts_parser_parse_string_encoding(m_parser, old, reinterpret_cast<const char*>(m_text.utf16()),
                                                   uint32_t(m_text.size()) * 2, TSInputEncodingUTF16LE);
    QList<Range> out{Range{position, position + int(added.size())}};
    if (tree) {
        uint32_t count = 0;
        TSRange* ranges = ts_tree_get_changed_ranges(old, tree, &count);
        for (uint32_t i = 0; i < count; ++i)
            out << Range{int(ranges[i].start_byte / 2), int(ranges[i].end_byte / 2)};
        free(ranges);
    }
    ts_tree_delete(old);
    m_tree = tree;
    return out;
}

static QString nodeText(const QString& text, TSNode node) {
    const int start = int(ts_node_start_byte(node) / 2);
    const int end = int(ts_node_end_byte(node) / 2);
    return text.mid(start, std::max(0, end - start));
}

static bool passes(const Grammar* g, const QString& text, const TSQueryMatch& match) {
    for (const Predicate& p : g->predicates.value(match.pattern_index)) {
        QString subject;
        bool found = false;
        QString other;
        bool otherFound = !p.otherIsCapture;
        for (uint16_t i = 0; i < match.capture_count; ++i) {
            if (match.captures[i].index == p.capture && !found) {
                subject = nodeText(text, match.captures[i].node);
                found = true;
            }
            if (p.otherIsCapture && match.captures[i].index == p.otherCapture && !otherFound) {
                other = nodeText(text, match.captures[i].node);
                otherFound = true;
            }
        }
        if (!found || !otherFound) continue;
        bool ok = false;
        switch (p.op) {
        case Predicate::Eq: ok = p.otherIsCapture ? subject == other : subject == p.values.value(0); break;
        case Predicate::Match: ok = p.regex.isValid() && p.regex.match(subject).hasMatch(); break;
        case Predicate::AnyOf: ok = p.values.contains(subject); break;
        }
        if (ok == p.negated) return false;
    }
    return true;
}

QList<Span> TreeSitterDocument::spans(int start, int end) const {
    QList<Span> out;
    if (!m_tree || !m_grammar || end <= start) return out;
    struct Hit {
        uint32_t pattern;
        int start, end;
        Role role;
    };
    std::vector<Hit> hits;
    ++m_queries;
    TSQueryCursor* cursor = ts_query_cursor_new();
    ts_query_cursor_set_byte_range(cursor, uint32_t(start) * 2, uint32_t(end) * 2);
    ts_query_cursor_exec(cursor, m_grammar->query, ts_tree_root_node(m_tree));
    TSQueryMatch match;
    while (ts_query_cursor_next_match(cursor, &match)) {
        bool any = false;
        for (uint16_t i = 0; i < match.capture_count && !any; ++i)
            any = m_grammar->captureRoles.value(int(match.captures[i].index)) != Role::None;
        if (!any || !passes(m_grammar, m_text, match)) continue;
        for (uint16_t i = 0; i < match.capture_count; ++i) {
            const Role role = m_grammar->captureRoles.value(int(match.captures[i].index));
            if (role == Role::None) continue;
            const int s = std::max(start, int(ts_node_start_byte(match.captures[i].node) / 2));
            const int e = std::min(end, int(ts_node_end_byte(match.captures[i].node) / 2));
            if (e > s) hits.push_back({match.pattern_index, s, e, role});
        }
    }
    ts_query_cursor_delete(cursor);

    // Earlier patterns first, then each character keeps the first role it gets.
    std::stable_sort(hits.begin(), hits.end(), [](const Hit& a, const Hit& b) { return a.pattern < b.pattern; });
    std::vector<Role> roles(size_t(end - start), Role::None);
    for (const Hit& h : hits)
        for (int i = h.start; i < h.end; ++i)
            if (roles[size_t(i - start)] == Role::None) roles[size_t(i - start)] = h.role;
    for (int i = 0; i < int(roles.size());) {
        const Role r = roles[size_t(i)];
        int j = i + 1;
        while (j < int(roles.size()) && roles[size_t(j)] == r) ++j;
        if (r != Role::None) out << Span{start + i, start + j, r};
        i = j;
    }
    return out;
}

QList<QString> TreeSitterDocument::captureKinds() const {
    QSet<QString> kinds;
    if (!m_tree || !m_grammar) return {};
    TSQueryCursor* cursor = ts_query_cursor_new();
    ts_query_cursor_exec(cursor, m_grammar->query, ts_tree_root_node(m_tree));
    TSQueryMatch match;
    while (ts_query_cursor_next_match(cursor, &match)) {
        if (!passes(m_grammar, m_text, match)) continue;
        for (uint16_t i = 0; i < match.capture_count; ++i) {
            const int id = int(match.captures[i].index);
            if (m_grammar->captureRoles.value(id) != Role::None)
                kinds.insert(m_grammar->captureNames.value(id).section('.', 0, 0));
        }
    }
    ts_query_cursor_delete(cursor);
    QList<QString> out(kinds.begin(), kinds.end());
    std::sort(out.begin(), out.end());
    return out;
}

} // namespace syntax
