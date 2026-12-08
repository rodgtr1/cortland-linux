// The risky change alarm in cortlandd: docs/cortlandd.md, "Risky Change Alarm".

#include "daemonserver.h"

#include "config.h"
#include "riskalarm.h"
#include "turncoordinator.h"

namespace cortlandd {

void DaemonServer::initRisk() {
    m_risk = new RiskAlarm(this);
    m_turns->setScans([this](const QString& paneId) {
        return m_risk->enabled() && ownsChecks(findSessionByPaneId(paneId));
    });
    connect(m_turns, &TurnCoordinator::turnScanned, this, [this](const QString& paneId, const risk::TurnScan& scan) {
        // Its program may have ended, or a window taken it, since the turn did.
        const DaemonSession* s = findSessionByPaneId(paneId);
        if (!s) return;
        ++m_riskScans;
        m_risk->turnEnded(s->id, scan);
    });
    connect(m_risk, &RiskAlarm::changed, this, [this](const QString& sessionId) { pushRisk(sessionId); });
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
        if (!s || s->paneless) return true;
        m_risk->restore(sid, obj.value(QStringLiteral("risk")).toObject());
        pushRisk(sid, client);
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
        // Runs git on it: only in a checkout this daemon scanned itself.
        if (s && (s->paneless || s->exited)) m_risk->recheck(sid);
    }
    return true;
}

QJsonObject DaemonServer::serializeRisk() const {
    QJsonObject out;
    if (!m_risk) return out;
    for (const QString& sid : m_risk->keys())
        if (m_sessions.contains(sid)) out[sid] = m_risk->save(sid);
    return out;
}

void DaemonServer::restoreRisk(const QJsonObject& saved) {
    for (auto it = saved.begin(); it != saved.end(); ++it)
        if (m_risk && m_sessions.contains(it.key())) m_risk->restore(it.key(), it->toObject());
}

} // namespace cortlandd
