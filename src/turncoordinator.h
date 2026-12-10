#pragma once

#include "riskalarm.h"
#include "turnsnapshots.h"

#include <QDateTime>
#include <QHash>
#include <QJsonObject>
#include <QMutex>
#include <QObject>
#include <QString>
#include <QThreadPool>
#include <QVariantMap>
#include <functional>

// Takes a turn snapshot when a pane's agent starts a turn, as the Mac app's
// TerminalViewController does: it remembers each pane's last agent state,
// asks turns::startsTurn whether a change begins a turn, and writes the
// snapshot on a single background thread so one pane's snapshots land in the
// order its turns began. It also records when each pane's current turn asked
// for its snapshot, which the changes pane and the Agents rows use to find
// that turn's snapshot (turns::currentTurnSnapshot).
class TurnCoordinator : public QObject {
    Q_OBJECT
    // Bumped whenever rowFiles may answer differently, for QML bindings.
    Q_PROPERTY(int changedFilesTick READ changedFilesTick NOTIFY changedFilesChanged)
public:
    explicit TurnCoordinator(QObject* parent = nullptr, git::Runner runner = {});
    ~TurnCoordinator() override;

    // A pane's agent changed state. `workingDirectory` is where the pane is
    // now; the snapshot covers the repository containing it. With
    // `observedStart`, cortlandd takes this session's snapshots (it's
    // headless, or was when the turn began): a turn starting here began then,
    // and none is written.
    void agentStateChanged(const QString& paneId, turns::AgentState state, bool hookAuthoritative,
                           const QString& workingDirectory, const QDateTime& observedStart = {});
    void paneClosed(const QString& paneId);
    // A pane's turn, to carry on with in another process (cortlandd's
    // --takeover): its state, when the turn began, and a finished turn whose
    // changes weren't looked at yet.
    QJsonObject savePane(const QString& paneId) const;
    void restorePane(const QString& paneId, const QJsonObject& saved);

    // What a pane's turn under way is scanned against, to carry on with in
    // another process (a headless session kept as a tab).
    QJsonObject saveBaseline(const QString& paneId) const;
    void restoreBaseline(const QString& paneId, const QJsonObject& saved);

    // When the pane's current turn asked for its snapshot; invalid when the
    // current turn took none (or the pane never started one).
    QDateTime turnStartedAt(const QString& paneId) const { return m_turnStartedAt.value(paneId); }
    turns::AgentState state(const QString& paneId) const { return m_state.value(paneId, turns::AgentState::Idle); }

    // The "N files changed" line of an Agents row for these panes (one
    // tab's): {count, paneId, repositoryRoot}; count 0 for no line.
    Q_INVOKABLE QVariantMap rowFiles(const QStringList& paneIds) const;
    // The files a pane's last turn changed, repository-relative.
    QStringList turnFiles(const QString& paneId) const;
    int changedFilesTick() const { return m_changedFilesTick; }
    // Recomputes every ready or done pane's files, so a commit or rewind
    // made since shows (the Agents panel calls this when it appears).
    Q_INVOKABLE void recomputeStopped();

    // Whether a finished turn is checked for changes to show
    // (`[changes] show_on_agent_done` is not "off").
    void setShowsFinishedTurns(bool shows) { m_showsFinishedTurns = shows; }

    // Whether rowFiles is kept up to date (cortlandd shows no rows).
    void setTracksRowFiles(bool tracks) { m_tracksRowFiles = tracks; }
    // Whether this process looks for risky changes in a pane's turns (asked as
    // each begins and ends). Unset: none of them.
    void setScans(std::function<bool(const QString& paneId)> scans) { m_scans = std::move(scans); }
    // A finished turn is still being looked at for changes.
    bool checking() const { return !m_checking.isEmpty(); }

    // A turn that ended is still being scanned, though the pane may have closed.
    bool scanning(const QString& paneId) const { return m_scanning.contains(paneId); }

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
    // An agent finished a turn that took a snapshot and changed files in
    // `repositoryRoot`: the changes pane may open on it. `agentPanes` are the
    // open panes with turn snapshots in that checkout (`paneId` among them);
    // more than one means agents share the working tree, so no one turn's
    // diff is the whole story.
    void turnFinishedWithChanges(const QString& paneId, const QString& repositoryRoot,
                                 const QStringList& agentPanes);
    // An agent's finished turn was looked at for changes: after
    // turnFinishedWithChanges, or with no such signal when there were none.
    void turnChecked(const QString& paneId);
    // A turn ended, however it did, and was looked at for risky changes. It may
    // come after the pane was closed.
    void turnScanned(const QString& paneId, const risk::TurnScan& scan);
    // rowFiles may answer differently.
    void changedFilesChanged();

private:
    void recomputeFiles(const QString& paneId);
    void checkFinishedTurn(const QString& paneId, turns::AgentState previous);

    turns::SnapshotService m_service;
    QThreadPool m_pool;
    QHash<QString, turns::AgentState> m_state;
    QHash<QString, QDateTime> m_turnStartedAt;
    QHash<QString, QString> m_directory;     // each pane's last working directory
    QHash<QString, QDateTime> m_changedAt;  // when each pane's state last changed
    turns::ChangedFilesStore m_files;
    QHash<QString, turns::AgentState> m_checking;  // finished turns being looked at, with the state before
    QHash<QString, int> m_scanning;  // turns being scanned
    std::function<bool(const QString&)> m_scans;
    // By pane, the newest. Written on the snapshot thread.
    QHash<QString, risk::Baseline> m_baselines;
    mutable QMutex m_baselinesLock;
    bool m_showsFinishedTurns = true;
    bool m_tracksRowFiles = true;
    int m_changedFilesTick = 0;
};
