#include "prooffiles.h"

#include "droppaths.h"
#include "outputfile.h"
#include "proofdir.h"
#include "shellintegration.h"

#include <QCoreApplication>
#include <QCryptographicHash>
#include <QDateTime>
#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QJsonDocument>
#include <QRegularExpression>

#include <algorithm>
#include <cstdio>

#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>

namespace prooffiles {

namespace {

QString tr(const char* text) { return QCoreApplication::translate("ProofCard", text); }

QString usualBase() {
    // On a managed remote host Cortland writes only in its own folder (docs/cortlandd.md).
    if (shellintegration::remoteManagedMode()) return shellintegration::baseDirectory() + QStringLiteral("/proofs");
    const QString state = qEnvironmentVariable("XDG_STATE_HOME");
    // A relative XDG_STATE_HOME is invalid by the spec: use the default.
    return (QDir::isAbsolutePath(state) ? QDir::cleanPath(state) : QDir::homePath() + QStringLiteral("/.local/state")) +
           QStringLiteral("/cortland/proofs");
}

bool savePrivately(const QString& path, const QByteArray& data) {
    const int fd =
        ::open(QFile::encodeName(path).constData(), O_CREAT | O_EXCL | O_WRONLY | O_CLOEXEC | O_NOFOLLOW, 0600);
    if (fd < 0) return false;
    QFile f;
    if (!f.open(fd, QIODevice::WriteOnly | QIODevice::Unbuffered, QFileDevice::AutoCloseHandle)) {
        ::close(fd);
        return false;
    }
    if (f.write(data) == data.size()) return true;
    f.close();
    QFile::remove(path);
    return false;
}

// The output of the run just done takes the place of the last one's.
void settle(const QString& path, bool ran) {
    const QString fresh = OutputFile::partial(path);
    if (ran && isThere(fresh)) {
        ::rename(QFile::encodeName(fresh).constData(), QFile::encodeName(path).constData());
        return;
    }
    QFile::remove(fresh);
    QFile::remove(path);
}

}  // namespace

QString baseDirectory() {
    const QString usual = usualBase();
    // $XDG_STATE_HOME in a checkout, or a home folder kept in git (proofdir::baseDirectory).
    return proofdir::inRepository(usual) ? QStringLiteral("/tmp/cortland-proofs-%1").arg(::getuid()) : usual;
}

QString directory(const QString& paneId, qint64 atMs, const QString& base) {
    if (paneId.isEmpty() || atMs <= 0) return {};
    // Ids are UUIDs; another name could lead out of the base, so it's hashed.
    static const QRegularExpression plain(QStringLiteral("\\A[A-Za-z0-9_-]{1,64}\\z"));
    const QString name = plain.match(paneId).hasMatch()
                             ? paneId
                             : QString::fromLatin1(QCryptographicHash::hash(paneId.toUtf8(), QCryptographicHash::Sha256).toHex());
    return base + QLatin1Char('/') + name + QLatin1Char('-') + QString::number(atMs);
}

QString ensure(const QString& paneId, qint64 atMs, const QString& base) {
    const QString dir = directory(paneId, atMs, base);
    if (dir.isEmpty() || proofdir::inRepository(base)) return {};
    return droppaths::ensurePrivateDirectory(base) && droppaths::ensurePrivateDirectory(dir) ? dir : QString();
}

QString sentPath(const QString& dir) { return dir + QStringLiteral("/proof.json"); }
QString partPath(const QString& dir, int part) { return dir + QStringLiteral("/part-%1.txt").arg(part + 1); }
QString sitePath(const QString& dir) { return dir + QStringLiteral("/site.txt"); }

bool saveSent(const QString& dir, const QString& text, const QJsonObject& arrived) {
    if (dir.isEmpty()) return false;
    QByteArray data = text.toUtf8();
    // The text must be this proof, or the card would show the person another.
    proof::Proof written, given;
    bool same = !data.isEmpty() && data.size() <= kMaxSent && proof::parse(data, &written, nullptr) &&
                proof::fromJson(arrived, &given, nullptr);
    if (same) {
        written.at = given.at = {};
        same = written == given;
    }
    if (!same) data = QJsonDocument(arrived).toJson();
    return savePrivately(sentPath(dir), data);
}

QStringList commandFiles(const QString& dir, const proof::Proof& p) {
    QStringList out;
    for (int i = 0; i < p.parts.size(); ++i)
        if (proof::runs(p.parts[i]) && p.parts[i].ran.state == QLatin1String("running"))
            out << (dir.isEmpty() ? QString() : partPath(dir, i));
    return out;
}

void takeOutput(const QString& dir, const proof::Proof& p, bool commands, bool shots) {
    if (dir.isEmpty() || !QFileInfo(dir).isDir()) return;
    for (int i = 0; commands && i < p.parts.size(); ++i) {
        const proof::Ran& ran = p.parts[i].ran;
        // One that was stopped or never ran has no output on the card either.
        if (proof::runs(p.parts[i]))
            settle(partPath(dir, i), !ran.output.isEmpty() || ran.state == QLatin1String("passed") ||
                                         ran.state == QLatin1String("failed") || ran.state == QLatin1String("timedOut"));
    }
    // A site that didn't start is when its log is wanted most.
    if (shots && std::any_of(p.parts.cbegin(), p.parts.cend(), proof::shoots)) settle(sitePath(dir), true);
}

void discardOutput(const QString& dir) {
    if (dir.isEmpty()) return;
    const QDir d(dir);
    for (const QString& name : d.entryList({OutputFile::partial(QStringLiteral("*"))}, QDir::Files | QDir::System))
        QFile::remove(d.filePath(name));
}

bool isThere(const QString& path) {
    const QFileInfo f(path);
    return !path.isEmpty() && !f.isSymLink() && f.isFile() && f.ownerId() == ::getuid();
}

QVariantList list(const QString& paneId, const proof::Proof& p, const QString& base) {
    const QString dir = directory(paneId, p.at.isValid() ? p.at.toMSecsSinceEpoch() : 0, base);
    if (dir.isEmpty() || p.summary.isEmpty()) return {};
    QVariantList out;
    auto add = [&](const QString& label, const QString& path) {
        out << QVariantMap{{QStringLiteral("label"), label},
                           {QStringLiteral("path"), path},
                           {QStringLiteral("exists"), isThere(path)}};
    };
    add(tr("The proof as sent"), sentPath(dir));
    for (int i = 0; i < p.parts.size(); ++i) {
        const proof::Part& part = p.parts[i];
        if (proof::pending(part)) continue;
        const QString asked = part.asked.simplified();
        if (proof::runs(part)) {
            const QString path = partPath(dir, i);
            if (!part.ran.output.isEmpty() || isThere(path)) add(tr("Part %1 output: %2").arg(i + 1).arg(asked), path);
        } else if (proof::shoots(part) && isThere(sitePath(dir)) && part.ran.state != QLatin1String("skipped")) {
            add(tr("Part %1 site log: %2").arg(i + 1).arg(asked), sitePath(dir));
        }
    }
    return out;
}

void Keeper::track(const QString& dir) {
    if (!dir.isEmpty()) m_mine.insert(dir);
}

void Keeper::tidy(const QSet<QString>& live, const QString& base, qint64 unusedSeconds, qint64 maxAgeSeconds) {
    for (const QString& dir : live)
        ::utimensat(AT_FDCWD, QFile::encodeName(dir).constData(), nullptr, AT_SYMLINK_NOFOLLOW);
    const QDateTime cutoff = QDateTime::currentDateTimeUtc().addSecs(-unusedSeconds);
    m_mine.removeIf([&](const QString& dir) {
        if (live.contains(dir)) return false;
        const QFileInfo f(dir);
        if (f.isSymLink() || !f.isDir()) return true;
        return f.lastModified().toUTC() <= cutoff && QDir(dir).removeRecursively();
    });
    proofdir::pruneOld(base, maxAgeSeconds);
}

}  // namespace prooffiles
