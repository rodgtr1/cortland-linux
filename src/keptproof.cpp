#include "keptproof.h"

#include "taskboard.h"

#include <QCoreApplication>
#include <QJsonValue>

#include <utility>

namespace keptproof {

namespace {

QJsonArray strings(const QStringList& list) { return QJsonArray::fromStringList(list); }

QStringList strings(const QJsonValue& v) {
    QStringList out;
    for (const QJsonValue& s : v.toArray()) out << s.toString();
    return out;
}

QJsonObject base(const Pane& pane) {
    QJsonObject e{{QStringLiteral("id"), pane.paneId + QLatin1Char('@') + QString::number(pane.closedAtMs)},
                  {QStringLiteral("paneId"), pane.paneId},
                  {QStringLiteral("closedAtMs"), double(pane.closedAtMs)},
                  {QStringLiteral("root"), pane.root}};
    if (!pane.name.isEmpty()) e[QStringLiteral("name")] = pane.name;
    if (!pane.branch.isEmpty()) e[QStringLiteral("branch")] = pane.branch;
    if (!pane.checksText.isEmpty()) e[QStringLiteral("checksText")] = pane.checksText;
    if (!pane.agent.isEmpty()) e[QStringLiteral("agent")] = pane.agent;
    if (!pane.tab.isEmpty()) e[QStringLiteral("tab")] = pane.tab;
    return e;
}

QString tr(const char* text) { return QCoreApplication::translate("KeptProof", text); }

// The agents by their command, and what people call them.
struct Agent {
    const char* name;
    const char* label;
};
constexpr Agent kAgents[] = {{"claude", "Claude"}, {"codex", "Codex"}, {"agy", "Antigravity"}, {"pi", "Pi"},
                             {"opencode", "OpenCode"}, {"gemini", "Gemini"}, {"amp", "Amp"}, {"droid", "Droid"},
                             {"cursor-agent", "Cursor"}, {"copilot", "Copilot"}, {"grok", "Grok"}};

QString known(const QString& command) {
    const QString name = command.section(QLatin1Char('/'), -1);
    if (name == QLatin1String("antigravity")) return QStringLiteral("agy");
    for (const Agent& a : kAgents)
        if (name == QLatin1String(a.name)) return name;
    return {};
}

QString agentLabel(const QString& name) {
    for (const Agent& a : kAgents)
        if (name == QLatin1String(a.name)) return QString::fromLatin1(a.label);
    return name;
}

}  // namespace

QString agentName(const QString& logPath, const QString& program, const QStringList& argv) {
    // Where each keeps its logs (sessionrecall::Roots).
    static constexpr std::pair<const char*, const char*> logs[] = {{"/.claude/projects/", "claude"},
                                                                   {"/.codex/sessions/", "codex"},
                                                                   {"/.gemini/antigravity-cli/", "agy"},
                                                                   {"/.pi/agent/sessions/", "pi"},
                                                                   {"/.grok/sessions/", "grok"}};
    for (const auto& [part, name] : logs)
        if (logPath.contains(QLatin1String(part))) return QString::fromLatin1(name);
    if (const QString name = known(program); !name.isEmpty()) return name;
    return known(argv.value(0));
}

QString from(const QJsonObject& e) {
    if (const QString task = e.value(QStringLiteral("task")).toString(); !task.isEmpty()) {
        const QString title = e.value(QStringLiteral("taskTitle")).toString();
        return title.isEmpty() ? task : title;
    }
    const QString agent = agentLabel(e.value(QStringLiteral("agent")).toString());
    const QString tab = e.value(QStringLiteral("tab")).toString();
    if (tab.isEmpty()) return agent;
    // In one go: a title may hold a "%1" of its own.
    return agent.isEmpty() ? tr("Tab %1").arg(tab) : tr("%1 · tab %2").arg(agent, tab);
}

QString label(const QJsonObject& e) {
    QString who = e.value(QStringLiteral("role")).toString();
    if (who.isEmpty()) who = e.value(QStringLiteral("name")).toString();
    if (who.isEmpty()) who = e.value(QStringLiteral("worker")).toString();
    const QString task = from(e);
    return who.isEmpty() ? task : task.isEmpty() ? who : who + QStringLiteral(" · ") + task;
}

QJsonObject fromWorker(const taskboard::Task& task, const taskboard::Worker& w, const Pane& pane,
                       const proof::Config& config) {
    if (taskboard::isQueueTask(task) || taskboard::atWork(w) || !w.changedKnown) return {};
    const proof::Proof sent = proof::stored(w.proof);
    QString askedFrom;
    const QStringList asked = proof::askedFor(task.request, w.part, task.workers.size() == 1, &askedFrom);
    proof::Signals sig;
    sig.changed = w.changed;
    sig.config = config;
    sig.hasProof = !sent.summary.isEmpty();
    sig.agentWantsCard = sent.wantCard;
    sig.requestAsks = proof::asksForProof(task.request) || proof::asksForProof(w.part);
    if (!sig.hasProof && proof::decide(sig).level != proof::Level::Card) return {};
    QString report;
    const QString label = taskboard::label(w);
    for (auto it = task.log.crbegin(); it != task.log.crend(); ++it)
        if (it->from == label && it->kind == QLatin1String("report")) {
            report = it->text;
            break;
        }
    QJsonObject e = base(pane);
    e[QStringLiteral("task")] = task.id;
    e[QStringLiteral("taskTitle")] = task.title;
    e[QStringLiteral("worker")] = w.id;
    e[QStringLiteral("role")] = w.role;
    e[QStringLiteral("proof")] = w.proof;
    e[QStringLiteral("changed")] = strings(w.changed);
    e[QStringLiteral("requestAsks")] = sig.requestAsks;
    e[QStringLiteral("asked")] = strings(asked);
    if (!asked.isEmpty()) e[QStringLiteral("askedFrom")] = askedFrom;
    if (!report.isEmpty()) e[QStringLiteral("report")] = report;
    return e;
}

QJsonObject fromPane(const QJsonObject& proofJson, const Pane& pane) {
    if (proof::stored(proofJson).summary.isEmpty()) return {};
    QJsonObject e = base(pane);
    e[QStringLiteral("proof")] = proofJson;
    e[QStringLiteral("changed")] = strings(pane.changed);
    return e;
}

Facts facts(const QJsonObject& e) {
    Facts f;
    f.sent = proof::stored(e.value(QStringLiteral("proof")).toObject());
    f.sent.asked = strings(e.value(QStringLiteral("asked")));
    f.sent.askedFrom = f.sent.asked.isEmpty() ? QString() : e.value(QStringLiteral("askedFrom")).toString();
    f.sig.changed = strings(e.value(QStringLiteral("changed")));
    f.sig.requestAsks = e.value(QStringLiteral("requestAsks")).toBool();
    f.sig.hasProof = !f.sent.summary.isEmpty();
    f.sig.agentWantsCard = f.sent.wantCard;
    f.report = e.value(QStringLiteral("report")).toString();
    return f;
}

bool add(QList<QJsonObject>* list, const QJsonObject& entry) {
    const QString id = entry.value(QStringLiteral("id")).toString();
    if (id.isEmpty()) return false;
    dismiss(list, id);
    list->prepend(entry);
    while (list->size() > kMax) list->removeLast();
    return true;
}

bool takeResults(QList<QJsonObject>* list, const QString& paneId, const proof::Proof& again) {
    bool changed = false;
    for (QJsonObject& e : *list) {
        if (e.value(QStringLiteral("paneId")).toString() != paneId) continue;
        proof::Proof p = proof::stored(e.value(QStringLiteral("proof")).toObject());
        if (!proof::takeResults(&p, again)) continue;
        e[QStringLiteral("proof")] = proof::toJson(p);
        changed = true;
    }
    return changed;
}

bool dismiss(QList<QJsonObject>* list, const QString& id) {
    for (int i = 0; i < list->size(); ++i)
        if (list->at(i).value(QStringLiteral("id")).toString() == id) {
            list->removeAt(i);
            return true;
        }
    return false;
}

QJsonArray toJson(const QList<QJsonObject>& list) {
    QJsonArray out;
    for (const QJsonObject& e : list) out << e;
    return out;
}

QList<QJsonObject> fromJson(const QJsonArray& array) {
    QList<QJsonObject> out;
    for (const QJsonValue& v : array) {
        const QJsonObject e = v.toObject();
        if (e.value(QStringLiteral("id")).toString().isEmpty()) continue;
        out << e;
        if (out.size() == kMax) break;
    }
    return out;
}

}  // namespace keptproof
