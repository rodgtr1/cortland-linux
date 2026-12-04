#include "agentinbox.h"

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
