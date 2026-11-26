#include "editortext.h"

#include "../reviewcomments.h"

#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QSaveFile>
#include <QStringDecoder>
#include <QStringEncoder>

// --- line operations ---------------------------------------------------------------

namespace lineops {

QString commentPrefix(const QString& extension) {
    const QString e = extension.toLower();
    static const QStringList hash{"py", "rb", "sh", "bash", "zsh", "fish", "yaml", "yml", "toml", "ini", "cfg",
                                  "conf", "r", "pl", "pm", "tcl", "coffee", "ps1", "makefile", "dockerfile",
                                  "gitignore", "env", "properties", "pro", "pri", "cmake", "nix"};
    if (hash.contains(e)) return "# ";
    if (QStringList{"lua", "sql", "hs", "elm", "ada", "vhdl"}.contains(e)) return "-- ";
    if (QStringList{"lisp", "clj", "cljs", "el", "scm"}.contains(e)) return "; ";
    if (e == "vim") return "\" ";
    return "// ";
}

// The lines [lineStart, lineEnd) the selection touches, lineEnd past the
// last one's line break when it has one.
static void lineBlock(const QString& text, int selStart, int selEnd, int& blockStart, int& blockEnd) {
    selStart = std::clamp(selStart, 0, int(text.size()));
    selEnd = std::clamp(selEnd, selStart, int(text.size()));
    blockStart = selStart > 0 ? int(text.lastIndexOf(u'\n', selStart - 1)) + 1 : 0;
    // A selection ending at column 0 still takes that line only when it is empty.
    const int probe = selEnd > selStart && selEnd > 0 && text[selEnd - 1] == u'\n' ? selEnd - 1 : selEnd;
    const int nl = int(text.indexOf(u'\n', probe));
    blockEnd = nl < 0 ? int(text.size()) : nl + 1;
}

static int leadingWhitespace(const QString& line) {
    int i = 0;
    while (i < line.size() && (line[i] == u' ' || line[i] == u'\t')) ++i;
    return i;
}

std::optional<Edit> toggleComment(const QString& text, int selStart, int selEnd, const QString& prefix) {
    int start = 0, end = 0;
    lineBlock(text, selStart, selEnd, start, end);
    QString block = text.mid(start, end - start);
    const bool trailing = block.endsWith(u'\n');
    QStringList lines = block.split(u'\n');
    if (trailing) lines.removeLast();
    const QString bare = prefix.trimmed();
    QList<int> content;
    for (int i = 0; i < lines.size(); ++i)
        if (!lines[i].trimmed().isEmpty()) content << i;
    if (content.isEmpty()) return std::nullopt;
    bool all = true;
    for (int i : content) all = all && lines[i].trimmed().startsWith(bare);
    for (int i : content) {
        QString& line = lines[i];
        const int lead = leadingWhitespace(line);
        if (all) {
            QString rest = line.mid(lead);
            if (rest.startsWith(prefix)) rest = rest.mid(prefix.size());
            else if (rest.startsWith(bare)) {
                rest = rest.mid(bare.size());
                if (rest.startsWith(u' ')) rest = rest.mid(1);
            }
            line = line.left(lead) + rest;
        } else {
            line = line.left(lead) + prefix + line.mid(lead);
        }
    }
    QString out = lines.join(u'\n');
    if (trailing) out += u'\n';
    // A caret stays a caret, on the same text; a selection covers the lines.
    if (selStart == selEnd && lines.size() == 1) {
        const int lineStart = start + leadingWhitespace(lines[0]);
        const int caret = std::clamp(selStart, 0, int(text.size()));
        const int moved = caret < lineStart ? caret : std::max(lineStart, caret + int(out.size()) - (end - start));
        return Edit{start, end, out, moved, moved};
    }
    return Edit{start, end, out, start, start + int(out.size())};
}

static int removeIndent(QString& line, int width) {
    if (line.startsWith(u'\t')) {
        line.remove(0, 1);
        return 1;
    }
    int n = 0;
    while (n < width && n < line.size() && line[n] == u' ') ++n;
    line.remove(0, n);
    return n;
}

Edit reindent(const QString& text, int selStart, int selEnd, bool add, const QString& indent, int indentWidth) {
    int start = 0, end = 0;
    lineBlock(text, selStart, selEnd, start, end);
    QString block = text.mid(start, end - start);
    const bool trailing = block.endsWith(u'\n');
    QStringList lines = block.split(u'\n');
    if (trailing) lines.removeLast();
    if (lines.isEmpty()) lines << QString();
    int firstDelta = 0, total = 0;
    for (int i = 0; i < lines.size(); ++i) {
        int d = 0;
        if (add) {
            lines[i] = indent + lines[i];
            d = int(indent.size());
        } else {
            d = -removeIndent(lines[i], indentWidth);
        }
        if (i == 0) firstDelta = d;
        total += d;
    }
    QString out = lines.join(u'\n');
    if (trailing) out += u'\n';
    const int a = std::clamp(selStart, 0, int(text.size()));
    const int b = std::clamp(selEnd, a, int(text.size()));
    const int newStart = std::max(start, a + firstDelta);
    const int newEnd = std::max(newStart, b + total);
    return Edit{start, end, out, newStart, newEnd};
}

Edit tab(const QString& text, int selStart, int selEnd, bool shift, const QString& indent, int indentWidth) {
    const int a = std::clamp(selStart, 0, int(text.size()));
    const int b = std::clamp(selEnd, a, int(text.size()));
    if (shift || text.mid(a, b - a).contains(u'\n')) return reindent(text, a, b, !shift, indent, indentWidth);
    const int caret = a + int(indent.size());
    return Edit{a, b, indent, caret, caret};
}

Edit newline(const QString& text, int selStart, int selEnd) {
    const int a = std::clamp(selStart, 0, int(text.size()));
    const int b = std::clamp(selEnd, a, int(text.size()));
    const int lineStart = a > 0 ? int(text.lastIndexOf(u'\n', a - 1)) + 1 : 0;
    const QString line = text.mid(lineStart, a - lineStart);
    const QString insert = "\n" + line.left(leadingWhitespace(line));
    const int caret = a + int(insert.size());
    return Edit{a, b, insert, caret, caret};
}

} // namespace lineops

// --- Send Selection to Agent ----------------------------------------------------------

namespace selectionprompt {

int lineNumber(const QString& text, int index) {
    index = std::clamp(index, 0, int(text.size()));
    int line = 1;
    for (int i = 0; i < index; ++i)
        if (text[i] == u'\n') ++line;
    return line;
}

LineRange lineRange(const QString& text, int selStart, int selEnd) {
    const int start = std::clamp(std::min(selStart, selEnd), 0, int(text.size()));
    const int end = std::clamp(std::max(selStart, selEnd), 0, int(text.size()));
    const int first = lineNumber(text, start);
    if (end <= start) return {first, first};
    // The last selected character: a line break belongs to the line it ends.
    return {first, std::max(first, lineNumber(text, end - 1))};
}

QStringList lines(const QString& text, LineRange range) {
    QStringList all = text.split(u'\n');
    // A final line break ends the last line rather than starting another.
    if (text.endsWith(u'\n')) all.removeLast();
    QStringList out;
    for (int n = range.first; n <= range.last; ++n) out << all.value(n - 1);
    return out;
}

QString reference(const QString& filePath, const QString& repositoryRoot, LineRange range) {
    QString path = QDir::cleanPath(filePath);
    if (!repositoryRoot.isEmpty()) {
        // git reports the root with symlinks resolved; the file may be open
        // by a symlinked path.
        const QStringList files{path, QFileInfo(path).canonicalFilePath()};
        const QStringList roots{QDir::cleanPath(repositoryRoot), QFileInfo(repositoryRoot).canonicalFilePath()};
        bool done = false;
        for (const QString& f : files) {
            for (const QString& r : roots) {
                if (done || f.isEmpty() || r.isEmpty() || f == r || !reviewcomments::isWithin(f, r)) continue;
                path = f.mid(r.endsWith('/') ? r.size() : r.size() + 1);
                done = true;
            }
        }
    }
    if (range.first == range.last) return path + ":" + QString::number(range.first);
    return path + ":" + QString::number(range.first) + "-" + QString::number(range.last);
}

QString fence(const QStringList& lines) {
    int longest = 0;
    for (const QString& line : lines) {
        int run = 0;
        for (QChar c : line) {
            run = c == u'`' ? run + 1 : 0;
            longest = std::max(longest, run);
        }
    }
    return QString(std::max(3, longest + 1), u'`');
}

QString message(const QString& instruction, const QString& reference, const QStringList& lines, bool dirty) {
    const QStringList quoted = lines.mid(0, kMaxQuotedLines);
    const QString f = fence(quoted);
    QStringList blocks{instruction.trimmed(), reference, (QStringList{f} + quoted + QStringList{f}).join('\n')};
    const int remaining = int(lines.size() - quoted.size());
    if (remaining > 0) {
        const QString count = remaining == 1 ? QStringLiteral("1 more line") : QString("%1 more lines").arg(remaining);
        blocks << QString("(The range has %1 not quoted here. Read the file for the rest.)").arg(count);
    }
    if (dirty) blocks << kUnsavedNote;
    return blocks.join("\n\n");
}

} // namespace selectionprompt

// --- files ------------------------------------------------------------------------------

namespace editorfile {

QString encodingName(Encoding encoding) {
    switch (encoding) {
    case Encoding::Utf8: return "UTF-8";
    case Encoding::Utf8Bom: return "UTF-8 with BOM";
    case Encoding::Utf16LE: return "UTF-16 LE";
    case Encoding::Utf16BE: return "UTF-16 BE";
    case Encoding::Latin1: return "Latin-1";
    }
    return {};
}

bool looksBinary(const QByteArray& bytes) {
    if (bytes.startsWith("\xFF\xFE") || bytes.startsWith("\xFE\xFF")) return false;
    return bytes.left(8192).contains('\0');
}

Contents decode(const QByteArray& bytes) {
    Contents out;
    QByteArray body = bytes;
    std::optional<QStringConverter::Encoding> converter;
    if (bytes.startsWith("\xEF\xBB\xBF")) {
        out.encoding = Encoding::Utf8Bom;
        body = bytes.mid(3);
        converter = QStringConverter::Utf8;
    } else if (bytes.startsWith("\xFF\xFE")) {
        out.encoding = Encoding::Utf16LE;
        body = bytes.mid(2);
        converter = QStringConverter::Utf16LE;
    } else if (bytes.startsWith("\xFE\xFF")) {
        out.encoding = Encoding::Utf16BE;
        body = bytes.mid(2);
        converter = QStringConverter::Utf16BE;
    }
    if (converter) {
        QStringDecoder d(*converter, QStringConverter::Flag::Stateless);
        out.text = d(body);
    } else {
        QStringDecoder d(QStringConverter::Utf8, QStringConverter::Flag::Stateless);
        out.text = d(body);
        if (d.hasError()) {
            out.encoding = Encoding::Latin1;
            out.text = QString::fromLatin1(body);
        }
    }
    const qsizetype lf = out.text.count(u'\n');
    if (lf > 0 && out.text.count(QStringLiteral("\r\n")) == lf) {
        out.crlf = true;
        out.text.replace(QStringLiteral("\r\n"), QStringLiteral("\n"));
    }
    return out;
}

bool canEncode(const QString& text, Encoding encoding) {
    if (encoding != Encoding::Latin1) return true;
    for (QChar c : text)
        if (c.unicode() > 0xFF) return false;
    return true;
}

QByteArray encode(const QString& text, Encoding encoding, bool crlf) {
    QString t = text;
    if (crlf) t.replace(QStringLiteral("\n"), QStringLiteral("\r\n"));
    switch (encoding) {
    case Encoding::Utf8: return t.toUtf8();
    case Encoding::Utf8Bom: return QByteArray("\xEF\xBB\xBF") + t.toUtf8();
    case Encoding::Latin1: return t.toLatin1();
    case Encoding::Utf16LE: {
        QStringEncoder e(QStringConverter::Utf16LE, QStringConverter::Flag::WriteBom);
        return e(t);
    }
    case Encoding::Utf16BE: {
        QStringEncoder e(QStringConverter::Utf16BE, QStringConverter::Flag::WriteBom);
        return e(t);
    }
    }
    return t.toUtf8();
}

QString writeTarget(const QString& path) {
    QString p = QFileInfo(path).absoluteFilePath();
    for (int hops = 0; hops < 32; ++hops) {
        const QFileInfo info(p);
        if (!info.isSymLink()) break;
        p = info.symLinkTarget();
    }
    return p;
}

Stamp stamp(const QString& path) {
    const QFileInfo info(writeTarget(path));
    if (!info.exists()) return {};
    return Stamp{info.lastModified(QTimeZone::UTC), info.size()};
}

bool changedSince(const Stamp& recorded, const Stamp& current) {
    if (!recorded.valid() || !current.valid()) return false;
    return recorded != current;
}

QString write(const QString& path, const QByteArray& bytes) {
    const QString target = writeTarget(path);
    const QFileInfo before(target);
    QSaveFile f(target);
    // A file in a folder we can't create files in can still be written.
    f.setDirectWriteFallback(true);
    if (!f.open(QIODevice::WriteOnly)) return f.errorString();
    if (f.write(bytes) != bytes.size()) {
        const QString e = f.errorString();
        f.cancelWriting();
        return e;
    }
    if (before.exists()) f.setPermissions(before.permissions());
    if (!f.commit()) return f.errorString();
    return {};
}

} // namespace editorfile
