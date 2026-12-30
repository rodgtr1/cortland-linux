// Every repository with open work (docs/queue.md, "Every repository"): the
// list of them (queue::RootStore), what each has open, and queue_overview.
//
// A repository is read once after something changed there (queueChanged, or
// its folder when nothing else watches it), in the background, and kept; the
// request answers from that, so it runs no git and asks nobody. What git and
// GitHub know of accepted work is looked at here only when it may have changed
// (queueOverviewLook), from this repository and the answers already had.
// Being on the list starts no runner, review or checks. While one has a PR
// open, that's watched as any queue's is (daemonqueue_pr.cpp).

#include "daemonserver.h"
#include "daemonqueue_p.h"

#include "config.h"
#include "ipcserver.h"
#include "queue.h"
#include "queuenext.h"
#include "queueoverview.h"
#include "queuetimeline.h"
#include "taskboard.h"

#include <QDateTime>
#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QFileSystemWatcher>
#include <QMutexLocker>
#include <QPointer>
#include <QStandardPaths>
#include <QTimer>

#include <algorithm>
#include <cerrno>
#include <sys/stat.h>
#include <unistd.h>

namespace cortlandd {

using namespace daemonqueue;

namespace {

// A burst of changes is one read.
constexpr int kOverviewSettleMs = 100;
// A repository still being read by then (a disk that doesn't answer) is given
// as it last was, or left out: it doesn't hold up the others.
constexpr int kOverviewWaitMs = 3000;

enum class Folder { There, Gone, Unreadable };

Folder folderOf(const QString& path) {
    struct stat st{};
    const QByteArray p = QFile::encodeName(path);
    if (::stat(p.constData(), &st) != 0) return errno == ENOENT || errno == ENOTDIR ? Folder::Gone : Folder::Unreadable;
    if (!S_ISDIR(st.st_mode)) return Folder::Gone;
    return ::access(p.constData(), R_OK | X_OK) == 0 ? Folder::There : Folder::Unreadable;
}

struct Read {
    Folder folder = Folder::There;
    queue::OverviewRepo repo;
    QString paused;     // runner.json's
    QStringList watch;  // the queue folder and its item files
    QList<queue::Item> items;
};

// When origin and GitHub last both answered about a PR, and whether what they
// said still holds; what's kept is read, nobody is asked.
struct Seen {
    bool asked = false, fresh = false;
    qint64 at = 0;
};
Seen seenOf(const QString& root, const QString& url, IntegrationCache& cache) {
    const QMutexLocker lock(&cache.mutex);
    const queue::RemotePr pr = cache.prs.value(prKey(root, url));
    const queue::RemoteHeads heads = cache.heads.value(root);
    Seen s;
    s.asked = pr.asked;
    s.at = qMin(pr.okAt, heads.okAt);
    s.fresh = pr.ok && heads.ok && QDateTime::currentMSecsSinceEpoch() - s.at <= queue::kPrFreshMs;
    return s;
}

// What git and GitHub know now of a repository's accepted work. `was`: what
// they did before, which is kept of a PR nobody can ask about.
QJsonObject lookAt(const QString& root, const QJsonObject& was, IntegrationCache& cache) {
    const QString qdir = queue::queueDir(root);
    const QList<queue::Item> items = queue::loadItems(qdir);
    QList<queue::OverviewUnit> units = queue::overviewUnits(qdir, items);
    units.removeIf([](const queue::OverviewUnit& u) { return u.prUrl.isEmpty() && (!u.ready.ready || u.ready.dismissed); });
    if (units.isEmpty()) return {};
    const QString def = defaultBranch(root);
    const Refs refs = loadRefs(root);
    QHash<QString, QJsonObject> views;
    for (const QJsonValue& v : integrationViews(root, items, def, &refs, cache, {}, false, nullptr))
        views.insert(v.toObject().value(QStringLiteral("unit")).toString(), v.toObject());
    QJsonObject facts;
    for (const queue::OverviewUnit& u : std::as_const(units)) {
        const bool here = refs.local(u.ready.branch);
        const bool in = here && merged(root, u.ready.branch, def);
        // As queue_list: a loose item whose branch is merged or deleted has
        // no card. Not when git couldn't list the branches at all.
        const bool settled = u.loose && u.ready.ready && !refs.names.isEmpty() && (!here || in);
        const Seen seen = u.prUrl.isEmpty() ? Seen{} : seenOf(root, u.prUrl, cache);
        facts.insert(u.id, queue::overviewFact(u, views.value(u.id), in, settled, was.value(u.id).toObject(), seen.asked, seen.at));
    }
    return facts;
}

}  // namespace

void DaemonServer::queueOverviewLoad() {
    if (m_overviewLoaded || !m_config || !m_config->queueEnabled()) return;
    m_overviewLoaded = true;
    const QHash<QString, QJsonObject> listed = queue::RootStore().load(m_socketPath, queue::RunnerStore());
    for (auto it = listed.cbegin(); it != listed.cend(); ++it) {
        QueueSeen& seen = m_overview[it.key()];
        seen.listed = true;
        seen.facts = it.value();
        queueOverviewTouch(it.key());
    }
}

void DaemonServer::queueOverviewTouch(const QString& root, bool tell) {
    if (!m_config || !m_config->queueEnabled()) return;
    QueueSeen& seen = m_overview[root];
    seen.dirty = true;
    seen.tell |= tell;
    if (!m_overviewTimer) {
        m_overviewTimer = new QTimer(this);
        m_overviewTimer->setSingleShot(true);
        m_overviewTimer->setInterval(kOverviewSettleMs);
        connect(m_overviewTimer, &QTimer::timeout, this, &DaemonServer::queueOverviewReadDue);
    }
    if (!m_overviewTimer->isActive()) m_overviewTimer->start();
}

void DaemonServer::queueOverviewReadDue() {
    const QStringList roots = m_overview.keys();
    for (const QString& root : roots)
        if (const QueueSeen& s = m_overview[root]; s.dirty && !s.reading) queueOverviewRead(root);
}

void DaemonServer::queueOverviewRead(const QString& root) {
    QueueSeen& seen = m_overview[root];
    seen.dirty = false;
    seen.reading = true;
    ++seen.reads;
    // What only cortlandd knows of its items, as queue_list has it.
    const QStringList checkWaits = gateWaitReasons(root).keys();
    const QStringList windowWaits = m_queues.value(root).windowWaiting.keys();
    const ChecksNow checks = checksNow(root);
    QHash<QString, taskboard::Task> tasks;
    for (auto t = m_tasks.cbegin(); t != m_tasks.cend(); ++t)
        if (!t->queueItem.isEmpty() && queueRootOf(t->leadPane) == root) tasks.insert(t.key(), *t);
    inBackground(
        this,
        [root, facts = seen.facts, cache = queueIntegrationCache(), checkWaits, windowWaits, checks, tasks]() -> Read {
            Read r;
            r.folder = folderOf(root);
            if (r.folder != Folder::There) return r;
            const QString qdir = queue::queueDir(root);
            const Folder q = folderOf(qdir);
            if (q == Folder::Unreadable) r.folder = q;
            if (q != Folder::There) return r;
            queue::OverviewIn in;
            in.items = queue::loadItems(qdir, &in.errors);
            in.facts = facts;
            in.nowMs = QDateTime::currentMSecsSinceEpoch();
            in.step = [&](const queue::Item& it) {
                queue::TimelineLive live;
                live.waitsForWindow = it.state == queue::State::Checking && windowWaits.contains(it.id);
                live.waitsForSlot = it.state == queue::State::Checking && checkWaits.contains(it.id) && !live.waitsForWindow;
                checks.fill(live, it);
                return queue::timeline(it, queue::timelineRecords(qdir, it, in.items, tasks, false), live, in.nowMs)
                    .value(QStringLiteral("now")).toObject();
            };
            in.pr = [&](const QString& url) -> QJsonObject {
                const queue::RemotePr pr = knownPr(prKey(root, url), *cache);
                if (pr.state.isEmpty()) return {};
                QJsonObject o{{QStringLiteral("url"), url}, {QStringLiteral("number"), pr.number},
                              {QStringLiteral("state"), pr.state}};
                if (!pr.checks.isEmpty()) o[QStringLiteral("checks")] = pr.checks;
                if (pr.at > 0)
                    o[QStringLiteral("checked_at")] =
                        QDateTime::fromMSecsSinceEpoch(pr.at).toUTC().toString(QStringLiteral("yyyy-MM-dd'T'HH:mm:ss'Z'"));
                return o;
            };
            r.repo = queue::overviewRepo(qdir, in);
            r.items = in.items;
            r.paused = queue::loadRunner(qdir).paused;
            r.watch << qdir;
            for (const QFileInfo& f : QDir(qdir).entryInfoList({QStringLiteral("*.md")}, QDir::Files))
                r.watch << f.absoluteFilePath();
            return r;
        },
        [this, root](const Read& r) {
            const auto s = m_overview.find(root);
            if (s == m_overview.end()) return;
            s->reading = false;
            const bool tell = std::exchange(s->tell, false), again = s->dirty;
            const QJsonObject was = s->entry;
            const bool wasListed = s->listed;
            QString error;
            s->unreadable = r.folder == Folder::Unreadable;
            s->paused = r.paused;
            s->entry = r.folder == Folder::There && r.repo.open ? r.repo.json : QJsonObject();
            // Not dropped while something there can't be read, or accepted
            // work is still to be looked at: it may be open.
            const bool unsure = s->unreadable || !r.repo.unknown.isEmpty() || r.repo.json.contains(QStringLiteral("errors"));
            if (!s->entry.isEmpty()) {
                s->listed = true;
                if (!queue::RootStore().keep(root, m_socketPath, s->facts, &error))
                    qWarning("queue %s: not kept among the queues with open work: %s", qPrintable(root), qPrintable(error));
            } else if (!unsure) {
                s->listed = false;
                if (!queue::RootStore().forget(root, m_socketPath, &error))
                    qWarning("queue %s: still kept among the queues with open work: %s", qPrintable(root), qPrintable(error));
            }
            const bool changed = s->entry != was || s->listed != wasListed;
            // What was kept of accepted work may be from before a branch moved,
            // or from a cortlandd that kept less of it.
            if (!r.repo.unknown.isEmpty() || (!s->looked && s->entry.contains(QStringLiteral("ready")))) queueOverviewLook(root);
            // An open PR nobody watches yet.
            if (const PrWatch w = m_prWatch.value(root); s->entry.contains(QStringLiteral("prs")) && !w.working && !w.nextMs)
                queuePrWatchSoon(root);
            // Its fixes' agents and commits, which a queue in use watches itself.
            const bool moved = !m_queues.contains(root) &&
                               queueKeepFixes(root, s->listed ? queueFixesStarted(queue::queueDir(root), r.items) : QHash<QString, FixWatch>());
            // A queue in use has its own watcher (queueWatch).
            if (!m_queues.contains(root)) {
                QFileSystemWatcher* w = queueWatcher();
                const QStringList have = w->files() + w->directories();
                if (s->listed) {
                    QStringList add;
                    for (const QString& p : r.watch)
                        if (!have.contains(p)) add << p;
                    if (!add.isEmpty()) w->addPaths(add);
                } else {
                    const QString qdir = queue::queueDir(root);
                    QStringList drop;
                    for (const QString& p : have)
                        if (p == qdir || p.startsWith(qdir + QLatin1Char('/'))) drop << p;
                    if (!drop.isEmpty()) w->removePaths(drop);
                    if (!again) m_overview.erase(s);
                }
            }
            if ((tell && changed) || moved) pushStateEvent({{QStringLiteral("kind"), QStringLiteral("queue")}, {QStringLiteral("root"), root}});
            if (again) queueOverviewReadDue();
            queueOverviewAnswer();
        });
}

void DaemonServer::queueOverviewLook(const QString& root) {
    if (!m_config || !m_config->queueEnabled()) return;
    const auto s = m_overview.find(root);
    if (s == m_overview.end()) return;
    if (s->looking) {
        s->lookAgain = true;
        return;
    }
    s->looking = s->looked = true;
    inBackground(
        this, [root, was = s->facts, cache = queueIntegrationCache()] { return lookAt(root, was, *cache); },
        [this, root](const QJsonObject& facts) {
            const auto s = m_overview.find(root);
            if (s == m_overview.end()) return;
            s->looking = false;
            if (s->facts != facts) {
                s->facts = facts;
                queueOverviewTouch(root, true);
            }
            if (std::exchange(s->lookAgain, false)) queueOverviewLook(root);
            queueOverviewAnswer();
        });
}

void DaemonServer::queueOverviewSeen(const QString& root) {
    const auto s = m_overview.find(root);
    if (s == m_overview.end() || !s->listed) return;
    const std::shared_ptr<IntegrationCache> cache = queueIntegrationCache();
    bool moved = false;
    for (const QString& unit : s->facts.keys()) {
        QJsonObject f = s->facts.value(unit).toObject();
        const Seen seen = seenOf(root, f.value(QStringLiteral("pr")).toObject().value(QStringLiteral("url")).toString(), *cache);
        if (!f.contains(QStringLiteral("at")) || !seen.fresh) continue;
        f[QStringLiteral("at")] = QDateTime::fromMSecsSinceEpoch(seen.at).toUTC().toString(QStringLiteral("yyyy-MM-dd'T'HH:mm:ss'Z'"));
        s->facts[unit] = f;
        moved = true;
    }
    QString error;
    if (moved && !queue::RootStore().keep(root, m_socketPath, s->facts, &error))
        qWarning("queue %s: not kept among the queues with open work: %s", qPrintable(root), qPrintable(error));
}

void DaemonServer::queueOverview(IpcConnection* conn) {
    queueOverviewLoad();
    // What was said of a PR too long ago (this computer slept, or cortlandd
    // was just started) doesn't hold any more, as on its card.
    for (const QString& root : m_overview.keys()) {
        const QJsonObject facts = m_overview.value(root).facts;
        const bool over = std::any_of(facts.begin(), facts.end(), [&](const QJsonValue& v) {
            const QJsonObject f = v.toObject(), view = f.value(QStringLiteral("view")).toObject();
            const QString status = view.value(QStringLiteral("status")).toString();
            const QString pr = f.value(QStringLiteral("pr")).toObject().value(QStringLiteral("state")).toString();
            // Nobody asks about work with no PR, or one that's closed.
            if (!f.contains(QStringLiteral("pr")) || (!pr.isEmpty() && pr != QLatin1String("OPEN"))) return false;
            return !view.isEmpty() && status != QLatin1String("in_progress") &&
                   view.value(QStringLiteral("next_action")).toString() != QLatin1String("refresh") &&
                   !seenOf(root, f.value(QStringLiteral("pr")).toObject().value(QStringLiteral("url")).toString(), *queueIntegrationCache()).fresh;
        });
        if (over && m_overview.value(root).listed) queueOverviewLook(root);
        queueFixWatchNext(root);  // it stops while the queue is off
    }
    // Nothing says so when a folder goes, or can be read again.
    QStringList roots;
    for (auto it = m_overview.cbegin(); it != m_overview.cend(); ++it)
        if (it->listed) roots << it.key();
    const quint64 id = ++m_overviewAsks;
    m_overviewWaiting.insert(id, {conn, false});
    inBackground(
        this,
        [roots] {
            QHash<QString, bool> there;
            for (const QString& root : roots)
                if (const Folder f = folderOf(root); f != Folder::Unreadable) there.insert(root, f == Folder::There);
            return there;
        },
        [this, id](const QHash<QString, bool>& there) {
            for (auto it = there.cbegin(); it != there.cend(); ++it)
                if (const auto s = m_overview.constFind(it.key()); s != m_overview.cend() && (!*it || s->unreadable))
                    queueOverviewTouch(it.key(), true);
            queueOverviewReadDue();  // what's due isn't waited for
            if (const auto w = m_overviewWaiting.find(id); w != m_overviewWaiting.end()) w->looked = true;
            queueOverviewAnswer();
        });
    QTimer::singleShot(kOverviewWaitMs, this, [this, id] {
        if (const auto w = m_overviewWaiting.constFind(id); w != m_overviewWaiting.cend()) {
            const QPointer<IpcConnection> c = w->conn;
            m_overviewWaiting.erase(w);
            if (c && !c->closed()) c->reply(qOk(queueOverviewNow()));
        }
    });
}

void DaemonServer::queueOverviewAnswer() {
    if (m_overviewWaiting.isEmpty()) return;
    for (const QueueSeen& s : std::as_const(m_overview))
        if (s.dirty || s.reading || s.looking) return;
    for (const quint64 id : m_overviewWaiting.keys()) {
        if (!m_overviewWaiting.value(id).looked) continue;
        const QPointer<IpcConnection> c = m_overviewWaiting.take(id).conn;
        if (c && !c->closed()) c->reply(qOk(queueOverviewNow()));
    }
}

QJsonObject DaemonServer::queueOverviewNow() const {
    QStringList roots;
    for (auto it = m_overview.cbegin(); it != m_overview.cend(); ++it)
        if (it->listed && !it->entry.isEmpty()) roots << it.key();
    const QHash<QString, QString> labels = queue::repoLabels(roots);
    std::sort(roots.begin(), roots.end(), [](const QString& a, const QString& b) {
        const int c = QFileInfo(a).fileName().compare(QFileInfo(b).fileName(), Qt::CaseInsensitive);
        return c ? c < 0 : a < b;
    });
    QJsonArray repos;
    int needs = 0;
    for (const QString& root : std::as_const(roots)) {
        const QueueSeen& s = *m_overview.constFind(root);
        QJsonObject o = s.entry;
        needs += o.value(QStringLiteral("needs_you")).toInt();
        o[QStringLiteral("root")] = root;
        o[QStringLiteral("name")] = QFileInfo(root).fileName();
        o[QStringLiteral("label")] = labels.value(root);
        // Only a queue in use has a runner that's on.
        const auto q = m_queues.constFind(root);
        QJsonObject runner{{QStringLiteral("running"), q != m_queues.cend() && q->on}};
        if (q != m_queues.cend() && !q->why.isEmpty()) runner[QStringLiteral("why")] = q->why;
        if (const QString p = q != m_queues.cend() ? q->paused : s.paused; !p.isEmpty()) runner[QStringLiteral("paused_why")] = p;
        o[QStringLiteral("runner")] = runner;
        // Its push at work, and a fix's open pane, as queue_list has them.
        for (const QString& k : {QStringLiteral("prs"), QStringLiteral("ready")}) {
            const QJsonArray was = o.value(k).toArray();
            if (was.isEmpty()) continue;
            QJsonArray units;
            for (const QJsonValue& v : was) {
                QJsonObject u = v.toObject();
                if (const QJsonObject i = u.value(QStringLiteral("integration")).toObject(); !i.isEmpty())
                    u[QStringLiteral("integration")] = withPublish(root, i);
                units << u;
            }
            o[k] = units;
        }
        repos << o;
    }
    return {{QStringLiteral("repos"), repos}, {QStringLiteral("needs_you"), needs},
            {QStringLiteral("gh"), !QStandardPaths::findExecutable(QStringLiteral("gh")).isEmpty()}};
}

int DaemonServer::queueOverviewReadsForTest(const QString& root) const { return m_overview.value(root).reads; }

}  // namespace cortlandd
