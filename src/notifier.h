#pragma once

#include <QDateTime>
#include <QHash>
#include <QObject>
#include <QPointer>

#include <optional>

class ApprovalDesk;
class Automation;
class Config;
class TerminalView;

// Desktop notifications for pane events, through the freedesktop
// notification service (mako on Omarchy). Same switches as the Mac app's
// [notifications] section, all off by default: an agent needing input, an
// agent finishing, a failed command, and a long-running command finishing.
//
// Nothing is sent while Cortland is the active window. Clicking a
// notification focuses the pane it was about, or opens the queue item; that is
// the only time Cortland takes focus.
//
// As on the Mac (NotificationCoordinator), each pane has at most one
// notification: a new one replaces it in place, and it is withdrawn once
// it's stale: the agent went back to working or idle, the failed-command
// mark cleared, the pane closed, or Cortland became the active window.
class Notifier : public QObject {
    Q_OBJECT
    // For tests: behave as if Cortland were in the background. (The offscreen
    // test platform always reports the app as active.)
    Q_PROPERTY(bool forceBackground MEMBER m_forceBackground)
public:
    enum class Kind { NeedsInput, Finished, CommandFailed, LongRunning };

    Notifier(Automation* automation, Config* config, QObject* parent = nullptr);

    // Each new edit waiting for review flags the window and, with
    // needs_input on, sends "Agent waiting for edit approval", as on the Mac.
    void setApprovalDesk(ApprovalDesk* desk);

    // The notification showing for a pane, for tests: its kind, or nothing.
    std::optional<Kind> showing(const QString& paneId) const;
    // The same as a name (needs_input, finished, command_failed,
    // long_running), or empty, for scripted checks.
    Q_INVOKABLE QString showingName(const QString& paneId) const;

signals:
    // A notification was clicked; `activationToken` (may be empty) lets the
    // window raise itself on Wayland.
    void activatePane(const QString& paneId, const QString& activationToken);
    // One about a queue item (or a stack) was: the item, in its repository's queue.
    void activateQueueItem(const QString& root, const QString& id, const QString& activationToken);
    // Ask the window manager to flag the window (Hyprland's urgent hint).
    void wantAttention();

private slots:
    void onActionInvoked(uint id, const QString& action);
    void onActivationToken(uint id, const QString& token);

private:
    void watch(TerminalView* view);
    void onAgentState(TerminalView* view);
    void onCommand(TerminalView* view, const QString& command, int exitCode, double duration);
    void onFailureMark(const QString& paneId, bool marked);
    bool allowed(const char* key, bool needsGrace) const;
    bool inForeground() const;
    // A queue item or stack that a notification is about.
    struct QueueItem {
        QString root, id;
    };
    void send(const QString& paneId, Kind kind, const QString& title, const QString& body, const QueueItem& item = {});
    void withdraw(const QString& paneId);
    void withdrawAll();

    struct Delivered {
        uint id = 0;
        Kind kind = Kind::NeedsInput;
    };
    QHash<QString, Delivered> m_delivered;
    ApprovalDesk* m_desk = nullptr;
    int m_lastPendingCount = 0;
    QHash<QString, QString> m_lastAgentState;
    // The last command each pane ran and how it ended, for a failure's text.
    QHash<QString, QPair<QString, int>> m_lastCommand;
    Automation* m_automation;
    Config* m_config;
    QDateTime m_inactiveSince;
    QHash<uint, QString> m_paneForNotification;
    QHash<uint, QueueItem> m_itemForNotification;
    QHash<uint, QString> m_tokens;
    bool m_forceBackground = false;
};
