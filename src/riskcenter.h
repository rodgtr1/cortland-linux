#pragma once

#include "riskalarm.h"

#include <QHash>
#include <QJsonObject>
#include <QObject>
#include <QVariantList>
#include <QVariantMap>
#include <functional>

// The window's side of the risky change alarm (riskalarm.h): the warnings on
// the Agents panel's rows, ignoring them, and the list in Preferences.
//
// It scans the agents in its own panes; cortlandd scans headless ones. Either
// way cortlandd, when it can ("risk_alarm" in its capabilities), keeps the
// warnings and writes the ignore list, so they outlive the window and are the
// same in every window. Without it they are this window's alone.
class RiskCenter : public QObject {
    Q_OBJECT
    // Bumped whenever warnings() may answer differently, for QML bindings.
    Q_PROPERTY(int revision READ revision NOTIFY changed)
    // What's ignored, for Preferences: [{id, repository, project, label, date}].
    Q_PROPERTY(QVariantList ignored READ ignored NOTIFY ignoredChanged)
    // Why the list can't be read, or the last change to it failed.
    Q_PROPERTY(QString ignoredError READ ignoredError NOTIFY ignoredChanged)
public:
    struct Environment {
        // Sends a WindowUpdate; false when no cortlandd that knows this is attached.
        std::function<bool(const QJsonObject& update)> send;
        // A pane's session in cortlandd; empty for none.
        std::function<QString(const QString& paneId)> sessionOf;
        // The pane is open here and this window, not cortlandd, scans it.
        std::function<bool(const QString& paneId)> scansHere;
        // The window works on another host, whose files aren't here.
        bool remote = false;
    };
    explicit RiskCenter(QObject* parent = nullptr, const QString& ignorePath = {});
    void setEnvironment(const Environment& e);
    void setEnabled(bool on) { m_alarm.setEnabled(on); }
    bool enabled() const { return m_alarm.enabled(); }

    // TurnCoordinator::turnScanned.
    void turnScanned(const QString& paneId, const risk::TurnScan& scan);
    // A turn began here (TurnCoordinator::savePane): cortlandd goes on with it
    // if this window closes first.
    void turnStarted(const QString& paneId, const QJsonObject& turn);
    void paneClosed(const QString& paneId);

    // cortlandd's snapshot on attach, its StateEvents (false for one that isn't
    // about this), and losing it.
    void applySnapshot(const QJsonObject& snapshot);
    bool applyStateEvent(const QJsonObject& event);
    void disconnected();

    int revision() const { return m_revision; }
    // For a row: {text, more, counts}, or empty. `counts`: it needs the person.
    QVariantMap summary(const QString& paneId) const;
    // Most serious first: [{id, message, path, location, file, line, counts,
    // root, showsChange, lastTurn}]. `line`: one-based in the file as it is
    // now, 0 for the whole file; `location` is path:line, or path for 0.
    Q_INVOKABLE QVariantList warnings(const QString& paneId) const;
    // `scope`: "warning", "file" or "project". Answered with ignoreDone.
    Q_INVOKABLE void ignore(const QString& paneId, const QString& id, const QString& scope);
    // Drops warnings that were undone since.
    Q_INVOKABLE void recheck(const QString& paneId);
    Q_INVOKABLE void recheckAll();

    QVariantList ignored() const { return m_ignored; }
    QString ignoredError() const { return m_ignoredError; }
    Q_INVOKABLE void refreshIgnored();
    Q_INVOKABLE void removeIgnored(const QString& repository, const QString& id);

    static constexpr int kAnswerTimeoutMs = 8000;

signals:
    void changed();
    void ignoredChanged();
    // `error` is empty when it was saved.
    void ignoreDone(const QString& paneId, const QString& error);

private:
    bool send(const QJsonObject& update) const { return m_env.send && m_env.send(update); }
    void push(const QString& paneId);
    void bump();
    void setIgnored(const QJsonObject& list, const QString& error = {});
    void answered(int request, const QString& error);
    void ignoreHere(const QString& paneId, const QString& id, const QString& scope);

    RiskAlarm m_alarm;
    Environment m_env;
    struct Pending {
        QString paneId;  // empty for one from Preferences
        QString id, scope;
    };
    QHash<int, Pending> m_pending;
    int m_nextRequest = 1;
    QVariantList m_ignored;
    QString m_ignoredError;
    int m_revision = 0;
};
