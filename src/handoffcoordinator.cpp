#include "handoffcoordinator.h"

#include "automation.h"
#include "terminalview.h"

#include <QFileInfo>

HandoffCoordinator::HandoffCoordinator(Automation* automation, QObject* parent)
    : QObject(parent), m_automation(automation) {}

HandoffCoordinator::~HandoffCoordinator() {
    qDeleteAll(m_running);
    m_running.clear();
}

void HandoffCoordinator::start(const QString& paneId, const QString& tabTitle) {
    if (m_running.contains(paneId)) return;  // one at a time per pane
    TerminalView* view = m_automation->pane(paneId);
    // A changes pane (or a pane already gone) runs no agent: say so rather
    // than doing nothing, as on the Mac.
    switch (handoff::startCheck(view ? view->agentState() : QStringLiteral("idle"))) {
    case handoff::StartCheck::NoAgent:
        return emit alert(tr("No agent is running in this pane"),
                          tr("Continue in Fresh Session hands an agent's work to a new session. Start Claude Code, "
                             "Codex, agy, Pi, or Grok in the pane first."));
    case handoff::StartCheck::AgentBusy:
        return emit alert(tr("The agent is still working"),
                          tr("Wait for the agent to finish its current turn, then try again. The original session is "
                             "untouched."));
    case handoff::StartCheck::Ok:
        break;
    }
    const QString cwd = view->workingDirectory();
    if (cwd.isEmpty() || !QFileInfo(cwd).isDir())
        return emit alert(tr("Could not find the pane's working directory"),
                          tr("The handoff file is written inside the working directory, so Cortland needs to know "
                             "where the pane is."));

    const QDateTime now = QDateTime::currentDateTime();
    const QString path = handoff::path(cwd, now);
    const QString agent = handoff::agentFor(m_automation->telemetry(paneId).value("model").toString(),
                                            view->foregroundProcess(), m_automation->reportedAgent(paneId));
    // Sent as a paste, with Enter on its own after it: Codex can take a fast
    // burst of plain bytes for a paste and turn an Enter that follows into a
    // newline. False means nothing was sent, so there is nothing to wait for.
    if (!m_automation->sendToAgent(paneId, handoff::prompt(path, m_prompt)))
        return emit alert(tr("No agent is running in this pane"),
                          tr("Continue in Fresh Session hands an agent's work to a new session. Start Claude Code, "
                             "Codex, agy, Pi, or Grok in the pane first."));
    auto* r = new Running{paneId, path, cwd, agent, tabTitle, handoff::WaitMachine(now), new QTimer(this)};
    m_running.insert(paneId, r);
    // With no hooks, the paste counts as input and has already made the pane
    // working, before anything here listens: take the state as it is now.
    r->machine.onState(view->agentState(), now);

    connect(view, &TerminalView::agentStateChanged, r->timer, [this, paneId, view] {
        if (auto* run = m_running.value(paneId))
            act(paneId, run->machine.onState(view->agentState(), QDateTime::currentDateTime()));
    });
    connect(view, &QObject::destroyed, r->timer, [this, paneId] {
        if (auto* run = m_running.value(paneId)) act(paneId, run->machine.onPaneClosed());
    });
    // Timeouts only advance on events, so a quiet pane needs a clock.
    connect(r->timer, &QTimer::timeout, this, [this, paneId] {
        if (auto* run = m_running.value(paneId)) act(paneId, run->machine.onTick(QDateTime::currentDateTime()));
    });
    r->timer->start(1000);
}

void HandoffCoordinator::act(const QString& paneId, handoff::WaitMachine::Action action) {
    Running* r = m_running.value(paneId);
    if (!r) return;
    const bool done = r->machine.finished();
    const Running copy = *r;
    if (done) {
        m_running.remove(paneId);
        r->timer->deleteLater();
        delete r;
    }
    using A = handoff::WaitMachine::Action;
    switch (action) {
    case A::KeepWaiting:
    case A::Cancel:
        break;
    case A::FocusPane:
        emit focusPane(paneId);
        break;
    case A::TimedOutBeforeWorking:
        emit alert(tr("The agent did not start the handoff"),
                   tr("Cortland sent the handoff prompt, but the agent did not report working within %1 seconds. The "
                      "original session is untouched.")
                       .arg(handoff::WaitMachine::kStartTimeoutSecs));
        break;
    case A::TimedOutWhileWorking:
        emit alert(tr("The handoff took too long"),
                   tr("The agent was still working after %1 minutes, so Cortland stopped waiting. The original session "
                      "is untouched.")
                       .arg(handoff::WaitMachine::kWorkingTimeoutSecs / 60));
        break;
    case A::CheckFile:
        if (!QFileInfo::exists(copy.path)) {
            emit alert(tr("No handoff file was written"),
                       tr("The agent finished without writing %1, so no fresh session was opened. The original session "
                          "is untouched.")
                           .arg(copy.path));
            break;
        }
        emit openSession(copy.cwd, handoff::continuationArgv(copy.agent, copy.path),
                         copy.tabTitle.isEmpty() ? QString() : tr("Continuing: %1").arg(copy.tabTitle));
        break;
    }
}
