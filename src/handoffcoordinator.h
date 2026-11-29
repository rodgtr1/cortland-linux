#pragma once

#include <QHash>
#include <QObject>
#include <QTimer>

#include "handoff.h"

class Automation;

class HandoffCoordinator : public QObject {
    Q_OBJECT
public:
    explicit HandoffCoordinator(Automation* automation, QObject* parent = nullptr);
    // Frees the handoffs still waiting (their timers are children).
    ~HandoffCoordinator() override;
    void setConfiguredPrompt(const QString& prompt) { m_prompt = prompt; }

    // Starts a handoff for a pane; problems are reported through alert().
    Q_INVOKABLE void start(const QString& paneId, const QString& tabTitle);

signals:
    void alert(const QString& title, const QString& text);
    void focusPane(const QString& paneId);
    // Open a tab in `cwd` running `argv`, titled `title` when not empty.
    void openSession(const QString& cwd, const QStringList& argv, const QString& title);

private:
    struct Running {
        QString paneId;
        QString path;
        QString cwd;
        QString agent;
        QString tabTitle;
        handoff::WaitMachine machine;
        QTimer* timer;
    };
    void act(const QString& paneId, handoff::WaitMachine::Action action);

    Automation* m_automation;
    QString m_prompt;
    QHash<QString, Running*> m_running;  // owned
};
