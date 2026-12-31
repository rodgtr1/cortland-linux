#pragma once

#include <QJsonObject>
#include <QElapsedTimer>
#include <QFont>
#include <QPointer>
#include <QQuickItem>

#include "panelaunch.h"
#include "links.h"

#include <optional>
#include <QStringList>
#include <QSet>
#include <QTimer>

#include <QStringDecoder>

#include "agentstate.h"
#include "gitbranch.h"
#include <QFutureWatcher>
#include "serverbanner.h"
#include "streamscanner.h"
#include "terminalcore.h"

class PtyBackend;

// A finished shell command, from OSC 133 C (command line) to D (exit code).
struct CommandRecord {
    QString command;
    int exitCode = 0;
    double duration = -1;  // seconds; negative when unknown
    QString output;
};
class Theme;
class QSGTextNode;

// A terminal pane: a pty, a TerminalCore, and a scene-graph renderer.
//
// Rendering: each frame the engine's render state is copied into a Frame on
// the GUI thread (updatePolish), then drawn in updatePaintNode. Text goes
// through Qt's QSGTextNode, so shaping, fallback fonts, and color emoji come
// from Qt. Each row has its own text node, rebuilt only when that row's
// content hash changes. Box-drawing glyphs, backgrounds, decorations, and
// the cursor are plain colored geometry.
class TerminalView : public QQuickItem {
    Q_OBJECT
    Q_PROPERTY(QString title READ title NOTIFY titleChanged)
    Q_PROPERTY(QString workingDirectory READ workingDirectory WRITE setWorkingDirectory NOTIFY workingDirectoryChanged)
    Q_PROPERTY(QString command READ command WRITE setCommand)
    Q_PROPERTY(QStringList environment READ environment WRITE setEnvironment)
    Q_PROPERTY(QString fontFamily READ fontFamily WRITE setFontFamily NOTIFY metricsChanged)
    Q_PROPERTY(qreal fontSize READ fontSize WRITE setFontSize NOTIFY metricsChanged)
    Q_PROPERTY(int padding READ padding WRITE setPadding NOTIFY metricsChanged)
    Q_PROPERTY(Theme* theme READ theme WRITE setTheme)
    Q_PROPERTY(int columns READ columns NOTIFY gridChanged)
    Q_PROPERTY(int rows READ rows NOTIFY gridChanged)
    // Another window owns this session's PTY size (Step 4c): the pane renders
    // at that size, clipped, and shows this text ("120x40, sized by <label>")
    // as a badge. Empty when this window owns the size.
    Q_PROPERTY(QString sizeBadge READ sizeBadge NOTIFY sizeOverrideChanged)
    // Rows of the grid drawn. While another window owns the size this leaves
    // at least one row of the view free below them, where the badge goes,
    // so the badge never covers terminal text.
    Q_PROPERTY(int shownRows READ shownRows NOTIFY shownRowsChanged)
    Q_PROPERTY(qreal cellWidth READ cellWidth NOTIFY metricsChanged)
    Q_PROPERTY(qreal cellHeight READ cellHeight NOTIFY metricsChanged)
    Q_PROPERTY(qreal scrollPosition READ scrollPosition NOTIFY scrollChanged)
    Q_PROPERTY(qreal scrollSize READ scrollSize NOTIFY scrollChanged)
    Q_PROPERTY(bool scrolledBack READ scrolledBack NOTIFY scrollChanged)
    Q_PROPERTY(bool running READ running NOTIFY runningChanged)
    Q_PROPERTY(bool connecting READ connecting NOTIFY runningChanged)
    Q_PROPERTY(bool hasSelection READ hasSelection NOTIFY selectionChanged)
    Q_PROPERTY(qint64 scrollbackLines READ scrollbackLines WRITE setScrollbackLines)
    Q_PROPERTY(bool cursorBlink READ cursorBlink WRITE setCursorBlink)
    Q_PROPERTY(QString cursorShape READ cursorShape WRITE setCursorShape)
    Q_PROPERTY(qreal backgroundOpacity READ backgroundOpacity WRITE setBackgroundOpacity)
    Q_PROPERTY(bool clipboardWrite MEMBER m_clipboardWrite)
    // [behavior] keys, as on the Mac.
    Q_PROPERTY(bool scrollOnOutput MEMBER m_scrollOnOutput)
    Q_PROPERTY(bool scrollOnKeystroke MEMBER m_scrollOnKeystroke)
    Q_PROPERTY(bool mouseAutohide MEMBER m_mouseAutohide)
    Q_PROPERTY(bool audibleBell MEMBER m_audibleBell)
    Q_PROPERTY(bool allowHyperlinks MEMBER m_allowHyperlinks)
    Q_PROPERTY(bool boldIsBright READ boldIsBright WRITE setBoldIsBright)
    Q_PROPERTY(QString shellProgram MEMBER m_shellProgram)
    Q_PROPERTY(QStringList shellArgs MEMBER m_shellArgs)
    Q_PROPERTY(bool shellIntegration MEMBER m_shellIntegration)
    Q_PROPERTY(bool dimmed READ dimmed WRITE setDimmed)
    Q_PROPERTY(QString paneId READ paneId WRITE setPaneId NOTIFY paneIdChanged)
    Q_PROPERTY(QString tabId READ tabId WRITE setTabId NOTIFY tabIdChanged)
    // The name the person or an agent gave this pane, for addressing it in
    // cortland-ctl in place of its id. Empty when unnamed.
    Q_PROPERTY(QString paneName READ paneName WRITE setPaneName NOTIFY paneNameChanged)
    // Stable cortlandd session id for this pane, persisted in session.json so
    // a relaunch reattaches instead of starting a new shell.
    Q_PROPERTY(QString daemonSessionId READ daemonSessionId WRITE setDaemonSessionId NOTIFY daemonSessionIdChanged)
    // Attaches to daemonSessionId only to show it for a while: a headless
    // session stays headless (the Agents inbox's agent view). Set before
    // the pane starts.
    Q_PROPERTY(bool keepHeadless MEMBER m_keepHeadless NOTIFY keepHeadlessChanged)
    Q_PROPERTY(bool daemonBacked READ daemonBacked NOTIFY runningChanged)
    Q_PROPERTY(bool reattachedExited READ reattachedExited NOTIFY runningChanged)
    Q_PROPERTY(bool attachFailed READ attachFailed NOTIFY runningChanged)
    Q_PROPERTY(QStringList argv MEMBER m_argv)
    Q_PROPERTY(QString agentState READ agentState NOTIFY agentStateChanged)
    // The git repository the pane's directory is in, and its branch; empty
    // outside a repository. Refreshed when the directory changes and at
    // every prompt, so a checkout shows up as soon as it finishes.
    Q_PROPERTY(QString repoRoot READ repoRoot NOTIFY branchChanged)
    Q_PROPERTY(QString branch READ branch NOTIFY branchChanged)
    Q_PROPERTY(bool inWorktree READ inWorktree NOTIFY branchChanged)
    Q_PROPERTY(QString notice READ notice NOTIFY noticeChanged)
    // A local server that just started here, offered for a while: its URL, and
    // how to name it. Empty when there is none to offer.
    Q_PROPERTY(QString serverUrl READ serverUrl NOTIFY serverUrlChanged)
    Q_PROPERTY(QString serverLabel READ serverLabel NOTIFY serverUrlChanged)
    // Sandboxed panes (sandbox.h): set before the pane starts. Without bwrap
    // a sandboxed pane refuses to start rather than run unsandboxed;
    // sandboxRoot is the workspace mounted read-write once it has started.
    Q_PROPERTY(bool sandboxed READ sandboxed WRITE setSandboxed NOTIFY sandboxedChanged)
    Q_PROPERTY(bool sandboxAllowNetwork READ sandboxAllowNetwork WRITE setSandboxAllowNetwork NOTIFY sandboxedChanged)
    Q_PROPERTY(bool sandboxHostsLimited READ sandboxHostsLimited NOTIFY sandboxedChanged)
    Q_PROPERTY(QStringList sandboxHosts READ sandboxHostList NOTIFY sandboxedChanged)
    // "open", "listed" (only sandboxHosts) or "offline"; empty when not sandboxed.
    Q_PROPERTY(QString sandboxNetworkMode READ sandboxNetworkMode NOTIFY sandboxedChanged)
    // The hosts its sandbox refused, as cortlandd describes them
    // (Sandbox::describeRefused), and refusals of ones no longer listed.
    Q_PROPERTY(QVariantList refusedHosts READ refusedHosts NOTIFY refusedHostsChanged)
    Q_PROPERTY(int refusedDropped READ refusedDropped NOTIFY refusedHostsChanged)
    // [sandbox] allow_hosts, for the start: whether it's there, and its hosts.
    Q_PROPERTY(bool sandboxAllowHostsOnly MEMBER m_sandboxAllowHostsOnly)
    Q_PROPERTY(QStringList sandboxAllowHosts MEMBER m_sandboxAllowHosts)
    Q_PROPERTY(QString sandboxRoot READ sandboxRoot NOTIFY sandboxedChanged)
    // What a started sandboxed pane can reach, {root, gitCommonDir} (root ""
    // when no workspace is mounted); empty otherwise. Passed as another
    // pane's sandboxConfine, it gives that pane the same workspace.
    Q_PROPERTY(QVariantMap sandboxScope READ sandboxScope NOTIFY sandboxedChanged)
    // Set before start: the new pane's workspace is exactly `root` (and its
    // git directory `gitCommonDir`, resolved from root when the key is
    // absent), never one worked out from its start directory, which a
    // program in another sandbox may have chosen (OSC 7). A start directory
    // outside root becomes root.
    Q_PROPERTY(QVariantMap sandboxConfine READ sandboxConfine WRITE setSandboxConfine)
    // [sandbox] extra_rw / extra_ro / env, and [[sandbox.profile]].
    Q_PROPERTY(QStringList sandboxExtraRw MEMBER m_sandboxExtraRw)
    Q_PROPERTY(QStringList sandboxExtraRo MEMBER m_sandboxExtraRo)
    Q_PROPERTY(QStringList sandboxEnv MEMBER m_sandboxEnv)
    // A queue worker's pane: its workspace is trusted in the sandbox's copy of
    // ~/.claude.json (panelaunch::Request::sandboxTrustWorkspace).
    Q_PROPERTY(bool sandboxTrustWorkspace MEMBER m_sandboxTrustWorkspace)
    // cortlandd's name for the request this pane was opened for (pane_split's
    // spawn_token), kept in its session's metadata.
    Q_PROPERTY(QString spawnToken MEMBER m_spawnToken)
    Q_PROPERTY(QVariantList sandboxProfiles MEMBER m_sandboxProfiles)

public:
    explicit TerminalView(QQuickItem* parent = nullptr);
    ~TerminalView() override;

    QString title() const { return m_title; }
    QString workingDirectory() const;
    void setWorkingDirectory(const QString& dir);
    QString command() const { return m_command; }
    void setCommand(const QString& c) { m_command = c; }
    QStringList environment() const { return m_environment; }
    void setEnvironment(const QStringList& e) { m_environment = e; }
    QString fontFamily() const { return m_font.family(); }
    void setFontFamily(const QString& f);
    qreal fontSize() const { return m_font.pointSizeF(); }
    void setFontSize(qreal s);
    bool boldIsBright() const { return m_boldIsBright; }
    void setBoldIsBright(bool on);
    int padding() const { return m_padding; }
    void setPadding(int p);
    Theme* theme() const { return m_theme; }
    void setTheme(Theme* theme);
    int columns() const { return m_cols; }
    int rows() const { return m_rows; }
    // The grid that fits the view, which is what the PTY is told; columns()
    // and rows() differ from it only while another window owns the size.
    int viewColumns() const { return m_viewCols; }
    int viewRows() const { return m_viewRows; }
    // Renders at `cols` x `rows` (another window's PTY size) without
    // resizing the PTY, until clearSizeOverride(). `badge` labels it.
    void setSizeOverride(int cols, int rows, const QString& badge);
    void clearSizeOverride() { setSizeOverride(0, 0, QString()); }
    QString sizeBadge() const { return m_sizeBadge; }
    // How many frames have been copied from the engine, for tests.
    quint64 frameSerial() const { return m_frameSerial; }
    int shownRows() const;
    qreal cellWidth() const { return m_cellW; }
    qreal cellHeight() const { return m_cellH; }
    qreal scrollPosition() const;
    qreal scrollSize() const;
    bool scrolledBack() const { return !m_scroll.atBottom(); }
    bool running() const { return m_running; }
    bool connecting() const { return m_connecting; }
    bool hasSelection() const { return m_hasSelection; }
    qint64 scrollbackLines() const { return m_scrollbackLines; }
    void setScrollbackLines(qint64 lines);
    bool cursorBlink() const { return m_cursorBlinkEnabled; }
    void setCursorBlink(bool on);
    QString cursorShape() const { return m_cursorShape; }
    void setCursorShape(const QString& shape);
    qreal backgroundOpacity() const { return m_opacity; }
    void setBackgroundOpacity(qreal o);
    bool dimmed() const { return m_dimmed; }
    void setDimmed(bool d);

    TerminalCore* core() const { return m_core; }
    QString paneId() const { return m_paneId; }
    void setPaneId(const QString& id);
    QString tabId() const { return m_tabId; }
    void setTabId(const QString& id);
    QString paneName() const { return m_paneName; }
    void setPaneName(const QString& name) {
        if (name == m_paneName) return;
        m_paneName = name;
        emit paneNameChanged();
    }
    QString daemonSessionId() const { return m_daemonSessionId; }
    void setDaemonSessionId(const QString& id) {
        if (id == m_daemonSessionId || m_started) return;
        m_daemonSessionId = id;
        emit daemonSessionIdChanged();
    }
    bool daemonBacked() const;
    // Showing its session's past output again, on attaching to it.
    bool replaying() const;
    bool reattachedExited() const { return m_reattachedExited; }
    // Its process has ended (or its session was gone when it reattached),
    // though the pane may stay on screen. Such a pane holds no name: a new
    // pane can take it over (panenames::holderOf).
    bool processExited() const { return m_exited || m_reattachedExited || m_attachFailed; }
    bool attachFailed() const { return m_attachFailed; }
    Q_INVOKABLE void closeSession();
    void pauseForDisplacement();
    void resumeFromDisplacement();
    QString agentState() const { return m_agent->stateName(); }
    AgentStateDetector* agent() const { return m_agent; }
    QString notice() const { return m_notice; }
    // The pid of the pane's root process (shell or worker; bwrap in a
    // sandboxed pane); 0 before start.
    Q_INVOKABLE qint64 processId() const;
    bool sandboxed() const { return m_sandboxed; }
    void setSandboxed(bool on);
    bool sandboxAllowNetwork() const { return m_sandboxAllowNetwork; }
    void setSandboxAllowNetwork(bool on);
    // The workspace mounted read-write; empty when none is (an empty-home
    // sandbox) or the pane isn't sandboxed.
    QString sandboxRoot() const { return m_sandboxed ? m_sandboxRoot : QString(); }
    // The proof folder this pane was started with (proofdir.h); empty for one
    // attached again, whose edits cortlandd decides.
    QString proofDir() const { return m_proofDir; }
    QVariantMap sandboxScope() const;
    QVariantMap sandboxConfine() const { return m_sandboxConfine; }
    void setSandboxConfine(const QVariantMap& confine);
    // The only hosts it can reach (allow_hosts); nullopt when it's offline, not
    // limited, or not sandboxed.
    std::optional<QStringList> sandboxHosts() const { return m_sandboxed ? m_sandboxHosts : std::nullopt; }
    bool sandboxHostsLimited() const { return sandboxHosts().has_value(); }
    QString sandboxNetworkMode() const;
    QVariantList refusedHosts() const { return m_refusedHosts; }
    int refusedDropped() const { return m_refusedDropped; }
    // From an object with refused_hosts and refused_dropped; without them, none.
    void setRefusedHosts(const QJsonObject& from);
    QStringList sandboxHostList() const { return sandboxHosts().value_or(QStringList()); }
    // bwrap's arguments once a sandboxed pane has started (pane_sandbox_info).
    // Its repository's git config was mounted read-only when it started, so
    // git may run on the workspace out here. As of the start, also after
    // reattaching (from the session's metadata): never worked out again from
    // what the sandbox has since put there.
    bool sandboxGitConfigProtected() const { return m_sandboxed && m_sandboxGitConfigProtected; }
    // Where Cortland may run git for this pane by itself: its folder, or a
    // sandboxed pane's workspace if its git config is protected, else empty.
    QString gitDirectory() const;
    QStringList sandboxArgs() const { return m_sandboxed ? m_sandboxArgs : QStringList(); }
    // What a check run for this pane's agent is sandboxed with: the pane's own
    // arguments or, for one reattached to, the same sandbox built again.
    QStringList checkSandboxArgs() const;
    // The agent's state, from cortlandd ({state, changedAtMs, hookAuthoritative}).
    // While the pane is still attaching it waits: the Attached reply, which has
    // the turn under way, goes first.
    void applyDaemonAgentState(const QJsonObject& state);
    // While the state cortlandd gave on attaching is taken on: the turn it's in
    // (TurnCoordinator::savePane), if it began before.
    QJsonObject attachedTurn() const { return m_attachedTurn; }
    bool isWorker() const { return !m_argv.isEmpty(); }
    // Milliseconds since the person last pressed a key in this pane; -1 if
    // never. Messages from other agents wait while someone is typing.
    qint64 msSinceKey() const { return m_lastKey.isValid() ? m_lastKey.elapsed() : -1; }
    // Whether the person has typed or pasted something here that they
    // haven't sent yet (no Enter, Ctrl+C, Ctrl+U, or Esc since). A message
    // typed in now would be glued onto their text and sent with it.
    bool hasUnsentInput() const { return m_unsent; }
    // A notice shown across the top of the pane (empty hides it).
    void setNotice(const QString& notice) {
        if (notice == m_notice) return;
        m_notice = notice;
        emit noticeChanged();
    }

    // --- automation (docs/protocol.md §10) ---
    // The bottom 12 rows of the screen, optionally the last `lines` of them.
    QString readVisible(int lines = 0) const;
    struct RecentRead {
        QString text;
        QString cursor;
        bool truncated = false;
    };
    RecentRead readRecent(int lines, const QString& since) const;
    QList<CommandRecord> commandRecords(int lines = 0) const;
    // True when `match` is in the retained output or on screen.
    bool outputContains(const QString& match) const;
    // The retained output with CSI sequences removed (wait_output's seed).
    QString matcherText() const { return StreamScanner::stripCsi(m_raw); }
    // Writes a named key (enter, tab, escape, up, ctrl-c, ...). False for an
    // unknown name.
    bool sendKeyName(const QString& key);
    // An agent_status report from the socket.
    void reportAgentStatus(const QString& token, int protocolVersion);
    Q_INVOKABLE void dismissNotice();
    QString serverUrl() const { return m_serverUrl; }
    QString serverLabel() const { return ServerBannerDetector::label(m_serverUrl); }
    Q_INVOKABLE void dismissServer() { setServerUrl({}); }
    PtyBackend* pty() const { return m_pty; }

    Q_INVOKABLE void sendText(const QString& text);
    Q_INVOKABLE void paste(const QString& text);
    Q_INVOKABLE void pasteClipboard();
    Q_INVOKABLE void copySelection();
    Q_INVOKABLE void scrollToFraction(qreal fraction);
    Q_INVOKABLE void scrollPage(int direction);
    Q_INVOKABLE void jumpToPrompt(int direction);
    QString repoRoot() const { return m_repoRoot; }
    QString branch() const { return m_branch; }
    bool inWorktree() const { return m_inWorktree; }
    Q_INVOKABLE void refreshBranch();
    // Find in this pane's scrollback; returns {index, total} for the find bar.
    Q_INVOKABLE QVariantMap find(const QString& needle, int direction);
    Q_INVOKABLE void endFind();
    Q_INVOKABLE QString visibleText() const;
    Q_INVOKABLE void zoom(qreal delta);
    Q_INVOKABLE void resetZoom();
    // True when something other than the shell is in the foreground, so
    // closing the pane would interrupt it.
    Q_INVOKABLE bool hasRunningProcess() const;
    // True when this pane should stay alive across quit (a running command
    // pane, or a shell with a foreground process).
    Q_INVOKABLE bool isBusySession() const;
    Q_INVOKABLE QString foregroundProcess() const;

signals:
    void titleChanged();
    void workingDirectoryChanged();
    void metricsChanged();
    void gridChanged();
    void scrollChanged();
    void runningChanged();
    void selectionChanged();
    void finished(int exitCode);
    void bell();
    void unknownOsc(const QString& content);
    void semanticPrompt(int kind, int exitCode, bool hasExitCode);
    void promptReturned();
    void desktopNotification(const QString& title, const QString& body);
    // Ctrl+click on a file path: open it in the editor, at `line` when given.
    void fileActivated(const QString& path, int line, int column);
    void outputReceived(const QByteArray& data);
    void linkActivated(const QString& url);
    void paneIdChanged();
    void tabIdChanged();
    void paneNameChanged();
    void daemonSessionIdChanged();
    void keepHeadlessChanged();
    void sizeOverrideChanged();
    void shownRowsChanged();
    void agentStateChanged();
    void branchChanged();
    void noticeChanged();
    void serverUrlChanged();
    void sandboxedChanged();
    void refusedHostsChanged();
    // A shell command finished (OSC 133 D). `recorded` is false when no C
    // mark preceded it, so `command` is the previous record's or empty.
    void commandCompleted(const QString& command, int exitCode, double duration, bool recorded);
    // Output with CSI sequences removed, chunk by chunk, for output waits.
    void matcherOutput(const QString& text);

protected:
    void componentComplete() override;
    void geometryChange(const QRectF& newGeometry, const QRectF& oldGeometry) override;
    void itemChange(ItemChange change, const ItemChangeData& value) override;
    void updatePolish() override;
    QSGNode* updatePaintNode(QSGNode* old, UpdatePaintNodeData*) override;
    void releaseResources() override;

    void keyPressEvent(QKeyEvent* event) override;
    void keyReleaseEvent(QKeyEvent* event) override;
    void inputMethodEvent(QInputMethodEvent* event) override;
    QVariant inputMethodQuery(Qt::InputMethodQuery query) const override;
    void mousePressEvent(QMouseEvent* event) override;
    void mouseMoveEvent(QMouseEvent* event) override;
    void mouseReleaseEvent(QMouseEvent* event) override;
    void mouseDoubleClickEvent(QMouseEvent* event) override;
    void hoverMoveEvent(QHoverEvent* event) override;
    void wheelEvent(QWheelEvent* event) override;
    // Files and images dropped on the pane are typed into it as quoted
    // paths, whichever pane has focus (droppaths.h).
    void dragEnterEvent(QDragEnterEvent* event) override;
    void dragMoveEvent(QDragMoveEvent* event) override;
    void dropEvent(QDropEvent* event) override;
    void focusInEvent(QFocusEvent* event) override;
    void focusOutEvent(QFocusEvent* event) override;

private:
    void start();
    void attachBackend(PtyBackend* backend);
    void onDaemonStarted(class DaemonPty* daemon);
    void onDaemonStartFailed(class DaemonPty* daemon, QString err);
    void onDaemonAttached(class DaemonPty* daemon);
    void rebuildSandboxArgs();
    panelaunch::ConfigFields launchConfig() const;
    void onDaemonAttachFailed(class DaemonPty* daemon, const QString& targetSid, QString err);
    void startAtFallbackSize();
    void handleOutput(const QByteArray& data);
    void userInput(const QByteArray& bytes);
    void finishRecord(int exitCode);
    QStringList paneEnvironment() const;
    // The pane's shell: the root process, or the first one inside bwrap.
    pid_t shellPid() const;
    void updateMetrics();
    void relayout();
    void requestFrame();
    // requestFrame for new output: at most one frame every kOutputFrameMs.
    void requestOutputFrame();
    static constexpr qint64 kOutputFrameMs = 16;
    static constexpr int kFallbackStartMs = 200;
    QString m_repoRoot;
    QString m_branch;
    // The branch read in flight, and whether another was asked for meanwhile.
    QFutureWatcher<git::HeadInfo>* m_branchWatcher = nullptr;
    bool m_branchPending = false;
    bool m_inWorktree = false;
    void applyTheme();
    void resetBlink();
    void refreshScroll();
    bool sendKey(QKeyEvent* event, GhosttyKeyAction action);
    QPoint cellAt(QPointF pos) const;
    void resizeCore();
    bool reportMouse(GhosttyMouseAction action, Qt::MouseButton button, Qt::KeyboardModifiers mods,
                     QPointF pos, Qt::MouseButtons held);
    // What Ctrl+click on `cell` opens: an OSC 8 link, else the path or URL
    // under it, read across soft-wrapped rows (links.h).
    std::optional<links::Target> linkTargetAt(QPoint cell) const;
    bool isGridSafe(char32_t cp);

    TerminalCore* m_core = nullptr;
    PtyBackend* m_pty = nullptr;
    QPointer<Theme> m_theme;
    Frame m_frame;
    bool m_frameDirty = true;
    quint64 m_renderGeneration = 1;  // bumps when fonts or colors change

    QFont m_font;
    qreal m_baseFontSize = 11;
    QString m_command;
    QStringList m_environment;
    QString m_startDirectory;
    QString m_oscDirectory;
    QString m_title;
    qreal m_cellW = 8, m_cellH = 16, m_ascent = 12, m_line = 1, m_underlineY = 14;
    qreal m_dpr = 1;
    // What the engine was last sized to (device pixels), so a scale change
    // alone resizes it too.
    int m_coreCols = -1, m_coreRows = -1, m_coreCellW = -1, m_coreCellH = -1, m_corePadding = -1;
    int m_cols = 80, m_rows = 24;
    int m_viewCols = 80, m_viewRows = 24;
    int m_overrideCols = 0, m_overrideRows = 0;
    QString m_sizeBadge;
    // Rows scrolled off the top while rendering a taller foreign size, so
    // the cursor stays in view.
    int m_paintOffsetRows = 0;
    // The engine's whole grid while another window owns the size; m_frame
    // then holds the part that fits the view.
    Frame m_fullFrame;
    int m_lastShownRows = -1;
    void applyGrid();
    void clipFrameToView(Frame& f);
    int m_padding = 8;
    struct PendingLaunch {
        QString program;
        QStringList args;
        QString dir;
        QStringList env;
    };
    std::optional<PendingLaunch> m_pendingLaunch;
    bool m_running = false;
    bool m_exited = false;  // its process finished
    bool m_connecting = false;
    bool m_started = false;
    bool m_hasSelection = false;
    qint64 m_scrollbackLines = 10000;
    ScrollState m_scroll;
    qreal m_wheelAccumulator = 0;

    bool m_selecting = false;
    // Buttons whose last press switched to this pane from another one of the
    // window: that click isn't reported to the program.
    Qt::MouseButtons m_focusClick;
    // A Ctrl+click that opened a link: its motion and release go nowhere.
    bool m_linkClick = false;
    // The last hover's answer, so holding Ctrl over one cell doesn't stat a
    // file on every pixel of motion.
    mutable QPoint m_hoverCell{-1, -1};
    mutable bool m_hoverIsLink = false;
    bool m_cursorBlinkEnabled = true;
    bool m_blinkOn = true;
    QTimer m_blinkTimer;
    QTimer m_outputFrameTimer;
    QTimer m_fallbackStartTimer;
    QElapsedTimer m_lastFrame;
    QString m_preedit;
    QHash<char32_t, bool> m_safeCache;
    // Keys whose press reached the program; a release is sent only for these,
    // so a key that triggered an app shortcut never reports a stray release.
    QSet<int> m_pressedKeys;
    QString m_cursorShape = "block";
    qreal m_opacity = 1.0;
    bool m_dimmed = false;  // another pane of the tab is the focused one
    bool m_clipboardWrite = true;
    bool m_scrollOnOutput = false;
    bool m_scrollOnKeystroke = true;
    bool m_mouseAutohide = true;
    bool m_audibleBell = false;
    // The pointer is hidden while typing, until the mouse really moves (Qt
    // re-sends hover events at the same spot when the scene changes).
    bool m_pointerHidden = false;
    QPointF m_pointerHiddenAt;
    void hidePointerWhileTyping();
    void ringBell();
    bool m_allowHyperlinks = true;
    bool m_boldIsBright = false;
    QString m_shellProgram;
    QStringList m_shellArgs;
    bool m_shellIntegration = true;

    QString m_paneId;
    QString m_tabId;
    QString m_paneName;
    QString m_daemonSessionId;
    bool m_keepHeadless = false;
    bool m_reattachedExited = false;
    QJsonObject m_attachedTurn;
    QList<QJsonObject> m_waitingStates;  // came while attaching
    void restoreAgentState(const QJsonObject& state);
    bool m_attachFailed = false;
    bool m_scopedToSelf = false;
    QElapsedTimer m_lastKey;
    bool m_unsent = false;
    QStringList m_argv;
    QString m_notice;
    ServerBannerDetector m_serverBanner;
    QString m_serverUrl;
    QTimer m_serverTimer{this};  // takes the offer away
    void setServerUrl(const QString& url);
    void offerServer(const QString& output);
    bool m_staleWarned = false;
    bool m_sandboxed = false;
    bool m_sandboxAllowNetwork = true;
    QString m_sandboxRoot;
    QString m_sandboxGitCommonDir;
    bool m_sandboxGitConfigProtected = false;
    QVariantMap m_sandboxConfine;
    std::optional<QStringList> m_sandboxHosts;
    QVariantList m_refusedHosts;
    int m_refusedDropped = 0;
    bool m_sandboxAllowHostsOnly = false;
    QStringList m_sandboxAllowHosts;
    QStringList m_sandboxExtraRw;
    QStringList m_sandboxExtraRo;
    QStringList m_sandboxEnv;
    bool m_sandboxTrustWorkspace = false;
    QString m_spawnToken;
    QVariantList m_sandboxProfiles;
    QStringList m_sandboxArgs;
    QStringList m_rebuiltSandboxArgs;  // checkSandboxArgs, after reattaching
    QString m_claudeStateCopy;
    QString m_proofDir;
    mutable pid_t m_shellPid = 0;
    AgentStateDetector* m_agent = nullptr;
    StreamScanner m_scanner;
    QStringDecoder m_decoder{QStringDecoder::Utf8};
    // For the command being recorded (CommandRecord::output).
    QStringDecoder m_outputDecoder{QStringDecoder::Utf8};
    // The rolling raw output buffer behind pane_read's cursor: `m_total` is
    // every UTF-8 byte ever appended, `m_dropped` the bytes trimmed off the
    // front, so m_dropped + utf8(m_raw) == m_total.
    QString m_raw;
    // The selection's text as of the last output check, while
    // selectionGeneration() still matches.
    QString m_selectionCheckText;
    // Bumped whenever m_frame is replaced; the paint node rebuilds the grid's
    // geometry only when it (or the metrics) changed.
    quint64 m_frameSerial = 0;
    quint64 m_selectionCheckGeneration = 0;
    bool m_selectionCheckValid = false;
    qint64 m_total = 0;
    qint64 m_dropped = 0;
    // Main-screen text saved when a full-screen program switched to the
    // alternate screen, which the engine can't format while it is active.
    QString m_mainHistory;
    QList<CommandRecord> m_records;
    bool m_recording = false;
    CommandRecord m_current;
    QElapsedTimer m_commandClock;
};
