#include "barstatus.h"

#include <QJsonArray>
#include <QStringList>

namespace barstatus {

static QString elapsed(qint64 s) {
    if (s < 60) return QStringLiteral("%1s").arg(s);
    if (s < 3600) return QStringLiteral("%1m").arg(s / 60);
    return QStringLiteral("%1h %2m").arg(s / 3600).arg((s % 3600) / 60);
}

QJsonObject render(const QJsonObject& summary, bool running) {
    if (!running)
        return {{"text", ""}, {"alt", "off"}, {"class", "off"}, {"tooltip", "Cortland isn't running"},
                {"working", 0}, {"attention", 0}, {"ready", 0}, {"done", 0}, {"failed", 0}, {"approvals", 0}};
    const int working = summary.value("working").toInt();
    const int ready = summary.value("ready").toInt();
    const int done = summary.value("done").toInt();
    const int failed = summary.value("failed").toInt();
    const int approvals = summary.value("approvals").toInt();
    const int attention = ready + approvals;

    QStringList text;
    if (attention > 0) text << QStringLiteral("●%1").arg(attention);
    if (working > 0) text << QStringLiteral("◐%1").arg(working);

    const QString state = attention > 0 ? "attention" : working > 0 ? "working" : done > 0 ? "done" : "idle";

    // Needs you first, then working, then finished.
    QStringList lines;
    if (approvals > 0)
        lines << (approvals == 1 ? QStringLiteral("1 edit waiting for review")
                                 : QStringLiteral("%1 edits waiting for review").arg(approvals));
    static const QStringList order{"ready", "working", "done"};
    static const QHash<QString, QString> label{{"ready", "Needs you"}, {"working", "Working"}, {"done", "Finished"}};
    for (const QString& s : order) {
        for (const QJsonValue& v : summary.value("agents").toArray()) {
            const QJsonObject a = v.toObject();
            if (a.value("state").toString() != s) continue;
            QString who = a.value("name").toString();
            if (who.isEmpty()) who = a.value("tab").toString();
            if (who.isEmpty()) who = QStringLiteral("Agent");
            QString line = label.value(s) + ": " + who;
            if (a.contains("agent")) line += " (" + a.value("agent").toString() + ")";
            line += " · " + elapsed(qint64(a.value("since_s").toDouble()));
            lines << line;
        }
    }
    if (failed > 0) lines << (failed == 1 ? QStringLiteral("1 failed command") : QStringLiteral("%1 failed commands").arg(failed));
    if (lines.isEmpty()) lines << QStringLiteral("No agents running");

    return {{"text", text.join(' ')}, {"alt", state}, {"class", state}, {"tooltip", lines.join('\n')},
            {"working", working}, {"attention", attention}, {"ready", ready}, {"done", done},
            {"failed", failed}, {"approvals", approvals}};
}

} // namespace barstatus
