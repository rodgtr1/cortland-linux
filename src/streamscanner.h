#pragma once

#include <QByteArray>
#include <QString>
#include <QVector>

// Scans a pane's raw pty output for the sequences Cortland acts on itself,
// separately from the terminal engine (docs/protocol.md §5.3, §8.4):
//
//   OSC 666;vte.ext.cortland.agent=<token>   agent status from a hook
//   OSC 133;<A|B|C|D>[;param]                shell-integration marks
//
// A sequence split across reads is buffered until its terminator arrives.
class StreamScanner {
public:
    struct Event {
        enum Kind { AgentToken, ShellMark } kind;
        QString value;   // the token, or the mark letter
        QString param;   // the mark's parameter (C: base64 command, D: exit code)
        // Where the sequence sits in the chunk passed to feed(), in bytes. A
        // sequence that began in an earlier chunk starts at 0.
        qsizetype start = 0;
        qsizetype end = 0;
    };

    QVector<Event> feed(const QByteArray& chunk);

    // Text helpers for pane reads and output matching.
    static QString stripCsi(const QString& s);
    static QString stripOsc(const QString& s);
    // Per line, keeps what was written after the last carriage return, the
    // way a terminal would show it.
    static QString collapseCarriageReturns(const QString& s);
    // CSI and OSC removed, carriage returns collapsed.
    static QString transcript(const QString& s);
    // The bytes `s` takes as UTF-8 (what toUtf8().size() gives; it drops a
    // lone surrogate), without encoding it.
    static qsizetype utf8Length(QStringView s);
    // Where to cut `s` so at most `keep` characters remain after the cut,
    // never between the halves of a surrogate pair.
    static qsizetype tailStart(QStringView s, qsizetype keep);

private:
    QByteArray m_carry;
};
