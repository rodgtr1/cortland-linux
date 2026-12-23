// Checks GitHub stopped, and what came of Re-run CI (queuererun.h;
// docs/queue.md, "A check GitHub stopped").

#include "queuererun.h"

#include <QJsonDocument>
#include <QJsonObject>
#include <QRegularExpression>
#include <QSet>

#include <algorithm>

namespace queue {

namespace {

QString str(const QJsonObject& o, const char* k) { return o.value(QLatin1String(k)).toString(); }

}  // namespace

StopReason stopReason(const QByteArray& job, const QByteArray& annotations) {
    const QJsonObject j = QJsonDocument::fromJson(job).object();
    const QJsonValue steps = j.value(QStringLiteral("steps"));
    if (!steps.isArray() || !steps.toArray().isEmpty()) return {};
    const QJsonArray notes = QJsonDocument::fromJson(annotations).array();
    const bool notAcquired = std::any_of(notes.cbegin(), notes.cend(), [](const QJsonValue& n) {
        return str(n.toObject(), "message").contains(QLatin1String("job was not acquired by runner"), Qt::CaseInsensitive);
    });
    if (!notAcquired) return {};
    QSet<QString> systems;
    for (const QJsonValue& v : j.value(QStringLiteral("labels")).toArray()) {
        const QString label = v.toString().toLower();
        if (label.startsWith(QLatin1String("macos"))) systems.insert(QStringLiteral("macOS"));
        if (label.startsWith(QLatin1String("ubuntu")) || label.startsWith(QLatin1String("linux"))) systems.insert(QStringLiteral("Linux"));
        if (label.startsWith(QLatin1String("windows"))) systems.insert(QStringLiteral("Windows"));
    }
    return {true, systems.size() == 1 ? *systems.cbegin() : QString()};
}

bool isStopped(const QJsonValue& check) { return !str(check.toObject(), "stopped").isEmpty(); }

QJsonArray withStopReasons(const QJsonArray& checks, const QHash<QString, StopReason>& reasons) {
    QJsonArray out;
    for (const QJsonValue& v : checks) {
        QJsonObject c = v.toObject();
        const StopReason r = isStopped(v) ? reasons.value(str(c, "url")) : StopReason();
        if (r.noRunner) {
            c[QStringLiteral("stopped")] = QStringLiteral("no_runner");
            if (!r.system.isEmpty()) c[QStringLiteral("runner")] = r.system;
            c[QStringLiteral("summary")] = r.system.isEmpty() ? QStringLiteral("no runner found")
                                                              : QStringLiteral("no %1 runner found").arg(r.system);
        }
        out << c;
    }
    return out;
}

RemotePr withReruns(RemotePr pr, const QHash<QString, Rerun>& reruns) {
    if (reruns.isEmpty()) return pr;
    QJsonArray checks;
    bool fail = false, pending = false;
    for (const QJsonValue& v : std::as_const(pr.checkList)) {
        QJsonObject c = v.toObject();
        const auto r = reruns.constFind(str(c, "url"));
        if (str(c, "state") == QLatin1String("fail") && r != reruns.cend()) {
            if (r->error.isEmpty()) {
                c.remove(QStringLiteral("stopped"));
                c.remove(QStringLiteral("runner"));
                c[QStringLiteral("state")] = QStringLiteral("pending");
                c[QStringLiteral("summary")] = QStringLiteral("waiting");
            } else {
                c[QStringLiteral("rerun_error")] = r->error;
            }
        }
        fail = fail || str(c, "state") == QLatin1String("fail");
        pending = pending || str(c, "state") == QLatin1String("pending");
        checks << c;
    }
    pr.checkList = checks;
    if (pr.checks == QLatin1String("fail") && !fail) pr.checks = pending ? QStringLiteral("pending") : QStringLiteral("pass");
    return pr;
}

RemotePr withBranchUpdate(RemotePr pr, const BranchUpdate& update) {
    if (update.head.isEmpty() || update.head != pr.headRefOid) return pr;
    pr.updating = update.error.isEmpty();
    pr.updateError = update.error;
    return pr;
}

QString updateRefusal(const QString& output) {
    static const QRegularExpression before(QStringLiteral("\\Agh:\\s*")), code(QStringLiteral("\\s*\\(HTTP \\d+\\)\\z"));
    QString line = output.trimmed().section(QLatin1Char('\n'), 0, 0).trimmed();
    line.remove(before).remove(code);
    return line.isEmpty() ? QStringLiteral("gh failed") : line;
}

QString rerunRefusal(const QString& output) {
    static const QRegularExpression before(QStringLiteral("\\A(?:.*cannot be rerun; |failed to rerun:\\s*)")),
        code(QStringLiteral("\\AHTTP \\d+:\\s*")), link(QStringLiteral("\\s*\\(https://\\S+\\)\\z"));
    QString line = output.trimmed().section(QLatin1Char('\n'), 0, 0).trimmed();
    line.remove(before).remove(code).remove(link);
    return line.isEmpty() ? QStringLiteral("gh failed") : line;
}

}  // namespace queue
