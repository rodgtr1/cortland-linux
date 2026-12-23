// Checks GitHub cancelled or couldn't start: why, asked once per job. And
// Re-run CI, for those and the ones that failed (docs/queue.md, "A check
// GitHub stopped"). Only a click re-runs anything.

#include "daemonserver.h"
#include "daemonqueue_p.h"

#include "ipcserver.h"
#include "queue.h"
#include "queuererun.h"

#include <QDateTime>
#include <QElapsedTimer>
#include <QJsonArray>
#include <QJsonObject>
#include <QMutexLocker>
#include <QPointer>
#include <QRegularExpression>

#include <algorithm>

namespace cortlandd {

using namespace daemonqueue;

namespace daemonqueue {

std::optional<ActionsJob> actionsJob(const QJsonValue& check, const queue::RemotePr& pr) {
    static const QString repo = QStringLiteral("\\Ahttps://([A-Za-z0-9.-]+)/([A-Za-z0-9._-]+/[A-Za-z0-9._-]+)");
    static const QRegularExpression prUrl(repo + QStringLiteral("/pull/\\d+/?\\z")),
        jobUrl(repo + QStringLiteral("/actions/runs/(\\d+)/job/(\\d+)"));
    const QRegularExpressionMatch of = prUrl.match(pr.url), m = jobUrl.match(check.toObject().value(QStringLiteral("url")).toString());
    if (!of.hasMatch() || !m.hasMatch() || m.captured(1) != of.captured(1) || m.captured(2) != of.captured(2)) return std::nullopt;
    return ActionsJob{m.captured(1), m.captured(2), m.captured(3), m.captured(4)};
}

QJsonArray checksWithReasons(const QString& root, const queue::RemotePr& pr, IntegrationCache& cache) {
    QHash<QString, queue::StopReason> reasons;
    QElapsedTimer spent;
    spent.start();
    for (const QJsonValue& c : pr.checkList) {
        if (!queue::isStopped(c)) continue;
        const auto job = actionsJob(c, pr);
        if (!job) continue;
        const QString url = c.toObject().value(QStringLiteral("url")).toString();
        // Held while it's asked, so two lookups at once don't both ask.
        const QMutexLocker asking(&cache.stopReasonMutex);
        if (const auto known = cache.stopReasons.constFind(url); known != cache.stopReasons.cend()) {
            reasons.insert(url, *known);
            continue;
        }
        if (spent.elapsed() > 20000) continue;  // the next lookup's
        auto api = [&](const QString& path) {
            return gh(root, {QStringLiteral("api"), QStringLiteral("--hostname"), job->host,
                             QStringLiteral("repos/%1/%2").arg(job->repo, path)}, 10000);
        };
        queue::StopReason reason;
        if (const Git j = api(QStringLiteral("actions/jobs/%1").arg(job->id)); j.ok) {
            const Git notes = api(QStringLiteral("check-runs/%1/annotations").arg(job->id));
            if (notes.ok) reason = queue::stopReason(j.out.toUtf8(), notes.out.toUtf8());
        }
        cache.stopReasons.insert(url, reason);
        reasons.insert(url, reason);
    }
    return queue::withStopReasons(pr.checkList, reasons);
}

queue::RemotePr knownPr(const QString& key, IntegrationCache& cache) {
    const QMutexLocker lock(&cache.mutex);
    return queue::withReruns(cache.prs.value(key), cache.reruns.value(key));
}

}  // namespace daemonqueue

namespace {

struct RerunDone {
    QString error, prUrl, checks;
    QStringList runs;
};

RerunDone rerunCi(const QString& root, const QString& sid, IntegrationCache& cache) {
    RerunDone f;
    auto no = [&f](const QString& why) {
        f.error = QStringLiteral("Nothing was re-run: ") + why;
        return f;
    };
    const FixableUnit unit = fixableUnit(root, sid, defaultBranch(root));
    if (!unit.error.isEmpty()) {
        QString why = unit.error;
        return no(why.remove(QStringLiteral("Nothing was done: ")));
    }
    if (unit.prUrl.isEmpty()) return no(QStringLiteral("%1 has no pull request").arg(sid));
    f.prUrl = unit.prUrl;
    // As origin and GitHub have it now.
    const QString key = prKey(root, unit.prUrl);
    integrationLookUp(root, {true, {unit.prUrl}}, cache);
    const queue::RemotePr pr = knownPr(key, cache);
    queue::RemoteHeads heads;
    {
        const QMutexLocker lock(&cache.mutex);
        heads = cache.heads.value(root);
    }
    const QString name = QStringLiteral("PR #%1").arg(queue::prNumber(unit.prUrl)), commit = unit.rd.commit;
    if (!pr.ok) return no(QStringLiteral("couldn't ask GitHub about %1: %2").arg(name, pr.error));
    if (!pr.open()) return no(QStringLiteral("%1 is %2, not open").arg(name, pr.state.toLower()));
    // GitHub may still answer for the commit before the one origin has.
    if (pr.headRefOid != commit || (heads.ok && heads.heads.value(pr.headRefName, commit) != commit))
        return no(QStringLiteral("%1 isn't at the accepted %2").arg(name, shortSha(commit)));
    f.checks = pr.checks;
    QList<ActionsJob> jobs;             // one of each run
    QHash<QString, QStringList> urls;  // run → its failing checks
    bool failing = false, ran = false;
    for (const QJsonValue& c : pr.checkList) {
        if (c.toObject().value(QStringLiteral("state")).toString() != QLatin1String("fail")) continue;
        failing = true;
        ran = ran || !queue::isStopped(c);
        const auto job = actionsJob(c, pr);
        if (!job) continue;
        if (!urls.contains(job->run)) jobs << *job;
        urls[job->run] << c.toObject().value(QStringLiteral("url")).toString();
    }
    if (!failing) return f;  // passed or running by now
    if (jobs.isEmpty())
        return no(QStringLiteral("GitHub Actions didn't run these checks. Re-run them where they ran") +
                  (ran ? QStringLiteral(", or choose Fix with an agent") : QString()));
    for (const ActionsJob& job : std::as_const(jobs)) {
        const Git g = gh(root, {QStringLiteral("run"), QStringLiteral("rerun"), job.run, QStringLiteral("--failed"),
                                QStringLiteral("-R"), job.host + QLatin1Char('/') + job.repo});
        const QString why = g.ok ? QString() : queue::rerunRefusal(g.err.trimmed().isEmpty() ? g.out : g.err);
        {
            const QMutexLocker lock(&cache.mutex);
            for (const QString& url : std::as_const(urls[job.run]))
                cache.reruns[key].insert(url, {QDateTime::currentMSecsSinceEpoch(), why});
            // Asked about again soon, whatever a lookup under way said of when.
            if (const auto p = cache.prs.find(key); g.ok && p != cache.prs.end())
                p->dueAt = qMin(p->dueAt, QDateTime::currentMSecsSinceEpoch() +
                                              qint64(double(queue::prRefreshMs(*p, true, 0)) * cache.prPace));
        }
        if (g.ok) f.runs << job.run;
        else if (f.error.isEmpty()) f.error = QStringLiteral("Re-run CI failed: %1").arg(why);
    }
    return f;
}

}  // namespace

void DaemonServer::queueRerunCi(IpcConnection* conn, const QString& root, const QString& sid) {
    if (!queue::isStackId(sid) && !queue::isItemId(sid))
        return conn->reply(qFail(QStringLiteral("queue_rerun_ci needs a stack id (s…) or an item id (q…)")));
    // One at a time: GitHub would refuse a second one as already running.
    if (m_queues[root].rerunning.contains(sid))
        return conn->reply(qFail(QStringLiteral("Nothing was re-run: %1's CI is being re-run already").arg(sid)));
    m_queues[root].rerunning.insert(sid);
    QPointer<IpcConnection> c(conn);
    inBackground(
        this, [root, sid, cache = queueIntegrationCache()] { return rerunCi(root, sid, *cache); },
        [this, c, root, sid](const RerunDone& f) {
            m_queues[root].rerunning.remove(sid);
            if (!f.prUrl.isEmpty()) queueChanged(root);  // the card says what came of it
            // Asked again now, and then as often as with checks running.
            if (!f.runs.isEmpty()) queueIntegrationLookUp(root, {false, {f.prUrl}});
            if (!c || c->closed()) return;
            if (!f.error.isEmpty()) return c->reply(qFail(f.error));
            c->reply(qOk({{QStringLiteral("unit"), sid},
                          {QStringLiteral("ci"), f.runs.isEmpty() ? f.checks : QStringLiteral("pending")},
                          {QStringLiteral("runs"), QJsonArray::fromStringList(f.runs)}}));
        });
}

}  // namespace cortlandd
