// Heavy checks across worktrees: cortland-ctl verify and the queue's checks
// on a report wait for their repository's permit (queue::CheckGate), so the
// worktrees of one repository don't build and test all at once. Other
// repositories don't wait for it. docs/queue.md, "Heavy checks".

#include "daemonserver.h"
#include "daemonqueue_p.h"

#include "agentstate.h"
#include "config.h"
#include "ipcserver.h"
#include "taskboard.h"
#include "verify.h"

#include <QDateTime>
#include <QDir>
#include <QFileInfo>
#include <QJsonArray>
#include <QTimeZone>
#include <QTimer>

#include <algorithm>
#include <utility>

namespace cortlandd {

using namespace daemonqueue;

namespace {
qint64 nowMs() { return QDateTime::currentMSecsSinceEpoch(); }
}  // namespace

void DaemonServer::gateConfigure() {
    m_gate.setLimit(m_config ? m_config->queueHeavyChecks() : 1);
    m_gate.setMaxWaitMs(queue::checkWaitSeconds(m_config ? m_config->queueCheckWait() : QString()) * 1000);
    // A raised limit lets the next ones through now.
    gateGranted(m_gate.regrant(nowMs()));
    gateArm();
}

void DaemonServer::gatedChecks(GateCall call, const QString& label, bool joinRunning,
                               std::function<void(bool, const QString&)> entered) {
    const DaemonSession* s = call.pane.isEmpty() ? nullptr : findSessionByPaneId(call.pane);
    if (!s) {
        if (entered) entered(false, {});
        call.done(qFail(QStringLiteral("the worker's pane is gone, so its checks can't run")), 0);
        return;
    }
    // Its checkout, found now (files only), so the checks are asked for
    // while its session is there, as they always were.
    QString root = s->repoRoot();
    if (root.isEmpty()) root = queue::checkoutOf(s->isSandboxed() ? s->sandboxRoot() : s->currentCwd());
    if (root.isEmpty()) {
        // Not in a repository: nothing to share a permit with, and the
        // checks say so themselves.
        if (entered) entered(true, {});
        ownRunBegin(call, nowMs());
        gateLaunch(0, call, 0);
        return;
    }
    gateEnter(std::move(call), root, label, joinRunning, std::move(entered));
}

void DaemonServer::gateEnter(GateCall call, const QString& worktree, const QString& label, bool joinRunning,
                             std::function<void(bool, const QString&)> entered) {
    if (!m_gateClock) gateConfigure();
    const QString checkout = QDir::cleanPath(worktree);
    const QString repo = queue::repositoryIdentity(checkout);
    const qint64 t = nowMs();
    const queue::CheckGate::Enter e = m_gate.enter(repo, checkout, label, joinRunning, t);
    if (!e.granted && call.waits && call.own) {
        const DaemonSession* s = findSessionByPaneId(call.pane);
        call.wait = ++m_checkWaitNext;
        m_checkWaits.insert(call.wait, {call.waiterRoot, call.waiterItem, call.waiterTask, call.waiterId, s ? s->id : QString(), t, t, call.alive});
        agentChanged(s);
    }
    GateTicket& ticket = m_gateTickets[e.ticket];
    ticket.calls << call;
    const QString reason = m_gate.reason(e.ticket, t);
    if (!e.granted) {
        qInfo("cortlandd: checks for %s (%s) wait: %s", qPrintable(label), qPrintable(checkout), qPrintable(reason));
        // Its worker's slot is free while it waits: the next item may start.
        if (!call.item.isEmpty()) {
            queueChanged(call.queueRoot);
            queueTick(call.queueRoot);
        }
    }
    if (entered) entered(e.granted, reason);
    gateArm();
    // Granted now (new, or joining checks that run): they start. A call
    // joining a waiting ticket starts with it.
    if (e.granted) {
        if (!e.joined) gateGranted({e.ticket});
        else gateStart(e.ticket);
    }
}

void DaemonServer::narrowOr(GateCall call, const QString& base, const QString& worktree,
                            std::function<void(const QString&)> started, std::function<void(const QString&)> full) {
    const DaemonSession* s = call.pane.isEmpty() ? nullptr : findSessionByPaneId(call.pane);
    if (!s || base.isEmpty() || worktree.isEmpty()) return full({});
    const QString checkout = QDir::cleanPath(worktree);
    const QString fileRoot = verify::repoFileRoot(checkout, verify::mainRepository(checkout));
    const verify::RepoFile file = verify::readRepoFile(fileRoot);
    if (!file.error.isEmpty() || file.settings.narrow.isEmpty()) return full({});
    QString in = s->repoRoot();
    if (in.isEmpty()) in = queue::checkoutOf(s->isSandboxed() ? s->sandboxRoot() : s->currentCwd());
    const QString canonical = QFileInfo(checkout).canonicalFilePath();
    if (canonical.isEmpty() || QFileInfo(in).canonicalFilePath() != canonical)
        return full(QStringLiteral("its pane isn't in its worktree"));
    // Git runs out here, so only where no sandboxed agent can write its config.
    for (const DaemonSession* other : std::as_const(m_sessions)) {
        if (!other->isSandboxed() || other->exited || other->sandboxGitConfigProtected()) continue;
        if (other == s || QFileInfo(other->sandboxRoot()).canonicalFilePath() == canonical ||
            QFileInfo(other->repoRoot()).canonicalFilePath() == canonical)
            return full(QStringLiteral("a sandboxed agent there can write its git config"));
    }
    const QString busy = QStringLiteral("other checks wait or run in its worktree");
    if (m_gate.ticketFor(checkout)) return full(busy);
    inBackground(
        this, [checkout, base, rules = file.settings.narrow, fileRoot] { return verify::narrowFor(checkout, base, rules, fileRoot); },
        [this, call, base, checkout, busy, started, full](const verify::Narrowed& n) mutable {
            if (call.alive && !call.alive()) return;
            if (!n.ok) return full(n.why);
            if (m_gate.ticketFor(checkout)) return full(busy);
            const DaemonSession* s = findSessionByPaneId(call.pane);
            if (!s) return full({});
            const QString what = QStringLiteral("only %1 runs, without waiting for heavy checks: the whole change since %2 "
                                                "(%3) is in %4")
                                     .arg(n.rule.check, base.left(12),
                                          n.files == 1 ? QStringLiteral("1 file") : QStringLiteral("%1 files").arg(n.files),
                                          n.rule.paths.join(QStringLiteral(", ")));
            qInfo("cortlandd: checks for %s: %s", qPrintable(checkout), qPrintable(what));
            if (started) started(what);
            ownRunBegin(call, nowMs());
            auto answer = [this, call, full](const QJsonObject& resp) {
                ownRunEnd(call);
                // Handed over: nothing more starts here, the full checks neither.
                if (resp.value(QStringLiteral("ok")).toBool() || m_handedOver) return call.done(resp, 0);
                // It didn't run to an end. Nothing is known from it.
                if (call.alive && !call.alive()) return;
                full(resp.value(QStringLiteral("error")).toString());
            };
            initChecks();
            if (ownsChecks(s)) {
                return m_verify->runNarrow(call.pane, base, [answer](const QVariantMap& r) {
                    if (!r.value(QStringLiteral("ok")).toBool()) return answer(qFail(r.value(QStringLiteral("error")).toString()));
                    answer(qOk(verify::resultJson(r)));
                });
            }
            // Its own action: a window from before this refuses it, rather
            // than run the full checks with no permit.
            DaemonClient* win = windowForSession(s, false);
            if (!win) win = activeWindowClient(false);
            if (!win) {
                ownRunEnd(call);
                return full({});  // no window runs either: they're held (gateLaunch)
            }
            forwardToWindow(nullptr,
                            {{QStringLiteral("action"), QStringLiteral("verify_narrow")},
                             {QStringLiteral("pane_id"), call.pane},
                             {QStringLiteral("base"), base}},
                            QString(), answer, win);
        });
}

void DaemonServer::gateGranted(const QList<quint64>& tickets) {
    const qint64 t = nowMs();
    for (quint64 id : tickets) {
        const auto tk = m_gate.ticket(id);
        if (!tk) continue;
        const queue::CheckGate::Stats st = m_gate.stats(tk->repo);
        qInfo("cortlandd: checks for %s (%s) start after waiting %lldms (%d of %d running in %s, peak %d)",
              qPrintable(tk->label), qPrintable(tk->worktree), qint64(t - tk->askedMs), st.active, m_gate.limit(),
              qPrintable(tk->repo), st.peak);
        gateStart(id);
    }
}

void DaemonServer::gateStart(quint64 id) {
    if (m_handedOver) return;  // those in line are the new cortlandd's to run
    const auto tk = m_gate.ticket(id);
    if (!tk || !tk->granted()) return;
    const qint64 waited = qMax<qint64>(0, tk->grantedMs - tk->askedMs);
    // The calls not started yet, taken out first: a caller's done() below
    // may come back into the gate and change m_gateTickets, so no reference
    // into it is held across them.
    QList<GateCall> calls;
    {
        GateTicket& ticket = m_gateTickets[id];
        ticket.started = true;
        calls = std::exchange(ticket.calls, {});
    }
    for (const GateCall& c : std::as_const(calls)) checkWaitEnd(c);
    // Callers gone meanwhile are dropped.
    QList<GateCall> pending;
    for (const GateCall& c : std::as_const(calls)) {
        if (c.alive && !c.alive()) continue;
        if (!c.paneless && (c.pane.isEmpty() || !findSessionByPaneId(c.pane))) {
            c.done(qFail(QStringLiteral("the worker's pane is gone, so its checks can't run")), waited);
            continue;
        }
        pending << c;
    }
    // Looked up again after those callbacks; one may have ended the ticket.
    const auto found = m_gateTickets.find(id);
    if (found == m_gateTickets.end()) {
        for (const GateCall& c : std::as_const(pending))
            c.done(qFail(QStringLiteral("its checks were cancelled before they could start")), waited);
        return;
    }
    GateTicket& ticket = *found;
    QSet<QString> roots;
    for (const GateCall& c : std::as_const(pending)) {
        ++ticket.running;
        if (c.item.isEmpty()) continue;
        roots.insert(c.queueRoot);
        // Its wait for a slot ends here, for its timeline.
        queue::noteTimelineEvent(queue::queueDir(c.queueRoot), c.item, {{QStringLiteral("event"), QStringLiteral("checks_started")}});
    }
    if (ticket.running == 0) {
        // Nobody left to run them for: the permit goes to the next.
        m_gateTickets.remove(id);
        gateGranted(m_gate.leave(id, nowMs()));
        gateArm();
        return;
    }
    // Both before the first starts: it may answer at once. Checks joined
    // began when their ticket got its slot.
    for (GateCall& c : pending) ownRunBegin(c, tk->grantedMs);
    for (const GateCall& c : std::as_const(pending)) gateLaunch(id, c, waited);
    for (const QString& root : std::as_const(roots)) queueChanged(root);
}

void DaemonServer::gateLaunch(quint64 id, const GateCall& call, qint64 waitedMs) {
    auto done = [this, id, call, waitedMs](const QJsonObject& resp) {
        ownRunEnd(call);  // before its caller hears, and asks
        call.done(resp, waitedMs);
        if (id) gateCallEnded(id);
    };
    if (call.paneless && call.launch) return call.launch(done);
    const DaemonSession* s = findSessionByPaneId(call.pane);
    if (!s) return done(qFail(QStringLiteral("the worker's pane is gone, so its checks can't run")));
    if (call.launch) return call.launch(done);
    if (ownsChecks(s)) {
        auto* conn = new IpcConnection(done, this);
        return runChecksFor(conn, s, true);
    }
    // The window they run in went before it answered, and they're ours now (a
    // queue worker's): run here, under the same permit.
    auto orHere = [this, id, call, waitedMs, done](const QJsonObject& resp) {
        if (!resp.value(QStringLiteral("ok")).toBool() && !m_shuttingDown && !m_handedOver &&
            (!call.alive || call.alive()) && ownsChecks(findSessionByPaneId(call.pane)))
            return gateLaunch(id, call, waitedMs);
        done(resp);
    };
    DaemonClient* win = windowForSession(s, false);
    if (!win) win = activeWindowClient(false);
    // A queue item's, with no window to start them in: not_started tells it
    // from a window that closed while they ran (queueRunChecks).
    if (!win && !call.item.isEmpty())
        return done({{QStringLiteral("ok"), false},
                     {QStringLiteral("error"), QStringLiteral("No window attached")},
                     {QStringLiteral("no_window"), true},
                     {QStringLiteral("not_started"), true}});
    forwardToWindow(nullptr,
                    {{QStringLiteral("action"), QStringLiteral("verify_run")},
                     {QStringLiteral("pane_id"), call.pane},
                     {QStringLiteral("wait"), true}},
                    QString(), orHere, win);
}

void DaemonServer::gateCallEnded(quint64 id) {
    const auto it = m_gateTickets.find(id);
    if (it == m_gateTickets.end()) return;
    if (--it->running > 0) return;
    // Joined meanwhile, not started yet (none: they start as they join).
    if (!it->calls.isEmpty()) return gateStart(id);
    m_gateTickets.erase(it);
    gateGranted(m_gate.leave(id, nowMs()));
    gateArm();
}

void DaemonServer::gateExpire() {
    QList<quint64> expired;
    const qint64 t = nowMs();
    // Their reasons, before the gate forgets them.
    QHash<quint64, QString> why;
    QHash<quint64, qint64> waited;
    for (const QString& repo : m_gate.repos())
        for (const queue::CheckGate::Ticket& tk : m_gate.tickets(repo))
            if (!tk.granted()) {
                waited.insert(tk.id, t - tk.askedMs);
                why.insert(tk.id, QStringLiteral("gave up after waiting %1s for %2's heavy checks (check_wait)")
                                      .arg((t - tk.askedMs) / 1000)
                                      .arg(QFileInfo(tk.repo).fileName()));
            }
    const QList<quint64> granted = m_gate.expire(t, &expired);
    for (quint64 id : std::as_const(expired)) {
        const GateTicket ticket = m_gateTickets.take(id);
        const QString reason = why.value(id, QStringLiteral("gave up waiting for heavy checks"));
        qInfo("cortlandd: checks %s", qPrintable(reason));
        for (const GateCall& c : ticket.calls) {
            checkWaitEnd(c);
            c.done(qFail(reason), waited.value(id));
        }
    }
    gateGranted(granted);
    gateArm();
}

// --- A worker's time in line isn't its running time ---------------------------------

bool DaemonServer::checkWaitsSkip(const QString& root, queue::Item& item, qint64 nowMs) const {
    QList<QPair<qint64, qint64>> spans;
    for (const CheckWait& w : m_checkWaits)
        if (w.of(root, item)) spans << qMakePair(w.sinceMs, !w.alive || w.alive() ? nowMs : w.seenMs);
    std::sort(spans.begin(), spans.end());
    bool changed = false;
    qint64 upTo = 0;  // two waits at once are taken out once
    for (const auto& [from, to] : std::as_const(spans)) {
        if (queue::skipCheckWait(item, QDateTime::fromMSecsSinceEpoch(qMax(from, upTo), QTimeZone::UTC),
                                 QDateTime::fromMSecsSinceEpoch(to, QTimeZone::UTC)))
            changed = true;
        upTo = qMax(upTo, to);
    }
    return changed;
}

void DaemonServer::checkWaitsRestart(const QString& root, const queue::Item& item, qint64 nowMs) {
    for (auto it = m_checkWaits.begin(); it != m_checkWaits.end();) {
        if (!it->of(root, item)) {
            ++it;
            continue;
        }
        // Kept for its timeline, where it isn't the worker's time.
        const qint64 until = it->alive && !it->alive() ? it->seenMs : nowMs;
        if (until - it->sinceMs >= 1000) {
            auto at = [](qint64 ms) { return QDateTime::fromMSecsSinceEpoch(ms, QTimeZone::UTC).toString(Qt::ISODateWithMs); };
            queue::noteTimelineEvent(queue::queueDir(root), item.id, {{QStringLiteral("event"), QStringLiteral("waited")},
                                                                      {QStringLiteral("from"), at(it->sinceMs)},
                                                                      {QStringLiteral("at"), at(until)}});
        }
        if (it->alive && !it->alive()) {
            it = m_checkWaits.erase(it);
        } else {
            it->sinceMs = it->seenMs = nowMs;
            ++it;
        }
    }
}

// ---- What a worker is doing (agentactivity.h) ----

QString DaemonServer::workedItem(const DaemonSession* s, QString* root) const {
    const taskboard::Worker* w = nullptr;
    const taskboard::Task* t = s && !s->exited ? taskOfWorkerConst(s->paneId(), &w) : nullptr;
    // Not its reviewer.
    if (!t || !w || !isQueueLead(t->leadPane) || t->queueItem.isEmpty() || w->role != t->queueItem) return {};
    *root = queueRootOf(t->leadPane);
    return t->queueItem;
}

QHash<QString, QJsonObject> DaemonServer::queueDoing(const QString& root) const {
    QHash<QString, QJsonObject> out;
    for (const DaemonSession* s : m_sessions) {
        const QJsonObject doing = s->activity.doing();
        QString of;
        if (doing.isEmpty()) continue;
        if (const QString id = workedItem(s, &of); !id.isEmpty() && of == root) out.insert(id, doing);
    }
    return out;
}

QJsonObject DaemonServer::doingNow(const DaemonSession* s) const {
    if (!s) return {};
    qint64 since = 0;
    for (const OwnRun& r : m_ownRuns)
        if (r.sid == s->id && ownRunLive(r) && (!since || r.sinceMs < since)) since = r.sinceMs;
    if (!since) return s->activity.doing();
    return {{QStringLiteral("text"), queue::checksRunText()},
            {QStringLiteral("since"), QDateTime::fromMSecsSinceEpoch(since, QTimeZone::UTC).toString(Qt::ISODateWithMs)}};
}

void DaemonServer::noteActivity(DaemonSession* s, const QList<agentactivity::Tracker::TestRun>& tests) {
    agentChanged(s);
    QString root;
    const QString id = workedItem(s, &root);
    if (id.isEmpty()) return;
    auto iso = [](qint64 ms) { return QDateTime::fromMSecsSinceEpoch(ms, QTimeZone::UTC).toString(Qt::ISODateWithMs); };
    for (const auto& run : tests) {
        if (run.to && run.to - run.from < 1000) continue;
        QJsonObject e{{QStringLiteral("event"), QStringLiteral("tests")}, {QStringLiteral("from"), iso(run.from)}};
        if (run.to) e[QStringLiteral("at")] = iso(run.to);
        else e[QStringLiteral("unknown")] = true;
        queue::noteTimelineEvent(queue::queueDir(root), id, e);
    }
    const QJsonObject doing = doingNow(s);
    s->activityOnRow |= agentactivity::forRows(doing);
    if (doing != s->activityPushed) pushDoing(s->id, root, id);
}

void DaemonServer::pushDoing(const QString& sid, const QString& root, const QString& id) {
    if (m_activityToPush.contains(sid)) return;
    m_activityToPush.insert(sid);
    QTimer::singleShot(200, this, [this, sid, root, id] {
        m_activityToPush.remove(sid);
        DaemonSession* s = m_sessions.value(sid, nullptr);
        const QJsonObject doing = doingNow(s);
        const bool told = s && doing == s->activityPushed;
        // Its row says tests and builds too, and one that came and went since
        // the last push may be on it; its own checks say so themselves.
        const bool onRow = !told ? agentactivity::forRows(doing) || (s && (agentactivity::forRows(s->activityPushed) || s->activityOnRow))
                                 : s->activityOnRow && !agentactivity::forRows(doing);
        if (s) {
            s->activityPushed = doing;
            s->activityOnRow = false;
        }
        if (!told)
            pushStateEvent({{QStringLiteral("kind"), QStringLiteral("queue_activity")},
                            {QStringLiteral("root"), root},
                            {QStringLiteral("id"), id},
                            {QStringLiteral("doing"), doing}});
        if (onRow) queueChanged(root);
    });
}

// ---- What a fix's agent is doing ----

QJsonObject DaemonServer::fixAgentNow(const DaemonSession* s) const {
    if (!s || s->exited) return {};
    const auto iso = [](qint64 ms) { return QDateTime::fromMSecsSinceEpoch(ms, QTimeZone::UTC).toString(Qt::ISODateWithMs); };
    const auto working = [](const QString& text, const QString& since) {
        return QJsonObject{{QStringLiteral("state"), QStringLiteral("working")}, {QStringLiteral("text"), text}, {QStringLiteral("since"), since}};
    };
    const bool told = s->agent && s->agent->hookAuthoritative();
    const AgentStateDetector::State state = s->agent ? s->agent->state() : AgentStateDetector::Idle;
    // It needs the person, whatever still runs.
    if (state == AgentStateDetector::Ready || (told && state == AgentStateDetector::Done)) {
        QJsonObject o{{QStringLiteral("state"), QStringLiteral("waiting")},
                      {QStringLiteral("since"), iso(s->agent->changedAt().toMSecsSinceEpoch())}};
        if (state == AgentStateDetector::Done) o[QStringLiteral("ended")] = true;
        return o;
    }
    // Its own checks are cortlandd's to know, with hooks or without.
    if (const QJsonObject checks = ownChecksNow(s); !checks.isEmpty())
        return working(checks.value(QStringLiteral("text")).toString(), checks.value(QStringLiteral("since")).toString());
    if (!told || state != AgentStateDetector::Working) return {{QStringLiteral("state"), QStringLiteral("unknown")}};
    if (const QJsonObject doing = s->activity.doing(); !doing.isEmpty())
        return working(doing.value(QStringLiteral("text")).toString(), doing.value(QStringLiteral("since")).toString());
    return working(QStringLiteral("Working"), iso(s->agent->changedAt().toMSecsSinceEpoch()));
}

QJsonObject DaemonServer::ownChecksNow(const DaemonSession* s) const {
    const auto of = [](const QString& text, qint64 ms) {
        return QJsonObject{{QStringLiteral("text"), text},
                           {QStringLiteral("since"), QDateTime::fromMSecsSinceEpoch(ms, QTimeZone::UTC).toString(Qt::ISODateWithMs)}};
    };
    qint64 runs = 0, waits = 0;
    for (const OwnRun& r : m_ownRuns)
        if (r.sid == s->id && ownRunLive(r) && (!runs || r.sinceMs < runs)) runs = r.sinceMs;
    if (runs) return of(queue::checksRunText(), runs);
    for (const CheckWait& w : m_checkWaits)
        if (w.sid == s->id && (!w.alive || w.alive()) && (!waits || w.sinceMs < waits)) waits = w.sinceMs;
    return waits ? of(queue::checksWaitText(), waits) : QJsonObject();
}

// ---- What every agent is doing, and for what ----

QJsonObject DaemonServer::agentDoing(const DaemonSession* s) const {
    if (!s || s->exited) return {};
    const bool told = s->agent && s->agent->hookAuthoritative();
    const AgentStateDetector::State state = s->agent ? s->agent->state() : AgentStateDetector::Idle;
    if (state == AgentStateDetector::Ready || (told && state != AgentStateDetector::Working)) return {};
    if (const QJsonObject checks = ownChecksNow(s); !checks.isEmpty()) return checks;
    return told ? s->activity.doing() : QJsonObject();
}

QJsonObject DaemonServer::agentWork(const DaemonSession* s) const {
    if (!s || s->exited) return {};
    const QString pane = s->paneId();
    QJsonObject out;
    if (const QJsonObject doing = agentDoing(s); !doing.isEmpty()) out[QStringLiteral("doing")] = doing;
    const auto isFor = [&](const char* as, const QString& id, const QString& title, int more = 0) {
        QJsonObject o{{QStringLiteral("as"), QLatin1String(as)}, {QStringLiteral("id"), id}};
        if (!title.isEmpty()) o[QStringLiteral("title")] = title;
        if (more > 0) o[QStringLiteral("more")] = more;
        out[QStringLiteral("for")] = o;
    };
    for (const Fixes& f : m_fixes)
        for (const FixWatch& w : f.branches)
            if (!w.pane.isEmpty() && w.pane == pane) {
                isFor("fixing", w.unit, w.title);
                return out;
            }
    const taskboard::Worker* w = nullptr;
    if (const taskboard::Task* t = taskOfWorkerConst(pane, &w); t && w && !t->done && isQueueLead(t->leadPane) && !t->queueItem.isEmpty()) {
        const auto q = m_queues.constFind(queueRootOf(t->leadPane));
        isFor(w->role == t->queueItem ? "working" : "reviewing", t->queueItem, q == m_queues.cend() ? QString() : q->titles.value(t->queueItem));
        return out;
    }
    // Of the items it leads, the one furthest along: a worker at it, then
    // under way, then to start, then a draft; the first in the queue's order.
    const auto rank = [](const QString& state) {
        if (state == QLatin1String("running")) return 0;
        if (state == QLatin1String("checking") || state == QLatin1String("review") || state == QLatin1String("blocked")) return 1;
        return state == QLatin1String("draft") ? 3 : 2;
    };
    QJsonObject lead;
    int leads = 0;
    for (const QJsonValue& v : m_queueLedTold) {
        const QJsonObject o = v.toObject();
        if (o.value(QStringLiteral("lead")).toString() != pane) continue;
        if (!leads++ || rank(o.value(QStringLiteral("state")).toString()) < rank(lead.value(QStringLiteral("state")).toString())) lead = o;
    }
    if (!leads) return out;
    isFor("leads", lead.value(QStringLiteral("id")).toString(), lead.value(QStringLiteral("title")).toString(), leads - 1);
    const AgentStateDetector::State state = s->agent ? s->agent->state() : AgentStateDetector::Idle;
    if (state != AgentStateDetector::Working && state != AgentStateDetector::Ready && lead.value(QStringLiteral("state")) == QLatin1String("running"))
        if (const QJsonObject doing = agentDoing(findSessionByPaneId(lead.value(QStringLiteral("pane")).toString())); !doing.isEmpty())
            out[QStringLiteral("worker")] = doing;
    return out;
}

void DaemonServer::agentWorkSoon() {
    if (m_agentWorkDue || m_shuttingDown || m_handedOver) return;
    m_agentWorkDue = true;
    QTimer::singleShot(200, this, [this] {
        m_agentWorkDue = false;
        if (m_shuttingDown || m_handedOver) return;  // after an upgrade, the new cortlandd says
        QHash<QString, QJsonObject> now;
        for (const DaemonSession* s : std::as_const(m_sessions))
            if (const QJsonObject work = agentWork(s); !work.isEmpty()) now.insert(s->paneId(), work);
        QJsonObject changed;
        for (auto it = now.cbegin(); it != now.cend(); ++it)
            if (m_agentWorkTold.value(it.key()) != it.value()) changed[it.key()] = it.value();
        for (auto it = m_agentWorkTold.cbegin(); it != m_agentWorkTold.cend(); ++it)
            if (!now.contains(it.key())) changed[it.key()] = QJsonObject();
        if (changed.isEmpty()) return;
        m_agentWorkTold = now;
        pushStateEvent({{QStringLiteral("kind"), QStringLiteral("agent_work")}, {QStringLiteral("panes"), changed}});
    });
}

void DaemonServer::agentChanged(const DaemonSession* s) {
    agentWorkSoon();
    if (!s) return;
    const QString pane = s->paneId();
    for (auto f = m_fixes.cbegin(); f != m_fixes.cend(); ++f)
        for (const FixWatch& w : f->branches)
            if (!w.pane.isEmpty() && w.pane == pane) pushFix(f.key(), w.unit);
}

void DaemonServer::pushFix(const QString& root, const QString& unit) {
    if (m_shuttingDown || m_handedOver) return;  // after an upgrade, the new cortlandd says
    const QString key = root + QLatin1Char('\n') + unit;
    if (m_fixesToPush.contains(key)) return;
    m_fixesToPush.insert(key);
    QTimer::singleShot(200, this, [this, root, unit, key] {
        m_fixesToPush.remove(key);
        if (m_shuttingDown || m_handedOver) return;
        QString pane;
        if (const auto f = m_fixes.constFind(root); f != m_fixes.cend())
            for (const FixWatch& w : f->branches)
                if (w.unit == unit && !w.pane.isEmpty()) pane = w.pane;
        const QJsonObject agent = pane.isEmpty() ? QJsonObject() : fixAgentNow(findSessionByPaneId(pane));
        if (agent == m_fixPushed.value(key)) return;
        if (agent.isEmpty()) m_fixPushed.remove(key);
        else m_fixPushed.insert(key, agent);
        pushStateEvent({{QStringLiteral("kind"), QStringLiteral("queue_activity")},
                        {QStringLiteral("root"), root},
                        {QStringLiteral("unit"), unit},
                        {QStringLiteral("agent"), agent}});
    });
}

void DaemonServer::checkWaitsSave(const QString& root, const QString& id) {
    const QString qdir = queue::queueDir(root);
    auto item = queue::loadItem(qdir, id);
    if (!item) return;
    const qint64 t = nowMs();
    if (checkWaitsSkip(root, *item, t)) {
        // Not saved (a full disk): still to be taken out.
        if (!queue::saveItem(qdir, *item)) return;
        queueChanged(root);
    }
    checkWaitsRestart(root, *item, t);
}

void DaemonServer::checkWaitEnd(const GateCall& call) {
    if (!call.wait || !m_checkWaits.contains(call.wait)) return;
    if (!call.waiterItem.isEmpty()) checkWaitsSave(call.waiterRoot, call.waiterItem);
    agentChanged(m_sessions.value(m_checkWaits.take(call.wait).sid, nullptr));
}

// ---- What the timeline says of the checks that run ----

void DaemonServer::ownRunBegin(GateCall& call, qint64 sinceMs) {
    if (!call.own || call.ownRun) return;
    const DaemonSession* s = findSessionByPaneId(call.pane);
    if (!s) return;
    call.ownRun = ++m_ownRunNext;
    m_ownRuns.insert(call.ownRun, {call.waiterRoot, call.waiterItem, call.waiterTask, call.waiterId, s->id, sinceMs, call.alive});
    ownRunSay(call.waiterRoot, call.waiterItem, s->id);
}

void DaemonServer::ownRunEnd(const GateCall& call) {
    if (!m_ownRuns.contains(call.ownRun)) return;
    const OwnRun run = m_ownRuns.take(call.ownRun);
    ownRunSay(run.root, run.item, run.sid);
}

void DaemonServer::ownRunSay(const QString& root, const QString& item, const QString& sid) {
    if (m_shuttingDown || m_handedOver) return;  // after an upgrade, the new cortlandd says
    agentChanged(m_sessions.value(sid, nullptr));
    if (item.isEmpty()) return;
    pushDoing(sid, root, item);
    queueChanged(root);
}

bool DaemonServer::ownRunLive(const OwnRun& run) const {
    const DaemonSession* s = m_sessions.value(run.sid, nullptr);
    return s && !s->exited && (!run.alive || run.alive());
}

DaemonServer::ChecksNow DaemonServer::checksNow(const QString& root) const {
    ChecksNow now;
    now.doing = queueDoing(root);
    for (const CheckWait& w : m_checkWaits)
        if (w.root == root && !w.item.isEmpty() && (!w.alive || w.alive()) && (!now.waits.contains(w.item) || w.sinceMs < now.waits.value(w.item)))
            now.waits.insert(w.item, w.sinceMs);
    for (const OwnRun& r : m_ownRuns) {
        if (r.item.isEmpty()) continue;
        const QString key = ChecksNow::key(r.task, r.worker);
        if (r.root == root && ownRunLive(r) && (!now.runs.contains(key) || r.sinceMs < now.runs.value(key)))
            now.runs.insert(key, r.sinceMs);
    }
    for (const DaemonSession* s : m_sessions) {
        QString of;
        if (!ownsChecks(s) || workedItem(s, &of).isEmpty() || of != root) continue;
        const taskboard::Worker* w = nullptr;
        const taskboard::Task* t = taskOfWorkerConst(s->paneId(), &w);
        // A window from before cortlandd ran them says nothing of theirs.
        if (const QJsonObject p = m_verify->progress(s->repoRoot()); !p.isEmpty()) now.progress.insert(ChecksNow::key(t->id, w->id), p);
    }
    return now;
}

void DaemonServer::ChecksNow::fill(queue::TimelineLive& live, const queue::Item& it) const {
    const QString mine = key(it.task, it.workerId);
    if (it.state == queue::State::Running) {
        live.ownWaitMs = waits.value(it.id);
        live.ownRunMs = runs.value(mine);
        live.doing = doing.value(it.id);
        live.doingOnRow = agentactivity::forRows(live.doing);
    }
    if (live.ownRunMs || (it.state == queue::State::Checking && !live.waitsForSlot && !live.waitsForWindow))
        live.progress = progress.value(mine);
}

void DaemonServer::checksProgressed() {
    if (m_shuttingDown || m_handedOver) return;  // after an upgrade, the new cortlandd says
    QSet<QString> roots;
    for (DaemonSession* s : std::as_const(m_sessions)) {
        QString root;
        if (!ownsChecks(s) || workedItem(s, &root).isEmpty()) continue;
        const QJsonObject p = m_verify->progress(s->repoRoot());
        if (p == s->progressPushed) continue;
        s->progressPushed = p;
        roots.insert(root);
    }
    for (const QString& root : std::as_const(roots)) queueChanged(root);
}

void DaemonServer::checkWaitsLook() {
    const qint64 t = nowMs();
    QList<quint64> gone;
    for (auto it = m_checkWaits.begin(); it != m_checkWaits.end(); ++it) {
        if (!it->alive || it->alive()) it->seenMs = t;
        else gone << it.key();
    }
    for (quint64 id : std::as_const(gone)) {
        const auto w = m_checkWaits.constFind(id);
        if (w == m_checkWaits.cend()) continue;  // went with another of its item's
        const QString root = w->root, item = w->item, sid = w->sid;
        if (!item.isEmpty()) checkWaitsSave(root, item);
        m_checkWaits.remove(id);
        agentChanged(m_sessions.value(sid, nullptr));
    }
}

bool DaemonServer::queueApply(const QString& root, queue::Item& item, queue::Event event, QString* error,
                              const QString& reason) {
    const qint64 t = nowMs();
    queue::Item next = item;
    checkWaitsSkip(root, next, t);
    if (!queue::apply(next, event, error, reason, QDateTime::fromMSecsSinceEpoch(t, QTimeZone::UTC))) return false;
    item = next;
    checkWaitsRestart(root, item, t);
    return true;
}

void DaemonServer::gateArm() {
    if (!m_gateClock) {
        m_gateClock = new QTimer(this);
        m_gateClock->setSingleShot(true);
        connect(m_gateClock, &QTimer::timeout, this, [this] { gateExpire(); });
    }
    const qint64 at = m_gate.nextDeadline();
    if (at < 0) {
        m_gateClock->stop();
        return;
    }
    m_gateClock->start(int(qBound<qint64>(0, at - nowMs() + 5, 24LL * 3600 * 1000)));
}

void DaemonServer::gateCancelItem(const QString& queueRoot, const QString& item) {
    QList<quint64> empty;
    for (auto it = m_gateTickets.begin(); it != m_gateTickets.end(); ++it) {
        const qsizetype before = it->calls.size();
        it->calls.erase(std::remove_if(it->calls.begin(), it->calls.end(),
                                       [&](const GateCall& c) { return c.item == item && c.queueRoot == queueRoot; }),
                        it->calls.end());
        if (it->calls.size() != before && it->calls.isEmpty() && it->running == 0) empty << it.key();
    }
    for (quint64 id : std::as_const(empty)) {
        m_gateTickets.remove(id);
        gateGranted(m_gate.leave(id, nowMs()));
    }
    gateArm();
}

QSet<QString> DaemonServer::gateWaitingItems(const QString& queueRoot) const {
    QSet<QString> out;
    for (auto it = m_gateTickets.cbegin(); it != m_gateTickets.cend(); ++it) {
        if (it->started) continue;
        for (const GateCall& c : it->calls)
            if (!c.item.isEmpty() && c.queueRoot == queueRoot) out.insert(c.item);
    }
    if (const auto q = m_queues.constFind(queueRoot); q != m_queues.cend())
        for (auto it = q->windowWaiting.cbegin(); it != q->windowWaiting.cend(); ++it) out.insert(it.key());
    return out;
}

QHash<QString, QString> DaemonServer::gateWaitReasons(const QString& queueRoot) const {
    QHash<QString, QString> out;
    const qint64 t = nowMs();
    for (auto it = m_gateTickets.cbegin(); it != m_gateTickets.cend(); ++it) {
        if (it->started) continue;
        const QString why = m_gate.reason(it.key(), t);
        for (const GateCall& c : it->calls)
            if (!c.item.isEmpty() && c.queueRoot == queueRoot) out.insert(c.item, why);
    }
    if (const auto q = m_queues.constFind(queueRoot); q != m_queues.cend())
        for (auto it = q->windowWaiting.cbegin(); it != q->windowWaiting.cend(); ++it)
            out.insert(it.key(), QStringLiteral("no Cortland window is open to run its checks"));
    return out;
}

QJsonObject DaemonServer::gateStatus(const QString& queueRoot) const {
    const QString repo = queue::repositoryIdentity(queueRoot);
    const queue::CheckGate::Stats st = m_gate.stats(repo);
    const qint64 t = nowMs();
    QJsonArray tickets;
    for (const queue::CheckGate::Ticket& tk : m_gate.tickets(repo)) {
        QJsonObject o{{QStringLiteral("label"), tk.label},
                      {QStringLiteral("worktree"), tk.worktree},
                      {QStringLiteral("state"), tk.granted() ? QStringLiteral("running") : QStringLiteral("waiting")},
                      {QStringLiteral("waited_ms"), (tk.granted() ? tk.grantedMs : t) - tk.askedMs}};
        if (!tk.granted()) {
            o[QStringLiteral("position")] = m_gate.position(tk.id);
            o[QStringLiteral("reason")] = m_gate.reason(tk.id, t);
        }
        tickets << o;
    }
    return {{QStringLiteral("repo"), repo},
            {QStringLiteral("limit"), m_gate.limit()},
            {QStringLiteral("check_wait_secs"), m_gate.maxWaitMs() / 1000},
            {QStringLiteral("active"), st.active},
            {QStringLiteral("waiting"), st.waiting},
            {QStringLiteral("peak"), st.peak},
            {QStringLiteral("granted"), st.granted},
            {QStringLiteral("expired"), st.expired},
            {QStringLiteral("cancelled"), st.cancelled},
            {QStringLiteral("total_wait_ms"), st.totalWaitMs},
            {QStringLiteral("longest_wait_ms"), st.longestWaitMs},
            {QStringLiteral("tickets"), tickets}};
}

// --- One integration operation per branch -----------------------------------------

namespace {
QString refKey(const QString& root, const QString& branch) {
    return queue::repositoryIdentity(root) + QLatin1Char('\n') + branch;
}
}  // namespace

void DaemonServer::refEnter(const QString& root, const QString& branch, const QString& label, std::function<bool()> alive,
                            std::function<void(const RefHeld&, const QString&)> go) {
    // A ticket each: two requests never share one, as checks of one worktree do.
    const queue::CheckGate::Enter e = m_refGate.enter(refKey(root, branch), QString::number(++m_refAsked), label, false, nowMs());
    m_refWaiters.insert(e.ticket, {std::move(alive), std::move(go)});
    if (e.granted) return refGranted({e.ticket});
    qInfo("cortlandd: %s waits: another operation on %s is going on", qPrintable(label), qPrintable(branch));
    refArm();
}

void DaemonServer::refGranted(const QList<quint64>& tickets) {
    // Later, never inside the caller: that may be a hold's destructor.
    for (quint64 id : tickets) {
        QTimer::singleShot(0, this, [this, id] {
            const auto tk = m_refGate.ticket(id);
            if (!tk) return;
            const RefWaiter w = m_refWaiters.take(id);
            const RefHeld held(new RefHold{this, id, tk->repo.section(QLatin1Char('\n'), 1)});
            if (w.go && (!w.alive || w.alive())) w.go(held, {});
        });
    }
}

void DaemonServer::refLeave(quint64 ticket) {
    refGranted(m_refGate.leave(ticket, nowMs()));
    refArm();
}

void DaemonServer::refArm() {
    if (!m_refClock) {
        m_refClock = new QTimer(this);
        m_refClock->setSingleShot(true);
        connect(m_refClock, &QTimer::timeout, this, [this] {
            QList<quint64> expired;
            const QList<quint64> granted = m_refGate.expire(nowMs(), &expired);
            for (quint64 id : std::as_const(expired)) {
                const RefWaiter w = m_refWaiters.take(id);
                if (w.go && (!w.alive || w.alive()))
                    w.go({}, QStringLiteral("Another operation on the same branch is still going on: nothing was done. "
                                            "Try again once it's finished."));
            }
            refGranted(granted);
            refArm();
        });
    }
    const qint64 at = m_refGate.nextDeadline();
    if (at < 0) return m_refClock->stop();
    m_refClock->start(int(qBound<qint64>(0, at - nowMs() + 5, 24LL * 3600 * 1000)));
}

QJsonArray DaemonServer::refStatus(const QString& root) const {
    const QString prefix = refKey(root, {});
    QJsonArray out;
    for (const QString& key : m_refGate.repos()) {
        if (!key.startsWith(prefix)) continue;
        for (const queue::CheckGate::Ticket& tk : m_refGate.tickets(key))
            out << QJsonObject{{QStringLiteral("branch"), key.mid(prefix.size())},
                               {QStringLiteral("label"), tk.label},
                               {QStringLiteral("state"), tk.granted() ? QStringLiteral("running") : QStringLiteral("waiting")},
                               {QStringLiteral("waited_ms"), (tk.granted() ? tk.grantedMs : nowMs()) - tk.askedMs}};
    }
    return out;
}

}  // namespace cortlandd
