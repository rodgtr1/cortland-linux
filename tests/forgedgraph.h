#pragma once

#include <QByteArray>
#include <QCryptographicHash>
#include <QFile>
#include <QHash>
#include <QString>
#include <QtEndian>

// Rewrites the commit-graph file at `path` (git commit-graph write) so that it
// gives `commit` the one parent `parent`, as an agent could. False when the
// file isn't as expected (it has to be a SHA-1 repository's).
inline bool forgeCommitGraph(const QString& path, const QString& commit, const QString& parent) {
    QFile f(path);
    if (!f.open(QIODevice::ReadOnly)) return false;
    QByteArray d = f.readAll();
    f.close();
    if (!d.startsWith("CGPH") || d.size() < 8 || d[5] != 1) return false;
    QHash<QByteArray, qsizetype> chunks;
    for (int i = 0; i < d[6]; ++i) chunks.insert(d.mid(8 + 12 * i, 4), qsizetype(qFromBigEndian<quint64>(d.constData() + 12 + 12 * i)));
    if (!chunks.contains("OIDF") || !chunks.contains("OIDL") || !chunks.contains("CDAT")) return false;
    const quint32 count = qFromBigEndian<quint32>(d.constData() + chunks["OIDF"] + 255 * 4);
    qint64 at = -1, to = -1;
    for (quint32 i = 0; i < count; ++i) {
        const QByteArray id = d.mid(chunks["OIDL"] + 20 * i, 20).toHex();
        if (id == commit.toLatin1()) at = i;
        if (id == parent.toLatin1()) to = i;
    }
    if (at < 0 || to < 0) return false;
    // Its tree (20 bytes), two parents, then its generation (30 bits) and date.
    char* row = d.data() + chunks["CDAT"] + 36 * at;
    qToBigEndian<quint32>(quint32(to), row + 20);
    qToBigEndian<quint32>((quint32(100) << 2) | (qFromBigEndian<quint32>(row + 28) & 3), row + 28);
    d.chop(20);
    d += QCryptographicHash::hash(d, QCryptographicHash::Sha1);
    f.setPermissions(f.permissions() | QFileDevice::WriteOwner);
    return f.open(QIODevice::WriteOnly | QIODevice::Truncate) && f.write(d) == d.size();
}
