#include "streamscanner.h"

#include <QRegularExpression>
#include <QStringList>

namespace {
constexpr qsizetype kMaxCarry = 64000;
}

QVector<StreamScanner::Event> StreamScanner::feed(const QByteArray& chunk) {
    QVector<Event> events;
    const qsizetype carried = m_carry.size();
    QByteArray data = m_carry + chunk;
    m_carry.clear();
    auto local = [carried](qsizetype at) { return std::max<qsizetype>(0, at - carried); };
    qsizetype i = 0;
    while (true) {
        const qsizetype start = data.indexOf("\x1b]", i);
        if (start < 0) {
            // A read can end between the ESC and the ']': keep the ESC so
            // the sequence is found when the rest arrives.
            if (data.size() > i && data.endsWith('\x1b')) m_carry = QByteArray(1, '\x1b');
            break;
        }
        // Find the terminator: BEL or ESC backslash.
        qsizetype end = -1, termLen = 0;
        for (qsizetype j = start + 2; j < data.size(); ++j) {
            if (data[j] == '\x07') { end = j; termLen = 1; break; }
            if (data[j] == '\x1b') {
                if (j + 1 >= data.size()) break;  // incomplete ESC at the end
                if (data[j + 1] == '\\') { end = j; termLen = 2; }
                else end = -2;  // another sequence starts: this one was abandoned
                break;
            }
        }
        if (end == -1) {
            // Unterminated: keep it for the next read, within a cap.
            if (data.size() - start <= kMaxCarry) m_carry = data.mid(start);
            break;
        }
        if (end == -2) { i = start + 2; continue; }
        const QByteArray body = data.mid(start + 2, end - start - 2);
        i = end + termLen;
        if (body.startsWith("666;vte.ext.cortland.agent=")) {
            const QByteArray token = body.mid(27);
            static const QRegularExpression valid(QStringLiteral("^[A-Za-z_-]+$"));
            if (valid.match(QString::fromLatin1(token)).hasMatch())
                events.append({Event::AgentToken, QString::fromLatin1(token), {}, local(start), local(i)});
        } else if (body.startsWith("133;") && body.size() >= 5) {
            const QChar kind = QChar::fromLatin1(body[4]);
            if (kind.isLetter()) {
                QString param;
                if (body.size() > 6 && body[5] == ';') param = QString::fromUtf8(body.mid(6));
                events.append({Event::ShellMark, QString(kind), param, local(start), local(i)});
            }
        }
    }
    return events;
}

// Both strippers run on every chunk of output, so they are hand-written
// linear scans rather than regular expressions, which cost seconds on a
// flood of colored output. Each removes exactly what its pattern describes
// and keeps an ESC that doesn't start a complete sequence.

// CSI: ESC [ params [0-?]* intermediates [ -/]* final [@-~]. The parameter
// bytes are ECMA-48's whole 0x30-0x3F range: digits and ';', and also ':'
// (colon SGR, as in 38:2::r:g:b) and '<', '=', '>', '?' (private modes and
// the kitty keyboard protocol, as in CSI = 0;1 u and CSI > 1 u).
QString StreamScanner::stripCsi(const QString& s) {
    if (!s.contains(QChar(0x1b))) return s;
    QString out;
    out.reserve(s.size());
    const qsizetype n = s.size();
    qsizetype kept = 0;
    for (qsizetype i = 0; i < n; ++i) {
        if (s[i] != QChar(0x1b) || i + 1 >= n || s[i + 1] != QChar('[')) continue;
        qsizetype j = i + 2;
        while (j < n && s[j] >= QChar('0') && s[j] <= QChar('?')) ++j;
        while (j < n && s[j] >= QChar(' ') && s[j] <= QChar('/')) ++j;
        if (j >= n || s[j] < QChar('@') || s[j] > QChar('~')) continue;
        out.append(QStringView(s).sliced(kept, i - kept));
        kept = j + 1;
        i = j;
    }
    out.append(QStringView(s).sliced(kept));
    return out;
}

// OSC: ESC ] anything but BEL or ESC, then BEL or ESC backslash
QString StreamScanner::stripOsc(const QString& s) {
    if (!s.contains(QChar(0x1b))) return s;
    QString out;
    out.reserve(s.size());
    const qsizetype n = s.size();
    qsizetype kept = 0;
    for (qsizetype i = 0; i < n; ++i) {
        if (s[i] != QChar(0x1b) || i + 1 >= n || s[i + 1] != QChar(']')) continue;
        qsizetype j = i + 2;
        while (j < n && s[j] != QChar(0x07) && s[j] != QChar(0x1b)) ++j;
        qsizetype end = -1;
        if (j < n && s[j] == QChar(0x07)) end = j + 1;
        else if (j + 1 < n && s[j] == QChar(0x1b) && s[j + 1] == QChar('\\')) end = j + 2;
        if (end < 0) continue;
        out.append(QStringView(s).sliced(kept, i - kept));
        kept = end;
        i = end - 1;
    }
    out.append(QStringView(s).sliced(kept));
    return out;
}

QString StreamScanner::collapseCarriageReturns(const QString& s) {
    QStringList lines = s.split('\n');
    for (QString& line : lines) {
        if (!line.contains('\r')) continue;
        const QStringList parts = line.split('\r');
        QString kept;
        for (const QString& p : parts)
            if (!p.isEmpty()) kept = p;
        line = kept;
    }
    return lines.join('\n');
}

QString StreamScanner::transcript(const QString& s) { return collapseCarriageReturns(stripOsc(stripCsi(s))); }

qsizetype StreamScanner::utf8Length(QStringView s) {
    qsizetype bytes = 0;
    const qsizetype n = s.size();
    for (qsizetype i = 0; i < n; ++i) {
        const char16_t c = s[i].unicode();
        if (c < 0x80) bytes += 1;
        else if (c < 0x800) bytes += 2;
        else if (QChar::isHighSurrogate(c) && i + 1 < n && QChar::isLowSurrogate(s[i + 1].unicode())) {
            bytes += 4;
            ++i;
        } else if (!QChar::isSurrogate(c)) bytes += 3;  // a lone surrogate encodes to nothing
    }
    return bytes;
}

qsizetype StreamScanner::tailStart(QStringView s, qsizetype keep) {
    if (keep >= s.size()) return 0;
    qsizetype cut = s.size() - std::max<qsizetype>(keep, 0);
    if (cut > 0 && cut < s.size() && s[cut].isLowSurrogate() && s[cut - 1].isHighSurrogate()) ++cut;
    return cut;
}
