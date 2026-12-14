#include "agentmail.h"

#include <QFile>
#include <QRegularExpression>
#include <QStringList>

namespace agentmail {

QString label(const QString& name, const QString& shortId) {
    return name.isEmpty() ? QStringLiteral("#") + shortId : name;
}

QString clean(const QString& text) {
    QString out;
    out.reserve(text.size());
    for (const QChar c : text) {
        if (c == QLatin1Char('\n') || c == QLatin1Char('\t')) {
            out += c;
            continue;
        }
        if (c == QLatin1Char('\r')) {
            out += QLatin1Char('\n');
            continue;
        }
        const auto cat = c.category();
        if (cat == QChar::Other_Control || cat == QChar::Other_Format) continue;
        out += c;
    }
    // A sender can't open or close an envelope of its own: "<cortland" and
    // "</cortland" lose their angle bracket to a look-alike.
    static const QRegularExpression tag(QStringLiteral("<(/?)(cortland)"), QRegularExpression::CaseInsensitiveOption);
    out.replace(tag, QStringLiteral("‹\\1\\2"));
    constexpr int kMax = 16000;
    if (out.size() > kMax) out = out.left(kMax) + QStringLiteral("\n[… cut at 16000 characters]");
    return out.trimmed();
}

QString wrap(const QString& from, const QString& text) { return wrap(from, text, {}); }

QString wrap(const QString& from, const QString& text, const QList<QPair<QString, QString>>& attributes) {
    auto attr = [](const QString& v) {
        QString s = clean(v);
        s.replace(QLatin1Char('"'), QLatin1Char('\''));
        s.replace(QLatin1Char('\n'), QLatin1Char(' '));
        return s;
    };
    QString open = QStringLiteral("<cortland");
    if (!from.isEmpty()) open += QStringLiteral(" from=\"%1\"").arg(attr(from));
    for (const auto& [key, value] : attributes)
        if (!value.isEmpty()) open += QStringLiteral(" %1=\"%2\"").arg(key, attr(value));
    return open + QLatin1Char('>') + clean(text) + QStringLiteral("</cortland>");
}

QString lastLines(const QString& screen, int count, int maxChars) {
    QStringList kept;
    const QStringList lines = screen.split(QLatin1Char('\n'));
    for (int i = lines.size() - 1; i >= 0 && kept.size() < count; --i) {
        const QString line = lines[i].trimmed();
        if (!line.isEmpty()) kept.prepend(line);
    }
    QString out = kept.join(QStringLiteral(" · "));
    if (out.size() > maxChars) out = QStringLiteral("…") + out.right(maxChars - 1);
    return out;
}

QString exitReport(int exitCode, const QString& screen, const QString& readTarget) {
    QString head = exitCode < 0 ? QStringLiteral("ended without an exit code (it couldn't start, or was closed).")
                                : QStringLiteral("exited %1.").arg(exitCode);
    const QString tail = lastLines(screen);
    if (!tail.isEmpty()) {
        head += QStringLiteral(" Last lines: ") + tail;
        if (!tail.endsWith(QLatin1Char('.'))) head += QLatin1Char('.');
    }
    return head + QStringLiteral(" Read more: cortland-ctl pane read %1 --source recent").arg(readTarget);
}

QString paneForPid(qint64 pid, const QHash<qint64, QString>& panePids, const std::function<qint64(qint64)>& parentOf) {
    for (int step = 0; pid > 1 && step < 64; ++step) {
        if (const auto it = panePids.constFind(pid); it != panePids.constEnd()) return it.value();
        pid = parentOf(pid);
    }
    return {};
}

qint64 procParent(qint64 pid) {
    QFile f(QStringLiteral("/proc/%1/stat").arg(pid));
    if (!f.open(QIODevice::ReadOnly)) return 0;
    const QByteArray stat = f.readAll();
    // "pid (comm) state ppid …": comm may hold spaces or parentheses, so
    // read after the last ')'.
    const qsizetype close = stat.lastIndexOf(')');
    if (close < 0) return 0;
    const QList<QByteArray> fields = stat.mid(close + 2).split(' ');
    return fields.size() > 1 ? fields[1].toLongLong() : 0;
}

bool inputLeavesDraft(const QByteArray& input, bool draftBefore) {
    bool draft = draftBefore;
    bool inPaste = false;
    for (qsizetype i = 0; i < input.size(); ++i) {
        const unsigned char c = static_cast<unsigned char>(input.at(i));
        if (c == 0x1b) {
            if (i + 1 >= input.size()) break;
            const char next = input.at(i + 1);
            if (next == '[') {
                qsizetype j = i + 2;
                while (j < input.size() && !(input.at(j) >= 0x40 && input.at(j) <= 0x7e)) ++j;
                const QByteArray seq = input.mid(i, j - i + 1);
                if (seq == "\x1b[200~") inPaste = true;
                else if (seq == "\x1b[201~") inPaste = false;
                i = j;
            } else if (next == 'O') {
                i += 2;  // SS3: one more byte (F1-F4, keypad arrows)
            } else {
                i += 1;  // Alt+key or a lone Esc
            }
            continue;
        }
        if (inPaste) {
            if (c >= 0x20 || c == '\n' || c == '\r' || c == '\t') draft = true;
            continue;
        }
        if (c == '\r' || c == 0x03 || c == 0x15) draft = false;
        else if ((c >= 0x20 && c != 0x7f) || c == '\t') draft = true;
    }
    return draft;
}

MailHold mailHold(const MailGate& g) {
    if (!g.agent) return {QStringLiteral("no agent runs there"), false};
    if (g.draft)
        return {QStringLiteral("its input box has text nobody sent (Enter sends it there, Ctrl-C clears it)"), true};
    if (g.msSinceInput >= 0 && g.msSinceInput < 1500) return {QStringLiteral("someone is typing there"), true};
    if (g.state == QLatin1String("done")) return {};
    if (g.state == QLatin1String("ready")) {
        // Ready from a hook: at its prompt (an idle notice) unless the
        // screen shows a question, which typed text would answer.
        if (g.hookAuthoritative && !g.promptOnScreen) return {};
        return {QStringLiteral("it waits at a prompt only you can answer"), true};
    }
    if (g.state == QLatin1String("working"))
        return {QStringLiteral("it is busy: the message goes once it finishes its turn"), false};
    return {QStringLiteral("no agent runs there"), false};
}

QByteArray pasteBytes(const QString& envelope, bool bracketed) {
    const QByteArray body = envelope.toUtf8();
    if (!bracketed) return body;
    QByteArray safe = body;
    // The envelope never carries escapes (clean()), but never let one end the paste.
    safe.replace("\x1b", "");
    return QByteArrayLiteral("\x1b[200~") + safe + QByteArrayLiteral("\x1b[201~");
}

bool bracketedPasteOn(const QByteArray& output) {
    const qsizetype on = output.lastIndexOf("\x1b[?2004h");
    const qsizetype off = output.lastIndexOf("\x1b[?2004l");
    return on >= 0 && on > off;
}

}  // namespace agentmail
