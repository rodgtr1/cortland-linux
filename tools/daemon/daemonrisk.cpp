// The risky change alarm in cortlandd: docs/cortlandd.md, "Risky Change Alarm".

#include "daemonserver.h"

#include "agentstate.h"
#include "config.h"
#include "riskalarm.h"
#include "turncoordinator.h"

namespace cortlandd {

void DaemonServer::initRisk() {
    m_risk = new RiskAlarm(this);
    m_turns->setScans([this](const QString& paneId) {
        const DaemonSession* s = findSessionByPaneId(paneId);
        return m_risk->enabled() && (ownsChecks(s) || scansAlone(s));
    });
    connect(m_turns, &TurnCoordinator::turnScanned, this, [this](const QString& paneId, const risk::TurnScan& scan) {
        // Its program may have ended, or a window taken it, since the turn did.
        const DaemonSession* s = findSessionByPaneId(paneId);
        if (!s) return;
        ++m_riskScans;
        if (!scan.root.isEmpty()) m_riskRoots[s->id].insert(scan.root);
        m_risk->turnEnded(s->id, scan);
    });
    // Git is run only in a checkout this daemon scanned itself: not in one that
    // only a window's risk_warnings name. A headless session's are all its own.
    m_risk->setRechecks([this](const QString& sessionId, const QString& root) {
        const DaemonSession* s = m_sessions.value(sessionId, nullptr);
        return s && (s->paneless || ownsChecks(s) || s->meta.value(QStringLiteral("headless")).toBool() || m_riskRoots.value(sessionId).contains(root));
    });
    connect(m_risk, &RiskAlarm::changed, this, [this](const QString& sessionId) { pushRisk(sessionId); });
}

bool DaemonServer::scansAlone(const DaemonSession* s) const {
    return m_risk && m_risk->enabled() && s && !s->paneless && !s->exited && !s->paneId().isEmpty() && s->attachments.isEmpty() &&
           !ownsChecks(s);
}

bool DaemonServer::keptForRisk(const DaemonSession* s) const {
    return m_risk && s->meta.value(QStringLiteral("headless")).toBool()
           && (m_turns->scanning(s->paneId()) || !m_risk->shown(s->id).isEmpty());
}

void DaemonServer::leaveTurn(const DaemonSession* s) {
    const QString pane = s->paneId();
    if (!m_turns || !m_aloneTurns.remove(pane)) return;
    QJsonObject turn = m_turns->savePane(pane);
    turn.remove(QStringLiteral("finishedFrom"));
    m_windowTurns.insert(pane, turn);
    // A turn that just ended is still scanned, and the window hears of it.
    m_turns->paneClosed(pane);
}

QJsonObject DaemonServer::turnUnderWay(const DaemonSession* s) const {
    if (s->paneless || s->exited || !s->agent || ownsChecks(s)) return {};
    const AgentStateDetector::State state = s->agent->state();
    if (state != AgentStateDetector::Working && state != AgentStateDetector::Ready) return {};
    QJsonObject turn = m_windowTurns.value(s->paneId());
    if (!turn.contains(QStringLiteral("startedAtMs"))) return {};
    turn[QStringLiteral("state")] = int(state);
    return turn;
}

QJsonObject DaemonServer::riskForTest(const QString& sessionId) const {
    QJsonArray messages;
    for (const risk::Warning& w : m_risk->shown(sessionId)) messages << w.finding.message;
    return {{QStringLiteral("shown"), messages}, {QStringLiteral("risk"), m_risk->save(sessionId)}};
}

void DaemonServer::pushRisk(const QString& sessionId, DaemonClient* except) {
    const DaemonSession* s = m_sessions.value(sessionId, nullptr);
    if (!s) return;
    pushStateEventExcept({{QStringLiteral("kind"), QStringLiteral("risk_warnings")},
                          {QStringLiteral("sessionId"), sessionId},
                          {QStringLiteral("paneId"), s->paneId()},
                          {QStringLiteral("risk"), m_risk->save(sessionId)}}, except);
}

void DaemonServer::pushRiskIgnores(DaemonClient* only) {
    QJsonObject event = m_risk->ignores();
    event[QStringLiteral("kind")] = QStringLiteral("risk_ignores");
    if (only) only->sendJson(FrameType::StateEvent, event);
    else pushStateEvent(event);
}

bool DaemonServer::handleRiskUpdate(DaemonClient* client, const QString& kind, const QJsonObject& obj) {
    if (!m_risk || !kind.startsWith(QLatin1String("risk_"))) return false;
    const QString sid = obj.value(QStringLiteral("sessionId")).toString();
    const DaemonSession* s = m_sessions.value(sid, nullptr);
    auto answer = [&](const QString& error) {
        QJsonObject event{{QStringLiteral("kind"), QStringLiteral("risk_answer")},
                          {QStringLiteral("request"), obj.value(QStringLiteral("request")).toInt()}};
        if (!error.isEmpty()) event[QStringLiteral("error")] = error;
        client->sendJson(FrameType::StateEvent, event);
    };

    if (kind == QLatin1String("risk_warnings")) {
        // What a window found in one of its panes. A session that's ours to
        // scan is ours to know about.
        if (!s || s->paneless || s->meta.value(QStringLiteral("headless")).toBool() || ownsChecks(s)) return true;
        m_risk->restore(sid, obj.value(QStringLiteral("risk")).toObject());
        pushRisk(sid, client);
    } else if (kind == QLatin1String("risk_turn")) {
        // A pane's turn began in a window: cortlandd goes on with it if the
        // window goes. Unless it's over by now.
        if (!s || s->paneless || s->exited || !s->agent || ownsChecks(s) || m_aloneTurns.contains(s->paneId())) return true;
        const AgentStateDetector::State state = s->agent->state();
        if (state != AgentStateDetector::Working && state != AgentStateDetector::Ready) return true;
        QJsonObject turn = obj.value(QStringLiteral("turn")).toObject();
        // Where it is, cortlandd sees for itself.
        turn.remove(QStringLiteral("directory"));
        turn.remove(QStringLiteral("finishedFrom"));
        turn[QStringLiteral("state")] = int(state);
        m_windowTurns.insert(s->paneId(), turn);
    } else if (kind == QLatin1String("risk_ignore")) {
        risk::Scope scope;
        QString error;
        if (!risk::scopeFromName(obj.value(QStringLiteral("scope")).toString(), scope)) error = QStringLiteral("unknown choice");
        else m_risk->ignore(sid, obj.value(QStringLiteral("id")).toString(), scope, &error);
        answer(error);
        if (error.isEmpty()) pushRiskIgnores();
    } else if (kind == QLatin1String("risk_unignore")) {
        QString error;
        m_risk->removeIgnore(obj.value(QStringLiteral("repository")).toString(), obj.value(QStringLiteral("id")).toString(), &error);
        answer(error);
        if (error.isEmpty()) pushRiskIgnores();
    } else if (kind == QLatin1String("risk_ignores")) {
        pushRiskIgnores(client);
    } else if (kind == QLatin1String("risk_ignores_changed")) {
        m_risk->refilter();
        pushRiskIgnores();
    } else if (kind == QLatin1String("risk_recheck")) {
        if (s) m_risk->recheck(sid);
    }
    return true;
}

QJsonObject DaemonServer::serializeRisk() const {
    QJsonObject out;
    if (!m_risk) return out;
    for (const QString& sid : m_risk->keys())
        if (m_sessions.contains(sid)) {
            QJsonObject o = m_risk->save(sid);
            if (const QSet<QString> roots = m_riskRoots.value(sid); !roots.isEmpty())
                o[QStringLiteral("scanned")] = QJsonArray::fromStringList(QStringList(roots.begin(), roots.end()));
            out[sid] = o;
        }
    return out;
}

void DaemonServer::restoreRisk(const QJsonObject& saved) {
    for (auto it = saved.begin(); it != saved.end(); ++it)
        if (m_risk && m_sessions.contains(it.key())) {
            const QJsonObject o = it->toObject();
            m_risk->restore(it.key(), o);
            for (const QJsonValue& v : o.value(QStringLiteral("scanned")).toArray()) m_riskRoots[it.key()].insert(v.toString());
        }
}

} // namespace cortlandd
