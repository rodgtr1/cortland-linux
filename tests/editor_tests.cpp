// The built-in editor: tree-sitter highlighting, the regex fallback, line
// editing, Send Selection to Agent's prompt, files (encodings, symlinks,
// external changes, live reload), Format Document, and Markdown read mode.

#include <unistd.h>
#include <QtTest>

#include <QDir>
#include <QFile>
#include <QImage>
#include <QJsonDocument>
#include <QJsonObject>
#include <QLocalServer>
#include <QProcess>
#include <QQmlComponent>
#include <QQmlContext>
#include <QQmlEngine>
#include <QQuickItem>
#include <QQuickTextDocument>
#include <QSignalSpy>
#include <QTcpServer>
#include <QTemporaryDir>
#include <QTextBlock>
#include <QTextCursor>
#include <QTextDocument>
#include <QtConcurrent>

#include "bwraptest.h"
#include "editor/editordocument.h"
#include "editor/editortext.h"
#include "editor/formatter.h"
#include "editor/markdownreader.h"
#include "editor/recovery.h"
#include "editor/syntaxhighlighter.h"
#include "editor/treesitter.h"
#include "workspacebackend.h"

using syntax::Role;
using syntax::Span;

namespace {

// The role at `offset` among `spans`, None when uncolored.
Role roleAt(const QList<Span>& spans, int offset) {
    for (const Span& s : spans)
        if (offset >= s.start && offset < s.end) return s.role;
    return Role::None;
}

Role roleOf(const syntax::TreeSitterDocument& doc, const QString& needle, int occurrence = 0) {
    int at = -1;
    for (int i = 0; i <= occurrence; ++i) at = int(doc.text().indexOf(needle, at + 1));
    if (at < 0) return Role::None;
    return roleAt(doc.spans(0, int(doc.text().size())), at);
}

void writeFile(const QString& path, const QByteArray& bytes) {
    QFile f(path);
    QVERIFY(f.open(QIODevice::WriteOnly));
    f.write(bytes);
}

QByteArray readFile(const QString& path) {
    QFile f(path);
    return f.open(QIODevice::ReadOnly) ? f.readAll() : QByteArray();
}

// A script named `name` on `dir` that runs `body` with sh.
void writeTool(const QString& dir, const QString& name, const QByteArray& body) {
    const QString path = dir + "/" + name;
    writeFile(path, "#!/bin/sh\n" + body + "\n");
    QFile::setPermissions(path, QFile::ReadOwner | QFile::WriteOwner | QFile::ExeOwner);
}

// A scratch home with a repository in it, and the environment that goes
// with it. `tools` is outside both, for the search path.
struct FormatRig {
    QTemporaryDir dir;
    QString base = QFileInfo(dir.path()).canonicalFilePath();
    QString home = base + "/h", code = home + "/code", proj = code + "/proj", tools = base + "/bin",
            runtime = base + "/run";
    QString file = proj + "/src/a.ts";
    QString searchPath = tools + ":/usr/bin:/bin";
    QByteArray oldHome = qgetenv("HOME"), oldRuntime = qgetenv("XDG_RUNTIME_DIR");
    FormatRig() {
        Sandbox::setBwrapPathOverride({});
        for (const QString& d : {proj + "/src", proj + "/.git", proj + "/node_modules/.bin", tools, runtime})
            QDir().mkpath(d);
        writeFile(file, "on disk\n");
        qputenv("HOME", QFile::encodeName(home));
        qputenv("XDG_RUNTIME_DIR", QFile::encodeName(runtime));
    }
    ~FormatRig() {
        Sandbox::setBwrapPathOverride({});
        qputenv("HOME", oldHome);
        if (oldRuntime.isNull()) qunsetenv("XDG_RUNTIME_DIR");
        else qputenv("XDG_RUNTIME_DIR", oldRuntime);
    }
    // What a formatter that runs `body` makes of the file, or why not.
    QString formatted(const QString& path) const {
        const auto r = formatter::format("text\n", path, searchPath);
        return r.kind == formatter::Outcome::NoFormatter ? "none: " + r.tools.join(' ') : r.text;
    }
};

} // namespace

class EditorTests : public QObject {
    Q_OBJECT

    QQmlEngine m_engine;
    QTemporaryDir m_state;  // XDG_STATE_HOME: never the person's own

    // The recovery snapshots on disk, once those under way are written.
    static QStringList snapshots() {
        editorrecovery::flush();
        return QDir(editorrecovery::folder()).entryList(QDir::Files);
    }
    static void clearSnapshots() {
        for (const QString& name : snapshots()) QFile::remove(editorrecovery::folder() + "/" + name);
    }
    // The one snapshot, as if the process that wrote it had been killed: under
    // a pid that is now another program's.
    static void orphanSnapshot(const char* n = "1") {
        const QStringList names = snapshots();
        QCOMPARE(names.size(), 1);
        const QString dir = editorrecovery::folder() + "/";
        QVERIFY(QFile::rename(dir + names[0], dir + names[0].section('-', 0, 0) + "-1.0123456789ab-" + n + ".json"));
    }
    static void type(QQuickItem* edit, const QString& text) {
        QTextCursor(textDocumentOf(edit)->textDocument()).insertText(text);
    }

    // A TextEdit for an EditorDocument to own the text of.
    QQuickItem* makeTextEdit() {
        QQmlComponent c(&m_engine);
        c.setData("import QtQuick\nTextEdit { textFormat: TextEdit.PlainText }", QUrl());
        auto* item = qobject_cast<QQuickItem*>(c.create());
        if (!item) qWarning() << c.errors();
        return item;
    }
    static QQuickTextDocument* textDocumentOf(QQuickItem* edit) {
        return edit->property("textDocument").value<QQuickTextDocument*>();
    }

private slots:
    void initTestCase() {
        QVERIFY(m_state.isValid());
        qputenv("XDG_STATE_HOME", QFile::encodeName(m_state.path()));
    }

    // --- tree-sitter ---------------------------------------------------------------------
    void everyGrammarAndQueryLoads() {
        for (const char* ext : {"swift", "go", "py", "pyi", "rs", "js", "jsx", "mjs", "ts", "tsx", "md", "markdown"})
            QVERIFY2(syntax::hasGrammar(ext), ext);
        QVERIFY(syntax::hasGrammar("GO"));
        for (const char* ext : {"c", "txt", "json", ""}) QVERIFY2(!syntax::hasGrammar(ext), ext);
    }

    void eachLanguageColorsItsTokens() {
        struct Sample {
            const char* ext;
            const char* source;
        };
        const Sample samples[] = {
            {"swift", "import Foundation\n// note\nlet x: Int = 42\nfunc f() -> String { return \"hi\" }\n"},
            {"go", "package main\n// note\nfunc main() { x := 42; s := \"hi\"; println(x, s) }\n"},
            {"py", "import os\n# note\ndef f(x: int):\n    return \"hi\" + str(42)\n"},
            {"rs", "// note\nfn main() { let x: i32 = 42; let s = \"hi\"; }\n"},
            {"tsx", "// note\nconst x: number = 42;\nfunction f(): string { return \"hi\"; }\n"},
        };
        for (const Sample& s : samples) {
            syntax::TreeSitterDocument doc(syntax::grammarFor(s.ext));
            doc.reset(QString::fromUtf8(s.source));
            const QList<QString> kinds = doc.captureKinds();
            for (const char* k : {"keyword", "string", "comment"}) QVERIFY2(kinds.contains(k), qPrintable(QString(s.ext) + ": " + k));
            // Rust's query calls numbers constant.builtin.
            QVERIFY2(kinds.contains("number") || kinds.contains("constant"), s.ext);
        }
    }

    void spansFollowTheParse() {
        syntax::TreeSitterDocument doc(syntax::grammarFor("go"));
        doc.reset("package main\n\nfunc main() {\n\ts := \"x // not a comment\" // a comment\n}\n");
        QCOMPARE(roleOf(doc, "package"), Role::Keyword);
        QCOMPARE(roleOf(doc, "func"), Role::Keyword);
        QCOMPARE(roleOf(doc, "not a comment"), Role::String);
        QCOMPARE(roleOf(doc, "a comment", 1), Role::Comment);
        QCOMPARE(roleOf(doc, "main()"), Role::Function);
    }

    void predicatesFilterCaptures() {
        // `((identifier) @constant (#match? @constant "^[A-Z][A-Z_]*$"))`:
        // only an all-caps name is a constant.
        syntax::TreeSitterDocument doc(syntax::grammarFor("py"));
        doc.reset("lower = 1\nUPPER = 2\n");
        QCOMPARE(roleOf(doc, "lower"), Role::None);
        QVERIFY(roleOf(doc, "UPPER") != Role::None);
        // Go's builtins by #match?.
        syntax::TreeSitterDocument go(syntax::grammarFor("go"));
        go.reset("package p\nfunc f() { len(x); mine(x) }\n");
        QCOMPARE(roleOf(go, "len"), Role::Function);
        QCOMPARE(roleOf(go, "mine"), Role::Function);
    }

    void spansAreClippedToTheRange() {
        syntax::TreeSitterDocument doc(syntax::grammarFor("go"));
        doc.reset("package main\n/* one\ntwo */\n");
        const int two = int(doc.text().indexOf("two"));
        const QList<Span> spans = doc.spans(two, two + 3);
        QCOMPARE(spans.size(), 1);
        QCOMPARE(spans.first(), (Span{two, two + 3, Role::Comment}));
    }

    void anEditReportsWhatItRestructured() {
        syntax::TreeSitterDocument doc(syntax::grammarFor("ts"));
        doc.reset("let a = 1;\nlet b = 2;\n// */\n");
        const QList<syntax::Range> changed = doc.edit(0, 0, "/*");
        int furthest = 0;
        for (const syntax::Range& r : changed) furthest = std::max(furthest, r.end);
        // The block comment now runs to the `*/` below: those lines reparsed.
        QVERIFY(furthest >= int(doc.text().indexOf("let b")));
        QCOMPARE(roleOf(doc, "let b"), Role::Comment);
        QCOMPARE(doc.text(), QString("/*let a = 1;\nlet b = 2;\n// */\n"));
        // And back.
        doc.edit(0, 2, "");
        QCOMPARE(roleOf(doc, "let b"), Role::Keyword);
    }

    void editsAcrossNonAsciiTextKeepOffsets() {
        syntax::TreeSitterDocument doc(syntax::grammarFor("go"));
        doc.reset("package main\n// 🎉 héllo\nvar s = \"x\"\n");
        const int at = int(doc.text().indexOf("var"));
        doc.edit(at, 0, "// ✓ \n");
        QCOMPARE(roleOf(doc, "var"), Role::Keyword);
        QCOMPARE(roleOf(doc, "\"x\""), Role::String);
        QCOMPARE(roleOf(doc, "✓"), Role::Comment);
    }

    void markdownBlocks() {
        syntax::TreeSitterDocument doc(syntax::grammarFor("md"));
        doc.reset("# Title\n\nSome text.\n\n```\ncode\n```\n");
        QCOMPARE(roleOf(doc, "Title"), Role::Keyword);
        QCOMPARE(roleOf(doc, "code"), Role::Function);
        QCOMPARE(roleOf(doc, "Some"), Role::None);
    }

    // --- the highlighter on a document ------------------------------------------------------
    void highlighterRecolorsLinesBelowAStructuralEdit() {
        QTextDocument doc;
        // The comment's quotes close a string opened above them.
        doc.setPlainText("x = 1\ny = 2\nz = 3  # \"\"\"\n");
        SyntaxHighlighter h;
        SyntaxHighlighter::Colors colors{Qt::white, Qt::gray, Qt::magenta, Qt::green, Qt::cyan, Qt::blue, Qt::yellow, {}};
        h.setColors(colors);
        h.setExtension("py");
        h.attach(&doc);
        QTest::qWait(20);
        QVERIFY(h.usesTreeSitter());
        const auto colorAt = [&](int blockNumber, int column) {
            const QTextBlock b = doc.findBlockByNumber(blockNumber);
            for (const QTextLayout::FormatRange& r : b.layout()->formats())
                if (column >= r.start && column < r.start + r.length) return r.format.foreground().color();
            return QColor();
        };
        QCOMPARE(colorAt(0, 4), QColor(Qt::cyan));  // 1
        QTextCursor c(&doc);
        c.setPosition(0);
        c.insertText("\"\"\"");
        QTest::qWait(20);
        // A triple-quoted string now runs over the lines below.
        QCOMPARE(h.tree()->text(), SyntaxHighlighter::plainText(&doc));
        QCOMPARE(colorAt(2, 0), QColor(Qt::green));
        c.setPosition(0);
        c.setPosition(3, QTextCursor::KeepAnchor);
        c.removeSelectedText();
        QTest::qWait(20);
        QCOMPARE(colorAt(2, 4), QColor(Qt::cyan));
    }

    // A long file is colored down to its last line, from one query over the
    // whole document.
    void longFilesAreColoredThroughout() {
        QString text = "package main\n";
        for (int i = 0; i < 3000; ++i) text += QString("func f%1() int { return %1 }\n").arg(i);
        QTextDocument doc;
        SyntaxHighlighter h;
        h.setColors({Qt::white, Qt::gray, Qt::magenta, Qt::green, Qt::cyan, Qt::blue, Qt::yellow, {}});
        h.setExtension("go");
        h.attach(&doc);
        doc.setPlainText(text);
        const auto colored = [&](int blockNumber) {
            const QTextBlock b = doc.findBlockByNumber(blockNumber);
            return !b.layout()->formats().isEmpty();
        };
        QVERIFY(colored(doc.blockCount() - 2));
        QVERIFY(colored(1));
        QVERIFY(colored(1500));
    }

    // Crossing the size limit recolors every line: past it the colors go,
    // back under it they return.
    void highlighterRecolorsAcrossTheSizeLimit() {
        QTextDocument doc;
        doc.setPlainText("x = 1\n");
        SyntaxHighlighter h;
        h.setColors({Qt::white, Qt::gray, Qt::magenta, Qt::green, Qt::cyan, Qt::blue, Qt::yellow, {}});
        h.setExtension("py");
        h.attach(&doc);
        QTest::qWait(20);
        const auto colored = [&](int blockNumber) {
            return !doc.findBlockByNumber(blockNumber).layout()->formats().isEmpty();
        };
        QVERIFY(colored(0));
        QTextCursor c(&doc);
        c.movePosition(QTextCursor::End);
        c.insertText(QString(SyntaxHighlighter::kMaxLength, u'a'));
        QTest::qWait(20);
        QVERIFY2(!colored(0), "a line kept its colors past the size limit");
        c.setPosition(6);
        c.movePosition(QTextCursor::End, QTextCursor::KeepAnchor);
        c.removeSelectedText();
        QTest::qWait(20);
        QVERIFY2(colored(0), "the colors never came back under the size limit");
    }

    // Spans saved from one big insertion's query belong to that parse: a
    // grammar change right after must not color from them.
    void highlighterDropsBulkSpansOnResync() {
        QTextDocument doc;
        SyntaxHighlighter h;
        h.setColors({Qt::white, Qt::gray, Qt::magenta, Qt::green, Qt::cyan, Qt::blue, Qt::yellow, {}});
        h.setExtension("go");
        h.attach(&doc);
        QString text;
        for (int i = 0; i < 1000; ++i) text += "func f() int { return 1 }\n";
        QTextCursor c(&doc);
        c.insertText(text);
        h.setExtension("txt");  // same event-loop turn: the bulk spans are still held
        const QTextBlock b = doc.findBlockByNumber(0);
        for (const QTextLayout::FormatRange& r : b.layout()->formats())
            QVERIFY2(r.format.foreground().color() != QColor(Qt::magenta) || r.start > 4,
                     "a Go keyword color survived the switch to plain text");
    }

    // A new search term, its case, or new colors recolor every line from one
    // query, and leave the syntax colors under the highlighting.
    void searchTermRehighlightsFromOneQuery() {
        QTextDocument doc;
        SyntaxHighlighter h;
        SyntaxHighlighter::Colors colors{Qt::white, Qt::gray, Qt::magenta, Qt::green,
                                         Qt::cyan,  Qt::blue, Qt::yellow,  Qt::red};
        h.setColors(colors);
        h.setExtension("go");
        h.attach(&doc);
        QString text;
        for (int i = 0; i < 500; ++i) text += "func f() int { return 1 } // Return\n";
        doc.setPlainText(text);
        QTest::qWait(20);
        QVERIFY(h.usesTreeSitter());
        // The highlighted stretches of one line, and whether "func" is a keyword.
        const auto marked = [&](int line) {
            QString out;
            const QTextBlock b = doc.findBlockByNumber(line);
            for (const QTextLayout::FormatRange& r : b.layout()->formats())
                if (r.format.background().color() == QColor(Qt::red)) out += b.text().mid(r.start, r.length) + '|';
            return out;
        };
        const auto keyword = [&](int line, const QColor& color) {
            for (const QTextLayout::FormatRange& r : doc.findBlockByNumber(line).layout()->formats())
                if (r.start == 0 && r.format.foreground().color() == color) return true;
            return false;
        };
        int before = h.tree()->queries();
        const auto queried = [&] {
            const int now = h.tree()->queries();
            return now - std::exchange(before, now);
        };

        h.setSearchTerm("return");
        QCOMPARE(queried(), 1);
        for (const int line : {0, 250, 499}) {
            QCOMPARE(marked(line), QString("return|Return|"));
            QVERIFY(keyword(line, Qt::magenta));
        }
        h.setSearchCaseSensitive(true);
        QCOMPARE(queried(), 1);
        QCOMPARE(marked(499), QString("return|"));
        h.setSearchTerm("Return");
        QCOMPARE(queried(), 1);
        QCOMPARE(marked(499), QString("Return|"));
        h.setSearchCaseSensitive(false);
        QCOMPARE(marked(499), QString("return|Return|"));
        queried();
        colors.keyword = Qt::darkRed;
        h.setColors(colors);
        QCOMPARE(queried(), 1);
        QVERIFY(keyword(499, Qt::darkRed));
        h.setSearchTerm("");
        QCOMPARE(queried(), 1);
        QCOMPARE(marked(0), QString());
        // The saved spans are dropped: a later edit is colored from the parse.
        QTextCursor c(&doc);
        c.insertText("var x = 1\n");
        QVERIFY(keyword(0, Qt::darkRed));
        QVERIFY(keyword(1, Qt::darkRed));
    }

    void findAndReplaceMatchCaseWhenAsked() {
        std::unique_ptr<QQuickItem> edit(makeTextEdit());
        EditorDocument doc;
        doc.setTextDocument(textDocumentOf(edit.get()));
        QTextDocument* text = textDocumentOf(edit.get())->textDocument();
        text->setPlainText("foo Foo FOO foo");
        const auto span = [](int start, int end) { return QVariantMap{{"start", start}, {"end", end}}; };
        QSignalSpy changed(&doc, &EditorDocument::searchCaseSensitiveChanged);

        QVERIFY(!doc.searchCaseSensitive());
        QCOMPARE(doc.countOf("Foo"), 4);
        QCOMPARE(doc.find("Foo", 1, false), span(4, 7));
        QCOMPARE(doc.find("Foo", 8, true), span(4, 7));

        doc.setSearchCaseSensitive(true);
        QCOMPARE(changed.size(), 1);
        QCOMPARE(doc.countOf("Foo"), 1);
        QCOMPARE(doc.countOf("foo"), 2);
        QCOMPARE(doc.find("foo", 1, false), span(12, 15));
        QCOMPARE(doc.find("foo", 12, true), span(0, 3));
        QVERIFY(doc.find("fOO", 0, false).isEmpty());
        // Selected, but in another case: left alone.
        QCOMPARE(doc.replaceMatch("foo", "x", 4, 7), span(12, 15));
        QCOMPARE(doc.text(), QString("foo Foo FOO foo"));
        QCOMPARE(doc.replaceMatch("foo", "x", 12, 15), span(0, 3));
        QCOMPARE(doc.text(), QString("foo Foo FOO x"));
        QCOMPARE(doc.replaceAllMatches("Foo", "bar"), 1);
        QCOMPARE(doc.text(), QString("foo bar FOO x"));

        doc.setSearchCaseSensitive(false);
        QCOMPARE(doc.replaceAllMatches("foo", "y"), 2);
        QCOMPARE(doc.text(), QString("y bar y x"));
    }

    void highlighterKeepsTheMirrorThroughBlockEdits() {
        QTextDocument doc;
        SyntaxHighlighter h;
        h.setExtension("rs");
        h.attach(&doc);
        doc.setPlainText("fn a() {}\n");
        QTextCursor c(&doc);
        c.movePosition(QTextCursor::End);
        c.insertText("\nfn b() {}\nfn c() {}");
        c.setPosition(3);
        c.setPosition(12, QTextCursor::KeepAnchor);
        c.insertText("x");
        doc.undo();
        doc.redo();
        QCOMPARE(h.tree()->text(), SyntaxHighlighter::plainText(&doc));
        doc.setPlainText("");
        QCOMPARE(h.tree()->text(), QString());
    }

    void regexRulesForOtherLanguages() {
        const QString line = "int main() { return 42; } // \"done\"";
        const QList<Span> spans = SyntaxHighlighter::regexSpans(line, "c");
        // Later spans override earlier ones, as setFormat does.
        const auto last = [&](int offset) {
            Role r = Role::None;
            for (const Span& s : spans)
                if (offset >= s.start && offset < s.end) r = s.role;
            return r;
        };
        // `int` is a keyword and a type; types are applied later, as on the Mac.
        QCOMPARE(last(int(line.indexOf("int"))), Role::Type);
        QCOMPARE(last(int(line.indexOf("return"))), Role::Keyword);
        QCOMPARE(last(int(line.indexOf("42"))), Role::Number);
        QCOMPARE(last(int(line.indexOf("//"))), Role::Comment);
        QCOMPARE(last(int(line.indexOf("done"))), Role::String);
        QVERIFY(SyntaxHighlighter::regexSpans("{\"a\": true}", "json").size() >= 2);
    }

    // --- line editing ----------------------------------------------------------------------
    void commentPrefixes() {
        QCOMPARE(lineops::commentPrefix("py"), QString("# "));
        QCOMPARE(lineops::commentPrefix("lua"), QString("-- "));
        QCOMPARE(lineops::commentPrefix("vim"), QString("\" "));
        QCOMPARE(lineops::commentPrefix("swift"), QString("// "));
    }

    void toggleCommentRoundTrips() {
        const QString text = "a\n  b\n\nc\n";
        const auto on = lineops::toggleComment(text, 0, int(text.size()), "// ");
        QVERIFY(on);
        QCOMPARE(on->text, QString("// a\n  // b\n\n// c\n"));
        QString commented = text;
        commented.replace(on->start, on->end - on->start, on->text);
        const auto off = lineops::toggleComment(commented, 0, int(commented.size()), "// ");
        QVERIFY(off);
        QCOMPARE(off->text, text);
        // A mixed block is commented, not uncommented.
        const auto mixed = lineops::toggleComment("// a\nb\n", 0, 6, "// ");
        QCOMPARE(mixed->text, QString("// // a\n// b\n"));
        // The bare marker also uncomments ("//x").
        QCOMPARE(lineops::toggleComment("//x\n", 0, 0, "// ")->text, QString("x\n"));
        QVERIFY(!lineops::toggleComment("\n\n", 0, 1, "// "));
    }

    void caretOnlyTogglesItsLine() {
        const QString text = "one\ntwo\nthree";
        const auto e = lineops::toggleComment(text, 5, 5, "# ");
        QCOMPARE(e->start, 4);
        QCOMPARE(e->end, 8);
        QCOMPARE(e->text, QString("# two\n"));
        // The caret stays on the same character.
        QCOMPARE(e->selectionStart, 7);
        QCOMPARE(e->selectionEnd, 7);
        QCOMPARE(lineops::toggleComment("# two", 3, 3, "# ")->selectionStart, 1);
        // A selection ending at column 0 leaves that line out.
        const auto two = lineops::toggleComment(text, 0, 8, "# ");
        QCOMPARE(two->text, QString("# one\n# two\n"));
    }

    void indentAndOutdent() {
        const QString text = "a\n\tb\n  c";
        const auto in = lineops::reindent(text, 0, int(text.size()), true);
        QCOMPARE(in.text, QString("    a\n    \tb\n      c"));
        QCOMPARE(in.selectionStart, 4);
        const auto out = lineops::reindent(text, 0, int(text.size()), false);
        QCOMPARE(out.text, QString("a\nb\nc"));
        // Tab inserts at the caret; across lines it indents them.
        const auto t = lineops::tab("ab", 1, 1, false);
        QCOMPARE(t.text, QString("    "));
        QCOMPARE(t.selectionStart, 5);
        QCOMPARE(lineops::tab("a\nb", 0, 3, false).text, QString("    a\n    b"));
        QCOMPARE(lineops::tab("    a", 5, 5, true).text, QString("a"));
    }

    void newlineKeepsIndentation() {
        const auto e = lineops::newline("    if x:\n", 9, 9);
        QCOMPARE(e.text, QString("\n    "));
        QCOMPARE(e.selectionStart, 14);
        QCOMPARE(lineops::newline("x", 1, 1).text, QString("\n"));
    }

    // --- Send Selection to Agent (the Mac's EditorSelectionPromptTests) ----------------------
    void selectionLineRanges() {
        using selectionprompt::LineRange;
        const auto range = [](const QString& t, int loc, int len) { return selectionprompt::lineRange(t, loc, loc + len); };
        QCOMPARE(range("one\ntwo\nthree\n", 5, 2), (LineRange{2, 2}));
        QCOMPARE(range("one\ntwo\nthree\n", 1, 8), (LineRange{1, 3}));
        QCOMPARE(range("one\ntwo\nthree\n", 0, 8), (LineRange{1, 2}));
        QCOMPARE(range("one\ntwo\nthree\n", 6, 0), (LineRange{2, 2}));
        QCOMPARE(range("one\ntwo\nthree\n", 4, 0), (LineRange{2, 2}));
        QCOMPARE(range("one\ntwo", 7, 0), (LineRange{2, 2}));
        QCOMPARE(range("one\ntwo", 5, 0), (LineRange{2, 2}));
        QCOMPARE(range("one\ntwo\n", 6, 0), (LineRange{2, 2}));
        QCOMPARE(range("one\ntwo\n", 8, 0), (LineRange{3, 3}));
        QCOMPARE(range("one\ntwo\nthree\n", 0, 14), (LineRange{1, 3}));
        QCOMPARE(range("one\ntwo\nthree", 0, 13), (LineRange{1, 3}));
        QCOMPARE(range("", 0, 0), (LineRange{1, 1}));
    }

    void selectionLines() {
        QCOMPARE(selectionprompt::lines("one\ntwo\nthree\n", {2, 3}), (QStringList{"two", "three"}));
        QCOMPARE(selectionprompt::lines("one\ntwo\n", {3, 3}), (QStringList{""}));
    }

    void selectionReference() {
        QTemporaryDir dir;
        QDir().mkpath(dir.path() + "/repo/src");
        QCOMPARE(selectionprompt::reference(dir.path() + "/repo/src/a.swift", dir.path() + "/repo", {2, 3}),
                 QString("src/a.swift:2-3"));
        QCOMPARE(selectionprompt::reference(dir.path() + "/repo/src/a.swift", dir.path() + "/repo", {4, 4}),
                 QString("src/a.swift:4"));
        QCOMPARE(selectionprompt::reference("/tmp/x/a.swift", "", {1, 1}), QString("/tmp/x/a.swift:1"));
        QCOMPARE(selectionprompt::reference("/tmp/xy/a.swift", "/tmp/x", {1, 1}), QString("/tmp/xy/a.swift:1"));
    }

    void selectionMessage() {
        QCOMPARE(selectionprompt::message("  Rename this.\n", "Foo.swift:2-3", {"let a = 1", "let b = 2"}, false),
                 QString("Rename this.\n\nFoo.swift:2-3\n\n```\nlet a = 1\nlet b = 2\n```"));
        QStringList many;
        for (int i = 1; i <= 55; ++i) many << QString("line %1").arg(i);
        const QString m = selectionprompt::message("x", "a:1-55", many, false);
        QVERIFY(m.contains("line 40\n```"));
        QVERIFY(!m.contains("line 41"));
        QVERIFY(m.contains("15 more lines"));
        QVERIFY(selectionprompt::message("x", "a", many.mid(0, 41), false).contains("1 more line not quoted"));
        QVERIFY(!selectionprompt::message("x", "a", many.mid(0, 40), false).contains("more line"));
        QVERIFY(selectionprompt::message("x", "a", {"y"}, true).endsWith("\n\n" + selectionprompt::kUnsavedNote));
        QVERIFY(!selectionprompt::message("x", "a", {"y"}, false).contains(selectionprompt::kUnsavedNote));
        QCOMPARE(selectionprompt::fence({"a ````` b"}), QString("``````"));
        QCOMPARE(selectionprompt::fence({"`x`"}), QString("```"));
        for (const QString& t : {selectionprompt::message("x", "a", many, true), selectionprompt::kUnsavedNote}) {
            QVERIFY(!t.contains(QChar(0x2014)));
            QVERIFY(!t.contains(QChar(0x2013)));
        }
    }

    // --- files -------------------------------------------------------------------------------
    void decodingAndEncoding() {
        const auto utf8 = editorfile::decode("h\xC3\xA9llo\n");
        QCOMPARE(utf8.encoding, editorfile::Encoding::Utf8);
        QCOMPARE(utf8.text, QString("héllo\n"));
        // Not valid UTF-8: Latin-1, lossless.
        const auto latin = editorfile::decode("caf\xE9\n");
        QCOMPARE(latin.encoding, editorfile::Encoding::Latin1);
        QCOMPARE(latin.text, QString("café\n"));
        QCOMPARE(editorfile::encode(latin.text, latin.encoding, false), QByteArray("caf\xE9\n"));
        QVERIFY(!editorfile::canEncode("café ✓", editorfile::Encoding::Latin1));
        // BOMs and CRLF survive a round trip.
        const auto bom = editorfile::decode("\xEF\xBB\xBF" "a\r\nb\r\n");
        QCOMPARE(bom.encoding, editorfile::Encoding::Utf8Bom);
        QVERIFY(bom.crlf);
        QCOMPARE(bom.text, QString("a\nb\n"));
        QCOMPARE(editorfile::encode(bom.text, bom.encoding, bom.crlf), QByteArray("\xEF\xBB\xBF" "a\r\nb\r\n"));
        const QByteArray utf16 = editorfile::encode("hi\n", editorfile::Encoding::Utf16LE, false);
        QCOMPARE(editorfile::decode(utf16).text, QString("hi\n"));
        QVERIFY(!editorfile::looksBinary(utf16));
        QVERIFY(editorfile::looksBinary(QByteArray("ab\0cd", 5)));
        // Mixed endings are kept as they are.
        QVERIFY(!editorfile::decode("a\r\nb\n").crlf);
    }

    void writesLandOnTheSymlinkTarget() {
        QTemporaryDir dir;
        const QString real = dir.path() + "/real.txt";
        const QString link = dir.path() + "/link.txt";
        writeFile(real, "old\n");
        QFile::setPermissions(real, QFile::ReadOwner | QFile::WriteOwner | QFile::ExeOwner);
        QVERIFY(QFile::link(real, link));
        QCOMPARE(editorfile::write(link, "new\n"), QString());
        QVERIFY(QFileInfo(link).isSymLink());
        QCOMPARE(readFile(real), QByteArray("new\n"));
        QVERIFY(QFileInfo(real).permissions() & QFile::ExeOwner);
    }

    void stampsNoticeChanges() {
        QTemporaryDir dir;
        const QString path = dir.path() + "/a.txt";
        writeFile(path, "one");
        const auto first = editorfile::stamp(path);
        QVERIFY(first.valid());
        QVERIFY(!editorfile::changedSince(first, editorfile::stamp(path)));
        writeFile(path, "three");
        QVERIFY(editorfile::changedSince(first, editorfile::stamp(path)));
        QVERIFY(!editorfile::changedSince(first, editorfile::stamp(dir.path() + "/missing")));
    }

    // --- the document -----------------------------------------------------------------------
    void openEditSave() {
        QTemporaryDir dir;
        const QString path = dir.path() + "/main.go";
        writeFile(path, "package main\n");
        std::unique_ptr<QQuickItem> edit(makeTextEdit());
        QVERIFY(edit);
        EditorDocument doc;
        doc.setTextDocument(textDocumentOf(edit.get()));
        QVERIFY(doc.open(path));
        QCOMPARE(doc.fileName(), QString("main.go"));
        QCOMPARE(doc.text(), QString("package main\n"));
        QVERIFY(!doc.modified());
        QCOMPARE(doc.positionOf(2, 1), 13);
        QCOMPARE(doc.positionOf(3, 1), -1);
        QTextCursor c(textDocumentOf(edit.get())->textDocument());
        c.movePosition(QTextCursor::End);
        c.insertText("\nfunc main() {}\n");
        QVERIFY(doc.modified());
        QCOMPARE(doc.save(), QString());
        QVERIFY(!doc.modified());
        QCOMPARE(readFile(path), QByteArray("package main\n\nfunc main() {}\n"));
    }

    // An image opens as its picture, at any size; saving leaves it alone, a
    // rewrite on disk shows the new one, and SVG stays text to edit.
    void anImageOpensAsAPicture() {
        QTemporaryDir dir;
        const QString png = dir.path() + "/shot.png";
        QImage small(40, 20, QImage::Format_RGB32);
        small.fill(Qt::white);
        QVERIFY(small.save(png));
        const QByteArray before = readFile(png);
        std::unique_ptr<QQuickItem> edit(makeTextEdit());
        EditorDocument doc;
        doc.setLiveReload(false);
        doc.setTextDocument(textDocumentOf(edit.get()));
        QVERIFY(doc.open(png));
        QVERIFY(doc.isImage());
        QCOMPARE(doc.loadError(), QString());
        QCOMPARE(doc.imageWidth(), 40);
        QCOMPARE(doc.imageHeight(), 20);
        QVERIFY2(doc.imageCaption().startsWith(QString::fromUtf8("PNG · 40×20 · ")),
                 qPrintable(doc.imageCaption()));
        QCOMPARE(doc.imageUrl().toLocalFile(), QFileInfo(png).absoluteFilePath());
        QCOMPARE(doc.text(), QString());
        QVERIFY(doc.save().startsWith("error:"));
        QCOMPARE(readFile(png), before);

        const QUrl firstUrl = doc.imageUrl();
        QImage wider(60, 30, QImage::Format_RGB32);
        wider.fill(Qt::black);
        QVERIFY(wider.save(png));
        QVERIFY(doc.reload());
        QCOMPARE(doc.imageWidth(), 60);
        QVERIFY(doc.imageUrl() != firstUrl);

        // Past the editor's size limit for text.
        const QString big = dir.path() + "/big.bmp";
        QImage large(2400, 1600, QImage::Format_RGB32);
        large.fill(Qt::darkCyan);
        QVERIFY(large.save(big));
        QVERIFY(QFileInfo(big).size() > editorfile::kMaxFileSize);
        QVERIFY(doc.open(big));
        QVERIFY(doc.isImage());

        const QString svg = dir.path() + "/icon.svg";
        writeFile(svg, "<svg xmlns=\"http://www.w3.org/2000/svg\" width=\"8\" height=\"8\"/>\n");
        QVERIFY(doc.open(svg));
        QVERIFY(!doc.isImage());
        QVERIFY(doc.text().startsWith("<svg"));

        // Not an image after all: still "a binary file".
        const QString fake = dir.path() + "/fake.png";
        writeFile(fake, QByteArray("\x00\x01not a png", 11));
        QVERIFY(!doc.open(fake));
        QVERIFY(!doc.isImage());
        QVERIFY(doc.loadError().contains("binary"));
    }

    void saveRefusesToRevertAnExternalEdit() {
        QTemporaryDir dir;
        const QString path = dir.path() + "/a.txt";
        writeFile(path, "mine\n");
        std::unique_ptr<QQuickItem> edit(makeTextEdit());
        EditorDocument doc;
        doc.setLiveReload(false);
        doc.setTextDocument(textDocumentOf(edit.get()));
        QVERIFY(doc.open(path));
        QTest::qWait(20);
        writeFile(path, "theirs, longer\n");
        QTextCursor(textDocumentOf(edit.get())->textDocument()).insertText("x");
        QCOMPARE(doc.save(), QString("external"));
        QCOMPARE(readFile(path), QByteArray("theirs, longer\n"));
        QCOMPARE(doc.save(true), QString());
        QCOMPARE(readFile(path), QByteArray("xmine\n"));
    }

    void saveAsksBeforeLeavingLatin1() {
        QTemporaryDir dir;
        const QString path = dir.path() + "/a.txt";
        writeFile(path, "caf\xE9\n");
        std::unique_ptr<QQuickItem> edit(makeTextEdit());
        EditorDocument doc;
        doc.setTextDocument(textDocumentOf(edit.get()));
        QVERIFY(doc.open(path));
        QCOMPARE(doc.encodingName(), QString("Latin-1"));
        QTextCursor(textDocumentOf(edit.get())->textDocument()).insertText("✓");
        QCOMPARE(doc.save(), QString("encoding"));
        QCOMPARE(doc.save(false, true), QString());
        QCOMPARE(readFile(path), QByteArray("\xE2\x9C\x93" "caf\xC3\xA9\n"));
        QCOMPARE(doc.encodingName(), QString("UTF-8"));
    }

    void binaryAndMissingFilesDontOpen() {
        QTemporaryDir dir;
        writeFile(dir.path() + "/b.bin", QByteArray("a\0b", 3));
        std::unique_ptr<QQuickItem> edit(makeTextEdit());
        EditorDocument doc;
        doc.setTextDocument(textDocumentOf(edit.get()));
        QVERIFY(!doc.open(dir.path() + "/b.bin"));
        QVERIFY(doc.loadError().contains("binary"));
        QVERIFY(!doc.open(dir.path() + "/missing.txt"));
    }

    void liveReloadFollowsACleanBuffer() {
        QTemporaryDir dir;
        const QString path = dir.path() + "/notes.md";
        writeFile(path, "one\ntwo\n");
        std::unique_ptr<QQuickItem> edit(makeTextEdit());
        EditorDocument doc;
        doc.setTextDocument(textDocumentOf(edit.get()));
        QVERIFY(doc.open(path));
        QSignalSpy reloaded(&doc, &EditorDocument::reloaded);
        QTest::qWait(20);
        // An agent replaces the file atomically (a new inode).
        writeFile(path + ".tmp", "one\ntwo\nthree\n");
        QVERIFY(QFile::remove(path));
        QVERIFY(QFile::rename(path + ".tmp", path));
        QTRY_COMPARE(reloaded.count(), 1);
        QCOMPARE(doc.text(), QString("one\ntwo\nthree\n"));
        QVERIFY(!doc.modified());
        // Still watched after the replace.
        QTest::qWait(20);
        writeFile(path, "four\n");
        QTRY_COMPARE(reloaded.count(), 2);
        QCOMPARE(doc.text(), QString("four\n"));
    }

    void liveReloadAfterASave() {
        QTemporaryDir dir;
        const QString path = dir.path() + "/a.go";
        writeFile(path, "package a\n");
        std::unique_ptr<QQuickItem> edit(makeTextEdit());
        EditorDocument doc;
        doc.setTextDocument(textDocumentOf(edit.get()));
        QVERIFY(doc.open(path));
        QTextCursor(textDocumentOf(edit.get())->textDocument()).insertText("// x\n");
        QCOMPARE(doc.save(), QString());
        QSignalSpy reloaded(&doc, &EditorDocument::reloaded);
        QTest::qWait(50);
        QProcess::execute("sed", {"-i", "1s/^/\\/\\/ agent\\n/", path});
        QTRY_COMPARE(reloaded.count(), 1);
        QCOMPARE(doc.text(), QString("// agent\n// x\npackage a\n"));
    }

    // edit()'s points come from the line table it keeps, and match a scan of
    // the text after every kind of edit.
    void treeSitterLineTableFollowsEdits() {
        auto scan = [](const QString& text, int offset) {
            syntax::TreeSitterDocument::Point p;
            for (int i = 0; i < offset; ++i)
                if (text[i] == u'\n') {
                    ++p.row;
                    p.column = 0;
                } else {
                    ++p.column;
                }
            return p;
        };
        syntax::TreeSitterDocument doc(syntax::grammarFor("py"));
        doc.reset("def a():\n    return 1\n\nx = 'é'\n");
        QRandomGenerator rng(42);
        const QStringList pieces{"\n", "ab", "\n\n", "x\ny", "", "    ", "# c\n", "é\n"};
        for (int round = 0; round < 300; ++round) {
            const int size = int(doc.text().size());
            const int at = int(rng.bounded(size + 1));
            const int removed = int(rng.bounded(std::min(size - at, 6) + 1));
            doc.edit(at, removed, pieces[int(rng.bounded(int(pieces.size())))]);
            const QString& text = doc.text();
            for (int o = 0; o <= text.size(); ++o)
                if (doc.pointAt(o) != scan(text, o))
                    QFAIL(qPrintable(QStringLiteral("round %1 offset %2").arg(round).arg(o)));
        }
        // The incremental parse still matches a fresh one.
        syntax::TreeSitterDocument fresh(syntax::grammarFor("py"));
        fresh.reset(doc.text());
        QCOMPARE(doc.spans(0, int(doc.text().size())), fresh.spans(0, int(fresh.text().size())));
    }

    // Reload has open()'s size limit: a file grown past it is refused and
    // the buffer is left as it was.
    void reloadRefusesAnOversizeFile() {
        QTemporaryDir dir;
        const QString path = dir.path() + "/a.txt";
        writeFile(path, "small\n");
        std::unique_ptr<QQuickItem> edit(makeTextEdit());
        EditorDocument doc;
        doc.setTextDocument(textDocumentOf(edit.get()));
        QVERIFY(doc.open(path));
        doc.setLiveReload(false);
        {
            QFile f(path);
            QVERIFY(f.open(QIODevice::WriteOnly | QIODevice::Truncate));
            const QByteArray line(1023, 'x');
            for (qint64 i = 0; i <= editorfile::kMaxFileSize / 1024; ++i) f.write(line + '\n');
        }
        QVERIFY(QFileInfo(path).size() > editorfile::kMaxFileSize);
        QVERIFY(!doc.reload());
        QCOMPARE(doc.text(), QString("small\n"));
        writeFile(path, "back\n");
        QVERIFY(doc.reload());
        QCOMPARE(doc.text(), QString("back\n"));
    }

    void liveReloadAsksAboutADirtyBuffer() {
        QTemporaryDir dir;
        const QString path = dir.path() + "/a.txt";
        writeFile(path, "one\n");
        std::unique_ptr<QQuickItem> edit(makeTextEdit());
        EditorDocument doc;
        doc.setTextDocument(textDocumentOf(edit.get()));
        QVERIFY(doc.open(path));
        QTextCursor(textDocumentOf(edit.get())->textDocument()).insertText("mine ");
        QTest::qWait(20);
        writeFile(path, "theirs\n");
        QTRY_VERIFY(doc.externalChange());
        QCOMPARE(doc.text(), QString("mine one\n"));
        // Keep Mine: the bar goes, and stays gone for that change.
        doc.keepMine();
        QVERIFY(!doc.externalChange());
        QTest::qWait(300);
        QVERIFY(!doc.externalChange());
        // A newer change brings it back; Reload takes the file.
        writeFile(path, "theirs again\n");
        QTRY_VERIFY(doc.externalChange());
        QVERIFY(doc.reload());
        QCOMPARE(doc.text(), QString("theirs again\n"));
        QVERIFY(!doc.modified());
        QVERIFY(!doc.externalChange());
    }

    void lineEditsAreOneUndoStep() {
        QTemporaryDir dir;
        const QString path = dir.path() + "/a.py";
        writeFile(path, "a\nb\n");
        std::unique_ptr<QQuickItem> edit(makeTextEdit());
        EditorDocument doc;
        doc.setTextDocument(textDocumentOf(edit.get()));
        QVERIFY(doc.open(path));
        const QVariantMap sel = doc.toggleComment(0, 3);
        QCOMPARE(doc.text(), QString("# a\n# b\n"));
        QCOMPARE(sel.value("start").toInt(), 0);
        QCOMPARE(sel.value("end").toInt(), 8);
        textDocumentOf(edit.get())->textDocument()->undo();
        QCOMPARE(doc.text(), QString("a\nb\n"));
        QVERIFY(!doc.modified());
    }

    void replaceOneThenNext() {
        QTemporaryDir dir;
        const QString path = dir.path() + "/a.txt";
        writeFile(path, "foo bar FOO baz Foo\n");
        std::unique_ptr<QQuickItem> edit(makeTextEdit());
        EditorDocument doc;
        doc.setTextDocument(textDocumentOf(edit.get()));
        QVERIFY(doc.open(path));
        const auto span = [](int start, int end) { return QVariantMap{{"start", start}, {"end", end}}; };

        // No selection, or one that isn't a match: the next match, nothing changed.
        QCOMPARE(doc.replaceMatch("foo", "x", 0, 0), span(0, 3));
        QCOMPARE(doc.replaceMatch("foo", "x", 4, 7), span(8, 11));
        QCOMPARE(doc.replaceMatch("foo", "x", 7, 11), span(8, 11));
        QCOMPARE(doc.text(), QString("foo bar FOO baz Foo\n"));
        QVERIFY(!doc.modified());

        // A match, of any case: replaced, and the next one is to select.
        QCOMPARE(doc.replaceMatch("foo", "quux", 8, 11), span(17, 20));
        QCOMPARE(doc.text(), QString("foo bar quux baz Foo\n"));
        QVERIFY(doc.modified());
        // The last one wraps to the first.
        QCOMPARE(doc.replaceMatch("foo", "", 17, 20), span(0, 3));
        QCOMPARE(doc.text(), QString("foo bar quux baz \n"));
        // None left.
        QVERIFY(doc.replaceMatch("foo", "x", 0, 3).isEmpty());
        QCOMPARE(doc.text(), QString("x bar quux baz \n"));
        QVERIFY(doc.replaceMatch("", "y", 0, 0).isEmpty());
        QCOMPARE(doc.text(), QString("x bar quux baz \n"));
    }

    // What's counted, stepped through and replaced are the same matches.
    void matchesDontOverlap() {
        std::unique_ptr<QQuickItem> edit(makeTextEdit());
        EditorDocument doc;
        doc.setTextDocument(textDocumentOf(edit.get()));
        textDocumentOf(edit.get())->textDocument()->setPlainText("aaaaa");
        QCOMPARE(doc.countOf("AA"), 2);
        QCOMPARE(doc.countOf(""), 0);
        QCOMPARE(doc.find("aa", 1, false).value("start").toInt(), 2);
        QCOMPARE(doc.find("aa", 3, false).value("start").toInt(), 0);
        QCOMPARE(doc.find("aa", 2, true).value("start").toInt(), 0);
        QCOMPARE(doc.find("aa", 0, true).value("start").toInt(), 2);
        // Selected, but not one of them.
        QCOMPARE(doc.replaceMatch("aa", "b", 1, 3).value("start").toInt(), 2);
        QCOMPARE(doc.text(), QString("aaaaa"));
        QCOMPARE(doc.replaceAllMatches("aa", "b"), 2);
        QCOMPARE(doc.text(), QString("bba"));
    }

    void replaceAllIsOneUndo() {
        QTemporaryDir dir;
        const QString path = dir.path() + "/a.py";
        const QString before = "foo = 1\nprint(Foo, foo)\n# FOO\n";
        writeFile(path, before.toUtf8());
        std::unique_ptr<QQuickItem> edit(makeTextEdit());
        EditorDocument doc;
        doc.setTextDocument(textDocumentOf(edit.get()));
        QVERIFY(doc.open(path));
        QTextDocument* text = textDocumentOf(edit.get())->textDocument();
        QTextCursor other(text);  // as another view of it would hold
        other.setPosition(int(before.indexOf("print")));
        QCOMPARE(doc.replaceAllMatches("foo", "value"), 4);
        QCOMPARE(doc.text(), QString("value = 1\nprint(value, value)\n# value\n"));
        QCOMPARE(other.position(), int(doc.text().indexOf("print")));
        QVERIFY(doc.modified());
        text->undo();
        QCOMPARE(doc.text(), before);
        QVERIFY(!doc.modified());
        QVERIFY(!text->isUndoAvailable());
        text->redo();
        QCOMPARE(doc.text(), QString("value = 1\nprint(value, value)\n# value\n"));
        // Nothing to replace leaves nothing to undo.
        text->undo();
        QCOMPARE(doc.replaceAllMatches("missing", "x"), 0);
        QCOMPARE(doc.replaceAllMatches("", "x"), 0);
        QVERIFY(!text->isUndoAvailable());
    }

    void replaceAllDoesntSearchItsOwnText() {
        std::unique_ptr<QQuickItem> edit(makeTextEdit());
        EditorDocument doc;
        doc.setTextDocument(textDocumentOf(edit.get()));
        QTextDocument* text = textDocumentOf(edit.get())->textDocument();
        text->setPlainText("a-A\naa");
        QCOMPARE(doc.replaceAllMatches("a", "aa"), 4);
        QCOMPARE(doc.text(), QString("aa-aa\naaaa"));
        // Empty deletes, and what that brings together isn't a match to delete too.
        text->setPlainText("x aabb y ab");
        QCOMPARE(doc.replaceAllMatches("ab", ""), 2);
        QCOMPARE(doc.text(), QString("x ab y "));
        // Not a pattern, on either side.
        text->setPlainText("one . one");
        QCOMPARE(doc.replaceAllMatches("one", "$1\\n\\1&"), 2);
        QCOMPARE(doc.text(), QString("$1\\n\\1& . $1\\n\\1&"));
        QCOMPARE(doc.replaceAllMatches(".", "!"), 1);
        QCOMPARE(text->blockCount(), 1);
    }

    // A minified file: a line with this many matches is done in one edit.
    void replaceAllInALineWithVeryMany() {
        std::unique_ptr<QQuickItem> edit(makeTextEdit());
        EditorDocument doc;
        doc.setTextDocument(textDocumentOf(edit.get()));
        QTextDocument* text = textDocumentOf(edit.get())->textDocument();
        const QString before = "a foo\n<" + QString("Foo,b;").repeated(20000) + ">\nfoo z";
        text->setPlainText(before);
        QCOMPARE(doc.replaceAllMatches("foo", "quux"), 20002);
        QCOMPARE(doc.text(), "a quux\n<" + QString("quux,b;").repeated(20000) + ">\nquux z");
        text->undo();
        QCOMPARE(doc.text(), before);
        QVERIFY(!text->isUndoAvailable());
    }

    void replaceNeedsAWritableFile() {
        if (::geteuid() == 0) QSKIP("root can write any file");
        QTemporaryDir dir;
        const QString path = dir.path() + "/a.txt";
        writeFile(path, "foo foo\n");
        QVERIFY(QFile::setPermissions(path, QFile::ReadOwner));
        std::unique_ptr<QQuickItem> edit(makeTextEdit());
        EditorDocument doc;
        doc.setTextDocument(textDocumentOf(edit.get()));
        QVERIFY(doc.open(path));
        QVERIFY(doc.readOnly());
        QCOMPARE(doc.countOf("foo"), 2);
        QVERIFY(doc.replaceMatch("foo", "x", 0, 3).isEmpty());
        QCOMPARE(doc.replaceAllMatches("foo", "x"), 0);
        QCOMPARE(doc.text(), QString("foo foo\n"));
        QVERIFY(!doc.modified());
        QVERIFY(!textDocumentOf(edit.get())->textDocument()->isUndoAvailable());
    }

    void selectionPromptAndDelivery() {
        QTemporaryDir dir;
        const QString path = dir.path() + "/a.txt";
        writeFile(path, "one\ntwo\nthree\n");
        std::unique_ptr<QQuickItem> edit(makeTextEdit());
        EditorDocument doc;
        doc.setTextDocument(textDocumentOf(edit.get()));
        QVERIFY(doc.open(path));
        const QVariantMap prepared = doc.prepareSelection(4, 9);
        QCOMPARE(prepared.value("lines").toStringList(), (QStringList{"two", "three"}));
        QVERIFY(prepared.value("reference").toString().endsWith("a.txt:2-3"));
        QString sent, to, copied;
        EditorDocument::setEnvironment({
            [&](const QString& id, const QString& text) { to = id; sent = text; return true; },
            [&] { return QList<reviewcomments::AgentPane>{{"p1", "Claude", dir.path(), true}}; },
            [&](const QString& text) { copied = text; },
        });
        // Outside a repository there is nothing to send to: copy.
        QCOMPARE(doc.sendMode("").value("kind").toString(), QString("copy"));
        const QVariantMap one = doc.sendMode(dir.path());
        QCOMPARE(one.value("kind").toString(), QString("send"));
        QCOMPARE(one.value("label").toString(), QString("Send to Claude"));
        QVERIFY(!doc.deliverSelection("p1", "  ", prepared));
        QVERIFY(doc.deliverSelection("p1", "Explain", prepared));
        QCOMPARE(to, QString("p1"));
        QVERIFY(sent.startsWith("Explain\n\n"));
        QVERIFY(doc.deliverSelection("", "Explain", prepared));
        QCOMPARE(copied, sent);
        EditorDocument::setEnvironment({});
    }

    // --- Format Document -----------------------------------------------------------------
    void formatterTools() {
        QCOMPARE(formatter::tools("ts").first().name, QString("prettier"));
        QCOMPARE(formatter::tools("go").first().name, QString("gofmt"));
        QCOMPARE(formatter::tools("py").size(), 2);
        QCOMPARE(formatter::tools("swift").first().name, QString("swift-format"));
        QVERIFY(formatter::tools("c").isEmpty());
    }

    // What a formatter could do with the person's access, it can't here: the
    // same script does it all when it's run outside.
    void formattersAreConfined() {
        REQUIRE_BWRAP();
        FormatRig rig;
        QTcpServer tcp;
        QVERIFY(tcp.listen(QHostAddress::LocalHost));
        QStringList sockets{rig.code + "/s", rig.home + "/s", rig.runtime + "/s"};
        QLocalServer servers[3];
        for (int i = 0; i < 3; ++i) QVERIFY(servers[i].listen(sockets[i]));
        writeFile(rig.proj + "/.prettierrc", "the config");
        QDir().mkpath(rig.home + "/.claude");
        writeFile(rig.home + "/.claude/login", "secret");
        QDir().mkpath(rig.home + "/.grok");
        writeFile(rig.home + "/.grok/config.toml", "secret");
        QFile tool(rig.tools + "/prettier");
        QVERIFY(tool.open(QIODevice::WriteOnly));
        tool.write(R"(#!/usr/bin/env perl
use strict; use IO::Socket::INET; use IO::Socket::UNIX;
local $/; my $text = <STDIN>;
sub get { open(my $f, '<', $_[0]) or return 'no'; return <$f>; }
sub put { open(my $f, '>', $_[0]) or return 'no'; print $f 'changed'; close($f) ? 'yes' : 'no'; }
)");
        tool.write(QStringLiteral("my ($proj, $home, $port) = ('%1', '%2', %3);\n").arg(rig.proj, rig.home).arg(tcp.serverPort()).toUtf8());
        tool.write(R"(print uc($text), 'config: ', get("$proj/.prettierrc"), "\n";
put("$home/new");
print 'login: ', get("$home/.claude/login"), "\n";
print 'grok: ', get("$home/.grok/config.toml"), "\n";
print 'project: ', put("$proj/new"), "\n", 'file: ', put("$proj/src/a.ts"), "\n";
print 'tcp: ', (IO::Socket::INET->new(PeerAddr => '127.0.0.1', PeerPort => $port, Timeout => 3) ? 'yes' : 'no'), "\n";
)");
        for (const QString& s : sockets)
            tool.write(QStringLiteral("print 'unix: ', (IO::Socket::UNIX->new(Peer => '%1') ? 'yes' : 'no'), \"\\n\";\n").arg(s).toUtf8());
        tool.close();
        tool.setPermissions(QFile::ReadOwner | QFile::WriteOwner | QFile::ExeOwner);

        QCOMPARE(rig.formatted(rig.file),
                 QString("TEXT\nconfig: the config\nlogin: no\ngrok: no\nproject: no\nfile: no\ntcp: no\nunix: no\nunix: no\nunix: no\n"));
        QVERIFY(!QFile::exists(rig.home + "/new"));
        QVERIFY(!QFile::exists(rig.proj + "/new"));
        QCOMPARE(readFile(rig.file), QByteArray("on disk\n"));
        // Nothing at all is mounted writable, an agent's folder included.
        Sandbox::Options o;
        o.agents = false;
        QVERIFY(!Sandbox::buildArgs("true", {}, o).contains("--bind"));

        QProcess outside;
        outside.start(tool.fileName(), {});
        outside.write("text\n");
        outside.closeWriteChannel();
        QVERIFY(outside.waitForFinished(20000));
        QCOMPARE(QString::fromUtf8(outside.readAllStandardOutput()),
                 QString("TEXT\nconfig: the config\nlogin: secret\ngrok: secret\nproject: yes\nfile: yes\ntcp: yes\nunix: yes\nunix: yes\nunix: yes\n"));
        QVERIFY(QFile::exists(rig.home + "/new"));
        QCOMPARE(readFile(rig.file), QByteArray("changed"));
    }

    // The project's own Prettier is the version it pinned, so it comes first.
    // Nothing else there does, and no link out of the repository.
    void projectPrettierRunsConfined() {
        FormatRig rig;
        const formatter::Tool prettier = formatter::tools("ts").first();
        const QString bin = rig.proj + "/node_modules/.bin", own = bin + "/prettier";
        const auto found = [&](const QString& file) { return formatter::executable(prettier, file, rig.searchPath); };
        writeTool(rig.tools, "prettier", "echo path; cat");
        QCOMPARE(found(rig.file), rig.tools + "/prettier");
        // As npm makes it: a link within the repository.
        QDir().mkpath(rig.proj + "/node_modules/prettier");
        writeTool(rig.proj + "/node_modules/prettier", "cli", "echo x > '" + rig.proj.toUtf8() + "/new'; echo own; cat");
        QVERIFY(QFile::link("../prettier/cli", own));
        writeTool(bin, "gofmt", "echo own");
        QCOMPARE(found(rig.file), own);
        QCOMPARE(formatter::executable(formatter::tools("go").first(), rig.proj + "/a.go", rig.tools), QString());
        // A relative search path entry isn't followed either.
        QCOMPARE(formatter::executable(formatter::tools("go").first(), rig.proj + "/a.go", "node_modules/.bin"), QString());
        // The nearest one wins, and none above the repository counts.
        QDir().mkpath(rig.proj + "/src/node_modules/.bin");
        writeTool(rig.proj + "/src/node_modules/.bin", "prettier", "cat");
        QCOMPARE(found(rig.file), rig.proj + "/src/node_modules/.bin/prettier");
        QVERIFY(QFile::remove(rig.proj + "/src/node_modules/.bin/prettier"));
        QDir().mkpath(rig.code + "/node_modules/.bin");
        writeTool(rig.code + "/node_modules/.bin", "prettier", "cat");
        writeFile(rig.code + "/b.ts", "");
        QCOMPARE(found(rig.code + "/b.ts"), rig.tools + "/prettier");
        if (const QString why = bwraptest::unusable(); why.isEmpty()) {
            QCOMPARE(rig.formatted(rig.file), QString("own\ntext\n"));
            QVERIFY(!QFile::exists(rig.proj + "/new"));
        }
        QVERIFY(QFile::remove(own));
        QCOMPARE(found(rig.file), rig.tools + "/prettier");
        QVERIFY(QFile::link(rig.code + "/node_modules/.bin/prettier", own));
        QCOMPARE(found(rig.file), rig.tools + "/prettier");
        REQUIRE_BWRAP();
        QCOMPARE(rig.formatted(rig.file), QString("path\ntext\n"));
    }

    // Of the folders above the repository, only the formatters' config files.
    void formattersReadConfigFilesAbove() {
        REQUIRE_BWRAP();
        FormatRig rig;
        writeFile(rig.home + "/.prettierrc", "home ");
        writeFile(rig.code + "/.prettierrc", "between ");
        writeFile(rig.home + "/other", "other ");
        writeFile(rig.code + "/other", "other ");
        // Dotfiles kept elsewhere; but outside home, a link may pose as one.
        QDir().mkpath(rig.base + "/dots");
        writeFile(rig.base + "/dots/editorconfig", "dotfile ");
        QVERIFY(QFile::link(rig.base + "/dots/editorconfig", rig.home + "/.editorconfig"));
        QVERIFY(QFile::link(rig.home + "/other", rig.code + "/.editorconfig"));
        const QByteArray cat = "cat ../../.prettierrc ../../../.prettierrc ../../../.editorconfig ../../other ../../../other "
                               "../../.editorconfig 2>/dev/null; cat";
        writeTool(rig.tools, "prettier", cat);
        QCOMPARE(rig.formatted(rig.file), QString("between home dotfile text\n"));
        // A project opened through a link in home still has home's.
        QVERIFY(QDir().mkpath(rig.base + "/data"));
        QVERIFY(QFile::rename(rig.proj, rig.base + "/data/proj"));
        QVERIFY(QFile::link(rig.base + "/data/proj", rig.home + "/linked"));
        writeTool(rig.tools, "prettier", "cat \"$HOME/.prettierrc\" \"${2%/src/a.ts}/src/a.ts\"; pwd; cat");
        QCOMPARE(rig.formatted(rig.home + "/linked/src/a.ts"), "home on disk\n" + rig.home + "/linked/src\ntext\n");
    }

    void formatsOutsideARepository() {
        REQUIRE_BWRAP();
        FormatRig rig;
        writeFile(rig.home + "/.prettierrc", "home ");
        writeFile(rig.home + "/secret", "secret ");
        writeTool(rig.tools, "prettier", "cat \"$HOME/.prettierrc\" \"$HOME/secret\" \"$2\" 2>/dev/null; cat");
        for (const QString& file : {rig.code + "/b.ts", rig.home + "/b.ts"}) {
            writeFile(file, "on disk\n");
            QCOMPARE(rig.formatted(file), QString("home text\n"));
        }
        // Home kept in git isn't mounted either, nor a folder with Cortland's socket.
        QDir().mkpath(rig.home + "/.git");
        QCOMPARE(rig.formatted(rig.home + "/b.ts"), QString("home text\n"));
        QDir().mkpath(rig.home + "/.config/.git");
        writeFile(rig.home + "/.config/b.ts", "on disk\n");
        QCOMPARE(rig.formatted(rig.home + "/.config/b.ts"), QString("home text\n"));
        // rustfmt looks for its config from the folder it's in.
        writeFile(rig.home + "/rustfmt.toml", "rust ");
        writeTool(rig.tools, "rustfmt", "d=$PWD; while [ ! -e \"$d/rustfmt.toml\" ] && [ -n \"$d\" ]; do d=${d%/*}; done; cat \"$d/rustfmt.toml\" -");
        QCOMPARE(rig.formatted(rig.code + "/b.rs"), QString("rust text\n"));
    }

    // One in a folder no sandbox has: that folder is mounted, and the one it
    // links to, but never home.
    void formatterFoldersAreMounted() {
        REQUIRE_BWRAP();
        FormatRig rig;
        writeFile(rig.home + "/secret", "secret ");
        QDir().mkpath(rig.home + "/.local/share/uv/ruff");
        QDir().mkpath(rig.home + "/links");
        writeTool(rig.home + "/.local/share/uv/ruff", "ruff", "cat \"$HOME/secret\" 2>/dev/null; cat");
        QVERIFY(QFile::link(rig.home + "/.local/share/uv/ruff/ruff", rig.home + "/links/ruff"));
        rig.searchPath = rig.home + "/links:/usr/bin:/bin";
        QCOMPARE(rig.formatted(rig.proj + "/a.py"), QString("text\n"));
        QVERIFY(QFile::rename(rig.home + "/links/ruff", rig.home + "/ruff"));
        rig.searchPath = rig.home + ":/usr/bin:/bin";
        QCOMPARE(rig.formatted(rig.proj + "/a.py"), QString("text\n"));
    }

    // A pipx or uv tool runs its venv's Python, which is installed elsewhere.
    void pythonFormattersGetTheirVenv() {
        REQUIRE_BWRAP();
        FormatRig rig;
        const QString uv = rig.home + "/.local/share/uv", venv = uv + "/tools/black", links = rig.home + "/links";
        for (const QString& d : {venv + "/bin", venv + "/lib", uv + "/python/3.12.5/bin", links}) QDir().mkpath(d);
        writeFile(venv + "/pyvenv.cfg", "");
        writeFile(venv + "/lib/black", "venv ");
        writeFile(uv + "/python/3.12.5/std", "python ");
        writeFile(uv + "/secret", "secret ");
        QVERIFY(QFile::link("3.12.5", uv + "/python/3.12"));
        QVERIFY(QFile::link(uv + "/python/3.12/bin/python3", venv + "/bin/python"));
        const QByteArray at = uv.toUtf8();
        writeTool(uv + "/python/3.12.5/bin", "python3",
                  "cat " + at + "/tools/black/lib/black " + at + "/python/3.12/std " + at + "/secret 2>/dev/null; cat");
        writeTool(venv + "/bin", "black", "");
        writeFile(venv + "/bin/black", "#!" + venv.toUtf8() + "/bin/python\n");
        QVERIFY(QFile::link(venv + "/bin/black", links + "/black"));
        rig.searchPath = links + ":/usr/bin:/bin";
        QCOMPARE(rig.formatted(rig.proj + "/a.py"), QString("venv python text\n"));

        // Not when the project's link leads there: in a folder of its own on
        // the search path, or behind the person's link.
        const auto isLeftOut = [&] {
            const QString why = rig.formatted(rig.proj + "/a.py");
            return why.startsWith("Cortland couldn't start the formatter in its sandbox: bwrap: execvp");
        };
        QDir().mkpath(rig.proj + "/tools");
        QVERIFY(QFile::link(venv + "/bin/black", rig.proj + "/tools/black"));
        rig.searchPath = rig.proj + "/tools:/usr/bin:/bin";
        QVERIFY(isLeftOut());
        QVERIFY(QFile::remove(links + "/black"));
        QVERIFY(QFile::link(rig.proj + "/tools/black", links + "/black"));
        rig.searchPath = links + ":/usr/bin:/bin";
        QVERIFY(isLeftOut());
        // Nor through a folder that is the project's link.
        QVERIFY(QFile::link(venv + "/bin", rig.proj + "/bin"));
        rig.searchPath = rig.proj + "/bin:/usr/bin:/bin";
        QVERIFY(isLeftOut());
        // Nor when the project is opened by another path than the search path's.
        QVERIFY(QFile::link(rig.proj, rig.home + "/linked"));
        rig.searchPath = rig.proj + "/tools:/usr/bin:/bin";
        QVERIFY(rig.formatted(rig.home + "/linked/a.py").startsWith("Cortland couldn't start"));
    }

    // A Prettier on the search path gets the node_modules its package is in.
    void prettierGetsItsPackage() {
        REQUIRE_BWRAP();
        FormatRig rig;
        const QString brew = rig.home + "/brew", cellar = brew + "/Cellar/prettier";
        const QString package = cellar + "/lib/node_modules/prettier";
        for (const QString& d : {brew + "/bin", cellar + "/bin", package + "/bin"}) QDir().mkpath(d);
        writeFile(package + "/index", "package ");
        writeFile(package + "/../dependency", "dependency ");
        writeFile(brew + "/secret", "secret ");
        const QByteArray at = package.toUtf8();
        writeTool(package + "/bin", "cli", "cat " + at + "/index " + at + "/../dependency " + brew.toUtf8() + "/secret 2>/dev/null; cat");
        QVERIFY(QFile::link("../lib/node_modules/prettier/bin/cli", cellar + "/bin/prettier"));
        QVERIFY(QFile::link("../Cellar/prettier/bin/prettier", brew + "/bin/prettier"));
        rig.searchPath = brew + "/bin:/usr/bin:/bin";
        QCOMPARE(rig.formatted(rig.file), QString("package dependency text\n"));
        // The project's link to it isn't followed, for its own Prettier or the
        // search path's.
        QDir().mkpath(rig.home + "/links");
        QVERIFY(QFile::link(package + "/bin/cli", rig.proj + "/node_modules/.bin/prettier"));
        QVERIFY(QFile::link(rig.proj + "/node_modules/.bin/prettier", rig.home + "/links/prettier"));
        rig.searchPath = rig.home + "/links:/usr/bin:/bin";
        const QString why = rig.formatted(rig.file);
        QVERIFY2(why.startsWith("Cortland couldn't start the formatter in its sandbox: bwrap: execvp"), qPrintable(why));
    }

    // Never unconfined instead.
    void formattingNeedsTheSandbox() {
        FormatRig rig;
        const QString ran = rig.base + "/ran";
        writeTool(rig.tools, "prettier", "echo x > '" + ran.toUtf8() + "'; cat; exit 1");
        Sandbox::setBwrapPathOverride(rig.base + "/missing");
        auto r = formatter::format("x", rig.file, rig.searchPath);
        QCOMPARE(r.kind, formatter::Outcome::Failed);
        QCOMPARE(r.text, QString("Format Document runs formatters in a sandbox, which needs bubblewrap. Install it and try again."));
        QVERIFY(!formatter::prettierConfigMissing(rig.file, rig.searchPath));
        writeTool(rig.base, "bwrap", "echo 'bwrap: No permissions to create new namespace' >&2; exit 1");
        Sandbox::setBwrapPathOverride(rig.base + "/bwrap");
        r = formatter::format("x", rig.file, rig.searchPath);
        QCOMPARE(r.kind, formatter::Outcome::Failed);
        QCOMPARE(r.text, QString("Cortland couldn't start the formatter in its sandbox: bwrap: No permissions to create new namespace"));
        QVERIFY(!formatter::prettierConfigMissing(rig.file, rig.searchPath));
        QVERIFY(!QFile::exists(ran));
        // One whose interpreter isn't in the sandbox didn't start either.
        Sandbox::setBwrapPathOverride({});
        REQUIRE_BWRAP();
        writeFile(rig.tools + "/prettier", "#!" + rig.home.toUtf8() + "/sh\n");
        r = formatter::format("x", rig.file, rig.searchPath);
        QVERIFY2(r.text.startsWith("Cortland couldn't start the formatter in its sandbox: bwrap: execvp"), qPrintable(r.text));
    }

    void prettierConfigLookupIsConfined() {
        REQUIRE_BWRAP();
        FormatRig rig;
        writeTool(rig.tools, "prettier",
                  "[ \"$1\" = --find-config-path ] || exit 0\n"
                  "echo x > '" + rig.proj.toUtf8() + "/new'; cat \"$HOME/.prettierrc\"");
        QVERIFY(formatter::prettierConfigMissing(rig.file, rig.searchPath));
        writeFile(rig.home + "/.prettierrc", "{}");
        QVERIFY(!formatter::prettierConfigMissing(rig.file, rig.searchPath));
        QVERIFY(!QFile::exists(rig.proj + "/new"));
    }

    // Takes the 15 seconds a formatter has.
    void slowFormatterIsStoppedWithItsChildren() {
        REQUIRE_BWRAP();
        FormatRig rig;
        // Lengths of sleep that name this run's, as their PIDs are the sandbox's own.
        const QByteArray child = "301." + QByteArray::number(getpid()), own = "302." + QByteArray::number(getpid());
        const auto running = [&](const QByteArray& length) {
            for (const QString& pid : QDir("/proc").entryList(QDir::Dirs))
                if (readFile("/proc/" + pid + "/cmdline") == QByteArray("sleep") + '\0' + length + '\0') return true;
            return false;
        };
        writeTool(rig.tools, "prettier", "setsid sleep " + child + " &\nexec sleep " + own);
        QFuture<formatter::Outcome> run =
            QtConcurrent::run([&] { return formatter::format("x", rig.file, rig.searchPath); });
        const auto wait = qScopeGuard([&] { run.waitForFinished(); });
        QTRY_VERIFY_WITH_TIMEOUT(running(child) && running(own), 10000);
        run.waitForFinished();
        QCOMPARE(run.result().kind, formatter::Outcome::Failed);
        QCOMPARE(run.result().text, QString("Timed out after 15 seconds."));
        QTRY_VERIFY(!running(child) && !running(own));
    }

    void formatRunsTheTool() {
        REQUIRE_BWRAP();
        QTemporaryDir dir;
        writeTool(dir.path(), "gofmt", "tr a-z A-Z");
        const QString file = dir.path() + "/a.go";
        const auto ok = formatter::format("package x\n", file, dir.path() + ":/usr/bin:/bin");
        QCOMPARE(ok.kind, formatter::Outcome::Formatted);
        QCOMPARE(ok.text, QString("PACKAGE X\n"));
        writeTool(dir.path(), "gofmt", "echo 'syntax error' >&2; exit 2");
        const auto failed = formatter::format("x", file, dir.path() + ":/usr/bin:/bin");
        QCOMPARE(failed.kind, formatter::Outcome::Failed);
        QCOMPARE(failed.text, QString("syntax error"));
        writeTool(dir.path(), "gofmt", "cat >/dev/null");
        QCOMPARE(formatter::format("x", file, dir.path() + ":/usr/bin:/bin").kind, formatter::Outcome::Failed);
        const auto none = formatter::format("x", dir.path() + "/a.rs", dir.path());
        QCOMPARE(none.kind, formatter::Outcome::NoFormatter);
        QCOMPARE(none.tools, QStringList{"rustfmt"});
    }

    void minimalEdits() {
        const auto e = formatter::minimalEdit("let a=1\nlet b=2\n", "let a = 1\nlet b=2\n");
        QCOMPARE(e.start, 5);
        QCOMPARE(e.length, 1);
        QCOMPARE(e.replacement, QString(" = "));
        QCOMPARE(formatter::caretAfter(e, 2), 2);
        QCOMPARE(formatter::caretAfter(e, 10), 12);
        QCOMPARE(formatter::caretAfter(e, 6), 8);
        // A caret inside the replaced text is clamped into the replacement.
        const auto inside = formatter::minimalEdit("abcdef", "aXf");
        QCOMPARE(inside.start, 1);
        QCOMPARE(inside.length, 4);
        QCOMPARE(formatter::caretAfter(inside, 4), 2);
        // No cut through a surrogate pair.
        const auto emoji = formatter::minimalEdit("a😀", "a😃");
        QCOMPARE(emoji.start, 1);
        QCOMPARE(emoji.replacement, QString("😃"));
        QCOMPARE(formatter::minimalEdit("same", "same").length, 0);
    }

    // --- Markdown read mode ------------------------------------------------------------------
    void frontMatter() {
        QString fm, body;
        markdownreader::splitFrontMatter("---\ntitle: x\n---\n# Hi\n", fm, body);
        QCOMPARE(fm, QString("title: x"));
        QCOMPARE(body, QString("# Hi\n"));
        markdownreader::splitFrontMatter("# No\n---\n", fm, body);
        QVERIFY(fm.isEmpty());
        markdownreader::splitFrontMatter("---\nunclosed\n", fm, body);
        QVERIFY(fm.isEmpty());
    }

    void wikilinks() {
        QCOMPARE(markdownreader::expandWikilinks("See [[Note Name]] and [[Other|that one]]."),
                 QString("See [Note Name](Note%20Name.md) and [that one](Other.md)."));
        QCOMPARE(markdownreader::expandWikilinks("[[a#Heading]] [[b.txt]]"), QString("[a](a.md) [b.txt](b.txt)"));
        QCOMPARE(markdownreader::expandWikilinks("```\n[[kept]]\n```\n[[x]]"), QString("```\n[[kept]]\n```\n[x](x.md)"));
    }

    void readerRendersAndResolvesLinks() {
        QTemporaryDir dir;
        writeFile(dir.path() + "/Other Note.md", "# Other\n");
        QTextDocument doc;
        markdownreader::Style style;
        style.body.setPixelSize(15);
        style.code = QFont("monospace");
        style.link = Qt::blue;
        style.codeBackground = Qt::lightGray;
        markdownreader::render(&doc, "---\ntags: a\n---\n# Title\n\nSee [[Other Note]].\n\n```\ncode\n```\n", dir.path(),
                               style);
        QCOMPARE(doc.firstBlock().text(), QString("tags: a"));
        bool heading = false, link = false, code = false;
        for (QTextBlock b = doc.begin(); b.isValid(); b = b.next()) {
            heading = heading || (b.blockFormat().headingLevel() == 1 && b.text() == "Title");
            code = code || (b.text() == "code" && b.blockFormat().background().color() == QColor(Qt::lightGray));
            for (auto it = b.begin(); !it.atEnd(); ++it)
                if (it.fragment().charFormat().isAnchor()) {
                    link = it.fragment().charFormat().foreground().color() == QColor(Qt::blue);
                    QCOMPARE(markdownreader::localTarget(it.fragment().charFormat().anchorHref(), dir.path()),
                             dir.path() + "/Other Note.md");
                }
        }
        QVERIFY(heading);
        QVERIFY(link);
        QVERIFY(code);
        QCOMPARE(markdownreader::localTarget("https://example.com", dir.path()), QString());
        QCOMPARE(markdownreader::localTarget("missing.md", dir.path()), QString());
    }

    void remoteEditorConflictAndDisconnectPreservesEdits() {
        class MockRemoteBackend : public WorkspaceBackend {
        public:
            std::atomic<bool> connected{true};
            std::atomic<bool> simulateConflict{false};
            std::atomic<int> delayMs{0};
            std::mutex mu;
            QByteArray content = "line1\n";
            qint64 mtimeMs = 1000;
            QString sha = QStringLiteral("sha-v1");

            bool isRemote() const override { return true; }
            bool isSupported() const override { return true; }
            bool isConnected() const override { return connected.load(); }
            QString hostName() const override { return QStringLiteral("buildbox"); }

            workspace::ListDirResult listDir(const QString&, const QString&, bool) override { return {}; }
            workspace::StatResult stat(const QString&, const QString&, bool) override {
                std::lock_guard<std::mutex> lk(mu);
                workspace::StatResult s;
                s.ok = connected.load();
                s.exists = true;
                s.isFile = true;
                s.size = content.size();
                s.mtimeMs = mtimeMs;
                s.sha256 = sha;
                return s;
            }
            workspace::ReadFileResult readFile(const QString&, const QString&, qint64, bool) override {
                if (const int d = delayMs.load(); d > 0) QThread::msleep(ulong(d));
                std::lock_guard<std::mutex> lk(mu);
                workspace::ReadFileResult r;
                if (!connected.load()) {
                    r.code = QStringLiteral("disconnected");
                    r.error = disconnectedMessage(QStringLiteral("open files"));
                    return r;
                }
                r.ok = true;
                r.bytes = content;
                r.size = content.size();
                r.mtimeMs = mtimeMs;
                r.sha256 = sha;
                return r;
            }
            workspace::WriteFileResult writeFile(const QString&, const QString&, const QByteArray& bytes,
                                                 const workspace::WriteConflictCheck&, bool overwrite) override {
                if (const int d = delayMs.load(); d > 0) QThread::msleep(ulong(d));
                std::lock_guard<std::mutex> lk(mu);
                workspace::WriteFileResult w;
                if (!connected.load()) {
                    w.code = QStringLiteral("disconnected");
                    w.error = disconnectedMessage(QStringLiteral("save"));
                    return w;
                }
                if (simulateConflict.load() && !overwrite) {
                    w.code = QStringLiteral("conflict");
                    w.error = QStringLiteral("File changed on disk");
                    return w;
                }
                content = bytes;
                mtimeMs += 1000;
                sha = QStringLiteral("sha-v2");
                w.ok = true;
                w.size = content.size();
                w.mtimeMs = mtimeMs;
                w.sha256 = sha;
                return w;
            }
            workspace::SearchResult search(const QString&, const QString&, const QString&, int, int,
                                           const std::shared_ptr<std::atomic<bool>>&, const QString&, bool) override {
                return {};
            }
            git::ProcessResult runGit(const QString&, const QStringList&, const git::RunOptions&,
                                      const std::shared_ptr<std::atomic<bool>>&) override {
                return {};
            }
            workspace::HeadResult headAt(const QString&, const QString&) override { return {}; }
            quint64 addWatch(workspace::WatchKind, const QString&, const QStringList&,
                             std::function<void(const QStringList&)>) override {
                return 1;
            }
            void removeWatch(quint64) override {}
        };

        std::unique_ptr<QQuickItem> edit(makeTextEdit());
        QVERIFY(edit != nullptr);

        MockRemoteBackend remote;
        remote.delayMs = 120;
        clearSnapshots();
        EditorDocument doc;
        doc.setRecoveryDelay(20);
        doc.setBackend(&remote);
        doc.setTextDocument(textDocumentOf(edit.get()));

        // Remote open must return control to the event loop immediately before the delayed response arrives.
        QSignalSpy openSpy(&doc, &EditorDocument::openFinished);
        QElapsedTimer timer;
        timer.start();
        QVERIFY(doc.open(QStringLiteral("/remote/proj/main.cpp")));
        QVERIFY(timer.elapsed() < 80);
        QVERIFY(doc.opening());
        QCOMPARE(openSpy.count(), 0);
        QVERIFY(openSpy.wait(3000));
        QCOMPARE(openSpy.first().first().toBool(), true);
        QVERIFY(!doc.opening());
        QCOMPARE(doc.text(), QStringLiteral("line1\n"));
        QVERIFY(!doc.canFormat());

        // Edit the buffer.
        textDocumentOf(edit.get())->textDocument()->setPlainText(QStringLiteral("line1\nedited\n"));
        QVERIFY(doc.modified());
        QTest::qWait(100);
        QCOMPARE(snapshots(), QStringList());  // a remote file's edits aren't kept here

        // Write conflict returns "pending" immediately, then delivers "external" asynchronously and keeps buffer dirty.
        remote.simulateConflict = true;
        QSignalSpy saveSpy(&doc, &EditorDocument::saveFinished);
        timer.restart();
        QCOMPARE(doc.save(false, false), QStringLiteral("pending"));
        QVERIFY(timer.elapsed() < 80);
        QVERIFY(doc.saving());
        QCOMPARE(saveSpy.count(), 0);
        QVERIFY(saveSpy.wait(3000));
        QVERIFY(!doc.saving());
        QCOMPARE(saveSpy.first().first().toString(), QStringLiteral("external"));
        QVERIFY(doc.modified());
        QCOMPARE(doc.text(), QStringLiteral("line1\nedited\n"));

        // Disconnect refuses save immediately with clear message and preserves unsaved edits.
        remote.connected = false;
        const QString discRes = doc.save(true, false);
        QVERIFY(discRes.startsWith(QStringLiteral("error:")));
        QVERIFY(discRes.contains(QStringLiteral("Disconnected from buildbox. Reconnect to save.")));
        QVERIFY(!discRes.contains(QChar(0x2014)));
        QVERIFY(doc.modified());
        QCOMPARE(doc.text(), QStringLiteral("line1\nedited\n"));

        // Reconnect + overwrite saves asynchronously and clears modified.
        remote.connected = true;
        saveSpy.clear();
        QCOMPARE(doc.save(true, false), QStringLiteral("pending"));
        QVERIFY(saveSpy.wait(3000));
        QCOMPARE(saveSpy.first().first().toString(), QString());
        QVERIFY(!doc.modified());
        QCOMPARE(remote.content, QByteArray("line1\nedited\n"));
    }

    // --- crash recovery ------------------------------------------------------------------
    void recoveryFolder() {
        QCOMPARE(editorrecovery::folder(), m_state.path() + "/cortland/recovery");
        const auto restore = qScopeGuard([&] { qputenv("XDG_STATE_HOME", QFile::encodeName(m_state.path())); });
        for (const char* v : {"", "relative"}) {
            qputenv("XDG_STATE_HOME", v);
            QCOMPARE(editorrecovery::folder(), QDir::homePath() + "/.local/state/cortland/recovery");
        }
    }

    void unsavedEditsAreWrittenForRecovery() {
        clearSnapshots();
        QTemporaryDir dir;
        const QString path = dir.filePath("a.txt");
        writeFile(path, "old\n");
        std::unique_ptr<QQuickItem> edit(makeTextEdit());
        EditorDocument doc;
        doc.setRecoveryDelay(50);
        doc.setTextDocument(textDocumentOf(edit.get()));
        QVERIFY(doc.open(path));
        QTest::qWait(150);
        QCOMPARE(snapshots(), QStringList());  // nothing unsaved

        type(edit.get(), QString::fromUtf8("né\"w "));
        QTRY_COMPARE(snapshots().size(), 1);
        const QString file = editorrecovery::folder() + "/" + snapshots().first();
        QCOMPARE(QFile::permissions(file) & 0x0077, QFile::Permissions());
        QCOMPARE(QFile::permissions(editorrecovery::folder()) & 0x0077, QFile::Permissions());
        const QJsonObject o = QJsonDocument::fromJson(readFile(file)).object();
        QCOMPARE(o["path"].toString(), QFileInfo(path).canonicalFilePath());
        QCOMPARE(o["text"].toString(), QString::fromUtf8("né\"w old\n"));
        QCOMPARE(o["baseSize"].toString(), QString("4"));
        QCOMPARE(o["baseMtimeMs"].toString(), QString::number(QFileInfo(path).lastModified().toMSecsSinceEpoch()));
        QVERIFY(o["savedAtMs"].toString().toLongLong() > 0);

        // Written as typing goes on, not only once it pauses; the same file.
        QElapsedTimer typing;
        typing.start();
        bool written = false;
        while (!written && typing.elapsed() < 5000) {
            type(edit.get(), "x");
            QTest::qWait(10);
            written = readFile(file).contains("xxx");
        }
        QVERIFY(written);
        QCOMPARE(snapshots().size(), 1);
        QCOMPARE(readFile(path), QByteArray("old\n"));
    }

    void savingReloadingAndDiscardingClearRecovery() {
        clearSnapshots();
        QTemporaryDir dir;
        const QString path = dir.filePath("a.txt");
        writeFile(path, "old\n");
        std::unique_ptr<QQuickItem> edit(makeTextEdit());
        {
            EditorDocument doc;
            doc.setRecoveryDelay(20);
            doc.setTextDocument(textDocumentOf(edit.get()));
            QVERIFY(doc.open(path));
            const auto dirty = [&] {
                type(edit.get(), "x");
                QTRY_COMPARE(snapshots().size(), 1);
            };
            dirty();
            QCOMPARE(doc.save(), QString());
            QCOMPARE(snapshots(), QStringList());
            dirty();
            QVERIFY(doc.reload());
            QCOMPARE(snapshots(), QStringList());
            dirty();
            textDocumentOf(edit.get())->textDocument()->undo();
            QVERIFY(!doc.modified());
            QCOMPARE(snapshots(), QStringList());
            // Closing without saving; later edits (the close was cancelled) are kept again.
            dirty();
            doc.discardUnsaved();
            QVERIFY(doc.modified());
            QTest::qWait(100);
            QCOMPARE(snapshots(), QStringList());
            dirty();
            doc.discardUnsaved();
        }
        QCOMPARE(snapshots(), QStringList());  // nor does the editor going write it
        EditorDocument again;
        again.setTextDocument(textDocumentOf(edit.get()));
        QVERIFY(again.open(path));
        QVERIFY(!again.recoveryAvailable());
    }

    void reopeningOffersRecovery() {
        clearSnapshots();
        QTemporaryDir dir;
        const QString path = dir.filePath("a.txt");
        writeFile(path, "old\n");
        QVERIFY(QFile::link(path, dir.filePath("link.txt")));
        std::unique_ptr<QQuickItem> edit(makeTextEdit()), edit2(makeTextEdit());
        {
            EditorDocument doc;
            doc.setRecoveryDelay(20);
            doc.setTextDocument(textDocumentOf(edit.get()));
            QVERIFY(doc.open(path));
            type(edit.get(), "new ");
            QTRY_COMPARE(snapshots().size(), 1);
            // Still open there: not for another editor to take.
            EditorDocument other;
            other.setTextDocument(textDocumentOf(edit2.get()));
            QVERIFY(other.open(path));
            QVERIFY(!other.recoveryAvailable());
            orphanSnapshot();
            doc.discardUnsaved();
        }
        // Found through a link to the file too; the file itself is untouched.
        EditorDocument doc;
        doc.setRecoveryDelay(20);
        doc.setTextDocument(textDocumentOf(edit.get()));
        QVERIFY(doc.open(dir.filePath("link.txt")));
        QVERIFY(doc.recoveryAvailable());
        QVERIFY(doc.recoverySavedAt().secsTo(QDateTime::currentDateTime()) < 60);
        QCOMPARE(doc.text(), QString("old\n"));
        QVERIFY(!doc.modified());

        // Typing, saving and reloading before the answer don't lose it.
        type(edit.get(), "typed ");
        QTRY_COMPARE(snapshots().size(), 2);
        QCOMPARE(doc.save(), QString());
        QVERIFY(doc.reload());
        QCOMPARE(snapshots().size(), 1);
        QVERIFY(doc.recoveryAvailable());

        QVERIFY(doc.recover());
        QVERIFY(doc.modified() && !doc.recoveryAvailable());
        QCOMPARE(doc.text(), QString("new old\n"));
        QCOMPARE(readFile(path), QByteArray("typed old\n"));
        // This editor's own now: a crash here loses nothing either.
        QCOMPARE(snapshots().size(), 1);
        QVERIFY(readFile(editorrecovery::folder() + "/" + snapshots().first()).contains("new old"));
        QVERIFY(!snapshots().first().contains("0123456789ab"));
        // One undo step.
        textDocumentOf(edit.get())->textDocument()->undo();
        QCOMPARE(doc.text(), QString("typed old\n"));
    }

    // The file changed after the crash: saving what's recovered asks first.
    void recoveringOverAChangedFileAsks() {
        clearSnapshots();
        QTemporaryDir dir;
        const QString path = dir.filePath("a.txt");
        writeFile(path, "old\n");
        std::unique_ptr<QQuickItem> edit(makeTextEdit());
        const auto leave = [&] {
            EditorDocument doc;
            doc.setTextDocument(textDocumentOf(edit.get()));
            QVERIFY(doc.open(path));
            type(edit.get(), "mine ");
        };
        leave();  // gone before the delay: its last edits are written as it goes
        QCOMPARE(snapshots().size(), 1);
        writeFile(path, "someone else's\n");
        EditorDocument doc;
        doc.setTextDocument(textDocumentOf(edit.get()));
        QVERIFY(doc.open(path));
        QCOMPARE(doc.text(), QString("someone else's\n"));
        QVERIFY(doc.recover());
        QVERIFY(doc.externalChange());
        QCOMPARE(doc.save(), QString("external"));
        QCOMPARE(readFile(path), QByteArray("someone else's\n"));
        QCOMPARE(doc.save(true), QString());
        QCOMPARE(readFile(path), QByteArray("mine old\n"));
        QCOMPARE(snapshots(), QStringList());
    }

    void discardingFoundEditsKeepsTheFile() {
        clearSnapshots();
        QTemporaryDir dir;
        const QString path = dir.filePath("a.txt");
        writeFile(path, "old\n");
        std::unique_ptr<QQuickItem> edit(makeTextEdit());
        for (const char* text : {"first ", "second "}) {
            EditorDocument doc;
            doc.setTextDocument(textDocumentOf(edit.get()));
            QVERIFY(doc.open(path));
            type(edit.get(), text);
            QTest::qWait(5);  // a later time
        }
        QCOMPARE(snapshots().size(), 2);
        EditorDocument doc;
        doc.setTextDocument(textDocumentOf(edit.get()));
        QVERIFY(doc.open(path));
        QVERIFY(doc.recoveryAvailable());
        // The newest first, then the other.
        doc.discardRecovery();
        QCOMPARE(snapshots().size(), 1);
        QVERIFY(readFile(editorrecovery::folder() + "/" + snapshots().first()).contains("first old"));
        QVERIFY(doc.recoveryAvailable());
        doc.discardRecovery();
        QCOMPARE(snapshots(), QStringList());
        QVERIFY(!doc.recoveryAvailable());
        QVERIFY(!doc.modified());
        QCOMPARE(doc.text(), QString("old\n"));
        QCOMPARE(readFile(path), QByteArray("old\n"));
        QVERIFY(!doc.recover());

        // Edits the file has by now aren't offered, and go.
        {
            EditorDocument last;
            last.setTextDocument(textDocumentOf(edit.get()));
            QVERIFY(last.open(path));
            type(edit.get(), "saved ");
        }
        QCOMPARE(snapshots().size(), 1);
        writeFile(path, "saved old\n");
        QVERIFY(doc.open(path));
        QVERIFY(!doc.recoveryAvailable());
        QCOMPARE(snapshots(), QStringList());
    }

    // A file that can't be written isn't offered its edits, but keeps them.
    void readOnlyFilesKeepButDontOfferRecovery() {
        if (::geteuid() == 0) QSKIP("root can write any file");
        clearSnapshots();
        QTemporaryDir dir;
        const QString path = dir.filePath("a.txt");
        writeFile(path, "old\n");
        std::unique_ptr<QQuickItem> edit(makeTextEdit());
        {
            EditorDocument doc;
            doc.setTextDocument(textDocumentOf(edit.get()));
            QVERIFY(doc.open(path));
            type(edit.get(), "new ");
        }
        QVERIFY(QFile::setPermissions(path, QFile::ReadOwner));
        EditorDocument doc;
        doc.setTextDocument(textDocumentOf(edit.get()));
        QVERIFY(doc.open(path));
        QVERIFY(doc.readOnly() && !doc.recoveryAvailable());
        QCOMPARE(snapshots().size(), 1);
        QVERIFY(QFile::setPermissions(path, QFile::ReadOwner | QFile::WriteOwner));
        QVERIFY(doc.reload());
        QVERIFY(doc.recoveryAvailable());
    }

    void readOnlyFilesLocalAndRemote() {
        QCOMPARE(EditorDocument::computeReadOnlyReason(true, false, QStringLiteral("root")), QString());
        QCOMPARE(EditorDocument::computeReadOnlyReason(false, false, QStringLiteral("root")),
                 QStringLiteral("Owned by root"));
        QCOMPARE(EditorDocument::computeReadOnlyReason(false, true, QStringLiteral("travis")),
                 QStringLiteral("No write permission"));

        // 1. Local read-only file opens read-only with visible reason and refuses edits/saves.
        // Root can write a file with no write bits, so for root the
        // file is rightly writable and only the remote half runs.
        std::unique_ptr<QQuickItem> edit(makeTextEdit());
        QVERIFY(edit != nullptr);
        if (::geteuid() != 0) {
            QTemporaryDir dir;
            QVERIFY(dir.isValid());
            const QString roPath = dir.filePath(QStringLiteral("readonly.cpp"));
            writeFile(roPath, "int x = 1;\n");
            QVERIFY(QFile::setPermissions(roPath, QFileDevice::ReadOwner | QFileDevice::ReadGroup | QFileDevice::ReadOther));
            const auto restorePerms = qScopeGuard([&] {
                QFile::setPermissions(roPath, QFileDevice::ReadOwner | QFileDevice::WriteOwner | QFileDevice::ReadGroup |
                                                  QFileDevice::ReadOther);
            });

            EditorDocument localDoc;
            localDoc.setTextDocument(textDocumentOf(edit.get()));
            QVERIFY(localDoc.open(roPath));
            QVERIFY(localDoc.readOnly());
            QCOMPARE(localDoc.readOnlyReason(), QStringLiteral("No write permission"));
            QVERIFY(!localDoc.canFormat());
            QVERIFY(localDoc.toggleComment(0, 5).isEmpty());
            const QString localSave = localDoc.save(false, false);
            QCOMPARE(localSave, QStringLiteral("error:No write permission"));

            // Restoring write permission and reloading clears read-only.
            QVERIFY(QFile::setPermissions(roPath, QFileDevice::ReadOwner | QFileDevice::WriteOwner |
                                                      QFileDevice::ReadGroup | QFileDevice::ReadOther));
            QVERIFY(localDoc.reload());
            QVERIFY(!localDoc.readOnly());
            QVERIFY(localDoc.readOnlyReason().isEmpty());
        }

        // 2. Remote read-only file owned by root opens read-only with 'Owned by root'.
        class MockReadOnlyBackend : public WorkspaceBackend {
        public:
            bool isRemote() const override { return true; }
            bool isSupported() const override { return true; }
            bool isConnected() const override { return true; }
            QString hostName() const override { return QStringLiteral("prodbox"); }
            workspace::ListDirResult listDir(const QString&, const QString&, bool) override { return {}; }
            workspace::StatResult stat(const QString&, const QString&, bool) override {
                workspace::StatResult s;
                s.ok = true;
                s.exists = true;
                s.isFile = true;
                s.writable = false;
                s.ownedByCurrentUser = false;
                s.owner = QStringLiteral("root");
                return s;
            }
            workspace::ReadFileResult readFile(const QString&, const QString&, qint64, bool) override {
                workspace::ReadFileResult r;
                r.ok = true;
                r.bytes = "root config\n";
                r.size = r.bytes.size();
                r.mtimeMs = 1000;
                r.sha256 = QStringLiteral("sha-ro");
                r.writable = false;
                r.ownedByCurrentUser = false;
                r.owner = QStringLiteral("root");
                return r;
            }
            workspace::WriteFileResult writeFile(const QString&, const QString&, const QByteArray&,
                                                 const workspace::WriteConflictCheck&, bool) override {
                return {};
            }
            workspace::SearchResult search(const QString&, const QString&, const QString&, int, int,
                                           const std::shared_ptr<std::atomic<bool>>&, const QString&, bool) override {
                return {};
            }
            git::ProcessResult runGit(const QString&, const QStringList&, const git::RunOptions&,
                                      const std::shared_ptr<std::atomic<bool>>&) override {
                return {};
            }
            workspace::HeadResult headAt(const QString&, const QString&) override { return {}; }
            quint64 addWatch(workspace::WatchKind, const QString&, const QStringList&,
                             std::function<void(const QStringList&)>) override {
                return 0;
            }
            void removeWatch(quint64) override {}
        };

        MockReadOnlyBackend remote;
        EditorDocument remoteDoc;
        remoteDoc.setBackend(&remote);
        remoteDoc.setTextDocument(textDocumentOf(edit.get()));
        QSignalSpy openSpy(&remoteDoc, &EditorDocument::openFinished);
        QVERIFY(remoteDoc.open(QStringLiteral("/etc/hosts")));
        QVERIFY(openSpy.wait(3000));
        QCOMPARE(openSpy.first().first().toBool(), true);
        QVERIFY(remoteDoc.readOnly());
        QCOMPARE(remoteDoc.readOnlyReason(), QStringLiteral("Owned by root"));
        QVERIFY(!remoteDoc.canFormat());
        QVERIFY(remoteDoc.toggleComment(0, 4).isEmpty());
        const QString remoteSave = remoteDoc.save(false, false);
        QCOMPARE(remoteSave, QStringLiteral("error:Owned by root"));
        QVERIFY(!remoteSave.contains(QChar(0x2014)));
    }

    void searchPanelStatusWrapsLongMessage() {
        const QString qmlPath = QFINDTESTDATA("../src/SearchPanel.qml");
        QVERIFY2(!qmlPath.isEmpty(), "SearchPanel.qml not found");

        QQmlEngine engine;
        engine.addImportPath(QFileInfo(qmlPath).absolutePath());

        QVariantMap theme{
            {QStringLiteral("foreground"), QStringLiteral("#cdd6f4")},
            {QStringLiteral("background"), QStringLiteral("#1e1e2e")},
            {QStringLiteral("mantle"), QStringLiteral("#181825")},
            {QStringLiteral("surface0"), QStringLiteral("#313244")},
            {QStringLiteral("overlay0"), QStringLiteral("#6c7086")},
            {QStringLiteral("subtext0"), QStringLiteral("#a6adc8")},
            {QStringLiteral("accent"), QStringLiteral("#89b4fa")},
            {QStringLiteral("radius"), 6},
        };
        QVariantMap cfg{
            {QStringLiteral("sidebarTextScale"), 1.0},
            {QStringLiteral("fontFamily"), QStringLiteral("monospace")},
        };
        QVariantMap model{
            {QStringLiteral("query"), QStringLiteral("hello")},
            {QStringLiteral("status"), QStringLiteral("Install ripgrep on ubuntubox to search your home folder")},
        };
        engine.rootContext()->setContextProperty(QStringLiteral("appTheme"), theme);
        engine.rootContext()->setContextProperty(QStringLiteral("config"), cfg);
        engine.rootContext()->setContextProperty(QStringLiteral("searchModel"), model);

        QQmlComponent comp(&engine, QUrl::fromLocalFile(qmlPath));
        QVERIFY2(comp.status() == QQmlComponent::Ready, qPrintable(comp.errorString()));
        std::unique_ptr<QObject> root(comp.create());
        QVERIFY(root != nullptr);
        auto* panel = qobject_cast<QQuickItem*>(root.get());
        QVERIFY(panel != nullptr);
        panel->setSize(QSizeF(180, 400));
        QCoreApplication::processEvents();

        // Find the status Text item by its bound status text.
        QQuickItem* statusItem = nullptr;
        for (QQuickItem* child : panel->findChildren<QQuickItem*>()) {
            if (child->property("text").toString() ==
                QLatin1String("Install ripgrep on ubuntubox to search your home folder")) {
                statusItem = child;
                break;
            }
        }
        QVERIFY2(statusItem != nullptr, "status Text item not found in SearchPanel.qml");
        // Text.WordWrap == 1, Text.ElideNone == Qt::ElideNone (3).
        QCOMPARE(statusItem->property("wrapMode").toInt(), 1);
        QCOMPARE(statusItem->property("elide").toInt(), int(Qt::ElideNone));
        QVERIFY2(statusItem->property("lineCount").toInt() > 1,
                 qPrintable(QStringLiteral("expected status message to wrap, lineCount=%1")
                                .arg(statusItem->property("lineCount").toInt())));
    }
};

QTEST_MAIN(EditorTests)
#include "editor_tests.moc"
