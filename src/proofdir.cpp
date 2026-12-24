#include "proofdir.h"

#include "droppaths.h"
#include "shellintegration.h"

#include <QCryptographicHash>
#include <QDateTime>
#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QRegularExpression>

#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>

namespace proofdir {

QString baseDirectory() {
    const QString pastes = droppaths::pasteDirectory();
    // On a managed remote host Cortland writes nothing in the home folder but
    // its own (docs/cortlandd.md), so the cache folder won't do there.
    const QString runtime = QDir::cleanPath(qEnvironmentVariable("XDG_RUNTIME_DIR"));
    if (shellintegration::remoteManagedMode() && (runtime.isEmpty() || !pastes.startsWith(runtime + QLatin1Char('/'))))
        return shellintegration::baseDirectory() + QStringLiteral("/proof");
    return QFileInfo(pastes).path() + QStringLiteral("/proof");
}

QString ensure(const QString& paneId, const QString& base) {
    if (paneId.isEmpty()) return {};
    // Ids are UUIDs. Another name could lead out of the base (`..`), so it's
    // hashed rather than used as it is.
    static const QRegularExpression plain(QStringLiteral("\\A[A-Za-z0-9_-]{1,64}\\z"));
    const QString name = plain.match(paneId).hasMatch()
                             ? paneId
                             : QString::fromLatin1(QCryptographicHash::hash(paneId.toUtf8(), QCryptographicHash::Sha256).toHex());
    const QString dir = base + QLatin1Char('/') + name;
    if (!droppaths::ensurePrivateDirectory(base) || !droppaths::ensurePrivateDirectory(dir)) return {};
    return QFileInfo(dir).canonicalFilePath();
}

void keep(const QString& directory) {
    if (directory.isEmpty() || !droppaths::ensurePrivateDirectory(directory)) return;
    ::utimensat(AT_FDCWD, QFile::encodeName(directory).constData(), nullptr, AT_SYMLINK_NOFOLLOW);
}

int pruneOld(const QString& base, qint64 maxAgeSeconds) {
    if (QFileInfo(base).isSymLink()) return 0;
    const QDateTime cutoff = QDateTime::currentDateTimeUtc().addSecs(-maxAgeSeconds);
    int removed = 0;
    const auto entries = QDir(base).entryInfoList(QDir::Dirs | QDir::Hidden | QDir::NoDotAndDotDot | QDir::NoSymLinks);
    for (const QFileInfo& f : entries)
        if (f.ownerId() == ::getuid() && f.lastModified().toUTC() < cutoff && QDir(f.absoluteFilePath()).removeRecursively())
            ++removed;
    return removed;
}

}  // namespace proofdir
