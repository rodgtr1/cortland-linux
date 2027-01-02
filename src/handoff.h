#pragma once

#include <QDateTime>
#include <QStringList>

// "Continue in Fresh Session": the agent in a pane writes a handoff file,
// then a new tab starts a fresh session of the same CLI that reads it. The
// original tab is left alone. Same rules as the Mac app.
namespace handoff {

// .cortland/handoffs/handoff-YYYYMMDD-HHMMSS.md inside the pane's directory:
// agents in the Auto approval modes may write inside the project without
// asking, but would ask for a path under ~/.config.
QString path(const QString& cwd, const QDateTime& when);

enum class StartCheck { Ok, NoAgent, AgentBusy };
// A working agent is refused: agent CLIs queue a prompt typed mid-turn, so
// the wait would see the current turn end with no file, then the queued
// handoff would run anyway.
StartCheck startCheck(const QString& agentState);

// claude, codex, agy, pi, or grok. `reported`, the agent whose hook reported the
// pane's usage, decides when it is known; then the pane's foreground program,
// when it is one of them. The model comes last, since agy and Pi can run
// anyone's; unknown means claude.
QString agentFor(const QString& model, const QString& program = {}, const QString& reported = {});

// The configured [handoff] prompt with {path} filled in (or the path
// appended when the token is missing), or the default prompt.
QString prompt(const QString& path, const QString& configured);
QStringList continuationArgv(const QString& agent, const QString& path);

// Between sending the prompt and opening the fresh session: wait for the
// agent to start (30 s), then to finish (10 min). If it asks the person
// something instead, hand them the pane.
class WaitMachine {
public:
    enum class Action { KeepWaiting, CheckFile, FocusPane, TimedOutBeforeWorking, TimedOutWhileWorking, Cancel };
    static constexpr int kStartTimeoutSecs = 30;
    static constexpr int kWorkingTimeoutSecs = 600;

    explicit WaitMachine(const QDateTime& promptSentAt) : m_since(promptSentAt) {}
    Action onState(const QString& state, const QDateTime& now);
    Action onTick(const QDateTime& now);
    Action onPaneClosed();
    bool finished() const { return m_phase == Phase::Finished; }

private:
    enum class Phase { AwaitingWorking, Working, Finished };
    Action timeout(const QDateTime& now, int limit, Action action);
    Phase m_phase = Phase::AwaitingWorking;
    QDateTime m_since;
};

} // namespace handoff

