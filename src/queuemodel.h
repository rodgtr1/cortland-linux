#pragma once

#include <QHash>
#include <QJSValue>
#include <QJsonArray>
#include <QJsonObject>
#include <QList>
#include <QObject>
#include <QString>
#include <QTimer>
#include <QVariantList>
#include <QVariantMap>

#include <functional>
#include <memory>

#include "queuenext.h"

// The queue panel's data (docs/queue.md, phase 3): one repository's items,
// shaped for the tracks view by queue::panelView, and its runner's status.
// It talks to cortlandd over the control socket as the person (the window is
// no pane, so Ready, Accept and Send back are allowed), one request per
// connection, never blocking the UI.
//
// Live updates: cortlandd pushes {kind: "queue", root} on the window's
// control channel whenever the queue folder changes (the runner saving an
// item, an edit, a dropped file) or the runner starts, stops or says why it
// waits. main.cpp hands those to QueueEvents, and every model showing that
// repository refreshes. Nothing polls; a model that isn't shown (`active`
// false) refreshes when it's shown again.
class QueueEvents : public QObject {
    Q_OBJECT
public:
    static QueueEvents* instance();
    // `root` empty: every repository (cortlandd restarted, say).
    void notify(const QString& root, const QVariantList& renamed = {}) {
        // What its workers were doing, as the one before said it.
        if (root.isEmpty() && !(m_doing.isEmpty() && m_fixes.isEmpty())) {
            m_doing.clear();
            m_fixes.clear();
            emit doingChanged();
        }
        emit changed(root, renamed);
    }
    // What an item's worker is doing now ({text, since}), or {} once it isn't
    // known: newer than any queue_show, so it stands until the next.
    void notifyDoing(const QString& root, const QString& id, const QVariantMap& doing) {
        QVariantMap of = m_doing.value(root);
        of[id] = doing;
        m_doing[root] = of;
        emit doingChanged();
    }
    QVariantMap doing(const QString& root) const { return m_doing.value(root); }
    // What the agent of a unit's fix is at now (nextStep's `agent`, live), or
    // {} once its pane closed. As above, it stands until the next.
    void notifyFix(const QString& root, const QString& unit, const QJsonObject& agent) {
        QVariantMap of = m_fixes.value(root).toMap();
        of[unit] = QVariantMap{{QStringLiteral("fixing"), queue::fixAgentLine(agent, false).toVariantMap()},
                               {QStringLiteral("commits"), queue::fixAgentLine(agent, true).toVariantMap()}};
        m_fixes[root] = of;
        emit doingChanged();
    }
    // By root, then unit: its line {fixing, commits}, while there's something
    // to fix and once it has commits to accept.
    QVariantMap fixes() const { return m_fixes; }
    // An item came to need you (blocked, stale, or stopped by a limit):
    // {id, title, state, kind?, reason, repo, pane?}, for the notification.
    void notifyNeeds(const QVariantMap& needs) { emit needsYou(needs); }
    // A merge check's running command printed a new last line (cortlandd
    // sends it at most once a second): {unit, head, step_index, line}.
    void notifyMergeLine(const QString& root, const QVariantMap& line) { emit mergeLine(root, line); }
signals:
    // `renamed`: dropped files the watcher adopted, [{from, to, id, stack?}].
    void changed(const QString& root, const QVariantList& renamed);
    void needsYou(const QVariantMap& needs);
    void mergeLine(const QString& root, const QVariantMap& line);
    void doingChanged();

private:
    QHash<QString, QVariantMap> m_doing;  // by root, then item
    QVariantMap m_fixes;
};

class QueueModel : public QObject {
    Q_OBJECT
    // Any directory in the repository (a worktree's is its main checkout's queue).
    Q_PROPERTY(QString directory READ directory WRITE setDirectory NOTIFY directoryChanged)
    // The focused pane, if any: a queue worker's pane shows its queue, even
    // after Accept removed the worktree it sits in.
    Q_PROPERTY(QString paneId READ paneId WRITE setPaneId NOTIFY paneIdChanged)
    // What its workers are doing, by item, as cortlandd says it live:
    // {text, since}, or {} for one that no longer says. An item that isn't
    // here has its detail's (queue_show's timeline).
    Q_PROPERTY(QVariantMap doing READ doing NOTIFY doingChanged)
    // What its fixes' agents are at, by unit, the same way (QueueEvents::fixes).
    Q_PROPERTY(QVariantMap fixes READ fixes NOTIFY doingChanged)
    // Shown: refreshes only while true.
    Q_PROPERTY(bool active READ active WRITE setActive NOTIFY activeChanged)
    // Keeps `attention` live while not shown (the rail's Queue badge): on
    // each event only queue_list is asked, and the view isn't reshaped.
    Q_PROPERTY(bool counting READ counting WRITE setCounting NOTIFY countingChanged)
    // What needs you, as the rail's badge counts it: items in review,
    // blocked or stale (the Needs you strip's own, so not one the agent is
    // reviewing or whose question its lead has), Stack ready and Ready for PR
    // cards (not one whose PR is open or that a draft fix holds) plus plans
    // agents proposed.
    Q_PROPERTY(int attention READ attention NOTIFY attentionChanged)
    Q_PROPERTY(QString root READ root NOTIFY changed)
    Q_PROPERTY(QString repoName READ repoName NOTIFY changed)
    Q_PROPERTY(QString defaultBranch READ defaultBranch NOTIFY changed)
    // queue::panelView: needs, tracks, loose, units, counts, and `folded`
    // (queue::foldedRows). A ready card also
    // has `at_target` once its work is known to have all of its PR's target.
    Q_PROPERTY(QVariantMap view READ view NOTIFY changed)
    // queue_status: running, busy, max_running, has_checks, why, default_worker.
    Q_PROPERTY(QVariantMap status READ status NOTIFY changed)
    Q_PROPERTY(QStringList errors READ errors NOTIFY changed)
    // Agents' drafts of your answers (docs/queue.md, "Ask an agent"), by item:
    // queue_show's `draft` with its `question_at`, for the questions that are
    // yours in the list shown. queue_list doesn't have them, so they come a
    // moment after it.
    Q_PROPERTY(QVariantMap drafts READ drafts NOTIFY draftsChanged)
    // The lead's advice on those questions (docs/queue.md, "The lead"), by
    // item: queue_show's `lead_advice` with its `question_at`, kept as drafts
    // are.
    Q_PROPERTY(QVariantMap advice READ advice NOTIFY adviceChanged)
    // Plans agents proposed, for the preview (queue_list's proposals, each
    // with its phases, suggestions, defaults, modes and pickers' choices).
    Q_PROPERTY(QVariantList proposals READ proposals NOTIFY changed)
    // What was accepted, resolved and recorded as of the list shown: another
    // value once any of it changed, so what was found for it no longer holds.
    Q_PROPERTY(QString revision READ revision NOTIFY changed)
    // Why there's nothing to show (the queue is off, not a repository, …).
    Q_PROPERTY(QString error READ error NOTIFY changed)
    // There's an error because its folder is gone, or in no repository.
    Q_PROPERTY(bool noRepository READ noRepository NOTIFY changed)
    Q_PROPERTY(bool loading READ loading NOTIFY loadingChanged)
    Q_PROPERTY(bool loaded READ loaded NOTIFY changed)
    // A control in the panel is pressed: what a refresh brings waits until
    // it's let go, as the cards are made anew for it and the press (so the
    // click) would go with the old one.
    Q_PROPERTY(bool held READ held WRITE setHeld NOTIFY heldChanged)

public:
    explicit QueueModel(QObject* parent = nullptr);
    ~QueueModel() override;

    // The control socket requests go to (main.cpp sets the window's).
    static void setSocketPath(const QString& path);
    static QString socketPath();

    QString directory() const { return m_directory; }
    void setDirectory(const QString& dir);
    QString paneId() const { return m_paneId; }
    void setPaneId(const QString& id);
    bool active() const { return m_active; }
    void setActive(bool on);
    bool counting() const { return m_counting; }
    void setCounting(bool on);
    int attention() const { return m_attention; }
    QString root() const { return m_root; }
    QVariantMap doing() const { return QueueEvents::instance()->doing(m_root); }
    QVariantMap fixes() const { return QueueEvents::instance()->fixes().value(m_root).toMap(); }
    QString repoName() const;
    QString defaultBranch() const { return m_defaultBranch; }
    QVariantMap view() const { return m_view; }
    QVariantMap status() const { return m_status; }
    QStringList errors() const { return m_errors; }
    QVariantMap drafts() const { return m_offers.drafts; }
    QVariantMap advice() const { return m_offers.advice; }
    QVariantList proposals() const { return m_proposals; }
    QString revision() const { return m_revision; }
    QString error() const { return m_error; }
    bool noRepository() const { return m_noRepository; }
    bool loading() const { return m_refreshes > 0; }
    bool loaded() const { return m_loaded; }
    bool held() const { return m_held; }
    void setHeld(bool on);

    Q_INVOKABLE void refresh();
    // As refresh, with queue_list's `refresh`: origin and GitHub are asked
    // first, so each integration view (and its next step) is current. After
    // Open PR or Push to PR, success or failure.
    // `callback(ok)` once the panel shows what it brought: ok false when
    // origin and GitHub couldn't be asked (the panel keeps what it had).
    Q_INVOKABLE void refreshRemote(const QJSValue& callback = QJSValue());
    // Refreshes now and calls `callback(ok)` once the panel shows an answer
    // asked for from now on, so it has whatever cortlandd confirmed before.
    // While the panel is hidden, that's when it's shown again.
    Q_INVOKABLE void whenCurrent(const QJSValue& callback);
    // The next step for an integration view (queuenext.h), with whether
    // cortlandd has gh: what the drawer offers, as the card does.
    Q_INVOKABLE QVariantMap nextStep(const QVariantMap& integration) const;
    // Sends a queue action for this repository ({action, id, text, …}; `cwd`
    // is added) and calls `callback(ok, resultOrError, unanswered)`. The panel
    // refreshes on cortlandd's event, and once more here when the action
    // succeeds. `unanswered`: the request was sent and no reply came (a
    // timeout, a lost connection), so whether it was done isn't known.
    Q_INVOKABLE void request(const QVariantMap& request, const QJSValue& callback = QJSValue());
    // A pane_message to a worker: a blocked item's answer.
    // `draftOf`: the item whose agent-drafted answer it is (Ask an agent, or
    // the lead's proposed reply), `draftBy` whose text it was.
    Q_INVOKABLE void message(const QString& paneId, const QString& text, const QJSValue& callback = QJSValue(),
                             const QString& draftOf = QString(), const QString& draftBy = QString());
    // Items in a new panel order (drag to reorder): queue_order.
    Q_INVOKABLE void reorder(const QStringList& ids, const QJSValue& callback = QJSValue());
    // "Set up checks": the repository's .cortland/verify.toml, written from a
    // starter (every command commented out) when there's none. Its path, or
    // empty when it couldn't be written.
    Q_INVOKABLE QString checksFile();
    // "Plan work with an agent": the default worker command with the
    // planning brief as its first prompt (queue::planAgentArgv).
    Q_INVOKABLE QStringList planAgentArgv() const;
    // Opens an item's evidence video in the system's player, checked now
    // (queue::evidenceVideo: a regular file in its evidence folder whose
    // content is a video). False when it isn't one: the caller opens it in
    // the editor instead.
    Q_INVOKABLE bool openEvidenceVideo(const QString& id, const QString& path);

    // One request on the control socket; `done` gets the reply, or
    // {ok: false, error} when there's none (`unanswered` true with them when
    // the request had been sent).
    static void send(const QJsonObject& request, QObject* context, std::function<void(const QJsonObject&)> done);
    // How long a reply may take.
    static void setReplyTimeoutForTest(int ms);

signals:
    void doingChanged();
    void directoryChanged();
    void paneIdChanged();
    void activeChanged();
    void countingChanged();
    void attentionChanged();
    void changed();
    void draftsChanged();
    void adviceChanged();
    void loadingChanged();
    void heldChanged();
    // This queue's merge check printed a new last line, as QueueEvents says;
    // the drawer shows it without a refresh.
    void mergeLine(const QVariantMap& line);

private:
    // One refresh at work: which, and for whom it was asked.
    struct Refresh {
        int generation = 0;
        bool remote = false;
        QString key;  // refreshKey() when it was asked
        QList<QJSValue> waiting;  // refreshRemote's callbacks
        QJsonObject list, status;
        int pending = 2;
    };
    void startRefresh(bool remote);
    void finishRefresh(const std::shared_ptr<Refresh>& r);
    // What a refresh is about: an answer for another folder or pane is dropped.
    QString refreshKey() const { return askDirectory() + QLatin1Char('\n') + m_paneId; }
    void callBack(const QList<QJSValue>& callbacks, bool ok);
    void reshape();
    // What queue_show has for your questions, each by item.
    struct Offers {
        QVariantMap drafts, advice;
        void remove(const QString& id) {
            drafts.remove(id);
            advice.remove(id);
        }
    };
    // queue_show for each question of yours in the list just shown.
    void askOffers();
    void setOffers(const Offers& offers);
    // Which question of yours an item in the list waits on; empty for none.
    QString questionOf(const QString& id) const;
    // Not shown but counting: queue_list alone, for `attention`.
    void refreshCount();
    void setAttention(int n);
    void scheduleRefresh();
    void finish(const QJsonObject& list, const QJsonObject& status);
    void call(const QJsonObject& request, const QJSValue& callback);
    // The directory to ask about: `directory`, or the last root shown when
    // that folder is gone (a worktree Accept removed).
    QString askDirectory() const;

    QString m_directory;
    QString m_paneId;
    bool m_active = false;
    bool m_counting = false;
    int m_attention = 0;
    int m_countGeneration = 0;
    QString m_countRoot;  // the repository the last count was for
    bool m_dirty = true;
    bool m_remoteNext = false;  // the next refresh asks origin and GitHub first
    bool m_loaded = false;
    QString m_root;
    QString m_doingRoot;  // whose `doing` was last said
    QString m_defaultBranch;
    QJsonArray m_items;
    QJsonArray m_stacks;
    QVariantMap m_view;
    QVariantMap m_status;
    QStringList m_errors;
    Offers m_offers;
    Offers m_nextOffers;                       // m_offers, plus what came while held
    QHash<QString, QString> m_offerQuestions;  // the question each in m_nextOffers is for
    QHash<QString, int> m_offersShown;         // the newest answer taken, by item
    bool m_noRepository = false;
    int m_offerAsks = 0;
    QVariantList m_proposals;
    QString m_revision;
    QString m_error;
    // Refreshes: one plain one at a time, another right after it when the
    // queue changed meanwhile (m_again), so a stream of changes delays what's
    // shown by one answer at most and never starves it. Answers are shown in
    // the order they were asked for, an older one never over a newer.
    int m_refreshes = 0;       // at work
    int m_generation = 0;      // the newest asked for
    int m_shown = 0;           // the newest shown
    int m_localGeneration = 0;  // the plain refresh at work, 0 for none
    QString m_localKey;
    bool m_again = false;
    QTimer m_slow;             // the plain one is slow: don't wait for it any longer
    QList<QJSValue> m_remoteWaiting;  // for the next refresh that asks origin and GitHub
    struct Waiter {
        int generation;  // the first whose answer will do
        QJSValue callback;
    };
    QList<Waiter> m_waiters;
    bool m_held = false;
    QTimer m_heldLimit;  // a release that never came must not stop the panel
    std::shared_ptr<Refresh> m_heldRefresh;  // the newest that came while held
    QTimer m_debounce;
    QTimer m_clock;  // a running item's elapsed time
};

// Every repository with open work (queue_overview): which ones the full-width
// page shows (docs/queue.md, "Every repository on one page"), what needs you
// in them for the rail's badge, and in the others for the sidebar's line.
// It only reads: what's done to an item goes through a QueueModel on that
// item's own repository. As that one, it asks again when cortlandd says a
// queue changed, and nothing polls.
class QueueOverview : public QObject {
    Q_OBJECT
    // Shown or counted: asks only while true.
    Q_PROPERTY(bool active READ active WRITE setActive NOTIFY activeChanged)
    // Each repository's {root, needsYou}, by its folder's name, then its path.
    Q_PROPERTY(QVariantList repos READ repos NOTIFY reposChanged)
    Q_PROPERTY(int needsYou READ needsYou NOTIFY changed)
    // Answered once; what it said stays while a later one can't be had.
    Q_PROPERTY(bool loaded READ loaded NOTIFY changed)
    Q_PROPERTY(QString error READ error NOTIFY changed)
    // As QueueModel's: nothing moves under a press.
    Q_PROPERTY(bool held READ held WRITE setHeld NOTIFY heldChanged)

public:
    explicit QueueOverview(QObject* parent = nullptr);
    ~QueueOverview() override;

    bool active() const { return m_active; }
    void setActive(bool on);
    QVariantList repos() const { return m_repos; }
    int needsYou() const { return m_needsYou; }
    bool loaded() const { return m_loaded; }
    QString error() const { return m_error; }
    bool held() const { return m_held; }
    void setHeld(bool on);
    // {root: its name}, told apart where two folders have the same.
    Q_INVOKABLE QVariantMap labels(const QStringList& roots) const;

signals:
    void activeChanged();
    void changed();
    void reposChanged();  // only when what they say did
    void heldChanged();

private:
    void refresh();
    void show();

    bool m_active = false;
    bool m_dirty = true;
    bool m_asking = false;
    bool m_answered = false;
    bool m_loaded = false;  // m_answered, as shown
    bool m_held = false;
    int m_needsYou = 0;
    QJsonObject m_answer;
    QString m_failed;  // the last request's error
    QVariantList m_repos;
    QString m_error;
    QTimer m_debounce;
};

// Which repositories are folded on the full-width page (docs/queue.md, "Every
// repository on one page"), by root. Kept over a restart (queue::FoldStore).
class QueueFolds : public QObject {
    Q_OBJECT
    Q_PROPERTY(QStringList folded READ folded NOTIFY changed)

public:
    explicit QueueFolds(QObject* parent = nullptr);
    QStringList folded() const { return m_folded; }
    Q_INVOKABLE void set(const QStringList& roots, bool on);

signals:
    void changed();

private:
    QStringList m_folded;
};
