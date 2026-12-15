#include "riskcenter.h"

#include <QFileInfo>
#include <QJsonArray>
#include <QLocale>
#include <QTimer>

RiskCenter::RiskCenter(QObject* parent, const QString& ignorePath) : QObject(parent), m_alarm(nullptr, ignorePath) {
    connect(&m_alarm, &RiskAlarm::changed, this, [this](const QString& paneId) {
        push(paneId);
        bump();
    });
}

void RiskCenter::setEnvironment(const Environment& e) {
    m_env = e;
    m_alarm.setUsesStore(!e.remote);
}

void RiskCenter::bump() {
    ++m_revision;
    emit changed();
}

void RiskCenter::push(const QString& paneId) {
    if (!m_alarm.enabled() || !m_env.scansHere || !m_env.scansHere(paneId)) return;
    const QString session = m_env.sessionOf ? m_env.sessionOf(paneId) : QString();
    if (session.isEmpty()) return;
    send({{"kind", "risk_warnings"}, {"sessionId", session}, {"paneId", paneId}, {"risk", m_alarm.save(paneId)}});
}

void RiskCenter::turnScanned(const QString& paneId, const risk::TurnScan& scan) {
    if (m_env.scansHere && m_env.scansHere(paneId)) m_alarm.turnEnded(paneId, scan);
}

void RiskCenter::turnStarted(const QString& paneId, const QJsonObject& turn) {
    if (turn.isEmpty() || !m_env.scansHere || !m_env.scansHere(paneId)) return;
    const QString session = m_env.sessionOf ? m_env.sessionOf(paneId) : QString();
    if (!session.isEmpty()) send({{"kind", "risk_turn"}, {"sessionId", session}, {"turn", turn}});
}

void RiskCenter::paneClosed(const QString& paneId) {
    // cortlandd keeps them for as long as it keeps the session.
    if (!m_alarm.knows(paneId)) return;
    m_alarm.forget(paneId);
    bump();
}

void RiskCenter::applySnapshot(const QJsonObject& snapshot) {
    const QJsonObject sessions = snapshot.value("sessions").toObject();
    QSet<QString> listed;
    for (const QJsonValue& v : sessions) {
        const QJsonObject s = v.toObject();
        const QString pane = s.value("paneId").toString();
        if (pane.isEmpty()) continue;
        listed.insert(pane);
        const bool here = m_env.scansHere && m_env.scansHere(pane);
        // Attached again: what this window found meanwhile is newer.
        if (here && m_alarm.knows(pane)) push(pane);
        else if (s.contains("risk")) m_alarm.restore(pane, s.value("risk").toObject());
        else m_alarm.forget(pane);
    }
    for (const QString& pane : m_alarm.keys())
        if (!listed.contains(pane) && !(m_env.scansHere && m_env.scansHere(pane))) m_alarm.forget(pane);
    bump();
}

bool RiskCenter::applyStateEvent(const QJsonObject& event) {
    const QString kind = event.value("kind").toString();
    if (kind == QLatin1String("risk_warnings")) {
        const QString pane = event.value("paneId").toString();
        const QJsonObject risk = event.value("risk").toObject();
        // This window knows best about a pane it scans, but cortlandd may have
        // been scanning its last turn as it became one.
        if (m_env.scansHere && m_env.scansHere(pane)) m_alarm.merge(pane, risk);
        else m_alarm.restore(pane, risk);
        bump();
        return true;
    }
    if (kind == QLatin1String("risk_ignores")) {
        setIgnored(event);
        // Panes cortlandd doesn't have.
        m_alarm.refilter();
        return true;
    }
    if (kind == QLatin1String("risk_answer")) {
        const int request = event.value("request").toInt();
        const QString error = event.value("error").toString();
        // A pane whose program ended: cortlandd has let go of its session, and
        // only this window still knows the warning.
        if (const Pending p = m_pending.value(request);
            !error.isEmpty() && !p.paneId.isEmpty() && m_env.scansHere && m_env.scansHere(p.paneId)) {
            m_pending.remove(request);
            ignoreHere(p.paneId, p.id, p.scope);
        } else {
            answered(request, error);
        }
        return true;
    }
    if (kind == QLatin1String("session_closed")) {
        // A pane here goes when it's closed; this is a headless session's end.
        const QString pane = event.value("paneId").toString();
        if (!(m_env.scansHere && m_env.scansHere(pane))) paneClosed(pane);
    }
    return false;
}

void RiskCenter::disconnected() {
    for (int request : m_pending.keys()) answered(request, tr("Lost the connection to cortlandd, so it may not have been saved."));
}

QVariantMap RiskCenter::summary(const QString& paneId) const {
    const QList<risk::Warning> shown = m_alarm.shown(paneId);
    if (shown.isEmpty()) return {};
    const bool counts = std::any_of(shown.begin(), shown.end(), [](const risk::Warning& w) {
        return risk::countsAsNeedingYou(w.finding.category);
    });
    return {{"text", shown.first().finding.message}, {"more", int(shown.size()) - 1}, {"counts", counts}};
}

QVariantList RiskCenter::warnings(const QString& paneId) const {
    QVariantList out;
    for (const risk::Warning& w : m_alarm.shown(paneId)) {
        const QString& path = w.finding.path;
        // The changes pane shows files in the checkout, on this machine.
        const bool showsChange = !m_env.remote && !path.startsWith(QLatin1String(".git/")) && !path.startsWith('/');
        const QString full = path.startsWith('/') ? path : w.root + '/' + path;
        // The line number only, never its text (riskscan.h's Finding).
        const int line = std::max(0, w.finding.line);
        out << QVariantMap{{"id", w.finding.fingerprint},
                           {"message", w.finding.message},
                           {"path", full},
                           {"location", line > 0 ? full + ':' + QString::number(line) : full},
                           {"file", path},
                           {"line", line},
                           {"root", w.root},
                           {"counts", risk::countsAsNeedingYou(w.finding.category)},
                           {"showsChange", showsChange},
                           {"lastTurn", m_alarm.fromLastTurn(paneId, w)}};
    }
    return out;
}

void RiskCenter::ignore(const QString& paneId, const QString& id, const QString& scope) {
    const QString session = m_env.sessionOf ? m_env.sessionOf(paneId) : QString();
    const int request = m_nextRequest++;
    if (!session.isEmpty()
        && send({{"kind", "risk_ignore"}, {"request", request}, {"sessionId", session}, {"id", id}, {"scope", scope}})) {
        m_pending.insert(request, {paneId, id, scope});
        QTimer::singleShot(kAnswerTimeoutMs, this, [this, request] { answered(request, tr("cortlandd didn't answer, so it may not have been saved.")); });
        return;
    }
    ignoreHere(paneId, id, scope);
}

void RiskCenter::ignoreHere(const QString& paneId, const QString& id, const QString& scope) {
    risk::Scope s = risk::Scope::Warning;
    QString error;
    if (m_env.remote) error = tr("The remote host isn't connected.");
    else if (risk::scopeFromName(scope, s) && m_alarm.ignore(paneId, id, s, &error)) send({{"kind", "risk_ignores_changed"}});
    emit ignoreDone(paneId, error);
    if (error.isEmpty()) refreshIgnored();
}

void RiskCenter::answered(int request, const QString& error) {
    const auto it = m_pending.constFind(request);
    if (it == m_pending.cend()) return;
    const QString pane = it->paneId;
    m_pending.erase(it);
    if (!pane.isEmpty()) {
        emit ignoreDone(pane, error);
    } else if (!error.isEmpty()) {
        m_ignoredError = error;
        emit ignoredChanged();
    }
}

void RiskCenter::recheck(const QString& paneId) {
    if (m_env.scansHere && m_env.scansHere(paneId)) m_alarm.recheck(paneId);
    else if (const QString session = m_env.sessionOf ? m_env.sessionOf(paneId) : QString(); !session.isEmpty())
        send({{"kind", "risk_recheck"}, {"sessionId", session}});
}

void RiskCenter::recheckAll() {
    for (const QString& pane : m_alarm.keys())
        if (!m_alarm.shown(pane).isEmpty()) recheck(pane);
}

void RiskCenter::refreshIgnored() {
    // Answered with a risk_ignores event.
    if (send({{"kind", "risk_ignores"}})) return;
    if (m_env.remote) setIgnored({}, tr("The remote host isn't connected, or its cortlandd is older."));
    else setIgnored(m_alarm.ignores());
}

void RiskCenter::removeIgnored(const QString& repository, const QString& id) {
    const int request = m_nextRequest++;
    if (send({{"kind", "risk_unignore"}, {"request", request}, {"repository", repository}, {"id", id}})) {
        m_pending.insert(request, {});
        QTimer::singleShot(kAnswerTimeoutMs, this, [this, request] { answered(request, tr("cortlandd didn't answer, so it may not have been saved.")); });
        return;
    }
    QString error;
    if (m_env.remote) error = tr("The remote host isn't connected.");
    else m_alarm.removeIgnore(repository, id, &error);
    if (error.isEmpty()) {
        refreshIgnored();
    } else {
        m_ignoredError = error;
        emit ignoredChanged();
    }
}

void RiskCenter::setIgnored(const QJsonObject& list, const QString& error) {
    m_ignored.clear();
    for (const QJsonValue& v : list.value("ignores").toArray()) {
        const QJsonObject o = v.toObject();
        const QString repository = o.value("repository").toString();
        m_ignored << QVariantMap{{"id", o.value("id").toString()},
                                 {"repository", repository},
                                 {"project", QFileInfo(repository).fileName()},
                                 {"label", o.value("label").toString()},
                                 {"date", QLocale().toString(QDateTime::fromString(o.value("at").toString(), Qt::ISODate).toLocalTime().date(),
                                                             QLocale::ShortFormat)}};
    }
    m_ignoredError = error.isEmpty() ? list.value("error").toString() : error;
    emit ignoredChanged();
}
