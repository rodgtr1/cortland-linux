#include "notifier.h"

#include "approvals.h"
#include "automation.h"
#include "config.h"
#include "queuemodel.h"
#include "terminalview.h"

#include <QDBusConnection>
#include <QDBusInterface>
#include <QDBusReply>
#include <QFileInfo>
#include <QGuiApplication>
#include <QTimer>

namespace {
const char* kService = "org.freedesktop.Notifications";
const char* kPath = "/org/freedesktop/Notifications";
} // namespace

Notifier::Notifier(Automation* automation, Config* config, QObject* parent)
    : QObject(parent), m_automation(automation), m_config(config) {
    connect(qGuiApp, &QGuiApplication::applicationStateChanged, this, [this](Qt::ApplicationState s) {
        if (s == Qt::ApplicationActive) {
            m_inactiveSince = {};
            // The person is back, so everything showing is answered.
            withdrawAll();
        } else if (!m_inactiveSince.isValid()) {
            m_inactiveSince = QDateTime::currentDateTimeUtc();
        }
    });
    // Watch panes as they register. Automation announces rows changing when
    // a pane appears, so pick up any pane not seen yet.
    connect(automation, &Automation::agentRowsChanged, this, [this] {
        for (TerminalView* v : m_automation->panes())
            if (!v->property("cortlandNotifierWatched").toBool()) watch(v);
    });

    // A tick later, so the command that failed has been recorded first.
    connect(automation, &Automation::failureMarkChanged, this,
            [this](const QString& paneId, bool marked) { onFailureMark(paneId, marked); }, Qt::QueuedConnection);

    // A queue item that needs you: a worker's question, a prompt, a limit, a
    // sandbox denial, a stale base, a stop, or the reviewer's verdict handed
    // to you; or a stack ready for its PR. Like an agent at a prompt.
    connect(QueueEvents::instance(), &QueueEvents::needsYou, this, [this](const QVariantMap& n) {
        const QString pane = n.value("pane").toString();
        if (!inForeground()) emit wantAttention();
        if (!allowed("needs_input", false)) return;
        const QString kind = n.value("kind").toString();
        const QueueItem item{n.value("root").toString(), n.value("id").toString()};
        // A stack whose phases are all accepted: one notification, for its PR.
        if (kind == "stack_ready") {
            send(QStringLiteral("queue:") + n.value("stack").toString(), Kind::NeedsInput,
                 tr("Queue: stack %1 is ready for a PR").arg(n.value("title").toString()),
                 n.value("reason").toString(), {n.value("root").toString(), n.value("stack").toString()});
            return;
        }
        // A loose item's Ready for PR card, ready again at a new commit (a
        // fix accepted, at any depth): Open PR, or Push to PR on its PR.
        if (kind == "loose_ready") {
            send(QStringLiteral("queue:") + n.value("id").toString(), Kind::NeedsInput,
                 n.value("pr_url").toString().isEmpty()
                     ? tr("Queue: %1 is ready for a PR").arg(n.value("title").toString())
                     : tr("Queue: %1 has a fix to push to its PR").arg(n.value("title").toString()),
                 n.value("reason").toString(), item);
            return;
        }
        const QString title = kind == "question" ? tr("Queue: %1 asks you").arg(n.value("id").toString())
                              : kind == "review"  ? tr("Queue: %1 is yours to review").arg(n.value("id").toString())
                              // Still the reviewer's: its pane waits at a prompt.
                              : kind == "reviewer_prompt" ? tr("Queue: %1's reviewer waits at a prompt").arg(n.value("id").toString())
                              : n.value("state") == "stale" ? tr("Queue: %1 is stale").arg(n.value("id").toString())
                              : n.value("state") == "review" ? tr("Queue: %1 was stopped").arg(n.value("id").toString())
                                                             : tr("Queue: %1 needs you").arg(n.value("id").toString());
        const QString body = n.value("title").toString() + QStringLiteral("\n") + n.value("reason").toString();
        // Keyed by the worker's pane, so its own notification isn't a second one.
        send(pane.isEmpty() ? QStringLiteral("queue:") + n.value("id").toString() : pane, Kind::NeedsInput, title, body, item);
    });

    auto bus = QDBusConnection::sessionBus();
    bus.connect(kService, kPath, kService, "ActionInvoked", this, SLOT(onActionInvoked(uint, QString)));
    bus.connect(kService, kPath, kService, "ActivationToken", this, SLOT(onActivationToken(uint, QString)));
}

void Notifier::watch(TerminalView* view) {
    view->setProperty("cortlandNotifierWatched", true);
    const QString id = view->paneId();
    connect(view, &QObject::destroyed, this, [this, id] {
        m_lastAgentState.remove(id);
        m_lastCommand.remove(id);
        withdraw(id);
    });
    connect(view, &TerminalView::agentStateChanged, this, [this, view] { onAgentState(view); });
    connect(view, &TerminalView::commandCompleted, this,
            [this, view](const QString& command, int exitCode, double duration, bool) {
                onCommand(view, command, exitCode, duration);
            });
}

bool Notifier::allowed(const char* key, bool needsGrace) const {
    if (!m_config->value("notifications", "enabled", false).toBool()) return false;
    if (!m_config->value("notifications", key, false).toBool()) return false;
    // Never while Cortland is the window in front.
    if (inForeground()) return false;
    if (needsGrace) {
        const int grace = m_config->value("notifications", "background_grace_seconds", 0).toInt();
        if (grace > 0 && (!m_inactiveSince.isValid() ||
                          m_inactiveSince.secsTo(QDateTime::currentDateTimeUtc()) < grace))
            return false;
    }
    return true;
}

bool Notifier::inForeground() const {
    return !m_forceBackground && QGuiApplication::applicationState() == Qt::ApplicationActive;
}

static QString paneLabel(TerminalView* v) {
    if (!v->title().isEmpty()) return v->title();
    const QString name = QFileInfo(v->workingDirectory()).fileName();
    return name.isEmpty() ? QStringLiteral("Cortland") : name;
}

void Notifier::onAgentState(TerminalView* view) {
    const QString id = view->paneId();
    const QString state = view->agentState();
    const QString old = m_lastAgentState.value(id, QStringLiteral("idle"));
    m_lastAgentState.insert(id, state);
    if (state == old) return;
    if (state == "ready") {
        // The person is needed: flag the window whether or not a notification
        // goes out, and notify right away, ignoring the grace period.
        if (!inForeground()) emit wantAttention();
        if (allowed("needs_input", false)) send(id, Kind::NeedsInput, tr("Agent needs input"), paneLabel(view));
    } else if (state == "done") {
        if (allowed("finished", true)) send(id, Kind::Finished, tr("Agent finished"), paneLabel(view));
    } else if (m_delivered.contains(id)) {
        // Working or idle again: a waiting or finished notice is stale.
        const Kind k = m_delivered[id].kind;
        if (k == Kind::NeedsInput || k == Kind::Finished) withdraw(id);
    }
}

void Notifier::onCommand(TerminalView* view, const QString& command, int exitCode, double duration) {
    m_lastCommand.insert(view->paneId(), {command.isEmpty() ? paneLabel(view) : command, exitCode});
    // A failure is announced when it marks the pane (onFailureMark), which
    // happens only when the person wasn't looking at it.
    const int threshold = m_config->value("notifications", "long_running_threshold_seconds", 30).toInt();
    if (duration >= threshold && allowed("long_running_command", true))
        send(view->paneId(), Kind::LongRunning, tr("Command finished after %1 s").arg(qRound(duration)),
             m_lastCommand.value(view->paneId()).first);
}

void Notifier::onFailureMark(const QString& paneId, bool marked) {
    if (marked) {
        if (!allowed("command_failed", true)) return;
        const auto last = m_lastCommand.value(paneId, {tr("A command"), 1});
        send(paneId, Kind::CommandFailed, tr("Command failed (exit %1)").arg(last.second), last.first);
    } else if (m_delivered.contains(paneId) && m_delivered[paneId].kind == Kind::CommandFailed) {
        withdraw(paneId);
    }
}

std::optional<Notifier::Kind> Notifier::showing(const QString& paneId) const {
    if (!m_delivered.contains(paneId)) return std::nullopt;
    return m_delivered[paneId].kind;
}

void Notifier::setApprovalDesk(ApprovalDesk* desk) {
    m_desk = desk;
    connect(desk, &ApprovalDesk::pendingChanged, this, [this] {
        const int count = m_desk->count();
        const bool grew = count > m_lastPendingCount;
        m_lastPendingCount = count;
        if (!grew) return;
        if (!inForeground()) emit wantAttention();
        if (!allowed("needs_input", false)) return;
        const QVariantMap newest = m_desk->pending().constLast().toMap();
        send(newest.value("paneId").toString(), Kind::NeedsInput, tr("Agent waiting for edit approval"),
             newest.value("name").toString());
    });
}

QString Notifier::showingName(const QString& paneId) const {
    const auto k = showing(paneId);
    if (!k) return {};
    switch (*k) {
    case Kind::NeedsInput: return QStringLiteral("needs_input");
    case Kind::Finished: return QStringLiteral("finished");
    case Kind::CommandFailed: return QStringLiteral("command_failed");
    case Kind::LongRunning: return QStringLiteral("long_running");
    }
    return {};
}

void Notifier::send(const QString& paneId, Kind kind, const QString& title, const QString& body, const QueueItem& item) {
    // Recorded even when no notification service answers, so the rules can
    // be followed (and tested) without one.
    const uint previous = m_delivered.value(paneId).id;
    m_delivered.insert(paneId, {previous, kind});
    QDBusInterface iface(kService, kPath, kService, QDBusConnection::sessionBus());
    if (!iface.isValid()) return;
    // One notification per pane: a new one replaces the pane's last in place.
    // "default" is the action a click on the notification itself invokes.
    const QDBusReply<uint> reply = iface.call("Notify", QStringLiteral("Cortland"), previous,
                                              QStringLiteral("cortland"), title, body,
                                              QStringList{"default", tr("Show")},
                                              QVariantMap{{"desktop-entry", "cortland"}}, int(-1));
    if (!reply.isValid()) return;
    m_paneForNotification.remove(previous);
    m_paneForNotification.insert(reply.value(), paneId);
    m_itemForNotification.remove(previous);
    if (!item.root.isEmpty()) m_itemForNotification.insert(reply.value(), item);
    m_delivered[paneId].id = reply.value();
}

void Notifier::withdraw(const QString& paneId) {
    const auto it = m_delivered.constFind(paneId);
    if (it == m_delivered.constEnd()) return;
    const uint id = it->id;
    m_delivered.remove(paneId);
    if (id == 0) return;
    m_paneForNotification.remove(id);
    m_itemForNotification.remove(id);
    m_tokens.remove(id);
    QDBusInterface iface(kService, kPath, kService, QDBusConnection::sessionBus());
    if (iface.isValid()) iface.asyncCall("CloseNotification", id);
}

void Notifier::withdrawAll() {
    for (const QString& paneId : m_delivered.keys()) withdraw(paneId);
}

void Notifier::onActivationToken(uint id, const QString& token) {
    if (m_paneForNotification.contains(id)) m_tokens.insert(id, token);
}

void Notifier::onActionInvoked(uint id, const QString& action) {
    if (action != "default" || !m_paneForNotification.contains(id)) return;
    // Qt's Wayland backend uses XDG_ACTIVATION_TOKEN for the next activation
    // request; the token is what lets a background window raise itself.
    const QString token = m_tokens.take(id);
    if (!token.isEmpty()) qputenv("XDG_ACTIVATION_TOKEN", token.toUtf8());
    const QString paneId = m_paneForNotification.take(id);
    m_delivered.remove(paneId);
    if (const QueueItem item = m_itemForNotification.take(id); !item.root.isEmpty()) emit activateQueueItem(item.root, item.id, token);
    else emit activatePane(paneId, token);
}
