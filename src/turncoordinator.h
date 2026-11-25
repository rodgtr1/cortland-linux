#pragma once

#include "turnsnapshots.h"

#include <QDateTime>
#include <QHash>
#include <QObject>
#include <QString>
#include <QThreadPool>

// Takes a turn snapshot when a pane's agent starts a turn, as the Mac app's
// TerminalViewController does: it remembers each pane's last agent state,
// asks turns::startsTurn whether a change begins a turn, and writes the
// snapshot on a single background thread so one pane's snapshots land in the
// order its turns began. It also records when each pane's current turn asked
// for its snapshot, which the changes pane and the Agents rows use to find
// that turn's snapshot (turns::currentTurnSnapshot).
class TurnCoordinator : public QObject {
    Q_OBJECT
public:
    explicit TurnCoordinator(QObject* parent = nullptr, git::Runner runner = {});
    ~TurnCoordinator() override;

    // A pane's agent changed state. `workingDirectory` is where the pane is
    // now; the snapshot covers the repository containing it.
    void agentStateChanged(const QString& paneId, turns::AgentState state, bool hookAuthoritative,
                           const QString& workingDirectory);
    void paneClosed(const QString& paneId);

    // When the pane's current turn asked for its snapshot; invalid when the
    // current turn took none (or the pane never started one).
    QDateTime turnStartedAt(const QString& paneId) const { return m_turnStartedAt.value(paneId); }
    turns::AgentState state(const QString& paneId) const { return m_state.value(paneId, turns::AgentState::Idle); }

    // The app's one snapshot service, shared with the changes pane.
    turns::SnapshotService& service() { return m_service; }

    // The one thread snapshots are written on. Rewinds run here too, so a
    // rewind never interleaves with a snapshot.
    QThreadPool* queue() { return &m_pool; }

    // Blocks until queued snapshots are written (tests, and quitting).
    void waitForSnapshots();

signals:
    // A snapshot finished: `commit` is empty when the pane was not in a
    // repository or the write failed (`error` says why).
    void snapshotFinished(const QString& paneId, const QString& commit, const QString& error);

private:
    turns::SnapshotService m_service;
    QThreadPool m_pool;
    QHash<QString, turns::AgentState> m_state;
    QHash<QString, QDateTime> m_turnStartedAt;
};
