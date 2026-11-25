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
        if (start < 0) break;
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

QString StreamScanner::stripCsi(const QString& s) {
    static const QRegularExpression csi(QStringLiteral("\x1b\\[[0-9;?]*[ -/]*[@-~]"));
    return QString(s).remove(csi);
}

QString StreamScanner::stripOsc(const QString& s) {
    static const QRegularExpression osc(QStringLiteral("\x1b\\][^\x07\x1b]*(?:\x07|\x1b\\\\)"));
    return QString(s).remove(osc);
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
