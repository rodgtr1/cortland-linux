#include "portableruntime.h"

#include "daemonprotocol.h"

#include <QCoreApplication>
#include <QDir>
#include <QDirIterator>
#include <QFile>
#include <QFileInfo>
#include <QMutex>
#include <QStandardPaths>

#include <cerrno>
#include <csignal>
#include <cstdio>
#include <unistd.h>

namespace portableruntime {
namespace {

const char* const kFiles[] = {"cortlandd", "cortland-agent-status", "cortland-telemetry", "cortland-ctl",
                              "cortland-sandbox-net"};
const QString kComplete = QStringLiteral(".complete");

QString g_appImage;
bool g_fromAppImage = false;

QMutex g_mutex;
bool g_staged = false;
QString g_runtimeDir;

QString runtimeRoot() {
    QString data = qEnvironmentVariable("XDG_DATA_HOME");
    if (data.isEmpty() || !QDir::isAbsolutePath(data)) data = QDir::homePath() + QStringLiteral("/.local/share");
    return data + QStringLiteral("/cortland/runtime");
}

bool complete(const QString& dir) {
    if (!QFileInfo::exists(dir + "/" + kComplete)) return false;
    for (const char* f : kFiles)
        if (!QFileInfo(dir + "/" + QLatin1String(f)).isExecutable()) return false;
    return true;
}

// Points <root>/current at `target` (a sibling's name) atomically.
void pointCurrentAt(const QString& root, const QString& target) {
    const QString link = root + QStringLiteral("/current");
    if (QFileInfo(link).symLinkTarget() == root + "/" + target) return;
    const QString tmp = link + QStringLiteral(".new-%1").arg(::getpid());
    QFile::remove(tmp);
    if (::symlink(QFile::encodeName(target).constData(), QFile::encodeName(tmp).constData()) != 0) return;
    if (::rename(QFile::encodeName(tmp).constData(), QFile::encodeName(link).constData()) != 0) QFile::remove(tmp);
}

// Folders some process of ours is running an executable from.
QStringList foldersInUse() {
    QStringList out;
    QDirIterator it(QStringLiteral("/proc"), QDir::Dirs | QDir::NoDotAndDotDot);
    while (it.hasNext()) {
        const QString pid = it.next();
        bool ok = false;
        QFileInfo(pid).fileName().toInt(&ok);
        if (!ok) continue;
        QString exe = QFile::symLinkTarget(pid + QStringLiteral("/exe"));
        if (exe.endsWith(QLatin1String(" (deleted)"))) exe.chop(10);
        if (!exe.isEmpty()) out << QFileInfo(exe).path();
    }
    return out;
}

} // namespace

void captureEnvironment() {
    g_appImage = qEnvironmentVariable("APPIMAGE");
    g_fromAppImage = !g_appImage.isEmpty() && qEnvironmentVariableIsSet("APPDIR");
    // The AppImage runtime's variables describe this process, not a pane's.
    for (const char* name : {"APPIMAGE", "APPDIR", "ARGV0", "OWD"}) qunsetenv(name);
}

bool active() {
    if (g_fromAppImage) return true;
    static const bool marker =
        QFileInfo::exists(QCoreApplication::applicationDirPath() + QStringLiteral("/../share/cortland/portable"));
    return marker;
}

QString appImagePath() { return g_fromAppImage ? g_appImage : QString(); }

QString currentDirectory() { return active() ? runtimeRoot() + QStringLiteral("/current") : QString(); }

QString runtimeDirectory() {
    if (!active()) return {};
    QMutexLocker lock(&g_mutex);
    if (!g_staged) {
        g_staged = true;
        QString error;
        g_runtimeDir = stage(QCoreApplication::applicationDirPath(), runtimeRoot(), cortlandd::buildId(), &error);
        if (g_runtimeDir.isEmpty())
            std::fprintf(stderr, "cortland: couldn't set up %s: %s\n", qPrintable(runtimeRoot()), qPrintable(error));
    }
    return g_runtimeDir;
}

void pruneUnused() {
    QMutexLocker lock(&g_mutex);
    if (g_runtimeDir.isEmpty()) return;
    prune(runtimeRoot(), QFileInfo(g_runtimeDir).fileName());
}

QString stage(const QString& bundleBin, const QString& root, const QString& buildId, QString* error) {
    // A build id is <version>-<commit>-<hash>; keep it to one path segment.
    QString name = buildId;
    for (QChar& c : name)
        if (!c.isLetterOrNumber() && c != '.' && c != '-' && c != '_' && c != '+') c = '_';
    if (name.isEmpty() || name == "current" || name.startsWith('.')) name = "build-" + name;
    const QString dir = root + "/" + name;
    if (!complete(dir)) {
        if (!QDir().mkpath(root)) {
            if (error) *error = QStringLiteral("can't create %1").arg(root);
            return {};
        }
        // Stage beside it and rename into place, so a second window starting
        // at the same moment, or a hook, never sees a half-copied folder.
        const QString tmp = root + QStringLiteral("/.staging-%1").arg(::getpid());
        QDir(tmp).removeRecursively();
        QDir().mkpath(tmp);
        for (const char* f : kFiles) {
            const QString from = bundleBin + "/" + QLatin1String(f), to = tmp + "/" + QLatin1String(f);
            if (!QFile::copy(from, to) ||
                !QFile::setPermissions(to, QFile::ReadOwner | QFile::WriteOwner | QFile::ExeOwner | QFile::ReadGroup |
                                               QFile::ExeGroup | QFile::ReadOther | QFile::ExeOther)) {
                if (error) *error = QStringLiteral("can't copy %1 to %2").arg(from, tmp);
                QDir(tmp).removeRecursively();
                return {};
            }
        }
        QFile marker(tmp + "/" + kComplete);
        if (!marker.open(QIODevice::WriteOnly) || marker.write(buildId.toUtf8() + '\n') < 0) {
            if (error) *error = QStringLiteral("can't write %1").arg(marker.fileName());
            QDir(tmp).removeRecursively();
            return {};
        }
        marker.close();
        if (QFileInfo::exists(dir)) {
            // Incomplete leftover (a crash mid-copy): set it aside first.
            const QString old = root + QStringLiteral("/.broken-%1").arg(::getpid());
            ::rename(QFile::encodeName(dir).constData(), QFile::encodeName(old).constData());
            QDir(old).removeRecursively();
        }
        if (::rename(QFile::encodeName(tmp).constData(), QFile::encodeName(dir).constData()) != 0) {
            const int err = errno;
            QDir(tmp).removeRecursively();
            // Another window won the race; use its copy.
            if (!complete(dir)) {
                if (error) *error = QStringLiteral("can't move %1 into place (%2)").arg(dir).arg(err);
                return {};
            }
        }
    }
    pointCurrentAt(root, name);
    prune(root, name);
    return dir;
}

void prune(const QString& root, const QString& keep) {
    const QStringList inUse = foldersInUse();
    const QString current = QFileInfo(root + QStringLiteral("/current")).symLinkTarget();
    const QFileInfoList entries =
        QDir(root).entryInfoList(QDir::Dirs | QDir::NoDotAndDotDot | QDir::Hidden | QDir::NoSymLinks);
    for (const QFileInfo& e : entries) {
        const QString path = e.absoluteFilePath();
        if (e.fileName() == keep || path == current) continue;
        // Another window's copy in progress.
        if (e.fileName().startsWith(QLatin1String(".staging-"))) {
            bool ok = false;
            const int pid = e.fileName().mid(9).toInt(&ok);
            if (ok && ::kill(pid, 0) == 0) continue;
        }
        bool used = false;
        for (const QString& f : inUse)
            if (f == path || f.startsWith(path + "/")) used = true;
        if (!used) QDir(path).removeRecursively();
    }
}

} // namespace portableruntime
