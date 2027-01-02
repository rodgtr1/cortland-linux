#pragma once

#include "agentactivity.h"
#include "agentmail.h"
#include "codexlogin.h"
#include "groklogin.h"
#include "daemonprotocol.h"
#include "headlessvt.h"
#include "proof.h"
#include "proofagain.h"
#include "prooffiles.h"
#include "panenames.h"
#include "queue.h"
#include "sandboxproxy.h"
#include "streamscanner.h"
#include "taskboard.h"
#include "telemetrycore.h"

#include <QByteArray>
#include <QDateTime>
#include <QFileSystemWatcher>
#include <QHash>
#include <QJsonArray>
#include <QJsonObject>
#include <QList>
#include <QMap>
#include <QObject>
#include <QPointer>
#include <QSet>
#include <QString>
#include <QStringList>
#include <QThreadPool>
#include <QTimer>
#include <QVariantMap>

#include <atomic>
#include <functional>
#include <memory>
#include <optional>

class AgentStateDetector;
class ApprovalDesk;
class Config;
class IpcConnection;
class IpcServer;
class Pty;
class RiskAlarm;
class QSocketNotifier;
class TurnCoordinator;
class VerifyModel;
namespace verify { class LineThrottle; }
namespace queue { struct TimelineLive; }
namespace gitwatch { class RepositoryWatcher; }

namespace cortlandd {

namespace daemonqueue {
struct WeakenedScan;
}

class DaemonServer;
namespace daemonqueue {
struct IntegrationCache;
struct IntegrationLookups;
}  // namespace daemonqueue

class DaemonClient : public QObject {
    Q_OBJECT
public:
    DaemonClient(int fd, DaemonServer* server);
    ~DaemonClient() override;

    void sendFrame(FrameType type, const QByteArray& payload = {});
    void sendJson(FrameType type, const QJsonObject& obj);
    void sendRaw(const QByteArray& encoded);
    void closeWhenFlushed();
    void closeNow();
    bool isClosed() const { return m_fd < 0; }
    int fd() const { return m_fd; }
    void flushSync(int timeoutMs = 2000);
    void detachForRawIO();

    bool handshaked() const { return m_handshaked; }
    void setHandshaked(bool ok) { m_handshaked = ok; }
    QString attachedSessionId() const { return m_attachedSessionId; }
    void setAttachedSessionId(const QString& id) { m_attachedSessionId = id; }
    bool isWindowClient() const { return m_isWindowClient; }
    void setWindowClient(bool on) { m_isWindowClient = on; }
    QString windowToken() const { return m_windowToken; }
    void setWindowToken(const QString& token) { m_windowToken = token; }

signals:
    void frameReceived(DaemonClient* client, Frame frame);
    void disconnected(DaemonClient* client);

private:
    void onReadable();
    void onWritable();
    void flush();

    int m_fd = -1;
    QSocketNotifier* m_readNotifier = nullptr;
    QSocketNotifier* m_writeNotifier = nullptr;
    QByteArray m_inbuf;
    QByteArray m_outbox;
    qsizetype m_outboxOffset = 0;
    bool m_closing = false;
    bool m_handshaked = false;
    bool m_isWindowClient = false;
    QString m_attachedSessionId;
    QString m_windowToken;
    static constexpr qsizetype kMaxOutbox = 32 * 1024 * 1024;
};

struct PtyAttachment {
    DaemonClient* client = nullptr;
    QString windowToken;
    int cols = 80;
    int rows = 24;
    int pixelWidth = 0;
    int pixelHeight = 0;
    qint64 lastActiveMs = 0;
};

struct WindowAttachment {
    DaemonClient* client = nullptr;
    QString windowToken;
    QString windowId;
    QString label;
    bool remote = false;
    qint64 attachedAtMs = 0;
    qint64 lastActiveMs = 0;
    QString focusedPaneId;
    QStringList capabilities;
    // Leaves headless sessions' checks to cortlandd while it shows one.
    bool headlessChecks = false;
    // Leaves queue workers' checks to cortlandd too, when it has them in a tab.
    bool queueChecks = false;
    // Runs its panes' proof commands, where their checks run (proof_run).
    bool proofRuns = false;
    // False between WindowAttach and its WindowAttachAck: the window reads the
    // ack as its first frame, so no StateEvent may reach it before then.
    bool acked = true;
};

struct DaemonSession {
    QString id;
    Pty* pty = nullptr;
    AgentStateDetector* agent = nullptr;
    // Picks hook status (OSC 666) out of the pty output. A hook with a
    // controlling terminal (agy's, Pi's extension) reports this way rather
    // than over the socket, and only cortlandd's state reaches agent_list,
    // agent_summary and pane_list.
    StreamScanner scanner;
    // Whether the program asked for bracketed paste, for pane_run.
    headlessvt::BracketedPasteTracker pasteMode;
    ReplayBuffer replay;
    // The screen promptOnScreen reads, kept while an agent runs here.
    mutable headlessvt::ScreenTracker promptScreen;
    QList<PtyAttachment> attachments;
    QString sizeOwnerWindowToken;
    QString handoffSizeOwnerToken;
    QString spawnCwd;
    QJsonObject meta;
    QVariantMap telemetry;
    QString logPath;
    // When the hook behind the latest telemetry ran, and when the last command
    // finished (telemetry::askedAtMs): a report sent late can be older.
    qint64 telemetryAtMs = 0;
    qint64 commandOverAtMs = 0;
    // The agent that sent its last proof (keptproof::agentName): it may have
    // exited, and logPath with it, by the time the pane closes.
    QString proofAgent;
    bool staleHelper = false;
    // Started with no pane and none has opened it since (meta.headless says
    // so only when it was asked for): cortlandd runs its checks.
    bool paneless = false;
    // Its program ended: nobody checks it any more, and its last result stays.
    bool checksOver = false;
    // m_turns follows its turns because its checks are cortlandd's.
    bool turnsHere = false;
    // The way out of a sandbox limited to listed hosts; null for any other.
    std::unique_ptr<SandboxProxy> proxy;
    // The hosts it refused, for as long as the session is kept, and what it saw
    // this turn (for a queue worker or reviewer that stops).
    RefusedHosts refusedHosts;
    queue::NetworkTurn networkTurn;
    std::function<void()> onHostRefused;  // cortlandd tells the windows
    // What its agent is doing, as its hooks say; not kept over a takeover.
    agentactivity::Tracker activity;
    QJsonObject activityPushed;  // what the windows have
    bool activityOnRow = false;  // tests or a build since then, which a row may have read already
    QJsonObject progressPushed;  // its checks' progress, likewise (checksProgressed)
    // An agent's status report, from its hooks.
    void agentToken(const QString& token);
    // What came with one, or alone when its terminal had the status: what the
    // agent is doing (docs/protocol.md, 7.7).
    void agentActivity(const QJsonObject& activity);
    // Counts its agent's reports: the state can stay the same over one.
    quint64 reports = 0;
    // The last of them: Claude Code's turn is over, and only a background
    // command still runs. It counts as working, but it's at its prompt, where
    // mail may be typed. Any later report or change of state ends it.
    bool waitsAtPrompt = false;
    void leavePrompt();  // a report came: it isn't known to wait there any more
    // bwrap's arguments, to run a sandboxed session's checks in its sandbox.
    QStringList sandboxArgs;
    qint64 createdAtMs = 0;
    int lastCols = 80;
    int lastRows = 24;
    int lastPixelWidth = 0;
    int lastPixelHeight = 0;
    bool exited = false;
    int exitCode = -1;
    qint64 exitedAtMs = 0;
    quint64 totalOutputBytes = 0;
    qint64 lastUserInputMs = 0;
    // When the pane last printed anything (agent mail waits for its paste
    // to show before it presses Enter).
    qint64 lastOutputMs = 0;
    // What the pane's input box may hold that nobody sent, from the keys sent
    // there: the person typed without Enter, or Cortland's mail went
    // unconfirmed. Mail waits rather than land on it (daemontasks.cpp).
    agentmail::InputBox inputBox;
    // The last mail Cortland typed there, while it may still be in the box
    // (InputBox::onlyMail): a later question may send it, then follow it.
    struct Leftover {
        bool question = false;  // a lead's question: stale at worst, so any mail may send it
        bool tried = false;     // Enter was pressed for it again, and nothing came of it
        quint64 outputAt = 0;   // the pane's output bytes before it was typed
    } leftover;
    bool mailHeld = false;  // its mail waits on that text, as windows were told
    // Keys on their way to the pane, before the agent's state hears of them.
    // Returns whether any was pressed (InputBox::feed).
    bool feedInputBox(const QByteArray& bytes);
    pid_t initialPid = 0;

    explicit DaemonSession(qsizetype replayCap);
    ~DaemonSession();

    bool hasAttachments() const { return !attachments.isEmpty(); }
    PtyAttachment* findAttachment(DaemonClient* client);
    const PtyAttachment* findAttachmentConst(DaemonClient* client) const;
    PtyAttachment* findAttachmentByWindow(const QString& windowToken);
    const PtyAttachment* findAttachmentByWindowConst(const QString& windowToken) const;
    bool removeAttachment(DaemonClient* client);

    QString paneId() const;
    QString tabId() const;
    QString tabTitle() const;
    QString name() const;
    QString currentCwd() const;
    QString repoRoot() const;
    bool isWorker() const;
    QStringList launchArgv() const;  // what its pane was opened to run
    // Opened with the brief of `unit`'s fix (any unit's, without one), by argv
    // or by a command line, as from the phone.
    bool startedFix(const QString& unit = {}) const;
    bool acceptsMessages() const;
    // A program is running and the agent detector says it is an agent (any
    // state but idle): the only kind of pane mail is typed into.
    bool runsAgent() const;
    // An agent is in the pane, whether or not mail can go to it now: also at
    // its first prompt, before a hook reports, or at a question.
    bool holdsAgent() const;
    bool isSandboxed() const;
    bool sandboxAllowNetwork() const;
    // The only hosts it can reach; nullopt when it isn't limited to any, or is offline.
    std::optional<QStringList> sandboxHosts() const;
    // Starts `proxy` if the session is limited to listed hosts (its meta says
    // so, and where). False when that fails: don't start it then.
    bool openProxy(QString* error);
    // Once nothing in the sandbox runs any more; not when handing it over.
    void closeProxy();
    QString sandboxRoot() const;
    QString proofDir() const;  // the proof folder it was started with (proofdir.h)
    bool sandboxGitConfigProtected() const;
    QJsonObject agentStateJson() const;
    void applyAgentStateJson(const QJsonObject& obj);
};

class DaemonServer : public QObject {
    Q_OBJECT
public:
    explicit DaemonServer(const QString& socketPath = {}, int idleTimeoutMs = kDefaultIdleTimeoutMs,
                          qsizetype defaultReplayCapacity = kDefaultReplayCapacity,
                          int exitedRetentionMs = kDefaultExitedRetentionMs,
                          int maxRetainedExited = kMaxRetainedExitedSessions, QObject* parent = nullptr,
                          const QString& controlSocketPath = {}, const QString& configPath = {},
                          bool remoteManaged = false);
    ~DaemonServer() override;

    bool listen();
    // Connects to an existing v2+ cortlandd at m_socketPath, takes over all of
    // its sessions over SCM_RIGHTS, waits for it to release the socket, then
    // binds m_socketPath and serves the adopted sessions. If no daemon is
    // listening at m_socketPath, falls through to listen(). Returns false if
    // takeover fails (e.g. a protocol error).
    bool takeoverAndListen();
    bool takeoverNoOp() const { return m_takeoverNoOp; }
    void close();
    QString socketPath() const { return m_socketPath; }
    QString controlSocketPath() const { return m_controlSocketPath; }
    QString sandboxControlSocketPath() const { return m_sandboxControlSocketPath; }
    bool ownsControlSocket() const { return m_controlServer != nullptr; }
    bool hasAttachedWindow() const;
    int attachedWindowCount() const { return int(m_windows.size()); }
    ApprovalDesk* approvalDesk() const { return m_approvalDesk; }
    QString buildId() const { return m_buildId; }
    QString lastError() const { return m_lastError; }
    int sessionCount() const { return int(m_sessions.size()); }
    int clientCount() const { return int(m_clients.size()); }

    // For unit tests: override the protocol version, build id, or simulate a
    // Step-1 v2 daemon that does not recognize WindowAttach, or a Step-3a
    // daemon without Step-3b fs capabilities.
    void setProtocolVersionForTest(uint32_t version) { m_protocolVersion = version; }
    void setBuildIdForTest(const QString& id) { m_buildId = id; }
    void setRejectWindowAttachForTest(bool on) { m_rejectWindowAttach = on; }
    void setDisableFsCapabilitiesForTest(bool on) { m_disableFsCapabilities = on; }
    void setDisableTakeoverForTest(bool on) { m_disableTakeover = on; }
    QJsonObject checksForTest(const QString& paneId) const { return m_checks.value(paneId); }
    const queue::CheckGate& checkGateForTest() const { return m_gate; }
    QJsonObject riskForTest(const QString& sessionId) const;
    void tidyProofFilesForTest() { tidyProofFiles(); }
    int riskScansForTest() const { return m_riskScans; }
    int taskFileWritesForTest() const { return m_taskFileWrites; }
    // Event subscribers whose connection is still open.
    int liveEventSubscribersForTest() const;
    // The queue's worktree snapshots (a review's start, a verdict's check)
    // take this long more; and how many a review's start has taken.
    void setQueueSnapDelayForTest(int ms) { m_queueSnapDelayMs = ms; }
    // How long agent mail waits on the person before the Queue hears, and
    // on the agent to start its turn after Enter (daemontasks.cpp).
    void setMailWaitsForTest(int humanMs, int confirmMs) {
        m_mailHumanMs = humanMs;
        m_mailConfirmMs = confirmMs;
    }
    // Mail for a queue item, as its lead's answer or Send back types it.
    void deliverMailForTest(const QString& paneId, const QString& envelope, const QString& root, const QString& item,
                            const QString& kind, const QString& stamp = {}) {
        deliverMail(paneId, envelope, {root, item, kind, stamp});
    }
    // The pane's agent reports `token`, by a clock that says `at`.
    void agentTokenAtForTest(const QString& paneId, const QString& token, const QDateTime& at);
    int queueReviewSnapsForTest() const { return m_queueReviewSnaps; }
    // As if a pane were opening the queue tab `tab` (queueTabKey) of root's
    // queue (on), or had opened it (off).
    void setQueueOpeningTabForTest(const QString& root, const QString& tab, bool on) {
        if (on) m_queues[root].openingTabs.insert(tab);
        else queueTabOpened(root, tab, QString());
    }
    // Runs on the event loop once an item is claimed, before its launch looks
    // again at what it was picked on (queueStart).
    void setQueueLaunchHookForTest(std::function<void(const QString& item)> hook) { m_queueLaunchHook = std::move(hook); }
    // How long an integration operation waits for its branch.
    void setRefWaitForTest(qint64 ms) { m_refGate.setMaxWaitMs(ms); }
    // How long Open PR's and Update PR's pushes may take (0: kGitPushTimeoutMs).
    void setQueuePushTimeoutForTest(int ms) { m_queuePushTimeoutMs = ms; }
    void insertTaskForTest(const taskboard::Task& task) { m_tasks.insert(task.id, task); }
    bool paneLiveForTest(const QString& paneId) const {
        const DaemonSession* s = findSessionByPaneId(paneId);
        return s && !s->exited;
    }
    // A pane's kept screen (DaemonSession::promptScreen): whether there is
    // one, and the bytes fed to it so far.
    QPair<bool, quint64> promptScreenForTest(const QString& paneId) const {
        const DaemonSession* s = findSessionByPaneId(paneId);
        return s ? qMakePair(s->promptScreen.active(), s->promptScreen.bytesFed()) : qMakePair(false, quint64(0));
    }
    // Writes every task file with unsaved log entries now (done, eviction,
    // handoff, shutdown).
    void flushDirtyTasks();
    // Runs inside takeoverAndListen() right after the old daemon acknowledged
    // HandoffCommit, before the new one owns the socket path.
    void setAfterHandoffCommitHookForTest(std::function<void()> hook) { m_afterCommitHook = std::move(hook); }
    bool isListening() const { return m_listenFd >= 0; }
    // Step 4b test hooks: a session's effective PTY size and its size owner.
    QPair<int, int> sessionPtySizeForTest(const QString& sessionId) const {
        const DaemonSession* s = m_sessions.value(sessionId, nullptr);
        return s ? qMakePair(s->lastCols, s->lastRows) : qMakePair(0, 0);
    }
    QString sessionSizeOwnerForTest(const QString& sessionId) const {
        const DaemonSession* s = m_sessions.value(sessionId, nullptr);
        return s ? s->sizeOwnerWindowToken : QString();
    }
    // How many git or gh processes the queue (daemonqueue.cpp) has run on the
    // event loop's thread since the daemon process started: always 0, since
    // its PTYs and sockets would stall meanwhile.
    static int queueGitOnMainThreadForTest();
    // How many git processes the queue has run with this subcommand
    // (rev-list, for-each-ref, …) since the daemon process started.
    static int queueGitRunsForTest(const QString& subcommand);
    // Open PRs are asked about sooner than usual: every wait times `pace`. 0:
    // nobody follows them, so only what a test asks for happens.
    void setPrPaceForTest(double pace);
    // When `root`'s open PRs are asked about next (0: never, as none is open).
    qint64 prWatchDueForTest(const QString& root) const { return m_prWatch.value(root).nextMs; }
    // How many times queue_overview's part for `root` was read from its files.
    int queueOverviewReadsForTest(const QString& root) const;
    // How long each gh run may take (0: as usual).
    static void setQueueGhTimeoutForTest(int ms);

signals:
    void idleTimeout();
    void handoffComplete();

private:
    void onAccept();
    bool finishListen(int fd);
    void retryListenLater();
    void onFrame(DaemonClient* client, Frame frame);
    void onClientDisconnected(DaemonClient* client);
    void handleHello(DaemonClient* client, const QByteArray& payload);
    void handleSpawn(DaemonClient* client, const QByteArray& payload);
    void handleAttach(DaemonClient* client, const QByteArray& payload);
    void handleInput(DaemonClient* client, const QByteArray& payload);
    void handleResize(DaemonClient* client, const QByteArray& payload);
    void handleKill(DaemonClient* client, const QByteArray& payload);
    void handleKillAll(DaemonClient* client);
    void handleList(DaemonClient* client);
    void handleHandoffRequest(DaemonClient* client, const QByteArray& payload);
    void onSessionOutput(const QString& sessionId, const QByteArray& data);
    void onSessionExited(const QString& sessionId, int exitCode);
    void destroySession(const QString& sessionId, bool terminateProcess);
    void detachPtyClient(DaemonClient* client);
    void promoteSizeOwner(DaemonSession* session, const QString& windowToken, DaemonClient* fallbackClient = nullptr,
                          bool forceApply = false);
    void fallbackSizeOwner(DaemonSession* session);
    void scheduleHandoffSizeOwnerFallback(const QString& sessionId);
    void pushSessionSize(const DaemonSession* session, bool force = false);
    void pushWindowList();
    QJsonArray windowsListJson() const;
    QString windowLabelForToken(const QString& token) const;
    WindowAttachment* findWindowByClient(DaemonClient* client);
    WindowAttachment* findWindowByToken(const QString& token);
    const WindowAttachment* findWindowByTokenConst(const QString& token) const;
    DaemonClient* activeWindowClient(bool preferLocal = false) const;
    DaemonClient* localWindowClient() const;
    DaemonClient* windowForSession(const DaemonSession* session, bool preferSizeOwner = false) const;
    QString effectiveApprovalMode() const;
    QString effectiveSandboxApprovalMode() const;
    void pruneExitedSessions();
    // Marks this daemon's panes' proof folders as in use, then deletes old ones.
    void tidyProofDirs();
    // Puts what a sandboxed pane's agents wrote where they are looked for outside.
    void publishConversations(const DaemonSession* s, bool closing);
    // Has the agy conversations of a workspace's sandboxes shown outside again
    // once the last has ended, which takes a moment after its pane's.
    void showAgyConversations(const QString& root, const QString& paneId, int tries = 5);
    // The same for proofs' own files (prooffiles.h): those of the ones that
    // can still be opened stay.
    void tidyProofFiles();
    void scheduleExitedPrune();
    void updateIdleTimer();
    QString generateSessionId() const;

    // Control socket, agent state, approvals, and window sync (daemoncontrol.cpp).
    void initStateSubsystem();
    bool startControlSockets();
    void stopControlSockets();
    void applyConfig();
    void applyRemoteApprovalMode(const QString& mode, const QString& sandboxMode);
    void connectSessionAgent(DaemonSession* session);
    void onSessionAgentStateChanged(const QString& sessionId);
    void handleWindowAttach(DaemonClient* client, const QByteArray& payload);
    void handleWindowUpdate(DaemonClient* client, const QByteArray& payload);
    void handleForwardResponse(DaemonClient* client, const QByteArray& payload);
    void handleControlRequest(IpcConnection* conn, const QByteArray& line);
    void forwardToWindow(IpcConnection* conn, const QJsonObject& request, const QString& callerPane,
                         std::function<void(const QJsonObject&)> onResponse = {},
                         DaemonClient* targetWindow = nullptr);
    // windowClosed: they fail because their window went (window_closed), as
    // failPendingForwardsForWindow's always do.
    void failPendingForwards(const QString& error, bool noWindow, bool windowClosed = false);
    void failPendingForwardsForWindow(const QString& windowToken, const QString& error, bool noWindow);
    void pushStateEvent(const QJsonObject& event);
    void pushApprovalsChanged();
    void pushApprovalModeEvent(const QString& changedBy, bool force, DaemonClient* except = nullptr);
    void pushStateEventExcept(const QJsonObject& event, DaemonClient* except);
    // Adds refused_hosts (Sandbox::describeRefused, as config.toml is now) and
    // refused_dropped to `to`, when the session's sandbox refused any.
    void addRefusedHosts(const DaemonSession* s, QJsonObject& to) const;
    QJsonArray describeRefused(const RefusedHosts& refused, const QStringList& paneHosts, const QString& workspace,
                               const QString& gitCommonDir) const;
    // To the windows, soon: a program that keeps trying makes one event of many.
    void refusedHostsChanged(const QString& sessionId);
    QSet<QString> m_refusedToPush;
    // A queue worker's hooks said what it does now, or stopped saying: keeps
    // the tests it ran for its item's timeline, and tells the windows
    // {kind: "queue_activity", root, id, doing}, at most every 200 ms.
    void noteActivity(DaemonSession* s, const QList<agentactivity::Tracker::TestRun>& tests);
    // The queue item it works on, and its queue's root; empty for any other.
    QString workedItem(const DaemonSession* s, QString* root) const;
    // What it does, as the windows are told: its own checks while they run.
    QJsonObject doingNow(const DaemonSession* s) const;
    void pushDoing(const QString& sid, const QString& root, const QString& id);
    // What the agent of a fix (docs/queue.md, "Fix with an agent") is at:
    // {state: "working", text, since}, {state: "waiting", since, ended? (its
    // turn is over; else it asked something)}, or {state: "unknown"} when no
    // hook has said. {} once its program ended. Never the command.
    QJsonObject fixAgentNow(const DaemonSession* s) const;
    // Something of this session changed: the windows hear what every agent is
    // doing (agentWorkSoon) and, if it's a fix's, {kind: "queue_activity", root,
    // unit, agent}, as noteActivity's do.
    void agentChanged(const DaemonSession* s);
    void pushFix(const QString& root, const QString& unit);
    QSet<QString> m_fixesToPush;               // root and unit
    QHash<QString, QJsonObject> m_fixPushed;   // by those, what the windows have
    // Its own checks, running or waiting for a slot, as {text, since}; {} for none.
    QJsonObject ownChecksNow(const DaemonSession* s) const;
    // What any pane's agent is doing, {text, since}: {} once its turn ended, it
    // needs the person or it doesn't say. Never the command.
    QJsonObject agentDoing(const DaemonSession* s) const;
    // What the Agents panel and the tooltips say of a pane's agent (docs/cortlandd.md,
    // `agent_work`): {doing?, for? {as, id, title?, more?}, worker?}. `worker` is
    // a lead's worker's `doing`, once the lead's own turn is over.
    QJsonObject agentWork(const DaemonSession* s) const;
    // Tells the windows, within 200 ms, of the panes whose agentWork changed.
    void agentWorkSoon();
    bool m_agentWorkDue = false;
    QHash<QString, QJsonObject> m_agentWorkTold;  // by pane, what the windows have
    // By item, what the queue's workers are doing.
    QHash<QString, QJsonObject> queueDoing(const QString& root) const;
    QSet<QString> m_activityToPush;
    // The full tasks snapshot (as on attach); used when several tasks change.
    void pushTasksState();
    // Only what changed: one task (or the id of one dropped from memory),
    // plus parentOf. Either may be omitted for a parentOf-only change.
    void pushTaskChange(const taskboard::Task* changed, const QString& removedId = {});
    // A done task whose workers' panes are all gone leaves memory; its file
    // stays on disk. Runs from the event loop, never under a caller's Task&.
    void scheduleTaskEviction(const QString& taskId);
    void evictTaskIfFinished(const QString& taskId);
    // A pane is gone for good: forget it in parentOf and its child events.
    void forgetPaneTaskState(const QString& paneId);
    // Keeps the finished proof of `s`, closing (keptproof.h), and tells the
    // windows.
    void keepProofOf(const DaemonSession* s);
    void pushKeptProofs();
    // Done tasks evicted from m_tasks (newest last, at most
    // kMaxEvictedTasks), so asking about one says it is done, not missing.
    struct EvictedTask {
        QString id;
        QString file;
        QString leadPane;
        QStringList workerIds;
        QStringList workerPanes;
    };
    // The evicted task named by a task id, a worker id or a worker pane id.
    const EvictedTask* evictedTask(const QString& idOrPane) const;
    // Replies for a request about an evicted task: status answers with the
    // task from its file; anything else says it is already done.
    void replyEvictedTask(IpcConnection* conn, const QString& action, const EvictedTask& t) const;
    QJsonObject buildStateSnapshot() const;
    void broadcastIpcEvent(const QJsonObject& event);
    // Whether this window is the one whose word on the session's finished
    // commands counts (several may show it).
    bool reportsCommands(const DaemonSession* session, const QString& windowToken) const;
    void handleEventsSubscribe(IpcConnection* conn, const QJsonObject& request, const QString& callerPane);
    void handleWaitAgentStatus(IpcConnection* conn, DaemonSession* session, const QString& status, int timeoutMs);
    void resolveStatusWaiters(const QString& sessionId, const QString& newState, bool closed);
    DaemonSession* findSessionByPaneId(const QString& paneId) const;
    QList<DaemonSession*> orderedSessions() const;
    QString callerPaneForConnection(IpcConnection* conn) const;
    bool mayDrive(IpcConnection* conn, const DaemonSession* target, const DaemonSession* caller) const;
    bool maySee(IpcConnection* conn, const DaemonSession* target, const DaemonSession* caller) const;
    QJsonObject sessionPaneInfo(const DaemonSession* s) const;
    QJsonObject sessionAgentListItem(const DaemonSession* s, const QDateTime& now) const;

    // Step 2b: tasks, agent mail, worktrees, headless spawn, pane_read, wait_output (daemontasks.cpp).
    QList<panenames::Pane> paneDirectory(IpcConnection* conn, const DaemonSession* caller) const;
    QString shortIdOf(const QString& paneId) const;
    // Why `raw` can't be the name of `s`, as the window's Automation::giveName
    // decides it, or empty with `name` set to what will be stored.
    QString renameError(const DaemonSession* s, const QString& raw, QString* name) const;
    // Clears `name` from the sessions that don't hold it (exited, or
    // `replaces`), once another pane has taken it over (panenames::staleHolders).
    void releaseName(const QString& name, const QString& replaces, const QString& keepId);
    QString senderLabel(const QString& paneId) const;
    taskboard::Task* taskOfWorker(const QString& paneId, taskboard::Worker** worker = nullptr);
    const taskboard::Task* taskOfWorkerConst(const QString& paneId, const taskboard::Worker** worker = nullptr) const;
    // Whether `caller` is an agent's pane (an agent running, or a task's
    // worker) other than `target`, and `target` a queue item's reviewer
    // (taskboard::isQueueReviewer): then it may not type into or message it.
    bool agentDrivesQueueReviewer(const DaemonSession* caller, const DaemonSession* target) const;
    void logToTask(taskboard::Task& task, const QString& from, const QString& to, const QString& kind,
                   const QString& text);
    void saveTask(const taskboard::Task& task);
    void markTaskDirty(const taskboard::Task& task);
    void writeTaskFile(const taskboard::Task& task);
    QJsonObject taskJson(const taskboard::Task& task) const;
    QString closeBlocker(const taskboard::Worker& worker) const;
    // Agent mail (daemontasks.cpp, "Agent mail outbox"). `tag` ties it to a
    // queue item, so the Queue shows mail Cortland couldn't confirm.
    struct MailTag {
        QString root;   // the queue's repository
        QString item;   // its item id
        QString kind;   // question, verdict, answer, feedback, proposal
        QString stamp;  // a question's or verdict's lead_asked: a newer ask makes it stale
        // The lead's to answer: a worker's question or a review's verdict. The
        // mail code says "question" for both.
        bool toLead() const { return kind == QLatin1String("question") || kind == QLatin1String("verdict"); }
    };
    // `event`: what it says as a wait_children event, when a worker's news for
    // its lead (tellLead).
    void deliverMail(const QString& paneId, const QString& envelope, const MailTag& tag = {},
                     const QJsonObject& event = {});
    void flushOutbox(const QString& paneId);
    // An agent's report that a prompt was submitted: what confirms mail typed
    // while it counted as working already (OutMail::whileWaiting).
    void mailTurnBegan(const DaemonSession* s, const QJsonObject& activity);
    struct OutMail;
    // The pane as its outbox (not empty) finds it now; `own`: all its input box
    // holds is Cortland's earlier mail, which Enter may send.
    agentmail::MailGate mailGate(const DaemonSession* s, const QList<OutMail>& box, qint64 nowMs, bool* own = nullptr) const;
    // Why the last message for the pane waits (mailHold's words), for its
    // sender. Empty: it has gone or only waits its turn, or no agent runs there.
    QString lastMailWaits(const QString& paneId) const;
    // Whether the pane's mail waits on text nobody sent there: windows hear of
    // a change (`mail_held`) and show a notice in the pane.
    void updateMailHeld(const QString& paneId);
    void setMailHeld(DaemonSession* s, bool held);
    // Held: never typed, it waits on the person. Released: it no longer
    // does (it waits on the agent). Delivering: it's being typed now.
    enum class MailOutcome { Confirmed, Unconfirmed, Held, Released, Delivering };
    void mailOutcome(const QString& paneId, const MailTag& tag, MailOutcome outcome, const QString& why);
    bool mailStillWanted(const QString& paneId, const MailTag& tag) const;
    void scheduleFlush(const QString& paneId, int ms);
    // Keys for a pane's input box (DaemonSession::feedInputBox). When they
    // send or clear mail Cortland couldn't confirm, whatever they type after
    // it, the Queue's notes about that mail go too.
    bool feedInputBox(DaemonSession* s, const QByteArray& bytes);
    // `paneId`'s box has none of Cortland's mail any more: clears the notes that mail may sit
    // unsent there (`questionsOnly`: a lead's questions', not other mail's).
    void mailBoxEmptied(const QString& paneId, bool questionsOnly = false);
    // A queue worker's pane: its item, for mail to it (empty: not one).
    MailTag workerMailTag(const QString& paneId, const QString& kind);
    bool tellLead(const QString& childId, const QString& lead, const QString& from, const QString& text,
                  const QString& taskId, QJsonObject event, const MailTag& tag = {});
    IpcConnection* takeChildWaiter(const QString& lead);
    void keepChildEvent(const QString& lead, const QJsonObject& event);
    QList<QJsonObject> takeChildEvents(const QString& lead);
    void onWorkerSessionExited(DaemonSession* session, int exitCode);
    void handleTask(IpcConnection* conn, const QString& action, const QJsonObject& r, const QString& paneId,
                    const QString& callerPane, const DaemonSession* callerSession);
    void handlePaneMessage(IpcConnection* conn, const QJsonObject& r, const QString& paneId, const QString& callerPane,
                           const DaemonSession* callerSession);
    void handleWaitChildren(IpcConnection* conn, const QJsonObject& r, const QString& paneId, const QString& callerPane,
                            const DaemonSession* callerSession);
    void handleSplitOrSpawn(IpcConnection* conn, const QJsonObject& r, const QString& paneId, const QString& workerKey,
                            const QString& callerPane, const DaemonSession* callerSession);
    // A queue worker's start (pane_split's sandbox_trust and sandbox_ro).
    struct SpawnExtras {
        bool trustWorkspace;  // no initializers: `= {}` below value-initializes (false)
        QStringList extraRo;
        QStringList extraRw;
    };
    DaemonSession* spawnHeadlessSession(const QString& paneId, const QString& cwd, const QStringList& argv,
                                        const QString& name, const QStringList& extraEnv, bool sandboxed,
                                        bool sandboxAllowNetwork, const QVariantMap& sandboxConfine,
                                        const QString& worktreeBranch, QString* error,
                                        const SpawnExtras& extras = {});
    void reloadOpenTasksFromSessions();
    // A proof that arrived (task_proof): stored on the worker or the pane,
    // and its "command" parts started (VerifyModel::runProofCommands); the
    // reply's {stored, task, commands, skipped, maxCommands}.
    QJsonObject takeProof(const QString& caller, proof::Proof p, const QJsonObject& request);
    // Their results, onto the caller's proof if it's still the one sent at `atMs`.
    // `shots`: a screenshot parts' (applyShots), not commands'.
    void proofRan(const QString& caller, qint64 atMs, const QList<proof::Ran>& results, bool shots = false);
    // Its commands wait for the checkout's checks, or start (proof::setWaiting).
    void proofWaiting(const QString& caller, qint64 atMs, bool waiting);
    // A pane a window shows has its checks run there, so its proof commands
    // run there too, or they'd collide (VerifyModel keeps the two apart): the
    // window it's forwarded to (proof_run), or null to run them here.
    DaemonClient* proofWindow(const DaemonSession* s) const;
    // A task loaded after cortlandd started: proof parts left running by the
    // cortlandd before it never finish, so they're marked not run
    // (proof::abandonRuns), unless this one is running them.
    // True when it marked some, and the task file is to be written again.
    bool abandonProofRuns(taskboard::Task& t);
    // Proof (src/proof.h): looks at the files a task's worker changed, stores
    // them on it, and, with `mayAsk`, asks it once for proof when it changed
    // some and sent none.
    void lookAtWorkerFiles(const QString& paneId, bool mayAsk);
    void handleWorktree(IpcConnection* conn, const QString& action, const QJsonObject& r, const QString& callerPane,
                        const DaemonSession* callerSession);
    void handlePaneRead(IpcConnection* conn, const QJsonObject& r, const QString& paneId, const QString& callerPane,
                        const DaemonSession* callerSession);
    // pane_read of a pane that isn't running, named by id or name: its kept
    // session, else whichever window still shows it. `notFound` when none does.
    void readExitedPane(IpcConnection* conn, QJsonObject r, const QString& target, const QString& callerPane,
                        const DaemonSession* callerSession, const QString& notFound);
    void handleWaitOutput(IpcConnection* conn, const QJsonObject& r, const QString& paneId, const QString& callerPane,
                          const DaemonSession* callerSession);
    void checkOutputWaiters(const QString& sessionId, const QByteArray& chunk);
    void resolveOutputWaitersOnClose(const QString& sessionId);
    void failAllWaiters(const QString& error);
    QJsonObject serializeTasksSnapshot() const;
    QJsonObject serializeHandoffState() const;
    void applyHandoffState(const QJsonObject& state, bool onlyIfEmpty = false);
    // The split layout of a window's tab, so sessions that shared a tab reopen
    // in one tab ("tab_layout" WindowUpdate, SessionList.tabLayouts,
    // HandoffState.tabLayouts). `layout`: {tree, activePane, title,
    // sessions: {paneId: sessionId}}; an empty one forgets the tab. Sessions
    // the daemon doesn't have are dropped, and a session belongs to one tab:
    // the last one to list it. `atMs` keeps a handed-off layout's age.
    void setTabLayout(const QString& tabId, const QJsonObject& layout, qint64 atMs = 0);
    void forgetSessionInTabLayouts(const QString& sessionId);
    QJsonArray tabLayoutsJson() const;

    // The queue's runner (docs/queue.md, daemonqueue.cpp): one per repository,
    // off until queue_start, only with [queue] enabled. Cortland leads each
    // item's task: its leadPane is "queue:<repo root>", and what a worker
    // sends its lead comes here instead of into a pane.
    struct QueueRunner {
        QString root;
        bool on = false;
        // Each stack (and each item in none) has a tab of its own, by
        // queueTabKey. A worker's pane is opening that tab; the next panes
        // for it wait so they split beside it (tabWaiters).
        QSet<QString> openingTabs;
        QHash<QString, QList<std::function<void()>>> tabWaiters;
        QString why;  // why nothing is starting, for queue_status
        QString paused;  // why the runner paused itself (a usage limit); you resume it
        bool ticking = false;
        bool tickAgain = false;
        QSet<QString> starting;  // items being started (worktree, task, pane)
        QSet<QString> checking;  // items whose checks are running (or waiting for their permit)
        // Each checking item's current checks: a generation, and the report
        // they're for. A result from older checks is dropped, never published.
        struct CheckRun {
            quint64 generation = 0;
            QString reported;
            QString trigger;  // "recheck", "update", or empty (a report)
        };
        QHash<QString, CheckRun> checkRuns;
        quint64 checkGeneration = 0;
        bool restored = false;  // runner.json was read (queueRestoreRunner)
        bool checksRecovered = false;  // items left checking by an earlier cortlandd were picked up
        // Checking items whose failures are being compared with their pinned
        // base (queueCompareWithBase): the checks' generation, the base's
        // disposable worktree and the worker's pane it runs as.
        struct Baseline {
            quint64 generation = 0;
            QString dir;
            QString pane;
        };
        QHash<QString, Baseline> baselines;
        // Merge checks under way (daemoncandidate.cpp), by stack or loose
        // item: the disposable worktree, the two commits, and who waits.
        struct Candidate {
            QString dir;
            QString head;
            QString target;
            QList<std::function<void(const QJsonObject& resp)>> waiters;
            // Once its checks start (after the heavy-check wait): when, and
            // the command running, its 1-based place and how many there are.
            QString started;
            QString step;
            int stepIndex = 0;
            int steps = 0;
            // That command's last line of output, as last sent (at most
            // once a second: `throttle`).
            QString line;
            std::shared_ptr<verify::LineThrottle> throttle;
        };
        QHash<QString, Candidate> candidates;
        QSet<QString> committing;  // items whose report is being checked for uncommitted changes
        // Items being updated onto their base branch (queue_update_base), and
        // why each item's next checks run when it isn't a report ("recheck",
        // "update"), kept on their attempt as `trigger`.
        QSet<QString> updating;
        QHash<QString, QString> checkTrigger;
        // Checking items whose checks couldn't start because no window was
        // open to run them, and their trigger: they start once one attaches
        // (queueRunHeldChecks).
        QHash<QString, QString> windowWaiting;
        // Items whose review waits for a window to show its reviewer
        // (queueHoldReview); review_pending is what keeps it on disk.
        QSet<QString> reviewWaiting;
        QTimer* folderDebounce = nullptr;  // the folder watcher's (queueWatch)
        QHash<QString, QString> dropErrors;  // dropped files that couldn't be adopted: file → why
        QSet<QString> reviewNudged;  // reviewers told once that their turn ended without a verdict
        QSet<QString> reviewStarting;  // items whose review is starting (the worktree's snapshot)
        QHash<QString, int> reports;   // the worker's reports, by item: one since a snapshot makes it stale
        QSet<QString> verdicts;  // items whose verdict is being checked against that snapshot
        bool reviewsRecovered = false;  // reviews from before this cortlandd checked (queueRecoverReviews)
        bool waitsOnGit = false;  // a ready item waits on a branch only git changes: the clock looks again
        qint64 mergeTickMs = 0;  // when the clock last ticked it for items waiting on a merge (queueCheckLimits)
        qint64 prunedMs = 0;  // when [queue] retain_days last pruned its finished runs (queuePrune)
        QSet<QString> workerSeen;  // running items whose worker's session this cortlandd has seen live
        QSet<QString> workerGoing;  // items whose gone worker is being sent to review (queueWorkerGone)
        QSet<QString> resuming;     // items whose gone worker is being resumed (queueResumeItem)
        // Running items whose gone worker resumes by itself once a window is
        // open to show its pane ([queue] auto_resume), with why it's gone.
        QHash<QString, QString> resumeWaiting;
        // Workers whose turn ended without a report, by worker id: their idle
        // clock and whether they've been nudged ([queue] idle_timeout). In
        // memory only: a restart starts each clock over at the next turn.
        QHash<QString, queue::IdleClock> idle;
        // Running items whose worker's turn ended with background shells
        // still running (Claude Code's footer), by item: queue_list's "shells".
        QHash<QString, int> shells;
        // Open PR / Push to PR at work, by unit (stack or loose item): never
        // two at once for one unit, whichever window or click asks. And the
        // failure of one whose caller was gone before it ended (a window
        // gives up waiting after a minute), until the next try or accept.
        struct Publish {
            bool working = false;
            QString commit;
            QString error;
        };
        QHash<QString, Publish> publishes;
        // The leads of its items, each as last told (lead_pane),
        // by lead and conversation (queueWatchLeads).
        struct LeadSeen {
            queue::Item item;  // what queueLeadJson reads of one it leads
            QJsonObject told;
        };
        QHash<QString, LeadSeen> leads;
        // Its unfinished items with a lead (queue::ledItems), as last read
        // from its files, and whether they're being read, or must be again
        // once they are (queueReadLed).
        QJsonArray led;
        // Every unfinished item's title, read with them.
        QHash<QString, QString> titles;
        bool ledReading = false;
        bool ledAgain = false;
        // Each unit's integration status, as queue_list or queue_show last
        // read it (queueViewsRead).
        QHash<QString, QString> viewStatus;
        QSet<QString> fixStarting;  // units whose fix is being started
        QSet<QString> rerunning;  // units whose CI is being re-run (queueRerunCi)
        QSet<QString> branchUpdating;  // units whose PR's branch GitHub is asked to update (queueUpdateBranch)
    };
    // The branches with a fix started, each as last looked at. Apart from
    // m_queues: a repository that's only on the overview's list has them too.
    struct FixWatch {
        QString unit;
        queue::Item item;  // whose branch it is
        QString mark;      // its commit's
        QString pane;      // the open one of the fix's agent
        QString title;     // the unit's
    };
    struct Fixes {
        QHash<QString, FixWatch> branches;
        bool watching = false;
    };
    QHash<QString, Fixes> m_fixes;  // root → its
    // The unit's integration view (queue_list, queue_show) with `publishing`
    // or `publish_error` from that, and `fix_pane` and `fix_agent`, its fix's
    // agent's pane and what it's at (fixAgentNow).
    QJsonObject withPublish(const QString& root, QJsonObject integration) const;
    static bool isQueueLead(const QString& leadPane);
    static QString queueRootOf(const QString& leadPane);
    void handleQueue(IpcConnection* conn, const QString& action, const QJsonObject& r, const QString& callerPane,
                     const DaemonSession* callerSession);
    // `adder`: the agent's pane a queue_add comes from, which leads what it adds.
    void queueAction(IpcConnection* conn, const QString& action, const QJsonObject& r, const QString& root, bool agent,
                     const QString& adder = {}, bool restricted = false);
    // queue_add's work: the reply ({ok, result} or {ok: false, error}).
    // `dropped`: a file dropped into the folder, adopted as it says (a draft
    // unless it says ready and may be).
    // `as`: a proposal's dry run (queue_propose validates as add would and
    // creates nothing), or its Add (the agent's plan, limited as from its
    // pane, then the person's choices applied to each item by `person`).
    struct QueueAddAs {
        bool dryRun;  // no initializer: `= {}` below value-initializes (false), as SpawnExtras
        std::function<void(queue::Item&, int)> person;
    };
    QJsonObject queueAdd(const QString& root, const QJsonObject& r, bool agent, bool dropped = false,
                         const QString& adder = {}, bool restricted = false, const QueueAddAs& as = {});
    // A fix item (docs/queue.md, "Before a fix item is added"): compared with
    // what the queue and the default branch have, then queueAdd. An agent's
    // that may be known already is refused until it says why it isn't.
    void queueAddFix(IpcConnection* conn, const QJsonObject& r, const QString& root, bool agent, const QString& adder,
                     bool restricted);
    // Proposed plans (docs/queue.md, "Proposed plans"): queue_propose from an
    // agent's pane, and the person's Add, Change and Discard from the panel.
    void queueProposal(IpcConnection* conn, const QString& action, const QJsonObject& r, const QString& root,
                       bool agent, const QString& adder, bool restricted);
    // A proposal's preview for queue_list: queue::proposalPreview plus
    // whether its pane is still open (Change), on the main thread.
    QJsonObject queueProposalLive(QJsonObject preview) const;
    // The folder watcher (phase 3): watches root's queue folder and its item
    // files; a change adopts dropped files (an id, a rename, draft) and tells
    // the windows ({kind: "queue", root, renamed?}) so their panels refresh.
    void queueWatch(const QString& root);
    // [queue] retain_days: removes finished runs older than that from the
    // folder (queue::pruneQueue; never a branch), at most once per
    // kQueuePruneEveryMs per repository. From queueWatch.
    void queuePrune(const QString& root);
    static constexpr qint64 kMergeTickEveryMs = 10 * 1000;  // how often a merge or pull is looked for (queueCheckLimits)
    static constexpr qint64 kQueuePruneEveryMs = 60 * 60 * 1000;
    // How long the queue folder settles before queueFolderChanged, and how
    // long while a dropped file's item can't be saved (a full disk).
    static constexpr int kQueueFolderDebounceMs = 250;
    static constexpr int kQueueSaveRetryMs = 5000;
    void queueFolderChanged(const QString& root);
    // `needs`: an item that just came to need you ({id, title, kind, reason,
    // pane}), for the window's desktop notification.
    void queueChanged(const QString& root, const QJsonArray& renamed = {}, const QJsonObject& needs = {});
    // Integration views were read: queueChanged when git now finds a unit
    // merged that was last read as something else.
    void queueViewsRead(const QString& root, const QJsonArray& views);
    // The integration view's lookups (daemonqueue_integration.cpp): what
    // origin and GitHub said, kept for every repository; and a lookup of
    // what's due, in the background, a few at a time, queueChanged once it
    // tells something new.
    std::shared_ptr<daemonqueue::IntegrationCache> queueIntegrationCache();
    void queueIntegrationLookUp(const QString& root, const daemonqueue::IntegrationLookups& what);
    // Open PRs (daemonqueue_pr.cpp; docs/queue.md, "While a PR is open"):
    // asks in the background about those that are due, or (from 0 up) whose
    // answer is older than olderThanMs, records the units they merged, and
    // sets m_prClock for the next that's due. With no PR open it's off.
    void queuePrWatch(const QString& root, qint64 olderThanMs = -1);
    // The same in its turn: one repository starts at a time, the next a
    // moment later, so many of them are no burst of calls. For what the clock,
    // a window or a restart asks; what the person asks goes at once.
    void queuePrWatchSoon(const QString& root, qint64 olderThanMs = -1);
    void queuePrWatchNext();
    // Every repository's, as a window comes to the front or attaches.
    void queuePrWatchAll();
    void queuePrSchedule();
    // Watching a repository's open PRs: one round at a time, and one more
    // after it for what was asked meanwhile. Apart from m_queues: one that's
    // only on the list of those with open work has its PRs watched too.
    struct PrWatch {
        bool working = false;
        bool again = false;
        qint64 againOlderThan = -1;
        qint64 nextMs = 0;  // when the next round is due (0: no PR is open)
        bool inLine = false;  // in m_prLine, for lineOlderThan
        qint64 lineOlderThan = -1;
    };
    QHash<QString, PrWatch> m_prWatch;
    QStringList m_prLine;
    QTimer* m_prLineTimer = nullptr;
    // A unit's work is all merged: its card goes, as Close has it go.
    void queuePrMerged(const QString& root, const QString& def, const QString& unit, const QString& commit);
    // Fix with an agent (daemonqueue_fix.cpp; docs/queue.md): finds
    // what's wrong with the unit's PR (a conflict, else failed checks) and
    // answers with the worktree to open the agent in, its argv and its
    // brief; or with the pane it's open in already.
    void queueStartFix(IpcConnection* conn, const QString& root, const QString& id);
    // Re-run CI (daemonqueue_rerun.cpp; docs/queue.md, "A check GitHub
    // stopped"): asks GitHub to run the failed and cancelled jobs of the
    // unit's PR again, as you click it.
    void queueRerunCi(IpcConnection* conn, const QString& root, const QString& id);
    void queueUpdateBranch(IpcConnection* conn, const QString& root, const QString& id);
    // The open pane of the agent `unit`'s fix was started with, if any.
    QString queueFixPane(const QString& root, const QString& unit, const queue::Item& item) const;
    // A fix's commits, `from` (accepted) to `to`, accepted by you: why not, or empty.
    QString queueAcceptFix(const QString& root, const QString& id, int commits, const QString& from, const QString& to);
    // The branches with a fix started, watched for new commits, and for the
    // agent's pane opening or closing, until their card is gone; and the next
    // look at them.
    void queueWatchFixes(const QString& root);
    static QHash<QString, FixWatch> queueFixesStarted(const QString& qdir, const QList<queue::Item>& items);  // from its files alone
    // Watches these, as they are now; whether one that was watched has moved.
    bool queueKeepFixes(const QString& root, QHash<QString, FixWatch> fixes);
    void queueFixWatchNext(const QString& root);
    static constexpr int kQueueFixWatchMs = 2000;
    QTimer* m_prClock = nullptr;
    // `kind` and `reason` override the item's (a review's: "review" and the
    // verdict).
    void queueNeedsYou(const QString& root, const queue::Item& item, const QString& paneId, const QString& kind = {},
                       const QString& reason = {});
    // Stack ready (docs/queue.md): a stack's files as they stand (no git),
    // taken before an accept or drop; then, after it, the needs event {kind:
    // "stack_ready", …} when the stack is ready on a branch that's new (it
    // wasn't ready before, or a fix moved it) and you haven't dismissed it.
    // Both states are read when called; only the default branch (git) is
    // found off the event loop, so the event comes a moment later.
    struct QueueStackSnap {
        std::optional<queue::Stack> stack;
        QList<queue::Item> items;
    };
    QueueStackSnap queueStackSnap(const QString& root, const QString& stack);
    void queueStackReadyCheck(const QString& root, const QString& stack, const QueueStackSnap& before);
    // A loose item's Ready for PR card, likewise: the items as they stood
    // before an accept or drop of it or any fix in its chain (a fix of a fix
    // included), then the needs event {kind: "loose_ready", …} once the card
    // is ready (no fix of it open, a draft included) at a branch and commit it wasn't before and isn't dismissed:
    // Open PR, or Push to PR when its PR lacks that commit. `item` is any
    // item of the chain; nothing for one in a stack.
    void queueLooseReadyCheck(const QString& root, const QString& item, const QList<queue::Item>& before);
    // A worker's turn ended without a report: a usage limit pauses the
    // runner, no login, a sandbox denial or an API error blocks the item (never
    // silent); else its idle clock starts, and the footer's background shells go on the item.
    void queueTurnEnded(const QString& root, queue::Item& item, const QString& paneId);
    // The worker works again, reported, asked or exited: no idle clock and no
    // background shells on its item (`workerId` and `itemId`).
    void queueWorkerActive(const QString& root, const QString& workerId, const QString& itemId);
    // idle_timeout passed for a running item's idle worker: the one nudge,
    // or blocked on it. From queueCheckLimits.
    void queueCheckIdle(const QString& root, queue::Item& item, qint64 nowMs);
    // Stops a running item's worker (its process; the pane stays to read)
    // and sends the item to review with `reason`: timeout and budget_usd.
    // `timedOutAfter`: the limit a timeout stopped it at (a pause Resume carries on).
    void queueStopWorker(const QString& root, queue::Item& item, const QString& reason, const QString& timedOutAfter = {});
    // Every few seconds while items run: their timeouts, idle workers
    // (queueCheckIdle), and workers whose session is gone without an exit
    // (queueSweepGoneWorkers).
    void queueCheckLimits();
    // A running item whose worker's pane or session is gone
    // without the worker reporting (a closed pane or tab, task close, a
    // cortlandd restart) is resumed in its conversation by itself, up to
    // [queue] auto_resume times a run, once a window is open to show it.
    // Past that, without a conversation, or if the resume fails, it goes to
    // review with `why`, as an exit does. Its worktree is left as it is;
    // uncommitted changes there are named in the reason.
    void queueWorkerGone(const QString& root, const QString& id, const QString& why);
    // queueWorkerGone's end: the item to review with `reason`.
    void queueWorkerToReview(const QString& root, const QString& id, const QString& reason);
    // A window can show panes: localWindowClient or activeWindowClient.
    bool queueHasWindow() const;
    // A window attached: items waiting on one (a resume, a review, a gone reviewer)
    // go on, as the runner's starts do.
    void queueWindowAttached();
    // A reviewing item whose reviewer is gone before its verdict (it exited,
    // its pane closed, Cortland restarted): a fresh reviewer on the same
    // review, once a review and once a window is open; else (its replacement
    // gone too, or no reviewer can start) it's yours, with `verdictText`
    // and `forYou` as queueApplyVerdict takes them.
    // `yours` (what you can do about it) ends the text only when it's yours.
    void queueReviewerGone(const QString& root, queue::Item& item, const QString& verdictText, const QString& forYou,
                           const QString& yours = {});
    // The sweep for reviewers: reviewing items whose reviewer's session is
    // gone (or from before this cortlandd and not live).
    void queueSweepGoneReviewers(const QString& root);
    // The sweep: items in `root` whose worker this cortlandd saw live and is
    // gone now, started before this cortlandd (a restart), or never seen
    // within a minute of starting.
    void queueSweepGoneWorkers(const QString& root);
    // destroySession's hook: `paneId`'s session went without an exit event.
    void queueWorkerSessionGone(const QString& paneId);
    // A pane asked to draft an answer closed (or its program ended) without one.
    void queueDrafterGone(const QString& paneId);
    // A worker's cost from its telemetry: budget_usd.
    void queueWorkerCost(const QString& paneId, double costUsd);
    QTimer* m_queueClock = nullptr;
    QTimer* m_queueLeadWatch = nullptr;  // queueWatchLeads
    QTimer* m_newLeadWatch = nullptr;    // queueLookAtNewLeads
    QJsonArray m_queueLedTold;           // queuePushLed
    QTimer* m_queueLook = nullptr;       // queueLookForQueues
    QSet<QString> m_queueLooked;         // the directories it looked in
    QFileSystemWatcher* m_queueWatcher = nullptr;
    // Mail and events for a queue lead; true when `childId` reports to one.
    bool queueWorkerEvent(const QString& childId, const QJsonObject& event);
    // A message reached a worker pane: a blocked item's answer.
    void queueMessaged(const QString& paneId);
    void queueTick(const QString& root);
    void queueConfigChanged();
    // `deps`: the items it's after, as it was picked on them. Looked at again
    // before its branch is made and before its pane opens; moved, it isn't
    // started and the runner picks again.
    void queueStart(const QString& root, const queue::Item& item, const queue::Base& base, const QString& branch,
                    const QStringList& handoffReports, const QList<queue::Item>& deps);
    void queueRunChecks(const QString& root, const QString& id);
    // Its checks never started, for want of a window: the item stays
    // checking (and holds no slot) until one attaches.
    void queueHoldChecks(const QString& root, const QString& id);
    // A window attached: the held checks run, oldest report first, each once
    // a window has its worker's pane back. `tries` more looks, then anyway.
    void queueRunHeldChecks(int tries);
    // The checks' result for the report `reported`, taken: published, kept
    // as an attempt, and to review or back to the worker. `base`: how its
    // failures compared with the pinned base (null: nothing was compared).
    void queueSettleChecks(const QString& root, const QString& id, quint64 generation, const QString& reported,
                           const QJsonObject& resp, qint64 waitedMs, const queue::BaseComparison* base);
    // Failures the worker could fix are compared with the item's pinned base
    // first (daemonbaseline.cpp, docs/queue.md "The base"): true when that's
    // under way or done, and queueSettleChecks follows from it.
    bool queueCompareWithBase(const QString& root, const QString& id, quint64 generation, const QString& reported,
                              const QJsonObject& resp, qint64 waitedMs);
    // The item's comparison isn't wanted any more: its run stops, its
    // worktree goes.
    void queueBaselineCancel(const QString& root, const QString& id);
    // Removes a disposable base worktree (off the event loop).
    void queueBaselineRemove(const QString& root, const QString& dir);
    // Base worktrees an earlier cortlandd left: removed.
    void queueBaselineSweep(const QString& root);
    // --- Merge readiness (daemoncandidate.cpp, docs/queue.md) ---
    // queue_merge_check: the checks of `id`'s accepted commit combined with
    // its target, both as they are now; `wait`: answered once they end.
    void queueCandidateCheck(IpcConnection* conn, const QString& root, const QString& id, bool wait);
    void queueCandidateStart(const QString& root, const QString& unit, const QString& head, const QString& target,
                             const QString& targetBranch, bool sandboxed);
    // What the views say of a check under way ("checking", "waiting"; empty: none).
    void queueCandidateState(const QString& root, const QString& unit, const QString& state, const QString& reason = {});
    // The running command printed more: its last line goes to the views at
    // most once a second (a queue_merge_line event, not a whole refresh).
    void queueCandidatePrinted(const QString& root, const QString& unit, const QString& dir);
    void queueCandidateLineDue(const QString& root, const QString& unit, const QString& dir);
    void queueCandidateLine(const QString& root, const QString& unit);
    // queue_merge_output: what the running command has printed so far.
    QJsonObject queueCandidateOutput(const QString& root, const QString& unit) const;
    // Stops it: nothing is kept, and its worktree goes. False when none ran.
    bool queueCandidateCancel(const QString& root, const QString& unit, const QString& why);
    // An item was accepted, dropped or retried: its unit's check is for what was.
    void queueCandidateItemMoved(const QString& root, const queue::Item& item);
    // The checks under way, unit → worktree; and, with those as they were when
    // `view` was asked for, stops one whose commits the view no longer has.
    QHash<QString, QString> queueCandidateRuns(const QString& root) const;
    void queueCandidateViewed(const QString& root, const QHash<QString, QString>& before, const QJsonObject& view);
    void queueCandidateRemove(const QString& root, const QString& dir);
    // Worktrees an earlier cortlandd's checks left: removed.
    void queueCandidateSweep(const QString& root);
    // A worker's report: its uncommitted changes go back to it, else its checks run.
    void queueReportCommitted(const QString& root, const QString& id, const QString& task, const QString& report,
                              const QJsonObject& claims);
    // The queue tab `tab` was opened (its first pane `opened`, or none: it
    // failed): once that pane is in a window, the panes waiting on it
    // (tabWaiters) go on.
    void queueTabOpened(const QString& root, const QString& tab, const QString& opened);
    // Which queue tab an item's panes live in: its stack's ("s…"), else, for
    // an item in no stack, that of the item its fix chain starts from ("q…").
    // Two stacks, or a stack and a loose item, never share a tab.
    static QString queueTabKey(const QString& root, const queue::Item& item);
    // "Queue · <stack title>", or "Queue · <item title>" for a loose item.
    static QString queueTabTitle(const QString& root, const QString& tab);
    // A live worker pane in the queue tab `tab` to split the next pane from;
    // empty when there's none (the next pane opens the tab).
    QString queueTabPane(const QString& root, const QString& tab) const;
    // Ends an item's run: closes its pane, finishes its task, and removes the
    // worktree (`force`: even with changes; else only a clean one, noting why
    // not in the item). Saves the item.
    void queueEndRun(const QString& root, const queue::Item& run, bool removeWorktree, bool force);
    // Items started on `id`'s work go stale (it was retried or dropped).
    // `only`: just that one of them.
    void queueMarkStale(const QString& root, const QString& id, const QString& only = {});
    // Accept and send back, as you (queue_accept, queue_send_back) or the
    // reviewer (its verdict, as far as [queue] review lets it): the item is
    // saved, its task logged, and the worker's run ended or messaged. Empty
    // when done, else why not (the item is left as it was).
    // `commit` is the commit its branch has as it's accepted (resolved off
    // the event loop by the caller): kept as accepted_commit, what a PR of
    // it publishes. Empty: the branch couldn't be read, so none is kept.
    QString queueAcceptItem(const QString& root, queue::Item& item, const QString& by, const QString& text,
                            const QString& commit);
    // Why send back can't go now (not in review, or its worker has ended), if it can't.
    QString queueSendBackError(const QString& root, const queue::Item& item) const;
    // `done`, when given, hears how it went once it has: at once, or once a
    // gone worker is resumed to take the feedback (empty: sent).
    // Keeps Send back's undelivered feedback for the next try
    // (unsentFeedbackPath), and returns `why` saying so.
    QString queueKeepFeedback(const QString& root, const QString& id, const QString& text, const QString& why);
    QString queueSendBackItem(const QString& root, queue::Item& item, const QString& by, const QString& text,
                              std::function<void(const QString&)> done = {});
    // Resume (docs/queue.md, "Resume"): why `item`'s worker can't be resumed
    // now (it's live, its conversation is unknown, its worktree or task is
    // gone), else empty; and the resume itself: a new worker of its task, in
    // its role, launched with its agent's resume command in its worktree and
    // branch with the same sandbox, in the queue's tab. The item runs again
    // once its pane is open; then `feedback` (a send back's), if any, is
    // delivered from `by`. `done` hears the error, or empty once it runs.
    // `automatic` (queueWorkerGone's): a running item whose worker is gone,
    // resumed without leaving running; `gone` says why, for its prompt.
    QString queueResumeError(const QString& root, const queue::Item& item, bool automatic = false) const;
    // Move to draft (docs/queue.md, "Move to draft"): why `item`, as it is
    // now, can't go back to draft, or empty. queue::unreadyBlocker, then what
    // only this cortlandd knows: the runner starting it (its launch has won),
    // or anything of a run of it still live (checks, a review, a task).
    QString queueUnreadyError(const QString& root, const queue::Item& item) const;
    // Why `item`'s branch can't be rewritten: an item started on it, or is
    // starting after it. Empty when none.
    QString queueBuiltOnError(const QString& root, const queue::Item& item) const;
    QString queueUnreadyLiveError(const QString& root, const QString& id) const;
    // An item's task, as the queue left it: this cortlandd's, else read back
    // from its task file in `root`'s tasks folder (it started before a
    // restart) and taken in. Null when the file's missing, not that task's,
    // done, or not the queue's; `file` says where it looked.
    taskboard::Task* queueTaskOf(const QString& root, const QString& taskId, QString* file = nullptr);
    void queueResumeItem(const QString& root, const QString& id, const QString& by, const QString& feedback,
                         std::function<void(const QString&)> done, const QString& gone = {});
    // A queue worker's or reviewer's pane: its agent conversation (as the
    // lead's, from its launch argv, else its transcript) and, sandboxed, its
    // workspace, recorded on its item once known.
    void queueRecordConversation(const QString& paneId);
    // The spawn request for an item's worker in its task (queueStart, resume).
    QJsonObject queueWorkerSpawn(const QString& root, const queue::Item& item, const QString& taskId,
                                 const QStringList& argv, bool brief, const QStringList& identity) const;
    // Closes a queue pane (a worker's or reviewer's) in its window, its tab
    // too when it's the last there.
    void queueClosePane(const QString& paneId);
    // The agent review (docs/queue.md, "The reviewer"): once checks pass, a
    // reviewer worker in the item's task, beside its worker; its verdict
    // (queue_verdict, from its pane only) goes as far as [queue] review lets.
    // It snapshots the branch and worktree first (off the event loop), so a
    // verdict from a reviewer that changed them isn't acted on.
    // An item counts as reviewing from the moment its checks pass
    // (review_pending, saved with its review state), not only once its
    // reviewer spawns, so it's never yours in between.
    void queueStartReview(const QString& root, const QString& id);
    // Its reviewer couldn't start: the item is yours, saying why.
    void queueReviewerCantStart(const QString& root, queue::Item& item, const QString& why);
    // Whether the item's review can start: [queue] review isn't off, and its
    // task and worker are there.
    bool queueCanReview(const queue::Item& item) const;
    // Its review won't start after all: review_pending cleared, so it's yours.
    void queueReviewNotStarting(const QString& root, queue::Item& item);
    // Whether its review_by and review are what you approved; else no agent
    // review, its reason saying why.
    bool queueReviewTrusted(const QString& root, queue::Item& item);
    void queueSpawnReviewer(const QString& root, const QString& id, const QString& head, const QString& tree);
    // No window to show its reviewer: its review waits, still pending (so
    // not yours, and kept across restarts), until one attaches.
    void queueHoldReview(const QString& root, const queue::Item& item);
    // A pending review with no reviewer started (held, or left by the last
    // cortlandd): it starts, or waits again.
    void queueStartPendingReview(const QString& root, const QString& id);
    // The reviews that wait for a window: one just attached. As
    // queueRunHeldChecks, up to `tries` times while it puts its panes back.
    void queueRunHeldReviews(int tries);
    // A pane the queue asked a window for (a worker, reviewer, drafter or new
    // lead) carries that request's token: spawn_token in the pane_split,
    // spawnToken in its session's metadata. queueSpawnFailed: the request
    // failed, as when the window went before answering. A pane that opened all
    // the same is stopped here and now, so call it before undoing what it runs
    // on; one that opens later is closed as it opens (handleSpawn).
    void queueSpawnFailed(const QString& token);
    bool queueSpawnHasFailed(const DaemonSession& session) const;
    // A reviewer whose pane opened but whose window went before saying so:
    // its queue task doesn't have it as a worker, so it's no review's. Told by
    // its brief, for a window from before spawn tokens, and across a restart.
    bool queueStrayReviewer(const DaemonSession& session) const;
    // Closes their panes: when a reviewer's start fails, when one opens
    // later still (handleSpawn), and before another starts.
    void queueCloseStrayReviewers();
    // Weakened tests (docs/queue.md): keeps a scan on the item it's of, and
    // scans one that went to review with no agent to review it.
    void queueRecordWeakened(const QString& root, queue::Item& item, int reported, const daemonqueue::WeakenedScan& scan);
    void queueScanWeakened(const QString& root, const QString& id);
    // Reviews started before this cortlandd whose reviewer is gone become
    // the person's ("the reviewer stopped: Cortland restarted"). Once per
    // repository, from queueWatch.
    // Also a question asked of a lead before it, whose lead's pane is gone.
    void queueRecoverReviews(const QString& root);
    // A runner's on/off and why it paused itself, kept across restarts
    // (queue::RunnerState, queue::RunnerStore): written whenever they change,
    // read once per repository, from queueWatch.
    void queueSaveRunner(const QString& root);
    void queueRestoreRunner(const QString& root);
    // After a restart: the queues open queue tasks name are loaded, so
    // their timeouts and lead_timeout run before any queue action, and those
    // whose runner was on, so it goes on.
    void queueLoadTaskRoots();
    // Every repository with open work (daemonqueue_overview.cpp; docs/queue.md,
    // "Every repository"), as last read. Separate from m_queues, as being
    // here starts nothing.
    struct QueueSeen {
        bool listed = false;  // in queue::RootStore
        bool dirty = false;   // changed since it was last read
        bool reading = false;
        bool tell = false;    // the windows haven't heard of this change
        bool looking = false;
        bool lookAgain = false;
        bool looked = false;  // by this cortlandd
        bool unreadable = false;
        QJsonObject entry;    // queue::OverviewRepo's json; empty: nothing open
        QJsonObject facts;    // what git and GitHub last said (queue::overviewFact)
        QString paused;       // runner.json's
        int reads = 0;
    };
    // The list, once the queue is on: from its file, as after a restart.
    void queueOverviewLoad();
    // Something changed there: read again soon. `tell`: the windows get a
    // queue event if that changes what it has.
    void queueOverviewTouch(const QString& root, bool tell = false);
    void queueOverviewReadDue();
    void queueOverviewRead(const QString& root);
    // Accepted work, or what git or GitHub knows of it, may have moved: looks
    // again in the background, from here (no network).
    void queueOverviewLook(const QString& root);
    // After a round of asking about its PRs: their answers' times are kept,
    // so a status nobody can check later says how old it really is.
    void queueOverviewSeen(const QString& root);
    // queue_overview: answers once every change so far is read.
    void queueOverview(IpcConnection* conn);
    void queueOverviewAnswer();
    QJsonObject queueOverviewNow() const;
    struct OverviewAsk {
        QPointer<IpcConnection> conn;
        bool looked = false;  // for folders that went
    };
    QHash<QString, QueueSeen> m_overview;
    QHash<quint64, OverviewAsk> m_overviewWaiting;
    quint64 m_overviewAsks = 0;
    bool m_overviewLoaded = false;
    QTimer* m_overviewTimer = nullptr;
    // m_queueWatcher, made on first use.
    QFileSystemWatcher* queueWatcher();
    void queueVerdict(IpcConnection* conn, const QJsonObject& r, const QString& callerPane);
    // Records `verdict` (and its whole text) on the item, in its reviews
    // file and its task, closes the reviewer's pane, and acts on it.
    // `forYou`: not acted on whatever the mode, for this reason (the
    // reviewer changed the worktree, or it stopped).
    // `head`: the branch's commit as the verdict came, which an accept keeps.
    // `claims`: the reviewer's list with it (queue::parseClaims), kept in its entry.
    QJsonObject queueApplyVerdict(const QString& root, queue::Item& item, queue::Verdict verdict, const QString& text,
                                  const QString& by, const QString& forYou = QString(), const QString& head = QString(),
                                  const QJsonObject& claims = {}, const QString& said = {});
    // What the item's reviewer sends its lead: a report or question isn't a
    // verdict, an exit or a second turn without one hands it to you.
    // The host refused by its sandbox that stopped the pane's turn, just over
    // (NetworkTurn::stoppedBy); empty when none did.
    QString queueRefusedHost(const QString& paneId) const;
    // Blocks a running item whose worker one stopped, as "sandbox denied: <host>".
    bool queueStoppedByHost(const QString& root, queue::Item& item, const QString& paneId);
    void queueReviewerEvent(const QString& root, taskboard::Task& task, taskboard::Worker& reviewer,
                            const QJsonObject& event);
    // Stops the item's running (or starting) review (you acted first): its
    // pane closes, and the review's fields (reviewer, model, pending,
    // started) are cleared; one still spawning closes when its pane opens.
    void queueStopReview(const QString& root, queue::Item& item, const QString& why);
    // The lead (docs/queue.md, "The lead"): a worker's question goes to its
    // item's lead first (the planning agent's pane), else to you with why.
    // `question` is the whole question; `yours`: you have the one it replaces,
    // so it never goes to the lead.
    void queueRouteQuestion(const QString& root, queue::Item& item, const QString& workerPane, const QString& question,
                            bool yours = false);
    // Where something that's the lead's first goes: its pane, or the one its
    // conversation moved to; else why it can't be asked.
    queue::LeadPane queueLeadPane(const queue::Item& item, const QString& workerPane) const;
    // `lead_pane` (docs/protocol.md): where `item`'s questions would go now,
    // {pane, label, open, agent, moved?}. It moves nothing. Empty without a lead.
    // `starting` while a new lead takes over from that one (queue_new_lead).
    QJsonObject queueLeadJson(const QString& root, const queue::Item& item) const;
    // Looks at these leads every second (panes and processes only, no files)
    // while a window or a subscriber is there, and says the queue changed when
    // one's pane closed, its agent ended, or either came back. `items`:
    // queue::leadJson of each item with a lead, finished ones too.
    void queueWatchLeads(const QString& root, const QJsonArray& items);
    void queueCheckLeads();
    void queueStartLeadWatch();
    // Which panes lead what, in every queue loaded, for the pane headers and
    // the Agents panel (docs/cortlandd.md, `queue_leads`). Reads this queue's
    // items in the background, then tells the windows if it changed. Called
    // whenever the queue changes.
    void queueReadLed(const QString& root);
    // Each queue's led items with where their leads and workers are now;
    // those whose lead's pane is closed are left out.
    QJsonArray queueLedNow() const;
    // Tells the windows queueLedNow() when it isn't what they were last told.
    // To windows only, never the control sockets, which sandboxed panes read.
    void queuePushLed();
    // Loads the queues of the repositories open panes are in, so a lead's
    // header doesn't wait for someone to look at its queue. Soon, once for a
    // burst of new panes, and once for each directory.
    void queueLookForQueues();
    // A send back past the automatic rounds, its lead's first (docs/queue.md,
    // "A verdict for the lead"). The last verdict in its review history is
    // typed into the lead's pane (`movedTo`: the lead follows its conversation
    // there first).
    void queueAskVerdict(const QString& root, queue::Item& item, const QString& movedTo);
    // Adds to its review history what the lead did with that verdict.
    void queueLeadReviewed(const QString& root, const queue::Item& item, int round, const QString& action,
                           const QString& text, const QString& reply = {});
    // queueLeadFallback, for a verdict.
    void queueVerdictFallback(const QString& root, queue::Item& item, const QString& note, const QString& kind,
                              const QString& text, const QString& reply);
    // The lead's reply to it: queue_send_back, queue_accept or queue_escalate
    // with its key (`for`).
    void queueLeadDecide(IpcConnection* conn, const QString& action, const QString& id, const QString& text,
                         const QString& reply, const QString& key, const QString& root, queue::Item item);
    // Has the lead's turn on the item ended without a reply? Then it's yours.
    void queueCheckLead(const QString& root, queue::Item& item, const QDateTime& nowUtc);
    // The lead's question is yours now (it didn't answer in time, its pane
    // closed, or it escalated): `note` shows above the question. An
    // escalation may come with the `reply` the lead proposes you send.
    void queueLeadFallback(const QString& root, queue::Item& item, const QString& note, const QString& kind,
                           const QString& by, const QString& text = {}, const QString& reply = {});
    // queue_answer and queue_escalate, and queue_send_back and queue_accept
    // with a verdict's key, from the item's lead's pane only.
    void queueLeadReply(IpcConnection* conn, const QString& action, const QJsonObject& r, const QString& callerPane);
    // The rest, once the item and its repository are found (and loaded).
    // `key` (--for): the question it replies to; refused once it's another.
    void queueLeadReplyIn(IpcConnection* conn, const QString& action, const QString& id, const QString& text,
                          const QString& reply, const QString& key, const QString& root, queue::Item item);
    // The item's worker's pane, if it's open.
    QString queueWorkerPane(const queue::Item& item) const;
    // The lead's agent conversation (docs/queue.md, "The lead"): recorded from
    // the lead's pane when it's recorded, and the live panes Cortland itself
    // launched into it, which the question follows when the lead's pane is gone.
    void queueRecordLeadConversation(const QString& leadPane, QString& conversation, QString& workspace) const;
    QStringList queueSameConversation(const queue::Item& item, const QString& workerPane) const;
    void queueMoveLead(const QString& root, queue::Item& item, const QString& to, const QString& question);
    // Change lead (docs/queue.md, "Change the lead"): yours, never an agent's.
    // `want` is anything pane commands take, or "none". The pane must be live,
    // run an agent, and not be a worker's or reviewer's of any task; sets *pane
    // (kNoLead for none) or returns why not.
    QString queueLeadPaneError(const QString& want, QString* pane) const;
    // Moves lead: on the stack and its unfinished items (a loose item: itself)
    // to `to`, with its conversation; a question waiting on the old lead is
    // asked of the new one (none: it's yours). queue_set_lead's reply.
    QJsonObject queueSetLead(const QString& root, const QString& id, const QString& to);
    // The move itself, of exactly these; `out` gets moved, asked and yours.
    // Returns why it failed, or nothing.
    QString queueGiveLead(const QString& root, QList<queue::Stack> stacks, QList<queue::Item> items, const QString& to,
                          QJsonObject* out);
    // New lead (docs/queue.md, "New lead"; daemonqueue_newlead.cpp): opens an
    // agent that takes over everything unfinished that `id`'s closed lead led.
    // Yours, never an agent's.
    struct NewLead {
        QString root;
        QString old;        // the lead it replaces
        QString pane;       // its own; empty until it's open
        QString dir;        // its files, removed with its pane
        QString workspace;  // the sandbox's it must have, when the old lead had one
        QString since;      // when this step began
        int items = 0;
        bool discussion = false;
        bool leads = false;   // its agent runs, and the lead is its
        bool worked = false;  // its first turn was seen
        bool done = false;    // its first turn ended: any other lead from here on
        qint64 openedMs = 0;
        QJsonObject json() const;  // what a cortlandd that takes over needs
    };
    QMap<QString, NewLead> m_newLeads;  // by its folder's name
    void queueNewLead(IpcConnection* conn, const QString& root, const QString& id);
    // The one that starts in place of `lead`, or is it.
    const NewLead* queueStartingLead(const QString& root, const QString& lead) const;
    void queueSaveNewLead(const NewLead& n) const;
    void queueForgetNewLead(const QString& key);  // and its files
    void queueNewLeadGone(const QString& paneId);
    // Gives it the lead once its agent runs, and sees its first turn end.
    void queueLookAtNewLeads();
    // At start: those whose pane was taken over, and the rest's files removed.
    void queueRecoverNewLeads();
    // The panes that may lead (queue_lead_panes): live, an agent, no task's worker or reviewer.
    QJsonArray queueLeadCandidates() const;
    // Ask an agent (docs/queue.md, "Ask an agent"): a draft of your answer to
    // a question that's yours, from the lead's pane (or the one its
    // conversation moved to) or a pane opened for it. queue_ask_agent is
    // yours (the drawer's button); queue_draft only from the pane asked, while
    // the item still waits on that question. Neither reaches the worker.
    // `another`: a second opinion, so not the lead but a pane opened for it.
    void queueAskAgent(IpcConnection* conn, const QString& root, queue::Item item, bool another = false);
    void queueDraft(IpcConnection* conn, const QJsonObject& r, const QString& callerPane, bool restricted);
    void queueDraftIn(IpcConnection* conn, const QJsonObject& r, const QString& root, queue::Item item,
                      QJsonObject record);
    // The worker's latest question (its task log's) and when it was asked:
    // what a draft is for. Empty when the task's log has none. With `qdir`, a
    // task not loaded (after a restart) is read from its file.
    QPair<QString, QString> queueOpenQuestion(const queue::Item& item, const QString& qdir = {}) const;
    // The lead's escalation of the question or verdict the item waits on now, while it's
    // yours (else empty): queue_show's lead_advice.
    QJsonObject queueLeadAdvice(const QString& qdir, const queue::Item& item) const;
    // The item's draft request, while it's for the question it waits on now
    // (else empty), and as queue_show shows it (state asking | in | gone).
    QJsonObject queueCurrentDraft(const QString& qdir, const queue::Item& item) const;
    QJsonObject queueDraftJson(const QString& qdir, const queue::Item& item) const;
    // Its question answered (or the item left the run): the request goes, and
    // a pane Cortland opened for it closes.
    void queueEndDraft(const QString& qdir, const queue::Item& item);
    // Your Send with a draft in the box (pane_message's queue_draft): logged
    // in the answers as yours, drafted by the agent (`from`: whose text it
    // was, when more than one offered some; empty: the draft in now).
    void queueDraftSent(const QString& workerPane, const QString& id, const QString& text, const QString& from);
    QHash<QString, QueueRunner> m_queues;
    std::shared_ptr<daemonqueue::IntegrationCache> m_integration;
    const qint64 m_queueSinceMs = QDateTime::currentMSecsSinceEpoch();  // when this cortlandd started

    // Checks for sessions with no pane, and for queue workers in a tab or not
    // (daemonchecks.cpp): the project's commands after a turn that changed files, as a window runs them for its
    // panes, with the same VerifyModel and TurnCoordinator.
    void initChecks();
    void initProofAgain();
    // Whether cortlandd, not a window, runs this session's checks.
    bool ownsChecks(const DaemonSession* s) const;
    // The worker of a task with a queue item: its checks stay cortlandd's in a tab.
    bool isQueueWorker(const DaemonSession* s) const;
    // Follows the turns of sessions whose checks have become cortlandd's: a
    // window that checked them went, or their queue task was set up.
    void takeUpTurns();
    void takeUpTurn(DaemonSession* s);
    // Follows a session's turns: one it checks, or a pane's with no window.
    void feedTurn(DaemonSession* s);
    // The session is no longer cortlandd's to check: a window has it now, or
    // (`ended`) its program ended. Stops its run and forgets what waited.
    void dropChecks(DaemonSession* s, bool ended);
    // Tells windows, and the task's log, what changed about a session's checks.
    void updateChecks();
    QStringList checkSandboxArgs(DaemonSession* s);
    void runChecksFor(IpcConnection* conn, const DaemonSession* s, bool wait);

    // --- Heavy checks across worktrees (daemongate.cpp) ---
    // cortland-ctl verify and the queue's checks on a report run once their
    // repository (every worktree of it together, queue::repositoryIdentity)
    // has a free heavy-check permit ([queue] heavy_checks, 1 by default):
    // queue::CheckGate decides who goes next, fairly, and how long one may
    // wait ([queue] check_wait). One caller of a ticket:
    struct GateCall {
        QString pane;   // whose checks: they run as cortland-ctl verify --wait from it
        QString item;   // a queue item's checks (its id), or empty
        QString queueRoot;
        // Still wants them (its client is still there); unset: always.
        std::function<bool()> alive;
        // The result, as cortland-ctl verify --wait gets it, and how long
        // it waited for the permit.
        std::function<void(const QJsonObject& resp, qint64 waitedMs)> done;
        // Runs something else than the pane's checks under the permit (a
        // queue item's checks on its base): `answer` gets what `done` would.
        std::function<void(std::function<void(const QJsonObject& resp)> answer)> launch = {};
        // `launch` needs no pane (a merge check: its work is accepted, so its
        // worker's is gone).
        bool paneless = false;
        // `verify` from the pane whose checks they are (OwnRun).
        bool own = false;
        // … and that's a queue item's worker's.
        QString waiterRoot, waiterItem, waiterTask, waiterId;  // the queue, the item, its task and worker
        // … with --wait: its time in line isn't the item's running time (CheckWait).
        // For any other pane's own it's kept too, for what a fix's agent does.
        bool waits = false;
        quint64 wait = 0;    // its CheckWait while it's in line (gateEnter)
        quint64 ownRun = 0;  // its OwnRun while its checks run
    };
    struct GateTicket {
        QList<GateCall> calls;  // waiting for the permit, or running
        int running = 0;        // calls whose checks were started and haven't answered
        bool started = false;
        QString loggedWait;     // a queue item's task was told it waits
    };
    // Asks for `pane`'s permit. `entered(granted, reason)` says at once (once
    // its checkout is known) whether the checks start now or wait, and why.
    // `joinRunning`: join checks already running in that worktree (cortland-ctl
    // verify) rather than wait for a run of its own after them (a report).
    void gatedChecks(GateCall call, const QString& label, bool joinRunning,
                     std::function<void(bool granted, const QString& reason)> entered = {});
    void gateEnter(GateCall call, const QString& worktree, const QString& label, bool joinRunning,
                   std::function<void(bool granted, const QString& reason)> entered);
    // A queue item's checks, narrowed when its whole change since `base` (its
    // pinned commit) is shown to be covered by one `narrow` check of its
    // verify.toml (verify::narrowFor): that check runs now, with no permit,
    // and `call.done` gets its result. `started(what)` says so as it starts.
    // `full(why)` for anything else, including a run that was refused when
    // it came to start: the caller asks for the full checks (gatedChecks).
    // `why` is empty when the repository narrows nothing. `worktree` is the
    // item's: the pane must be in it.
    void narrowOr(GateCall call, const QString& base, const QString& worktree,
                  std::function<void(const QString& what)> started, std::function<void(const QString& why)> full);
    // Runs a granted ticket's calls that haven't started.
    void gateStart(quint64 ticket);
    void gateLaunch(quint64 ticket, const GateCall& call, qint64 waitedMs);
    // A call's checks answered: the permit goes once none of its calls run.
    void gateCallEnded(quint64 ticket);
    void gateGranted(const QList<quint64>& tickets);
    // Gives up waits past check_wait; timed by m_gateClock.
    void gateExpire();
    void gateArm();
    // A queue item's checks aren't wanted any more (it left checking): its
    // waiting calls go; a run already going finishes, and its result is
    // dropped (queueRunChecks's generation).
    void gateCancelItem(const QString& queueRoot, const QString& item);
    // [queue] heavy_checks and check_wait, read again.
    void gateConfigure();
    // Checking items whose checks wait for a permit or a window, by queue root.
    QSet<QString> gateWaitingItems(const QString& queueRoot) const;
    // Why each of them waits, by item id.
    QHash<QString, QString> gateWaitReasons(const QString& queueRoot) const;
    // queue_status's heavy_checks: the permit's use for root's repository.
    QJsonObject gateStatus(const QString& queueRoot) const;
    queue::CheckGate m_gate;

    // A queue item's worker in line for the permit (docs/queue.md, "Limits"):
    // the time from sinceMs isn't out of the item's run clock yet. For any
    // other pane's own, `item` is empty, and only what it does now is said.
    struct CheckWait {
        QString root, item, task, worker, sid;  // sid: its pane's session
        qint64 sinceMs = 0;
        qint64 seenMs = 0;  // when its caller was last seen waiting
        std::function<bool()> alive;
        bool of(const QString& r, const queue::Item& it) const {
            return root == r && item == it.id && task == it.task && worker == it.workerId;
        }
    };
    QHash<quint64, CheckWait> m_checkWaits;
    quint64 m_checkWaitNext = 0;
    // Takes `item`'s waits so far out of its clock, in memory only.
    bool checkWaitsSkip(const QString& root, queue::Item& item, qint64 nowMs) const;
    // Its waits so far are out of its clock: the ones going on start again
    // from now, and those whose caller went are forgotten.
    void checkWaitsRestart(const QString& root, const queue::Item& item, qint64 nowMs);
    // Both, on the item's file.
    void checkWaitsSave(const QString& root, const QString& id);
    // A call left the line (granted, or given up).
    void checkWaitEnd(const GateCall& call);
    // From the queue's clock: notes the callers still waiting, and ends the
    // waits of those that went.
    void checkWaitsLook();
    // --- What the timeline says of the checks that run ---
    // A pane's own `verify` whose checks run, with a permit or narrowed
    // without one: a queue item's worker's, or (`item` empty) any other's,
    // such as a fix's agent's. In memory only: a run ends with its cortlandd.
    struct OwnRun {
        QString root, item, task, worker, sid;  // sid: its pane's session
        qint64 sinceMs = 0;
        std::function<bool()> alive;  // unset: until it ends (no --wait)
    };
    QHash<quint64, OwnRun> m_ownRuns;
    quint64 m_ownRunNext = 0;
    // Its checks start (nothing for a call that isn't its pane's own), and end.
    void ownRunBegin(GateCall& call, qint64 sinceMs);
    void ownRunEnd(const GateCall& call);
    // The windows hear that its words changed.
    void ownRunSay(const QString& root, const QString& item, const QString& sid);
    // Whether it still counts: its client and its pane's program are there.
    bool ownRunLive(const OwnRun& run) const;
    // The checks of a queue's items now, for TimelineLive. Taken here and
    // read in the background.
    struct ChecksNow {
        QHash<QString, qint64> waits;          // an item's worker's own, in line since
        QHash<QString, qint64> runs;           // a worker's own (key), running since
        QHash<QString, QJsonObject> progress;  // a worker's checkout's (key), how far
        QHash<QString, QJsonObject> doing;     // an item's worker's (queueDoing)
        static QString key(const QString& task, const QString& worker) { return task + QLatin1Char('/') + worker; }
        // After its waitsForSlot and waitsForWindow are set.
        void fill(queue::TimelineLive& live, const queue::Item& it) const;
    };
    ChecksNow checksNow(const QString& root) const;
    // A queue worker's checks got further: its queue's windows hear of it.
    void checksProgressed();
    // queue::apply, for an event that can take an item out of running: its
    // waits so far come out of its clock first. The caller saves the item.
    bool queueApply(const QString& root, queue::Item& item, queue::Event event, QString* error = nullptr,
                    const QString& reason = {});

    // --- One integration operation per branch (daemongate.cpp) ---
    // Open PR, Push to PR and Update onto its base each change one branch
    // (origin's copy of it, or this repository's). Whichever client asks, one
    // at a time per repository and branch; another branch doesn't wait for it.
    // The rest wait in line as callbacks (no thread, no runner slot), by the
    // rules of the heavy checks' permits. Held by a RefHold: let go when the
    // last copy goes, however the operation ended. In memory only, so a
    // restart holds nothing.
    struct RefHold {
        QPointer<DaemonServer> server;
        quint64 ticket = 0;
        QString branch;
        ~RefHold() { if (server) server->refLeave(ticket); }
    };
    using RefHeld = std::shared_ptr<RefHold>;
    struct RefWaiter {
        std::function<bool()> alive;  // its client is still there
        std::function<void(const RefHeld& held, const QString& error)> go;
    };
    // `go` is called once, later, on the event loop: with the hold, or with
    // none and why (it waited too long). Never, when `alive` says no by then.
    void refEnter(const QString& root, const QString& branch, const QString& label, std::function<bool()> alive,
                  std::function<void(const RefHeld& held, const QString& error)> go);
    void refLeave(quint64 ticket);
    void refGranted(const QList<quint64>& tickets);
    void refArm();
    // queue_status's integrating: who holds and who waits, by branch.
    QJsonArray refStatus(const QString& root) const;
    static constexpr qint64 kRefWaitMs = 10 * 60 * 1000;
    queue::CheckGate m_refGate{1, kRefWaitMs};
    QHash<quint64, RefWaiter> m_refWaiters;
    quint64 m_refAsked = 0;
    QTimer* m_refClock = nullptr;
    QHash<quint64, GateTicket> m_gateTickets;
    QTimer* m_gateClock = nullptr;
    // Nothing is running or waiting to run. (A failure waiting to be delivered
    // has a session, which keeps the daemon by itself.)
    bool checksIdle() const;
    QJsonObject serializeChecks() const;
    void restoreChecks(const QJsonObject& saved);

    // The risky change alarm (src/riskalarm.h, daemonrisk.cpp): scans the turns
    // of the sessions it runs checks for, and keeps every session's warnings.
    void initRisk();
    // A pane no window has open, so cortlandd scans its turns.
    bool scansAlone(const DaemonSession* s) const;
    // A headless session whose program ended, kept though a window has shown
    // its end: it has warnings, or its last turn is still being scanned.
    bool keptForRisk(const DaemonSession* s) const;
    // A window is opening the pane: cortlandd stops following its turns.
    void leaveTurn(const DaemonSession* s);
    // A pane's turn under way, as TurnCoordinator::savePane has it; empty for none.
    QJsonObject turnUnderWay(const DaemonSession* s) const;
    // A WindowUpdate about it; false for any other.
    bool handleRiskUpdate(DaemonClient* client, const QString& kind, const QJsonObject& obj);
    void pushRisk(const QString& sessionId, DaemonClient* except = nullptr);
    // The ignore list, to every window or only one.
    void pushRiskIgnores(DaemonClient* only = nullptr);
    QJsonObject serializeRisk() const;
    void restoreRisk(const QJsonObject& saved);

    // Step 3b: remote filesystem, search, git, and watch RPCs (daemonfs.cpp).
    QStringList allowedProjectRoots() const;
    void handleFsRequest(DaemonClient* client, const QByteArray& payload);
    void handleFsCancel(DaemonClient* client, const QByteArray& payload);
    void handleFsWatch(DaemonClient* client, const QByteArray& payload);
    void cleanupClientFs(DaemonClient* client);
    void cleanupAllFs();

    struct FsWatchEntry {
        quint64 watchId = 0;
        QString kind;
        QString root;
        QStringList paths;
    };
    struct ClientFsWatchState {
        QObject* owner = nullptr;
        QHash<quint64, FsWatchEntry> watches;
        QHash<quint64, gitwatch::RepositoryWatcher*> gitWatchers;
        QHash<QString, QSet<quint64>> pathToWatches;
        QSet<QString> dirtyPaths;
        QTimer* debounce = nullptr;
        bool truncated = false;
    };

    struct EventSubscriber {
        QPointer<IpcConnection> connection;
        QString paneId;
        QString type;
        bool restricted = false;
        QString callerPane;
    };
    struct StatusWaiter {
        QPointer<IpcConnection> connection;
        QString sessionId;
        QString targetState;
        QPointer<QTimer> timer;
    };
    struct OutputWaiter {
        QPointer<IpcConnection> connection;
        QString sessionId;
        QString match;
        QString carry;
        QPointer<QTimer> timer;
    };
    struct ChildWaiter {
        QPointer<IpcConnection> connection;
        QString lead;
        QPointer<QTimer> timer;
    };
    struct PendingForward {
        QPointer<IpcConnection> connection;
        QString windowToken;
        std::function<void(const QJsonObject&)> onResponse;
    };

    QString m_socketPath;
    QString m_controlSocketPath;
    QString m_sandboxControlSocketPath;
    QString m_configPath;
    bool m_remoteManaged = false;
    QString m_remoteApprovalMode;
    QString m_remoteSandboxApprovalMode;
    int m_idleTimeoutMs = kDefaultIdleTimeoutMs;
    qsizetype m_defaultReplayCapacity = kDefaultReplayCapacity;
    int m_exitedRetentionMs = kDefaultExitedRetentionMs;
    int m_maxRetainedExited = kMaxRetainedExitedSessions;
    uint32_t m_protocolVersion = kProtocolVersion;
    QString m_buildId = cortlandd::buildId();
    int m_listenFd = -1;
    std::function<void()> m_afterCommitHook;
    bool m_handoffInProgress = false;
    bool m_shuttingDown = false;  // close(): its sessions go, but their queue items wait for the next start
    // A newer cortlandd has everything (HandoffCommit came): from here no
    // checks are settled or started, as the queue's files are the new one's.
    bool m_handedOver = false;
    bool m_takeoverNoOp = false;
    bool m_rejectWindowAttach = false;
    bool m_disableFsCapabilities = false;
    bool m_disableTakeover = false;
    QThreadPool m_fsPool;
    QHash<DaemonClient*, QHash<quint64, std::shared_ptr<std::atomic<bool>>>> m_fsJobs;
    QHash<DaemonClient*, ClientFsWatchState*> m_fsWatches;
    QSocketNotifier* m_acceptNotifier = nullptr;
    QHash<QString, DaemonSession*> m_sessions;
    QSet<DaemonClient*> m_clients;
    QList<WindowAttachment> m_windows;
    QString m_lastActiveWindowToken;
    QString m_currentApprovalResolverLabel;
    QString m_notifiedApprovalMode;
    DaemonClient* m_currentModeChanger = nullptr;
    bool m_explicitModeChange = false;
    QString m_notifiedSandboxApprovalMode;
    IpcServer* m_controlServer = nullptr;
    IpcServer* m_sandboxControlServer = nullptr;
    Config* m_config = nullptr;
    ApprovalDesk* m_approvalDesk = nullptr;
    telemetry::RateCard m_rates;
    QString m_focusedPaneId;
    QHash<QString, QString> m_tabTitles;
    QHash<QString, QJsonObject> m_tabLayouts;  // by tab id, see setTabLayout
    QList<EventSubscriber> m_subscribers;
    QHash<QString, QJsonObject> m_lastAgentEvent;
    QList<StatusWaiter> m_statusWaiters;
    QList<OutputWaiter> m_outputWaiters;
    QHash<QString, taskboard::Task> m_tasks;
    QList<EvictedTask> m_evictedTasks;
    static constexpr int kMaxEvictedTasks = 64;
    QHash<QString, QString> m_parentOf;
    // The last proof each pane that isn't a task's worker sent (proof::toJson);
    // windows get it as a `proof` state event.
    QHash<QString, QJsonObject> m_paneProofs;
    // Finished proof whose pane has closed, newest first, until the person
    // dismisses it (keptproof.h); windows get it as `kept_proofs`.
    QList<QJsonObject> m_keptProofs;
    prooffiles::Keeper m_proofFiles;
    // One message on its way into a pane: typed only while its agent sits at
    // its prompt with an empty input box, then Enter, then confirmed by the
    // agent starting its turn (docs/protocol.md, "Agent mail").
    struct OutMail {
        QString envelope;
        MailTag tag;
        // Clearing: not typed yet; Enter was pressed on Cortland's own
        // earlier mail in the box, and this waits for the agent to take that.
        enum Stage { Queued, Clearing, Pasted, Entered } stage = Queued;
        // Queued, though its text is in the box: the agent began a turn
        // before Enter, which is pressed once that turn is over.
        bool inBox = false;
        bool typed() const { return inBox || stage == Pasted || stage == Entered; }
        QString sessionId;      // the session it was typed into
        qint64 stageMs = 0;     // when it reached its stage
        quint64 outputAt = 0;   // the pane's output bytes then
        qint64 heldSinceMs = 0; // waiting on the person since
        QString held;           // why it waits
        bool heldReported = false;
        bool started = false;   // the agent started its turn after Enter
        // Typed, or Enter pressed, while waitsAtPrompt: the state is working
        // before and after, so the agent's reports say what changed.
        bool whileWaiting = false;
        quint64 reportsAt = 0;  // DaemonSession::reports then
        quint64 changesAt = 0;  // AgentStateDetector::changes when it was typed
        QJsonObject event;      // a worker's news: the lead's next wait takes it instead, until it's typed
    };
    QHash<QString, QList<OutMail>> m_outbox;
    QSet<QString> m_flushing;
    int m_mailHumanMs = 20000;   // waiting on the person: the Queue hears
    int m_mailConfirmMs = 5000;  // the agent must start its turn by then
    // Workers' news for a lead with no running session to type it into.
    QHash<QString, QList<QJsonObject>> m_childEvents;
    QList<ChildWaiter> m_childWaiters;
    QStringList m_windowEnv;
    TurnCoordinator* m_turns = nullptr;
    VerifyModel* m_verify = nullptr;
    // Run again, from the proof card.
    ProofAgain* m_proofAgain = nullptr;
    RiskAlarm* m_risk = nullptr;  // by session id
    int m_riskScans = 0;
    QHash<QString, QSet<QString>> m_riskRoots;  // by session id, the checkouts it was scanned in here
    QSet<QString> m_aloneTurns;  // panes m_turns follows because no window has them
    // By pane: where its turns were when cortlandd last left them to a window.
    QHash<QString, QJsonObject> m_windowTurns;
    QHash<QString, QJsonObject> m_checks;  // VerifyModel::paneStatus as last told to windows, by pane
    QHash<int, PendingForward> m_pendingForwards;
    QSet<QString> m_failedSpawns;  // queueSpawnFailed's tokens
    int m_nextForwardReqId = 1;
    QTimer m_idleTimer;
    QTimer m_exitedPruneTimer;
    QTimer m_proofDirTimer{this};
    CodexLogin* m_codexLogin = nullptr;
    GrokLogin* m_grokLogin = nullptr;
    // agy's login copies, and links a crash or a pane that never started left out.
    QTimer m_agyTimer{this};
    QFileSystemWatcher m_agyWatcher{this};
    QTimer m_agySettle{this};
    // Task files changed by log entries, written together a moment later
    // (250 ms) instead of once per entry; see markTaskDirty.
    QTimer m_taskSaveTimer;
    QSet<QString> m_dirtyTasks;
    int m_taskFileWrites = 0;
    int m_queueSnapDelayMs = 0;
    int m_queuePushTimeoutMs = 0;  // 0: kGitPushTimeoutMs (setQueuePushTimeoutForTest)
    std::function<void(const QString&)> m_queueLaunchHook;
    int m_queueReviewSnaps = 0;
    QString m_lastError;
};

} // namespace cortlandd
