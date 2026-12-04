#pragma once

#include <QHash>
#include <QJsonObject>
#include <QList>
#include <QObject>
#include <QString>
#include <QVariantList>
#include <QVariantMap>

#include <functional>
#include <optional>

// What this window knows about the other windows attached to the same
// cortlandd (docs/cortlandd.md, Step 4c). Fed from WindowAttachAck's snapshot
// and the window_list, session_opened, session_closed, pane_renamed and
// session_size StateEvents. With one window attached every list is empty,
// so the UI shows nothing extra.
class MultiWindowState : public QObject {
    Q_OBJECT
    // Windows other than this one, each {windowId, label, remote, active}.
    Q_PROPERTY(QVariantList otherWindows READ otherWindows NOTIFY windowsChanged)
    Q_PROPERTY(int otherWindowCount READ otherWindowCount NOTIFY windowsChanged)
    // "2 windows" and, for hovering, the other windows' labels one per line.
    Q_PROPERTY(QString windowsSummary READ windowsSummary NOTIFY windowsChanged)
    Q_PROPERTY(QString windowsTooltip READ windowsTooltip NOTIFY windowsChanged)
    // Sessions another window opened that this window has not opened, in the
    // order they were opened; each a reopen descriptor (as
    // SessionStore::reconcileOrphanSessions returns) plus a display `label`.
    Q_PROPERTY(QVariantList openedElsewhere READ openedElsewhere NOTIFY openedElsewhereChanged)
public:
    explicit MultiWindowState(QObject* parent = nullptr);

    struct SessionSize {
        int cols = 0;
        int rows = 0;
        QString ownerLabel;
        QString ownerWindowId;
    };

    // This window's own id and label, to tell itself apart in window_list
    // and session_size (the label is the fallback when a daemon sends no id).
    void setSelf(const QString& windowId, const QString& label);
    QString selfWindowId() const { return m_selfWindowId; }
    // Whether a session is already open in one of this window's panes; such
    // sessions are never listed as opened elsewhere.
    void setOpenHereCheck(std::function<bool(const QString&)> check) { m_isOpenHere = std::move(check); }

    // Replaces the window list from a WindowAttachAck snapshot and drops
    // listed sessions the daemon no longer has.
    void applySnapshot(const QJsonObject& snapshot);
    // Applies one StateEvent. Returns the session id whose size ownership
    // changed (session_size, or session_closed for a sized session), else
    // an empty string.
    QString applyStateEvent(const QJsonObject& event);
    // Forgets everything (displaced, or detached from the daemon).
    void clear();
    // Forgets which window sizes each session (before a reattach).
    void forgetSizes() { m_sizes.clear(); }

    // The PTY size another window imposes on `sessionId`: set only when the
    // session's size owner is another window. Empty when this window owns
    // it, or nothing is known.
    std::optional<SessionSize> foreignSize(const QString& sessionId) const;
    // The badge text for a clipped pane: "120x40, sized by <label>".
    static QString sizeBadgeText(const SessionSize& size);

    QVariantList otherWindows() const { return m_otherWindows; }
    int otherWindowCount() const { return int(m_otherWindows.size()); }
    QString windowsSummary() const;
    QString windowsTooltip() const;
    QVariantList openedElsewhere() const;

    // Removes a listed session and returns its descriptor, for opening it in
    // a tab here; an empty map when it is not listed.
    Q_INVOKABLE QVariantMap takeOpenedElsewhere(const QString& sessionId);
    // A pane here took a session: the listed ones may have changed.
    void refreshOpenedElsewhere() {
        if (!m_openedElsewhere.isEmpty()) emit openedElsewhereChanged();
    }

    // Turns a session_opened event's meta into a reopen descriptor.
    static QVariantMap descriptorFromMeta(const QString& sessionId, const QString& paneId, const QJsonObject& meta);

signals:
    void windowsChanged();
    void openedElsewhereChanged();

private:
    void setWindows(const QJsonArray& windows);
    bool isSelf(const QString& windowId, const QString& label) const;

    QString m_selfWindowId;
    QString m_selfLabel;
    QVariantList m_otherWindows;
    QList<QVariantMap> m_openedElsewhere;
    QHash<QString, SessionSize> m_sizes;
    std::function<bool(const QString&)> m_isOpenHere;
};
