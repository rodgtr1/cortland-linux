#pragma once

#include <QByteArray>
#include <QString>

#include <sys/stat.h>
#include <utility>

// Files in folders that a sandboxed program can write to while Cortland works
// on them from outside (codexsandbox.h). Everything goes by descriptor and
// never through a link, and what was checked is what's then used: a program
// that swaps a file for a link in between changes nothing.
namespace privatefiles {

class Fd {
public:
    Fd() = default;
    explicit Fd(int fd) : m_fd(fd) {}
    Fd(Fd&& other) noexcept : m_fd(std::exchange(other.m_fd, -1)) {}
    Fd& operator=(Fd&& other) noexcept {
        std::swap(m_fd, other.m_fd);
        return *this;
    }
    ~Fd();
    int get() const { return m_fd; }
    bool ok() const { return m_fd >= 0; }

private:
    int m_fd = -1;
};

// A folder; not ok when it's a link or anything else.
Fd openFolder(const QString& path);
Fd openFolderAt(int at, const QByteArray& name, bool create = false);

// Makes `path` (and what's above it) a folder only this user can open.
bool makePrivateFolder(const QString& path);
// Replaces `path` whole, readable by this user only.
bool save(const QString& path, const QByteArray& data);
// The same for file `name` in a folder a sandbox can write to: written in
// `staging`, a folder on the same file system that it can't, and renamed in.
bool saveInto(int folder, const QByteArray& name, const QByteArray& data, const QString& staging);

// Holds file `name` in folder `at`; not ok unless it's a regular file.
Fd holdRegular(int at, const QByteArray& name, struct stat* info = nullptr);
// What a held file has, up to `limit` bytes; null when it can't be read.
QByteArray read(const Fd& held, qint64 limit);
// Its first line, without the newline; null while that isn't complete.
QByteArray firstLine(const Fd& held, qint64 limit);
// Gives the held file another name. Never replaces anything: false, with errno.
bool linkHeld(const Fd& held, int folder, const QByteArray& name);
// For when that's on another file system: a copy, under the name only once
// complete. Never replaces anything.
bool copyHeld(const Fd& held, int folder, const QByteArray& name);

// Holds a lock file while it lives; waits for it, unless `wait` is false.
class Lock {
public:
    explicit Lock(const QString& path, bool wait = true);
    bool ok() const { return m_fd.ok(); }

private:
    Fd m_fd;
};

}  // namespace privatefiles
