#include "automation.h"
#include "verify.h"
#include "turnsnapshots.h"

#include <QQuickWindow>

#include "approvals.h"
#include "agentquestion.h"
#include "ipcserver.h"
#include "agentmail.h"
#include "agentinbox.h"
#include "multiwindow.h"
#include "panelayout.h"
#include "daemonprotocol.h"
#include "panenames.h"
#include "queuenext.h"
#include "sandbox.h"
#include "sessioncosts.h"
#include "sessionrecall.h"
#include "taskboard.h"
#include "telemetrycore.h"
#include "weblink.h"
#include "worktrees.h"

#include <QFutureWatcher>
#include <QtConcurrent/QtConcurrentRun>
#include "terminalview.h"

#include <QDateTime>
#include <QDir>
#include <QFileInfo>
#include <QJsonArray>
#include <QJsonDocument>
#include <QRegularExpression>
#include <QTimer>
#include <QSet>
#include <algorithm>
#include <cmath>
#include <limits>
#include <memory>

namespace {

Automation* g_instance = nullptr;
QString g_socketPath;

QString isoNow(const QDateTime& t = QDateTime::currentDateTimeUtc()) {
    return t.toUTC().toString(Qt::ISODateWithMs);
}

QJsonObject ok() { return {{"ok", true}}; }
QJsonObject ok(const QJsonObject& result) { return {{"ok", true}, {"result", result}}; }
QJsonObject fail(const QString& message) { return {{"ok", false}, {"error", message}}; }

bool isUuid(const QString& s) {
    static const QRegularExpression re(
        "^[0-9a-fA-F]{8}-[0-9a-fA-F]{4}-[0-9a-fA-F]{4}-[0-9a-fA-F]{4}-[0-9a-fA-F]{12}$");
    return re.match(s).hasMatch();
}

// Every key the protocol defines, with its JSON type. A wrong type anywhere
// rejects the whole request, as the Mac server's strict decoder does.
bool typesValid(const QJsonObject& r) {
    static const QStringList strings = {"action", "path", "old", "new", "cwd", "pane_id", "direction", "text",
                                        "key", "source", "since", "status", "match", "format", "worktree",
                                        "type", "telemetry", "name", "task", "role", "part",
                                        "done_when", "exec", "log_path", "agent", "remember", "new_tab_title",
                                        "replaces", "spawn_token"};
    static const QStringList bools = {"focus", "force", "backlog", "report", "brief", "sandbox", "sandbox_network",
                                      "raise", "accepted", "wait", "sandbox_trust", "close_tab",
                                      "inherit_sandbox", "exited"};
    static const QStringList ints = {"lines", "timeout_ms", "protocol_version", "age_ms"};
    const QString action = r.value("action").toString();
    for (auto it = r.begin(); it != r.end(); ++it) {
        const QJsonValue v = it.value();
        if (v.isNull()) continue;
        if (it.key() == "id") {
            if (action == "approval_resolve") {
                if (!v.isDouble() || std::floor(v.toDouble()) != v.toDouble()) return false;
            } else if (!v.isString()) {
                return false;
            }
            continue;
        }
        if (strings.contains(it.key()) && !v.isString()) return false;
        if (bools.contains(it.key()) && !v.isBool()) return false;
        if (ints.contains(it.key())) {
            if (!v.isDouble() || std::floor(v.toDouble()) != v.toDouble()) return false;
        }
        if (it.key() == "command") {
            if (!v.isArray()) return false;
            for (const QJsonValue& e : v.toArray())
                if (!e.isString()) return false;
        }
    }
    return r.value("action").isString();
}

QString validatedDirectory(const QString& path) {
    if (!path.startsWith('/')) return {};
    const QFileInfo info(path);
    const QString resolved = info.canonicalFilePath();
    if (resolved.isEmpty() || !QFileInfo(resolved).isDir()) return {};
    return resolved;
}

std::optional<telemetry::TranscriptUsage> usageFrom(const QVariantMap& u) {
    if (u.isEmpty()) return std::nullopt;
    return telemetry::TranscriptUsage::fromJson(QJsonObject::fromVariantMap(u));
}

// Runs blocking git work off the main thread and hands the result back on it.
template <typename Work, typename Done>
void inBackground(QObject* owner, Work work, Done done) {
    using R = decltype(work());
    auto* watcher = new QFutureWatcher<R>(owner);
    QObject::connect(watcher, &QFutureWatcher<R>::finished, owner, [watcher, done] {
        done(watcher->result());
        watcher->deleteLater();
    });
    watcher->setFuture(QtConcurrent::run(work));
}

QList<QJsonObject> objects(const QJsonArray& a) {
    QList<QJsonObject> out;
    for (const QJsonValue& v : a) out << v.toObject();
    return out;
}

} // namespace

Automation::Automation(QObject* parent) : QObject(parent), m_rates(telemetry::defaultRates()) {
    g_instance = this;
    // The panel's rows change with states, usage, and panes coming and going;
    // the elapsed times change on their own, so refresh them every few seconds.
    connect(this, &Automation::agentStatesChanged, this, &Automation::agentRowsChanged);
    connect(this, &Automation::telemetryChanged, this, &Automation::agentRowsChanged);
    auto* tick = new QTimer(this);
    tick->setInterval(5000);
    connect(tick, &QTimer::timeout, this, &Automation::agentRowsChanged);
    tick->start();
    auto* files = new QTimer(this);
    files->setInterval(60 * 60 * 1000);
    connect(files, &QTimer::timeout, this, &Automation::tidyProofFiles);
    files->start();
    // The inbox's model follows the rows once per burst of changes.
    m_inboxModel = new AgentInboxModel(this);
    connect(this, &Automation::agentRowsChanged, this, [this] {
        if (m_inboxRefreshQueued) return;
        m_inboxRefreshQueued = true;
        QTimer::singleShot(0, this, &Automation::refreshInbox);
    });
}

Automation::~Automation() {
    if (g_instance == this) g_instance = nullptr;
}

Automation* Automation::instance() { return g_instance; }

QString Automation::socketPath() {
    return g_socketPath.isEmpty() ? QDir::homePath() + "/.config/cortland/cortland.sock" : g_socketPath;
}

void Automation::setSocketPath(const QString& path) { g_socketPath = path; }

QString Automation::sandboxSocketPath() { return cortlandd::sandboxControlSocketPath(socketPath()); }

void Automation::registerPane(TerminalView* view) {
    const QString id = view->paneId();
    if (id.isEmpty() || m_panes.value(id) == view) return;
    m_panes.insert(id, view);
    if (!m_order.contains(id)) m_order << id;
    if (!m_registeredAt.contains(id)) m_registeredAt.insert(id, QDateTime::currentDateTimeUtc());
    // A headless session opened in a pane here is a pane now (its running
    // time still counts from when it started).
    if (const auto h = m_headless.constFind(id); h != m_headless.cend() && h->startedAt.isValid())
        m_registeredAt.insert(id, h->startedAt);
    // The agent view's pane only shows a headless session: it stays one.
    if (id != m_agentViewPane && m_headless.contains(id)) {
        // A queue worker's checks stay cortlandd's, and on its row.
        if (const QVariantMap checks = m_headless.take(id).checks; !checks.isEmpty() && checksElsewhere(id))
            m_tabChecks.insert(id, checks);
        if (m_daemonRunsChecks && m_daemonRunsChecks()) m_fromHeadless.insert(id, QDateTime::currentDateTimeUtc());
        m_headlessOrder.removeAll(id);
        emit agentRowsChanged();
    }
    // (Qt::UniqueConnection can't be used with a lambda; the check above
    // keeps a view from being connected twice.)
    connect(view, &TerminalView::agentStateChanged, this, [this, view, id] {
        if (view->agentState() == "working") m_askedChecks.remove(id);  // its next turn
        onAgentState(view);
    });
    connect(view, &TerminalView::runningChanged, this, [this, id] { passOnReleasedChecks(id); });
    if (m_mailHeld.contains(id)) m_mailHeld[id] = false;  // not in this view yet
    connect(view, &TerminalView::noticeChanged, this, [this, id] { showMailHeld(id); });
    showMailHeld(id);
    connect(view, &TerminalView::commandCompleted, this,
            [this, view](const QString& command, int exitCode, double duration, bool recorded) {
                QJsonObject e{{"type", "command"}, {"pane_id", view->paneId()}, {"exit_code", exitCode},
                              {"at", isoNow()}};
                if (!view->tabId().isEmpty()) e["tab_id"] = view->tabId();
                if (recorded || !command.isEmpty()) e["command"] = command;
                if (duration >= 0) e["duration"] = duration;
                broadcast(e);
                m_lastCommand[view->paneId()] = {exitCode, duration};
                // The shell got its prompt back, so whatever agent session the
                // pane was in has ended; its title goes with it. Not when it's
                // an old command, seen again as cortlandd replays the pane: the
                // log cortlandd gave is of an agent started since.
                if (!view->replaying()) {
                    m_paneLog.remove(view->paneId());
                    if (!view->daemonSessionId().isEmpty()) {
                        emit shellCommandFinished(view->daemonSessionId());
                        emit commandEvent(e);
                    }
                }
                // A failure in the pane the person is looking at needs no
                // reminder; anywhere else it waits for a visit.
                // One replayed by cortlandd is old news and leaves the mark be.
                const bool watched = view->hasActiveFocus() && view->window() && view->window()->isActive();
                if (view->replaying()) {
                    // Nothing to mark or clear.
                } else if (exitCode == 0) {
                    if (m_failedAt.remove(view->paneId())) emit failureMarkChanged(view->paneId(), false);
                } else if (!watched && !m_failedAt.contains(view->paneId())) {
                    m_failedAt.insert(view->paneId(), QDateTime::currentDateTimeUtc());
                    emit failureMarkChanged(view->paneId(), true);
                }
                emit agentRowsChanged();
            });
    connect(view, &QObject::destroyed, this, [this, id, view] {
        // Another view has this pane id now (the agent view's session was
        // kept in a tab): nothing of the pane's is gone.
        if (TerminalView* now = m_panes.value(id).data(); now && now != view) return;
        // The agent view closed: its session runs on, headless, and its
        // worker is still open. Only the view is gone.
        if (m_headless.contains(id)) {
            m_panes.remove(id);
            m_order.removeAll(id);
            emit agentRowsChanged();
            return;
        }
        // Its finished proof stays reachable (keptproof.h).
        keepLocally(id);
        m_paneLog.remove(id);
        m_parentOf.remove(id);
        for (auto it = m_parentOf.begin(); it != m_parentOf.end();)
            it = it.value() == id ? m_parentOf.erase(it) : std::next(it);
        m_outbox.remove(id);
        m_childEvents.remove(id);
        for (taskboard::Task& t : m_tasks) {
            for (taskboard::Worker& w : t.workers) {
                if (w.paneId != id || w.status == "closed") continue;
                w.status = w.status == "accepted" ? "accepted, closed" : "closed";
                saveTask(t);
            }
        }
        for (int i = m_childWaiters.size() - 1; i >= 0; --i) {
            if (m_childWaiters[i].lead != id) continue;
            const ChildWaiter w = m_childWaiters.takeAt(i);
            if (w.timer) w.timer->stop();
            if (w.connection) w.connection->reply(fail("Pane closed while waiting"));
        }
        m_panes.remove(id);
        m_order.removeAll(id);
        m_releasedChecks.remove(id);
        m_tabChecks.remove(id);
        m_askedChecks.remove(id);
        m_lastAgentEvent.remove(id);
        m_failedAt.remove(id);
        m_lastCommand.remove(id);
        m_paneProofs.remove(id);
        emit agentRowsChanged();
    });
    connect(view, &TerminalView::tabIdChanged, this, &Automation::agentRowsChanged);
    connect(view, &TerminalView::paneNameChanged, this, &Automation::agentRowsChanged);
    connect(view, &TerminalView::finished, this, [this, view](int code) { onPaneFinished(view, code); });
    connect(view, &TerminalView::workingDirectoryChanged, this, &Automation::agentRowsChanged);
    emit paneRegistered(view);
    emit agentRowsChanged();
}

QString Automation::lastCommandSummary(const QString& paneId) const {
    const auto last = m_lastCommand.constFind(paneId);
    if (last == m_lastCommand.cend()) return QString();
    return tr("Last command: %1").arg(commandOutcome(last->exitCode, last->duration));
}

QString Automation::commandOutcome(int exitCode, double duration) {
    const QString outcome = (exitCode == 0 ? tr("✓ exit %1") : tr("✗ exit %1")).arg(exitCode);
    if (duration < 0) return outcome;
    // In tenths first, so 59.97 s is "1m 0s" and not "60.0s".
    const qint64 tenths = qRound64(duration * 10);
    if (tenths < 600) return tr("%1 · %2s").arg(outcome, QString::number(tenths / 10.0, 'f', 1));
    return tr("%1 · %2m %3s").arg(outcome).arg(tenths / 600).arg(tenths % 600 / 10);
}

TerminalView* Automation::pane(const QString& id) const { return m_panes.value(id.toLower()).data(); }

QList<TerminalView*> Automation::panes() const {
    QList<TerminalView*> out;
    for (const QString& id : m_order)
        if (auto* v = m_panes.value(id).data()) out << v;
    return out;
}

QString Automation::paneLabel(const QString& paneId) const {
    TerminalView* view = pane(paneId);
    if (!view) return tr("Unknown pane");
    QString title = m_tabTitles.value(view->tabId());
    if (title.isEmpty()) title = view->title();
    int count = 0;
    for (TerminalView* v : panes())
        if (v->tabId() == view->tabId()) ++count;
    if (!view->paneName().isEmpty()) return tr("%1 · %2").arg(title, view->paneName());
    return count > 1 ? tr("%1 · #%2").arg(title, shortIdOf(paneId)) : title;
}

QString Automation::shortIdOf(const QString& paneId) const {
    QStringList ids;
    for (TerminalView* v : panes()) ids << v->paneId();
    return panenames::shortId(paneId, ids);
}

QVariantMap Automation::shortIds() const {
    QStringList ids;
    for (TerminalView* v : panes()) ids << v->paneId();
    QVariantMap out;
    for (const QString& id : ids) out.insert(id, panenames::shortId(id, ids));
    return out;
}

QList<panenames::Pane> Automation::paneDirectory() const {
    QList<panenames::Pane> out;
    for (TerminalView* v : panes()) {
        QString alias;
        for (const taskboard::Task& t : m_tasks)
            if (const taskboard::Worker* w = t.workerForPane(v->paneId())) alias = w->id;
        out << panenames::Pane{v->paneId(), v->paneName(), v->tabId(), m_tabTitles.value(v->tabId()), alias,
                               v->processExited()};
    }
    return out;
}

QString Automation::renamePane(const QString& paneId, const QString& name) { return giveName(paneId, name, {}); }

QString Automation::giveName(const QString& paneId, const QString& name, const QString& replaces) {
    TerminalView* v = pane(paneId);
    if (!v) return tr("Pane not found");
    QString error;
    const QString normalized = panenames::normalized(name, &error);
    if (normalized.isNull()) return error;
    const QList<panenames::Pane> dir = paneDirectory();
    if (const QString holder = panenames::holderOf(normalized, dir, v->paneId(), replaces); !holder.isEmpty())
        return panenames::takenMessage(normalized, holder, dir);
    for (TerminalView* other : panes())
        if (other != v && shortIdOf(other->paneId()).compare(normalized, Qt::CaseInsensitive) == 0)
            return tr("\"%1\" is pane #%1's short id; pick another name").arg(normalized);
    // Taken over from an exited pane, or the one this pane replaces: one
    // pane holds a name.
    for (const QString& stale : panenames::staleHolders(normalized, dir, v->paneId(), replaces))
        if (TerminalView* old = pane(stale)) old->setPaneName(QString());
    v->setPaneName(normalized);
    return {};
}

QString Automation::nameTaken(const QString& name, const QString& replaces) const {
    const QList<panenames::Pane> dir = paneDirectory();
    const QString holder = panenames::holderOf(name, dir, {}, replaces);
    return holder.isEmpty() ? QString() : panenames::takenMessage(name, holder, dir);
}

int Automation::tabPaneCount(const QString& tabId) const {
    int n = 0;
    for (TerminalView* v : panes())
        if (v->tabId() == tabId) ++n;
    return n;
}

QJsonObject Automation::paneInfo(TerminalView* v) const {
    QJsonObject o{{"pane_id", v->paneId()}, {"short_id", shortIdOf(v->paneId())}, {"tab_id", v->tabId()},
                  {"type", "terminal"},
                  {"focused", v->paneId() == m_currentPaneId}, {"agent_status", v->agentState()}};
    const QString cwd = v->workingDirectory();
    if (!cwd.isEmpty() && cwd != "~") o["cwd"] = cwd;
    if (v->processId() > 0) o["process_id"] = qint64(v->processId());
    if (!v->paneName().isEmpty()) o["name"] = v->paneName();
    o["sandboxed"] = v->sandboxed();
    if (v->sandboxed() && !v->sandboxRoot().isEmpty()) o["sandbox_root"] = v->sandboxRoot();
    if (const QString parent = m_parentOf.value(v->paneId()); !parent.isEmpty()) o["parent"] = parent;
    for (const taskboard::Task& t : m_tasks) {
        if (const taskboard::Worker* w = t.workerForPane(v->paneId())) {
            o["task"] = t.id;
            o["worker"] = w->id;
            if (!w->role.isEmpty()) o["role"] = w->role;
            o["task_status"] = w->status;
        } else if (t.leadPane == v->paneId() && !t.done) {
            o["leads"] = t.id;
        }
    }
    if (const QString tab = m_tabTitles.value(v->tabId()); !tab.isEmpty()) o["tab"] = tab;
    return o;
}

QJsonObject Automation::agentListItem(TerminalView* v, const QDateTime& now) const {
    QJsonObject a{{"pane_id", v->paneId()}, {"tab_id", v->tabId()},
                  {"tab", m_tabTitles.value(v->tabId())}, {"state", v->agentState()},
                  {"since_s", qMax<qint64>(0, v->agent()->changedAt().secsTo(now))}};
    if (const auto u = usageFrom(m_telemetry.value(v->paneId()))) {
        if (u->model) a["agent"] = telemetry::shortModel(*u->model);
        if (const auto cost = telemetry::estimatedCostUSD(*u, m_rates)) a["cost_usd"] = *cost;
    }
    if (!v->paneName().isEmpty()) a["name"] = v->paneName();
    // The branch of a linked worktree the agent works in, as on the Mac.
    if (v->inWorktree() && !v->branch().isEmpty()) a["worktree"] = v->branch();
    return a;
}

void Automation::tabTitleChanged(const QString& tabId, const QString& title, bool custom) {
    if (m_tabTitles.value(tabId) == title && m_customTitledTabs.contains(tabId) == custom) return;
    m_tabTitles[tabId] = title;
    if (custom) m_customTitledTabs.insert(tabId);
    else m_customTitledTabs.remove(tabId);
    emit agentRowsChanged();
}

void Automation::setSessionTitles(sessionrecall::LiveTitleQueue* titles) {
    if (titles == m_titles) return;
    if (m_titles) disconnect(m_titles, nullptr, this, nullptr);
    m_titles = titles;
    m_sessionTitles.clear();
    emit agentRowsChanged();
    if (!titles) return;
    connect(titles, &sessionrecall::LiveTitleQueue::titled, this, [this](const QString& logPath, const QString& title) {
        if (m_sessionTitles.value(logPath) == title) return;
        m_sessionTitles.insert(logPath, title);
        emit agentRowsChanged();
    });
}

QString Automation::sessionTitleOf(const QString& tabId, const QList<TerminalView*>& views) const {
    if (m_customTitledTabs.contains(tabId)) return {};
    auto titleOf = [this](const TerminalView* v) { return m_sessionTitles.value(m_paneLog.value(v->paneId())); };
    // The same rule the context bar follows, so the row doesn't flicker
    // between panes as their states change.
    for (const TerminalView* v : views)
        if (v->paneId() == m_currentPaneId)
            if (const QString t = titleOf(v); !t.isEmpty()) return t;
    for (const TerminalView* v : views)
        if (const QString t = titleOf(v); !t.isEmpty()) return t;
    return {};
}

namespace {

int attentionRank(const QString& state) {
    if (state == "ready") return 3;
    if (state == "working") return 2;
    if (state == "done") return 1;
    return 0;
}

} // namespace

QVariantList Automation::agentRows() const {
    QVariantList rows;
    const QDateTime now = QDateTime::currentDateTimeUtc();
    for (TerminalView* v : panes()) {
        const QVariantMap usage = m_telemetry.value(v->paneId());
        const QString state = v->agentState();
        // A pane belongs in the panel once an agent has shown up in it: it
        // reported a state, or it reported usage.
        if (state == "idle" && usage.isEmpty() && !m_lastAgentEvent.contains(v->paneId())) continue;
        QVariantMap row{{"paneId", v->paneId()}, {"tabId", v->tabId()}, {"state", state},
                        {"tab", m_tabTitles.value(v->tabId())}, {"name", v->paneName()},
                        {"directory", QFileInfo(v->workingDirectory()).fileName()},
                        {"sandboxed", v->sandboxed()},
                        {"sinceSeconds", qMax<qint64>(0, v->agent()->changedAt().secsTo(now))}};
        if (const auto u = usageFrom(usage)) {
            if (u->model) row["model"] = telemetry::shortModel(*u->model);
            if (const auto fraction = u->contextFraction()) {
                row["contextFraction"] = *fraction;
                row["contextTokens"] = u->contextTokens;
                row["contextWindow"] = u->contextWindow();
            }
            if (const auto cost = telemetry::estimatedCostUSD(*u, m_rates)) row["costUsd"] = *cost;
            row["turns"] = u->userPrompts;
        }
        rows << row;
    }
    return rows;
}

QString Automation::nextAttentionPane(const QString& fromPaneId, bool fromBar) const {
    QStringList ids;
    QHash<QString, QString> states;
    for (TerminalView* v : panes()) {
        ids << v->paneId();
        states.insert(v->paneId(), v->agentState());
    }
    if (fromBar) {
        for (const QString& id : m_headlessOrder) {
            const auto h = m_headless.constFind(id);
            if (h == m_headless.cend() || h->exited || states.contains(id)) continue;
            ids << id;
            states.insert(id, h->state);
        }
    }
    const int start = std::max(0, int(ids.indexOf(fromPaneId)));
    auto wants = [&](const QString& id, const QString& what) {
        return what == "failed" ? m_failedAt.contains(id) : states.value(id) == what;
    };
    for (const QString& what : fromBar ? QStringList{"ready", "working", "failed", "done"}
                                       : QStringList{"ready", "failed", "done", "working"}) {
        for (int i = 1; i <= ids.size(); ++i) {
            const QString& id = ids[(start + i) % ids.size()];
            if (id != fromPaneId && wants(id, what)) return id;
        }
        if (fromBar && what == "working" && wants(fromPaneId, what)) return fromPaneId;
    }
    return {};
}

void Automation::setTabOrder(const QStringList& order) {
    if (order == m_tabOrder) return;
    m_tabOrder = order;
    emit agentRowsChanged();
}

// The billed panes of the tabs in `tabIds` (all tabs when empty), one entry
// each, titled by their tab ("api · pane 2" when a tab has several).
static QList<sessioncosts::TabCost> costsOf(const QList<TerminalView*>& all, const QStringList& tabIds,
                                            const QHash<QString, QVariantMap>& telemetryByPane,
                                            const QHash<QString, QString>& tabTitles,
                                            const telemetry::RateCard& rates) {
    QList<sessioncosts::TabCost> out;
    QStringList tabs = tabIds;
    if (tabs.isEmpty())
        for (TerminalView* v : all)
            if (!tabs.contains(v->tabId())) tabs << v->tabId();
    for (const QString& tab : tabs) {
        QList<TerminalView*> panes;
        for (TerminalView* v : all)
            if (v->tabId() == tab) panes << v;
        QList<std::pair<int, telemetry::TranscriptUsage>> billed;
        for (int i = 0; i < panes.size(); ++i)
            if (const auto u = usageFrom(telemetryByPane.value(panes[i]->paneId())); u && u->assistantResponses > 0)
                billed << std::pair{i, *u};
        for (const auto& [index, u] : billed) {
            sessioncosts::TabCost c;
            c.title = tabTitles.value(tab);
            if (billed.size() > 1) c.title += QStringLiteral(" · pane %1").arg(index + 1);
            if (u.model) c.model = *u.model;
            c.tokens = u.totalTokens();
            c.costUSD = telemetry::estimatedCostUSD(u, rates);
            out << c;
        }
    }
    return out;
}

void Automation::recordTabCosts(const QString& tabId) {
    const auto costs = costsOf(panes(), {tabId}, m_telemetry, m_tabTitles, m_rates);
    const QString error = sessioncosts::append(sessioncosts::defaultPath(), QDateTime::currentDateTimeUtc(), costs);
    if (!error.isEmpty()) qWarning() << "Couldn't record session costs:" << error;
}

void Automation::recordAllCosts() {
    const auto costs = costsOf(panes(), {}, m_telemetry, m_tabTitles, m_rates);
    const QString error = sessioncosts::append(sessioncosts::defaultPath(), QDateTime::currentDateTimeUtc(), costs);
    if (!error.isEmpty()) qWarning() << "Couldn't record session costs:" << error;
}

void Automation::acknowledgeFailure(const QString& paneId) {
    if (m_failedAt.remove(paneId)) {
        emit failureMarkChanged(paneId, false);
        emit agentRowsChanged();
    }
}

namespace {

// "21s", "6m 3s", "1h 12m".
QString elapsed(qint64 s) {
    if (s < 60) return QStringLiteral("%1s").arg(s);
    if (s < 3600) return QStringLiteral("%1m %2s").arg(s / 60).arg(s % 60);
    return QStringLiteral("%1h %2m").arg(s / 3600).arg((s % 3600) / 60);
}

// "opus-4.8 · $0.36 · 17t", with the cost left out for a model the rate
// card doesn't know, and its tooltip.
QVariantMap telemetryLine(const telemetry::TranscriptUsage& u, const telemetry::RateCard& rates) {
    QStringList parts;
    if (u.model) parts << telemetry::shortModel(*u.model);
    if (const auto cost = telemetry::estimatedCostUSD(u, rates)) parts << telemetry::formatCost(*cost);
    parts << QStringLiteral("%1t").arg(u.userPrompts);
    QStringList tip{QStringLiteral("in %1 \u00b7 out %2")
                        .arg(telemetry::compactTokens(u.totalInputTokens()), telemetry::compactTokens(u.outputTokens))};
    if (u.cacheReadTokens > 0) tip << QStringLiteral("cache read %1").arg(telemetry::compactTokens(u.cacheReadTokens));
    tip << QStringLiteral("%1 responses \u00b7 %2 prompts").arg(u.assistantResponses).arg(u.userPrompts);
    return {{"text", parts.join(QStringLiteral(" \u00b7 "))}, {"tooltip", tip.join('\n')}};
}

} // namespace

QVariantList Automation::agentTabs() const {
    const QDateTime now = QDateTime::currentDateTimeUtc();
    // Panes by tab, in pane order.
    QStringList tabs;
    QHash<QString, QList<TerminalView*>> byTab;
    for (TerminalView* v : panes()) {
        if (v->tabId().isEmpty()) continue;
        if (!byTab.contains(v->tabId())) tabs << v->tabId();
        byTab[v->tabId()] << v;
    }
    struct Row {
        int bucket;
        int order;
        QVariantMap map;
    };
    QList<Row> rows;
    for (const QString& tabId : tabs) {
        const QList<TerminalView*>& views = byTab[tabId];
        const QString state = tabState(tabId);
        QDateTime failedSince;
        for (TerminalView* v : views)
            if (m_failedAt.contains(v->paneId()) && (!failedSince.isValid() || m_failedAt[v->paneId()] < failedSince))
                failedSince = m_failedAt[v->paneId()];
        const taskboard::Task* task = taskOfTab(tabId);
        if (state == "idle" && !failedSince.isValid() && !task) continue;

        // The headline: the agent's state wins over a failed command. Its
        // clock runs from when the longest-waiting pane entered that state.
        QString headline = state;
        qint64 since = 0;
        if (state == "idle" && !failedSince.isValid()) {
            headline = "task";  // only the open task keeps this row
        } else if (state != "idle") {
            for (TerminalView* v : views)
                if (v->agentState() == state) since = std::max(since, v->agent()->changedAt().secsTo(now));
        } else {
            headline = "failed";
            since = failedSince.secsTo(now);
        }
        static const QHash<QString, QString> labels{{"ready", tr("Needs input")}, {"working", tr("Working")},
                                                    {"done", tr("Done")}, {"failed", tr("Command failed")}};
        const QString detail = headline == "task" ? tr("Lead idle")
                                                  : labels.value(headline) + QStringLiteral(" \u00b7 ") + elapsed(std::max<qint64>(0, since));
        QVariantMap row{{"tabId", tabId},
                        {"paneId", views.first()->paneId()},
                        {"title", m_tabTitles.value(tabId)},
                        {"state", headline},
                        {"detail", detail}};
        if (const QString t = sessionTitleOf(tabId, views); !t.isEmpty()) row["sessionTitle"] = t;
        if (task) {
            row["task"] = task->title.isEmpty() ? task->id : task->id + QStringLiteral(" \u00b7 ") + task->title;
            QVariantList workers;
            for (const taskboard::Worker& w : task->workers) {
                if (w.status.endsWith("closed")) continue;
                QVariantMap item = workerBadge(w);
                item["paneId"] = w.paneId;
                item["label"] = taskboard::label(w);
                workers << item;
            }
            row["workers"] = workers;
        }
        for (TerminalView* v : views)
            if (v->agentState() == state && state != "idle") row["paneId"] = v->paneId();
        QStringList paneIds;
        bool sandboxed = false;
        for (TerminalView* v : views) {
            paneIds << v->paneId();
            sandboxed = sandboxed || v->sandboxed();
        }
        row["paneIds"] = paneIds;
        row["sandboxed"] = sandboxed;

        // Telemetry: one line per billed pane when there are several, else
        // the tab's own. The context bar follows the primary (focused if
        // billed, else first billed) pane only.
        QList<std::pair<TerminalView*, telemetry::TranscriptUsage>> billed;
        for (TerminalView* v : views)
            if (const auto u = usageFrom(m_telemetry.value(v->paneId())); u && u->assistantResponses > 0)
                billed.append({v, *u});
        QVariantList lines;
        for (const auto& [v, u] : billed) lines << telemetryLine(u, m_rates);
        if (lines.size() > 1 || billed.size() == 1) row["telemetry"] = lines;
        if (!billed.isEmpty()) {
            telemetry::TranscriptUsage primary = billed.first().second;
            for (const auto& [v, u] : billed)
                if (v->paneId() == m_currentPaneId) primary = u;
            if (primary.contextTokens > 0) {
                const qint64 window = primary.contextWindow();
                const double fraction = std::clamp(double(primary.contextTokens) / double(std::max<qint64>(1, window)), 0.0, 1.0);
                row["contextFraction"] = fraction;
                row["contextTooltip"] = QStringLiteral("context %1 / %2 (%3%)")
                                            .arg(telemetry::compactTokens(primary.contextTokens),
                                                 telemetry::compactTokens(window))
                                            .arg(qRound(fraction * 100));
            }
        }
        static const QHash<QString, int> buckets{{"ready", 0}, {"failed", 1}, {"working", 2}, {"done", 3}};
        const int order = m_tabOrder.indexOf(tabId);
        rows.append({buckets.value(headline, 4), order < 0 ? 1 << 20 : order, row});
    }
    std::stable_sort(rows.begin(), rows.end(), [](const Row& a, const Row& b) {
        return a.bucket != b.bucket ? a.bucket < b.bucket : a.order < b.order;
    });
    QVariantList out;
    for (const Row& r : rows) out << r.map;
    return out;
}

// --- the Agents inbox -------------------------------------------------------------------

void Automation::lookAtWorkerFiles(const QString& paneId, bool mayAsk) {
    // The queue's workers and reviewers aren't asked for proof (DaemonServer's).
    if (const taskboard::Task* t = taskOfWorker(paneId); t && taskboard::isQueueTask(*t)) return;
    TerminalView* v = pane(paneId);
    // git isn't run for a sandboxed pane here (cortlandd checks its config is safe).
    if (!v || !v->running() || v->sandboxed() || v->repoRoot().isEmpty()) return;
    const QString root = v->repoRoot();
    inBackground(
        this, [root, paneId] { return turns::paneChangedFiles(turns::SnapshotService(), root, paneId); },
        [this, paneId, mayAsk](const git::Result<QStringList>& files) {
            taskboard::Worker* w = nullptr;
            taskboard::Task* t = taskOfWorker(paneId, &w);
            if (!t || !files.ok()) return;
            w->changed = *files;
            w->changedKnown = true;
            // Asked once, never twice; after that the inbox line stands in.
            if (mayAsk && !w->changed.isEmpty() && w->proof.isEmpty() && !w->proofAsked && pane(paneId)) {
                w->proofAsked = true;
                deliver(paneId, agentmail::wrap(QString(), proof::askText(), {{"kind", "proof"}}));
                logToTask(*t, "Cortland", taskboard::label(*w), "note", "Asked once for proof (cortland-ctl proof).");
            } else {
                saveTask(*t);
            }
            emit agentRowsChanged();
        });
}

void Automation::tidyProofFiles() {
    QSet<QString> live;
    auto keep = [&live](const QString& paneId, const QJsonObject& proof) {
        const QString dir = prooffiles::directory(paneId, qint64(proof.value("atMs").toInteger(0)));
        if (!dir.isEmpty()) live.insert(dir);
    };
    for (auto it = m_paneProofs.cbegin(); it != m_paneProofs.cend(); ++it) keep(it.key(), it.value());
    for (const QJsonObject& e : std::as_const(m_keptProofs)) keep(e.value("paneId").toString(), e.value("proof").toObject());
    for (const taskboard::Task& t : std::as_const(m_tasks))
        for (const taskboard::Worker& w : t.workers)
            if (pane(w.paneId) || m_headless.contains(w.paneId)) keep(w.paneId, w.proof);
    m_proofFiles.tidy(live);
}

QJsonObject Automation::takeProof(const QString& caller, proof::Proof p, const QJsonObject& request) {
    // Its commands run in the agent's own checkout, as its checks do.
    const TerminalView* v = pane(caller);
    const QString root = !v ? QString() : !v->repoRoot().isEmpty() ? v->repoRoot() : v->workingDirectory();
    // Its last one stops running again; both would start the site at one url.
    if (m_proofAgain) m_proofAgain->sent(caller, p, root);
    const QString files = prooffiles::ensure(caller, p.at.toMSecsSinceEpoch());
    m_proofFiles.track(files);
    prooffiles::saveSent(files, request.value("sent").toString(), request.value("proof").toObject());
    const proof::Config config = proofConfig(root);
    const QStringList commands = proof::prepareCommands(&p, config);
    const QStringList outputs = prooffiles::commandFiles(files, p);
    QList<QList<proof::Step>> shots = proof::prepareShots(&p, config);
    // serve runs only once its verify.toml may, as the checks decide.
    if (!p.site.isEmpty() && m_siteRefusal)
        if (const QString why = m_siteRefusal(root); !why.isEmpty()) {
            proof::refuseShots(&p, why);
            shots.clear();
        }
    QJsonObject result{{"stored", true}};
    if (!commands.isEmpty()) result["commands"] = int(commands.size());
    if (const int skipped = proof::skippedCommands(p); skipped > 0) {
        result["skipped"] = skipped;
        result["maxCommands"] = config.maxCommands;
    }
    if (!shots.isEmpty()) result["screenshots"] = int(shots.size());
    for (const proof::Part& part : std::as_const(p.parts))
        if (proof::shoots(part) && part.ran.state == "error") {
            result["screenshotsNote"] = part.ran.note;
            break;
        }
    taskboard::Worker* w = nullptr;
    if (taskboard::Task* t = taskOfWorker(caller, &w)) {
        w->proof = proof::toJson(p);
        logToTask(*t, taskboard::label(*w), QString(), "proof", proof::cardText(p));
        if (!taskboard::atWork(*w) || w->changedKnown) lookAtWorkerFiles(caller, false);
        result["task"] = t->id;
    } else {
        m_paneProofs.insert(caller, proof::toJson(p));
        emit agentRowsChanged();
    }
    // Known now, as it's the one sending; it may have exited by the time its
    // pane closes.
    m_proofPanes[caller].agent = agentIn(caller);
    const qint64 at = p.at.toMSecsSinceEpoch();
    auto unable = [this](qsizetype n, std::function<void(const QList<proof::Ran>&)> done) {
        QList<proof::Ran> none;
        for (qsizetype i = 0; i < n; ++i) none << proof::Ran{.state = "error", .note = "Cortland can't run them here"};
        QTimer::singleShot(0, this, [done, none] { done(none); });
    };
    if (!commands.isEmpty()) {
        auto done = [this, guard = QPointer<Automation>(this), caller, at](const QList<proof::Ran>& results) {
            if (guard) proofRan(caller, at, results);
        };
        auto waiting = [this, guard = QPointer<Automation>(this), caller, at](bool waiting) {
            if (guard) proofWaiting(caller, at, waiting);
        };
        if (m_runProof) m_runProof(caller, root, commands, config.commandTimeout, done, waiting, outputs);
        else unable(commands.size(), done);
    }
    if (!shots.isEmpty()) {
        auto done = [this, guard = QPointer<Automation>(this), caller, at](const QList<proof::Ran>& results) {
            if (guard) proofRan(caller, at, results, true);
        };
        if (m_runShots) m_runShots(caller, root, shots, config, done, files.isEmpty() ? QString() : prooffiles::sitePath(files));
        else unable(shots.size(), done);
    }
    return result;
}

void Automation::setProofAgain(VerifyModel* verify) {
    delete m_proofAgain;
    ProofAgain::Environment env;
    env.stored = [this](const QString& paneId) {
        taskboard::Worker* w = nullptr;
        return taskOfWorker(paneId, &w) ? w->proof : m_paneProofs.value(paneId);
    };
    env.roots = [this](const QString& paneId) {
        QStringList out;
        if (const TerminalView* v = pane(paneId)) out << v->repoRoot() << v->workingDirectory();
        for (const QJsonObject& e : std::as_const(m_keptProofs))
            if (e.value("paneId").toString() == paneId) out << e.value("root").toString();
        return out;
    };
    env.store = [this](const QString& paneId, const proof::Proof& again) {
        m_proofFiles.track(prooffiles::directory(paneId, again.at.toMSecsSinceEpoch()));
        keptproof::takeResults(&m_keptProofs, paneId, again);
        taskboard::Worker* w = nullptr;
        taskboard::Task* t = taskOfWorker(paneId, &w);
        // A newer proof, or none any more: these results aren't for it.
        if (QJsonObject* stored = t ? &w->proof : m_paneProofs.contains(paneId) ? &m_paneProofs[paneId] : nullptr) {
            proof::Proof p = proof::stored(*stored);
            if (proof::takeResults(&p, again)) {
                *stored = proof::toJson(p);
                if (t) logToTask(*t, "Cortland", taskboard::label(*w), "note", proof::againLog(p));
            }
        }
        emit agentRowsChanged();
    };
    m_proofAgain = new ProofAgain(verify, env, this);
}

void Automation::proofRan(const QString& caller, qint64 atMs, const QList<proof::Ran>& results, bool shots) {
    taskboard::Worker* w = nullptr;
    taskboard::Task* t = taskOfWorker(caller, &w);
    QJsonObject* stored = t ? &w->proof : m_paneProofs.contains(caller) ? &m_paneProofs[caller] : nullptr;
    // A newer proof, or none any more: these results are for nothing shown.
    if (!stored || qint64(stored->value("atMs").toInteger(0)) != atMs) return;
    proof::Proof p = proof::stored(*stored);
    if (shots) proof::applyShots(&p, results);
    else proof::applyRan(&p, results);
    prooffiles::takeOutput(prooffiles::directory(caller, atMs), p, !shots, shots);
    *stored = proof::toJson(p);
    if (t) logToTask(*t, "Cortland", taskboard::label(*w), "note", shots ? proof::shotLog(p) : proof::ranLog(p));
    emit agentRowsChanged();
}

void Automation::runPaneProof(const QString& paneId, const QStringList& commands, int timeoutSeconds,
                              std::function<void(const QList<proof::Ran>&)> done, std::function<void(bool)> waiting,
                              const QStringList& files) {
    const TerminalView* v = pane(paneId);
    const QString root = !v ? QString() : !v->repoRoot().isEmpty() ? v->repoRoot() : v->workingDirectory();
    if (m_runProof && !commands.isEmpty()) return m_runProof(paneId, root, commands, timeoutSeconds, done, waiting, files);
    QList<proof::Ran> none;
    for (qsizetype i = 0; i < commands.size(); ++i) none << proof::Ran{.state = "error", .note = "Cortland can't run them here"};
    QTimer::singleShot(0, this, [done, none] { done(none); });
}

bool Automation::forwardedBaseline(int reqId, bool restricted, qint64 peerPid, const QJsonObject& req,
                                   std::function<void(int, const QJsonObject&)> answer) {
    const QString action = req.value(QStringLiteral("action")).toString();
    // verify_narrow_baseline is its own action, so a window that doesn't know
    // it refuses instead of running every command.
    const bool narrowBase = action == QLatin1String("verify_narrow_baseline");
    const bool narrow = action == QLatin1String("verify_narrow");
    if (!narrow && !narrowBase && action != QLatin1String("verify_baseline") && action != QLatin1String("verify_baseline_stop"))
        return false;
    auto fail = [&](const QString& why) {
        answer(reqId, {{QStringLiteral("ok"), false}, {QStringLiteral("error"), why}});
        return true;
    };
    if (restricted || peerPid != 0) return fail(QStringLiteral("%1 comes only from cortlandd").arg(action));
    if (narrow) {
        if (!m_runNarrow) return fail(QStringLiteral("checks aren't available in this window"));
        m_runNarrow(req.value(QStringLiteral("pane_id")).toString(), req.value(QStringLiteral("base")).toString(),
                    [answer, reqId](const QVariantMap& result) {
                        if (!result.value(QStringLiteral("ok")).toBool()) {
                            answer(reqId, {{QStringLiteral("ok"), false},
                                           {QStringLiteral("error"), result.value(QStringLiteral("error")).toString()}});
                            return;
                        }
                        answer(reqId, {{QStringLiteral("ok"), true}, {QStringLiteral("result"), verify::resultJson(result)}});
                    });
        return true;
    }
    if (!m_runBaseline || !m_stopBaseline) return fail(QStringLiteral("checks aren't available in this window"));
    const QString narrowCheck = narrowBase ? req.value(QStringLiteral("narrow")).toString() : QString();
    if (narrowBase && narrowCheck.isEmpty()) return fail(QStringLiteral("no narrow check was named"));
    const QString dir = req.value(QStringLiteral("dir")).toString();
    if (action == QLatin1String("verify_baseline_stop")) {
        const bool stopped = m_stopBaseline(dir, req.value(QStringLiteral("why")).toString(QStringLiteral("stopped")));
        answer(reqId, {{QStringLiteral("ok"), true}, {QStringLiteral("result"), QJsonObject{{QStringLiteral("stopped"), stopped}}}});
        return true;
    }
    m_runBaseline(req.value(QStringLiteral("pane_id")).toString(), dir, req.value(QStringLiteral("through")).toInt(),
                  [answer, reqId](const QVariantMap& result) {
                      if (!result.value(QStringLiteral("ok")).toBool()) {
                          answer(reqId, {{QStringLiteral("ok"), false},
                                         {QStringLiteral("error"), result.value(QStringLiteral("error")).toString()}});
                          return;
                      }
                      answer(reqId, {{QStringLiteral("ok"), true}, {QStringLiteral("result"), verify::baselineJson(result)}});
                  }, narrowCheck);
    return true;
}

bool Automation::forwardedProofRun(int reqId, bool restricted, qint64 peerPid, const QJsonObject& req,
                                   std::function<void(int, const QJsonObject&)> answer,
                                   std::function<void(const QJsonObject&)> waiting) {
    if (req.value(QStringLiteral("action")).toString() != QLatin1String("proof_run")) return false;
    // Only cortlandd's own: a client's request it forwarded carries the
    // client's restriction or pid.
    if (restricted || peerPid != 0) {
        answer(reqId, {{QStringLiteral("ok"), false},
                       {QStringLiteral("error"), QStringLiteral("proof_run comes only from cortlandd")}});
        return true;
    }
    const QString paneId = req.value(QStringLiteral("pane_id")).toString();
    const qint64 atMs = qint64(req.value(QStringLiteral("atMs")).toInteger(0));
    QStringList commands;
    for (const QJsonValue& v : req.value(QStringLiteral("commands")).toArray()) commands << v.toString();
    QStringList files;
    for (const QJsonValue& v : req.value(QStringLiteral("files")).toArray()) files << v.toString();
    // A newer proof from the pane replaces the run, which then never answers.
    if (const auto it = m_proofForwards.constFind(paneId); it != m_proofForwards.cend())
        answer(it.value(), {{QStringLiteral("ok"), false},
                            {QStringLiteral("error"), QStringLiteral("A newer proof replaced it")}});
    m_proofForwards.insert(paneId, reqId);
    // A run from before dropProofForwards doesn't answer: on the new
    // connection its id is someone else's.
    const quint64 connection = m_proofConnection;
    runPaneProof(
        paneId, commands, req.value(QStringLiteral("timeout")).toInt(),
        [this, guard = QPointer<Automation>(this), answer, paneId, reqId, connection](const QList<proof::Ran>& results) {
            // One replaced by a newer proof has had its answer.
            if (!guard || m_proofConnection != connection || m_proofForwards.value(paneId, -1) != reqId) return;
            m_proofForwards.remove(paneId);
            QJsonArray out;
            for (const proof::Ran& r : results) out << proof::ranToJson(r);
            answer(reqId, {{QStringLiteral("ok"), true},
                           {QStringLiteral("result"), QJsonObject{{QStringLiteral("results"), out}}}});
        },
        [waiting, paneId, atMs](bool on) {
            waiting({{QStringLiteral("kind"), QStringLiteral("proof_waiting")},
                     {QStringLiteral("paneId"), paneId},
                     {QStringLiteral("atMs"), atMs},
                     {QStringLiteral("waiting"), on}});
        },
        files);
    return true;
}

void Automation::proofWaiting(const QString& caller, qint64 atMs, bool waiting) {
    taskboard::Worker* w = nullptr;
    taskboard::Task* t = taskOfWorker(caller, &w);
    QJsonObject* stored = t ? &w->proof : m_paneProofs.contains(caller) ? &m_paneProofs[caller] : nullptr;
    if (!stored || qint64(stored->value("atMs").toInteger(0)) != atMs) return;
    proof::Proof p = proof::stored(*stored);
    if (!proof::setWaiting(&p, waiting)) return;
    *stored = proof::toJson(p);
    if (t) saveTask(*t);
    emit agentRowsChanged();
}

proof::Config Automation::proofConfig(const QString& root) const {
    if (root.isEmpty()) return {};
    const QFileInfo file(verify::repoFilePath(verify::repoFileRoot(root, verify::mainRepository(root))));
    const qint64 stamp = file.exists() ? file.lastModified().toMSecsSinceEpoch() : -1;
    if (const auto it = m_proofConfigs.constFind(root); it != m_proofConfigs.cend() && it->first == stamp)
        return it->second;
    const proof::Config config = stamp < 0 ? proof::Config{} : verify::proofConfig(root);
    m_proofConfigs.insert(root, {stamp, config});
    return config;
}

void Automation::addProof(QVariantMap& row, const taskboard::Task* task, const taskboard::Worker* w,
                          const QString& root, const QVariantMap& risk, const QString& checksText) const {
    proof::Proof sent;
    QString report;
    proof::Signals sig;
    // The queue's workers and reviewers: no proof line or card. The queue
    // panel is where their work is checked, reviewed, accepted or sent back.
    if (task && taskboard::isQueueTask(*task)) return;
    if (w && task) {
        // A worker's part is finished once it has reported.
        if (taskboard::atWork(*w) || !w->changedKnown) return;
        sent = proof::stored(w->proof);
        sig.changed = w->changed;
        sig.requestAsks = proof::asksForProof(task->request) || proof::asksForProof(w->part);
        // What the person asked for, kept apart from what the agent lists:
        // a sole worker's whole request (and its part's own items), another
        // worker's part.
        sent.asked = proof::askedFor(task->request, w->part, task->workers.size() == 1, &sent.askedFrom);
        const QString label = taskboard::label(*w);
        for (auto it = task->log.crbegin(); it != task->log.crend(); ++it)
            if (it->from == label && it->kind == "report") {
                report = it->text;
                break;
            }
    } else {
        // Any other pane, once its turn is over: only when it sent proof.
        const QString paneId = row.value("paneId").toString();
        if (row.value("state").toString() != "done") return;
        if (!m_paneProofs.contains(paneId)) return;
        if (m_turnFiles) sig.changed = m_turnFiles(paneId);
        sent = proof::stored(m_paneProofs.value(paneId));
        sent.asked.clear();
        sent.askedFrom.clear();
    }
    sig.hasProof = !sent.summary.isEmpty();
    sig.agentWantsCard = sent.wantCard;
    sig.risky = !risk.isEmpty();
    fillProof(row, sent, sig, report, root, checksText);
    if (!row.contains("proofLevel")) return;
    // What keepLocally needs once the pane is gone.
    keptproof::Pane& p = m_proofPanes[row.value("paneId").toString()];
    p.paneId = row.value("paneId").toString();
    p.tab = m_tabTitles.value(row.value("tabId").toString());
    // Not when it's only the tab's: the entry has that on its own.
    p.name = row.value("title").toString();
    if (p.name == p.tab) p.name.clear();
    if (p.agent.isEmpty()) p.agent = agentIn(p.paneId);
    p.root = root;
    p.branch = row.value("branch").toString();
    p.changed = sig.changed;
    p.checksText = checksText;
}

void Automation::fillProof(QVariantMap& row, const proof::Proof& sent, proof::Signals sig, const QString& report,
                           const QString& root, const QString& checksText) const {
    sig.config = proofConfig(root);
    const proof::Decision d = proof::decide(sig);
    if (d.level == proof::Level::Nothing) return;
    row["proofLevel"] = proof::levelName(d.level);
    row["proofLine"] = proof::line(sent, report, checksText);
    row["proofWhy"] = d.why.join(QStringLiteral("; "));
    // For the proof card (proofcard.h): what was sent, and the checkout.
    row["proof"] = proof::toJson(sent).toVariantMap();
    row["proofRoot"] = root;
    row["proofAsked"] = sent.asked;
    row["proofAskedFrom"] = sent.askedFrom;
    // A checkout that isn't here (a remote window's, a removed worktree) can't
    // be read: nothing to say about its setup.
    row["proofNoSite"] = QFileInfo(root).isDir() && proof::missingSite(sent, sig.changed, sig.config);
    if (d.level == proof::Level::Card) {
        // Skipping proof doesn't lower the level: the card says none came,
        // over what the report and checks say.
        row["proofTitle"] = proof::cardTitle(sig.hasProof);
        row["proofText"] = sig.hasProof ? proof::cardText(sent) : row["proofLine"].toString();
    }
}

QString Automation::agentIn(const QString& paneId) const {
    QStringList argv;
    for (const QJsonValue& v : m_headless.value(paneId).meta.value("argv").toArray()) argv << v.toString();
    const TerminalView* v = pane(paneId);
    if (v && argv.isEmpty()) argv = v->property("argv").toStringList();
    return keptproof::agentName(m_paneLog.value(paneId), v ? v->foregroundProcess() : QString(), argv);
}

QVariantMap Automation::keptRow(const QJsonObject& e, const QDateTime& now) const {
    const QString id = e.value("id").toString();
    const QString root = e.value("root").toString();
    QString title = e.value("name").toString();
    if (title.isEmpty()) title = e.value("role").toString();
    if (title.isEmpty()) title = e.value("worker").toString();
    if (title.isEmpty()) title = QFileInfo(root).fileName();
    if (title.isEmpty()) title = tr("Terminal");
    const QDateTime closed = QDateTime::fromMSecsSinceEpoch(qint64(e.value("closedAtMs").toDouble())).toUTC();
    const qint64 since = std::max<qint64>(0, closed.secsTo(now));
    QVariantMap row{{"paneId", QStringLiteral("kept:") + id},
                    {"kept", true},
                    {"keptId", id},
                    {"closedPane", e.value("paneId").toString()},
                    {"headless", false},
                    {"state", "done"},
                    {"bucket", int(agentinbox::Done)},
                    {"bucketName", agentinbox::bucketName(agentinbox::Done)},
                    {"title", title},
                    {"from", keptproof::from(e)},
                    {"status", tr("Closed · proof kept · %1").arg(elapsed(since))},
                    {"sinceSeconds", since},
                    {"repo", QFileInfo(root).fileName()},
                    {"branch", e.value("branch").toString()},
                    {"depth", 0},
                    {"children", 0},
                    {"groupLast", false}};
    const QString task = e.value("task").toString(), taskTitle = e.value("taskTitle").toString();
    if (!task.isEmpty()) {
        row["task"] = taskTitle.isEmpty() ? task : task + QStringLiteral(" · ") + taskTitle;
        row["taskTitle"] = taskTitle;
    }
    if (!e.value("worker").toString().isEmpty()) row["worker"] = e.value("worker").toString();
    const keptproof::Facts f = keptproof::facts(e);
    fillProof(row, f.sent, f.sig, f.report, root, e.value("checksText").toString());
    if (!row.contains("proofLevel")) {
        // Kept for its proof: it still opens the card ([proof] may have
        // changed since).
        row["proofLevel"] = proof::levelName(proof::Level::Line);
        row["proofLine"] = proof::line(f.sent, f.report, e.value("checksText").toString());
        row["proof"] = proof::toJson(f.sent).toVariantMap();
        row["proofRoot"] = root;
        row["proofAsked"] = f.sent.asked;
        row["proofAskedFrom"] = f.sent.askedFrom;
    }
    return row;
}

void Automation::keepLocally(const QString& paneId) {
    const keptproof::Pane known = m_proofPanes.take(paneId);
    if (known.paneId.isEmpty() || (m_daemonKeepsProofs && m_daemonKeepsProofs())) return;
    keptproof::Pane closing = known;
    closing.closedAtMs = QDateTime::currentMSecsSinceEpoch();
    QJsonObject entry;
    taskboard::Worker* w = nullptr;
    if (const taskboard::Task* t = taskOfWorker(paneId, &w))
        entry = keptproof::fromWorker(*t, *w, closing, proofConfig(closing.root));
    else if (m_paneProofs.contains(paneId))
        entry = keptproof::fromPane(m_paneProofs.value(paneId), closing);
    if (keptproof::add(&m_keptProofs, entry)) emit agentRowsChanged();
}

void Automation::dismissKeptProof(const QString& id) {
    const bool here = keptproof::dismiss(&m_keptProofs, id);
    if (m_daemonKeepsProofs && m_daemonKeepsProofs() && m_dismissKept) m_dismissKept(id);
    if (here) emit agentRowsChanged();
}

QVariantList Automation::agentInbox() const {
    const QDateTime now = QDateTime::currentDateTimeUtc();
    QSet<QString> held;  // panes with an edit waiting for review
    if (m_desk)
        for (const QVariant& a : m_desk->pending()) held << a.toMap().value("paneId").toString();

    auto workerOf = [this](const QString& paneId, const taskboard::Task** task) -> const taskboard::Worker* {
        for (const taskboard::Task& t : m_tasks)
            if (const taskboard::Worker* w = t.workerForPane(paneId)) {
                *task = &t;
                return w;
            }
        return nullptr;
    };
    auto ledTask = [this](const QString& paneId) -> const taskboard::Task* {
        for (const taskboard::Task& t : m_tasks)
            if (!t.done && t.leadPane == paneId) return &t;
        return nullptr;
    };
    auto ledWithWorkers = [this](const QString& paneId) -> const taskboard::Task* {
        const taskboard::Task* found = nullptr;
        for (const taskboard::Task& t : m_tasks) {
            if (t.leadPane != paneId || (found && found->created > t.created)) continue;
            for (const taskboard::Worker& w : t.workers)
                if (pane(w.paneId) || m_headless.contains(w.paneId)) {
                    found = &t;
                    break;
                }
        }
        return found;
    };
    auto oneLine = [](const QString& text) {
        QString line = text.simplified();
        return line.size() > 200 ? line.left(199) + QStringLiteral("…") : line;
    };

    struct Facts {
        QString paneId, sessionId, tabId, state, name, cwd, repoRoot, branch, network;
        bool headless = false, sandboxed = false, failed = false, exited = false;
        int exitCode = 0;
        QDateTime changedAt, startedAt, failedAt;
        QVariantMap checks;
    };
    // Checkouts whose failing checks a worker was sent, or that are being
    // checked again: the others there don't need anyone yet.
    QSet<QString> beingFixed;
    for (const Headless& h : m_headless) {
        const QString checks = h.checks.value("state").toString();
        if (!h.exited && (checks == "fixing" || checks == "running")) beingFixed.insert(h.checks.value("root").toString());
    }
    for (const QVariantMap& c : m_tabChecks)
        if (c.value("state") == "fixing" || c.value("state") == "running") beingFixed.insert(c.value("root").toString());
    auto rowFor = [&](const Facts& f) {
        const taskboard::Task* task = nullptr;
        const taskboard::Worker* w = workerOf(f.paneId, &task);
        if (!task) task = ledTask(f.paneId);
        // A lead whose task is done still heads the workers of it still listed.
        if (!task) task = ledWithWorkers(f.paneId);
        agentinbox::Bucket bucket =
            agentinbox::bucketFor(f.state, held.contains(f.paneId), f.failed, f.exited, f.exitCode);
        QDateTime since = f.changedAt;
        if (bucket == agentinbox::Failed && !f.exited && f.failedAt.isValid()) since = f.failedAt;
        const qint64 sinceSeconds = since.isValid() ? std::max<qint64>(0, since.secsTo(now)) : 0;
        const QString clock = elapsed(sinceSeconds);

        const QString logTitle = m_sessionTitles.value(m_paneLog.value(f.paneId));
        // A worker goes by its name (--name), else its role, else its id.
        QString title = f.name;
        if (title.isEmpty() && w) title = w->role.isEmpty() ? w->id : w->role;
        if (title.isEmpty()) title = logTitle;
        if (title.isEmpty()) title = m_tabTitles.value(f.tabId);
        if (title.isEmpty()) title = QFileInfo(f.cwd).fileName();
        if (title.isEmpty()) title = tr("Terminal");

        QString status;
        switch (bucket) {
        case agentinbox::Asking: status = tr("Needs input · %1").arg(clock); break;
        case agentinbox::Approval: status = tr("Edit waiting for review"); break;
        case agentinbox::Failed:
            status = f.exited ? tr("Exited %1").arg(f.exitCode) : tr("Command failed · %1").arg(clock);
            break;
        case agentinbox::Done:
            status = f.exited ? tr("Exited") : tr("Done · %1").arg(clock);
            break;
        case agentinbox::Working: status = tr("Working · %1").arg(clock); break;
        case agentinbox::Quiet: status = f.headless ? tr("Starting") : tr("Idle"); break;
        }
        // What it's doing in place of its state, when it says.
        const QJsonObject work = m_agentWork.value(f.paneId);
        if (bucket == agentinbox::Working || (bucket == agentinbox::Quiet && !f.headless))
            if (const QString doing = queue::doingText(work.value("doing").toObject(), now.toMSecsSinceEpoch()); !doing.isEmpty())
                status = doing;
        // The same without the time, for a line that names the agent elsewhere
        // (QueueLeadLine).
        QString word;
        switch (bucket) {
        case agentinbox::Asking: word = tr("needs input"); break;
        case agentinbox::Approval: word = tr("edit waiting for review"); break;
        case agentinbox::Failed: word = f.exited ? tr("exited %1").arg(f.exitCode) : tr("command failed"); break;
        case agentinbox::Done: word = f.exited ? tr("exited") : tr("done"); break;
        case agentinbox::Working: word = tr("working"); break;
        case agentinbox::Quiet: word = f.headless ? tr("starting") : tr("idle"); break;
        }
        // After its status: it's still done, with checks that need someone.
        bucket = agentinbox::withChecks(bucket, f.checks.value("state").toString(),
                                        beingFixed.contains(f.checks.value("root").toString()));
        const QVariantMap risk = m_riskSummary ? m_riskSummary(f.paneId) : QVariantMap();
        bucket = agentinbox::withRisk(bucket, risk.value("counts").toBool());
        // A queue worker's lead is you (cortlandd's runner): its question needs
        // you, like an agent at a prompt, until it's answered.
        const bool queueAsks = w && task && task->leadPane.startsWith(QLatin1String("queue:")) &&
                               w->status == "waiting on lead" && !f.exited;
        if (queueAsks) {
            bucket = agentinbox::Asking;
            status = tr("Asks you (queue) · %1").arg(clock);
        } else if (w && (w->status == "waiting on lead" || w->status == "reported")) {
            status += QStringLiteral(" · ") + (w->status == "reported" ? tr("reported") : tr("asked its lead"));
        }

        // Its last word: what it last told its lead, else its session's title.
        QString lastReply;
        if (w && task) {
            const QString label = taskboard::label(*w);
            for (auto it = task->log.crbegin(); it != task->log.crend(); ++it)
                if (it->from == label && it->kind != "note" && it->kind != "proof") {
                    lastReply = oneLine(it->text);
                    break;
                }
        }
        if (lastReply.isEmpty() && logTitle != title) lastReply = oneLine(logTitle);

        QVariantMap row{{"paneId", f.paneId},
                        {"sessionId", f.sessionId},
                        {"headless", f.headless},
                        {"exited", f.exited},
                        // Shown in the window's agent view right now.
                        {"viewing", f.headless && f.paneId == m_agentViewPane},
                        {"tabId", f.tabId},
                        {"state", f.state},
                        {"bucket", int(bucket)},
                        {"bucketName", agentinbox::bucketName(bucket)},
                        {"title", title},
                        {"status", status},
                        {"stateWord", word},
                        {"sinceSeconds", sinceSeconds},
                        {"sandboxed", f.sandboxed},
                        {"network", f.network},  // Sandbox::networkMode
                        {"approvalWaiting", held.contains(f.paneId)},
                        {"repo", QFileInfo(f.repoRoot.isEmpty() ? f.cwd : f.repoRoot).fileName()},
                        {"branch", f.branch},
                        {"lastReply", lastReply}};
        if (const QString text = agentinbox::checksText(f.checks); !text.isEmpty()) {
            row["checks"] = f.checks.value("state");
            row["checksText"] = text;
            row["checksRoot"] = f.checks.value("root");
            row["checksReason"] = f.checks.value("reason");
        }
        if (!risk.isEmpty()) {
            const int more = risk.value("more").toInt();
            row["risk"] = risk.value("text").toString();
            row["riskMore"] = more > 0 ? tr("+%1 more").arg(more) : QString();
            row["riskCounts"] = risk.value("counts");
            row["riskCount"] = 1 + more;
        }
        if (const QString what = f.exited ? QString() : queue::workForText(work, now.toMSecsSinceEpoch()); !what.isEmpty()) {
            row["workFor"] = what;
            // Its task is the queue's own for that item: said once.
            row["taskSaid"] = w && taskboard::isQueueTask(*task);
        }
        addProof(row, task, w, f.repoRoot.isEmpty() ? f.cwd : f.repoRoot, risk, agentinbox::checksText(f.checks));
        if (task) {
            row["task"] = task->title.isEmpty() ? task->id : task->id + QStringLiteral(" · ") + task->title;
            row["taskTitle"] = task->title;
        }
        if (w) {
            row["worker"] = w->id;
            // Listed under its lead (agentinbox::sort), when the lead is listed.
            row["parentPane"] = task->leadPane;
            // A queue worker's: the stack's lead. It keeps its task on its row,
            // as its lead's row doesn't have it.
            for (const QJsonObject& o : m_queueLed)
                if (o.value("pane").toString() == f.paneId) {
                    row["parentPane"] = o.value("lead").toString();
                    row["queueWorker"] = true;
                    break;
                }
        }
        if (f.startedAt.isValid()) row["running"] = elapsed(std::max<qint64>(0, f.startedAt.secsTo(now)));
        if (const auto u = usageFrom(m_telemetry.value(f.paneId)); u && u->assistantResponses > 0) {
            QStringList parts;
            if (u->model) parts << telemetry::shortModel(*u->model);
            if (const auto cost = telemetry::estimatedCostUSD(*u, m_rates)) parts << telemetry::formatCost(*cost);
            row["cost"] = parts.join(QStringLiteral(" · "));
            row["turns"] = u->userPrompts;
            // How full its context window is, for the row's bar.
            if (const auto fraction = u->contextFraction()) {
                row["contextFraction"] = *fraction;
                row["contextTooltip"] = QStringLiteral("context %1 / %2 (%3%)")
                                            .arg(telemetry::compactTokens(u->contextTokens),
                                                 telemetry::compactTokens(u->contextWindow()))
                                            .arg(qRound(*fraction * 100));
            }
        }
        return row;
    };

    QVariantList rows;
    for (TerminalView* v : panes()) {
        const QString id = v->paneId();
        if (m_headless.contains(id)) continue;  // the agent view's: listed as headless below
        const QString state = v->agentState();
        const taskboard::Task* task = nullptr;
        const bool worker = workerOf(id, &task) != nullptr;
        // A pane belongs in the inbox once an agent has shown up in it, or
        // when it is a task's worker or lead, or a command failed there.
        if (state == "idle" && m_telemetry.value(id).isEmpty() && !m_lastAgentEvent.contains(id) && !worker &&
            !ledTask(id) && !m_failedAt.contains(id))
            continue;
        Facts f;
        f.paneId = id;
        f.sessionId = v->daemonSessionId();
        f.tabId = v->tabId();
        f.state = state;
        f.name = v->paneName();
        f.cwd = v->workingDirectory();
        f.repoRoot = v->repoRoot();
        f.branch = v->branch();
        f.sandboxed = v->sandboxed();
        f.network = v->sandboxNetworkMode();
        f.failed = m_failedAt.contains(id);
        f.failedAt = m_failedAt.value(id);
        f.changedAt = v->agent() ? v->agent()->changedAt() : QDateTime();
        f.startedAt = m_registeredAt.value(id);
        if (checksElsewhere(id)) f.checks = m_tabChecks.value(id);
        rows << rowFor(f);
    }
    for (const QString& id : m_headlessOrder) {
        if (!m_headless.contains(id)) continue;
        const Headless& h = m_headless[id];
        Facts f;
        f.paneId = id;
        f.sessionId = h.sessionId;
        f.headless = true;
        f.state = h.state;
        f.name = panenames::unlessReserved(h.meta.value("name").toString());
        f.cwd = h.meta.value("cwd").toString();
        f.repoRoot = h.meta.value("repoRoot").toString();
        f.branch = h.meta.value("worktreeBranch").toString();
        f.sandboxed = h.meta.value("sandbox").toBool();
        if (f.sandboxed) f.network = Sandbox::networkMode(h.meta.value("sandboxAllowNetwork").toBool(true), h.meta.contains("sandboxHosts"));
        f.exited = h.exited;
        f.exitCode = h.exitCode;
        f.changedAt = h.changedAt;
        f.startedAt = h.startedAt;
        f.checks = h.checks;
        rows << rowFor(f);
    }
    agentinbox::sort(rows);
    // Then finished proof whose pane has closed, newest first. A task's
    // worker's goes on its lead's row, as a line there, once the rows are in
    // order: it changes nothing else about that row. Any other, or one whose
    // task or lead is gone, has a row of its own below the agents.
    QHash<QString, int> at;
    for (int i = 0; i < rows.size(); ++i) at.insert(rows[i].toMap().value("paneId").toString(), i);
    QHash<int, QVariantList> onLead;
    for (const QJsonObject& e : m_keptProofs) {
        QVariantMap row = keptRow(e, now);
        const auto task = m_tasks.constFind(e.value("task").toString());
        const int lead = task == m_tasks.cend() ? -1 : at.value(task->leadPane, -1);
        if (lead < 0) {
            rows << row;
            continue;
        }
        row["label"] = keptproof::label(e);
        onLead[lead] << row;
    }
    for (auto it = onLead.cbegin(); it != onLead.cend(); ++it) {
        QVariantMap row = rows[it.key()].toMap();
        row["keptProofs"] = it.value();
        rows[it.key()] = row;
    }
    return rows;
}

int Automation::inboxNeedsYou() const { return agentinbox::needsYou(agentInbox()); }

void Automation::applyHeadlessAgentState(Headless& h, const QJsonObject& st) {
    const QString state = st.value("state").toString();
    if (!state.isEmpty()) h.state = state;
    const qint64 ms = qint64(st.value("changedAtMs").toInteger(0));
    h.changedAt = ms > 0 ? QDateTime::fromMSecsSinceEpoch(ms).toUTC() : QDateTime::currentDateTimeUtc();
}

bool Automation::checksElsewhere(const QString& paneId) const {
    if (m_headless.contains(paneId)) return m_daemonRunsChecks && m_daemonRunsChecks();
    if (!m_daemonRunsQueueChecks || !m_daemonRunsQueueChecks()) return false;
    for (const taskboard::Task& t : m_tasks)
        if (t.workerForPane(paneId)) return !t.queueItem.isEmpty();
    return false;
}

void Automation::askAboutChecks(const QString& paneId) {
    const QVariantMap checks = m_tabChecks.value(paneId);
    if (checks.value("state") != "approval" || m_askedChecks.contains(paneId)) return;
    if (m_headless.contains(paneId) || !pane(paneId) || !checksElsewhere(paneId)) return;
    m_askedChecks.insert(paneId);
    emit checksNeedAnswer(checks.value("root").toString());
}

bool Automation::checksElsewhereIn(const QString& root) const {
    const QString want = QDir::cleanPath(root);
    for (const TerminalView* v : panes())
        if (!v->repoRoot().isEmpty() && QDir::cleanPath(v->repoRoot()) == want && checksElsewhere(v->paneId())) return true;
    return false;
}

bool Automation::turnBeganElsewhere(const QString& paneId, const QDateTime& startedAt) const {
    if (checksElsewhere(paneId)) return true;
    const QDateTime opened = m_fromHeadless.value(paneId);
    return opened.isValid() && startedAt.isValid() && startedAt < opened;
}

QVariantMap Automation::headlessDescriptor(const QString& paneId) const {
    const auto it = m_headless.constFind(paneId);
    if (it == m_headless.cend()) return {};
    return MultiWindowState::descriptorFromMeta(it->sessionId, it->paneId, it->meta);
}

QString Automation::reportedAgent(const QString& paneId) const {
    const auto agent = sessionrecall::agentForLog(m_paneLog.value(paneId), sessionrecall::Roots::forHome(QDir::homePath()));
    return agent ? sessionrecall::agentName(*agent) : QString();
}

QString Automation::paneRunningSession(const QString& logPath) const {
    // The file itself, however it's reached; a log not written yet has only a name.
    auto resolved = [](const QString& path) {
        if (path.isEmpty()) return QString();
        const QString real = QFileInfo(path).canonicalFilePath();
        return real.isEmpty() ? QDir::cleanPath(path) : real;
    };
    const QString wanted = resolved(logPath);
    if (wanted.isEmpty()) return {};
    QStringList found;
    for (const TerminalView* v : panes()) {
        const QString id = v->paneId();
        // At its shell's prompt, the agent that reported the log is gone, even
        // if no mark said so (a shell without the integration).
        if (m_headless.contains(id) || !v->running() || v->processExited() || !v->isBusySession()) continue;
        if (resolved(m_paneLog.value(id)) == wanted) found << id;
    }
    // One shown in the agent view is still a headless worker.
    for (const Headless& h : m_headless)
        if (!h.exited && resolved(m_paneLog.value(h.paneId)) == wanted) found << h.paneId;
    return found.size() == 1 ? found.first() : QString();
}

TerminalView* Automation::paneHere(const QString& paneId) const {
    TerminalView* v = pane(paneId);
    return v && paneId != m_agentViewPane ? v : nullptr;
}

void Automation::setAgentViewPane(const QString& paneId) {
    if (paneId == m_agentViewPane) return;
    m_agentViewPane = paneId;
    emit agentViewPaneChanged();
    emit agentRowsChanged();
}

void Automation::refreshInbox() {
    m_inboxRefreshQueued = false;
    m_inboxModel->setRows(agentInbox());
}

QVariantMap Automation::sessionTotals() const {
    double cost = 0;
    qint64 tokens = 0;
    QHash<QString, std::pair<double, qint64>> byModel;
    bool any = false;
    for (TerminalView* v : panes()) {
        const auto u = usageFrom(m_telemetry.value(v->paneId()));
        if (!u || u->assistantResponses == 0) continue;
        any = true;
        const double c = telemetry::estimatedCostUSD(*u, m_rates).value_or(0);
        const qint64 t = u->totalInputTokens() + u->outputTokens;
        cost += c;
        tokens += t;
        auto& m = byModel[u->model ? telemetry::shortModel(*u->model) : QStringLiteral("unknown")];
        m.first += c;
        m.second += t;
    }
    if (!any) return {};
    QList<std::pair<QString, std::pair<double, qint64>>> models(byModel.keyValueBegin(), byModel.keyValueEnd());
    std::sort(models.begin(), models.end(), [](const auto& a, const auto& b) { return a.second.first > b.second.first; });
    QStringList tip;
    for (const auto& [name, m] : models)
        tip << QStringLiteral("%1 \u00b7 %2 \u00b7 %3 tokens").arg(name, telemetry::formatCost(m.first), telemetry::compactTokens(m.second));
    return {{"text", tr("Session \u00b7 %1 \u00b7 %2 tokens").arg(telemetry::formatCost(cost), telemetry::compactTokens(tokens))},
            {"tooltip", tip.join('\n')}};
}

QString Automation::tabState(const QString& tabId) const {
    QString best = "idle";
    for (TerminalView* v : panes())
        if (v->tabId() == tabId && attentionRank(v->agentState()) > attentionRank(best)) best = v->agentState();
    return best;
}

// --- events -------------------------------------------------------------------------

void Automation::onAgentState(TerminalView* view) {
    // A new turn: a plain pane's proof was for the one before.
    if (m_paneProofs.contains(view->paneId()) &&
        proof::startsTurn(m_lastAgentEvent.value(view->paneId()).value("state").toString(), view->agentState(),
                          view->agent() && view->agent()->hookAuthoritative())) {
        m_paneProofs.remove(view->paneId());
        emit agentRowsChanged();
    }
    if (view->tabId().isEmpty()) return;
    const QJsonObject e{{"type", "agent_state"}, {"pane_id", view->paneId()}, {"tab_id", view->tabId()},
                        {"state", view->agentState()}, {"at", isoNow(view->agent()->changedAt())}};
    m_lastAgentEvent.insert(view->paneId(), e);
    emit agentStatesChanged();
    broadcast(e);
    // A worker that finished its turn or stopped for input wakes its lead's
    // wait. (A worker whose program ended reports that as its exit instead.)
    if (m_parentOf.contains(view->paneId()) && view->running() &&
        (view->agentState() == "done" || view->agentState() == "ready"))
        workerEvent(view->paneId(), {{"type", "agent_state"}, {"state", view->agentState()}});
    // Mail held while no agent ran here goes now that one does (deferred:
    // delivery feeds the detector).
    if (view->agentState() != "idle" && m_outbox.contains(view->paneId())) {
        const QString id = view->paneId();
        QTimer::singleShot(0, this, [this, id] { flushOutbox(id); });
    }
}

// --- messages between panes ----------------------------------------------------------

QString Automation::callerPane(IpcConnection* c) const {
    if (!c || c->peerPid() <= 0) return {};
    QHash<qint64, QString> pids;
    for (TerminalView* v : panes())
        if (v->processId() > 0) pids.insert(v->processId(), v->paneId());
    return agentmail::paneForPid(c->peerPid(), pids, agentmail::procParent);
}

bool Automation::acceptsMessages(TerminalView* v) const {
    return v && v->running() && (v->isWorker() || v->hasRunningProcess());
}

// Mail is typed into the pane: only into an agent, never a shell or a
// program such as python or psql that would run it line by line.
// Ready with no hook to say so is a prompt on screen (the folder-trust one's
// default exits): mail waits rather than answer it.
bool Automation::runsAgent(TerminalView* v) const {
    return acceptsMessages(v) && v->agentState() != "idle" && !v->agent()->heuristicReady();
}

bool Automation::holdsAgent(TerminalView* v) const {
    return acceptsMessages(v) && (v->agentState() != "idle" || !agentIn(v->paneId()).isEmpty() ||
                                  !keptproof::agentName({}, v->foregroundScript(), {}).isEmpty());
}

void Automation::deliver(const QString& paneId, const QString& envelope, const QJsonObject& event) {
    m_outbox[paneId] << Mail{envelope, event};
    flushOutbox(paneId);
}

QString Automation::mailHeldNotice() {
    return tr("Messages from other agents are waiting: send or clear what you've typed "
              "(Enter, Ctrl+C, Ctrl+U, or Esc) to receive them.");
}

void Automation::showMailHeld(const QString& paneId) {
    const auto it = m_mailHeld.find(paneId);
    TerminalView* v = pane(paneId);
    if (it == m_mailHeld.end() || *it || !v || !v->notice().isEmpty()) return;
    *it = true;
    v->setNotice(mailHeldNotice());
}

void Automation::setMailHeld(const QString& paneId, bool held) {
    if (held) {
        if (m_mailHeld.contains(paneId)) return;
        m_mailHeld.insert(paneId, false);
        showMailHeld(paneId);
        return;
    }
    const bool shown = m_mailHeld.take(paneId);
    TerminalView* v = pane(paneId);
    if (shown && v && v->notice() == mailHeldNotice()) v->setNotice({});
}

void Automation::flushOutbox(const QString& paneId) {
    if (m_flushing.contains(paneId)) return;
    TerminalView* v = pane(paneId);
    if (!v || !v->running()) {  // nobody left to read it
        const QList<Mail> gone = m_outbox.take(paneId);
        for (const Mail& m : gone)
            if (v && !m.event.isEmpty()) keepChildEvent(paneId, m.event);  // for a wait, if it runs again
        return;
    }
    if (!runsAgent(v)) {  // held until an agent runs there (onAgentState)
        if (m_outbox.value(paneId).isEmpty()) m_outbox.remove(paneId);
        return;
    }
    const QString held = mailHeldNotice();
    QList<Mail>& queue = m_outbox[paneId];
    if (queue.isEmpty()) {
        if (v->notice() == held) v->setNotice({});  // a wait took what waited
        m_outbox.remove(paneId);
        return;
    }
    // Someone typing here: wait until they pause, so a message never lands
    // in the middle of their sentence.
    // Unsent text of theirs waits too: a message typed in after it would be
    // glued on and sent with it. The pane says why its messages are waiting.
    const qint64 sinceKey = v->msSinceKey();
    const bool typing = (sinceKey >= 0 && sinceKey < 1500) || v->hasUnsentInput();
    if (v->hasUnsentInput() && v->notice().isEmpty()) v->setNotice(held);
    if (!v->hasUnsentInput() && v->notice() == held) v->setNotice({});
    if (!typing) sendToAgent(paneId, queue.takeFirst().envelope);
    if (queue.isEmpty() && !typing) {
        m_outbox.remove(paneId);
        return;
    }
    // The next one (or this one, retried) after the Enter has landed.
    m_flushing.insert(paneId);
    QTimer::singleShot(typing ? 500 : 800, this, [this, paneId] {
        m_flushing.remove(paneId);
        flushOutbox(paneId);
    });
}

QJsonObject Automation::buildChildEvent(const QString& childId, QJsonObject event) {
    event["pane_id"] = childId;
    event["name"] = senderLabel(childId);
    taskboard::Worker* worker = nullptr;
    if (taskboard::Task* task = taskOfWorker(childId, &worker)) {
        event["task"] = task->id;
        event["worker"] = worker->id;
    }
    event["at"] = isoNow();
    return event;
}

// The oldest wait_children on `lead` whose client is still there, no longer
// waiting; null when there is none. Ones whose client went away are dropped.
IpcConnection* Automation::takeChildWaiter(const QString& lead) {
    for (qsizetype i = 0; i < m_childWaiters.size();) {
        if (m_childWaiters[i].lead != lead) {
            ++i;
            continue;
        }
        const ChildWaiter w = m_childWaiters.takeAt(i);
        if (w.timer) w.timer->stop();
        if (!w.connection) continue;
        if (!w.connection->peerGone()) return w.connection;
        w.connection->reply(fail("The client is gone"));  // closes it
    }
    return nullptr;
}

void Automation::keepChildEvent(const QString& lead, const QJsonObject& event) {
    QList<QJsonObject>& pending = m_childEvents[lead];
    pending << event;
    while (pending.size() > 100) pending.removeFirst();
}

void Automation::workerEvent(const QString& childId, QJsonObject event) {
    const QString lead = m_parentOf.value(childId);
    if (lead.isEmpty()) return;
    event = buildChildEvent(childId, event);
    QList<IpcConnection*> waiting;
    while (IpcConnection* c = takeChildWaiter(lead)) waiting << c;
    if (waiting.isEmpty()) return keepChildEvent(lead, event);
    for (IpcConnection* c : std::as_const(waiting)) c->reply(ok({{"matched", true}, {"events", QJsonArray{event}}}));
}

// As cortlandd's DaemonServer::tellLead: in a live wait's reply, or typed
// into the lead's pane, never both.
bool Automation::tellLead(const QString& childId, const QString& lead, const QString& from, const QString& text,
                          const QString& taskId, QJsonObject event) {
    if (lead.isEmpty()) return false;
    const QString type = event.value("type").toString();
    event = buildChildEvent(childId, event);
    event["from"] = from;
    event["text"] = agentmail::clean(text);
    if (!taskId.isEmpty()) event["task"] = taskId;
    if (IpcConnection* waiter = takeChildWaiter(lead)) {
        waiter->reply(ok({{"matched", true}, {"events", QJsonArray{event}}}));
        return true;
    }
    const TerminalView* l = pane(lead);
    if (!l || !l->running()) {
        keepChildEvent(lead, event);  // no program to type it into
        return false;
    }
    QList<QPair<QString, QString>> attributes{{"task", taskId}};
    if (type != "message") attributes << qMakePair(QStringLiteral("kind"), type);
    deliver(lead, agentmail::wrap(from, text, attributes), event);
    return false;
}

// What `lead`'s workers sent that hasn't reached it, oldest first: taken out
// of its mail, so it isn't typed as well.
QList<QJsonObject> Automation::takeChildEvents(const QString& lead) {
    QList<QJsonObject> events = m_childEvents.take(lead);
    if (auto box = m_outbox.find(lead); box != m_outbox.end()) {
        for (qsizetype i = 0; i < box->size();) {
            if (box->at(i).event.isEmpty()) ++i;
            else events << box->takeAt(i).event;
        }
        // (An emptied box goes at its next flush, with the pane's notice.)
    }
    std::stable_sort(events.begin(), events.end(), [](const QJsonObject& a, const QJsonObject& b) {
        return a.value("at").toString() < b.value("at").toString();
    });
    return events;
}

void Automation::onPaneFinished(TerminalView* view, int exitCode) {
    const QString id = view->paneId();
    const QString lead = m_parentOf.value(id);
    if (lead.isEmpty()) return;
    const QString name = view->paneName();
    taskboard::Worker* worker = nullptr;
    taskboard::Task* task = taskOfWorker(id, &worker);
    const QString target = worker ? worker->id : name.isEmpty() ? id : name;
    const QString report = agentmail::exitReport(exitCode, view->readVisible(), target);
    if (task && worker) {
        if (!worker->status.startsWith("accepted"))
            worker->status = exitCode < 0 ? QStringLiteral("ended") : QStringLiteral("exited %1").arg(exitCode);
        logToTask(*task, taskboard::label(*worker), "lead", "exit", report);
    }
    tellLead(id, lead, senderLabel(id), report, task ? task->id : QString(), {{"type", "exit"}, {"exit_code", exitCode}});
}

void Automation::waitChildren(IpcConnection* c, const QString& lead, int timeoutMs) {
    if (c->peerGone()) return c->reply(fail("The client is gone"));  // nobody to take what's pending
    if (const QList<QJsonObject> pending = takeChildEvents(lead); !pending.isEmpty()) {
        QJsonArray events;
        for (const QJsonObject& e : pending) events << e;
        c->reply(ok({{"matched", true}, {"events", events}}));
        return;
    }
    if (std::none_of(m_parentOf.cbegin(), m_parentOf.cend(), [&](const QString& p) { return p == lead; }))
        return c->reply(fail("No workers report to that pane; start them with report (cortland-ctl run)"));
    auto* timer = new QTimer(c);
    timer->setSingleShot(true);
    QPointer<IpcConnection> conn(c);
    connect(timer, &QTimer::timeout, this, [this, conn] {
        for (int i = m_childWaiters.size() - 1; i >= 0; --i)
            if (m_childWaiters[i].connection == conn) m_childWaiters.removeAt(i);
        if (conn) conn->reply(ok({{"matched", false}, {"events", QJsonArray()}}));
    });
    m_childWaiters << ChildWaiter{conn, lead, timer};
    timer->start(timeoutMs);
}

QVariantList Automation::reviewAgentPanes() const {
    QHash<QString, QList<TerminalView*>> byTab;
    for (TerminalView* v : panes()) byTab[v->tabId()] << v;
    QVariantList out;
    for (TerminalView* v : panes()) {
        const QList<TerminalView*>& tab = byTab[v->tabId()];
        const auto usage = usageFrom(m_telemetry.value(v->paneId()));
        const QString name = usage && usage->model ? telemetry::shortModel(*usage->model) : tr("Agent");
        const QString title = m_tabTitles.value(v->tabId());
        const QString place = !v->paneName().isEmpty() ? tr("%1 \u00b7 %2").arg(title, v->paneName())
                              : tab.size() > 1          ? tr("%1 \u00b7 pane %2").arg(title).arg(tab.indexOf(v) + 1)
                                                        : title;
        out << QVariantMap{{"id", v->paneId()},
                           {"label", name + QStringLiteral(" \u00b7 ") + place},
                           {"directory", v->workingDirectory()},
                           {"runsAgent", v->agentState() != "idle"},
                           {"worktree", v->inWorktree() ? v->repoRoot() : QString()}};
    }
    return out;
}

bool Automation::sendToAgent(const QString& paneId, const QString& text) {
    TerminalView* view = pane(paneId);
    if (!view || !view->running() || text.isEmpty()) return false;
    view->paste(text);
    QPointer<TerminalView> guard(view);
    QTimer::singleShot(150, this, [guard] {
        if (guard) guard->sendText("\r");
    });
    return true;
}

void Automation::emitDiffEvent(int id, const QString& paneId, const QString& path, const QString& decision) {
    QJsonObject e{{"type", "diff"}, {"path", path}, {"decision", decision}, {"at", isoNow()}};
    if (id > 0) e["id"] = id;
    if (!paneId.isEmpty()) e["approval_pane_id"] = paneId;
    broadcast(e);
}

static bool passes(const QJsonObject& e, const QString& paneId, const QString& type) {
    if (e.value("type").toString() == "hello") return true;
    if (!type.isEmpty() && e.value("type").toString() != type) return false;
    if (!paneId.isEmpty() && e.value("pane_id").toString() != paneId) return false;
    return true;
}

void Automation::broadcast(const QJsonObject& event) {
    // A subscriber that can't take the line is dropped inside streamLine,
    // which emits hungUp, and the hungUp handler removes it from
    // m_subscribers there and then. So walk a copy, and sweep the closed
    // ones afterwards: removing by index here as well removed an entry twice,
    // past the end of the list, and corrupted the heap.
    const QList<Subscriber> subscribers = m_subscribers;
    for (const Subscriber& s : subscribers)
        if (s.connection && !s.connection->closed() && passes(event, s.paneId, s.type) &&
            (!s.restricted || maySeeFrom(pane(s.callerPane), pane(event.value("pane_id").toString()))))
            s.connection->streamLine(event);
    m_subscribers.removeIf([](const Subscriber& s) { return !s.connection || s.connection->closed(); });
}

void Automation::subscribe(IpcConnection* c, const QJsonObject& r) {
    m_subscribers.erase(std::remove_if(m_subscribers.begin(), m_subscribers.end(),
                                       [](const Subscriber& s) { return !s.connection || s.connection->closed(); }),
                        m_subscribers.end());
    if (m_subscribers.size() >= 64) {
        c->reply(fail("Too many event subscribers"));
        return;
    }
    Subscriber s;
    s.connection = c;
    s.paneId = r.value("pane_id").toString().toLower();
    s.type = r.value("type").toString().left(64);
    if (c->restricted()) {
        s.restricted = true;
        if (const TerminalView* caller = sandboxCaller(c)) s.callerPane = caller->paneId();
    }
    auto visible = [this, &s](const QJsonObject& e) {
        return !s.restricted || maySeeFrom(pane(s.callerPane), pane(e.value("pane_id").toString()));
    };
    if (!c->beginStream()) return;
    // hello and the backlog go out before any live event can interleave;
    // everything here runs on one thread, so that holds by construction.
    if (!c->streamLine({{"type", "hello"}, {"at", isoNow()}})) return;
    if (r.value("backlog").toBool(true)) {
        QStringList ids = m_lastAgentEvent.keys();
        ids.sort();
        for (const QString& id : ids) {
            const QJsonObject e = m_lastAgentEvent.value(id);
            if (passes(e, s.paneId, s.type) && visible(e) && !c->streamLine(e)) return;
        }
    }
    connect(c, &IpcConnection::hungUp, this, [this](IpcConnection* gone) {
        for (int i = m_subscribers.size() - 1; i >= 0; --i)
            if (m_subscribers[i].connection == gone) m_subscribers.removeAt(i);
    });
    m_subscribers << s;
}

// --- waits ----------------------------------------------------------------------------

void Automation::waitAgentStatus(IpcConnection* c, TerminalView* view, const QString& status, int timeoutMs) {
    if (view->agentState() == status) {
        c->reply(ok({{"matched", true}}));
        return;
    }
    QPointer<IpcConnection> conn(c);
    auto* timer = new QTimer(c);
    timer->setSingleShot(true);
    auto done = std::make_shared<bool>(false);
    auto finish = [conn, done, timer](const QJsonObject& response) {
        if (*done) return;
        *done = true;
        timer->stop();
        if (conn) conn->reply(response);
    };
    connect(view, &TerminalView::agentStateChanged, c, [view, status, finish] {
        if (view->agentState() == status) finish(ok({{"matched", true}}));
    });
    connect(view, &QObject::destroyed, c, [finish] { finish(fail("Pane closed while waiting")); });
    connect(timer, &QTimer::timeout, c, [finish] { finish(ok({{"matched", false}})); });
    timer->start(timeoutMs);
}

void Automation::waitOutput(IpcConnection* c, TerminalView* view, const QString& match, int timeoutMs) {
    if (view->outputContains(match)) {
        c->reply(ok({{"matched", true}}));
        return;
    }
    QPointer<IpcConnection> conn(c);
    auto* timer = new QTimer(c);
    timer->setSingleShot(true);
    auto done = std::make_shared<bool>(false);
    // The last match.size()-1 characters carry over, so a match split across
    // two chunks is still found.
    auto carry = std::make_shared<QString>(view->matcherText().right(match.size() - 1));
    auto finish = [conn, done, timer](const QJsonObject& response) {
        if (*done) return;
        *done = true;
        timer->stop();
        if (conn) conn->reply(response);
    };
    connect(view, &TerminalView::matcherOutput, c, [match, carry, finish](const QString& chunk) {
        const QString text = *carry + chunk;
        if (text.contains(match)) {
            finish(ok({{"matched", true}}));
            return;
        }
        *carry = text.right(match.size() - 1);
    });
    connect(view, &QObject::destroyed, c, [finish] { finish(fail("Pane closed while waiting")); });
    connect(timer, &QTimer::timeout, c, [finish] { finish(ok({{"matched", false}})); });
    timer->start(timeoutMs);
}

// --- structural replies from QML --------------------------------------------------------

void Automation::splitDone(int requestId, const QString& newPaneId, const QString& error) {
    QPointer<IpcConnection> c = m_pendingSplits.take(requestId);
    if (!c) {
        m_pendingNames.remove(requestId);
        m_pendingReplaces.remove(requestId);
        m_pendingParents.remove(requestId);
        m_pendingWorkers.remove(requestId);
        return;
    }
    if (!error.isEmpty()) {
        m_pendingNames.remove(requestId);
        m_pendingReplaces.remove(requestId);
        m_pendingParents.remove(requestId);
        if (const QString key = m_pendingWorkers.take(requestId); !key.isEmpty() && m_tasks.contains(key.section(' ', 0, 0))) {
            taskboard::Task& t = m_tasks[key.section(' ', 0, 0)];
            t.workers.removeIf([&](const taskboard::Worker& x) { return x.id == key.section(' ', 1, 1); });
            saveTask(t);
        }
        c->reply(fail(error));
        return;
    }
    // The new view registers itself when QML creates it; give it a turn.
    QTimer::singleShot(0, this, [this, c, newPaneId, requestId] {
        if (!c) return;
        TerminalView* v = pane(newPaneId);
        const QString name = m_pendingNames.take(requestId);
        const QString replaces = m_pendingReplaces.take(requestId);
        // Checked when the split was asked for; taken over from an exited
        // pane or the one it replaces now.
        if (v && !name.isEmpty()) giveName(v->paneId(), name, replaces);
        if (const QString parent = m_pendingParents.take(requestId); v && pane(parent))
            m_parentOf.insert(v->paneId(), parent);
        if (const QString key = m_pendingWorkers.take(requestId); !key.isEmpty()) {
            taskboard::Task* t = m_tasks.contains(key.section(' ', 0, 0)) ? &m_tasks[key.section(' ', 0, 0)] : nullptr;
            taskboard::Worker* w = t ? t->worker(key.section(' ', 1, 1)) : nullptr;
            if (t && w && v) {
                w->paneId = v->paneId();
                w->status = "working";
                saveTask(*t);
            } else if (t && w) {
                t->workers.removeIf([&](const taskboard::Worker& x) { return x.id == w->id; });
                saveTask(*t);
            }
        }
        c->reply(v ? ok({{"pane", paneInfo(v)}}) : fail("Unable to split pane (the tab may be at its pane limit)"));
    });
}

// --- tasks ----------------------------------------------------------------------------

taskboard::Task* Automation::taskOfWorker(const QString& paneId, taskboard::Worker** worker) {
    if (paneId.isEmpty()) return nullptr;
    for (auto it = m_tasks.begin(); it != m_tasks.end(); ++it) {
        for (taskboard::Worker& w : it->workers) {
            if (w.paneId != paneId) continue;
            if (worker) *worker = &w;
            return &it.value();
        }
    }
    return nullptr;
}

bool Automation::workerAtWork(const QString& paneId) const {
    if (paneId.isEmpty()) return false;
    for (const taskboard::Task& t : m_tasks)
        for (const taskboard::Worker& w : t.workers)
            if (w.paneId == paneId && !t.done && taskboard::atWork(w)) return true;
    return false;
}

QString Automation::senderLabel(const QString& paneId) const {
    for (const taskboard::Task& t : m_tasks)
        if (const taskboard::Worker* w = t.workerForPane(paneId)) return taskboard::label(*w);
    TerminalView* v = pane(paneId);
    return agentmail::label(v ? v->paneName() : QString(), shortIdOf(paneId));
}

void Automation::saveTask(const taskboard::Task& task) {
    QString error;
    if (!taskboard::save(task.file, taskboard::render(task), &error)) qWarning().noquote() << error;
    emit agentRowsChanged();  // headers and the Agents panel show task state
}

QVariantMap Automation::workerBadge(const taskboard::Worker& w) const {
    TerminalView* v = pane(w.paneId);
    if (v && v->running() && v->agentState() == "ready") return {{"status", tr("needs you")}, {"tone", "attention"}};
    QString tone = "quiet";
    if (w.status == "working" || w.status == "starting") tone = "active";
    else if (w.status == "waiting on lead" || w.status == "reported") tone = "waiting";
    else if (w.status.startsWith("accepted") || w.status == "exited 0") tone = "good";
    else if (w.status.startsWith("exited") || w.status == "ended") tone = "bad";
    return {{"status", w.status}, {"tone", tone}};
}

const taskboard::Task* Automation::taskOfTab(const QString& tabId) const {
    for (const taskboard::Task& t : m_tasks) {
        if (t.done) continue;
        if (TerminalView* lead = pane(t.leadPane); lead && lead->tabId() == tabId) return &t;
    }
    return nullptr;
}

// A lead's status, from how many wait on it and how many are open.
QString Automation::leadStatus(int waiting, int open) {
    return waiting ? tr("%1 waiting on lead").arg(waiting) : open == 1 ? tr("1 worker") : tr("%1 workers").arg(open);
}

bool Automation::queueInProgress(const QString& state) {
    return state == "running" || state == "checking" || state == "review" || state == "blocked";
}

QStringList Automation::queueLeadPanes() const {
    QStringList out;
    for (const QJsonObject& o : m_queueLed) {
        const QString lead = o.value("lead").toString();
        if (o.value("state").toString() != "draft" && !out.contains(lead)) out << lead;
    }
    return out;
}

QVariantMap Automation::closingLeads(const QStringList& panes, bool tab) const {
    // Questions go only to a pane with an agent in it: closing any other
    // changes nothing for its workers.
    const auto leads = [&](const QString& id) { return panes.contains(id) && runsAgent(pane(id)); };
    QStringList inProgress, toStart, workers;
    for (const QJsonObject& o : m_queueLed) {
        if (!leads(o.value("lead").toString())) continue;
        const QString state = o.value("state").toString(), title = o.value("title").toString();
        if (!queueInProgress(state)) {
            if (state != "draft") toStart << title;
        } else if (!panes.contains(o.value("pane").toString())) {
            inProgress << title;
        }
    }
    for (const taskboard::Task& t : m_tasks) {
        if (t.done || !leads(t.leadPane)) continue;
        for (const taskboard::Worker& w : t.workers)
            if (taskboard::atWork(w) && workerOpen(w) && !panes.contains(w.paneId)) workers << taskboard::label(w);
    }
    const int active = int(inProgress.size() + workers.size());
    if (active == 0 && toStart.isEmpty()) return {};

    // At most two by name. Filled in at once: a title may have a "%1" in it.
    const auto names = [](const QStringList& all) {
        if (all.size() == 1) return all[0];
        if (all.size() == 2) return tr("%1 and %2").arg(all[0], all[1]);
        return tr("%1, %2 and %3 more").arg(all[0], all[1], QString::number(all.size() - 2));
    };
    QStringList text;
    if (inProgress.size() == 1)
        text << tr("%1 will keep running, and its questions will come to you instead.").arg(inProgress[0]);
    else if (!inProgress.isEmpty())
        text << tr("%1 will keep running, and their questions will come to you instead.").arg(names(inProgress));
    else if (!toStart.isEmpty())
        text << tr("Questions from %1 will come to you instead.").arg(names(toStart));
    if (!text.isEmpty()) text << tr("To make it the lead again, resume its conversation in a new pane.");
    if (workers.size() == 1)
        text << tr("%1 will keep running, but nobody reads what it reports while its lead is closed. "
                   "Its reports stay in the task's file.").arg(workers[0]);
    else if (!workers.isEmpty())
        text << tr("%1 will keep running, but nobody reads what they report while their lead is closed. "
                   "Their reports stay in the task's file.").arg(names(workers));

    QString title;
    if (active == 0) title = tab ? tr("This tab leads work that hasn't started") : tr("This pane leads work that hasn't started");
    else if (active == 1) title = tab ? tr("This tab leads 1 active worker") : tr("This pane leads 1 active worker");
    else title = (tab ? tr("This tab leads %1 active workers") : tr("This pane leads %1 active workers")).arg(active);
    return {{"title", title}, {"text", text.join(QLatin1Char(' '))}};
}

void Automation::addQueueLead(QVariantMap& tag, const QString& paneId) const {
    int waiting = 0, inProgress = 0, toStart = 0, loose = 0;
    QSet<QString> stacks;
    QString title;  // of the one stack or item
    QVariantList leads;
    for (const QJsonObject& o : m_queueLed) {
        if (o.value("lead").toString() != paneId) continue;
        const QString state = o.value("state").toString(), stack = o.value("stack").toString();
        if (stack.isEmpty()) ++loose;
        else stacks.insert(o.value("root").toString() + QLatin1Char('\n') + stack);
        title = o.value(stack.isEmpty() ? "title" : "stack_title").toString();
        const bool asks = o.value("waiting").toBool();
        QString word;
        if (state == "running") word = tr("working");
        else if (state == "checking") word = tr("checking");
        else if (state == "review") word = asks ? tr("waiting on lead") : tr("in review");
        else if (state == "blocked") word = asks ? tr("waiting on lead") : tr("blocked");
        if (word.isEmpty()) {
            // Not under way: a draft isn't yet to start, anything else is.
            if (state != "draft") ++toStart;
            continue;
        }
        ++inProgress;
        if (asks) ++waiting;
        leads << QVariantMap{{"title", o.value("title").toString()}, {"state", word}, {"pane", o.value("pane").toString()},
                             {"root", o.value("root").toString()}, {"item", o.value("id").toString()}};
    }
    const int taskWaiting = tag.take("waitingWorkers").toInt(), taskOpen = tag.take("openWorkers").toInt();
    if (loose == 0 && stacks.isEmpty()) return;
    if (tag.isEmpty()) {
        const QString inStacks = stacks.size() == 1 ? tr("1 stack") : tr("%1 stacks").arg(stacks.size());
        const QString items = loose == 1 ? tr("1 item") : tr("%1 items").arg(loose);
        const QString what = stacks.size() + loose == 1 ? title
                             : loose == 0               ? inStacks
                             : stacks.isEmpty()         ? items
                                                        : inStacks + QStringLiteral(", ") + items;
        tag = {{"title", pane(paneId) ? pane(paneId)->paneName() : QString()}, {"role", tr("lead · %1").arg(what)}, {"lead", true}};
    }
    waiting += taskWaiting;
    const int open = inProgress + taskOpen;
    // Drafts alone: nothing to count.
    tag["status"] = waiting || open ? leadStatus(waiting, open) : toStart ? tr("%1 to start").arg(toStart) : QString();
    tag["tone"] = waiting ? "waiting" : "quiet";
    tag["leads"] = tag.value("leads").toList() + leads;
}

bool Automation::workerOpen(const taskboard::Worker& w) const {
    if (pane(w.paneId)) return true;
    if (const auto h = m_headless.constFind(w.paneId); h != m_headless.cend()) return !h->exited;
    // Another window's pane says nothing here when its agent exits: the task does.
    if (w.paneId.isEmpty() || w.status.startsWith("exited") || w.status == "ended") return false;
    return std::any_of(m_sessionPanes.cbegin(), m_sessionPanes.cend(), [&](const QString& id) { return id == w.paneId; });
}

QString Automation::agentLines(const QString& paneId) const {
    const QJsonObject work = m_agentWork.value(paneId);
    const qint64 now = QDateTime::currentMSecsSinceEpoch();
    QStringList lines{queue::doingText(work.value("doing").toObject(), now), queue::workForText(work, now)};
    lines.removeAll(QString());
    return lines.join(QLatin1Char('\n'));
}

QVariantMap Automation::paneTags() const {
    QHash<QString, int> perTab;
    for (TerminalView* v : panes()) ++perTab[v->tabId()];
    QVariantMap out;
    for (TerminalView* v : panes()) {
        const QString id = v->paneId();
        QVariantMap tag;
        for (const taskboard::Task& t : m_tasks) {
            if (const taskboard::Worker* w = t.workerForPane(id)) {
                tag = workerBadge(*w);
                tag["title"] = w->id;
                tag["role"] = w->role;
            } else if (t.leadPane == id && !t.done) {
                int waiting = 0, open = 0;
                QVariantList leads;
                for (const taskboard::Worker& w : t.workers) {
                    const bool isOpen = workerOpen(w);
                    if (isOpen)
                        leads << QVariantMap{{"title", taskboard::label(w)},
                                             {"state", workerBadge(w).value("status")},
                                             {"pane", w.paneId}};
                    if (w.status == "waiting on lead" || w.status == "reported") ++waiting;
                    if (isOpen) ++open;
                }
                tag = {{"title", t.id},
                       {"role", t.title.isEmpty() ? tr("lead") : tr("lead · %1").arg(t.title)},
                       {"status", leadStatus(waiting, open)},
                       {"tone", waiting ? "waiting" : "quiet"},
                       {"lead", true},
                       {"waitingWorkers", waiting},
                       {"openWorkers", open},
                       {"leads", leads}};
            }
        }
        if (tag.isEmpty() || tag.value("lead").toBool()) addQueueLead(tag, id);
        else
            for (const QJsonObject& o : m_queueLed)
                if (o.value("pane").toString() == id) {
                    tag["ledBy"] = o.value("lead_label").toString();
                    tag["ledByPane"] = o.value("lead").toString();
                    break;
                }
        // Every pane in a split tab gets a header, so each one's short id
        // shows; a pane alone in its tab shows it on the tab instead.
        if (tag.isEmpty() && perTab.value(v->tabId()) > 1)
            tag = {{"title", v->paneName()}, {"role", ""}, {"status", ""}, {"tone", "quiet"}};
        if (!tag.isEmpty()) {
            tag["shortId"] = shortIdOf(id);
            out.insert(id, tag);
        }
    }
    return out;
}

void Automation::logToTask(taskboard::Task& task, const QString& from, const QString& to, const QString& kind,
                           const QString& text) {
    task.log << taskboard::Entry{QDateTime::currentDateTimeUtc(), from, to, kind, agentmail::clean(text)};
    saveTask(task);
}

QJsonObject Automation::taskJson(const taskboard::Task& t) const {
    QJsonArray workers;
    for (const taskboard::Worker& w : t.workers) {
        QJsonObject o{{"id", w.id}, {"role", w.role}, {"part", w.part}, {"status", w.status}, {"pane_id", w.paneId}};
        if (!w.doneWhen.isEmpty()) o["done_when"] = w.doneWhen;
        // Its proof, judged as the card judges it, for the lead to read
        // before it accepts (never for the queue's workers and reviewers).
        if (!taskboard::isQueueTask(t)) {
            if (!w.proof.isEmpty())
                o["proof"] = proof::workerResults(w.proof, t.request, w.part, t.workers.size() == 1);
            if (w.proofAsked) o["proof_asked"] = true;
        }
        if (TerminalView* v = pane(w.paneId)) {
            o["agent_status"] = v->agentState();
            o["running"] = v->running();
        }
        workers << o;
    }
    QJsonObject out{{"task", t.id}, {"title", t.title}, {"file", t.file}, {"done", t.done}, {"lead", t.leadPane},
                    {"workers", workers}};
    if (!t.queueItem.isEmpty()) out["queue_item"] = t.queueItem;
    if (const QString root = taskboard::queueRoot(t); !root.isEmpty()) out["queue_root"] = root;
    return out;
}

QString Automation::closeBlocker(const taskboard::Worker& w) const {
    TerminalView* v = pane(w.paneId);
    if (!v || !v->running()) return {};
    if (v->agentState() == "working") return QStringLiteral("still working");
    if (w.status == "waiting on lead") return QStringLiteral("waiting for an answer to its question");
    return {};
}

void Automation::handleTask(IpcConnection* c, const QString& action, const QJsonObject& r, const QString& paneId) {
    auto invalid = [&] { c->reply(fail("Invalid arguments for command: " + action)); };
    const QString caller = callerPane(c);
    const QString text = r.value("text").toString();
    if (text.size() > 100000) return invalid();
    const QString taskId = r.value("task").toString().trimmed().toLower();
    taskboard::Task* task = m_tasks.contains(taskId) ? &m_tasks[taskId] : nullptr;
    // From a sandboxed pane, only tasks it leads or works on exist: it can't
    // read or write notes into anyone else's (ids are short enough to guess).
    if (task && c->restricted() && task->leadPane != caller && !task->workerForPane(caller)) task = nullptr;
    // Other workers can't steer a task's workers; its lead and the person can.
    // A sandboxed pane is never "the person".
    auto mayManage = [&](const taskboard::Task& t) {
        return caller == t.leadPane || (!c->restricted() && !taskOfWorker(caller));
    };

    if (action == "task_new") {
        if (text.trimmed().isEmpty()) return invalid();
        TerminalView* lead = pane(caller);
        if (!lead) return c->reply(fail("task new must run inside a Cortland pane; that pane becomes the task's lead"));
        if (taskOfWorker(caller)) return c->reply(fail("A worker can't start a task of its own"));
        QString cwd = lead->workingDirectory();
        if (cwd.isEmpty() || cwd == "~") cwd = QDir::homePath();
        const QString dir = taskboard::tasksDir(lead->repoRoot(), cwd);
        taskboard::Task t;
        t.request = text;
        t.title = r.value("name").toString().simplified().left(80);
        t.leadPane = caller;
        t.created = QDateTime::currentDateTimeUtc();
        QString error;
        for (int attempt = 0; attempt < 5; ++attempt) {
            t.id = taskboard::newId([&](const QString& id) {
                return m_tasks.contains(id) || QFileInfo::exists(QDir(dir).filePath(id + ".md"));
            });
            if (t.id.isEmpty()) break;
            t.file = QDir(dir).filePath(t.id + ".md");
            if (taskboard::createNew(t.file, taskboard::render(t), &error)) {
                m_tasks.insert(t.id, t);
                return c->reply(ok({{"task", t.id}, {"file", t.file}}));
            }
        }
        return c->reply(fail(error.isEmpty() ? QStringLiteral("Couldn't choose a task id") : error));
    }

    if (action == "task_spawn") {
        if (!task) return c->reply(fail("No task " + taskId));
        // Without cortlandd every worker needs a pane to run in.
        if (r.value("headless").toBool())
            return c->reply(fail("A worker with no pane needs cortlandd ([sessions] in config.toml)"));
        if (task->done) return c->reply(fail(QStringLiteral("Task %1 is done").arg(task->id)));
        if (caller != task->leadPane) return c->reply(fail("Only the task's lead can start its workers"));
        QStringList argv;
        for (const QJsonValue& v : r.value("command").toArray()) argv << v.toString();
        if (argv.isEmpty() || argv.first().isEmpty()) return invalid();
        taskboard::Worker w;
        w.id = QStringLiteral("%1.%2").arg(task->id).arg(task->nextWorker++);
        w.role = r.value("role").toString().simplified().left(40);
        w.part = text.trimmed();
        w.doneWhen = r.value("done_when").toString().trimmed();
        if (w.part.size() > 8000 || w.doneWhen.size() > 4000)
            return c->reply(fail("Keep the part under 8000 characters and done-when under 4000; put longer detail "
                                 "in the task file with task note"));
        w.command = argv.join(' ');
        w.status = "starting";
        // An agent starts with Cortland's brief as its prompt: who it is, the
        // request verbatim, its part, and how to ask and report.
        static const QStringList agents = {"claude", "codex", "pi", "agy", "antigravity", "opencode", "gemini", "amp", "droid", "cursor-agent", "copilot", "grok"};
        const bool isAgent = agents.contains(QFileInfo(argv.first()).fileName());
        const bool brief = r.contains("brief") ? r.value("brief").toBool() : isAgent;
        if (brief) {
            if (w.part.isEmpty())
                return c->reply(fail("An agent worker needs its part (--part); Cortland writes its prompt from it"));
            argv << taskboard::brief(*task, w);
        }
        if (w.part.isEmpty()) w.part = w.command;
        QJsonObject split{{"direction", r.value("direction").toString("right")}, {"focus", false}, {"report", true},
                          {"command", QJsonArray::fromStringList(argv)}};
        if (r.contains("name")) split["name"] = r.value("name");
        else if (QString e; !w.role.isEmpty() && !panenames::normalized(w.role, &e).isNull() &&
                            panenames::holderOf(w.role, paneDirectory()).isEmpty())
            split["name"] = w.role;
        if (r.contains("cwd")) split["cwd"] = r.value("cwd");
        if (r.contains("worktree")) split["worktree"] = r.value("worktree");
        for (const char* key : {"sandbox", "sandbox_network"})
            if (r.contains(key)) split[key] = r.value(key);
        task->workers << w;
        saveTask(*task);
        return splitRequest(c, split, task->leadPane, task->id + ' ' + w.id);
    }

    if (action == "task_ask" || action == "task_report") {
        taskboard::Worker* w = nullptr;
        taskboard::Task* t = taskOfWorker(caller, &w);
        if (!t) return c->reply(fail("ask and report work only from a task's worker pane"));
        if (text.trimmed().isEmpty()) return invalid();
        const bool ask = action == "task_ask";
        const QString kind = ask ? QStringLiteral("question") : QStringLiteral("report");
        w->status = ask ? QStringLiteral("waiting on lead") : QStringLiteral("reported");
        TerminalView* leadView = pane(t->leadPane);
        logToTask(*t, taskboard::label(*w), "lead", kind, text);
        const bool waited = tellLead(caller, t->leadPane, taskboard::label(*w), text, t->id, {{"type", kind}});
        const bool delivered = waited || runsAgent(leadView);
        const bool queued = !delivered && leadView && leadView->running();
        if (!ask) lookAtWorkerFiles(caller, true);
        QJsonObject result{{"task", t->id}, {"delivered", delivered}};
        if (queued) {
            result["queued"] = true;
            result["note"] = "No agent is running in the lead's pane: the message is queued until one is";
        }
        return c->reply(ok(result));
    }

    if (action == "task_proof") {
        proof::Proof p;
        QString error;
        if (!proof::fromJson(r.value("proof").toObject(), &p, &error)) return c->reply(fail(error));
        if (caller.isEmpty()) return c->reply(fail("proof works only from a pane Cortland runs"));
        if (const taskboard::Task* t = taskOfWorker(caller); t && taskboard::isQueueTask(*t))
            return c->reply(fail(proof::queueRefusalText()));
        return c->reply(ok(takeProof(caller, std::move(p), r)));
    }

    if (action == "task_note") {
        taskboard::Task* own = taskOfWorker(caller);
        // Its own task only when it names none: one it can't have isn't swapped for it.
        taskboard::Task* t = taskId.isEmpty() ? own : task;
        if (!t) return c->reply(fail(taskId.isEmpty() ? QStringLiteral("Name the task") : "No task " + taskId));
        if (!taskboard::mayNote(*t, caller, own != nullptr)) return c->reply(fail(taskboard::kNoteRefusal));
        if (text.trimmed().isEmpty()) return invalid();
        const taskboard::Worker* w = own ? t->workerForPane(caller) : nullptr;
        const QString who = w ? taskboard::label(*w) : caller == t->leadPane ? QStringLiteral("lead") : QStringLiteral("you");
        logToTask(*t, who, QString(), "note", text);
        return c->reply(ok({{"task", t->id}}));
    }

    if (action == "task_status") {
        taskboard::Task* t = task ? task : taskOfWorker(caller);
        if (!t && taskId.isEmpty()) {
            // The lead's only open task.
            for (taskboard::Task& x : m_tasks) {
                if (x.leadPane != caller || x.done) continue;
                if (t) return c->reply(fail("This pane leads several tasks; name one"));
                t = &x;
            }
        }
        if (!t) return c->reply(fail(taskId.isEmpty() ? QStringLiteral("Name the task") : "No task " + taskId));
        return c->reply(ok(taskJson(*t)));
    }

    // Try it, from the proof card: the agent's site, started as its
    // screenshots are, left running until the card stops it (`stop`).
    if (action == "task_proof_try") {
        if (c->restricted()) return c->reply(fail("Not allowed from a sandboxed pane: " + action));
        const TerminalView* v = isUuid(paneId) ? pane(paneId) : nullptr;
        if (!v) return c->reply(fail("No such pane: the agent's session has closed"));
        const QString root = !v->repoRoot().isEmpty() ? v->repoRoot() : v->workingDirectory();
        if (!m_runSite) return c->reply(fail("Cortland can't start sites here"));
        const bool stop = r.value("stop").toBool();
        QPointer<IpcConnection> conn(c);
        m_runSite(paneId, root, proofConfig(root), stop, [conn, stop](bool done, const QString& url, const QString& error) {
            if (!conn) return;
            if (!done) return conn->reply(fail(error));
            conn->reply(ok(stop ? QJsonObject{{"stopped", true}} : QJsonObject{{"url", url}}));
        });
        return;
    }

    // Run again, from the proof card: the proof as the card has it, since a
    // pane's goes at its next turn and when it closes (proofagain.h).
    if (action == "task_proof_again") {
        if (c->restricted() || !caller.isEmpty()) return c->reply(fail(ProofAgain::notFromAgentsText()));
        if (!isUuid(paneId)) return invalid();
        if (!m_proofAgain) return c->reply(fail("Cortland can't run it here"));
        QPointer<IpcConnection> conn(c);
        m_proofAgain->run(paneId, r.value("root").toString(), r.value("proof").toObject(),
                          [conn](bool done, const proof::Proof& p, const QString& error) {
                              if (conn) conn->reply(done ? ok({{"proof", proof::toJson(p)}}) : fail(error));
                          });
        return;
    }

    // Send it back, from the proof card: the card has given the worker the
    // note (pasted, as review comments are); this records it as feedback.
    if (action == "task_send_back") {
        taskboard::Worker* w = nullptr;
        taskboard::Task* t = isUuid(paneId) ? taskOfWorker(paneId, &w) : nullptr;
        if (!t) return c->reply(fail("That pane isn't a task's worker"));
        if (taskboard::isQueueTask(*t)) return c->reply(fail("The queue sends back its own items, from the queue panel"));
        if (!mayManage(*t)) return c->reply(fail("Only the task's lead, or you, can do that"));
        if (text.trimmed().isEmpty()) return invalid();
        const bool setAside = taskboard::sendBack(*w);
        logToTask(*t, caller == t->leadPane ? QStringLiteral("lead") : QStringLiteral("you"), taskboard::label(*w),
                  "sent back", text);
        if (setAside)
            logToTask(*t, QStringLiteral("Cortland"), taskboard::label(*w), "note", taskboard::proofSetAsideText());
        return c->reply(ok(taskJson(*t)));
    }

    if (action == "task_accept" || action == "task_close") {
        taskboard::Worker* w = nullptr;
        taskboard::Task* t = isUuid(paneId) ? taskOfWorker(paneId, &w) : nullptr;
        if (!t) return c->reply(fail("That pane isn't a task's worker"));
        if (!mayManage(*t)) return c->reply(fail("Only the task's lead, or you, can do that"));
        if (action == "task_accept") {
            w->status = "accepted";
            logToTask(*t, caller == t->leadPane ? QStringLiteral("lead") : QStringLiteral("you"), taskboard::label(*w),
                      "accepted", text.isEmpty() ? QStringLiteral("Accepted.") : text);
            return c->reply(ok(taskJson(*t)));
        }
        if (!r.value("force").toBool())
            if (const QString why = closeBlocker(*w); !why.isEmpty())
                return c->reply(fail(QStringLiteral("%1 is %2; pass --force to close it anyway").arg(w->id, why)));
        // A worker alone in its tab goes with its tab.
        if (pane(w->paneId)) emit closeRequested(w->paneId, true);
        return c->reply(ok());
    }

    if (action == "task_done") {
        if (!task) return c->reply(fail("No task " + taskId));
        if (!mayManage(*task)) return c->reply(fail("Only the task's lead, or you, can finish it"));
        if (!r.value("force").toBool()) {
            QStringList blockers;
            for (const taskboard::Worker& w : task->workers)
                if (const QString why = closeBlocker(w); !why.isEmpty()) blockers << w.id + QStringLiteral(" is ") + why;
            if (!blockers.isEmpty())
                return c->reply(fail(QStringLiteral("Not done: %1. Pass --force to finish anyway.").arg(blockers.join("; "))));
        }
        const QString id = task->id;
        task->summary = text.trimmed();
        task->done = true;
        logToTask(*task, caller == task->leadPane ? QStringLiteral("lead") : QStringLiteral("you"), QString(), "done",
                  QStringLiteral("Task finished; its workers' panes are closed."));
        // A worker alone in its tab goes with its tab.
        QStringList closing;
        for (const taskboard::Worker& w : task->workers)
            if (pane(w.paneId)) closing << w.paneId;
        for (const QString& p : closing) emit closeRequested(p, true);
        return c->reply(ok({{"task", id}, {"file", m_tasks.value(id).file}}));
    }

    return invalid();
}

// --- splits ---------------------------------------------------------------------------

QVariantMap Automation::sandboxOptions(IpcConnection* c, const QJsonObject& r) const {
    QVariantMap options;
    if (r.contains("sandbox")) options["sandbox"] = r.value("sandbox").toBool();
    if (r.contains("sandbox_network")) options["sandboxNetwork"] = r.value("sandbox_network").toBool();
    // A sandboxed pane can only open panes that are at least as confined, or
    // asking for an unsandboxed one would be a way out. Anything on the
    // sandbox socket counts, even when its pane can't be found.
    const TerminalView* caller = pane(callerPane(c));
    if ((c && c->restricted()) || (caller && caller->sandboxed())) {
        options["sandbox"] = true;
        if (!caller || !caller->sandboxAllowNetwork()) options["sandboxNetwork"] = false;
        if (caller && caller->sandboxHosts()) options["hostsAtMost"] = *caller->sandboxHosts();
        return options;
    }
    // A queue worker's start (cortlandd's task_spawn for the queue): its
    // worktree trusted in the sandbox's copy of ~/.claude.json, the git
    // identity in its environment, its task file's folder read-only, and
    // what you allowed it after a sandbox denial read-write.
    // Never from a sandboxed caller, which could otherwise widen a sandbox.
    if (r.value("sandbox_trust").toBool()) options["trustWorkspace"] = true;
    // Kept in its session's metadata, so cortlandd can tell the pane if this
    // window goes before it says which one it opened.
    if (const QString token = r.value("spawn_token").toString(); !token.isEmpty()) options["spawnToken"] = token;
    // inherit_sandbox false: a split doesn't take on the source pane's
    // sandbox (a queue worker beside another, each in its own worktree).
    if (r.contains("inherit_sandbox") && !r.value("inherit_sandbox").toBool()) options["inheritSandbox"] = false;
    QStringList env, ro, rw;
    for (const QJsonValue& v : r.value("env").toArray())
        if (const QString e = v.toString(); e.indexOf('=') > 0 && e.size() < 4096) env << e;
    for (const QJsonValue& v : r.value("sandbox_ro").toArray())
        if (const QString p = v.toString(); p.startsWith('/')) ro << QDir::cleanPath(p);
    for (const QJsonValue& v : r.value("sandbox_rw").toArray())
        if (const QString p = v.toString(); p.startsWith('/')) rw << QDir::cleanPath(p);
    if (!env.isEmpty()) options["env"] = env;
    if (!ro.isEmpty()) options["extraRo"] = ro;
    if (!rw.isEmpty()) options["extraRw"] = rw;
    return options;
}

namespace {
Sandbox::Confinement confinementOf(const TerminalView* v) {
    Sandbox::Confinement c;
    if (!v) return c;
    c.sandboxed = v->sandboxed();
    c.root = v->sandboxRoot();
    c.network = !v->sandboxed() || v->sandboxAllowNetwork();
    c.hosts = v->sandboxHosts();
    return c;
}
const char* const kSandboxRefusal =
    "Not allowed from a sandboxed pane: it can act only on itself and on sandboxed panes confined at least as "
    "tightly (the same workspace or one inside it, offline if it is, and limited to hosts it can reach if it is "
    "limited)";
} // namespace

TerminalView* Automation::sandboxCaller(IpcConnection* c) const {
    if (!c || !c->restricted()) return nullptr;
    TerminalView* v = pane(callerPane(c));
    return v && v->sandboxed() ? v : nullptr;
}

std::optional<Sandbox::Confinement> Automation::callerConfinement(IpcConnection* c) const {
    if (const TerminalView* v = sandboxCaller(c)) return confinementOf(v);
    const auto h = m_headless.constFind(c->forwardedPane());
    if (h == m_headless.cend() || !h->meta.value("sandbox").toBool()) return std::nullopt;
    Sandbox::Confinement out;
    out.sandboxed = true;
    out.root = h->meta.value("sandboxRoot").toString();
    out.network = h->meta.value("sandboxAllowNetwork").toBool(true);
    if (h->meta.contains("sandboxHosts")) out.hosts = h->meta.value("sandboxHosts").toVariant().toStringList();
    return out;
}

// Linux addition: a web link for the person's browser, for programs in
// sandboxed panes, which have none (weblink.h, shellintegration::linkOpener).
void Automation::openUrl(IpcConnection* c, const QJsonObject& r) {
    if (!r.value("url").isString()) return c->reply(fail("Invalid arguments for command: open_url"));
    if (!m_remoteHost.isEmpty()) return c->reply(fail(weblink::remoteWindow(m_remoteHost)));
    const weblink::Decision link = weblink::decide(r.value("url").toString(), c->restricted(),
                                                   c->restricted() ? callerConfinement(c) : std::nullopt);
    if (!link.error.isEmpty()) return c->reply(fail(link.error));
    if (!m_openLink || !m_openLink(link.url))
        return c->reply(fail(weblink::cantOpen(QStringLiteral("no web browser could be started."))));
    c->reply(ok());
}

bool Automation::mayDriveFrom(const TerminalView* caller, const TerminalView* target) const {
    if (!caller || !target) return false;
    if (caller == target) return true;
    return Sandbox::mayDrive(confinementOf(caller), confinementOf(target));
}

bool Automation::mayDrive(IpcConnection* c, const TerminalView* target) const {
    if (!c || !c->restricted()) return true;
    return mayDriveFrom(sandboxCaller(c), target);
}

bool Automation::maySeeFrom(const TerminalView* caller, const TerminalView* target) const {
    if (mayDriveFrom(caller, target)) return true;
    if (!caller || !target) return false;
    if (m_parentOf.value(caller->paneId()) == target->paneId()) return true;
    for (const taskboard::Task& t : m_tasks)
        if (t.workerForPane(caller->paneId())) return t.leadPane == target->paneId();
    return false;
}

bool Automation::maySee(IpcConnection* c, const TerminalView* target) const {
    if (!c || !c->restricted()) return true;
    return maySeeFrom(sandboxCaller(c), target);
}

bool Automation::agentDrivesQueueReviewer(const QString& caller, const QString& target) const {
    const TerminalView* from = pane(caller);
    if (!from || caller == target) return false;
    const taskboard::Task* reviewing = nullptr;
    const taskboard::Worker* reviewer = nullptr;
    bool callerWorks = false;
    for (const taskboard::Task& t : m_tasks) {
        if (const taskboard::Worker* w = t.workerForPane(target); w && !reviewing) {
            reviewing = &t;
            reviewer = w;
        }
        if (t.workerForPane(caller)) callerWorks = true;
    }
    if (!reviewing || !taskboard::isQueueReviewer(*reviewing, *reviewer)) return false;
    return callerWorks || from->agentState() != "idle";
}

bool Automation::gitConfigProtected(const TerminalView* caller) const {
    return caller && !caller->sandboxRoot().isEmpty() && caller->sandboxGitConfigProtected();
}

QString Automation::confinedDirectory(const TerminalView* caller, const QString& requested, const QString& fallback,
                                      QString* error) const {
    const QString root = caller ? caller->sandboxRoot() : QString();
    auto inside = [&](const QString& dir) {
        const QString canonical = QFileInfo(dir).canonicalFilePath();
        return !root.isEmpty() && !canonical.isEmpty() && (canonical == root || canonical.startsWith(root + '/'));
    };
    if (!requested.isEmpty()) {
        if (inside(requested)) return requested;
        if (error) *error = QStringLiteral("A sandboxed pane can open panes only inside its own workspace (%1)")
                                .arg(root.isEmpty() ? QStringLiteral("it has none") : root);
        return {};
    }
    if (!fallback.isEmpty() && fallback != "~" && inside(fallback)) return fallback;
    return root.isEmpty() ? QDir::homePath() : root;
}

void Automation::splitRequest(IpcConnection* c, const QJsonObject& r, const QString& paneId, const QString& worker) {
    const QString dir = r.value("direction").toString();
    // new_tab_title (cortlandd, the queue's first worker): no pane to split
    // from; the new pane opens a tab of its own with that title, in the
    // background (docs/queue.md, "Where workers live"). Never from the
    // sandbox socket.
    if (!r.value("pane_id").isString() && r.value("new_tab_title").isString() && !(c && c->restricted()))
        return newTabPaneRequest(c, r, worker);
    if (!isUuid(paneId) || (dir != "right" && dir != "horizontal" && dir != "down" && dir != "vertical"))
        return c->reply(fail("Invalid arguments for command: pane_split"));
    QString cwd;
    if (r.contains("cwd")) {
        cwd = validatedDirectory(r.value("cwd").toString());
        if (cwd.isEmpty()) return c->reply(fail("Invalid arguments for command: pane_split"));
    }
    QStringList argv;
    if (r.contains("command")) {
        const QJsonArray a = r.value("command").toArray();
        if (a.isEmpty() || a.size() > 256) return c->reply(fail("Invalid arguments for command: pane_split"));
        for (const QJsonValue& v : a) {
            if (v.toString().size() > 32768) return c->reply(fail("Invalid arguments for command: pane_split"));
            argv << v.toString();
        }
    }
    const QString branch = r.value("worktree").toString();
    if (r.contains("worktree") && !worktree::isValidBranchName(branch)) return c->reply(fail("Invalid arguments for command: pane_split"));
    TerminalView* source = pane(paneId);
    if (!source) return c->reply(fail("Pane not found"));
    // replaces: the pane the new one stands in for (a queue item's previous
    // worker, from cortlandd), which gives up its name to it. Never from the
    // sandbox socket.
    const QString replaces = c && c->restricted() ? QString() : r.value("replaces").toString();
    QString name;
    if (r.contains("name")) {
        QString error;
        name = panenames::normalized(r.value("name").toString(), &error);
        if (name.isNull()) return c->reply(fail(error));
        if (const QString taken = nameTaken(name, replaces); !taken.isEmpty()) return c->reply(fail(taken));
    }
    // `report`: the new pane reports to the pane this request came from
    // (its exit, and its messages, wake that pane's wait_children).
    QString parent;
    if (r.value("report").toBool()) {
        parent = callerPane(c);
        if (parent.isEmpty())
            return c->reply(fail("report needs the request to come from inside a Cortland pane"));
    }
    if (tabPaneCount(source->tabId()) >= PaneLayout::kMaxPanes)
        return c->reply(fail("Unable to split pane (the tab may be at its pane limit)"));
    QString from = source->workingDirectory();
    QString worktreeRepo;
    if (c && c->restricted()) {
        // From inside a sandbox: next to a pane it may drive, in its own
        // workspace, and a worktree only of its own repository.
        const TerminalView* caller = sandboxCaller(c);
        if (!caller || !mayDriveFrom(caller, source)) return c->reply(fail(kSandboxRefusal));
        QString error;
        cwd = confinedDirectory(caller, cwd, from, &error);
        if (cwd.isEmpty()) return c->reply(fail(error));
        from = cwd;
        if (r.contains("worktree")) {
            if (caller->sandboxRoot().isEmpty())
                return c->reply(fail("A sandboxed pane without a workspace can't open a worktree"));
            // Only of a repository whose git config the sandbox couldn't
            // write: Cortland runs git there itself (worktree add runs hooks).
            if (!gitConfigProtected(caller))
                return c->reply(fail("A worktree can be opened from a sandboxed pane only in the repository it was "
                                     "started in"));
            worktreeRepo = caller->sandboxRoot();
        }
    }
    // worktree_repo: the repository cortlandd's queue pins for the worktree
    // (its root), in place of the source pane's folder, which a sandboxed
    // worker beside it chooses. Only from an unrestricted caller.
    QString pinnedRepo;
    if (!(c && c->restricted()) && r.contains("worktree_repo")) {
        pinnedRepo = validatedDirectory(r.value("worktree_repo").toString());
        if (pinnedRepo.isEmpty()) return c->reply(fail("Invalid arguments for command: pane_split"));
    }
    // Beside a sandboxed pane, whoever asks: never in the folder it's in,
    // which its agent chooses (a repository of its own, with hooks git would
    // run out here), but in its workspace, and only where the sandbox
    // couldn't write the git config.
    QString sandboxRepo = worktreeRepo;
    if (r.contains("worktree") && worktreeRepo.isEmpty() && pinnedRepo.isEmpty() && source->sandboxed()) {
        if (!gitConfigProtected(source))
            return c->reply(fail("A worktree can be opened beside a sandboxed pane only if that pane was started in a "
                                 "git repository"));
        sandboxRepo = source->sandboxRoot();
    }
    const QString sourceDir = !from.isEmpty() && from != "~" ? from : QString();
    const QString direction = dir == "right" || dir == "horizontal" ? "row" : "column";
    const bool focus = r.value("focus").toBool(true);
    const QVariantMap options = sandboxOptions(c, r);
    if (r.contains("worktree")) {
        // The repository is the one pinned, else the source pane's, else the
        // request's cwd, else ours; the worktree path overrides cwd.
        const QString repoDir = !sandboxRepo.isEmpty() ? sandboxRepo
                              : !pinnedRepo.isEmpty()  ? pinnedRepo
                              : !sourceDir.isEmpty()   ? sourceDir
                              : !cwd.isEmpty()         ? cwd
                                                       : QDir::currentPath();
        const bool confine = !worktreeRepo.isEmpty();
        const worktree::Source trust = !sandboxRepo.isEmpty() ? worktree::Source::SandboxWritable
                                     : !pinnedRepo.isEmpty()  ? worktree::Source::UntrustedBranch
                                                              : worktree::Source::Trusted;
        QPointer<IpcConnection> conn(c);
        inBackground(this,
                     [branch, repoDir, confine, trust]() -> worktree::Result<QString> {
                         // From a sandbox, the worktree must be the one Cortland makes for the
                         // branch, beside the repository: `git worktree list` reads entries the
                         // sandbox can write, so a reused path is only trusted when it's that one.
                         QString expected;
                         if (confine) {
                             const QString root = worktree::repositoryRoot(repoDir);
                             if (root.isEmpty()) return worktree::Result<QString>::fail("Not a git repository");
                             expected = worktree::pathForBranch(branch, root);
                         }
                         worktree::Result<QString> res = worktree::ensure(branch, repoDir, trust);
                         if (confine && res.value) {
                             const QString got = QFileInfo(*res.value).canonicalFilePath();
                             if (got.isEmpty() || got != QFileInfo(expected).canonicalFilePath())
                                 return worktree::Result<QString>::fail(
                                     QStringLiteral("Branch '%1' is checked out at %2, outside where a sandboxed pane "
                                                    "may open a worktree (%3)")
                                         .arg(branch, *res.value, expected));
                             res.value = got;
                         }
                         return res;
                     },
                     [this, conn, paneId, direction, argv, focus, options, name, replaces, parent, worker, confine](const worktree::Result<QString>& res) {
                         if (!conn) return;
                         if (!res.value) return conn->reply(fail(res.error));
                         QVariantMap opts = options;
                         if (confine) opts["confine"] = QVariantMap{{"root", *res.value}};
                         if (!pane(paneId)) return conn->reply(fail("Pane not found"));
                         const int id = m_nextRequest++;
                         m_pendingSplits.insert(id, conn);
                         if (!name.isEmpty()) m_pendingNames.insert(id, name);
                         if (!name.isEmpty() && !replaces.isEmpty()) m_pendingReplaces.insert(id, replaces);
                         if (!parent.isEmpty()) m_pendingParents.insert(id, parent);
                         if (!worker.isEmpty()) m_pendingWorkers.insert(id, worker);
                         emit splitRequested(id, paneId, direction, *res.value, argv, focus, opts);
                     });
        return;
    }
    if (cwd.isEmpty()) cwd = sourceDir;
    const int id = m_nextRequest++;
    m_pendingSplits.insert(id, c);
    if (!name.isEmpty()) m_pendingNames.insert(id, name);
    if (!name.isEmpty() && !replaces.isEmpty()) m_pendingReplaces.insert(id, replaces);
    if (!parent.isEmpty()) m_pendingParents.insert(id, parent);
    if (!worker.isEmpty()) m_pendingWorkers.insert(id, worker);
    emit splitRequested(id, paneId, direction, cwd, argv, focus, options);
}

void Automation::newTabPaneRequest(IpcConnection* c, const QJsonObject& r, const QString& worker) {
    const QString cwd = validatedDirectory(r.value("cwd").toString());
    if (cwd.isEmpty()) return c->reply(fail("Invalid arguments for command: pane_split"));
    QStringList argv;
    const QJsonArray a = r.value("command").toArray();
    if (a.size() > 256) return c->reply(fail("Invalid arguments for command: pane_split"));
    for (const QJsonValue& v : a) {
        if (v.toString().size() > 32768) return c->reply(fail("Invalid arguments for command: pane_split"));
        argv << v.toString();
    }
    const QString branch = r.value("worktree").toString();
    if (r.contains("worktree") && !worktree::isValidBranchName(branch))
        return c->reply(fail("Invalid arguments for command: pane_split"));
    // replaces: the pane the new one stands in for (a queue item's previous
    // worker, from cortlandd), which gives up its name to it. Never from the
    // sandbox socket.
    const QString replaces = c && c->restricted() ? QString() : r.value("replaces").toString();
    QString name;
    if (r.contains("name")) {
        QString error;
        name = panenames::normalized(r.value("name").toString(), &error);
        if (name.isNull()) return c->reply(fail(error));
        if (const QString taken = nameTaken(name, replaces); !taken.isEmpty()) return c->reply(fail(taken));
    }
    QSet<QString> tabs;
    for (TerminalView* v : panes()) tabs.insert(v->tabId());
    if (tabs.size() >= 20) return c->reply(fail("Tab limit (20) reached; close a tab first"));
    QVariantMap options = sandboxOptions(c, r);
    options["newTabTitle"] = r.value("new_tab_title").toString().left(80);
    QPointer<IpcConnection> conn(c);
    auto open = [this, conn, argv, options, name, replaces, worker](const QString& dir) {
        if (!conn) return;
        const int id = m_nextRequest++;
        m_pendingSplits.insert(id, conn);
        if (!name.isEmpty()) m_pendingNames.insert(id, name);
        if (!name.isEmpty() && !replaces.isEmpty()) m_pendingReplaces.insert(id, replaces);
        if (!worker.isEmpty()) m_pendingWorkers.insert(id, worker);
        emit splitRequested(id, QString(), "row", dir, argv, false, options);
    };
    if (!r.contains("worktree")) return open(cwd);
    const worktree::Source trust =
        r.contains("worktree_repo") ? worktree::Source::UntrustedBranch : worktree::Source::Trusted;
    inBackground(this, [branch, cwd, trust]() { return worktree::ensure(branch, cwd, trust); },
                 [conn, open](const worktree::Result<QString>& res) {
                     if (!conn) return;
                     if (!res.value) return conn->reply(fail(res.error));
                     open(*res.value);
                 });
}

// --- dispatch ---------------------------------------------------------------------------

void Automation::handle(IpcConnection* c, const QByteArray& line) {
    const QByteArray trimmed = line.trimmed();
    if (trimmed.isEmpty()) {
        c->reply(fail("Empty or invalid request"));
        return;
    }
    QJsonParseError err{};
    const QJsonDocument doc = QJsonDocument::fromJson(trimmed, &err);
    if (err.error != QJsonParseError::NoError || !doc.isObject() || !typesValid(doc.object())) {
        c->reply(fail("Invalid JSON command"));
        return;
    }
    QJsonObject r = doc.object();
    const QString action = r.value("action").toString();
    // A pane can be named in place of its id: a pane's name, or the title of
    // a tab with one pane (Linux addition). Hook reports keep ids only.
    static const QStringList targeted = {"pane_current", "pane_split",  "pane_focus",        "pane_close",
                                         "pane_send_text", "pane_run",  "pane_send_key",     "pane_read",
                                         "pane_rename",  "events",      "wait_agent_status", "wait_output",
                                         "pane_message", "wait_children", "task_accept", "task_close",
                                         "task_send_back", "pane_sandbox_info", "approval_list", "agent_summary", "verify_run"};
    if (targeted.contains(action) && !(c->restricted() && action == "approval_list") && r.value("pane_id").isString()) {
        const QString given = r.value("pane_id").toString();
        if (!given.isEmpty() && !isUuid(given)) {
            QString error;
            QList<panenames::Pane> dir = paneDirectory();
            if (action == "pane_read" && r.value("exited").toBool()) {
                // cortlandd knows the running ones; a tab's title means those.
                dir.removeIf([](const panenames::Pane& p) { return !p.exited; });
                for (panenames::Pane& p : dir) p.tabTitle.clear();
            }
            const QString id = panenames::resolve(given, dir, &error);
            if (id.isEmpty()) return c->reply(fail(error));
            r["pane_id"] = id;
        }
    }
    const QString paneId = r.value("pane_id").toString().toLower();
    auto invalid = [&] { c->reply(fail("Invalid arguments for command: " + action)); };
    auto terminal = [&]() -> TerminalView* {
        if (!isUuid(paneId)) return nullptr;
        return pane(paneId);
    };
    auto timeout = [&](int& out) {
        out = r.contains("timeout_ms") ? r.value("timeout_ms").toInt() : 30000;
        return out >= 1 && out <= 3600000;
    };

    // Confinement follows the caller, not the socket: a request from a
    // sandboxed pane is restricted on the main socket too, and so is all
    // this connection does after.
    const QString callerPaneId = callerPane(c);
    if (const TerminalView* from = pane(callerPaneId); from && from->sandboxed()) c->setRestricted(true);
    // A queue reviewer's pane takes no typing or mail from an agent's pane,
    // its worker's included (cortlandd's agentDrivesQueueReviewer).
    if ((action == "pane_run" || action == "pane_send_text" || action == "pane_send_key" ||
         action == "pane_message") &&
        isUuid(paneId) && agentDrivesQueueReviewer(callerPaneId, paneId))
        return c->reply(fail(QString::fromLatin1(taskboard::kQueueReviewerRefusal).arg(action)));

    // The sandbox socket: a request acts only on panes its own may drive or
    // see (mayDrive, maySee), and never on what's outside its sandbox.
    const bool restricted = c->restricted();
    TerminalView* const sandboxed = restricted ? sandboxCaller(c) : nullptr;
    auto refuse = [&] { c->reply(fail(kSandboxRefusal)); };
    if (restricted) {
        static const QStringList driving = {"pane_focus",     "pane_close",       "pane_send_text",  "pane_run",
                                            "pane_send_key",  "pane_read",        "pane_rename",     "wait_output",
                                            "agent_status",   "report_telemetry", "reset_telemetry", "task_accept",
                                            "task_close",     "task_send_back"};
        static const QStringList seeing = {"pane_message", "wait_agent_status", "pane_sandbox_info"};
        if (driving.contains(action) && isUuid(paneId) && !mayDrive(c, pane(paneId))) return refuse();
        if (seeing.contains(action) && isUuid(paneId) && !maySee(c, pane(paneId))) return refuse();
        if (action == "pane_current" && r.contains("pane_id") && isUuid(paneId) && !maySee(c, pane(paneId)))
            return refuse();
        if (action == "agent_summary" && r.contains("pane_id") && isUuid(paneId) && !maySee(c, pane(paneId)))
            return refuse();
        if (action == "wait_children" && r.contains("pane_id") && isUuid(paneId) && !mayDrive(c, pane(paneId)))
            return refuse();
        // A diff for the person to approve, or a file to open: scoped to a pane
        // it may drive (never unscoped, which would land in front of every
        // pane), and only for a file in its own workspace.
        if (action == "show_diff") {
            if (!isUuid(paneId) || !pane(paneId) || !mayDrive(c, pane(paneId))) return refuse();
            const QString root = sandboxed ? sandboxed->sandboxRoot() : QString();
            // Besides its workspace, only the pane's own proof folder.
            const bool own = sandboxed && pane(paneId) == sandboxed;
            for (const QString& path : approval::readings(r.value("path").toString()))
                if (!(own && approval::inProofDir(path, sandboxed->proofDir())) && !approval::isWithin(path, root)) return refuse();
        }
        if (action == "focus_attention" || action == "approval_list" || action == "approval_resolve") return refuse();
        if (action == "worktree_remove" || action == "worktree_prune")
            return c->reply(fail("Worktrees can't be removed or pruned from a sandboxed pane"));
    }

    // Its build id: cortland-ctl tells an older Cortland that needs a restart
    // from an unknown command by it.
    if (action == "ping") return c->reply(ok({{"build_id", cortlandd::buildId()}}));

    // Linux addition, for the Omarchy bar widget and Waybar: how many agents
    // are working and how many need the person, with each agent's row.
    if (action == "status_summary") {
        int working = 0, ready = 0, done = 0;
        QJsonArray agents;
        for (TerminalView* v : panes()) {
            const QString state = v->agentState();
            if (state == "idle" || !maySee(c, v)) continue;
            if (state == "working") ++working;
            else if (state == "ready") ++ready;
            else if (state == "done") ++done;
            QJsonObject a{{"pane_id", v->paneId()}, {"tab", m_tabTitles.value(v->tabId())}, {"state", state},
                          {"since_s", qMax<qint64>(0, v->agent()->changedAt().secsTo(QDateTime::currentDateTimeUtc()))}};
            if (const auto u = usageFrom(m_telemetry.value(v->paneId())); u && u->model)
                a["agent"] = telemetry::shortModel(*u->model);
            if (!v->paneName().isEmpty()) a["name"] = v->paneName();
            agents << a;
        }
        const int approvals = m_desk ? m_desk->count() : 0;
        return c->reply(ok({{"working", working}, {"ready", ready}, {"done", done},
                            {"failed", int(m_failedAt.size())}, {"approvals", approvals},
                            {"attention", ready + approvals}, {"agents", agents}}));
    }

    if (action == "open_url") return openUrl(c, r);

    if (action == "focus_attention") {
        const int approvals = m_desk ? m_desk->count() : 0;
        // From outside the window, the focused pane counts when it is the
        // one waiting for input.
        const TerminalView* current = pane(m_currentPaneId);
        const QString next = current && current->agentState() == "ready" ? m_currentPaneId
                                                                         : nextAttentionPane(m_currentPaneId, true);
        emit attentionRequested(next, approvals > 0);
        return c->reply(ok({{"pane_id", next}}));
    }

    if (action == "events") return subscribe(c, r);

    if (action == "new_tab") {
        QString cwd = r.contains("cwd") ? validatedDirectory(r.value("cwd").toString()) : QString();
        if (restricted) {
            if (!sandboxed) return refuse();
            QString error;
            cwd = confinedDirectory(sandboxed, cwd, sandboxed->workingDirectory(), &error);
            if (cwd.isEmpty()) return c->reply(fail(error));
        }
        QSet<QString> tabs;
        for (TerminalView* v : panes()) tabs.insert(v->tabId());
        if (tabs.size() >= 20) return c->reply(fail("Tab limit (20) reached; close a tab first"));
        QVariantMap options = sandboxOptions(c, r);
        if (sandboxed && sandboxed->sandboxScope().contains("root")) options["confine"] = sandboxed->sandboxScope();
        // Linux: `exec`, a command line run through the login shell (as
        // `cortland -e`), and `raise`, bringing the window forward. A second
        // `cortland` launch sends both and exits (main.cpp).
        const QString exec = r.value("exec").toString();
        if (exec.size() > 32768) return invalid();
        if (!exec.isEmpty()) options["command"] = exec;
        if (r.value("raise").toBool() && !restricted) options["raise"] = true;
        emit newTabRequested(cwd, options);
        return c->reply(ok());
    }

    if (action == "agent_ready" || action == "agent_busy" || action == "agent_done" || action == "agent_idle")
        return c->reply(ok());  // legacy tab badge verbs; nothing on the wire depends on them

    if (action == "agent_status") {
        AgentStateDetector::State s;
        if (!isUuid(paneId) || !AgentStateDetector::stateForToken(r.value("status").toString(), s)) return invalid();
        TerminalView* v = pane(paneId);
        if (!v) return c->reply(fail("Terminal pane not found"));
        if (r.value("activity_only").toBool()) return c->reply(ok());  // the terminal has its status; cortlandd keeps activity
        v->reportAgentStatus(r.value("status").toString(), r.value("protocol_version").toInt(0));
        return c->reply(ok());
    }

    if (action == "pane_list") {
        QJsonArray list;
        for (TerminalView* v : panes())
            if (maySee(c, v)) list << paneInfo(v);
        return c->reply(ok({{"panes", list}}));
    }

    if (action == "agent_list") {
        QJsonArray list;
        const QDateTime now = QDateTime::currentDateTimeUtc();
        for (TerminalView* v : panes()) {
            if (v->agentState() == "idle" || !maySee(c, v)) continue;
            list << agentListItem(v, now);
        }
        return c->reply(ok({{"agents", list}}));
    }

    // Linux addition: runs the per-project checks (verify.h) for a pane's
    // repository; with `wait`, answers with the results when they finish.
    if (action == "verify_run") {
        const QString target = r.contains("pane_id") ? paneId : callerPane(c);
        if (target.isEmpty())
            return c->reply(fail("verify needs a pane: run it inside one, or name one with --pane"));
        if (!isUuid(target)) return invalid();
        TerminalView* v = pane(target);
        if (!v) return c->reply(fail("Terminal pane not found"));
        if (restricted && !mayDrive(c, v)) return refuse();
        if (!m_verify) return c->reply(fail("Checks aren't available in this window"));
        QPointer<IpcConnection> conn(c);
        m_verify(target, r.value("wait").toBool(), [conn](const QVariantMap& result) {
            if (!conn) return;
            if (!result.value("ok").toBool()) return conn->reply(fail(result.value("error").toString()));
            conn->reply(ok(verify::resultJson(result)));
        });
        return;
    }

    if (action == "agent_summary") {
        QList<TerminalView*> targets;
        if (r.contains("pane_id")) {
            if (!isUuid(paneId)) return invalid();
            TerminalView* v = pane(paneId);
            if (!v) return c->reply(fail("Pane not found"));
            targets << v;
        } else {
            for (TerminalView* v : panes()) {
                if (v->agentState() == "idle" || !maySee(c, v)) continue;
                targets << v;
            }
        }

        struct PendingSummary {
            QJsonObject item;
            QString logPath;
        };
        QList<PendingSummary> pending;
        pending.reserve(targets.size());
        bool needsLogRead = false;
        const QDateTime now = QDateTime::currentDateTimeUtc();
        for (TerminalView* v : targets) {
            QJsonObject a = agentListItem(v, now);
            const QString logPath = m_paneLog.value(v->paneId());
            if (!logPath.isEmpty()) needsLogRead = true;
            if (const QString title = m_sessionTitles.value(logPath); !title.isEmpty()) a["title"] = title;
            const QString cwd = v->workingDirectory();
            if (!cwd.isEmpty() && cwd != "~") a["cwd"] = cwd;
            const QString repoSource = !v->repoRoot().isEmpty() ? v->repoRoot() : (cwd != "~" ? cwd : QString());
            if (!repoSource.isEmpty()) {
                const QString repo = QFileInfo(QDir::cleanPath(repoSource)).fileName();
                if (!repo.isEmpty()) a["repo"] = repo;
            }
            if (!v->branch().isEmpty()) a["branch"] = v->branch();
            if (v->agentState() == "ready") {
                if (const auto q = agentquestion::parse(v->visibleText())) {
                    QJsonArray choices;
                    for (const auto& ch : q->choices)
                        choices << QJsonObject{{"key", ch.key}, {"label", ch.label}};
                    QJsonObject qObj{{"text", q->text}, {"choices", choices}};
                    if (!q->detail.isEmpty()) qObj["detail"] = q->detail;
                    a["question"] = qObj;
                }
            }
            pending << PendingSummary{std::move(a), logPath};
        }

        if (!needsLogRead) {
            QJsonArray list;
            for (const PendingSummary& p : pending) list << p.item;
            return c->reply(ok({{"agents", list}}));
        }

        QPointer<IpcConnection> conn(c);
        inBackground(this,
                     [pending]() {
                         constexpr qsizetype kMaxLastMessageChars = 8000;
                         QHash<QString, QString> lastByLog;
                         QJsonArray list;
                         for (const PendingSummary& p : pending) {
                             QJsonObject item = p.item;
                             if (!p.logPath.isEmpty()) {
                                 auto it = lastByLog.constFind(p.logPath);
                                 if (it == lastByLog.constEnd()) {
                                     QString last;
                                     const QList<sessionrecall::transcript::Turn> turns =
                                         sessionrecall::transcript::turns(p.logPath);
                                     for (qsizetype i = turns.size() - 1; i >= 0; --i) {
                                         if (turns[i].role != sessionrecall::transcript::Role::Assistant) continue;
                                         const QString text = turns[i].text.trimmed();
                                         if (!text.isEmpty()) {
                                             last = text;
                                             break;
                                         }
                                     }
                                     if (last.size() > kMaxLastMessageChars) {
                                         qsizetype cut = kMaxLastMessageChars;
                                         if (last.at(cut - 1).isHighSurrogate()) --cut;
                                         last.truncate(cut);
                                     }
                                     it = lastByLog.insert(p.logPath, last);
                                 }
                                 if (!it.value().isEmpty()) item["last_message"] = it.value();
                             }
                             list << item;
                         }
                         return list;
                     },
                     [conn](const QJsonArray& list) {
                         if (conn) conn->reply(ok({{"agents", list}}));
                     });
        return;
    }

    if (action == "pane_current") {
        if (r.contains("pane_id") && !isUuid(paneId)) return invalid();
        TerminalView* v = r.contains("pane_id") ? pane(paneId) : restricted ? sandboxed : pane(m_currentPaneId);
        return c->reply(v ? ok({{"pane", paneInfo(v)}}) : fail("Pane not found"));
    }

    if (action == "pane_split") return splitRequest(c, r, paneId, QString());

    if (action.startsWith("task_")) return handleTask(c, action, r, paneId);

    if (action == "pane_message") {
        const QString text = r.value("text").toString();
        if (!isUuid(paneId) || text.trimmed().isEmpty() || text.size() > 100000) return invalid();
        TerminalView* v = pane(paneId);
        if (!v) return c->reply(fail("Pane not found"));
        const QString sender = callerPane(c);
        if (sender == paneId) return c->reply(fail("A pane can't send a message to itself"));
        bool queued = !runsAgent(v);
        taskboard::Worker* fromWorker = nullptr;
        taskboard::Task* fromTask = taskOfWorker(sender, &fromWorker);
        taskboard::Worker* toWorker = nullptr;
        taskboard::Task* toTask = taskOfWorker(paneId, &toWorker);
        // A worker talks to its own lead and the other workers on its task,
        // and nobody else.
        if (fromTask && paneId != fromTask->leadPane && toTask != fromTask)
            return c->reply(fail(QStringLiteral("A worker can message only its lead and the other workers on task %1")
                                     .arg(fromTask->id)));
        taskboard::Task* task = fromTask ? fromTask : toTask;
        QString label = pane(sender) ? senderLabel(sender) : QStringLiteral("outside Cortland");
        if (task && !sender.isEmpty() && sender == task->leadPane) label = task->id + QStringLiteral(" lead");
        const QString taskId = task ? task->id : QString();
        if (sender.isEmpty() || m_parentOf.value(sender) != paneId)
            deliver(paneId, agentmail::wrap(label, text, {{"task", taskId}}));
        else if (tellLead(sender, paneId, label, text, taskId, {{"type", "message"}}))
            queued = false;  // a worker writing to its lead, whose wait took it
        if (task) {
            const QString to = toWorker && toTask == task ? taskboard::label(*toWorker)
                               : paneId == task->leadPane ? QStringLiteral("lead")
                                                          : senderLabel(paneId);
            const QString who = fromWorker ? taskboard::label(*fromWorker) : sender == task->leadPane ? QStringLiteral("lead") : label;
            // The lead's answer to a question, or feedback on a report, sets
            // the worker going again. So does the person's (Send it back on
            // the proof card: no pane of theirs).
            const bool fromLeadOrYou = sender == task->leadPane || (sender.isEmpty() && !c->restricted());
            bool setAside = false;
            if (toWorker && toTask == task && fromLeadOrYou) {
                if (toWorker->status == "waiting on lead" || toWorker->status == "reported") toWorker->status = "working";
                setAside = taskboard::feedbackSetsProofAside(*toWorker);
            }
            logToTask(*task, who, to, "message", text);
            if (setAside)
                logToTask(*task, QStringLiteral("Cortland"), taskboard::label(*toWorker), "note",
                          taskboard::proofSetAsideText());
        }
        QJsonObject result{{"from", label}};
        if (queued) {
            result["queued"] = true;
            result["note"] = "No agent is running in that pane: the message is queued until one is";
        }
        return c->reply(ok(result));
    }

    if (action == "wait_children") {
        int t = 0;
        if (!timeout(t)) return invalid();
        const QString lead = r.contains("pane_id") ? paneId : callerPane(c);
        if (!isUuid(lead) || !pane(lead))
            return c->reply(fail("wait_children needs a pane: run it inside one, or name one"));
        return waitChildren(c, lead, t);
    }

    if (action == "pane_rename") {
        if (!isUuid(paneId) || !r.value("name").isString()) return invalid();
        TerminalView* v = pane(paneId);
        if (!v) return c->reply(fail("Pane not found"));
        if (const QString error = renamePane(paneId, r.value("name").toString()); !error.isEmpty())
            return c->reply(fail(error));
        return c->reply(ok({{"pane", paneInfo(v)}}));
    }

    if (action == "pane_focus") {
        if (!isUuid(paneId)) return invalid();
        TerminalView* v = pane(paneId);
        if (!v) return c->reply(fail("Pane not found"));
        emit focusRequested(paneId);
        return c->reply(ok({{"pane", paneInfo(v)}}));
    }

    if (action == "pane_close") {
        if (!isUuid(paneId)) return invalid();
        TerminalView* v = pane(paneId);
        // close_tab (cortlandd, ending a queue item's run): a tab's last pane
        // goes with its tab. Never from the sandbox socket.
        const bool closeTab = !restricted && r.value("close_tab").toBool();
        if (!v || (tabPaneCount(v->tabId()) <= 1 && !closeTab))
            return c->reply(fail("Pane not found or cannot close the last pane"));
        emit closeRequested(paneId, closeTab);
        return c->reply(ok());
    }

    if (action == "pane_send_text" || action == "pane_run") {
        if (!isUuid(paneId) || !r.value("text").isString() || r.value("text").toString().size() > 1000000)
            return invalid();
        TerminalView* v = terminal();
        if (!v) return c->reply(fail("Terminal pane not found"));
        // An agent can't be sent an envelope of the sender's own making; any
        // other program gets the text as it is.
        QString text = r.value("text").toString();
        if (holdsAgent(v)) text = agentmail::defuseTags(text);
        if (action == "pane_send_text") {
            v->sendText(text);
            return c->reply(ok());
        }
        // Typed as a paste (bracketed when the program asked for it), as
        // sendToAgent does: Codex takes fast unbracketed keystrokes for a
        // paste it can't see the end of, and the Enter after them becomes a
        // newline in its composer instead of sending. Enter goes separately
        // after a pause, outside the paste.
        v->paste(text);
        QPointer<IpcConnection> conn(c);
        QPointer<TerminalView> view(v);
        QTimer::singleShot(150, this, [conn, view] {
            if (view) view->sendText("\r");
            if (conn) conn->reply(ok());
        });
        return;
    }

    if (action == "pane_send_key") {
        const QString key = r.value("key").toString();
        if (!isUuid(paneId) || key.isEmpty()) return invalid();
        TerminalView* v = terminal();
        if (!v) return c->reply(fail("Terminal pane not found"));
        if (!v->sendKeyName(key)) return c->reply(fail("Unsupported key: " + key));
        return c->reply(ok());
    }

    if (action == "pane_read") {
        const QString source = r.contains("source") ? r.value("source").toString() : "visible";
        const QString format = r.contains("format") ? r.value("format").toString() : "text";
        const int lines = r.contains("lines") ? r.value("lines").toInt() : 0;
        const QString since = r.value("since").toString();
        if (!isUuid(paneId) || (source != "visible" && source != "recent") || (format != "text" && format != "json") ||
            (r.contains("lines") && (lines < 1 || lines > 10000)) || since.size() > 128)
            return invalid();
        TerminalView* v = terminal();
        if (!v || (r.value("exited").toBool() && !v->processExited())) return c->reply(fail("Terminal pane not found"));
        if (format == "json") {
            QJsonArray list;
            for (const CommandRecord& rec : v->commandRecords(lines)) {
                QJsonObject o{{"command", rec.command}, {"exit_code", rec.exitCode}, {"output", rec.output}};
                if (rec.duration >= 0) o["duration"] = rec.duration;
                list << o;
            }
            return c->reply(ok({{"commands", list}}));
        }
        if (source == "recent") {
            const TerminalView::RecentRead read = v->readRecent(lines, since);
            QJsonObject result{{"text", read.text}, {"cursor", read.cursor}};
            if (read.truncated) result["truncated"] = true;
            return c->reply(ok(result));
        }
        return c->reply(ok({{"text", v->readVisible(lines)}}));
    }

    if (action == "wait_agent_status") {
        const QString status = r.value("status").toString();
        int t = 0;
        if (!isUuid(paneId) || !QStringList{"idle", "working", "ready", "done"}.contains(status) || !timeout(t))
            return invalid();
        TerminalView* v = pane(paneId);
        if (!v) return c->reply(fail("Pane not found"));
        return waitAgentStatus(c, v, status, t);
    }

    if (action == "wait_output") {
        const QString match = r.value("match").toString();
        int t = 0;
        if (!isUuid(paneId) || match.isEmpty() || match.size() > 16384 || !timeout(t)) return invalid();
        TerminalView* v = terminal();
        if (!v) return c->reply(fail("Terminal pane not found"));
        return waitOutput(c, v, match, t);
    }

    if (action == "report_telemetry" || action == "reset_telemetry") {
        if (!isUuid(paneId)) return invalid();
        QVariantMap usage;
        if (action == "report_telemetry") {
            const auto parsed = telemetry::TranscriptUsage::fromJsonString(r.value("telemetry").toString().toUtf8());
            if (!parsed) return invalid();
            usage = parsed->toJson().toVariantMap();
        }
        // Sent late (Grok's are), it says nothing once the pane has a newer one.
        const qint64 askedAt = telemetry::askedAtMs(r);
        if (askedAt < m_telemetryAt.value(paneId)) return c->reply(ok());
        m_telemetryAt.insert(paneId, askedAt);
        if (usage.isEmpty()) m_telemetry.remove(paneId);
        else m_telemetry.insert(paneId, usage);
        for (const QString& id : m_telemetryAt.keys())
            if (id != paneId && !pane(id) && !m_headless.contains(id)) m_telemetryAt.remove(id);
        // Usage for panes that are gone is dropped; the reporter, and
        // headless workers (no pane, still in the inbox), are kept.
        for (const QString& id : m_telemetry.keys())
            if (id != paneId && !pane(id) && !m_headless.contains(id)) m_telemetry.remove(id);
        for (const QString& id : m_paneLog.keys())
            if (id != paneId && !pane(id) && !m_headless.contains(id)) m_paneLog.remove(id);
        // The session the pane is now in. A SessionStart means a new one even
        // when its log can't be named, so the old title goes either way.
        const QString logPath = r.value("log_path").toString();
        const auto agent = sessionrecall::agentFromName(r.value("agent").toString());
        const bool knownLog = !logPath.isEmpty() && logPath.size() <= 4096 && agent &&
                              sessionrecall::isAgentLog(logPath, sessionrecall::Roots::forHome(QDir::homePath()));
        if (knownLog) {
            m_paneLog.insert(paneId, logPath);
            // After a turn, or a resumed log: title it, once. A brand-new log
            // has nothing to title yet; the queue lets it be asked again.
            if (m_titles) m_titles->request(logPath, *agent);
        } else if (action == "reset_telemetry") {
            m_paneLog.remove(paneId);
        }
        TerminalView* v = pane(paneId);
        QJsonObject e{{"type", "telemetry"}, {"pane_id", paneId}, {"at", isoNow()},
                      {"input_tokens", qint64(usage.value("inputTokens").toLongLong() +
                                              usage.value("cacheCreation5mTokens").toLongLong() +
                                              usage.value("cacheCreation1hTokens").toLongLong() +
                                              usage.value("cacheReadTokens").toLongLong())},
                      {"output_tokens", qint64(usage.value("outputTokens").toLongLong())},
                      {"turns", qint64(usage.value("userPrompts").toLongLong())}};
        if (v && !v->tabId().isEmpty()) e["tab_id"] = v->tabId();
        if (usage.contains("model")) e["model"] = usage.value("model").toString();
        if (const auto u = usageFrom(usage))
            if (const auto cost = telemetry::estimatedCostUSD(*u, m_rates)) e["cost_usd"] = *cost;
        emit telemetryChanged(paneId);
        broadcast(e);
        return c->reply(ok());
    }

    if (action == "show_diff") {
        const QString raw = r.value("path").toString();
        if (!raw.startsWith('/') || !r.value("old").isString() || !r.value("new").isString()) return invalid();
        // validatedDiffPath: absolute, symlinks resolved, may not exist yet,
        // but not a directory.
        const QString path = approval::canonical(raw);
        if (QFileInfo(path).isDir()) return invalid();
        const QString oldText = r.value("old").toString(), newText = r.value("new").toString();
        if (oldText.isEmpty() && newText.isEmpty()) {
            emit openFileRequested(path);
            return c->reply(ok());
        }
        // An unparseable pane id makes the request unscoped, not invalid.
        const QString scope = isUuid(paneId) ? paneId : QString();
        if (!m_desk) return c->reply(fail("The approval desk is not available"));
        QPointer<IpcConnection> conn(c);
        const int id = m_desk->request(scope, path, oldText, newText, [conn](bool accepted) {
            if (conn) conn->reply({{"ok", true}, {"accepted", accepted}});
        }, approval::isAmbiguous(raw), callerPaneId, r.value("must_review").toBool() ? std::function<void()>([conn] {
            if (conn) conn->reply(fail("Cortland closed before anyone answered"));
        }) : nullptr);
        if (id > 0 && conn) {
            // Parked: answer when a person decides, or drop the entry if the
            // hook process dies first.
            connect(c, &IpcConnection::hungUp, this, [this, id] { m_desk->withdraw(id); });
            c->watchForHangup();
        }
        return;
    }

    if (action == "approval_list") {
        if (!m_desk) return c->reply(fail("The approval desk is not available"));
        QJsonArray list;
        for (const QVariant& item : m_desk->pending()) {
            const QVariantMap m = item.toMap();
            const QString entryPane = m.value("paneId").toString();
            if (!paneId.isEmpty() && entryPane != paneId) continue;
            QJsonArray lines;
            for (const QVariant& lv : m.value("lines").toList()) {
                const QVariantMap l = lv.toMap();
                lines << QJsonObject{{"kind", l.value("kind").toString()},
                                     {"text", l.value("text").toString()},
                                     {"old_line", l.value("oldLine").toInt()},
                                     {"new_line", l.value("newLine").toInt()}};
            }
            const QDateTime requestedAt = QDateTime::fromMSecsSinceEpoch(m.value("requestedAt").toLongLong()).toUTC();
            QJsonObject card{{"id", m.value("id").toInt()},
                             {"path", m.value("path").toString()},
                             {"name", m.value("name").toString()},
                             {"directory", m.value("directory").toString()},
                             {"is_new", m.value("isNew").toBool()},
                             {"added", m.value("added").toInt()},
                             {"removed", m.value("removed").toInt()},
                             {"lines", lines},
                             {"always_ask", m.value("alwaysAsk").toBool()},
                             {"reason", m.value("reason").toString()},
                             {"requested_at", isoNow(requestedAt)}};
            if (!entryPane.isEmpty()) card["pane_id"] = entryPane;
            if (const QString project = m.value("project").toString(); !project.isEmpty()) card["project"] = project;
            list << card;
        }
        return c->reply(ok({{"approvals", list}}));
    }

    if (action == "approval_resolve") {
        if (!r.contains("id") || !r.value("id").isDouble() || !r.contains("accepted") || !r.value("accepted").isBool())
            return invalid();
        const double rawId = r.value("id").toDouble();
        if (rawId < double(std::numeric_limits<int>::min()) || rawId > double(std::numeric_limits<int>::max()))
            return invalid();
        const int id = int(rawId);
        const bool accepted = r.value("accepted").toBool();
        const QString remember = r.value("remember").toString();
        if (!approval::parseRemember(remember))
            return c->reply(fail(QStringLiteral("Invalid remember value \"%1\": expected none, file, folder, or session")
                                     .arg(remember)));
        if (!m_desk) return c->reply(fail("The approval desk is not available"));
        // Only the person decides: not from an agent's pane, nor from the pane
        // that asked (cortlandd does the same).
        if (const QString caller = callerPane(c); !caller.isEmpty()) {
            QString approvalPane;
            for (const QVariant& item : m_desk->pending())
                if (item.toMap().value("id").toInt() == id) approvalPane = item.toMap().value("paneId").toString();
            const TerminalView* from = pane(caller);
            if (caller == approvalPane || (from && from->agentState() != "idle"))
                return c->reply(fail("Approvals are for the person to decide: they can't be resolved from an agent's pane"));
        }
        if (!m_desk->resolve(id, accepted, remember))
            return c->reply(fail(QStringLiteral("No pending approval %1").arg(id)));
        return c->reply(ok());
    }

    if (action == "pane_proof_dir") {
        // The caller's own, by its process: a pane_id in the request counts for nothing.
        const TerminalView* v = pane(callerPaneId);
        if (!v || v->proofDir().isEmpty()) return c->reply(fail("This process's pane has no proof folder"));
        return c->reply(ok({{"path", v->proofDir()}}));
    }

    if (action == "pane_sandbox_info") {
        TerminalView* v = r.contains("pane_id") ? terminal() : restricted ? sandboxed : pane(m_currentPaneId);
        if (r.contains("pane_id") && !isUuid(paneId)) return invalid();
        if (!v) return c->reply(fail("Terminal pane not found"));
        QJsonObject info{{"pane_id", v->paneId()}, {"sandboxed", v->sandboxed()}};
        if (v->sandboxed()) {
            info["network"] = v->sandboxAllowNetwork();
            info["network_mode"] = v->sandboxNetworkMode();
            if (const QVariantList refused = v->refusedHosts(); !refused.isEmpty()) {
                info["refused_hosts"] = QJsonArray::fromVariantList(refused);
                if (v->refusedDropped()) info["refused_dropped"] = v->refusedDropped();
            }
            if (v->sandboxHosts()) info["allow_hosts"] = QJsonArray::fromStringList(*v->sandboxHosts());
            if (!v->sandboxRoot().isEmpty()) info["root"] = v->sandboxRoot();
            info["mounts"] = QJsonArray::fromVariantList(Sandbox::describeMounts(v->sandboxArgs()));
        }
        return c->reply(ok(info));
    }

    if (action == "worktree_list" || action == "worktree_remove" || action == "worktree_prune") {
        QString dir;
        if (r.contains("cwd")) {
            dir = validatedDirectory(r.value("cwd").toString());
            if (dir.isEmpty()) return invalid();
        } else if (TerminalView* v = restricted ? sandboxed : pane(m_currentPaneId)) {
            dir = v->workingDirectory();
            // The focused pane's: a sandboxed one's workspace, not the folder
            // its agent is in (see splitRequest).
            if (!restricted && v->sandboxed()) {
                if (!gitConfigProtected(v))
                    return c->reply(fail("The focused pane is sandboxed and wasn't started in a git repository: name "
                                         "one with --cwd"));
                dir = v->sandboxRoot();
            }
        }
        if (restricted) {
            // Only its own repository's worktrees, and only where the sandbox
            // couldn't have written the git config Cortland's git reads
            // (core.fsmonitor and friends run commands).
            QString error;
            dir = sandboxed && !sandboxed->sandboxRoot().isEmpty() ? confinedDirectory(sandboxed, dir, {}, &error) : QString();
            if (dir.isEmpty()) return c->reply(fail(error.isEmpty() ? QString(kSandboxRefusal) : error));
            if (!gitConfigProtected(sandboxed))
                return c->reply(fail("Worktrees can be listed from a sandboxed pane only in the repository it was "
                                     "started in"));
            // At the workspace root, not the directory asked for: a .git
            // planted deeper inside would be a repository with a writable
            // config of its own.
            dir = sandboxed->sandboxRoot();
        }
        if (dir.isEmpty()) dir = QDir::currentPath();
        QPointer<IpcConnection> conn(c);
        if (action == "worktree_list") {
            inBackground(this, [dir] { return worktree::list(dir); }, [conn](const worktree::Result<QList<worktree::Info>>& res) {
                if (!conn) return;
                if (!res.value) return conn->reply(fail(res.error));
                QJsonArray list;
                for (const worktree::Info& i : *res.value) {
                    QJsonObject o{{"path", i.path}, {"detached", i.detached}, {"locked", i.locked}, {"bare", i.bare}};
                    if (!i.branch.isEmpty()) o["branch"] = i.branch;
                    if (!i.head.isEmpty()) o["head"] = i.head;
                    list << o;
                }
                conn->reply(ok({{"worktrees", list}}));
            });
            return;
        }
        if (action == "worktree_remove") {
            const QString branch = r.value("worktree").toString();
            if (!worktree::isValidBranchName(branch)) return invalid();
            const bool force = r.value("force").toBool(false);
            inBackground(this, [branch, dir, force] { return worktree::remove(branch, dir, force); },
                         [conn](const worktree::Result<QString>& res) {
                             if (conn) conn->reply(res.value ? ok() : fail(res.error));
                         });
            return;
        }
        inBackground(this, [dir] { return worktree::prune(dir); }, [conn](const worktree::Result<QString>& res) {
            if (conn) conn->reply(res.value ? ok({{"text", *res.value}}) : fail(res.error));
        });
        return;
    }

    c->reply(fail("Unknown command: " + action));
}

void Automation::setRateOverrides(const QVariantMap& overrides) {
    telemetry::RateCard extra;
    for (auto it = overrides.cbegin(); it != overrides.cend(); ++it) {
        const QVariantMap r = it.value().toMap();
        if (!r.contains("input") || !r.contains("output")) continue;
        telemetry::Rate rate{r.value("input").toDouble(), r.value("output").toDouble(), std::nullopt};
        if (r.contains("cache_read")) rate.cacheReadPerMTok = r.value("cache_read").toDouble();
        extra.insert(it.key(), rate);
    }
    m_rates = telemetry::withOverrides(telemetry::defaultRates(), extra);
    emit agentRowsChanged();
}

void Automation::setApprovalDesk(ApprovalDesk* desk) {
    m_desk = desk;
    connect(desk, &ApprovalDesk::decision, this, &Automation::emitDiffEvent);
    // The inbox sorts an agent with an edit waiting above working ones.
    connect(desk, &ApprovalDesk::pendingChanged, this, &Automation::agentRowsChanged);
    connect(desk, &ApprovalDesk::parkedChanged, this, [this](const QString& paneId, bool parked) {
        if (TerminalView* v = pane(paneId)) v->agent()->approvalParked(parked);
    });
    desk->setWorktreeResolver([this](const QString& paneId) -> QString {
        // A linked worktree's root holds a .git *file* pointing at the main
        // repository; walk up from the pane's directory to find one.
        TerminalView* v = pane(paneId);
        if (!v) return {};
        QDir dir(v->workingDirectory());
        while (true) {
            const QFileInfo git(dir.filePath(".git"));
            if (git.exists()) return git.isFile() ? dir.absolutePath() : QString();
            if (!dir.cdUp()) return {};
        }
    });
    desk->setSandboxResolver([this](const QString& paneId) -> QString {
        TerminalView* v = pane(paneId);
        return v ? v->sandboxRoot() : QString();
    });
    desk->setProofDirResolver([this](const QString& paneId) -> QString {
        TerminalView* v = pane(paneId);
        return v ? v->proofDir() : QString();
    });
    // (A queue item's panes, with their evidence folder, are cortlandd's.)
    desk->setProjectResolver([this](const QString& paneId) -> approval::Project {
        TerminalView* v = pane(paneId);
        if (!v) return {};
        if (v->sandboxed()) return {true, {}};
        return {false, {approval::projectRoot(v->workingDirectory())}};
    });
}

bool Automation::sandboxAvailable() const { return Sandbox::available(); }

void Automation::applyDaemonSnapshot(const QJsonObject& snapshot) {
    const QJsonObject sessions = snapshot.value(QStringLiteral("sessions")).toObject();
    for (auto it = sessions.constBegin(); it != sessions.constEnd(); ++it) {
        const QJsonObject st = it.value().toObject();
        const QString paneId = st.value(QStringLiteral("paneId")).toString();
        if (paneId.isEmpty()) continue;
        if (st.value(QStringLiteral("telemetry")).isObject()) {
            m_telemetry.insert(paneId, st.value(QStringLiteral("telemetry")).toObject().toVariantMap());
        }
        if (const QString lp = st.value(QStringLiteral("logPath")).toString(); !lp.isEmpty()) {
            m_paneLog.insert(paneId, lp);
        }
        if (TerminalView* v = pane(paneId)) v->applyDaemonAgentState(st);
    }
    QSet<QString> mailHeld;
    for (const QJsonValue& s : sessions)
        if (s.toObject().value(QStringLiteral("mailHeld")).toBool())
            mailHeld.insert(s.toObject().value(QStringLiteral("paneId")).toString());
    for (const QString& paneId : m_mailHeld.keys())
        if (!mailHeld.contains(paneId)) setMailHeld(paneId, false);
    for (const QString& paneId : std::as_const(mailHeld)) setMailHeld(paneId, true);
    m_headless.clear();
    m_headlessOrder.clear();
    m_sessionPanes.clear();
    m_tabChecks.clear();
    for (auto it = sessions.constBegin(); it != sessions.constEnd(); ++it) {
        const QJsonObject st = it.value().toObject();
        const QString paneId = st.value(QStringLiteral("paneId")).toString();
        if (!st.value(QStringLiteral("headless")).toBool() || paneId.isEmpty() || paneHere(paneId)) {
            if (!paneId.isEmpty()) m_sessionPanes.insert(it.key(), paneId);
            // A queue worker in a tab (whose pane may not be back yet).
            if (const QJsonObject c = st.value(QStringLiteral("checks")).toObject(); !paneId.isEmpty() && !c.isEmpty())
                m_tabChecks.insert(paneId, c.toVariantMap());
            continue;
        }
        Headless h;
        h.sessionId = it.key();
        h.paneId = paneId;
        h.meta = st.value(QStringLiteral("meta")).toObject();
        const qint64 started = qint64(h.meta.value(QStringLiteral("startedAtMs")).toInteger(0));
        if (started > 0) h.startedAt = QDateTime::fromMSecsSinceEpoch(started).toUTC();
        h.exited = st.value(QStringLiteral("exited")).toBool();
        h.exitCode = st.value(QStringLiteral("exitCode")).toInt();
        h.checks = st.value(QStringLiteral("checks")).toObject().toVariantMap();
        applyHeadlessAgentState(h, st);
        m_headless.insert(paneId, h);
        m_headlessOrder << paneId;
    }
    // What panes that aren't task workers sent (cortlandd's `proofs`).
    if (snapshot.value(QStringLiteral("proofs")).isObject()) {
        m_paneProofs.clear();
        const QJsonObject proofs = snapshot.value(QStringLiteral("proofs")).toObject();
        for (auto it = proofs.constBegin(); it != proofs.constEnd(); ++it)
            if (it.value().isObject() && !it.value().toObject().isEmpty()) m_paneProofs.insert(it.key(), it.value().toObject());
    }
    m_queueLed = objects(snapshot.value(QStringLiteral("queueLeads")).toArray());
    m_agentWork.clear();
    const QJsonObject work = snapshot.value(QStringLiteral("agentWork")).toObject();
    for (auto it = work.constBegin(); it != work.constEnd(); ++it) m_agentWork.insert(it.key(), it.value().toObject());
    // Finished proof of closed panes, as cortlandd keeps it.
    if (snapshot.value(QStringLiteral("keptProofs")).isArray())
        m_keptProofs = keptproof::fromJson(snapshot.value(QStringLiteral("keptProofs")).toArray());
    if (snapshot.contains(QStringLiteral("tasks"))) {
        m_tasks.clear();
        for (const QJsonValue& v : snapshot.value(QStringLiteral("tasks")).toArray()) {
            const taskboard::Task t = taskboard::fromJson(v.toObject());
            if (!t.id.isEmpty()) m_tasks.insert(t.id, t);
        }
    }
    if (snapshot.contains(QStringLiteral("parentOf"))) {
        m_parentOf.clear();
        const QJsonObject po = snapshot.value(QStringLiteral("parentOf")).toObject();
        for (auto it = po.constBegin(); it != po.constEnd(); ++it) {
            if (!it.value().toString().isEmpty()) m_parentOf.insert(it.key(), it.value().toString());
        }
    }
    emit agentStatesChanged();
    emit agentRowsChanged();
}

QJsonObject Automation::exportTasksState() const {
    QJsonArray tasks;
    for (auto it = m_tasks.cbegin(); it != m_tasks.cend(); ++it) tasks.append(taskboard::toJson(it.value()));
    QJsonObject parentOf;
    for (auto it = m_parentOf.cbegin(); it != m_parentOf.cend(); ++it) parentOf[it.key()] = it.value();
    return {{QStringLiteral("tasks"), tasks}, {QStringLiteral("parentOf"), parentOf}};
}

void Automation::passOnReleasedChecks(const QString& paneId) {
    const TerminalView* v = pane(paneId);
    if (!m_releasedChecks.contains(paneId) || !v || !v->running() || isHeadless(paneId)) return;
    emit checksReleased(paneId, m_releasedChecks.take(paneId));
}

void Automation::applyDaemonStateEvent(const QJsonObject& event) {
    const QString kind = event.value(QStringLiteral("kind")).toString();
    if (kind == QLatin1String("session_opened")) {
        const QJsonObject meta = event.value(QStringLiteral("meta")).toObject();
        const QString paneId = event.value(QStringLiteral("paneId")).toString();
        if (paneId.isEmpty()) return;
        if (!meta.value(QStringLiteral("headless")).toBool()) {
            m_sessionPanes.insert(event.value(QStringLiteral("sessionId")).toString(), paneId);
            emit agentRowsChanged();
            return;
        }
        if (paneHere(paneId)) return;
        Headless h;
        h.sessionId = event.value(QStringLiteral("sessionId")).toString();
        h.paneId = paneId;
        h.meta = meta;
        const qint64 started = qint64(meta.value(QStringLiteral("startedAtMs")).toInteger(0));
        h.startedAt = started > 0 ? QDateTime::fromMSecsSinceEpoch(started).toUTC() : QDateTime::currentDateTimeUtc();
        h.changedAt = h.startedAt;
        if (!m_headless.contains(paneId)) m_headlessOrder << paneId;
        m_headless.insert(paneId, h);
        emit agentRowsChanged();
        return;
    }
    if (kind == QLatin1String("session_exited") || kind == QLatin1String("session_closed")) {
        if (kind == QLatin1String("session_closed")) m_tabChecks.remove(event.value(QStringLiteral("paneId")).toString());
        const QString sid = event.value(QStringLiteral("sessionId")).toString();
        if (kind == QLatin1String("session_closed") && m_sessionPanes.remove(sid) > 0) emit agentRowsChanged();
        for (auto it = m_headless.begin(); it != m_headless.end(); ++it) {
            if (it->sessionId != sid) continue;
            if (kind == QLatin1String("session_closed")) {
                keepLocally(it.key());
                m_paneProofs.remove(it.key());
                m_paneLog.remove(it.key());
                m_headlessOrder.removeAll(it.key());
                m_headless.erase(it);
            } else {
                it->exited = true;
                it->exitCode = event.value(QStringLiteral("exitCode")).toInt();
                it->changedAt = QDateTime::currentDateTimeUtc();
            }
            emit agentRowsChanged();
            break;
        }
        if (kind == QLatin1String("session_exited")) return;
    }
    if (kind == QLatin1String("agent_state")) {
        const QString paneId = event.value(QStringLiteral("paneId")).toString();
        const QJsonObject st = event.value(QStringLiteral("agentState")).toObject();
        if (auto it = m_headless.find(paneId); it != m_headless.end()) applyHeadlessAgentState(*it, st);
        if (TerminalView* v = pane(paneId)) v->applyDaemonAgentState(st);
        emit agentStatesChanged();
        emit agentRowsChanged();
        return;
    }
    if (kind == QLatin1String("mail_held")) {
        setMailHeld(event.value(QStringLiteral("paneId")).toString(), event.value(QStringLiteral("held")).toBool());
        return;
    }
    if (kind == QLatin1String("refused_hosts")) {
        if (TerminalView* v = pane(event.value(QStringLiteral("paneId")).toString())) v->setRefusedHosts(event);
        return;
    }
    if (kind == QLatin1String("headless_checks")) {
        const QString paneId = event.value(QStringLiteral("paneId")).toString();
        if (auto it = m_headless.find(paneId); it != m_headless.end()) {
            it->checks = event.value(QStringLiteral("checks")).toObject().toVariantMap();
            emit agentRowsChanged();
        } else if (!paneId.isEmpty()) {
            const QVariantMap checks = event.value(QStringLiteral("checks")).toObject().toVariantMap();
            if (checks.isEmpty()) m_tabChecks.remove(paneId);
            else m_tabChecks.insert(paneId, checks);
            emit agentRowsChanged();
            askAboutChecks(paneId);
        }
        return;
    }
    if (kind == QLatin1String("checks_released")) {
        const QString paneId = event.value(QStringLiteral("paneId")).toString();
        m_releasedChecks.insert(paneId, event.value(QStringLiteral("checks")).toObject().toVariantMap());
        passOnReleasedChecks(paneId);
        return;
    }
    if (kind == QLatin1String("turn_released")) {
        emit turnReleased(event.value(QStringLiteral("paneId")).toString(),
                          event.value(QStringLiteral("baseline")).toObject());
        return;
    }
    if (kind == QLatin1String("telemetry")) {
        const QString paneId = event.value(QStringLiteral("paneId")).toString();
        const QJsonObject tel = event.value(QStringLiteral("telemetry")).toObject();
        if (tel.isEmpty()) m_telemetry.remove(paneId);
        else m_telemetry.insert(paneId, tel.toVariantMap());
        const QString logPath = event.value(QStringLiteral("logPath")).toString();
        if (!logPath.isEmpty()) {
            m_paneLog.insert(paneId, logPath);
            if (const auto ag = sessionrecall::agentFromName(event.value(QStringLiteral("agent")).toString());
                ag && m_titles) {
                m_titles->request(logPath, *ag);
            }
        } else if (tel.isEmpty()) {
            // reset_telemetry: a new session whose log can't be named.
            m_paneLog.remove(paneId);
        }
        emit telemetryChanged(paneId);
        emit agentRowsChanged();
        return;
    }
    if (kind == QLatin1String("queue_leads")) {
        m_queueLed = objects(event.value(QStringLiteral("leads")).toArray());
        emit agentRowsChanged();
        return;
    }
    if (kind == QLatin1String("agent_work")) {
        const QJsonObject changed = event.value(QStringLiteral("panes")).toObject();
        for (auto it = changed.constBegin(); it != changed.constEnd(); ++it) {
            if (const QJsonObject work = it.value().toObject(); work.isEmpty()) m_agentWork.remove(it.key());
            else m_agentWork.insert(it.key(), work);
        }
        emit agentRowsChanged();
        return;
    }
    if (kind == QLatin1String("kept_proofs")) {
        m_keptProofs = keptproof::fromJson(event.value(QStringLiteral("kept")).toArray());
        emit agentRowsChanged();
        return;
    }
        if (kind == QLatin1String("proof")) {
        const QString paneId = event.value(QStringLiteral("paneId")).toString();
        const QJsonObject p = event.value(QStringLiteral("proof")).toObject();
        if (paneId.isEmpty()) return;
        if (p.isEmpty()) m_paneProofs.remove(paneId);
        else m_paneProofs.insert(paneId, p);
        emit agentRowsChanged();
        return;
    }
    if (kind == QLatin1String("pane_renamed")) {
        const QString paneId = event.value(QStringLiteral("paneId")).toString();
        if (auto it = m_headless.find(paneId); it != m_headless.end())
            it->meta[QStringLiteral("name")] = event.value(QStringLiteral("name")).toString();
        if (TerminalView* v = pane(paneId)) {
            v->setPaneName(event.value(QStringLiteral("name")).toString());
        }
        emit agentRowsChanged();
        return;
    }
    if (kind == QLatin1String("tasks")) {
        // `tasks` is the whole list; `task` one that changed and `removed`
        // the ids cortlandd dropped from memory.
        if (event.value(QStringLiteral("tasks")).isArray()) {
            m_tasks.clear();
            for (const QJsonValue& v : event.value(QStringLiteral("tasks")).toArray()) {
                const taskboard::Task t = taskboard::fromJson(v.toObject());
                if (!t.id.isEmpty()) m_tasks.insert(t.id, t);
            }
        }
        if (event.value(QStringLiteral("task")).isObject()) {
            const taskboard::Task t = taskboard::fromJson(event.value(QStringLiteral("task")).toObject());
            if (!t.id.isEmpty()) m_tasks.insert(t.id, t);
        }
        for (const QJsonValue& v : event.value(QStringLiteral("removed")).toArray()) m_tasks.remove(v.toString());
        if (event.value(QStringLiteral("parentOf")).isObject()) {
            m_parentOf.clear();
            const QJsonObject po = event.value(QStringLiteral("parentOf")).toObject();
            for (auto it = po.constBegin(); it != po.constEnd(); ++it) {
                if (!it.value().toString().isEmpty()) m_parentOf.insert(it.key(), it.value().toString());
            }
        }
        emit agentRowsChanged();
        return;
    }
    if (kind == QLatin1String("close_pane")) {
        const QString paneId = event.value(QStringLiteral("paneId")).toString();
        // task done's: a worker alone in its tab goes with its tab.
        if (pane(paneId)) emit closeRequested(paneId, true);
        return;
    }
}
