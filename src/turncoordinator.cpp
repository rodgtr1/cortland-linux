#include "turncoordinator.h"

#include <QFutureWatcher>
#include <QtConcurrent>

TurnCoordinator::TurnCoordinator(QObject* parent, git::Runner runner)
    : QObject(parent), m_service(std::move(runner)) {
    // One thread: snapshots are written in the order turns began.
    m_pool.setMaxThreadCount(1);
}

TurnCoordinator::~TurnCoordinator() { m_pool.waitForDone(); }

void TurnCoordinator::waitForSnapshots() { m_pool.waitForDone(); }

void TurnCoordinator::agentStateChanged(const QString& paneId, turns::AgentState state, bool hookAuthoritative,
                                        const QString& workingDirectory) {
    using turns::AgentState;
    const AgentState previous = m_state.value(paneId, AgentState::Idle);
    m_state.insert(paneId, state);
    const bool starts = turns::startsTurn(previous, state, hookAuthoritative);
    // Any turn start resets this, so a turn that took no snapshot never
    // inherits an earlier turn's.
    if (state == AgentState::Working && (previous == AgentState::Done || previous == AgentState::Idle)) {
        if (starts)
            m_turnStartedAt.insert(paneId, QDateTime::currentDateTimeUtc());
        else
            m_turnStartedAt.remove(paneId);
    }
    if (!starts || workingDirectory.isEmpty()) return;

    const bool sessionStart = turns::isSessionStart(previous);
    turns::SnapshotService* service = &m_service;
    auto* watcher = new QFutureWatcher<git::Result<std::optional<turns::Snapshot>>>(this);
    connect(watcher, &QFutureWatcherBase::finished, this, [this, watcher, paneId] {
        const auto r = watcher->result();
        watcher->deleteLater();
        if (!r.ok()) {
            qWarning("cortland: turn snapshot for pane %s failed: %s", qPrintable(paneId),
                     qPrintable(r.error.message()));
            emit snapshotFinished(paneId, {}, r.error.message());
        } else {
            emit snapshotFinished(paneId, r->has_value() ? (*r)->commit : QString(), {});
        }
    });
    watcher->setFuture(QtConcurrent::run(&m_pool, [service, paneId, workingDirectory, sessionStart] {
        return service->snapshotTurn(paneId, workingDirectory, sessionStart);
    }));
}

void TurnCoordinator::paneClosed(const QString& paneId) {
    m_state.remove(paneId);
    m_turnStartedAt.remove(paneId);
}
