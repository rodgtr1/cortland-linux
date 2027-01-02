#pragma once

#include <QHash>
#include <QJsonObject>
#include <QList>
#include <QObject>
#include <QPointer>
#include <QSet>
#include <QTimer>
#include <QStringList>
#include <QUrl>
#include <QVariantMap>
#include <functional>
#include <optional>

#include "agentinbox.h"
#include "keptproof.h"
#include "proofagain.h"
#include "prooffiles.h"
#include "panenames.h"
#include "proof.h"
#include "sandbox.h"
#include "taskboard.h"
#include "telemetrycore.h"

namespace sessionrecall { class LiveTitleQueue; }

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
    // The Agents inbox: one row per agent session, in a pane here or
    // headless in cortlandd, sorted by what needs the person (agentinbox.h).
    // Each row: {paneId, sessionId, headless, viewing, tabId, state, bucket,
    // bucketName, title, task, repo, branch, lastReply, cost, running,
    // status, sinceSeconds, sandboxed}.
    Q_PROPERTY(QVariantList agentInbox READ agentInbox NOTIFY agentRowsChanged)
    // The same rows as a list model the Agents panel shows, updated in
    // place by paneId so its delegates survive a refresh (agentinbox.h).
    Q_PROPERTY(AgentInboxModel* inboxModel READ inboxModel CONSTANT)
    // The headless session the window shows for now in its agent view, by
    // pane id, kept current by QML; empty when none. Its pane there doesn't
    // make it a pane: it stays a headless row, and closing the view isn't
    // closing the worker.
    Q_PROPERTY(QString agentViewPane READ agentViewPane WRITE setAgentViewPane NOTIFY agentViewPaneChanged)
    // How many inbox rows need the person (asking or failed).
    Q_PROPERTY(int inboxNeedsYou READ inboxNeedsYou NOTIFY agentRowsChanged)
    // "Session · $1.23 · 456k tokens" across every pane, empty until
    // something has billed; `tooltip` breaks it down by model.
    Q_PROPERTY(QVariantMap sessionTotals READ sessionTotals NOTIFY agentRowsChanged)
    // Tab ids in strip order, kept current by QML; ties in agentTabs follow it.
    Q_PROPERTY(QStringList tabOrder READ tabOrder WRITE setTabOrder NOTIFY agentRowsChanged)
    // A header for panes that take part in a task, and for named panes in a
    // split tab: {paneId: {title, role, status, tone}}. tone is one of
    // attention (needs the person), active, waiting, good, bad, quiet. A
    // lead's tag, a task's or a queue stack's, adds lead: true and leads, what
    // its status opens: [{title, state, pane, root?, item?}] (root and item: a
    // queue item's). A queue worker's adds ledBy (its lead's label) and
    // ledByPane.
    Q_PROPERTY(QVariantMap paneTags READ paneTags NOTIFY agentRowsChanged)
    // The panes that lead queue items in progress or to start (not drafts
    // alone), for the quit prompt.
    Q_PROPERTY(QStringList queueLeadPanes READ queueLeadPanes NOTIFY agentRowsChanged)
    // Each terminal pane's short id ("482"), by pane id; see panenames::shortId.
    Q_PROPERTY(QVariantMap shortIds READ shortIds NOTIFY agentRowsChanged)
    // Whether bwrap is installed, for sandboxed panes (sandbox.h).
    Q_PROPERTY(bool sandboxAvailable READ sandboxAvailable CONSTANT)

public:
    explicit Automation(QObject* parent = nullptr);
    ~Automation() override;
    static Automation* instance();
    // The control socket's path, exported to panes as CORTLAND_SOCKET_PATH.
    static QString socketPath();
    // The restricted socket mounted into sandboxed panes, in a folder of its
    // own beside the real one (cortland-sandbox/cortland.sock).
    static QString sandboxSocketPath();
    static void setSocketPath(const QString& path);

    void registerPane(TerminalView* view);
    TerminalView* pane(const QString& id) const;
    QList<TerminalView*> panes() const;

    // Handles one request line from the socket.
    void handle(IpcConnection* connection, const QByteArray& line);

    // QML answers for structural requests.
    Q_INVOKABLE void splitDone(int requestId, const QString& newPaneId, const QString& error);
    // `custom`: the person named the tab, and that name beats a session title.
    Q_INVOKABLE void tabTitleChanged(const QString& tabId, const QString& title, bool custom = false);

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
    // The pane a request's process runs in, found by walking up from the
    // connecting process to a pane's own process. Empty from outside Cortland.
    QString callerPane(IpcConnection* connection) const;
    // cortland-ctl verify (VerifyModel::runForPane): `done` gets {ok, error}
    // or the run's state.
    using VerifyHandler = std::function<void(const QString& paneId, bool wait,
                                             std::function<void(const QVariantMap& result)> done)>;
    void setVerifyHandler(VerifyHandler handler) { m_verify = std::move(handler); }
    // A proof's commands (VerifyModel::runProofCommands); without one, they
    // can't run, and the parts say so. `waiting`: true while they wait for
    // the checkout's checks, false as they start. `files`: where each one's
    // whole output goes (prooffiles.h).
    using ProofRunner = std::function<void(const QString& paneId, const QString& root, const QStringList& commands,
                                           int timeoutSeconds, std::function<void(const QList<proof::Ran>&)> done,
                                           std::function<void(bool waiting)> waiting, const QStringList& files)>;
    void setProofRunner(ProofRunner runner) { m_runProof = std::move(runner); }
    // A queue item's checks on its pinned base (VerifyModel::runBaseline), and
    // stopping them; without, verify_baseline says they can't run here.
    using BaselineRunner = std::function<void(const QString& paneId, const QString& dir, int through,
                                              std::function<void(const QVariantMap& result)> done, const QString& narrow)>;
    using BaselineStopper = std::function<bool(const QString& dir, const QString& why)>;
    void setBaselineRunner(BaselineRunner run, BaselineStopper stop) {
        m_runBaseline = std::move(run);
        m_stopBaseline = std::move(stop);
    }
    // A queue item's narrowed checks (VerifyModel::runNarrow).
    using NarrowRunner = std::function<void(const QString& paneId, const QString& base,
                                            std::function<void(const QVariantMap& result)> done)>;
    void setNarrowRunner(NarrowRunner run) { m_runNarrow = std::move(run); }
    // A proof's screenshot parts (VerifyModel::runProofShots), and Try it's
    // site (VerifyModel::startProofSite / stopProofSite, `stop`); without
    // them, they can't run, and the parts say so.
    using ShotRunner = std::function<void(const QString& paneId, const QString& root,
                                          const QList<QList<proof::Step>>& parts, const proof::Config& config,
                                          std::function<void(const QList<proof::Ran>&)> done, const QString& log)>;
    void setShotRunner(ShotRunner runner) { m_runShots = std::move(runner); }
    using SiteRunner = std::function<void(const QString& paneId, const QString& root, const proof::Config& config,
                                          bool stop, std::function<void(bool ok, const QString& url, const QString& error)> done)>;
    void setSiteRunner(SiteRunner runner) { m_runSite = std::move(runner); }
    // Why a checkout's [proof] serve may not start yet (VerifyModel::siteRefusal).
    void setSiteRefusal(std::function<QString(const QString& root)> refusal) { m_siteRefusal = std::move(refusal); }
    // Opens a web link in the person's browser (open_url); false when the
    // desktop can't. Without one, no link opens.
    void setLinkOpener(std::function<bool(const QUrl&)> open) { m_openLink = std::move(open); }
    // This window shows panes on another machine (`--remote`), named `host`:
    // its programs don't get to open pages on this one.
    void setRemoteHost(const QString& host) { m_remoteHost = host; }
    // Run again, from the proof card, in a window with no cortlandd
    // (proofagain.h); without it, it's refused.
    void setProofAgain(VerifyModel* verify);
    // The pane a worker reports to (it was started with `report`), or empty.
    Q_INVOKABLE QString parentOf(const QString& paneId) const { return m_parentOf.value(paneId); }

    // Per-pane telemetry from report_telemetry, for the Agents panel.
    Q_INVOKABLE QVariantMap telemetry(const QString& paneId) const { return m_telemetry.value(paneId); }

    // The pane is a task's worker that hasn't reported (taskboard::atWork).
    bool workerAtWork(const QString& paneId) const;
    QVariantList agentRows() const;
    QVariantList agentTabs() const;
    QVariantList agentInbox() const;
    // The inbox's row for a pane, or the kept proof with that id, wherever it
    // shows: a row of its own, or a line on its lead's. Empty when neither.
    QVariantMap inboxRow(const QString& paneId) const { return agentinbox::find(agentInbox(), paneId); }
    int inboxNeedsYou() const;
    AgentInboxModel* inboxModel() const { return m_inboxModel; }
    // Puts agentInbox() in inboxModel now (it follows agentRowsChanged on
    // its own, a moment later).
    void refreshInbox();
    // A headless session's reopen descriptor (as MultiWindowState gives
    // them), for opening it in a pane; empty when there is none.
    Q_INVOKABLE QVariantMap headlessDescriptor(const QString& paneId) const;
    // The agent ("claude", "codex", "agy", "pi", "grok") whose hook last reported the
    // pane's usage, told from the log it named. Empty when none has, or that
    // agent's session is over.
    QString reportedAgent(const QString& paneId) const;
    // The pane id of the one pane here or headless worker now in the agent
    // session logged at `logPath`, for Session Recall. Empty when none is, or
    // more than one.
    QString paneRunningSession(const QString& logPath) const;
    // Whether `paneId` is a headless session (no pane here, or only the
    // agent view's).
    // Whether the attached cortlandd runs headless sessions' checks (an older
    // one doesn't: the window then does for the one in the agent view).
    void setDaemonRunsChecks(std::function<bool()> answer) { m_daemonRunsChecks = std::move(answer); }
    // And whether it runs queue workers', in a tab or not.
    void setDaemonRunsQueueChecks(std::function<bool()> answer) { m_daemonRunsQueueChecks = std::move(answer); }
    // The risky change alarm's warnings for a row (RiskCenter::summary).
    void setRiskSummary(std::function<QVariantMap(const QString& paneId)> summary) { m_riskSummary = std::move(summary); }
    // The files a pane's last turn changed, repository-relative (the
    // TurnCoordinator's), for proof on a pane that isn't a task's worker.
    void setTurnFiles(std::function<QStringList(const QString& paneId)> files) { m_turnFiles = std::move(files); }
    // Kept proof (keptproof.h): finished proof whose pane closed, listed at
    // the inbox's end (row "kept", paneId "kept:<id>") until dismissed. With
    // a cortlandd that keeps it (`daemonKeeps` true), its list is shown and
    // Dismiss goes to it through `dismiss` (task_proof_dismiss); else this
    // window keeps its own panes'.
    void setKeptProofs(std::function<bool()> daemonKeeps, std::function<void(const QString& id)> dismiss) {
        m_daemonKeepsProofs = std::move(daemonKeeps);
        m_dismissKept = std::move(dismiss);
    }
    Q_INVOKABLE void dismissKeptProof(const QString& id);
    QList<QJsonObject> keptProofs() const { return m_keptProofs; }
    // A headless session's id in cortlandd, or empty.
    QString headlessSession(const QString& paneId) const { return m_headless.value(paneId).sessionId; }
    // cortlandd, not this window, snapshots and checks this pane's turns: a
    // headless session shown in the agent view, or a queue task's worker.
    bool checksElsewhere(const QString& paneId) const;
    // Emits checksNeedAnswer if that's what the pane's checks wait for, once
    // for each of its turns.
    void askAboutChecks(const QString& paneId);
    // Whether a pane here, checked elsewhere, works in the checkout `root`.
    bool checksElsewhereIn(const QString& root) const;
    // Whether cortlandd snapshotted the turn that began at `startedAt`: the
    // pane is checked elsewhere, or was when that turn began (Keep as tab).
    bool turnBeganElsewhere(const QString& paneId, const QDateTime& startedAt) const;
    Q_INVOKABLE bool isHeadless(const QString& paneId) const { return m_headless.contains(paneId); }
    QString agentViewPane() const { return m_agentViewPane; }
    void setAgentViewPane(const QString& paneId);
    QVariantMap sessionTotals() const;
    QVariantMap paneTags() const;
    // For a pane's tooltips, as its row in the Agents panel says them: what its
    // agent is doing and what it's for, a line each. "" when neither is known.
    Q_INVOKABLE QString agentLines(const QString& paneId) const;
    QStringList queueLeadPanes() const;
    // What closing `panes` (one, or a tab's: `tab`) means when one of them runs
    // an agent that leads work: {title, text} for the close dialog. Empty when
    // none does, or when all its workers close too.
    Q_INVOKABLE QVariantMap closingLeads(const QStringList& panes, bool tab) const;
    QVariantMap shortIds() const;
    QString shortIdOf(const QString& paneId) const;
    QStringList tabOrder() const { return m_tabOrder; }
    void setTabOrder(const QStringList& order);
    // A failed command marks its pane until the person visits it or the
    // pane's next command succeeds.
    Q_INVOKABLE void acknowledgeFailure(const QString& paneId);
    // Session cost history (sessioncosts.h): the agent spending of one
    // tab's panes, before the tab closes, or of every open tab, at quit.
    Q_INVOKABLE void recordTabCosts(const QString& tabId);
    Q_INVOKABLE void recordAllCosts();
    // Whether the pane's most recent command exited non-zero, for the tab's ✗.
    Q_INVOKABLE bool lastCommandFailed(const QString& paneId) const { return m_lastCommand.value(paneId).exitCode != 0; }
    // "Last command: ✓ exit 0 · 4.9s", for the tab's tooltip; empty before the
    // pane's first command has finished.
    Q_INVOKABLE QString lastCommandSummary(const QString& paneId) const;
    // "✗ exit 1 · 2m 5s", worded as on the Mac; no time when `duration`
    // (seconds) is negative.
    static QString commandOutcome(int exitCode, double duration);
    // The next pane needing attention after `fromPaneId`: waiting for input
    // first, then a failed command, then finished, then working. Empty when
    // there is none. `fromBar`: the order of the bar widget, which counts those
    // waiting and those working, headless ones too: working comes second, and
    // `fromPaneId` itself is the answer when it's the only one working.
    Q_INVOKABLE QString nextAttentionPane(const QString& fromPaneId, bool fromBar = false) const;
    // A tab's aggregate state for its badge: ready > working > done > idle.
    Q_INVOKABLE QString tabState(const QString& tabId) const;

    // Prices from config.toml's [telemetry.rates."<model>"] tables, layered
    // over the built-in rate card.
    void setRateOverrides(const QVariantMap& overrides);

    void setApprovalDesk(ApprovalDesk* desk);
    // Titles the agent sessions panes report (report_telemetry's log_path),
    // for the Agents panel. Null leaves rows on their tab titles.
    void setSessionTitles(sessionrecall::LiveTitleQueue* titles);
    bool sandboxAvailable() const;

    // Emits a `diff` event (used by the approval desk).
    void emitDiffEvent(int id, const QString& paneId, const QString& path, const QString& decision);

    // Syncs agent state, telemetry & tasks pushed from cortlandd (Milestone 2).
    void applyDaemonSnapshot(const QJsonObject& snapshot);
    void applyDaemonStateEvent(const QJsonObject& event);
    QJsonObject exportTasksState() const;

signals:
    void currentPaneIdChanged();
    // A shell command finished in the pane showing this cortlandd session, so
    // the agent session it was in is over. Not one seen again in its replay.
    void shellCommandFinished(const QString& sessionId);
    // The same moment as the `command` event (protocol §4.3), for cortlandd to
    // pass on to its `events` subscribers.
    void commandEvent(const QJsonObject& event);
    // A pane joined (or rejoined under a new id), for listeners that follow
    // every pane's agent.
    void paneRegistered(TerminalView* view);
    // `options`: "sandbox" and "sandboxNetwork" (bools) when the request
    // set them; QML falls back to [sandbox] for whatever is missing. An
    // empty `paneId` with options.newTabTitle: the pane opens a background
    // tab of its own with that title (the queue's first worker).
    void splitRequested(int requestId, const QString& paneId, const QString& direction, const QString& cwd,
                        const QStringList& argv, bool focus, const QVariantMap& options);
    void focusRequested(const QString& paneId);
    // cortland-ctl attention (the bar widget, a global keybinding): raise
    // the window and go to `paneId`, the next pane needing attention, or
    // nowhere in particular when it is empty; `approvals` says edits are
    // waiting for review.
    void attentionRequested(const QString& paneId, bool approvals);
    // withTab: Cortland's own close of a run's pane (queue close_tab, task
    // close or done), which takes the changes pane following it too.
    void closeRequested(const QString& paneId, bool withTab);
    // `options` as for splitRequested.
    void newTabRequested(const QString& cwd, const QVariantMap& options);
    // show_diff with empty old and new: open the file for reading.
    void openFileRequested(const QString& path);
    void telemetryChanged(const QString& paneId);
    // A headless session became a pane here: its checks, as
    // VerifyModel::savePane gives them, are this window's now that the pane
    // has attached.
    void checksReleased(const QString& paneId, const QVariantMap& checks);
    // cortlandd can't run the checks of a queue worker in a tab here until
    // the verify.toml in `root` is allowed.
    void checksNeedAnswer(const QString& root);
    // A headless session became a pane here with a turn under way: what that
    // turn is scanned against (TurnCoordinator::saveBaseline).
    void turnReleased(const QString& paneId, const QJsonObject& baseline);
    void agentViewPaneChanged();
    void agentStatesChanged();
    void agentRowsChanged();
    // A pane's failed-command mark was set (a command failed while the
    // person wasn't looking at it) or cleared (visited, or the next command
    // succeeded).
    void failureMarkChanged(const QString& paneId, bool marked);

private:
    QJsonObject paneInfo(TerminalView* view) const;
    QJsonObject agentListItem(TerminalView* view, const QDateTime& now) const;
    // Every pane with its name and tab title, for finding one by name.
    QList<panenames::Pane> paneDirectory() const;
    // Names `paneId`, taking the name over from a pane that doesn't hold it
    // (exited, or `replaces`): renamePane with the pane it stands in for.
    QString giveName(const QString& paneId, const QString& name, const QString& replaces);
    // Why a new pane can't be named `name` (a live pane other than
    // `replaces` holds it), or an empty string.
    QString nameTaken(const QString& name, const QString& replaces) const;
    // Whether a pane can take a message: it runs a program (a worker, or
    // something in the foreground), not a bare shell prompt that would run
    // the text as a command.
    bool acceptsMessages(TerminalView* view) const;
    bool runsAgent(TerminalView* view) const;
    // An agent is in the pane, whether or not mail can go to it now: also at
    // its first prompt, before a hook reports, or at a question.
    bool holdsAgent(TerminalView* view) const;
    // Queues an envelope for a pane; it's typed in, then Enter, once nobody
    // has typed there for a moment, one message at a time.
    // `event`: what it says as a wait_children event, when a worker's news
    // for its lead (tellLead).
    void deliver(const QString& paneId, const QString& envelope, const QJsonObject& event = {});
    void flushOutbox(const QString& paneId);
    static QString mailHeldNotice();
    // cortlandd's mail_held for a pane: its notice shown, unless another one
    // is up (then once that goes), or taken away.
    void setMailHeld(const QString& paneId, bool held);
    void showMailHeld(const QString& paneId);
    // Something happened to a worker that its lead may be waiting on, and that
    // is never typed (its agent's state): kept for the next wait.
    void workerEvent(const QString& childId, QJsonObject event);
    // A worker's report, question, message or exit, told to its lead once: in
    // a live wait_children's reply (true), or typed into the lead's pane.
    bool tellLead(const QString& childId, const QString& lead, const QString& from, const QString& text,
                  const QString& taskId, QJsonObject event);
    QJsonObject buildChildEvent(const QString& childId, QJsonObject event);
    IpcConnection* takeChildWaiter(const QString& lead);
    void keepChildEvent(const QString& lead, const QJsonObject& event);
    QList<QJsonObject> takeChildEvents(const QString& lead);
    void onPaneFinished(TerminalView* view, int exitCode);
    void waitChildren(IpcConnection* c, const QString& lead, int timeoutMs);
    // pane_split's work, shared with task_spawn (`worker`: "task worker-id"
    // to register the new pane as that worker, or empty).
    void splitRequest(IpcConnection* c, const QJsonObject& r, const QString& paneId, const QString& worker);
    // pane_split with new_tab_title and no pane_id: the pane opens a tab of
    // its own (splitRequested with an empty paneId and options.newTabTitle).
    void newTabPaneRequest(IpcConnection* c, const QJsonObject& r, const QString& worker);
    // A request's sandbox and sandbox_network, as splitRequested's options;
    // a request from a sandboxed pane always gets a sandboxed pane.
    QVariantMap sandboxOptions(IpcConnection* c, const QJsonObject& r) const;
    // Whether a sandboxed pane's repository config is mounted read-only into
    // it, so git run there by Cortland reads nothing the sandbox wrote.
    bool gitConfigProtected(const TerminalView* caller) const;
    // Requests on the sandbox socket (IpcConnection::restricted): the
    // sandboxed pane they come from, or null when it can't be found, and then
    // nothing that touches a pane is allowed.
    TerminalView* sandboxCaller(IpcConnection* c) const;
    // The sandbox a restricted request comes from: its pane's here, or that of
    // the headless session cortlandd found it in. nullopt when neither is known.
    std::optional<Sandbox::Confinement> callerConfinement(IpcConnection* c) const;
    void openUrl(IpcConnection* c, const QJsonObject& r);
    // Whether a request may type into, read, rename, focus or close `target`:
    // always on the main socket; on the sandbox socket, its own pane and
    // panes confined at least as tightly (Sandbox::mayDrive).
    bool mayDrive(IpcConnection* c, const TerminalView* target) const;
    bool mayDriveFrom(const TerminalView* caller, const TerminalView* target) const;
    // Seeing (listing, events, messages, waiting on its status): what it may
    // drive, and its lead (the pane it reports to, or its task's lead).
    bool maySee(IpcConnection* c, const TerminalView* target) const;
    bool maySeeFrom(const TerminalView* caller, const TerminalView* target) const;
    // Whether `caller` is an agent's pane (an agent running, or a task's
    // worker) other than `target`, and `target` a queue item's reviewer
    // (taskboard::isQueueReviewer): then it may not type into or message it.
    bool agentDrivesQueueReviewer(const QString& caller, const QString& target) const;
    // For a request from a sandboxed pane: the directory a new pane may open
    // in. `requested` (empty for none) must be inside the caller's workspace;
    // otherwise `fallback` if it is, else the workspace (home when the caller
    // has none). Empty, with `error` set, when it isn't allowed.
    QString confinedDirectory(const TerminalView* caller, const QString& requested, const QString& fallback,
                              QString* error) const;
    // The task a pane works on, and its worker record; null when it's not a
    // worker.
    taskboard::Task* taskOfWorker(const QString& paneId, taskboard::Worker** worker = nullptr);
    // How a pane signs its messages: "tk3f9.2 reviewer" for a worker, its
    // name, or "pane 1a2b3c4d".
    QString senderLabel(const QString& paneId) const;
    void logToTask(taskboard::Task& task, const QString& from, const QString& to, const QString& kind,
                   const QString& text);
    void saveTask(const taskboard::Task& task);
    // As DaemonServer::lookAtWorkerFiles, for when no cortlandd runs.
    void lookAtWorkerFiles(const QString& paneId, bool mayAsk);
    // A row's proof fields (proofLevel, proofLine, proofTitle, proofText,
    // proofWhy), from what Cortland knows (proof::decide).
    void addProof(QVariantMap& row, const taskboard::Task* task, const taskboard::Worker* worker,
                  const QString& root, const QVariantMap& risk, const QString& checksText) const;
    // The proof fields from what was sent and decided on: addProof's, and a
    // kept proof's row's.
    void fillProof(QVariantMap& row, const proof::Proof& sent, proof::Signals sig, const QString& report,
                   const QString& root, const QString& checksText) const;
    QVariantMap keptRow(const QJsonObject& entry, const QDateTime& now) const;
    // A closing pane's finished proof, kept here when cortlandd doesn't keep it.
    void keepLocally(const QString& paneId);
    proof::Config proofConfig(const QString& root) const;
    QJsonObject taskJson(const taskboard::Task& task) const;
    // A worker's status as its header and the Agents panel show it:
    // {status, tone}. "needs you" when its agent stopped for the person.
    QVariantMap workerBadge(const taskboard::Worker& worker) const;
    // Adds what `paneId` leads in the queues to its header: to a task lead's
    // `tag`, or a header of its own when that's empty.
    void addQueueLead(QVariantMap& tag, const QString& paneId) const;
    static QString leadStatus(int waiting, int open);
    // Whether a queue item in `state` has work under way.
    static bool queueInProgress(const QString& state);
    // The open task a tab's lead runs, or null.
    const taskboard::Task* taskOfTab(const QString& tabId) const;
    // Why a worker's pane can't be closed yet (still working, or a worktree
    // with uncommitted changes), or empty.
    QString closeBlocker(const taskboard::Worker& worker) const;
    void handleTask(IpcConnection* c, const QString& action, const QJsonObject& r, const QString& paneId);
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
        // On the sandbox socket: only events about panes its pane may see.
        bool restricted = false;
        QString callerPane;
    };
    QList<Subscriber> m_subscribers;
    QHash<QString, QPointer<TerminalView>> m_panes;
    QStringList m_order;  // registration order, for stable listings
    QHash<QString, QJsonObject> m_lastAgentEvent;
    QHash<QString, QDateTime> m_failedAt;
    struct LastCommand {
        int exitCode = 0;
        double duration = -1;  // seconds; negative when unknown
    };
    QHash<QString, LastCommand> m_lastCommand;
    QStringList m_tabOrder;
    // cortlandd's `queue_leads`: the queues' unfinished items whose lead's
    // pane is open, each with its lead and its worker's pane.
    QList<QJsonObject> m_queueLed;
    // cortlandd's `agent_work` by pane: what its agent is doing, and for what.
    QHash<QString, QJsonObject> m_agentWork;
    QHash<QString, QVariantMap> m_telemetry;
    QHash<QString, qint64> m_telemetryAt;  // telemetry::askedAtMs of each pane's latest
    telemetry::RateCard m_rates;
    QHash<QString, QString> m_tabTitles;
    QSet<QString> m_customTitledTabs;
    // The agent session each pane is in, by the log its hooks report, and the
    // title found for each log. A title is kept for its log, so a pane that
    // moves to a new session (/clear, a second agent) drops it.
    QHash<QString, QString> m_paneLog;
    QHash<QString, QString> m_sessionTitles;
    sessionrecall::LiveTitleQueue* m_titles = nullptr;
    // The session title a tab's row shows: the focused pane's, else the first
    // titled pane's; empty when the person named the tab.
    QString sessionTitleOf(const QString& tabId, const QList<TerminalView*>& views) const;
    QHash<int, QPointer<IpcConnection>> m_pendingSplits;
    VerifyHandler m_verify;
    NarrowRunner m_runNarrow;
    BaselineRunner m_runBaseline;
    BaselineStopper m_stopBaseline;
    ProofRunner m_runProof;
    ShotRunner m_runShots;
    SiteRunner m_runSite;
    ProofAgain* m_proofAgain = nullptr;
    std::function<QString(const QString& root)> m_siteRefusal;
    std::function<bool(const QUrl&)> m_openLink;
    QString m_remoteHost;
    // Stores a proof that arrived, and starts its commands; the reply's
    // {commands, skipped, maxCommands}.
    QJsonObject takeProof(const QString& caller, proof::Proof p, const QJsonObject& request);
    // Their results, onto the caller's proof if it's still the one sent at `atMs`.
    // `shots`: they're a screenshot parts' (applyShots), not commands'.
    void proofRan(const QString& caller, qint64 atMs, const QList<proof::Ran>& results, bool shots = false);
    // Its commands wait for the checkout's checks, or start (proof::setWaiting).
    void proofWaiting(const QString& caller, qint64 atMs, bool waiting);

public:
    // cortlandd's proof_run: a pane's proof commands, run here (the proof
    // runner), where its checks run, in its checkout; the proof itself stays
    // with cortlandd. `done` gets one Ran per command.
    void runPaneProof(const QString& paneId, const QStringList& commands, int timeoutSeconds,
                      std::function<void(const QList<proof::Ran>&)> done, std::function<void(bool)> waiting,
                      const QStringList& files = {});
    // A request cortlandd forwarded to this window: a proof_run is run
    // (runPaneProof) only when cortlandd itself sent it (not restricted, no
    // peer pid); one passed on from a client is refused. A newer proof_run
    // for a pane answers the one before it "A newer proof replaced it".
    // `answer` replies to cortlandd's request; `waiting` gets the
    // proof_waiting window updates. False when `req` isn't a proof_run.
    // cortlandd's verify_narrow, verify_baseline, verify_narrow_baseline and
    // verify_baseline_stop, answered through
    // `answer`; false for any other request. Refused unless it's cortlandd's
    // own (a client's request it forwards carries a restriction or a pid).
    bool forwardedBaseline(int reqId, bool restricted, qint64 peerPid, const QJsonObject& req,
                           std::function<void(int, const QJsonObject&)> answer);
    bool forwardedProofRun(int reqId, bool restricted, qint64 peerPid, const QJsonObject& req,
                           std::function<void(int reqId, const QJsonObject& resp)> answer,
                           std::function<void(const QJsonObject& update)> waiting);
    // The connection to cortlandd dropped: its request ids start again, so
    // the runs going no longer answer anyone (forwardedProofRun).
    void dropProofForwards() {
        m_proofForwards.clear();
        ++m_proofConnection;
    }

private:
    QHash<QString, int> m_proofForwards;  // cortlandd's proof_run going, by pane
    quint64 m_proofConnection = 0;         // dropProofForwards' count
    QHash<int, QString> m_pendingNames;  // pane_split's name, by request
    QHash<int, QString> m_pendingReplaces;  // the pane it takes that name over from
    QHash<int, QString> m_pendingParents;  // pane_split's `report` caller, by request
    QHash<QString, QString> m_parentOf;     // worker pane -> the pane it reports to
    struct Mail {
        QString envelope;
        QJsonObject event;  // a worker's news: the lead's next wait takes it instead, until it's typed
    };
    QHash<QString, QList<Mail>> m_outbox;   // pane -> mail waiting to be typed in
    QSet<QString> m_flushing;               // panes with a delivery scheduled
    QHash<QString, QList<QJsonObject>> m_childEvents;  // lead -> events no wait has returned yet
    struct ChildWaiter {
        QPointer<IpcConnection> connection;
        QString lead;
        QPointer<QTimer> timer;
    };
    QList<ChildWaiter> m_childWaiters;
    // Sessions cortlandd runs with no pane (task spawn --headless), by pane
    // id, from the snapshot and session_opened/agent_state/session_exited/
    // session_closed StateEvents. One a pane here opens is skipped.
    struct Headless {
        QString sessionId;
        QString paneId;
        QJsonObject meta;
        QString state = QStringLiteral("idle");
        QDateTime changedAt;
        QDateTime startedAt;
        bool exited = false;
        int exitCode = 0;
        QVariantMap checks;  // cortlandd's (agentinbox::checksText)
    };
    // Headless sessions opened in a pane here, and when.
    QHash<QString, QDateTime> m_fromHeadless;
    std::function<bool()> m_daemonRunsChecks;
    std::function<bool()> m_daemonRunsQueueChecks;
    // cortlandd's checks of queue workers in a tab here, as Headless::checks.
    QHash<QString, QVariantMap> m_tabChecks;
    QSet<QString> m_askedChecks;  // checksNeedAnswer was emitted for their last turn
    std::function<QVariantMap(const QString&)> m_riskSummary;
    std::function<QStringList(const QString&)> m_turnFiles;
    // The last proof each pane that isn't a task's worker sent (proof::toJson).
    QHash<QString, QJsonObject> m_paneProofs;
    // Panes whose mail cortlandd holds for unsent text there, and whether
    // their notice has been shown (one the person closed stays closed).
    QHash<QString, bool> m_mailHeld;
    QList<QJsonObject> m_keptProofs;
    prooffiles::Keeper m_proofFiles;  // of the proofs taken here
    // Deletes the files of the ones that can't be opened any more.
    void tidyProofFiles();
    std::function<bool()> m_daemonKeepsProofs;
    std::function<void(const QString&)> m_dismissKept;
    // What the inbox last knew of each pane showing proof, for keepLocally
    // once the pane is gone.
    mutable QHash<QString, keptproof::Pane> m_proofPanes;
    // keptproof::agentName of a pane here, or of a headless session.
    QString agentIn(const QString& paneId) const;
    // `[proof]` by checkout, with the verify.toml's modification time it was read at.
    mutable QHash<QString, std::pair<qint64, proof::Config>> m_proofConfigs;
    QHash<QString, Headless> m_headless;
    QHash<QString, QVariantMap> m_releasedChecks;  // whose pane hasn't attached yet
    void passOnReleasedChecks(const QString& paneId);
    QStringList m_headlessOrder;
    // The pane of each other session cortlandd has, by session id: from its
    // snapshot, and those other windows open since. Some are open here too.
    QHash<QString, QString> m_sessionPanes;
    // Whether a task's worker is running somewhere to go to: a pane here, no
    // pane (headless), or a pane of another window.
    bool workerOpen(const taskboard::Worker& w) const;
    void applyHeadlessAgentState(Headless& h, const QJsonObject& agentState);
    // When each pane here joined, for its row's running time.
    QHash<QString, QDateTime> m_registeredAt;
    // A pane here that makes its session a pane: not the agent view's.
    TerminalView* paneHere(const QString& paneId) const;
    QString m_agentViewPane;
    AgentInboxModel* m_inboxModel = nullptr;
    bool m_inboxRefreshQueued = false;
    QHash<QString, taskboard::Task> m_tasks;  // by task id
    QHash<int, QString> m_pendingWorkers;     // pane_split request -> "task worker-id"
    int m_nextRequest = 1;
    QString m_currentPaneId;
    ApprovalDesk* m_desk = nullptr;
};
