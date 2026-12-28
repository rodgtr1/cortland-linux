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

namespace {
// A key's modifiers as the kitty keyboard protocol and xterm number them.
constexpr int kShift = 1, kAlt = 2, kCtrl = 4, kSuper = 8;
constexpr int kAnyMod = kShift | kAlt | kCtrl | kSuper | 16 | 32;  // not Caps Lock or Num Lock
constexpr qsizetype kMaxPending = 4096;
}  // namespace

void InputBox::clear() {
    m_text = Empty;
    m_chars = 0;
    m_newline = m_backslash = m_below = m_typed = false;
    m_mail = m_touched = m_entered = m_maybeTaken = false;
}

void InputBox::mailTyped(bool only) {
    m_touched = !only;
    m_mail = true;
    m_entered = m_maybeTaken = false;
    setUnknown();
}

void InputBox::setUnknown() {
    m_text = Unknown;
    m_backslash = false;
    ++m_changes;
}

void InputBox::entered() {
    m_below = draft();
    m_entered = true;
    m_text = Empty;
    m_chars = 0;
    m_newline = m_backslash = false;
}

void InputBox::taken() {
    m_below = false;
    if (m_text == Empty) return clear();
    m_mail = m_entered = m_maybeTaken = false;
}

void InputBox::addText(int chars) {
    if (m_text == Empty) {
        m_text = Counted;
        m_chars = 0;
        m_newline = false;
    }
    m_chars += chars;
    m_backslash = false;
    m_typed = true;
    ++m_changes;
}

void InputBox::edited() {
    m_backslash = false;
    if (m_text != Empty) m_text = Unknown;
}

void InputBox::sentOrCleared(Where where) {
    // At a menu the key was the menu's: what's in the box under it stays.
    if (where == AtMenu && m_below) {
        m_text = Empty;
        m_chars = 0;
        m_newline = m_backslash = false;
        return;
    }
    clear();
}

void InputBox::key(int code, int mods, Where where) {
    mods &= kAnyMod;
    const bool plain = !(mods & ~kShift);
    if (code == 13 || code == 57414) {  // Enter, the keypad's too
        if (mods || m_backslash) {
            addText();  // a new line, not a send
            m_newline = true;
        } else {
            sentOrCleared(where);
        }
        return;
    }
    if (code == 127 || code == 8) {
        m_backslash = false;
        if (plain && m_text == Counted && --m_chars <= 0) m_text = Empty;
        return;
    }
    if (code == 9) {
        if (mods & kShift) return;  // switches the agent's mode
        addText();                  // a completion: any length
        m_text = Unknown;
        return;
    }
    if (mods == kCtrl) {
        switch (code) {
        case 'c':
            if (where != Busy) sentOrCleared(where);
            return;
        case 'u':
            if (!m_below && m_text == Counted && !m_newline) clear();
            return;
        case 'j':
            addText();
            m_newline = true;
            return;
        case 'h': return key(127, 0, where);
        case 'i': return key(9, 0, where);
        case 'm': return key(13, 0, where);
        case 'v':  // an image from the clipboard
        case 'y':  // what was cut, or an undo: text back, of any length
        case '_':
        case '-':
            addText();
            m_text = Unknown;
            return;
        default:
            ++m_changes;  // a search of earlier prompts, say
            return edited();
        }
    }
    if (!plain) return edited();
    if (code >= 57399 && code <= 57416) return addText();     // the keypad's characters
    if (code >= 57441 && code <= 57454) return;               // a modifier by itself
    if (code >= 57344 && code <= 63743) return edited();      // a function key
    if (code >= 0x20) {
        addText();
        m_backslash = code == '\\';
        return;
    }
    edited();  // Escape (vim's normal mode, or clearing it twice over)
}

void InputBox::csi(const QByteArray& params, char final, Where where, bool& pressed) {
    if (!params.isEmpty() && params.at(0) >= '<') return;  // mouse, or a reply to a query
    const QList<QByteArray> fields = params.split(';');
    const auto number = [&](int i, int sub, int missing) {
        const QList<QByteArray> parts = fields.value(i).split(':');
        bool ok = false;
        const int n = parts.value(sub).toInt(&ok);
        return ok ? n : missing;
    };
    if (final == '~' && number(0, 0, 0) == 200) {
        m_paste = pressed = true;
        return;
    }
    // Focus, a legacy mouse report, the cursor's place, status, size.
    if (QByteArrayLiteral("IOMRnctyx").contains(final)) return;
    if (number(1, 1, 1) == 3) return;  // a key let go
    pressed = true;
    const int mods = number(1, 0, 1) - 1;
    if (final == 'u') return key(number(0, 0, 0), mods, where);
    if (final == '~' && number(0, 0, 0) == 27 && fields.size() > 2) return key(number(2, 0, 0), mods, where);
    if (final == 'Z') return;                           // Shift+Tab: the agent's mode
    if (final == '~' && number(0, 0, 0) == 3) return;  // Delete: takes text away at most
    if (final == 'A' || final == 'B') ++m_changes;      // may bring back an earlier prompt
    edited();
}

bool InputBox::feed(const QByteArray& input, Where where) {
    if (where == AtMenu) {
        if (!m_atMenu) {
            m_below = draft();
            m_text = Empty;
            m_atMenu = true;
        }
        // A digit picks the menu's option by itself.
        if (input.size() == 1 && input.at(0) >= '1' && input.at(0) <= '9' && m_text == Empty && m_pending.isEmpty())
            return true;
    } else {
        m_atMenu = false;
    }
    const QByteArray in = m_pending + input;
    m_pending.clear();
    bool pressed = false;
    for (qsizetype i = 0; i < in.size(); ++i) {
        const unsigned char c = static_cast<unsigned char>(in.at(i));
        if (c == 0x1b) {
            const auto later = [&] {
                // The rest comes with the next bytes. (Never that much.)
                m_pending = in.mid(i);
                if (m_pending.size() <= kMaxPending) return;
                m_pending.clear();
                setUnknown();
            };
            const qsizetype left = in.size() - i;
            if (left == 1) {
                if (in.size() > 1 || m_paste) {
                    later();
                } else {
                    key(27, 0, where);
                    pressed = true;
                }
                break;
            }
            const char next = in.at(i + 1);
            const bool alone = in.size() == 2 && !m_paste;  // Alt and that key, not the start of a sequence
            if (!alone && next == '[') {
                qsizetype j = i + 2;
                while (j < in.size() && !(in.at(j) >= 0x40 && in.at(j) <= 0x7e)) ++j;
                if (j >= in.size()) {
                    later();
                    break;
                }
                const QByteArray params = in.mid(i + 2, j - i - 2);
                if (m_paste) {
                    if (in.at(j) == '~' && params == "201") m_paste = false;
                } else if (in.at(j) == 'M' && params.isEmpty()) {
                    // A mouse report of old: three more bytes, any of them.
                    if (j + 3 >= in.size()) {
                        later();
                        break;
                    }
                    j += 3;
                } else {
                    csi(params, in.at(j), where, pressed);
                }
                i = j;
                continue;
            }
            if (!alone && !m_paste && QByteArrayLiteral("]P_^X").contains(next)) {
                // A reply as a string (a color, the terminal's name), up to
                // its end. None of it is typed.
                const qsizetype st = in.indexOf("\x1b\\", i + 2);
                const qsizetype bel = next == ']' ? in.indexOf('\x07', i + 2) : -1;
                if (st < 0 && bel < 0) {
                    later();
                    break;
                }
                i = bel >= 0 && (st < 0 || bel < st) ? bel : st + 1;
                continue;
            }
            if (!alone && !m_paste && next == 'O') {
                if (left < 3) {
                    later();
                    break;
                }
                pressed = true;
                const char k = in.at(i + 2);
                if (k == 'M') {
                    key(13, 0, where);
                } else {
                    if (k == 'A' || k == 'B') ++m_changes;
                    edited();
                }
                i += 2;
                continue;
            }
            if (m_paste) continue;
            pressed = true;
            if (next == 0x1b) {  // Escape by itself; the next one starts over
                key(27, 0, where);
                continue;
            }
            key(static_cast<unsigned char>(next), kAlt, where);
            ++i;
            continue;
        }
        pressed = true;
        if (m_paste) {
            if (c == '\n' || c == '\r') {
                addText();
                m_newline = true;
            } else if ((c >= 0x20 && (c & 0xc0) != 0x80) || c == '\t') {
                addText();
            }
            continue;
        }
        if ((c & 0xc0) == 0x80) continue;  // the rest of a UTF-8 character
        if (c == '\r') key(13, 0, where);
        else if (c == '\t') key(9, 0, where);
        else if (c == 0x7f || c == 8) key(127, 0, where);
        else if (c < 0x20) key(c + (c < 0x1b ? 0x60 : 0x40), kCtrl, where);
        else if (c < 0x80) key(c, 0, where);
        else addText();
    }
    // (At a menu, a key that left no text was the menu's.)
    if (pressed && !(where == AtMenu && m_text == Empty)) m_touched = true;
    return pressed;
}

bool inputLeavesDraft(const QByteArray& input, bool draftBefore) {
    InputBox box;
    if (draftBefore) box.setUnknown();
    box.feed(input);
    return box.draft();
}

MailHold mailHold(const MailGate& g) {
    if (!g.agent) return {QStringLiteral("no agent runs there"), false};
    // First: a busy agent isn't an absent one. Whatever else is in the way
    // counts once the turn is over.
    if (g.state == QLatin1String("working"))
        return {QStringLiteral("it is busy: the message goes once it finishes its turn"), false};
    if (g.draft)
        return {QStringLiteral("its input box may hold text nobody sent"), true};
    if (g.msSinceInput >= 0 && g.msSinceInput < 1500) return {QStringLiteral("someone is typing there"), true};
    if (g.state == QLatin1String("done")) return {};
    if (g.state == QLatin1String("ready")) {
        // Ready from a hook: at its prompt (an idle notice) unless the
        // screen shows a question, which typed text would answer.
        if (g.hookAuthoritative && !g.promptOnScreen) return {};
        return {QStringLiteral("it waits at a prompt only you can answer"), true};
    }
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
