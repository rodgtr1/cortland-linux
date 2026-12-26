#include "privatefiles.h"

#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QSaveFile>
#include <QUuid>

#include <cerrno>
#include <cstdio>
#include <fcntl.h>
#include <sys/file.h>
#include <unistd.h>

namespace privatefiles {
namespace {

constexpr int kFolderFlags = O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC;

QByteArray procPath(const Fd& fd) { return "/proc/self/fd/" + QByteArray::number(fd.get()); }

// A held file, open for reading: the same one, whatever its name leads to now.
Fd reopen(const Fd& held) { return Fd(::open(procPath(held).constData(), O_RDONLY | O_CLOEXEC)); }

bool writeAll(int fd, const char* data, qint64 size) {
    while (size > 0) {
        const ssize_t n = ::write(fd, data, size_t(size));
        if (n < 0 && errno == EINTR) continue;
        if (n <= 0) return false;
        data += n;
        size -= n;
    }
    return true;
}

}  // namespace

Fd::~Fd() {
    if (m_fd >= 0) ::close(m_fd);
}

Fd openFolder(const QString& path) { return Fd(::open(QFile::encodeName(path).constData(), kFolderFlags)); }

Fd openFolderAt(int at, const QByteArray& name, bool create) {
    if (create && ::mkdirat(at, name.constData(), 0700) != 0 && errno != EEXIST) return {};
    return Fd(::openat(at, name.constData(), kFolderFlags));
}

bool makePrivateFolder(const QString& path) {
    if (!QDir().mkpath(path) || QFileInfo(path).isSymLink()) return false;
    return QFile::setPermissions(path, QFileDevice::ReadOwner | QFileDevice::WriteOwner | QFileDevice::ExeOwner);
}

bool save(const QString& path, const QByteArray& data) {
    QSaveFile out(path);
    if (!out.open(QIODevice::WriteOnly)) return false;
    out.setPermissions(QFileDevice::ReadOwner | QFileDevice::WriteOwner);
    out.write(data);
    return out.commit();
}

bool saveInto(int folder, const QByteArray& name, const QByteArray& data, const QString& staging) {
    const QByteArray temp = QFile::encodeName(staging + QStringLiteral("/.new-") + QUuid::createUuid().toString(QUuid::Id128));
    {
        const Fd out(::open(temp.constData(), O_WRONLY | O_CREAT | O_EXCL | O_NOFOLLOW | O_CLOEXEC, 0600));
        if (!out.ok()) return false;
        if (!writeAll(out.get(), data.constData(), data.size()) || ::fsync(out.get()) != 0) {
            ::unlink(temp.constData());
            return false;
        }
    }
    if (::renameat(AT_FDCWD, temp.constData(), folder, name.constData()) == 0) return true;
    ::unlink(temp.constData());
    return false;
}

Fd holdRegular(int at, const QByteArray& name, struct stat* info) {
    Fd fd(::openat(at, name.constData(), O_PATH | O_NOFOLLOW | O_CLOEXEC));
    struct stat st {};
    if (!fd.ok() || ::fstat(fd.get(), &st) != 0 || !S_ISREG(st.st_mode)) return {};
    if (info) *info = st;
    return fd;
}

QByteArray read(const Fd& held, qint64 limit) {
    const Fd in = reopen(held);
    QFile f;
    if (!in.ok() || !f.open(in.get(), QIODevice::ReadOnly)) return {};
    const QByteArray data = f.read(limit + 1);
    return data.size() > limit ? QByteArray() : data;
}

QByteArray firstLine(const Fd& held, qint64 limit) {
    const Fd in = reopen(held);
    QFile f;
    if (!in.ok() || !f.open(in.get(), QIODevice::ReadOnly)) return {};
    const QByteArray line = f.readLine(limit);
    return line.endsWith('\n') ? line.chopped(1) : QByteArray();
}

bool linkHeld(const Fd& held, int folder, const QByteArray& name) {
    return ::linkat(AT_FDCWD, procPath(held).constData(), folder, name.constData(), AT_SYMLINK_FOLLOW) == 0;
}

bool copyHeld(const Fd& held, int folder, const QByteArray& name) {
    const Fd in = reopen(held);
    if (!in.ok()) return false;
    const QByteArray temp = "." + name + ".cortland-" + QUuid::createUuid().toByteArray(QUuid::Id128).left(8);
    bool complete = false;
    {
        const Fd out(::openat(folder, temp.constData(), O_WRONLY | O_CREAT | O_EXCL | O_NOFOLLOW | O_CLOEXEC, 0600));
        if (!out.ok()) return false;
        char buffer[65536];
        ssize_t n;
        while ((n = ::read(in.get(), buffer, sizeof buffer)) > 0)
            if (!writeAll(out.get(), buffer, n)) break;
        complete = n == 0;
    }
    const bool placed =
        complete && ::renameat2(folder, temp.constData(), folder, name.constData(), RENAME_NOREPLACE) == 0;
    if (!placed) ::unlinkat(folder, temp.constData(), 0);
    return placed;
}

Lock::Lock(const QString& path, bool wait) {
    Fd fd(::open(QFile::encodeName(path).constData(), O_RDWR | O_CREAT | O_NOFOLLOW | O_CLOEXEC, 0600));
    if (!fd.ok()) return;
    int result;
    do result = ::flock(fd.get(), LOCK_EX | (wait ? 0 : LOCK_NB));
    while (result != 0 && errno == EINTR);
    if (result == 0) m_fd = std::move(fd);
}

}  // namespace privatefiles
