#include "sessioncosts.h"

#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QSaveFile>

namespace sessioncosts {

QString defaultPath() { return QDir::homePath() + "/.config/cortland/session-costs.jsonl"; }

QByteArray recordLine(const QDateTime& when, const QList<TabCost>& tabs) {
    QJsonArray list;
    double total = 0;
    qint64 tokens = 0;
    for (const TabCost& t : tabs) {
        QJsonObject o{{"title", t.title}, {"tokens", t.tokens}};
        if (t.model) o["model"] = *t.model;
        if (t.costUSD) {
            o["costUSD"] = *t.costUSD;
            total += *t.costUSD;
        }
        tokens += t.tokens;
        list << o;
    }
    // QJsonObject keeps its keys sorted, as the Mac's encoder is told to.
    const QJsonObject record{{"timestamp", when.toUTC().toString(Qt::ISODate)},
                             {"tabs", list},
                             {"totalCostUSD", total},
                             {"totalTokens", tokens}};
    return QJsonDocument(record).toJson(QJsonDocument::Compact);
}

QString append(const QString& path, const QDateTime& when, const QList<TabCost>& tabs, int maxRecords) {
    if (tabs.isEmpty()) return {};
    QList<QByteArray> lines;
    QFile in(path);
    if (in.open(QIODevice::ReadOnly))
        for (const QByteArray& l : in.readAll().split('\n'))
            if (!l.trimmed().isEmpty()) lines << l;
    in.close();
    lines << recordLine(when, tabs);
    if (lines.size() > maxRecords) lines = lines.mid(lines.size() - maxRecords);
    QDir().mkpath(QFileInfo(path).absolutePath());
    QSaveFile out(path);
    if (!out.open(QIODevice::WriteOnly)) return out.errorString();
    for (const QByteArray& l : lines) out.write(l + "\n");
    if (!out.commit()) return out.errorString();
    return {};
}

} // namespace sessioncosts
