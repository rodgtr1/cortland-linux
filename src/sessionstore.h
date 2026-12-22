#pragma once

#include <QJsonArray>
#include <QObject>
#include <QStringList>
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
    // Kills every cortlandd session, asking nothing: for quitting, once the
    // quit dialog has asked.
    Q_INVOKABLE bool stopAllDaemonSessions();
    // For End All Sessions, which asks first: how many cortlandd sessions
    // are running (exited ones it keeps for their output don't count), or -1
    // when it can't be reached.
    Q_INVOKABLE int runningDaemonSessionCount();
    // Then kills them: "ended", "unreachable" (nothing was stopped) or
    // "unconfirmed" (cortlandd didn't answer, so they may still be running).
    Q_INVOKABLE QString endAllDaemonSessions();
    // Probes cortlandd on startup: if a legacy v1 daemon is running, returns
    // legacyDaemon=true and a user-facing notice without touching it; if a v2+
    // daemon has a different build id, triggers live takeover via --takeover.
    Q_INVOKABLE QVariantMap checkDaemonOnStartup(const QString& socketPathOverride = {});
    // Lists unattached cortlandd sessions not in `claimedSessionIds` and
    // returns descriptors for every one of them (live or exited, bare shell or
    // not) to reopen in new tabs, plus the notice text. Never kills sessions.
    // With `includeAttached` (a window attached alongside another on a
    // multi_window daemon, Step 4b), sessions attached in other windows are
    // listed too. "tabs" holds the same sessions grouped into tabs by the
    // daemon's stored tab layouts (see groupReopenedTabs), with pane ids
    // that `takenPaneIds` doesn't hold.
    Q_INVOKABLE QVariantMap reconcileOrphanSessions(const QStringList& claimedSessionIds = {},
                                                    const QString& socketPathOverride = {},
                                                    bool includeAttached = false,
                                                    const QStringList& takenPaneIds = {});
    // Groups session descriptors (as reconcileOrphanSessions lists them) into
    // tabs: sessions a stored layout ({tabId, tree, activePane, title,
    // sessions: {paneId: sessionId}}) names share one tab with that layout,
    // its panes for sessions not in `sessions` removed and the tree collapsed;
    // every other session gets a tab of its own, as do all of them when no
    // layout fits. Each tab is {tree, activePane, title, panes: {paneId:
    // descriptor}}, in the order of each tab's first session, and its pane ids
    // are unique and not in `taken`. Newer layouts (later in the list) win a
    // session two of them name.
    static QVariantList groupReopenedTabs(const QVariantList& sessions, const QJsonArray& tabLayouts,
                                          QStringList taken = {});
    static QString reopenedNoticeText(int count);
    static QString legacyDaemonNoticeText(int sessionCount);
    // What the quit dialog says is running: `needsYou`, `working` and
    // `idle` agents (`headless` of them with no pane), `programs` in other sessions, `local`
    // programs outside cortlandd (which can't be kept), `unsaved` files, and
    // whether `otherWindows` share the sessions. Empty when there's nothing.
    Q_INVOKABLE static QString quitPromptText(const QVariantMap& running);
    QString path() const { return m_path; }

private:
    QString m_path;
};
