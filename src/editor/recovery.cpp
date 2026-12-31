#include "recovery.h"

#include "../pathutil.h"
#include "../privatefiles.h"

#include <QCryptographicHash>
#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QJsonDocument>
#include <QJsonObject>
#include <QSet>
#include <QThreadPool>
#include <QTimeZone>

#include <algorithm>
#include <unistd.h>

namespace editorrecovery {
namespace {

// Far above what an editor's largest file (kMaxFileSize) makes.
constexpr qint64 kMaxSnapshot = 256 * 1024 * 1024;

QThreadPool& writer() {
    static QThreadPool pool;
    pool.setMaxThreadCount(1);  // in order
    return pool;
}

// The names this process's open editors write.
QSet<QString>& claimed() {
    static QSet<QString> names;
    return names;
}

QByteArray readAll(const QString& path) {
    QFile f(path);
    return f.open(QIODevice::ReadOnly) ? f.readAll() : QByteArray();
}

QString shortHash(const QByteArray& of) {
    return QString::fromLatin1(QCryptographicHash::hash(of, QCryptographicHash::Sha256).toHex().left(12));
}

// "<pid>.<hash of the boot and when it started>", so a reused pid isn't taken
// for the process that had it before; empty when there's no such process.
QString processToken(qint64 pid) {
    const QByteArray stat = readAll(QStringLiteral("/proc/%1/stat").arg(pid));
    // The name, in parentheses, can hold anything; the start time is the 20th
    // field after it.
    const QList<QByteArray> fields = stat.mid(stat.lastIndexOf(')') + 2).split(' ');
    if (fields.size() < 20) return {};
    static const QByteArray boot = readAll(QStringLiteral("/proc/sys/kernel/random/boot_id"));
    return QStringLiteral("%1.%2").arg(pid).arg(shortHash(boot + fields[19]));
}

QString ownToken() {
    static const QString token = [] {
        const QString t = processToken(::getpid());
        return t.isEmpty() ? QStringLiteral("%1.0").arg(::getpid()) : t;
    }();
    return token;
}

QString keyOf(const QString& path) {
    return QString::fromLatin1(QCryptographicHash::hash(path.toUtf8(), QCryptographicHash::Sha256).toHex());
}

// Whether an open editor writes `file`: <key>-<process token>-<n>.json.
bool isLive(const QString& file) {
    const QString token = QFileInfo(file).completeBaseName().section(QLatin1Char('-'), 1, 1);
    if (token == ownToken()) return claimed().contains(file);
    const qint64 pid = token.section(QLatin1Char('.'), 0, 0).toLongLong();
    return pid > 0 && processToken(pid) == token;
}

bool save(const Snapshot& s) {
    const QJsonObject o{
        {QStringLiteral("version"), 1},
        {QStringLiteral("path"), s.path},
        // As text: a JSON number is a double.
        {QStringLiteral("baseMtimeMs"), QString::number(s.base.valid() ? s.base.modified.toMSecsSinceEpoch() : -1)},
        {QStringLiteral("baseSize"), QString::number(s.base.size)},
        {QStringLiteral("savedAtMs"), QString::number(s.savedAt.toMSecsSinceEpoch())},
        {QStringLiteral("text"), s.text},
    };
    const bool ok = privatefiles::makePrivateFolder(QFileInfo(s.file).path()) &&
                    privatefiles::save(s.file, QJsonDocument(o).toJson(QJsonDocument::Compact));
    if (!ok) qWarning("Couldn't save unsaved edits for recovery in %s", qPrintable(QFileInfo(s.file).path()));
    return ok;
}

}  // namespace

QString folder() {
    const QString state = qEnvironmentVariable("XDG_STATE_HOME");
    // A relative XDG_STATE_HOME is invalid by the spec: use the default.
    const QString base = QDir::isAbsolutePath(state) ? state + QStringLiteral("/cortland") : pathutil::stateDir();
    return QDir::cleanPath(base + QStringLiteral("/recovery"));
}

QString claim(const QString& path) {
    static int count = 0;
    const QString file = QStringLiteral("%1/%2-%3-%4.json").arg(folder(), keyOf(path), ownToken()).arg(++count);
    claimed().insert(file);
    return file;
}

void release(const QString& file) { claimed().remove(file); }

void write(const Snapshot& snapshot) {
    writer().start([snapshot] { save(snapshot); });
}

bool writeNow(const Snapshot& snapshot) {
    flush();
    return save(snapshot);
}

void remove(const QString& file) {
    flush();
    QFile::remove(file);
}

void flush() { writer().waitForDone(); }

QList<Snapshot> orphans(const QString& path) {
    flush();
    QList<Snapshot> out;
    const QString in = folder();
    const privatefiles::Fd at = privatefiles::openFolder(in);
    if (!at.ok()) return out;
    for (const QString& name : QDir(in).entryList({keyOf(path) + QStringLiteral("-*.json")}, QDir::Files)) {
        const QString file = in + QLatin1Char('/') + name;
        if (isLive(file)) continue;
        const privatefiles::Fd held = privatefiles::holdRegular(at.get(), QFile::encodeName(name));
        if (!held.ok()) continue;
        const QJsonObject o = QJsonDocument::fromJson(privatefiles::read(held, kMaxSnapshot)).object();
        if (o.value(QLatin1String("path")).toString() != path || !o.value(QLatin1String("text")).isString()) continue;
        const auto number = [&](const char* key) { return o.value(QLatin1String(key)).toString().toLongLong(); };
        Snapshot s;
        s.file = file;
        s.path = path;
        if (number("baseMtimeMs") >= 0)
            s.base = {QDateTime::fromMSecsSinceEpoch(number("baseMtimeMs"), QTimeZone::UTC), number("baseSize")};
        s.savedAt = QDateTime::fromMSecsSinceEpoch(number("savedAtMs"));
        s.text = o.value(QLatin1String("text")).toString();
        out << s;
    }
    std::sort(out.begin(), out.end(), [](const Snapshot& a, const Snapshot& b) { return a.savedAt > b.savedAt; });
    return out;
}

}  // namespace editorrecovery
