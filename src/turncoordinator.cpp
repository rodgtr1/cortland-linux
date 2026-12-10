#include "turncoordinator.h"

#include <QFutureWatcher>
#include <QtConcurrent>
#include <algorithm>

TurnCoordinator::TurnCoordinator(QObject* parent, git::Runner runner)
    : QObject(parent), m_service(std::move(runner)) {
    connect(this, &TurnCoordinator::changedFilesChanged, this, [this] { ++m_changedFilesTick; }, Qt::DirectConnection);
    // One thread: snapshots are written in the order turns began.
    m_pool.setMaxThreadCount(1);
}

TurnCoordinator::~TurnCoordinator() { m_pool.waitForDone(); }

void TurnCoordinator::waitForSnapshots() { m_pool.waitForDone(); }

void TurnCoordinator::agentStateChanged(const QString& paneId, turns::AgentState state, bool hookAuthoritative,
                                        const QString& workingDirectory, const QDateTime& observedStart) {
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
            m_turnStartedAt.insert(paneId, observedStart.isValid() ? observedStart : QDateTime::currentDateTimeUtc());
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
        if (m_tracksRowFiles) recomputeFiles(paneId);
        break;
    case turns::ChangedFilesStore::Update::None:
        break;
    }
    // A turn can also end with its program (idle): scanned, but not shown.
    const bool wasRunning = previous == AgentState::Working || previous == AgentState::Ready;
    if ((state == AgentState::Done && m_showsFinishedTurns)
        || (wasRunning && (state == AgentState::Done || state == AgentState::Idle) && m_scans && m_scans(paneId)))
        checkFinishedTurn(paneId, previous);

    if (!starts || observedStart.isValid() || workingDirectory.isEmpty()) return;

    const bool sessionStart = turns::isSessionStart(previous);
    turns::SnapshotService* service = &m_service;
    const bool scans = m_scans && m_scans(paneId);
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
    watcher->setFuture(QtConcurrent::run(&m_pool, [this, service, paneId, workingDirectory, sessionStart, scans] {
        risk::Baseline baseline;
        if (scans) {
            const QString root = git::Service().repositoryRoot(workingDirectory);
            if (!root.isEmpty()) baseline = risk::captureBaseline(root);
        }
        const auto r = service->snapshotTurn(paneId, workingDirectory, sessionStart);
        if (scans && r.ok() && r->has_value()) {
            baseline.commit = (*r)->commit;
            const QMutexLocker lock(&m_baselinesLock);
            m_baselines.insert(paneId, baseline);
        }
        return r;
    }));
}

void TurnCoordinator::paneClosed(const QString& paneId) {
    m_state.remove(paneId);
    m_turnStartedAt.remove(paneId);
    m_directory.remove(paneId);
    m_changedAt.remove(paneId);
    m_checking.remove(paneId);
    m_files.remove(paneId);
    // Its baseline stays: the pane may be on its way to another view, and a
    // turn that just ended may still be read against it.
    {
        const QMutexLocker lock(&m_baselinesLock);
        if (m_baselines.size() > 200)
            m_baselines.removeIf([this](const auto& it) { return !m_state.contains(it.key()); });
    }
    emit changedFilesChanged();
}

QJsonObject TurnCoordinator::savePane(const QString& paneId) const {
    if (!m_state.contains(paneId)) return {};
    QJsonObject out{{"state", int(m_state.value(paneId))}, {"directory", m_directory.value(paneId)}};
    if (const QDateTime at = m_turnStartedAt.value(paneId); at.isValid()) out["startedAtMs"] = at.toMSecsSinceEpoch();
    if (m_checking.contains(paneId)) out["finishedFrom"] = int(m_checking.value(paneId));
    if (const QJsonObject baseline = saveBaseline(paneId); !baseline.isEmpty()) out["baseline"] = baseline;
    return out;
}

QJsonObject TurnCoordinator::saveBaseline(const QString& paneId) const {
    const QMutexLocker lock(&m_baselinesLock);
    const auto it = m_baselines.constFind(paneId);
    return it == m_baselines.cend() ? QJsonObject() : risk::toJson(*it);
}

void TurnCoordinator::restoreBaseline(const QString& paneId, const QJsonObject& saved) {
    if (saved.isEmpty()) return;
    const QMutexLocker lock(&m_baselinesLock);
    m_baselines.insert(paneId, risk::baselineFromJson(saved));
}

void TurnCoordinator::restorePane(const QString& paneId, const QJsonObject& saved) {
    auto state = [&](const char* key) { return turns::AgentState(std::clamp(saved.value(QLatin1String(key)).toInt(), 0, 3)); };
    m_state.insert(paneId, state("state"));
    m_directory.insert(paneId, saved.value("directory").toString());
    m_changedAt.insert(paneId, QDateTime::currentDateTimeUtc());
    if (const qint64 ms = saved.value("startedAtMs").toInteger(); ms > 0)
        m_turnStartedAt.insert(paneId, QDateTime::fromMSecsSinceEpoch(ms).toUTC());
    restoreBaseline(paneId, saved.value("baseline").toObject());
    if (saved.contains("finishedFrom")) checkFinishedTurn(paneId, state("finishedFrom"));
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

QStringList TurnCoordinator::turnFiles(const QString& paneId) const {
    QStringList out;
    for (const turns::ChangedFile& f : m_files.entries().value(paneId).files) out << f.path;
    return out;
}

void TurnCoordinator::checkFinishedTurn(const QString& paneId, turns::AgentState previous) {
    const QString cwd = m_directory.value(paneId);
    if (cwd.isEmpty()) return;
    const QDateTime started = m_turnStartedAt.value(paneId);
    const turns::SnapshotService* service = &m_service;
    const QSet<QString> openPanes(m_state.keyBegin(), m_state.keyEnd());
    const bool done = m_state.value(paneId) != turns::AgentState::Idle;
    const bool wasRunning = previous == turns::AgentState::Working || previous == turns::AgentState::Ready;
    const bool scans = wasRunning && m_scans && m_scans(paneId);
    m_checking.insert(paneId, previous);
    if (scans) ++m_scanning[paneId];
    struct Finished {
        QString root;
        QStringList agentPanes;
        risk::TurnScan scan;
    };
    auto* watcher = new QFutureWatcher<Finished>(this);
    connect(watcher, &QFutureWatcherBase::finished, this, [this, watcher, paneId, done, scans] {
        const Finished finished = watcher->result();
        watcher->deleteLater();
        if (m_state.contains(paneId)) m_checking.remove(paneId);
        if (scans) {
            if (--m_scanning[paneId] <= 0) m_scanning.remove(paneId);
            emit turnScanned(paneId, finished.scan);
        }
        if (!m_state.contains(paneId) || !done) return;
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
    watcher->setFuture(QtConcurrent::run(&m_pool, [=, this]() -> Finished {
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
        Finished out;
        const auto snapshot = wasRunning ? turns::currentTurnSnapshot(started, own) : std::nullopt;
        if (!snapshot) return out;
        const auto changed = service->changesSinceSnapshot(snapshot->commit, root);
        if (!changed.ok()) return out;
        if (scans) {
            risk::Baseline baseline;
            {
                const QMutexLocker lock(&m_baselinesLock);
                baseline = m_baselines.value(paneId);
            }
            out.scan = risk::scanTurn(root, *snapshot, baseline, *changed);
        }
        const auto shown = turns::finishedTurnToShow(previous, done ? turns::AgentState::Done : turns::AgentState::Idle, started,
                                                     own, [&](const turns::Snapshot&) { return int(changed->size()); });
        if (!shown) return out;
        out.root = root;
        out.agentPanes = agents;
        return out;
    }));
}
