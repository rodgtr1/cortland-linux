#include "agentinbox.h"

#include <QSet>
#include <QVariantMap>

#include <algorithm>

namespace agentinbox {

Bucket bucketFor(const QString& state, bool approvalWaiting, bool commandFailed, bool exited, int exitCode) {
    if (exited) return exitCode == 0 ? Done : Failed;
    if (state == QLatin1String("ready")) return Asking;
    if (approvalWaiting) return Approval;
    if (commandFailed) return Failed;
    if (state == QLatin1String("done")) return Done;
    if (state == QLatin1String("working")) return Working;
    return Quiet;
}

QString bucketName(Bucket b) {
    switch (b) {
    case Asking: return QStringLiteral("asking");
    case Approval: return QStringLiteral("approval");
    case Failed: return QStringLiteral("failed");
    case Done: return QStringLiteral("done");
    case Working: return QStringLiteral("working");
    case Quiet: break;
    }
    return QStringLiteral("quiet");
}

void sort(QVariantList& rows) {
    std::stable_sort(rows.begin(), rows.end(), [](const QVariant& a, const QVariant& b) {
        const QVariantMap x = a.toMap(), y = b.toMap();
        const int bx = x.value(QStringLiteral("bucket")).toInt(), by = y.value(QStringLiteral("bucket")).toInt();
        if (bx != by) return bx < by;
        return x.value(QStringLiteral("sinceSeconds")).toLongLong() > y.value(QStringLiteral("sinceSeconds")).toLongLong();
    });
}

int needsYou(const QVariantList& rows) {
    return int(std::count_if(rows.begin(), rows.end(), [](const QVariant& v) {
        const QVariantMap row = v.toMap();
        const int b = row.value(QStringLiteral("bucket")).toInt();
        // One held by an edit waiting for review counts through that edit.
        if (row.value(QStringLiteral("approvalWaiting")).toBool()) return false;
        return b == Asking || b == Failed;
    }));
}

}  // namespace agentinbox

namespace {
QString paneIdOf(const QVariant& row) { return row.toMap().value(QStringLiteral("paneId")).toString(); }
}  // namespace

QVariant AgentInboxModel::data(const QModelIndex& index, int role) const {
    if (!index.isValid() || index.row() < 0 || index.row() >= m_rows.size()) return {};
    if (role == PaneIdRole) return paneIdOf(m_rows[index.row()]);
    if (role == RowRole) return m_rows[index.row()];
    return {};
}

QHash<int, QByteArray> AgentInboxModel::roleNames() const {
    return {{PaneIdRole, "paneId"}, {RowRole, "row"}};
}

QVariantMap AgentInboxModel::get(int index) const {
    return index >= 0 && index < m_rows.size() ? m_rows[index].toMap() : QVariantMap();
}

int AgentInboxModel::indexOf(const QString& paneId) const {
    for (int i = 0; i < m_rows.size(); ++i)
        if (paneIdOf(m_rows[i]) == paneId) return i;
    return -1;
}

void AgentInboxModel::setRows(const QVariantList& rows) {
    const int before = count();
    QSet<QString> wanted;
    for (const QVariant& r : rows) wanted.insert(paneIdOf(r));
    // Rows that went away.
    for (int i = int(m_rows.size()) - 1; i >= 0; --i) {
        if (wanted.contains(paneIdOf(m_rows[i]))) continue;
        beginRemoveRows({}, i, i);
        m_rows.removeAt(i);
        endRemoveRows();
    }
    // Then each place in order: rows above `i` are final, so the row that
    // belongs at `i` is at `i` or below it, or is new.
    for (int i = 0; i < rows.size(); ++i) {
        const QString id = paneIdOf(rows[i]);
        int at = -1;
        for (int j = i; j < m_rows.size(); ++j)
            if (paneIdOf(m_rows[j]) == id) {
                at = j;
                break;
            }
        if (at < 0) {
            beginInsertRows({}, i, i);
            m_rows.insert(i, rows[i]);
            endInsertRows();
            continue;
        }
        if (at != i) {
            beginMoveRows({}, at, at, {}, i);
            m_rows.move(at, i);
            endMoveRows();
        }
        if (m_rows[i] != rows[i]) {
            m_rows[i] = rows[i];
            const QModelIndex changed = index(i);
            emit dataChanged(changed, changed, {RowRole});
        }
    }
    if (count() != before) emit countChanged();
}
