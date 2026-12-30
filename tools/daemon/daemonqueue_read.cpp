// What a remote client reads to review an item without the desktop
// (docs/queue.md, "Reading an item remotely"): queue_item_diff and
// queue_evidence_read. Both change nothing: no checkout, worktree or fetch.
// What they read was written by an agent, so neither is trusted: git runs no
// program for it, and an evidence file is opened without following a link.

#include "daemonqueue_p.h"

#include <QHash>

#include <algorithm>

namespace cortlandd {
namespace daemonqueue {

namespace {

constexpr qsizetype kMaxPatchBytes = 512 * 1024;
// `files`: at most so many, and so much of their paths, so a reply stays well
// under what cortland-api passes on (16 MiB) even with every character escaped.
constexpr int kMaxFiles = 5000;
constexpr qsizetype kMaxPathChars = 1024 * 1024;
// What git may say to list them.
constexpr qsizetype kMaxListBytes = 32 * 1024 * 1024;

struct Changed {
    QString path;
    QString oldPath;  // renamed: from
    QString status;
    int added = 0;
    int deleted = 0;
    bool binary = false;
};

QString statusName(QChar letter) {
    switch (letter.toLatin1()) {
    case 'A': return QStringLiteral("added");
    case 'D': return QStringLiteral("deleted");
    case 'R': return QStringLiteral("renamed");
    case 'T': return QStringLiteral("type_changed");
    default: return QStringLiteral("modified");
    }
}

// `diff-tree -z --raw --numstat`: every file's ":modes ids status", path (two
// for a rename), then every file's "added, deleted, path" ("-" for binary; a
// rename's path is empty, its two follow).
QList<Changed> parseChanged(const QString& out) {
    QList<Changed> files;
    QHash<QString, qsizetype> at;
    const QStringList f = out.split(QChar(0));
    for (qsizetype i = 0; i < f.size(); ++i) {
        if (f[i].startsWith(QLatin1Char(':'))) {
            const QString status = f[i].section(QLatin1Char(' '), 4, 4);
            Changed c;
            c.status = statusName(status.isEmpty() ? QChar() : status[0]);
            if (status.startsWith(QLatin1Char('R'))) c.oldPath = f.value(++i);
            c.path = f.value(++i);
            at.insert(c.path, files.size());
            files << c;
            continue;
        }
        const QString added = f[i].section(QLatin1Char('\t'), 0, 0), deleted = f[i].section(QLatin1Char('\t'), 1, 1);
        QString path = f[i].section(QLatin1Char('\t'), 2);
        if (added.isEmpty() || deleted.isEmpty()) continue;
        if (path.isEmpty()) {
            path = f.value(i + 2);
            i += 2;
        }
        const auto known = at.constFind(path);
        if (known == at.cend()) continue;
        Changed& c = files[*known];
        c.binary = added == QLatin1String("-");
        c.added = added.toInt();
        c.deleted = deleted.toInt();
    }
    return files;
}

// Only this file, by its exact name: never a pattern, and not what's in a
// folder of that name (a file replaced by a folder, or the other way round).
QStringList pathspecs(const Changed& c) {
    QStringList names{c.path};
    if (!c.oldPath.isEmpty()) names << c.oldPath;
    QStringList out;
    for (const QString& n : std::as_const(names)) out << QStringLiteral(":(top,literal)") + n;
    for (const QString& n : std::as_const(names)) {
        const QString folder = n + QLatin1Char('/');
        // Renamed into a folder of its own name: that one is wanted.
        if (!c.path.startsWith(folder) && !c.oldPath.startsWith(folder))
            out << QStringLiteral(":(top,exclude,literal)") + folder;
    }
    return out;
}

// At most `max` bytes of it as UTF-8, whole lines.
QString wholeLines(const QByteArray& raw, qsizetype max, bool* cut) {
    // Measured as it's sent: a byte that isn't UTF-8 becomes three.
    QByteArray text = QString::fromUtf8(raw).toUtf8();
    if (text.size() > max) {
        *cut = true;
        text.truncate(text.lastIndexOf('\n', max - 1) + 1);
    }
    return QString::fromUtf8(text);
}

}  // namespace

QJsonObject itemDiff(const QString& root, const QString& id, const std::optional<QString>& path) {
    QString why;
    const auto it = queue::loadItem(queue::queueDir(root), id, &why);
    if (!it) return qFail(why.isEmpty() ? QStringLiteral("No queue item %1 in %2").arg(id, root) : why);
    if (it->branch.isEmpty()) return qFail(QStringLiteral("%1 has no branch yet, so there's no diff").arg(id));
    // Both ends resolved once: the branch or its base may move meanwhile.
    const QString commit = branchCommit(root, QStringLiteral("refs/heads/") + it->branch, Fetch::Never);
    if (commit.isEmpty()) return qFail(QStringLiteral("%1's branch %2 is gone, so there's no diff").arg(id, it->branch));
    if (it->base.isEmpty()) return qFail(QStringLiteral("%1 has no base branch recorded, so there's no diff").arg(id));
    const QString baseCommit = branchCommit(root, it->base, Fetch::Never);
    if (baseCommit.isEmpty()) return qFail(QStringLiteral("%1's base %2 is gone, so there's no diff").arg(id, it->base));
    // Where the branch left its base, as `base...branch` has it.
    const Git mb = git(root, {QStringLiteral("merge-base"), baseCommit, commit}, 60000, Fetch::Never);
    const QString from = mb.out.section(QLatin1Char('\n'), 0, 0).trimmed();
    if (!mb.ok || !isCommitId(from))
        return qFail(QStringLiteral("%1's branch %2 and its base %3 have no commit in common, so there's no diff")
                         .arg(id, it->branch, it->base));

    // diff-tree: two commits, no index or working tree, and none of the
    // person's display settings.
    auto diff = [&](const QStringList& what, const QStringList& only, qsizetype max, bool* cut) {
        return gitHead(root,
                       QStringList{QStringLiteral("diff-tree"), QStringLiteral("-r"), QStringLiteral("-M"),
                                   QStringLiteral("--no-ext-diff"), QStringLiteral("--no-textconv"), QStringLiteral("--no-color"),
                                   QStringLiteral("--ignore-submodules=none"), QStringLiteral("--submodule=short"),
                                   QStringLiteral("--src-prefix=a/"), QStringLiteral("--dst-prefix=b/")} +
                           what + QStringList{from, commit, QStringLiteral("--")} + only,
                       max, cut, 60000, Fetch::Never);
    };
    auto failed = [&](const GitHead& g) {
        const QString last = g.err.trimmed().section(QLatin1Char('\n'), -1);
        return qFail(QStringLiteral("Couldn't read %1's diff: %2").arg(id, last.isEmpty() ? QStringLiteral("git failed") : last));
    };
    bool cut = false;
    const GitHead list = diff({QStringLiteral("-z"), QStringLiteral("--raw"), QStringLiteral("--numstat")}, {}, kMaxListBytes, &cut);
    if (!list.ok) return failed(list);
    if (cut) return qFail(QStringLiteral("%1 changes too many files to list").arg(id));
    const QList<Changed> files = parseChanged(QString::fromUtf8(list.out));

    QStringList only;
    if (path) {
        const auto one = std::find_if(files.cbegin(), files.cend(), [&](const Changed& c) { return c.path == *path; });
        if (one == files.cend()) return qFail(QStringLiteral("%1 isn't a file %2 changes").arg(*path, id));
        only = pathspecs(*one);
    }
    bool truncated = false;
    const GitHead p = diff({QStringLiteral("-p")}, only, kMaxPatchBytes + 1, &truncated);
    if (!p.ok) return failed(p);
    const QString patch = wholeLines(p.out, kMaxPatchBytes, &truncated);

    QJsonArray listed;
    qsizetype chars = 0;
    for (const Changed& c : files) {
        chars += c.path.size() + c.oldPath.size();
        if (listed.size() >= kMaxFiles || chars > kMaxPathChars) break;
        QJsonObject o{{QStringLiteral("path"), c.path},   {QStringLiteral("status"), c.status},
                      {QStringLiteral("added"), c.added}, {QStringLiteral("deleted"), c.deleted},
                      {QStringLiteral("binary"), c.binary}};
        if (!c.oldPath.isEmpty()) o[QStringLiteral("old_path")] = c.oldPath;
        listed << o;
    }
    QJsonObject res{{QStringLiteral("commit"), commit}, {QStringLiteral("base"), it->base},
                    {QStringLiteral("files"), listed},  {QStringLiteral("patch"), patch},
                    {QStringLiteral("truncated"), truncated}};
    if (listed.size() < files.size()) res[QStringLiteral("files_total")] = int(files.size());
    return qOk(res);
}

QJsonObject evidenceRead(const QString& root, const QString& id, const QString& name) {
    const QString qdir = queue::queueDir(root);
    QString why;
    if (!queue::loadItem(qdir, id, &why)) return qFail(why.isEmpty() ? QStringLiteral("No queue item %1 in %2").arg(id, root) : why);
    // Only what's listed, by the name it's listed under: never a path.
    const QJsonArray all = queue::evidence(qdir, id);
    const bool listed = std::any_of(all.cbegin(), all.cend(), [&](const QJsonValue& v) {
        return v.toObject().value(QStringLiteral("name")).toString() == name;
    });
    if (name.isEmpty() || !listed) return qFail(QStringLiteral("%1 has no evidence file named \"%2\"").arg(id, name));
    const QString kind = queue::evidenceKind(name), mime = queue::evidenceMime(name);
    if (mime.isEmpty())
        return qFail(QStringLiteral("Only pictures and text can be read here: %1 is of kind \"%2\"").arg(name, kind));
    const auto data = queue::readEvidence(qdir, id, name, &why);
    if (!data) return qFail(QStringLiteral("Couldn't read %1: %2").arg(name, why));
    return qOk({{QStringLiteral("name"), name},
                {QStringLiteral("kind"), kind},
                {QStringLiteral("size"), double(data->size())},
                {QStringLiteral("mime"), mime},
                {QStringLiteral("data"), QString::fromLatin1(data->toBase64())}});
}

}  // namespace daemonqueue
}  // namespace cortlandd
