// Update branch (docs/queue.md, "Update branch"): GitHub merges the PR's base
// into its branch, as the button on github.com does. And telling that merge
// from someone else's commits, which Update PR and fixes go by. Only a click
// updates anything.

#include "daemonserver.h"
#include "daemonqueue_p.h"

#include "ipcserver.h"
#include "queue.h"
#include "queuererun.h"

#include <QDateTime>
#include <QJsonObject>
#include <QMutexLocker>
#include <QPointer>
#include <QRegularExpression>

#include <optional>

namespace cortlandd {

using namespace daemonqueue;

namespace {

// Known answers kept per daemon, with the ancestry ones, before they're forgotten.
constexpr int kMaxAncestry = 4096;

// Whether commit `a` is in commit `b`; nullopt when one of them isn't here.
std::optional<bool> isIn(const QString& root, const QString& a, const QString& b) {
    const Git g = git(root, {QStringLiteral("merge-base"), QStringLiteral("--is-ancestor"), a, b});
    if (g.code != 0 && g.code != 1) return std::nullopt;
    return g.code == 0;
}

// onlyBaseMerges, with origin's base at `tips`; nullopt when git can't tell.
// `allTips`: none of what origin is known to have there is missing here.
std::optional<bool> lookForBaseMerges(const QString& root, const QString& from, const QString& to, const QStringList& tips, bool allTips,
                                      IntegrationCache& cache) {
    // "<tree> <parents>" of each commit, from `to` down its first parents.
    const Git log = git(root, {QStringLiteral("rev-list"), QStringLiteral("--first-parent"), QStringLiteral("--format=%T %P"),
                               from + QStringLiteral("..") + to});
    if (!log.ok) return std::nullopt;
    QList<QStringList> merges;
    for (const QString& line : log.out.split(QLatin1Char('\n'), Qt::SkipEmptyParts))
        if (!line.startsWith(QLatin1String("commit "))) merges << line.split(QLatin1Char(' '), Qt::SkipEmptyParts);
    if (merges.isEmpty() || merges.last().value(1) != from) return false;
    for (const QStringList& m : std::as_const(merges))
        if (m.size() != 3) return false;
    for (const QStringList& m : std::as_const(merges)) {
        const QString tree = m[0], branch = m[1], merged = m[2];
        bool inBase = false, sure = allTips;
        for (const QString& tip : tips) {
            const std::optional<bool> in = isIn(root, merged, tip);
            sure = sure && in.has_value();
            inBase = inBase || in.value_or(false);
        }
        if (!inBase) return sure ? std::optional<bool>(false) : std::nullopt;
        const queue::MergeTrial t = tryMerge(root, merged, branch, cache);
        if (!t.ok) return std::nullopt;
        if (!t.clean || t.tree != tree) return false;
    }
    return true;
}

}  // namespace

namespace daemonqueue {

bool onlyBaseMerges(const QString& root, const QString& from, const QString& to, const QString& base, IntegrationCache& cache) {
    if (!isCommitId(from) || !isCommitId(to) || base.isEmpty() || from == to) return false;
    QString asked;
    {
        const QMutexLocker lock(&cache.mutex);
        asked = cache.heads.value(root).heads.value(base);
    }
    QStringList tips;
    bool allTips = true;
    for (const QString& tip : {asked, branchCommit(root, QStringLiteral("refs/remotes/origin/") + base)}) {
        if (tip.isEmpty() || tips.contains(tip)) continue;
        if (branchCommit(root, tip).isEmpty()) allTips = false;
        else tips << tip;
    }
    const QString key = (QStringList{root, QStringLiteral("updated"), from, to} + tips).join(QLatin1Char('\n'));
    {
        const QMutexLocker lock(&cache.mutex);
        if (const auto i = cache.ancestry.constFind(key); i != cache.ancestry.cend()) return *i;
    }
    const std::optional<bool> answer = lookForBaseMerges(root, from, to, tips, allTips, cache);
    if (!answer) return false;
    const QMutexLocker lock(&cache.mutex);
    if (cache.ancestry.size() > kMaxAncestry) cache.ancestry.clear();
    cache.ancestry.insert(key, *answer);
    return *answer;
}

bool isCurrent(const QString& root, const queue::RemotePr& pr, const QString& accepted, IntegrationCache& cache) {
    {
        // GitHub may still answer for the commit before the one origin has.
        const QMutexLocker lock(&cache.mutex);
        const queue::RemoteHeads heads = cache.heads.value(root);
        if (heads.ok && heads.heads.value(pr.headRefName, pr.headRefOid) != pr.headRefOid) return false;
    }
    return pr.headRefOid == accepted || onlyBaseMerges(root, accepted, pr.headRefOid, pr.baseRefName, cache);
}

bool atUpdate(const QString& root, const QString& tip, const QString& accepted, const QString& updated) {
    if (tip.isEmpty() || accepted.isEmpty() || updated.isEmpty() || tip == accepted || updated == accepted) return false;
    return tip == updated || (isIn(root, accepted, tip).value_or(false) && isIn(root, tip, updated).value_or(false));
}

bool fetchPrBranches(const QString& root, const queue::RemotePr& pr, const queue::RemoteHeads& heads) {
    if (!pr.ok || pr.state == QLatin1String("CLOSED") || pr.crossRepository) return false;
    bool fetched = false;
    auto need = [&](const QString& branch, const QStringList& commits) {
        if (branch.isEmpty()) return;
        for (const QString& c : commits) {
            if (c.isEmpty() || !branchCommit(root, c).isEmpty()) continue;
            bool moved = false;
            fetchTarget(root, branch, c, &moved);
            fetched = fetched || moved;
            return;
        }
    };
    need(pr.headRefName, {pr.headRefOid, heads.heads.value(pr.headRefName)});
    need(pr.baseRefName, {heads.heads.value(pr.baseRefName)});
    return fetched;
}

}  // namespace daemonqueue

namespace {

struct UpdateDone {
    QString error, prUrl;
    bool asked = false;
};

UpdateDone updateBranch(const QString& root, const FixableUnit& unit, IntegrationCache& cache) {
    UpdateDone f;
    f.prUrl = unit.prUrl;
    auto no = [&f](const QString& why) {
        f.error = QStringLiteral("Nothing was updated: ") + why;
        return f;
    };
    // As origin and GitHub have it now.
    const QString key = prKey(root, unit.prUrl), commit = unit.rd.commit;
    integrationLookUp(root, {true, {unit.prUrl}}, cache);
    const queue::RemotePr pr = knownPr(key, cache);
    const QString name = QStringLiteral("PR #%1").arg(queue::prNumber(unit.prUrl));
    if (!pr.ok) return no(QStringLiteral("couldn't ask GitHub about %1: %2").arg(name, pr.error));
    if (!pr.open()) return no(QStringLiteral("%1 is %2, not open").arg(name, pr.state.toLower()));
    if (pr.updating) return no(QStringLiteral("GitHub is updating %1's branch already").arg(name));
    if (!isCurrent(root, pr, commit, cache)) return no(QStringLiteral("%1 isn't at the accepted %2").arg(name, shortSha(commit)));
    if (pr.mergeState != QLatin1String("BEHIND"))
        return no(QStringLiteral("GitHub doesn't say %1 is behind %2 any more").arg(name, pr.baseRefName));
    static const QRegularExpression url(
        QStringLiteral("\\Ahttps://([A-Za-z0-9.-]+)/([A-Za-z0-9._-]+/[A-Za-z0-9._-]+)/pull/(\\d+)/?\\z"));
    const QRegularExpressionMatch m = url.match(pr.url);
    if (!m.hasMatch()) return no(QStringLiteral("can't tell %1's repository from %2").arg(name, pr.url));
    const Git g = gh(root, {QStringLiteral("api"), QStringLiteral("--hostname"), m.captured(1),
                            QStringLiteral("repos/%1/pulls/%2/update-branch").arg(m.captured(2), m.captured(3)),
                            QStringLiteral("-X"), QStringLiteral("PUT")});
    const QString why = g.ok ? QString() : queue::updateRefusal(g.err.trimmed().isEmpty() ? g.out : g.err);
    f.asked = g.ok;
    if (!g.ok) f.error = QStringLiteral("Update branch failed: %1").arg(why);
    const qint64 at = QDateTime::currentMSecsSinceEpoch();
    const QMutexLocker lock(&cache.mutex);
    cache.branchUpdates.insert(key, {at, pr.headRefOid, why});
    // Asked about again soon, whatever a lookup under way said of when.
    if (const auto p = cache.prs.find(key); g.ok && p != cache.prs.end())
        p->dueAt = qMin(p->dueAt, at + qint64(double(queue::prRefreshMs(*p, true, 0)) * cache.prPace));
    return f;
}

}  // namespace

void DaemonServer::queueUpdateBranch(IpcConnection* conn, const QString& root, const QString& sid) {
    if (!queue::isStackId(sid) && !queue::isItemId(sid))
        return conn->reply(qFail(QStringLiteral("queue_update_branch needs a stack id (s…) or an item id (q…)")));
    if (m_queues[root].branchUpdating.contains(sid))
        return conn->reply(qFail(QStringLiteral("Nothing was updated: %1's branch is being updated already").arg(sid)));
    m_queues[root].branchUpdating.insert(sid);
    QPointer<IpcConnection> c(conn);
    auto finish = [this, c, root, sid](const QJsonObject& o) {
        m_queues[root].branchUpdating.remove(sid);
        if (c && !c->closed()) c->reply(o);
    };
    inBackground(this, [root] { return defaultBranch(root); }, [this, root, sid, finish](const QString& def) {
        const FixableUnit unit = fixableUnit(root, sid, def);
        auto no = [&finish](QString why) {
            finish(qFail(QStringLiteral("Nothing was updated: ") + why.remove(QStringLiteral("Nothing was done: "))));
        };
        if (!unit.error.isEmpty()) return no(unit.error);
        if (unit.prUrl.isEmpty()) return no(QStringLiteral("%1 has no pull request").arg(sid));
        // What the card doesn't offer it during, for a window that's behind.
        if (m_queues[root].publishes.value(sid).working)
            return no(QStringLiteral("%1's pull request is being opened or updated now").arg(sid));
        const auto item = queue::loadItem(queue::queueDir(root), unit.rd.commitOf);
        if (m_queues[root].fixStarting.contains(sid) || (item && !queueFixPane(root, sid, *item).isEmpty()))
            return no(QStringLiteral("a fix of %1 is under way, which couldn't be pushed after it").arg(sid));
        inBackground(
            this, [root, unit, cache = queueIntegrationCache()] { return updateBranch(root, unit, *cache); },
            [this, root, sid, finish](const UpdateDone& f) {
                queueChanged(root);  // the card says what came of it
                // Asked again now, and then often until its head moves.
                if (f.asked) queueIntegrationLookUp(root, {true, {f.prUrl}});
                finish(f.error.isEmpty() ? qOk({{QStringLiteral("unit"), sid}, {QStringLiteral("updating"), true}}) : qFail(f.error));
            });
    });
}

}  // namespace cortlandd
