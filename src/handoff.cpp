#include "handoff.h"


#include <QDir>
#include <QFileInfo>

namespace handoff {

QString path(const QString& cwd, const QDateTime& when) {
    return QDir(cwd).filePath(".cortland/handoffs/handoff-" + when.toString("yyyyMMdd-HHmmss") + ".md");
}

StartCheck startCheck(const QString& state) {
    if (state.isEmpty() || state == "idle") return StartCheck::NoAgent;
    return state == "working" ? StartCheck::AgentBusy : StartCheck::Ok;
}

QString agentFor(const QString& model, const QString& program, const QString& reported) {
    if (!reported.isEmpty()) return reported;
    if (program == "agy" || program == "antigravity") return QStringLiteral("agy");
    if (program == "codex" || program == "claude" || program == "pi" || program == "grok") return program;
    const QString m = model.toLower();
    if (m.startsWith("gemini")) return QStringLiteral("agy");
    if (m.startsWith("grok")) return QStringLiteral("grok");
    return m.isEmpty() || m.startsWith("claude") ? QStringLiteral("claude") : QStringLiteral("codex");
}

QString prompt(const QString& path, const QString& configured) {
    const QString c = configured.trimmed();
    if (c.isEmpty())
        return QStringLiteral(
                   "Write a handoff document to %1 (create the directory if needed) so that a fresh agent with no "
                   "memory of this conversation can continue the work. Include: the goal, the decisions made and why, "
                   "what is finished, what is in progress, the exact next steps, and the files and commands that "
                   "matter. Be specific and concise. Do not do any other work. When the file is written, stop.")
            .arg(path);
    if (c.contains("{path}")) return QString(c).replace("{path}", path);
    return c + " Write the handoff document to " + path + ".";
}

QStringList continuationArgv(const QString& agent, const QString& path) {
    return {agent == "codex" || agent == "agy" || agent == "pi" || agent == "grok" ? agent : QStringLiteral("claude"),
            QStringLiteral("This is a fresh session continuing earlier work. Read %1 first, then continue from its next "
                           "steps. Do not repeat work it says is finished. Confirm in one line what you are picking up "
                           "before you start.")
                .arg(path)};
}

WaitMachine::Action WaitMachine::timeout(const QDateTime& now, int limit, Action action) {
    if (m_since.secsTo(now) <= limit) return Action::KeepWaiting;
    m_phase = Phase::Finished;
    return action;
}

WaitMachine::Action WaitMachine::onState(const QString& state, const QDateTime& now) {
    switch (m_phase) {
    case Phase::Finished:
        return Action::KeepWaiting;
    case Phase::AwaitingWorking:
        // Until the agent picks up the prompt the pane still reports its old
        // state (often done), so only working moves things along.
        if (state == "working") {
            m_phase = Phase::Working;
            m_since = now;
            return Action::KeepWaiting;
        }
        return timeout(now, kStartTimeoutSecs, Action::TimedOutBeforeWorking);
    case Phase::Working:
        if (state == "working") return timeout(now, kWorkingTimeoutSecs, Action::TimedOutWhileWorking);
        m_phase = Phase::Finished;
        // Ready means the agent is asking something; done or idle (it exited)
        // means finished, and whether the file exists decides the rest.
        return state == "ready" ? Action::FocusPane : Action::CheckFile;
    }
    return Action::KeepWaiting;
}

WaitMachine::Action WaitMachine::onTick(const QDateTime& now) {
    switch (m_phase) {
    case Phase::AwaitingWorking: return timeout(now, kStartTimeoutSecs, Action::TimedOutBeforeWorking);
    case Phase::Working: return timeout(now, kWorkingTimeoutSecs, Action::TimedOutWhileWorking);
    case Phase::Finished: return Action::KeepWaiting;
    }
    return Action::KeepWaiting;
}

WaitMachine::Action WaitMachine::onPaneClosed() {
    if (m_phase == Phase::Finished) return Action::KeepWaiting;
    m_phase = Phase::Finished;
    return Action::Cancel;
}

} // namespace handoff
