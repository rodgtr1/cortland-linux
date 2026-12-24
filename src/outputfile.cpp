#include "outputfile.h"

#include <fcntl.h>
#include <unistd.h>

OutputFile::OutputFile(const QString& path, qint64 limit) : m_path(path), m_limit(limit), m_over(path.isEmpty()) {
    if (!path.isEmpty()) QFile::remove(partial(path));
}

QString OutputFile::partial(const QString& path) { return path + QStringLiteral(".new"); }

QByteArray OutputFile::limitMark(qint64 limit) {
    return QStringLiteral("\n[… Cortland stopped saving here: this file is limited to %1 MB …]\n")
        .arg(double(limit) / (1024 * 1024))
        .toUtf8();
}

void OutputFile::write(QByteArray more) {
    if (m_over || more.isEmpty()) return;
    if (!m_file.isOpen()) {
        const int fd = ::open(QFile::encodeName(partial(m_path)).constData(),
                              O_CREAT | O_EXCL | O_WRONLY | O_CLOEXEC | O_NOFOLLOW, 0600);
        if (fd < 0 || !m_file.open(fd, QIODevice::WriteOnly | QIODevice::Unbuffered, QFileDevice::AutoCloseHandle)) {
            if (fd >= 0) ::close(fd);
            m_over = true;
            return;
        }
    }
    if (m_size + more.size() > m_limit) {
        more.truncate(m_limit - m_size);
        more += limitMark(m_limit);
        m_over = true;
    }
    if (m_file.write(more) != more.size()) {
        m_over = true;
        QFile::remove(partial(m_path));
    }
    m_size += more.size();
    if (m_over) m_file.close();
}
