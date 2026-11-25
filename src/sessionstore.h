#pragma once

#include <QObject>
#include <QVariantMap>

// Saves and restores tabs, splits, and working directories across launches,
// in ~/.local/state/cortland/session.json. (Not the Mac app's ~/.config
// path: a synced ~/.config/cortland would otherwise hand this app a Mac
// session it can't read.)
//
//   {"version": 1, "activeTab": 0, "tabs": [
//     {"tree": <PaneLayout tree>, "activePane": "pane-2", "title": "",
//      "panes": {"pane-1": {"cwd": "/home/me/src"}, ...}}]}
//
// A file that can't be read is moved aside to session.json.bak, never
// silently discarded.
class SessionStore : public QObject {
    Q_OBJECT
public:
    explicit SessionStore(const QString& path = {}, QObject* parent = nullptr);

    Q_INVOKABLE QVariantMap load();
    Q_INVOKABLE bool save(const QVariantMap& session);
    QString path() const { return m_path; }

private:
    QString m_path;
};
