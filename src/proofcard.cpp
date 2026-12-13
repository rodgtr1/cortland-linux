#include "proofcard.h"

#include <QCoreApplication>
#include <QJsonDocument>
#include <QLocalSocket>
#include <QPointer>
#include <QRegularExpression>
#include <QTimer>
#include <QUrl>

#include <algorithm>
#include <memory>

namespace proofcard {

namespace {
QString tr(const char* text) { return QCoreApplication::translate("ProofCard", text); }
QString capitalized(QString s) {
    if (!s.isEmpty()) s[0] = s[0].toUpper();
    return s;
}
}  // namespace

Verdict verdict(const Checks& c, const Risk& risk, int unproven, bool proofSent) {
    QStringList clauses;
    const QString& s = c.state;
    const bool failed = s == QLatin1String("failed") || s == QLatin1String("fixing");
    if (s == QLatin1String("passed")) {
        clauses << (c.total > 1    ? tr("all %1 checks passed").arg(c.total)
                    : c.total == 1 ? tr("the check passed")
                                   : tr("checks passed"));
    } else if (failed) {
        clauses << (c.total > 0 && c.failed > 0 ? tr("%1 of %2 checks failed").arg(c.failed).arg(c.total)
                                                : tr("checks failed"));
    } else if (s == QLatin1String("running")) {
        clauses << tr("checks are still running");
    } else if (s == QLatin1String("approval")) {
        clauses << tr("checks wait for your approval");
    } else if (s == QLatin1String("error")) {
        clauses << tr("checks can't run");
    } else if (s == QLatin1String("stopped")) {
        clauses << tr("checks stopped");
    } else {
        clauses << tr("no checks ran");
    }
    clauses << (risk.count == 0   ? tr("no risky changes found")
                : risk.count == 1 ? tr("1 risky change found")
                                  : tr("%1 risky changes found").arg(risk.count));
    if (!proofSent) clauses << tr("no proof sent");
    else if (unproven == 1) clauses << tr("1 part has no proof");
    else if (unproven > 1) clauses << tr("%1 parts have no proof").arg(unproven);

    Verdict v;
    QString lead;
    if (failed || s == QLatin1String("error")) {
        lead = tr("Doesn't work.");
        v.tone = QStringLiteral("bad");
    } else if (s == QLatin1String("running") || s == QLatin1String("approval")) {
        lead = tr("Not checked yet.");
        v.tone = QStringLiteral("warn");
    } else if (risk.count > 0 || unproven > 0 || !proofSent) {
        lead = tr("Needs a look.");
        v.tone = risk.counts ? QStringLiteral("bad") : QStringLiteral("warn");
    } else if (s == QLatin1String("passed")) {
        lead = tr("Works.");
        v.tone = QStringLiteral("good");
    } else {
        lead = tr("Looks done.");
        v.tone = QStringLiteral("neutral");
    }
    v.text = lead + QLatin1Char(' ') + capitalized(clauses.join(QStringLiteral(", "))) + QLatin1Char('.');
    return v;
}

QVariantList checklist(const proof::Proof& p) {
    QVariantList out;
    for (const proof::Part& part : p.parts) {
        const QString text = part.proof.trimmed();
        QVariantMap m{{QStringLiteral("asked"), part.asked.trimmed()},
                      {QStringLiteral("kind"), part.kind.isEmpty() ? QStringLiteral("note") : part.kind},
                      {QStringLiteral("proved"), proof::proved(part)}};
        if (proof::shoots(part)) {
            // The steps Cortland ran in a browser, and the screenshots.
            m[QStringLiteral("proof")] = text;
            m[QStringLiteral("run")] = QString();
            m[QStringLiteral("ranState")] = part.ran.state;
            m[QStringLiteral("status")] = proof::ranText(part);
            QStringList steps;
            for (const proof::Step& step : part.steps) steps << proof::stepText(step);
            m[QStringLiteral("steps")] = steps;
            QVariantList shots;
            for (const proof::Shot& shot : part.ran.shots)
                shots << QVariantMap{{QStringLiteral("label"), shot.label},
                                     {QStringLiteral("source"), QUrl::fromLocalFile(shot.path).toString()},
                                     {QStringLiteral("failure"), shot.failure}};
            m[QStringLiteral("shots")] = shots;
            const QString& st = part.ran.state;
            m[QStringLiteral("error")] = st == QLatin1String("failed") || st == QLatin1String("error") ||
                                                 st == QLatin1String("skipped")
                                             ? part.ran.note
                                             : QString();
            m[QStringLiteral("failedStep")] = part.ran.failedStep;
            m[QStringLiteral("output")] = part.ran.output;
            m[QStringLiteral("outputLines")] =
                part.ran.output.isEmpty() ? 0 : int(part.ran.output.count(QLatin1Char('\n'))) + 1;
        } else if (proof::runs(part)) {
            // What Cortland ran, and what came of it; the agent's own words,
            // if any, above it.
            m[QStringLiteral("proof")] = text;
            m[QStringLiteral("run")] = part.run;
            m[QStringLiteral("ranState")] = part.ran.state;
            m[QStringLiteral("status")] = proof::ranText(part);
            m[QStringLiteral("exitCode")] = part.ran.exitCode;
            m[QStringLiteral("output")] = part.ran.output;
            m[QStringLiteral("outputLines")] =
                part.ran.output.isEmpty() ? 0 : int(part.ran.output.count(QLatin1Char('\n'))) + 1;
        } else {
            m[QStringLiteral("proof")] = text.isEmpty() ? tr("No proof") : text;
            m[QStringLiteral("run")] = QString();
        }
        out << m;
    }
    return out;
}

int unproven(const proof::Proof& p) {
    return int(std::count_if(p.parts.cbegin(), p.parts.cend(),
                             [](const proof::Part& part) { return !proof::proved(part); }));
}

QString sendBackText(const QString& note, const proof::Proof& p) {
    QStringList lines{tr("Sent back from the proof card:"), note.trimmed()};
    QStringList missing;
    for (const proof::Part& part : p.parts)
        if (proof::shoots(part) && !proof::proved(part))
            missing << QStringLiteral("- %1 (screenshots: %2)").arg(part.asked.simplified(), proof::ranText(part));
        else if (proof::runs(part) && !proof::proved(part))
            missing << QStringLiteral("- %1 ($ %2: %3)").arg(part.asked.simplified(), part.run.simplified(),
                                                            proof::ranText(part));
        else if (!proof::proved(part)) missing << QStringLiteral("- ") + part.asked.simplified();
    if (!missing.isEmpty()) lines << QString() << tr("No proof yet for:") << missing;
    lines << QString() << tr("Fix it, then send proof again with cortland-ctl proof.");
    return lines.join(QLatin1Char('\n'));
}

QString mergeWayName(MergeWay way) {
    switch (way) {
    case MergeWay::Accept: return QStringLiteral("accept");
    case MergeWay::Worktree: return QStringLiteral("worktree");
    case MergeWay::Queue: return QStringLiteral("queue");
    case MergeWay::None: break;
    }
    return QStringLiteral("none");
}

MergeWay mergeWay(bool queueItem, bool worker, bool linkedWorktree, const QString& branch) {
    if (queueItem) return MergeWay::Queue;
    if (linkedWorktree && !branch.isEmpty()) return MergeWay::Worktree;
    return worker ? MergeWay::Accept : MergeWay::None;
}

QString queueItemOf(const QString& taskTitle) {
    static const QRegularExpression re(QStringLiteral("^Queue (q[0-9a-z]+):"));
    const auto m = re.match(taskTitle);
    return m.hasMatch() ? m.captured(1) : QString();
}

QString queueRootOf(const QString& leadPane) {
    return leadPane.startsWith(QLatin1String("queue:")) ? leadPane.mid(6) : QString();
}

}  // namespace proofcard

// --- the card ------------------------------------------------------------------------

using namespace proofcard;

void ProofCard::show(const QString& paneId) {
    if (paneId.isEmpty()) return;
    if (paneId != m_paneId) {
        stopTry();
        m_message.clear();
        m_messageKind.clear();
        m_awaitingMerge = false;
        m_busy = false;
    }
    m_paneId = paneId;
    m_stale = false;
    const QVariantMap row = m_env.row ? m_env.row(paneId) : QVariantMap();
    load(row);
    emit changed();
}

void ProofCard::close() {
    if (m_paneId.isEmpty()) return;
    stopTry();
    m_paneId.clear();
    m_awaitingMerge = false;
    m_busy = false;
    m_message.clear();
    m_messageKind.clear();
    emit changed();
}

void ProofCard::refresh() {
    if (m_paneId.isEmpty()) return;
    const QVariantMap row = m_env.row ? m_env.row(m_paneId) : QVariantMap();
    if (row.value(QStringLiteral("proofLevel")).toString().isEmpty()) {
        // The proof went (a new turn began, or the row closed): keep what was
        // shown, and say so.
        if (!m_stale) {
            m_stale = true;
            emit changed();
        }
        return;
    }
    m_stale = false;
    load(row);
    emit changed();
}

void ProofCard::load(const QVariantMap& row) {
    if (row.value(QStringLiteral("proofLevel")).toString().isEmpty()) {
        m_stale = true;
        return;
    }
    m_proof = proof::stored(QJsonObject::fromVariantMap(row.value(QStringLiteral("proof")).toMap()));
    m_title = row.value(QStringLiteral("proofTitle")).toString();
    if (m_title.isEmpty()) m_title = proof::cardTitle(!m_proof.summary.isEmpty());
    m_agent = row.value(QStringLiteral("title")).toString();
    m_why = row.value(QStringLiteral("proofWhy")).toString();
    m_root = row.value(QStringLiteral("proofRoot")).toString();
    m_worker = row.value(QStringLiteral("worker")).toString();
    const QString lead = row.value(QStringLiteral("parentPane")).toString();
    m_queueRoot = queueRootOf(lead);
    m_queueItem = m_queueRoot.isEmpty() ? QString() : queueItemOf(row.value(QStringLiteral("taskTitle")).toString());

    Checks checks = m_env.checks ? m_env.checks(m_paneId, row) : Checks{};
    if (checks.state.isEmpty()) checks.state = row.value(QStringLiteral("checks")).toString();
    m_checksText = row.value(QStringLiteral("checksText")).toString();
    Risk risk;
    if (!row.value(QStringLiteral("risk")).toString().isEmpty()) {
        risk.count = std::max(1, row.value(QStringLiteral("riskCount")).toInt());
        risk.counts = row.value(QStringLiteral("riskCounts")).toBool();
    }
    m_risk = row.value(QStringLiteral("risk")).toString();
    m_verdict = proofcard::verdict(checks, risk, proofcard::unproven(m_proof), !m_proof.summary.isEmpty());

    bool linked = false;
    m_branch.clear();
    if (m_queueItem.isEmpty() && m_env.head && !m_root.isEmpty()) m_env.head(m_root, &linked, &m_branch);
    m_way = proofcard::mergeWay(!m_queueItem.isEmpty(), !m_worker.isEmpty(), linked, m_branch);
}

QString ProofCard::mergeLabel() const {
    return m_way == MergeWay::Queue ? tr("Accept") : tr("Merge it");
}

QString ProofCard::mergeHint() const {
    switch (m_way) {
    case MergeWay::Queue: return tr("Accepts queue item %1. The queue never merges; its branch stays.").arg(m_queueItem);
    case MergeWay::Worktree:
        return m_worker.isEmpty() ? tr("Merges '%1' into the main checkout's branch.").arg(m_branch)
                                  : tr("Merges '%1' into the main checkout's branch, then accepts %2.")
                                        .arg(m_branch, m_worker);
    case MergeWay::Accept: return tr("Accepts %1's work; it's in the main checkout, so there's nothing to merge.").arg(m_worker);
    case MergeWay::None: break;
    }
    return tr("Nothing to merge: this agent works in the main checkout.");
}

bool ProofCard::canTry() const {
    return !m_stale && !m_paneId.isEmpty() && trySet() && m_tryState != QLatin1String("starting");
}

QString ProofCard::tryHint() const {
    if (!trySet()) return tr("To try the site, set [proof] serve and url in .cortland/verify.toml.");
    if (m_tryState == QLatin1String("running"))
        return tr("The site runs at %1 until you close this card.").arg(m_tryUrl);
    return tr("Try it starts the site in the agent's checkout and opens %1 in your browser; it stops when you "
              "close this card.")
        .arg(m_proof.site);
}

void ProofCard::tryIt() {
    if (!canTry() || !m_env.request) return;
    // Already up: open it again.
    if (m_tryState == QLatin1String("running") && m_tryPane == m_paneId) {
        if (m_env.openUrl) m_env.openUrl(QUrl(m_tryUrl));
        return;
    }
    m_tryState = QStringLiteral("starting");
    m_tryPane = m_paneId;
    m_message.clear();
    emit changed();
    const QString pane = m_paneId;
    QPointer<ProofCard> self(this);
    m_env.request({{"action", "task_proof_try"}, {"pane_id", pane}},
                  [self, pane](bool ok, const QJsonObject& result, const QString& error) {
                      if (!self || self->m_tryPane != pane || self->m_tryState != QLatin1String("starting")) return;
                      if (!ok) {
                          self->m_tryState.clear();
                          self->m_tryPane.clear();
                          self->say(tr("Couldn't start the site: %1").arg(error), QStringLiteral("error"));
                          return;
                      }
                      self->m_tryState = QStringLiteral("running");
                      self->m_tryUrl = result.value(QStringLiteral("url")).toString();
                      if (self->m_env.openUrl) self->m_env.openUrl(QUrl(self->m_tryUrl));
                      self->say(tr("Opened %1. The site stops when you close this card.").arg(self->m_tryUrl),
                                QStringLiteral("ok"));
                  });
}

void ProofCard::stopTry() {
    if (m_tryState.isEmpty() || m_tryPane.isEmpty()) return;
    const QJsonObject r{{"action", "task_proof_try"}, {"pane_id", m_tryPane}, {"stop", true}};
    m_tryState.clear();
    m_tryPane.clear();
    m_tryUrl.clear();
    if (m_env.request) m_env.request(r, [](bool, const QJsonObject&, const QString&) {});
    emit changed();
}

void ProofCard::stopTryNow() {
    if (m_tryState.isEmpty() || m_tryPane.isEmpty()) return;
    const QJsonObject r{{"action", "task_proof_try"}, {"pane_id", m_tryPane}, {"stop", true}};
    m_tryState.clear();
    m_tryPane.clear();
    m_tryUrl.clear();
    if (m_env.requestNow) m_env.requestNow(r);
}

void ProofCard::say(const QString& text, const QString& kind) {
    m_message = text;
    m_messageKind = kind;
    emit changed();
}

void ProofCard::merge() {
    if (m_paneId.isEmpty() || m_stale || m_busy) return;
    switch (m_way) {
    case MergeWay::None: return;
    case MergeWay::Worktree:
        m_awaitingMerge = true;
        emit mergeWorktree(m_root, m_branch);
        return;
    case MergeWay::Accept:
    case MergeWay::Queue: accept(QString()); return;
    }
}

void ProofCard::worktreeMerged(const QString& path) {
    if (!m_awaitingMerge || path != m_root) return;
    m_awaitingMerge = false;
    if (m_worker.isEmpty()) say(tr("Merged '%1'.").arg(m_branch), QStringLiteral("ok"));
    else accept(tr("Merged '%1' from the proof card.").arg(m_branch));
}

void ProofCard::accept(const QString& note) {
    if (!m_env.request) return;
    QJsonObject r;
    if (m_way == MergeWay::Queue)
        r = {{"action", "queue_accept"}, {"id", m_queueItem}, {"cwd", m_queueRoot}};
    else
        r = {{"action", "task_accept"}, {"pane_id", m_paneId}, {"text", note}};
    m_busy = true;
    emit changed();
    const QString pane = m_paneId;
    const bool queue = m_way == MergeWay::Queue;
    const QString item = m_queueItem, worker = m_worker, branch = m_branch;
    const bool merged = !note.isEmpty();
    QPointer<ProofCard> self(this);
    m_env.request(r, [self, pane, queue, item, worker, branch, merged](bool ok, const QJsonObject&, const QString& error) {
        if (!self || self->m_paneId != pane) return;
        self->m_busy = false;
        if (!ok) self->say(tr("Couldn't accept it: %1").arg(error), QStringLiteral("error"));
        else if (queue) self->say(tr("Accepted %1.").arg(item), QStringLiteral("ok"));
        else if (merged) self->say(tr("Merged '%1' and accepted %2.").arg(branch, worker), QStringLiteral("ok"));
        else self->say(tr("Accepted %1.").arg(worker), QStringLiteral("ok"));
    });
}

bool ProofCard::sendBack(const QString& note) {
    if (m_paneId.isEmpty() || m_stale || m_busy || note.trimmed().isEmpty()) return false;
    const QString text = sendBackText(note, m_proof);
    if (m_way == MergeWay::Queue) {
        // The queue's own send-back, so its state stays right: it types the
        // feedback into the worker and logs it.
        if (!m_env.request) return false;
        m_busy = true;
        emit changed();
        const QString pane = m_paneId, item = m_queueItem;
        QPointer<ProofCard> self(this);
        m_env.request({{"action", "queue_send_back"}, {"id", m_queueItem}, {"text", text}, {"cwd", m_queueRoot}},
                      [self, pane, item](bool ok, const QJsonObject&, const QString& error) {
                          if (!self || self->m_paneId != pane) return;
                          self->m_busy = false;
                          if (ok) self->say(tr("Sent %1 back.").arg(item), QStringLiteral("ok"));
                          else self->say(tr("Couldn't send it back: %1").arg(error), QStringLiteral("error"));
                      });
        return true;
    }
    // As review comments and check failures go: pasted to the agent's pane.
    if (m_env.sendToAgent && m_env.sendToAgent(m_paneId, text)) {
        say(tr("Sent back to %1.").arg(m_agent.isEmpty() ? tr("the agent") : m_agent), QStringLiteral("ok"));
        return true;
    }
    // No pane here (a headless worker): cortlandd delivers it.
    if (!m_env.request) {
        say(tr("Couldn't send it back: the agent isn't running here."), QStringLiteral("error"));
        return false;
    }
    m_busy = true;
    emit changed();
    const QString pane = m_paneId, agent = m_agent;
    QPointer<ProofCard> self(this);
    m_env.request({{"action", "pane_message"}, {"pane_id", m_paneId}, {"text", text}},
                  [self, pane, agent](bool ok, const QJsonObject&, const QString& error) {
                      if (!self || self->m_paneId != pane) return;
                      self->m_busy = false;
                      if (ok) self->say(tr("Sent back to %1.").arg(agent.isEmpty() ? tr("the agent") : agent),
                                        QStringLiteral("ok"));
                      else self->say(tr("Couldn't send it back: %1").arg(error), QStringLiteral("error"));
                  });
    return true;
}

// --- the control socket --------------------------------------------------------------

void controlRequestNow(const QString& socketPath, const QJsonObject& request) {
    QLocalSocket sock;
    sock.connectToServer(socketPath);
    if (!sock.waitForConnected(500)) return;
    sock.write(QJsonDocument(request).toJson(QJsonDocument::Compact) + '\n');
    sock.waitForBytesWritten(500);
    sock.disconnectFromServer();
}

void controlRequest(const QString& socketPath, const QJsonObject& request, QObject* context,
                    const ProofCard::Reply& reply, int timeoutMs) {
    auto* sock = new QLocalSocket(context);
    auto* timeout = new QTimer(sock);
    auto buffer = std::make_shared<QByteArray>();
    auto over = std::make_shared<bool>(false);
    auto finish = [sock, over, reply](bool ok, const QJsonObject& result, const QString& error) {
        if (*over) return;
        *over = true;
        reply(ok, result, error);
        sock->deleteLater();
    };
    auto parse = [buffer, finish](bool closed) {
        const qsizetype nl = buffer->indexOf('\n');
        if (nl < 0 && !closed) return;
        const QByteArray line = nl < 0 ? *buffer : buffer->left(nl);
        const QJsonObject o = QJsonDocument::fromJson(line.trimmed()).object();
        if (o.isEmpty()) return finish(false, {}, QCoreApplication::translate("ProofCard", "Cortland didn't answer"));
        if (o.value(QStringLiteral("ok")).toBool()) return finish(true, o.value(QStringLiteral("result")).toObject(), {});
        finish(false, {}, o.value(QStringLiteral("error")).toString());
    };
    QObject::connect(sock, &QLocalSocket::connected, sock, [sock, request] {
        sock->write(QJsonDocument(request).toJson(QJsonDocument::Compact) + '\n');
    });
    QObject::connect(sock, &QLocalSocket::readyRead, sock, [sock, buffer, parse] {
        buffer->append(sock->readAll());
        parse(false);
    });
    QObject::connect(sock, &QLocalSocket::disconnected, sock, [parse] { parse(true); });
    QObject::connect(sock, &QLocalSocket::errorOccurred, sock, [sock, parse, finish](QLocalSocket::LocalSocketError e) {
        if (e == QLocalSocket::PeerClosedError) return parse(true);
        finish(false, {}, QCoreApplication::translate("ProofCard", "Couldn't reach Cortland: %1").arg(sock->errorString()));
    });
    timeout->setSingleShot(true);
    QObject::connect(timeout, &QTimer::timeout, sock, [finish] {
        finish(false, {}, QCoreApplication::translate("ProofCard", "Cortland didn't answer in time"));
    });
    timeout->start(timeoutMs);
    sock->connectToServer(socketPath);
}
