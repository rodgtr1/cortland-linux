#pragma once

#include <QByteArray>
#include <QFile>
#include <QString>

// A command's whole output, written to a file as it comes (prooffiles.h says
// which file). Readable by this user only, never written through a link, and
// only in a folder that's already there. It's written beside `path`, so what a
// run before left at `path` stays until this one is done (takeOutput).
class OutputFile {
public:
    // Far more than anyone reads, and little enough that a command printing
    // without end doesn't fill the disk.
    static constexpr qint64 kLimit = 64 * 1024 * 1024;

    // Nothing is made until there's something to write; an empty `path` keeps nothing.
    explicit OutputFile(const QString& path, qint64 limit = kLimit);
    Q_DISABLE_COPY_MOVE(OutputFile)

    // Past the limit the rest is left out, and the file's last line says so.
    // If the disk refuses it the file goes: half of it would look whole.
    void write(QByteArray more);

    // The last line of a file that hit `limit`.
    static QByteArray limitMark(qint64 limit);
    // Where `path`'s output is while its command runs.
    static QString partial(const QString& path);

private:
    QString m_path;
    qint64 m_limit;
    qint64 m_size = 0;
    QFile m_file;
    bool m_over = false;  // nothing more is written
};
