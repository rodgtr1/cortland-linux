#pragma once

#include <QDateTime>
#include <QHash>
#include <QObject>
#include <QPointer>

class Automation;
class Config;
class TerminalView;

// Desktop notifications for pane events, through the freedesktop
// notification service (mako on Omarchy). Same switches as the Mac app's
// [notifications] section, all off by default: an agent needing input, an
// agent finishing, a failed command, and a long-running command finishing.
//
// Nothing is sent while Cortland is the active window. Clicking a
// notification focuses the pane it was about; that is the only time Cortland
// takes focus.
class Notifier : public QObject {
    Q_OBJECT
    // For tests: behave as if Cortland were in the background. (The offscreen
    // test platform always reports the app as active.)
    Q_PROPERTY(bool forceBackground MEMBER m_forceBackground)
public:
    Notifier(Automation* automation, Config* config, QObject* parent = nullptr);

signals:
    // A notification was clicked; `activationToken` (may be empty) lets the
    // window raise itself on Wayland.
    void activatePane(const QString& paneId, const QString& activationToken);
    // Ask the window manager to flag the window (Hyprland's urgent hint).
    void wantAttention();

private slots:
    void onActionInvoked(uint id, const QString& action);
    void onActivationToken(uint id, const QString& token);

private:
    void watch(TerminalView* view);
    void onAgentState(TerminalView* view);
    void onCommand(TerminalView* view, const QString& command, int exitCode, double duration);
    bool allowed(const char* key, bool needsGrace) const;
    bool inForeground() const;
    void send(const QString& paneId, const QString& title, const QString& body);

    Automation* m_automation;
    Config* m_config;
    QDateTime m_inactiveSince;
    QHash<uint, QString> m_paneForNotification;
    QHash<uint, QString> m_tokens;
    bool m_forceBackground = false;
};
