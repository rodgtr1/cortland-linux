#pragma once

#include <QHash>
#include <QJsonObject>
#include <QList>
#include <QObject>
#include <QPointer>
#include <QStringList>
#include <QVariantMap>

#include "panenames.h"
#include "telemetrycore.h"

class ApprovalDesk;
class IpcConnection;
class TerminalView;

// Answers control-socket commands (docs/protocol.md §3) and runs the event
// stream (§4). Pane data (reads, waits, input) is handled here directly on
// the panes; changes to the window's structure (split, close, focus, new
// tab) are requested from QML, which owns the tabs and layouts, and QML
// answers through the *Done slots.
class Automation : public QObject {
    Q_OBJECT
    // The focused pane of the active tab, kept current by QML.
    Q_PROPERTY(QString currentPaneId MEMBER m_currentPaneId NOTIFY currentPaneIdChanged)
    // One row per pane with an agent, for the Agents panel.
    Q_PROPERTY(QVariantList agentRows READ agentRows NOTIFY agentRowsChanged)
    // One row per tab with an agent or an unacknowledged failed command, in
    // the Mac app's order, for the Agents panel.
    Q_PROPERTY(QVariantList agentTabs READ agentTabs NOTIFY agentRowsChanged)
    // "Session · $1.23 · 456k tokens" across every pane, empty until
    // something has billed; `tooltip` breaks it down by model.
    Q_PROPERTY(QVariantMap sessionTotals READ sessionTotals NOTIFY agentRowsChanged)
    // Tab ids in strip order, kept current by QML; ties in agentTabs follow it.
    Q_PROPERTY(QStringList tabOrder READ tabOrder WRITE setTabOrder NOTIFY agentRowsChanged)

public:
    explicit Automation(QObject* parent = nullptr);
    static Automation* instance();
    // The control socket's path, exported to panes as CORTLAND_SOCKET_PATH.
    static QString socketPath();
    static void setSocketPath(const QString& path);

    void registerPane(TerminalView* view);
    TerminalView* pane(const QString& id) const;
    QList<TerminalView*> panes() const;

    // Handles one request line from the socket.
    void handle(IpcConnection* connection, const QByteArray& line);

    // QML answers for structural requests.
    Q_INVOKABLE void splitDone(int requestId, const QString& newPaneId, const QString& error);
    Q_INVOKABLE void tabTitleChanged(const QString& tabId, const QString& title);

    // Types `text` into an agent pane as one paste, then presses Enter after
    // a pause (a TUI would swallow a Return inside the paste). False when the
    // pane is gone or its process has exited.
    Q_INVOKABLE bool sendToAgent(const QString& paneId, const QString& text);

    // Every pane as review comments see a possible recipient:
    // [{id, label ("Opus · dotfiles · pane 2"), directory, runsAgent}].
    QVariantList reviewAgentPanes() const;
    // Where a pane is, for an approval card: its tab's title, with "pane N"
    // when the tab is split, as on the Mac. "Unknown pane" when it's gone.
    Q_INVOKABLE QString paneLabel(const QString& paneId) const;
    // Names a pane (empty clears the name). Returns an empty string, or why
    // the name was refused (too long, control characters, or another pane
    // already has it).
    Q_INVOKABLE QString renamePane(const QString& paneId, const QString& name);

    // Per-pane telemetry from report_telemetry, for the Agents panel.
    Q_INVOKABLE QVariantMap telemetry(const QString& paneId) const { return m_telemetry.value(paneId); }

    QVariantList agentRows() const;
    QVariantList agentTabs() const;
    QVariantMap sessionTotals() const;
    QStringList tabOrder() const { return m_tabOrder; }
    void setTabOrder(const QStringList& order);
    // A failed command marks its pane until the person visits it or the
    // pane's next command succeeds.
    Q_INVOKABLE void acknowledgeFailure(const QString& paneId);
    // Whether the pane's most recent command exited non-zero, for the tab's ✗.
    Q_INVOKABLE bool lastCommandFailed(const QString& paneId) const { return m_lastExit.value(paneId, 0) != 0; }
    // The next pane needing attention after `fromPaneId`: waiting for input
    // first, then a failed command, then finished, then working. Empty when
    // there is none.
    Q_INVOKABLE QString nextAttentionPane(const QString& fromPaneId) const;
    // A tab's aggregate state for its badge: ready > working > done > idle.
    Q_INVOKABLE QString tabState(const QString& tabId) const;

    // Prices from config.toml's [telemetry.rates."<model>"] tables, layered
    // over the built-in rate card.
    void setRateOverrides(const QVariantMap& overrides);

    void setApprovalDesk(ApprovalDesk* desk);

    // Emits a `diff` event (used by the approval desk).
    void emitDiffEvent(const QString& path, const QString& decision);

signals:
    void currentPaneIdChanged();
    // A pane joined (or rejoined under a new id), for listeners that follow
    // every pane's agent.
    void paneRegistered(TerminalView* view);
    void splitRequested(int requestId, const QString& paneId, const QString& direction, const QString& cwd,
                        const QStringList& argv, bool focus);
    void focusRequested(const QString& paneId);
    void closeRequested(const QString& paneId);
    void newTabRequested(const QString& cwd);
    // show_diff with empty old and new: open the file for reading.
    void openFileRequested(const QString& path);
    void telemetryChanged(const QString& paneId);
    void agentStatesChanged();
    void agentRowsChanged();
    // A pane's failed-command mark was set (a command failed while the
    // person wasn't looking at it) or cleared (visited, or the next command
    // succeeded).
    void failureMarkChanged(const QString& paneId, bool marked);

private:
    QJsonObject paneInfo(TerminalView* view) const;
    // Every pane with its name and tab title, for finding one by name.
    QList<panenames::Pane> paneDirectory() const;
    int tabPaneCount(const QString& tabId) const;
    void broadcast(const QJsonObject& event);
    void onAgentState(TerminalView* view);
    void subscribe(IpcConnection* c, const QJsonObject& request);
    void waitAgentStatus(IpcConnection* c, TerminalView* view, const QString& status, int timeoutMs);
    void waitOutput(IpcConnection* c, TerminalView* view, const QString& match, int timeoutMs);

    struct Subscriber {
        QPointer<IpcConnection> connection;
        QString paneId;
        QString type;
    };
    QList<Subscriber> m_subscribers;
    QHash<QString, QPointer<TerminalView>> m_panes;
    QStringList m_order;  // registration order, for stable listings
    QHash<QString, QJsonObject> m_lastAgentEvent;
    QHash<QString, QDateTime> m_failedAt;
    QHash<QString, int> m_lastExit;
    QStringList m_tabOrder;
    QHash<QString, QVariantMap> m_telemetry;
    telemetry::RateCard m_rates;
    QHash<QString, QString> m_tabTitles;
    QHash<int, QPointer<IpcConnection>> m_pendingSplits;
    QHash<int, QString> m_pendingNames;  // pane_split's name, by request
    int m_nextRequest = 1;
    QString m_currentPaneId;
    ApprovalDesk* m_desk = nullptr;
};
