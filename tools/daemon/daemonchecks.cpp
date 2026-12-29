// Checks for sessions with no pane, and for queue workers wherever they are:
// what a window does for its other panes (src/main.cpp). docs/cortlandd.md,
// "Checks for Headless Workers".

#include "daemonserver.h"

#include "agentmail.h"
#include "agentstate.h"
#include "config.h"
#include "ipcserver.h"
#include "keptproof.h"
#include "panelaunch.h"
#include "ptyprocess.h"
#include "sandbox.h"
#include "turncoordinator.h"
#include "turnsnapshots.h"
#include "verify.h"
#include "worktrees.h"

#include <QDir>
#include <QFutureWatcher>
#include <QtConcurrent/QtConcurrentRun>

namespace cortlandd {

void DaemonServer::initChecks() {
    if (m_verify) return;
    m_turns = new TurnCoordinator(this);
    m_turns->setTracksRowFiles(false);
    m_verify = new VerifyModel(this);

    VerifyModel::Environment env;
    env.headless = true;
    env.globalTable = [this] { return m_config ? m_config->section(QStringLiteral("verify")) : QVariantMap{}; };
    env.panes = [this] {
        // Every session, so that code any sandboxed one wrote in a checkout
        // is run only in its sandbox.
        QList<VerifyModel::PaneInfo> out;
        for (DaemonSession* s : orderedSessions()) {
            VerifyModel::PaneInfo p;
            p.id = s->paneId();
            p.sandboxed = s->isSandboxed();
            p.sandboxRoot = s->sandboxRoot();
            if (p.sandboxed) p.sandboxArgs = checkSandboxArgs(s);
            p.directory = s->currentCwd();
            p.root = s->repoRoot();
            p.runsAgent = ownsChecks(s);
            p.label = senderLabel(p.id);
            out << p;
        }
        return out;
    };
    // As mail: typed in once an agent is there to read it, kept until then.
    env.sendToAgent = [this](const QString& paneId, const QString& text) {
        if (!ownsChecks(findSessionByPaneId(paneId))) return false;
        deliverMail(paneId, agentmail::wrap(QString(), text, {{QStringLiteral("kind"), QStringLiteral("checks")}}));
        return true;
    };
    env.bwrapPath = [] { return Sandbox::bwrapPath(); };
    env.holds = [this](const QString& paneId) {
        const taskboard::Worker* w = nullptr;
        const taskboard::Task* t = taskOfWorkerConst(paneId, &w);
        return t && w && !t->done && taskboard::atWork(*w);
    };
    // What its sessions run in (spawnHeadlessSession): a window's, whose PATH
    // has the person's tools, when one has attached.
    env.commandEnvironment = [this] { return m_windowEnv; };
    env.fingerprint = [](const QString& root) {
        const auto tree = turns::SnapshotService().writeWorkingTree(root);
        return tree.ok() ? *tree : QString();
    };
    env.inTab = [this](const QString& paneId) {
        const DaemonSession* s = findSessionByPaneId(paneId);
        return s && !s->paneless;
    };
    m_verify->setEnvironment(env);
    initProofAgain();

    connect(m_turns, &TurnCoordinator::turnFinishedWithChanges, this,
            [this](const QString& paneId, const QString& root, const QStringList&) {
                if (ownsChecks(findSessionByPaneId(paneId))) m_verify->turnFinished(paneId, root);
            });
    connect(m_turns, &TurnCoordinator::turnChecked, this, [this](const QString& paneId) {
        if (ownsChecks(findSessionByPaneId(paneId))) m_verify->releaseHeld(paneId);
        updateIdleTimer();
    });
    connect(m_verify, &VerifyModel::changed, this, &DaemonServer::updateChecks);
    connect(m_verify, &VerifyModel::changed, this, &DaemonServer::checksProgressed);
    initRisk();
}

void DaemonServer::initProofAgain() {
    ProofAgain::Environment env;
    env.stored = [this](const QString& paneId) {
        const taskboard::Worker* w = nullptr;
        return taskOfWorkerConst(paneId, &w) ? w->proof : m_paneProofs.value(paneId);
    };
    env.roots = [this](const QString& paneId) {
        QStringList out;
        if (const DaemonSession* s = findSessionByPaneId(paneId)) out << s->repoRoot() << s->currentCwd();
        for (const QJsonObject& e : std::as_const(m_keptProofs))
            if (e.value(QStringLiteral("paneId")).toString() == paneId) out << e.value(QStringLiteral("root")).toString();
        return out;
    };
    env.sameSession = [this](const QString& paneId, qint64 atMs) {
        const DaemonSession* s = findSessionByPaneId(paneId);
        return s && s->createdAtMs > 0 && s->createdAtMs <= atMs;
    };
    env.store = [this](const QString& paneId, const proof::Proof& again) {
        m_proofFiles.track(prooffiles::directory(paneId, again.at.toMSecsSinceEpoch()));
        if (keptproof::takeResults(&m_keptProofs, paneId, again)) pushKeptProofs();
        taskboard::Worker* w = nullptr;
        taskboard::Task* t = taskOfWorker(paneId, &w);
        QJsonObject* stored = t ? &w->proof : m_paneProofs.contains(paneId) ? &m_paneProofs[paneId] : nullptr;
        if (!stored) return;
        // A newer proof, or none any more: these results aren't for it.
        proof::Proof p = proof::stored(*stored);
        if (!proof::takeResults(&p, again)) return;
        *stored = proof::toJson(p);
        if (t) {
            logToTask(*t, QStringLiteral("Cortland"), taskboard::label(*w), QStringLiteral("note"), proof::againLog(p));
            return;
        }
        pushStateEvent({{QStringLiteral("kind"), QStringLiteral("proof")},
                        {QStringLiteral("paneId"), paneId},
                        {QStringLiteral("proof"), *stored}});
    };
    m_proofAgain = new ProofAgain(m_verify, env, this);
}

bool DaemonServer::ownsChecks(const DaemonSession* s) const {
    if (!m_verify || !s || s->exited || s->checksOver) return false;
    if (!s->paneless && !isQueueWorker(s)) return false;
    for (const PtyAttachment& a : s->attachments) {
        // A window from before this shows the session and checks it itself.
        const WindowAttachment* w = findWindowByTokenConst(a.windowToken);
        if (w && (!w->headlessChecks || (!s->paneless && !w->queueChecks))) return false;
    }
    return true;
}

bool DaemonServer::isQueueWorker(const DaemonSession* s) const {
    const taskboard::Task* t = s ? taskOfWorkerConst(s->paneId()) : nullptr;
    return t && !t->queueItem.isEmpty();
}

void DaemonServer::takeUpTurns() {
    for (DaemonSession* s : orderedSessions()) {
        if (s->turnsHere || !s->agent || !ownsChecks(s)) continue;
        const auto state = s->agent->state();
        const bool underWay = state == AgentStateDetector::Working || state == AgentStateDetector::Ready;
        // A turn under way whose start nobody told us counts from now.
        if (underWay && !m_aloneTurns.contains(s->paneId()) &&
            !m_windowTurns.value(s->paneId()).contains(QStringLiteral("startedAtMs"))) {
            m_windowTurns.remove(s->paneId());
            feedTurn(s);
        } else {
            takeUpTurn(s);
        }
    }
}

void DaemonServer::takeUpTurn(DaemonSession* s) {
    s->turnsHere = true;
    const QJsonObject turn = m_windowTurns.take(s->paneId());
    if (m_aloneTurns.remove(s->paneId())) return;  // m_turns has it
    if (!turn.isEmpty()) m_turns->restorePane(s->paneId(), turn);
}

void DaemonServer::feedTurn(DaemonSession* s) {
    if (!s || !s->agent || s->exited) return;
    const QString pane = s->paneId();
    const auto state = turns::AgentState(int(s->agent->state()));
    const bool owned = ownsChecks(s);
    const bool alone = !owned && scansAlone(s);
    if (owned && !s->turnsHere) takeUpTurn(s);
    if (!owned && !alone) {
        if (s->paneless || pane.isEmpty()) return;
        // A window follows it. Keep up, in case the window goes.
        if (state == turns::AgentState::Done || state == turns::AgentState::Idle) m_windowTurns.remove(pane);
        m_windowTurns[pane][QStringLiteral("state")] = int(state);
        return;
    }
    QString dir = s->currentCwd();
    if (s->isSandboxed()) {
        // Snapshots run git out here, so only on a repository whose git config
        // the sandbox can't write, and only on its own workspace: where it
        // says it is may be a path that means something else outside.
        if (s->sandboxRoot().isEmpty() || !s->sandboxGitConfigProtected()) return;
        dir = s->sandboxRoot();
    }
    if (alone && !m_aloneTurns.contains(pane)) {
        m_aloneTurns.insert(pane);
        m_turns->restorePane(pane, m_windowTurns.take(pane));
    }
    m_turns->agentStateChanged(pane, state, s->agent->hookAuthoritative(), dir);
}

void DaemonServer::dropChecks(DaemonSession* s, bool ended) {
    if (!s || !m_verify) return;
    const QString pane = s->paneId();
    const bool due = m_verify->savePane(pane).value(QStringLiteral("due")).toBool();
    const QString shown = m_checks.value(pane).value(QStringLiteral("state")).toString();
    m_turns->paneClosed(pane);
    m_aloneTurns.remove(pane);
    s->turnsHere = false;
    if (ended) {
        // Not ours any more: updateChecks leaves its last result.
        s->paneless = false;
        s->checksOver = true;
    }
    if (!ended) {
        // A queue worker in a tab: the other windows' rows say nothing old.
        if (m_checks.remove(pane) && isQueueWorker(s))
            pushStateEvent({{QStringLiteral("kind"), QStringLiteral("headless_checks")},
                            {QStringLiteral("sessionId"), s->id},
                            {QStringLiteral("paneId"), pane},
                            {QStringLiteral("checks"), QJsonObject()}});
    } else if (due || shown == QLatin1String("running")) {
        // Nobody is left to fix anything; the row and the log say it stopped.
        const QJsonObject stopped{{QStringLiteral("state"), QStringLiteral("stopped")}};
        m_checks.insert(pane, stopped);
        taskboard::Worker* w = nullptr;
        if (taskboard::Task* t = taskOfWorker(pane, &w); t && w && !t->done) {
            logToTask(*t, QStringLiteral("Cortland"), taskboard::label(*w), QStringLiteral("checks"),
                      QStringLiteral("Checks stopped: the worker ended before they finished."));
        }
        pushStateEvent({{QStringLiteral("kind"), QStringLiteral("headless_checks")},
                        {QStringLiteral("sessionId"), s->id},
                        {QStringLiteral("paneId"), pane},
                        {QStringLiteral("checks"), stopped}});
    }
    m_verify->paneClosed(pane);
}

void DaemonServer::updateChecks() {
    for (const DaemonSession* s : orderedSessions()) {
        if (!ownsChecks(s)) continue;  // an ended one keeps its last result
        const QString pane = s->paneId();
        const QVariantMap now = m_verify->paneStatus(pane);
        const QJsonObject status = QJsonObject::fromVariantMap(now);
        const QJsonObject before = m_checks.value(pane);
        if (status == before) continue;
        if (status.isEmpty()) m_checks.remove(pane);
        else m_checks.insert(pane, status);
        pushStateEvent({{QStringLiteral("kind"), QStringLiteral("headless_checks")},
                        {QStringLiteral("sessionId"), s->id},
                        {QStringLiteral("paneId"), pane},
                        {QStringLiteral("checks"), status}});

        // The task's log gets where they ended up, not each step.
        const QString state = now.value(QStringLiteral("state")).toString();
        if (now.value(QStringLiteral("trigger")).toString() != QLatin1String("turn") ||
            (state == before.value(QStringLiteral("state")).toString() &&
             before.value(QStringLiteral("trigger")).toString() == QLatin1String("turn"))) {
            continue;
        }
        const int tries = now.value(QStringLiteral("tries")).toInt();
        QString text;
        if (state == QLatin1String("passed")) {
            text = tries > 1 ? QStringLiteral("Checks passed after %1 tries.").arg(tries) : QStringLiteral("Checks passed.");
        } else if (state == QLatin1String("failed")) {
            text = tries > 1 ? QStringLiteral("Checks still failing after %1 tries.").arg(tries)
                             : QStringLiteral("Checks failed.");
        } else if (state == QLatin1String("approval")) {
            text = QStringLiteral("Checks need approval: .cortland/verify.toml came from the repository's remote.");
        } else if (state == QLatin1String("error")) {
            text = QStringLiteral("Checks can't run: %1").arg(now.value(QStringLiteral("reason")).toString());
        }
        taskboard::Worker* w = nullptr;
        taskboard::Task* t = text.isEmpty() ? nullptr : taskOfWorker(pane, &w);
        if (t && w && !t->done) {
            logToTask(*t, QStringLiteral("Cortland"), taskboard::label(*w), QStringLiteral("checks"), text);
        }
    }
    updateIdleTimer();
}

QStringList DaemonServer::checkSandboxArgs(DaemonSession* s) {
    if (!s->sandboxArgs.isEmpty() || !Sandbox::mountsWorkspace(s->sandboxRoot())) return s->sandboxArgs;
    // Adopted in a takeover, or started by a window: built again, as a
    // window does for a pane it reattaches (TerminalView::rebuildSandboxArgs).
    panelaunch::Request req;
    req.paneId = s->paneId();
    req.argv = {QStringLiteral("true")};  // checks put their own command here
    req.startDirectory = s->sandboxRoot();
    req.controlSocketPath = m_controlSocketPath;
    req.sandboxSocketPath = m_sandboxControlSocketPath;
    req.daemonSocketPath = m_socketPath;
    req.baseEnv = m_windowEnv;
    req.sandboxed = true;
    req.sandboxAllowNetwork = s->sandboxAllowNetwork();
    req.sandboxHostsKnown = true;
    req.sandboxHosts = s->sandboxHosts();
    req.sandboxConfine.insert(QStringLiteral("root"), s->sandboxRoot());
    if (const QString common = s->meta.value(QStringLiteral("sandboxGitCommonDir")).toString(); !common.isEmpty())
        req.sandboxConfine.insert(QStringLiteral("gitCommonDir"), common);
    panelaunch::Spec spec = panelaunch::buildSpec(panelaunch::configFields(m_config), req);
    spec.sandboxClaudeState = false;  // the running agent has it
    const panelaunch::Result built = panelaunch::prepare(spec);
    if (built.ok && built.sandboxRoot == s->sandboxRoot()) s->sandboxArgs = built.sandboxArgs;
    return s->sandboxArgs;
}

// cortland-ctl verify, answered as a window answers it (Automation::handle).
void DaemonServer::runChecksFor(IpcConnection* connection, const DaemonSession* s, bool wait) {
    QPointer<IpcConnection> conn(connection);
    const QString pane = s->paneId();
    auto run = [this, conn, pane, wait] {
        m_verify->runForPane(pane, wait, [conn](const QVariantMap& result) {
            if (!conn || conn->closed()) return;
            if (!result.value(QStringLiteral("ok")).toBool()) {
                conn->reply({{QStringLiteral("ok"), false},
                             {QStringLiteral("error"), result.value(QStringLiteral("error")).toString()}});
                return;
            }
            conn->reply({{QStringLiteral("ok"), true}, {QStringLiteral("result"), verify::resultJson(result)}});
        });
    };
    if (!s->repoRoot().isEmpty()) return run();
    // Just started, and the repository it's in isn't known yet.
    auto* watcher = new QFutureWatcher<QString>(this);
    connect(watcher, &QFutureWatcher<QString>::finished, this, [this, watcher, pane, run] {
        const QString root = watcher->result();
        watcher->deleteLater();
        if (DaemonSession* now = findSessionByPaneId(pane); now && now->repoRoot().isEmpty() && !root.isEmpty())
            now->meta[QStringLiteral("repoRoot")] = root;
        run();
    });
    const QString dir = s->isSandboxed() ? s->sandboxRoot() : s->currentCwd();
    watcher->setFuture(QtConcurrent::run([dir] { return worktree::repositoryRoot(dir); }));
}

bool DaemonServer::checksIdle() const {
    return (!m_verify || !m_verify->busy()) && (!m_proofAgain || !m_proofAgain->busy()) && (!m_turns || !m_turns->checking());
}

// --- takeover ----------------------------------------------------------------------

QJsonObject DaemonServer::serializeChecks() const {
    QJsonObject out;
    for (const DaemonSession* s : m_sessions) {
        const QString pane = s->paneId();
        QJsonObject o;
        if (ownsChecks(s)) {
            o[QStringLiteral("turn")] = m_turns->savePane(pane);
            o[QStringLiteral("verify")] = QJsonObject::fromVariantMap(m_verify->savePane(pane));
        }
        if (const QJsonObject turn = m_aloneTurns.contains(pane) ? m_turns->savePane(pane) : m_windowTurns.value(pane); !turn.isEmpty())
            o[QStringLiteral("paneTurn")] = turn;
        if (m_checks.contains(pane)) o[QStringLiteral("status")] = m_checks.value(pane);
        if (!o.isEmpty()) out[pane] = o;
    }
    return out;
}

void DaemonServer::restoreChecks(const QJsonObject& saved) {
    for (DaemonSession* s : orderedSessions()) {
        const QString pane = s->paneId();
        const QJsonObject o = saved.value(pane).toObject();
        // As the old daemon left it, so nothing already logged is logged again.
        if (const QJsonObject status = o.value(QStringLiteral("status")).toObject(); !status.isEmpty())
            m_checks.insert(pane, status);
        if (QJsonObject turn = o.value(QStringLiteral("paneTurn")).toObject(); !turn.isEmpty()) {
            turn.remove(QStringLiteral("finishedFrom"));
            m_windowTurns.insert(pane, turn);
        }
        if (!ownsChecks(s)) continue;
        const QJsonObject turn = o.value(QStringLiteral("turn")).toObject();
        // From a daemon without this: a turn under way counts from now.
        if (turn.isEmpty()) {
            takeUpTurns();
        } else {
            s->turnsHere = true;
            m_turns->restorePane(pane, turn);
        }
    }
    for (auto it = saved.begin(); it != saved.end(); ++it) {
        if (ownsChecks(findSessionByPaneId(it.key())))
            m_verify->restorePane(it.key(), it->toObject().value(QStringLiteral("verify")).toObject().toVariantMap());
    }
}

} // namespace cortlandd
