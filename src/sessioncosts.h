#pragma once

#include <QDateTime>
#include <QList>
#include <QString>
#include <optional>

// Session cost history, as the Mac app keeps it: one JSON line per record
// in ~/.config/cortland/session-costs.jsonl, written when a tab whose agents
// billed something closes, and once at quit for the tabs still open. The
// newest 500 records are kept. The line format matches the Mac's
// (SessionCostRecord: sorted keys, ISO-8601 time, costUSD left out when the
// model has no known rate), so either app reads the other's history.
namespace sessioncosts {

struct TabCost {
    QString title;
    std::optional<QString> model;
    qint64 tokens = 0;
    std::optional<double> costUSD;
};

constexpr int kMaxRecords = 500;

QString defaultPath();
// One record as a line of JSON, totals summed from `tabs`.
QByteArray recordLine(const QDateTime& when, const QList<TabCost>& tabs);
// Appends a record (nothing when `tabs` is empty), keeping the newest
// `maxRecords`. Empty on success, otherwise the reason.
QString append(const QString& path, const QDateTime& when, const QList<TabCost>& tabs, int maxRecords = kMaxRecords);

} // namespace sessioncosts
