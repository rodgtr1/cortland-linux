#include "droppaths.h"

#include <QDateTime>
#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QStandardPaths>
#include <QUuid>
#include <unistd.h>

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

QString pasteDirectory() {
    // Private to this user: not a shared /tmp folder, where anyone could
    // read the screenshots or plant a file or link at the next name.
    // $XDG_RUNTIME_DIR is already owner-only; the cache is the fallback.
    // Only when it's really set: without it Qt makes up /tmp/runtime-<user>,
    // back in the shared temp folder.
    QString base;
    if (!qEnvironmentVariableIsEmpty("XDG_RUNTIME_DIR"))
        base = QStandardPaths::writableLocation(QStandardPaths::RuntimeLocation);
    if (base.isEmpty() || base.startsWith(QDir::tempPath() + '/')) base = QStandardPaths::writableLocation(QStandardPaths::GenericCacheLocation);
    if (base.isEmpty()) base = QDir::homePath() + QStringLiteral("/.cache");
    return base + QStringLiteral("/cortland/pastes");
}

bool ensurePrivateDirectory(const QString& directory) {
    if (directory.isEmpty() || !QDir().mkpath(directory)) return false;
    const QFileInfo dir(directory);
    if (dir.isSymLink() || !dir.isDir() || dir.ownerId() != ::getuid()) return false;
    return QFile::setPermissions(directory, QFileDevice::ReadOwner | QFileDevice::WriteOwner | QFileDevice::ExeOwner);
}

QString storePng(const QByteArray& png, const QString& directory) {
    if (png.isEmpty() || !ensurePrivateDirectory(directory)) return {};
    constexpr auto kOwnerOnly = QFileDevice::ReadOwner | QFileDevice::WriteOwner;
    const QString name = QUuid::createUuid().toString(QUuid::Id128).left(8);
    const QString path = directory + "/paste-" + name + ".png";
    QFile f(path);
    // NewOnly: never through a file or link already at that name.
    if (!f.open(QIODevice::WriteOnly | QIODevice::NewOnly)) return {};
    if (!f.setPermissions(kOwnerOnly) || f.write(png) != png.size()) {
        f.remove();
        return {};
    }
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
