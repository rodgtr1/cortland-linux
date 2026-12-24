#include "agentinbox.h"

#include <QCoreApplication>
#include <QHash>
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

Bucket withChecks(Bucket b, const QString& checksState, bool beingFixed) {
    if (b != Done && b != Quiet) return b;
    if (checksState == QLatin1String("approval")) return Approval;
    if (checksState == QLatin1String("error")) return Failed;
    if (checksState == QLatin1String("failed") && !beingFixed) return Failed;
    return b;
}

Bucket withRisk(Bucket b, bool counts) { return counts && (b == Done || b == Quiet) ? Failed : b; }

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

QString checksText(const QVariantMap& checks) {
    auto tr = [](const char* text) { return QCoreApplication::translate("AgentInbox", text); };
    const QString state = checks.value(QStringLiteral("state")).toString();
    const int tries = checks.value(QStringLiteral("tries")).toInt();
    if (state == QLatin1String("running")) return tr("checks running");
    if (state == QLatin1String("passed")) return tr("checks passed");
    if (state == QLatin1String("fixing")) return tr("checks failed, sent back");
    if (state == QLatin1String("failed"))
        return tries > 1 ? tr("still failing after %1 tries").arg(tries) : tr("checks failed");
    if (state == QLatin1String("approval")) return tr("checks need approval");
    if (state == QLatin1String("error")) return tr("checks can't run");
    if (state == QLatin1String("stopped")) return tr("checks stopped");
    return {};
}

namespace {
// Most urgent first, then the longest waiting.
bool before(const QVariantMap& x, const QVariantMap& y) {
    const int bx = x.value(QStringLiteral("bucket")).toInt(), by = y.value(QStringLiteral("bucket")).toInt();
    if (bx != by) return bx < by;
    return x.value(QStringLiteral("sinceSeconds")).toLongLong() > y.value(QStringLiteral("sinceSeconds")).toLongLong();
}
}  // namespace

void sort(QVariantList& rows) {
    const int n = int(rows.size());
    QList<QVariantMap> maps;
    maps.reserve(n);
    QHash<QString, int> at;
    for (int i = 0; i < n; ++i) {
        maps << rows[i].toMap();
        at.insert(maps[i].value(QStringLiteral("paneId")).toString(), i);
    }
    // Each row's group: the top of its chain of leads that are listed.
    QList<int> rootOf(n);
    for (int i = 0; i < n; ++i) {
        QSet<int> seen{i};
        int r = i;
        for (;;) {
            const auto p = at.constFind(maps[r].value(QStringLiteral("parentPane")).toString());
            if (p == at.cend()) break;
            // A loop of leads has no top: each of its rows stands alone.
            if (seen.contains(*p)) {
                r = i;
                break;
            }
            seen << *p;
            r = *p;
        }
        rootOf[i] = r;
    }
    struct Group {
        int root;
        QList<int> members;  // not the root
        int best;            // its most urgent row
    };
    QList<Group> groups;
    QHash<int, int> groupAt;
    for (int i = 0; i < n; ++i) {
        const int r = rootOf[i];
        if (!groupAt.contains(r)) {
            groupAt.insert(r, int(groups.size()));
            groups.append({r, {}, r});
        }
        Group& g = groups[groupAt[r]];
        if (i != r) g.members << i;
        if (before(maps[i], maps[g.best])) g.best = i;
    }
    std::stable_sort(groups.begin(), groups.end(),
                     [&](const Group& a, const Group& b) { return before(maps[a.best], maps[b.best]); });
    QVariantList out;
    out.reserve(n);
    for (Group& g : groups) {
        std::stable_sort(g.members.begin(), g.members.end(), [&](int a, int b) { return before(maps[a], maps[b]); });
        QVariantMap root = maps[g.root];
        root.insert(QStringLiteral("depth"), 0);
        root.insert(QStringLiteral("children"), int(g.members.size()));
        root.insert(QStringLiteral("groupLast"), false);
        out << root;
        for (int k = 0; k < g.members.size(); ++k) {
            QVariantMap m = maps[g.members[k]];
            m.insert(QStringLiteral("depth"), 1);
            m.insert(QStringLiteral("children"), 0);
            m.insert(QStringLiteral("groupLast"), k == g.members.size() - 1);
            out << m;
        }
    }
    rows = out;
}

int needsYou(const QVariantList& rows) {
    return int(std::count_if(rows.begin(), rows.end(), [](const QVariant& v) {
        const QVariantMap row = v.toMap();
        const int b = row.value(QStringLiteral("bucket")).toInt();
        // One held by an edit waiting for review counts through that edit.
        if (row.value(QStringLiteral("approvalWaiting")).toBool()) return false;
        return b == Asking || b == Failed ||
               (b == Approval && row.value(QStringLiteral("checks")).toString() == QLatin1String("approval"));
    }));
}

QVariantMap find(const QVariantList& rows, const QString& paneId) {
    for (const QVariant& v : rows) {
        const QVariantMap row = v.toMap();
        if (row.value(QStringLiteral("paneId")).toString() == paneId) return row;
        for (const QVariant& k : row.value(QStringLiteral("keptProofs")).toList())
            if (k.toMap().value(QStringLiteral("paneId")).toString() == paneId) return k.toMap();
    }
    return {};
}

}  // namespace agentinbox

namespace {
QString paneIdOf(const QVariant& row) { return row.toMap().value(QStringLiteral("paneId")).toString(); }
// The row, then its kept proofs.
QStringList stopsOf(const QVariant& row) {
    QStringList out{paneIdOf(row)};
    for (const QVariant& k : row.toMap().value(QStringLiteral("keptProofs")).toList()) out << paneIdOf(k);
    return out;
}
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

int AgentInboxModel::holderOf(const QString& paneId) const {
    for (int i = 0; i < m_rows.size(); ++i)
        if (stopsOf(m_rows[i]).contains(paneId)) return i;
    return -1;
}

QString AgentInboxModel::step(const QString& paneId, int by) const {
    QStringList stops;
    for (const QVariant& row : m_rows) stops << stopsOf(row);
    const qsizetype at = stops.indexOf(paneId);
    if (at < 0) return stops.value(0);
    return stops.value(at + by, paneId);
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
