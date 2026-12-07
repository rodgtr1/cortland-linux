#include "turncoordinator.h"

#include <QFutureWatcher>
#include <QtConcurrent>

TurnCoordinator::TurnCoordinator(QObject* parent, git::Runner runner)
    : QObject(parent), m_service(std::move(runner)) {
    connect(this, &TurnCoordinator::changedFilesChanged, this, [this] { ++m_changedFilesTick; }, Qt::DirectConnection);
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
    if (!workingDirectory.isEmpty()) m_directory.insert(paneId, workingDirectory);
    m_changedAt.insert(paneId, QDateTime::currentDateTimeUtc());
    const bool starts = turns::startsTurn(previous, state, hookAuthoritative);
    // Any turn start resets this, so a turn that took no snapshot never
    // inherits an earlier turn's.
    if (state == AgentState::Working && (previous == AgentState::Done || previous == AgentState::Idle)) {
        if (starts)
            m_turnStartedAt.insert(paneId, QDateTime::currentDateTimeUtc());
        else
            m_turnStartedAt.remove(paneId);
    }

    // The Agents row's "N files changed", and the changes pane on a finished
    // turn. Both are queued after this turn's snapshot, if it takes one.
    switch (turns::ChangedFilesStore::update(previous, state)) {
    case turns::ChangedFilesStore::Update::Remove:
        m_files.remove(paneId);
        emit changedFilesChanged();
        break;
    case turns::ChangedFilesStore::Update::Recompute:
        recomputeFiles(paneId);
        break;
    case turns::ChangedFilesStore::Update::None:
        break;
    }
    if (state == AgentState::Done && m_showsFinishedTurns) checkFinishedTurn(paneId, previous);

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
    m_directory.remove(paneId);
    m_changedAt.remove(paneId);
    m_files.remove(paneId);
    emit changedFilesChanged();
}

void TurnCoordinator::recomputeFiles(const QString& paneId) {
    const QString cwd = m_directory.value(paneId);
    if (cwd.isEmpty()) return;
    const QDateTime started = m_turnStartedAt.value(paneId);
    const QDateTime finished = m_changedAt.value(paneId);
    const turns::SnapshotService* service = &m_service;
    auto* watcher = new QFutureWatcher<turns::PaneTurnFiles>(this);
    connect(watcher, &QFutureWatcherBase::finished, this, [this, watcher, paneId] {
        const turns::PaneTurnFiles result = watcher->result();
        watcher->deleteLater();
        if (!m_state.contains(paneId)) return;  // closed meanwhile
        // Dropped when the pane started another turn while this ran.
        m_files.land(result, paneId, m_state.value(paneId), m_turnStartedAt.value(paneId));
        emit changedFilesChanged();
    });
    watcher->setFuture(QtConcurrent::run(&m_pool, [=] {
        return turns::ChangedFilesStore::compute(paneId, cwd, started, finished, *service);
    }));
}

void TurnCoordinator::recomputeStopped() {
    m_files.keepOnly(QSet<QString>(m_state.keyBegin(), m_state.keyEnd()));
    for (auto it = m_state.cbegin(); it != m_state.cend(); ++it)
        if (it.value() == turns::AgentState::Ready || it.value() == turns::AgentState::Done) recomputeFiles(it.key());
}

QVariantMap TurnCoordinator::rowFiles(const QStringList& paneIds) const {
    const turns::AgentRowFiles files = turns::AgentRowFiles::make(paneIds, m_files);
    return {{"count", files.count}, {"paneId", files.paneId}, {"repositoryRoot", files.repositoryRoot}};
}

void TurnCoordinator::checkFinishedTurn(const QString& paneId, turns::AgentState previous) {
    const QString cwd = m_directory.value(paneId);
    if (cwd.isEmpty()) return;
    const QDateTime started = m_turnStartedAt.value(paneId);
    const turns::SnapshotService* service = &m_service;
    const QSet<QString> openPanes(m_state.keyBegin(), m_state.keyEnd());
    struct Finished {
        QString root;
        QStringList agentPanes;
    };
    auto* watcher = new QFutureWatcher<Finished>(this);
    connect(watcher, &QFutureWatcherBase::finished, this, [this, watcher, paneId] {
        const Finished finished = watcher->result();
        watcher->deleteLater();
        if (!m_state.contains(paneId)) return;
        if (finished.root.isEmpty()) {
            emit turnChecked(paneId);
            return;
        }
        QStringList agents;
        for (const QString& p : finished.agentPanes)
            if (m_state.contains(p)) agents << p;  // closed while this ran
        emit turnFinishedWithChanges(paneId, finished.root, agents);
        emit turnChecked(paneId);
    });
    watcher->setFuture(QtConcurrent::run(&m_pool, [=]() -> Finished {
        const QString root = git::Service().repositoryRoot(cwd);
        if (root.isEmpty()) return {};
        const auto listed = service->list(root);
        if (!listed.ok()) return {};
        QList<turns::Snapshot> own;
        QStringList agents{paneId};
        for (const turns::Snapshot& s : *listed) {
            if (s.paneId == paneId) own << s;
            else if (openPanes.contains(s.paneId) && !agents.contains(s.paneId)) agents << s.paneId;
        }
        const auto shown = turns::finishedTurnToShow(
            previous, turns::AgentState::Done, started, own, [&](const turns::Snapshot& s) {
                const auto changed = service->changesSinceSnapshot(s.commit, root);
                return changed.ok() ? int(changed->size()) : 0;
            });
        if (!shown) return {};
        return Finished{root, agents};
    }));
}
