#include "droppaths.h"

#include <QDateTime>
#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QUuid>

namespace droppaths {

QString quoted(const QString& path) {
    QString q = path;
    q.replace('\'', QStringLiteral("'\\''"));
    return '\'' + q + '\'';
}

QString typedText(const QStringList& paths) {
    QStringList out;
    for (const QString& p : paths) out << quoted(p);
    return out.isEmpty() ? QString() : out.join(' ') + ' ';
}

QString pasteDirectory() { return QDir::tempPath() + QStringLiteral("/cortland-pastes"); }

QString storePng(const QByteArray& png, const QString& directory) {
    if (png.isEmpty() || !QDir().mkpath(directory)) return {};
    const QString name = QUuid::createUuid().toString(QUuid::Id128).left(8);
    const QString path = directory + "/paste-" + name + ".png";
    QFile f(path);
    if (!f.open(QIODevice::WriteOnly) || f.write(png) != png.size()) return {};
    return path;
}

int pruneOld(const QString& directory, qint64 maxAgeSeconds) {
    const QDateTime cutoff = QDateTime::currentDateTimeUtc().addSecs(-maxAgeSeconds);
    int removed = 0;
    for (const QFileInfo& f : QDir(directory).entryInfoList(QDir::Files))
        if (f.lastModified().toUTC() < cutoff && QFile::remove(f.absoluteFilePath())) ++removed;
    return removed;
}

}  // namespace droppaths
