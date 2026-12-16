// queue_audit's facts (docs/queue.md, "Landed work"; src/queueaudit.h decides
// what they come to). Read-only: origin is asked with ls-remote, GitHub with
// gh pr view, and the rest is git's history as this repository has it.
// Nothing is fetched: a commit that isn't here is reported, not obtained.

#include "daemonqueue_p.h"

#include "queueaudit.h"

#include <QDateTime>
#include <QDir>
#include <QElapsedTimer>
#include <QFileInfo>
#include <QMutexLocker>
#include <QRegularExpression>
#include <QThreadPool>
#include <QtConcurrent/QtConcurrentMap>

namespace cortlandd {
namespace daemonqueue {

namespace {

constexpr int kAskOriginMs = 20000;
// No PR is asked about after this long: the rest stay unknown, and the answer
// comes back within a client's minute. What merged PRs said is kept, so the
// next try gets further.
constexpr int kAskGitHubMs = 25000;
constexpr int kAskAtOnce = 6;

// History as it is: no replace refs standing in for other commits.
Git plainGit(const QString& root, QStringList args, int timeoutMs = 60000) {
    args.prepend(QStringLiteral("--no-replace-objects"));
    return git(root, args, timeoutMs);
}

bool isCommitId(const QString& s) {
    static const QRegularExpression re(QStringLiteral("\\A[0-9a-f]{40}(?:[0-9a-f]{24})?\\z"));
    return re.match(s).hasMatch();
}

struct Origin {
    queue::RemoteHeads heads;
    QString defaultBranch;
};
Origin askOrigin(const QString& root) {
    Origin o;
    const Git g = git(root, {QStringLiteral("ls-remote"), QStringLiteral("--symref"), QStringLiteral("origin"), QStringLiteral("HEAD"),
                             QStringLiteral("refs/heads/*")}, kAskOriginMs);
    const qint64 at = QDateTime::currentMSecsSinceEpoch();
    if (!g.ok) {
        o.heads.asked = true;
        o.heads.at = at;
        o.heads.error = g.err.trimmed().section(QLatin1Char('\n'), 0, 0);
        if (o.heads.error.isEmpty()) o.heads.error = QStringLiteral("git ls-remote failed");
        return o;
    }
    o.heads = queue::remoteHeadsFrom(g.out, at);
    static const QRegularExpression symref(QStringLiteral("^ref: refs/heads/(\\S+)\\tHEAD$"), QRegularExpression::MultilineOption);
    o.defaultBranch = symref.match(g.out).captured(1);
    return o;
}

// Which commits are in which, for the many pairs an audit asks about: one
// walk per commit looked in, rather than one per pair.
class History {
public:
    explicit History(const QString& root) : m_root(root) {}
    void know(const QStringList& commits) {
        QStringList ask;
        for (const QString& c : commits)
            if (isCommitId(c) && !m_asked.contains(c)) {
                m_asked.insert(c);
                ask << c;
            }
        if (ask.isEmpty()) return;
        const Git g = plainGit(m_root, QStringList{QStringLiteral("rev-list"), QStringLiteral("--no-walk"), QStringLiteral("--parents"),
                                                   QStringLiteral("--ignore-missing")} + ask);
        for (const QString& line : g.out.split(QLatin1Char('\n'), Qt::SkipEmptyParts)) {
            const QStringList f = line.split(QLatin1Char(' '));
            m_here.insert(f.first(), f.value(1));
        }
        m_without.clear();
    }
    bool here(const QString& c) const { return m_here.contains(c); }
    QString firstParent(const QString& c) const { return m_here.value(c); }
    std::optional<bool> contains(const QString& a, const QString& b) {
        if (!here(a) || !here(b)) return std::nullopt;
        if (a == b) return true;
        auto i = m_without.constFind(b);
        if (i == m_without.cend()) {
            const Git g = plainGit(m_root, QStringList{QStringLiteral("rev-list")} + m_here.keys() + QStringList{QLatin1Char('^') + b});
            if (!g.ok) return std::nullopt;
            QSet<QString> without;
            for (const QString& c : g.out.split(QLatin1Char('\n'), Qt::SkipEmptyParts))
                if (here(c)) without.insert(c);
            i = m_without.insert(b, without);
        }
        if (!i->contains(a)) return true;
        // A walk can miss one when commit dates are out of order: an absence
        // is only said once git has looked for that pair itself.
        const QString pair = a + b;
        if (!m_absent.contains(pair)) {
            const Git g = plainGit(m_root, {QStringLiteral("merge-base"), QStringLiteral("--is-ancestor"), a, b});
            if (g.code != 0 && g.code != 1) return std::nullopt;
            m_absent.insert(pair, g.code == 1);
        }
        return !m_absent.value(pair);
    }

private:
    QString m_root;
    QSet<QString> m_asked;
    QHash<QString, QString> m_here;             // commit → its first parent
    QHash<QString, QSet<QString>> m_without;    // b → the known commits it doesn't have
    QHash<QString, bool> m_absent;
};

struct Files {
    QList<queue::Item> items;
    QList<queue::Stack> stacks;
    QStringList errors;
    // What an audit goes by, to tell whether it changed meanwhile.
    QStringList key() const {
        QStringList k = errors;
        for (const queue::Item& it : items)
            k << QStringList{it.id, queue::stateName(it.state), it.acceptedCommit, it.stack, it.fixOf, it.prUrl}.join(QLatin1Char(' '));
        for (const queue::Stack& st : stacks) k << st.id + QLatin1Char(' ') + st.prUrl + QLatin1Char(' ') + st.items.join(QLatin1Char(' '));
        return k;
    }
};
Files readFiles(const QString& qdir) {
    Files f;
    f.items = queue::loadItems(qdir, &f.errors);
    const QDir stacks(QFileInfo(queue::stackPath(qdir, QStringLiteral("sxxxx"))).path());
    for (const QFileInfo& fi : stacks.entryInfoList({QStringLiteral("*.md")}, QDir::Files, QDir::Name)) {
        const QString id = fi.completeBaseName();
        if (!queue::isStackId(id)) continue;
        QString why;
        if (const auto st = queue::loadStack(qdir, id, &why)) f.stacks << *st;
        else f.errors << QStringLiteral("stacks/%1: %2").arg(fi.fileName(), why);
    }
    return f;
}

}  // namespace

QJsonObject landedAudit(const QString& root, const QString& id, IntegrationCache& cache) {
    const QString qdir = queue::queueDir(root);
    const Files files = readFiles(qdir);
    QString unit;
    if (!id.isEmpty()) {
        unit = queue::auditUnit(id, files.items, files.stacks);
        if (unit.isEmpty()) {
            for (const QString& e : files.errors)
                if (e.contains(id + QStringLiteral(".md"))) return qFail(QStringLiteral("Can't read %1").arg(e));
            return qFail(QStringLiteral("No stack or item %1 in %2").arg(id, root));
        }
    }

    queue::AuditFacts f;
    f.localDefault = defaultBranch(root);
    f.stacks = files.stacks;
    f.errors = files.errors;
    const Origin origin = askOrigin(root);
    f.heads = origin.heads;
    f.defaultBranch = origin.defaultBranch;
    const QString target = f.heads.heads.value(f.defaultBranch);

    History history(root);
    QStringList commits{target};
    for (const queue::Item& it : files.items) commits << it.acceptedCommit;
    for (const queue::Stack& st : files.stacks) commits << st.publishedCommit;
    for (const queue::Item& it : files.items) commits << it.publishedCommit;
    history.know(commits);
    f.targetHere = history.here(target);
    f.shallow = plainGit(root, {QStringLiteral("rev-parse"), QStringLiteral("--is-shallow-repository")}).out.trimmed() != QLatin1String("false");
    f.contains = [&history](const QString& a, const QString& b) { return history.contains(a, b); };
    f.copied = [&](const QString& commit, const QString& base) {
        QStringList args{QStringLiteral("cherry"), target, commit};
        if (isCommitId(base) && plainGit(root, {QStringLiteral("cat-file"), QStringLiteral("-e"), base}).ok) args << base;
        const Git g = plainGit(root, args);
        const QStringList lines = g.out.split(QLatin1Char('\n'), Qt::SkipEmptyParts);
        return g.ok && !lines.isEmpty() &&
               std::all_of(lines.cbegin(), lines.cend(), [](const QString& l) { return l.startsWith(QLatin1Char('-')); });
    };

    QElapsedTimer clock;
    clock.start();
    auto ask = [&](const QStringList& urls) {
        QStringList due;
        const QString prefix = root + QLatin1Char('\n');  // the cache's key
        {
            const QMutexLocker lock(&cache.mutex);
            for (const QString& url : urls)
                if (!settled(cache.prs.value(prefix + url))) due << url;
        }
        QThreadPool pool;
        pool.setMaxThreadCount(kAskAtOnce);
        QtConcurrent::blockingMap(&pool, due, [&](const QString& url) {
            if (clock.elapsed() < kAskGitHubMs) integrationLookUp(root, {false, {url}}, cache);
        });
        QStringList more;
        {
            const QMutexLocker lock(&cache.mutex);
            for (const QString& url : urls) {
                const queue::RemotePr p = cache.prs.value(prefix + url);
                f.prs.insert(url, p);
                more << p.headRefOid << p.mergeCommit;
            }
        }
        history.know(more);
        QStringList parents;
        for (const queue::RemotePr& p : std::as_const(f.prs))
            if (const QString before = history.firstParent(p.mergeCommit); !before.isEmpty()) {
                f.before.insert(p.mergeCommit, before);
                parents << before;
            }
        history.know(parents);
    };
    auto look = [&] {
        f.now = QDateTime::currentMSecsSinceEpoch();
        return queue::audit(unit, files.items, f);
    };
    if (f.heads.ok && f.targetHere) {
        const QStringList own = queue::auditPrUrls(unit, files.items, files.stacks);
        ask(own);
        if (!unit.isEmpty()) {
            // Not all of it landed by its own PR: another unit's may have
            // carried it (one PR can bring many).
            f.targetAfter = target;
            const QJsonObject counts = look().value(QStringLiteral("counts")).toObject();
            if (counts.value(QStringLiteral("landed")) != counts.value(QStringLiteral("accepted"))) {
                QStringList rest = queue::auditPrUrls({}, files.items, files.stacks);
                for (const QString& url : own) rest.removeAll(url);
                ask(rest);
            }
        }
        const Origin after = askOrigin(root);
        f.targetAfter = after.heads.ok && after.defaultBranch == f.defaultBranch ? after.heads.heads.value(after.defaultBranch) : QString();
    }
    f.queueMoved = readFiles(qdir).key() != files.key();
    QJsonObject result = look();
    result[QStringLiteral("root")] = root;
    return qOk(result);
}

}  // namespace daemonqueue
}  // namespace cortlandd
