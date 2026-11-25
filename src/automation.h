#pragma once

#include <QHash>
#include <QJsonObject>
#include <QList>
#include <QObject>
#include <QPointer>
#include <QStringList>
#include <QVariantMap>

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

    // Per-pane telemetry from report_telemetry, for the Agents panel.
    Q_INVOKABLE QVariantMap telemetry(const QString& paneId) const { return m_telemetry.value(paneId); }

    // Emits a `diff` event (used by the approval desk).
    void emitDiffEvent(const QString& path, const QString& decision);

signals:
    void currentPaneIdChanged();
    void splitRequested(int requestId, const QString& paneId, const QString& direction, const QString& cwd,
                        const QStringList& argv, bool focus);
    void focusRequested(const QString& paneId);
    void closeRequested(const QString& paneId);
    void newTabRequested(const QString& cwd);
    void telemetryChanged(const QString& paneId);
    void agentStatesChanged();

private:
    QJsonObject paneInfo(TerminalView* view) const;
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
    QHash<QString, QVariantMap> m_telemetry;
    QHash<QString, QString> m_tabTitles;
    QHash<int, QPointer<IpcConnection>> m_pendingSplits;
    int m_nextRequest = 1;
    QString m_currentPaneId;
};
