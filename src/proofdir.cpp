#include "proofdir.h"

#include "approvals.h"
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

bool inRepository(const QString& path) {
    // Links resolved, and the part that isn't there yet kept.
    for (QString dir = approval::canonical(path);; dir = QFileInfo(dir).path()) {
        const QFileInfo git(QDir(dir).filePath(QStringLiteral(".git")));  // a file in a worktree
        if (git.exists() || git.isSymLink()) return true;
        if (dir == QLatin1String("/") || !dir.startsWith(QLatin1Char('/'))) return false;
    }
}

static QString usualBase() {
    const QString pastes = droppaths::pasteDirectory();
    // On a managed remote host Cortland writes nothing in the home folder but
    // its own (docs/cortlandd.md), so the cache folder won't do there.
    const QString runtime = QDir::cleanPath(qEnvironmentVariable("XDG_RUNTIME_DIR"));
    if (shellintegration::remoteManagedMode() && (runtime.isEmpty() || !pastes.startsWith(runtime + QLatin1Char('/'))))
        return shellintegration::baseDirectory() + QStringLiteral("/proof");
    return QFileInfo(pastes).path() + QStringLiteral("/proof");
}

QString baseDirectory() {
    const QString usual = usualBase();
    if (!inRepository(usual)) return usual;
    // $XDG_CACHE_HOME in a checkout, or a home folder kept in git. One level
    // under /tmp, so nobody else can own a folder above the panes' (ensure
    // refuses a base that isn't this user's).
    return QStringLiteral("/tmp/cortland-proof-%1").arg(::getuid());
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
    if (inRepository(base)) return {};
    if (!droppaths::ensurePrivateDirectory(base) || !droppaths::ensurePrivateDirectory(dir)) return {};
    return QFileInfo(dir).canonicalFilePath();
}

void keep(const QString& directory) {
    if (directory.isEmpty() || inRepository(directory)) return;
    // The base first: made again, it's this user's or nothing.
    if (!droppaths::ensurePrivateDirectory(QFileInfo(directory).path()) || !droppaths::ensurePrivateDirectory(directory)) return;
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
