#pragma once

#include <QDateTime>
#include <QObject>
#include <QSet>
#include <QString>
#include <QTimer>
#include <functional>

// One pane's agent state: idle, working, ready (needs input), or done. The
// same model as the Mac app's AgentStateDetector (docs/protocol.md §5).
//
// Hooks report tokens (OSC 666 or the socket); after the first report the
// pane is hook-authoritative and text heuristics stop. Without hooks, the
// state is inferred from the agent's output: permission-prompt phrases mean
// ready, spinner cues mean working, and quiet after working means done.
class AgentStateDetector : public QObject {
    Q_OBJECT
public:
    enum State { Idle, Working, Ready, Done };
    Q_ENUM(State)

    explicit AgentStateDetector(QObject* parent = nullptr);

    State state() const { return m_state; }
    QString stateName() const { return name(m_state); }
    QDateTime changedAt() const { return m_changedAt; }
    bool hookAuthoritative() const { return m_explicit; }
    // Counts the state's changes: changedAt can't tell one from something
    // else in the same millisecond.
    quint64 changes() const { return m_changes; }

    static QString name(State s);
    static bool stateFromName(const QString& name, State& out);
    // Maps a report token (busy, ready, done, idle, gated, and their aliases)
    // to a state; false for an unknown token.
    static bool stateForToken(const QString& token, State& out);
    static bool isGated(const QString& token);

    // Hydrates state from cortlandd on reattach / live handoff without waiting
    // for the next hook report.
    void restoreState(State s, const QDateTime& changedAt, bool authoritative);

    // Reads the bottom of the pane's screen, for the gated watch.
    void setScreenReader(std::function<QString()> reader) { m_readScreen = std::move(reader); }

    // A hook report. Returns false for an unknown token (ignored).
    bool handleToken(const QString& token);
    // Output from the pane (escape sequences already removed), for the
    // heuristics used when no hook is installed.
    void handleOutput(const QString& text);
    // Bytes the user typed into the pane.
    void handleInput(const QByteArray& bytes);
    // OSC 133 D: a shell command finished, so any agent run is over.
    void commandFinished();
    // The pane's process exited. A worker pane (started with a command)
    // ends `done`; a shell pane resets to idle.
    void processExited(bool worker);
    // A parked edit approval (show_diff) started or ended for this pane.
    void approvalParked(bool parked);

    // cortlandd, for a session no pane shows: its raw output, whose last
    // 4 KB are read for the prompt markers until a hook reports. A prompt
    // before the hooks start (Claude's folder-trust one) makes it ready; an
    // answer (Enter or a digit) puts it back to idle until the hooks report.
    void watchPromptBeforeHooks(const QByteArray& raw);
    // Ready came from the text alone, with no hook to say so.
    bool heuristicReady() const { return m_state == Ready && !m_explicit; }

    // Markers match with or without whitespace between the words. Line-anchored
    // takes a screen, and also knows agy's menus and Grok's permission prompt
    // by their layout.
    static QSet<QString> promptMarkers(const QString& lowered, bool lineAnchored);
    static bool isTrustPrompt(const QString& lowered);

signals:
    void stateChanged(AgentStateDetector::State state);

private:
    void apply(State s, bool authoritative);
    void reset();
    void pollGated();
    // The markers on screen now that may be an answered prompt's.
    QSet<QString> staleMarkers() const;
    bool agyMenuOpen() const;

    State m_state = Idle;
    QDateTime m_changedAt = QDateTime::currentDateTimeUtc();
    quint64 m_changes = 0;
    bool m_explicit = false;
    QString m_recent;
    QByteArray m_promptTail;    // watchPromptBeforeHooks
    bool m_promptReady = false; // ready at a prompt from before the hooks
    bool m_promptTakesY = false; // and that prompt is Grok's, which y answers too
    QTimer m_quiet;
    QTimer m_gatedPoll;
    bool m_gated = false;       // the last turn's watch: resumes once a prompt it found is answered
    QSet<QString> m_suppressed;
    std::function<QString()> m_readScreen;
};
