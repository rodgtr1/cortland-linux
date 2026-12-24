#pragma once

#include <QAbstractListModel>
#include <QString>
#include <QVariantList>

// The Agents inbox (MASTER-PLAN item 2): one row per agent session, in a
// pane or headless, sorted by what needs the person.
namespace agentinbox {

// Most urgent first.
enum Bucket {
    Asking = 0,    // the agent stopped for input
    Approval = 1,  // an edit of its waits for review, or its checks for approval
    Failed = 2,    // it exited non-zero, a command failed unseen, or its checks did
    Done = 3,      // finished its turn, reported, or exited cleanly
    Working = 4,
    Quiet = 5,     // started, no state reported yet
};

// `state`: the agent state (ready, working, done, idle); `exitCode` is only
// read when `exited`.
Bucket bucketFor(const QString& state, bool approvalWaiting, bool commandFailed, bool exited, int exitCode);
// The bucket once a headless worker's checks (their `state`) are counted: one
// that has stopped needs the person when its checks failed, can't run, or wait
// for approval. `beingFixed`: a worker in the same checkout is on the failure.
Bucket withChecks(Bucket b, const QString& checksState, bool beingFixed);
// The bucket once the risky change alarm's warnings are: one that has stopped
// with a warning that counts needs the person.
Bucket withRisk(Bucket b, bool counts);
QString bucketName(Bucket b);

// Sorts rows (maps with "paneId", "bucket" and "sinceSeconds") by bucket,
// then the longest waiting first; rows that tie keep their order. A row with
// "parentPane" naming a listed row (a task's worker, under its lead) joins
// that row's group, under the top of the chain: a group ranks by its most
// urgent row and keeps together, its top row first, then its members sorted.
// Sets "depth" (0 for a group's top, 1 under it), "children" (members under
// a top row) and "groupLast" (the group's last member) on every row.
void sort(QVariantList& rows);

// A headless worker's checks on its row, from cortlandd's `checks`
// (VerifyModel::paneStatus, or "stopped"): "checks running", "checks
// passed", "still failing after 3 tries", "checks need approval"...; empty
// for nothing to show.
QString checksText(const QVariantMap& checks);

// How many rows need the person: asking, failed, or with checks to approve,
// except rows with "approvalWaiting" (the approval itself is counted).
int needsYou(const QVariantList& rows);

// The row for `paneId`, or the kept proof with that id on a row (its
// "keptProofs", lines under a lead); an empty map when neither is there.
QVariantMap find(const QVariantList& rows, const QString& paneId);

}  // namespace agentinbox

// The inbox's rows for its ListView, kept in place: setRows() diffs the new
// sorted rows against the shown ones by paneId, so a row that stays keeps
// its delegate (moved when the order changes, its data updated), and only
// rows that come or go are inserted or removed. Never reset.
class AgentInboxModel : public QAbstractListModel {
    Q_OBJECT
    Q_PROPERTY(int count READ count NOTIFY countChanged)
public:
    enum Roles { PaneIdRole = Qt::UserRole + 1, RowRole };
    explicit AgentInboxModel(QObject* parent = nullptr) : QAbstractListModel(parent) {}

    int rowCount(const QModelIndex& parent = {}) const override { return parent.isValid() ? 0 : int(m_rows.size()); }
    QVariant data(const QModelIndex& index, int role) const override;
    QHash<int, QByteArray> roleNames() const override;

    int count() const { return int(m_rows.size()); }
    const QVariantList& rows() const { return m_rows; }
    void setRows(const QVariantList& rows);
    // The row at `index`, or an empty map.
    Q_INVOKABLE QVariantMap get(int index) const;
    // The index of the row for `paneId`, or -1.
    Q_INVOKABLE int indexOf(const QString& paneId) const;
    // agentinbox::find among them.
    Q_INVOKABLE QVariantMap find(const QString& paneId) const { return agentinbox::find(m_rows, paneId); }
    // The index of the row that is `paneId` or has it among its kept proofs, or -1.
    Q_INVOKABLE int holderOf(const QString& paneId) const;
    // What Up (`by` -1) and Down (1) select from `paneId`: each row, then its
    // kept proofs, in the order shown. The first one from nothing, and
    // `paneId` itself at either end.
    Q_INVOKABLE QString step(const QString& paneId, int by) const;

signals:
    void countChanged();

private:
    QVariantList m_rows;
};
