#include "notifier.h"

#include "automation.h"
#include "config.h"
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
        if (s == Qt::ApplicationActive) m_inactiveSince = {};
        else if (!m_inactiveSince.isValid()) m_inactiveSince = QDateTime::currentDateTimeUtc();
    });
    // Watch panes as they register. Automation announces rows changing when
    // a pane appears, so pick up any pane not seen yet.
    connect(automation, &Automation::agentRowsChanged, this, [this] {
        for (TerminalView* v : m_automation->panes())
            if (!v->property("cortlandNotifierWatched").toBool()) watch(v);
    });

    auto bus = QDBusConnection::sessionBus();
    bus.connect(kService, kPath, kService, "ActionInvoked", this, SLOT(onActionInvoked(uint, QString)));
    bus.connect(kService, kPath, kService, "ActivationToken", this, SLOT(onActivationToken(uint, QString)));
}

void Notifier::watch(TerminalView* view) {
    view->setProperty("cortlandNotifierWatched", true);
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
    const QString state = view->agentState();
    if (state == "ready") {
        // The person is needed: flag the window whether or not a notification
        // goes out, and notify right away, ignoring the grace period.
        if (!inForeground()) emit wantAttention();
        if (allowed("needs_input", false)) send(view->paneId(), tr("Agent needs input"), paneLabel(view));
    } else if (state == "done") {
        if (allowed("finished", true)) send(view->paneId(), tr("Agent finished"), paneLabel(view));
    }
}

void Notifier::onCommand(TerminalView* view, const QString& command, int exitCode, double duration) {
    const QString what = command.isEmpty() ? paneLabel(view) : command;
    if (exitCode != 0 && allowed("command_failed", true)) {
        send(view->paneId(), tr("Command failed (exit %1)").arg(exitCode), what);
        return;
    }
    const int threshold = m_config->value("notifications", "long_running_threshold_seconds", 30).toInt();
    if (duration >= threshold && allowed("long_running_command", true))
        send(view->paneId(), tr("Command finished after %1 s").arg(qRound(duration)), what);
}

void Notifier::send(const QString& paneId, const QString& title, const QString& body) {
    QDBusInterface iface(kService, kPath, kService, QDBusConnection::sessionBus());
    if (!iface.isValid()) return;
    // "default" is the action a click on the notification itself invokes.
    const QDBusReply<uint> reply = iface.call("Notify", QStringLiteral("Cortland"), uint(0),
                                              QStringLiteral("cortland"), title, body,
                                              QStringList{"default", tr("Show")},
                                              QVariantMap{{"desktop-entry", "cortland"}}, int(-1));
    if (reply.isValid()) m_paneForNotification.insert(reply.value(), paneId);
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
    emit activatePane(m_paneForNotification.take(id), token);
}
