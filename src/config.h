#pragma once

#include <QFileSystemWatcher>
#include <QObject>
#include <QStringList>
#include <QTimer>
#include <QVariantMap>

// ~/.config/cortland/config.toml, the same schema as the Mac app, reloaded
// live. A file that fails to parse is ignored (the last good values stay)
// until it parses again, so a half-saved edit never resets anything.
class Config : public QObject {
    Q_OBJECT
    Q_PROPERTY(QString fontFamily READ fontFamily NOTIFY changed)
    Q_PROPERTY(qreal fontSize READ fontSize NOTIFY changed)
    Q_PROPERTY(QString cursorShape READ cursorShape NOTIFY changed)
    Q_PROPERTY(bool cursorBlink READ cursorBlink NOTIFY changed)
    Q_PROPERTY(int padding READ padding NOTIFY changed)
    Q_PROPERTY(qreal opacity READ opacity NOTIFY changed)
    Q_PROPERTY(qint64 scrollbackLines READ scrollbackLines NOTIFY changed)
    Q_PROPERTY(bool allowHyperlinks READ allowHyperlinks NOTIFY changed)
    Q_PROPERTY(bool clipboardWrite READ clipboardWrite NOTIFY changed)
    Q_PROPERTY(bool restoreSession READ restoreSession NOTIFY changed)
    Q_PROPERTY(bool keepRunningOnQuit READ keepRunningOnQuit NOTIFY changed)
    Q_PROPERTY(bool confirmClose READ confirmClose NOTIFY changed)
    Q_PROPERTY(bool scrollOnOutput READ scrollOnOutput NOTIFY changed)
    Q_PROPERTY(bool scrollOnKeystroke READ scrollOnKeystroke NOTIFY changed)
    Q_PROPERTY(bool mouseAutohide READ mouseAutohide NOTIFY changed)
    Q_PROPERTY(bool audibleBell READ audibleBell NOTIFY changed)
    Q_PROPERTY(QString shellProgram READ shellProgram NOTIFY changed)
    Q_PROPERTY(QStringList shellArgs READ shellArgs NOTIFY changed)
    Q_PROPERTY(QString defaultCwd READ defaultCwd NOTIFY changed)
    Q_PROPERTY(bool shellIntegration READ shellIntegration NOTIFY changed)
    Q_PROPERTY(QString approvalMode READ approvalMode NOTIFY changed)
    Q_PROPERTY(qreal uiScale READ uiScale NOTIFY changed)
    Q_PROPERTY(bool agentAvatars READ agentAvatars NOTIFY changed)
    Q_PROPERTY(qreal editorFontSize READ editorFontSize NOTIFY changed)
    Q_PROPERTY(qreal sidebarFontSize READ sidebarFontSize NOTIFY changed)
    Q_PROPERTY(qreal sidebarTextScale READ sidebarTextScale NOTIFY changed)
    Q_PROPERTY(qreal diffFontSize READ diffFontSize NOTIFY changed)
    Q_PROPERTY(bool editorBuiltin READ editorBuiltin NOTIFY changed)
    Q_PROPERTY(QString editorFontFamily READ editorFontFamily NOTIFY changed)
    Q_PROPERTY(bool editorWordWrap READ editorWordWrap NOTIFY changed)
    Q_PROPERTY(bool editorLiveReload READ editorLiveReload NOTIFY changed)
    Q_PROPERTY(bool editorMarkdownReadMode READ editorMarkdownReadMode NOTIFY changed)
    Q_PROPERTY(bool boldIsBright READ boldIsBright NOTIFY changed)
    Q_PROPERTY(bool sandboxEnabled READ sandboxEnabled NOTIFY changed)
    Q_PROPERTY(bool sandboxAutoApprove READ sandboxAutoApprove NOTIFY changed)
    Q_PROPERTY(bool sandboxAllowNetwork READ sandboxAllowNetwork NOTIFY changed)
    Q_PROPERTY(bool sandboxHostsLimited READ sandboxHostsLimited NOTIFY changed)
    Q_PROPERTY(QStringList sandboxHosts READ sandboxHosts NOTIFY changed)
    Q_PROPERTY(QStringList sandboxExtraRw READ sandboxExtraRw NOTIFY changed)
    Q_PROPERTY(QStringList sandboxExtraRo READ sandboxExtraRo NOTIFY changed)
    Q_PROPERTY(QStringList sandboxEnv READ sandboxEnv NOTIFY changed)
    Q_PROPERTY(QVariantList sandboxProfiles READ sandboxProfiles NOTIFY changed)
    Q_PROPERTY(bool remoteEnabled READ remoteEnabled NOTIFY changed)
    Q_PROPERTY(QStringList remoteAllowedLogins READ remoteAllowedLogins NOTIFY changed)
    Q_PROPERTY(QStringList remoteAllowedOrigins READ remoteAllowedOrigins NOTIFY changed)
    Q_PROPERTY(QVariantList remoteHosts READ remoteHosts NOTIFY changed)
    Q_PROPERTY(bool skillsDelegate READ skillsDelegate NOTIFY changed)
    Q_PROPERTY(bool skillsSecondOpinion READ skillsSecondOpinion NOTIFY changed)
    Q_PROPERTY(bool queueEnabled READ queueEnabled NOTIFY changed)
    Q_PROPERTY(bool queueAllRepos READ queueAllRepos NOTIFY changed)
    Q_PROPERTY(int queueMaxRunning READ queueMaxRunning NOTIFY changed)
    Q_PROPERTY(int queueRetainDays READ queueRetainDays NOTIFY changed)
    Q_PROPERTY(QString error READ error NOTIFY errorChanged)
    Q_PROPERTY(QString path READ path CONSTANT)

public:
    // `path` defaults to ~/.config/cortland/config.toml; when `createIfMissing`
    // is true, a missing file is created with every key and its default, commented.
    explicit Config(const QString& path = {}, QObject* parent = nullptr, bool createIfMissing = true);

    QString fontFamily() const { return str("font", "family", ""); }
    qreal fontSize() const { return num("font", "size", 13); }
    QString cursorShape() const { return str("cursor", "shape", "block"); }
    bool cursorBlink() const { return flag("cursor", "blink", true); }
    int padding() const { return int(num("window", "padding", 14)); }
    // `[window] ui_scale` (Linux only): the size of everything but the
    // terminal's text: the rail, sidebar, tabs, dialogs, and changes pane.
    qreal uiScale() const { return std::clamp(num("window", "ui_scale", 1.0), 0.75, 2.0); }
    // `[window] agent_avatars`: a small character at the start of each pane
    // header that shows the pane's agent state.
    bool agentAvatars() const { return flag("window", "agent_avatars", false); }
    // `[sidebar] font_size` (Linux only): the panels' main text, in points;
    // their smaller text and their rows follow in proportion.
    qreal sidebarFontSize() const { return std::clamp(num("sidebar", "font_size", 13), 10.0, 24.0); }
    qreal sidebarTextScale() const { return sidebarFontSize() / 13.0; }
    qreal editorFontSize() const { return std::clamp(num("editor", "font_size", 13), 8.0, 32.0); }
    // `[editor] file_open_mode`: "builtin" opens files in Cortland's own
    // editor; anything else (the default, "terminal") in $EDITOR.
    bool editorBuiltin() const { return str("editor", "file_open_mode", "terminal") == "builtin"; }
    // Empty: the terminal's font.
    QString editorFontFamily() const { return str("editor", "font_family", ""); }
    bool editorWordWrap() const { return flag("editor", "word_wrap", true); }
    bool editorLiveReload() const { return flag("editor", "live_reload", true); }
    bool editorMarkdownReadMode() const { return flag("editor", "markdown_read_mode", false); }
    // `[diff] font_size`; unset follows the editor's size, as on the Mac.
    qreal diffFontSize() const { return std::clamp(num("diff", "font_size", editorFontSize()), 8.0, 32.0); }
    bool boldIsBright() const { return flag("font", "bold_is_bright", false); }
    qreal opacity() const { return std::clamp(num("window", "opacity", 1.0), 0.1, 1.0); }
    qint64 scrollbackLines() const { return qint64(num("behavior", "scrollback_lines", 10000)); }
    bool allowHyperlinks() const { return flag("behavior", "allow_hyperlinks", true); }
    bool clipboardWrite() const { return flag("behavior", "clipboard_write", true); }
    bool restoreSession() const { return flag("behavior", "restore_session", false); }
    // [sessions] keep_running_on_quit: leave cortlandd PTY sessions alive when
    // the window quits so the next launch reattaches.
    bool keepRunningOnQuit() const { return flag("sessions", "keep_running_on_quit", true); }
    bool confirmClose() const { return flag("behavior", "confirm_close", true); }
    bool scrollOnOutput() const { return flag("behavior", "scroll_on_output", false); }
    bool scrollOnKeystroke() const { return flag("behavior", "scroll_on_keystroke", true); }
    bool mouseAutohide() const { return flag("behavior", "mouse_autohide", true); }
    bool audibleBell() const { return flag("behavior", "audible_bell", false); }
    QString shellProgram() const { return str("shell", "program", ""); }
    QStringList shellArgs() const;
    QString defaultCwd() const { return str("shell", "default_cwd", "~"); }
    bool shellIntegration() const { return flag("shell", "integration", true); }
    // ask | auto | review | bypass; the legacy "claude-auto" means review and
    // anything unrecognized means ask.
    QString approvalMode() const {
        const QString m = str("approval", "mode", "ask");
        if (m == "claude-auto") return "review";
        return QStringList{"ask", "auto", "review", "bypass"}.contains(m) ? m : "ask";
    }
    // [sandbox] (Linux only): panes run inside bwrap (sandbox.h).
    // enabled: new panes start sandboxed. auto_approve: agent edits inside a
    // sandboxed pane's workspace need no review. allow_network: sandboxed
    // panes keep the network. extra_rw / extra_ro: more paths to mount.
    bool sandboxEnabled() const { return flag("sandbox", "enabled", false); }
    // [alarm] enabled: warn about risky changes in an agent's turn (riskalarm.h).
    bool alarmEnabled() const { return flag("alarm", "enabled", true); }
    // [tasks] headless_workers: task workers start with no pane (Agents inbox).
    bool headlessWorkers() const { return flag("tasks", "headless_workers", false); }
    // [queue] (experimental, docs/queue.md): a per-repository backlog of specs
    // that Cortland runs as tasks. enabled: off by default; nothing of the
    // queue is reachable without it. max_running: workers at once per repo.
    bool queueEnabled() const { return flag("queue", "enabled", true); }
    // all_repos: the panel lists every repository with open work, not the
    // focused pane's queue (the switch in its title row, which writes this).
    bool queueAllRepos() const { return flag("queue", "all_repos", false); }
    int queueMaxRunning() const { return qBound(1, int(num("queue", "max_running", 2)), 16); }
    // [queue] heavy_checks: the checks (cortland-ctl verify, and the queue's
    // on a report) that run at once per repository, its worktrees together;
    // the rest wait their turn (queue::CheckGate). Not max_running: a worker
    // whose checks wait holds no slot. check_wait: how long a turn may be
    // waited for before the checks give up ("1h"; "0" or "off": no limit).
    int queueHeavyChecks() const { return qBound(1, int(num("queue", "heavy_checks", 1)), 16); }
    QString queueCheckWait() const { return span("queue", "check_wait", QStringLiteral("1h")); }
    // [queue] worker: the command an item without `worker:` runs.
    QString queueWorker() const { return str("queue", "worker", QStringLiteral("claude")); }
    // [queue] reviewer: the command that reviews an item once its checks
    // pass (an item's or stack's review_by: wins); empty, one at least as
    // capable as the worker and from another installed family: Neon via agy,
    // else codex, else claude --model opus (queue::defaultReviewer; a Codex
    // or agy worker gets Opus). review: how far its verdict goes
    // (suggest | send_back | accept | off); max_review_rounds: send backs it
    // makes by itself before the lead decides (as many again), then you;
    // followups: draft | ready, what the fix items it adds start as.
    QString queueReviewer() const { return str("queue", "reviewer", QString()); }
    QString queueReview() const { return str("queue", "review", QStringLiteral("suggest")); }
    // [queue] lead_timeout: how long a worker's question waits for the
    // stack's lead (the planning agent's pane) before it comes to you.
    QString queueLeadTimeout() const { return str("queue", "lead_timeout", QStringLiteral("10m")); }
    // [queue] idle_timeout: how long a running item's worker may sit with its
    // turn ended and no report before Cortland nudges it, once a run; idle
    // that long again after the nudge, the item is blocked ("idle without
    // reporting in pane N") and comes to you. Parsed like lead_timeout; "0"
    // or "off" turns it off.
    // A bare number is seconds (idle_timeout = 0 is off).
    QString queueIdleTimeout() const { return span("queue", "idle_timeout", QStringLiteral("15m")); }
    // [queue] timeout: the timeout of an item whose file sets no `timeout:`
    // (its own wins): past it in a run's running time (not checks, review or
    // blocked; each run starts at 0), the worker is stopped and the item goes
    // to review, paused for Resume. "0" or "off": none.
    QString queueTimeout() const { return span("queue", "timeout", QStringLiteral("3h")); }
    // [queue] retain_days: cortlandd removes a finished run (a stack whose
    // items are all done or dropped, or a loose item done or dropped) once
    // every item of it finished more than this many days ago, with its
    // reports and evidence; never a branch. 0 keeps them forever.
    int queueRetainDays() const { return qBound(0, int(num("queue", "retain_days", 14)), 36500); }
    // [queue] auto_resume: times a running item's gone worker (its pane
    // closed, Cortland restarted) is resumed in its conversation by itself
    // each run before the item goes to review instead; 0 turns it off.
    int queueAutoResume() const { return qBound(0, int(num("queue", "auto_resume", 2)), 20); }
    int queueMaxReviewRounds() const { return qBound(0, int(num("queue", "max_review_rounds", 2)), 20); }
    bool queueFollowupsReady() const {
        return str("queue", "followups", QStringLiteral("draft")).trimmed().toLower() == QLatin1String("ready");
    }
    bool sandboxAutoApprove() const { return flag("sandbox", "auto_approve", true); }
    bool sandboxAllowNetwork() const { return flag("sandbox", "allow_network", true); }
    // allow_hosts: limited once the key is there, whatever its value
    // (Sandbox::hostList).
    QVariant sandboxAllowHosts() const { return value("sandbox", "allow_hosts"); }
    bool sandboxHostsLimited() const { return sandboxAllowHosts().isValid(); }
    QStringList sandboxHosts() const;
    QStringList sandboxExtraRw() const { return stringList("sandbox", "extra_rw"); }
    QStringList sandboxExtraRo() const { return stringList("sandbox", "extra_ro"); }
    // env: variables passed into sandboxes beyond the allowlist.
    // [[sandbox.profile]]: per-repository settings (Sandbox::parseProfiles).
    QStringList sandboxEnv() const { return stringList("sandbox", "env"); }
    QVariantList sandboxProfiles() const { return value("sandbox", "profile").toList(); }
    // [session_titles]: the Agents panel titles each agent session in a few
    // words, from the agent's own title or the local Ollama (never a cloud
    // model). ollama_model: the model to ask for first; empty means gemma4:12b,
    // else the first one installed.
    bool sessionTitlesEnabled() const { return flag("session_titles", "enabled", true); }
    QString sessionTitlesOllamaModel() const { return str("session_titles", "ollama_model", ""); }
    // [remote] (Linux only): cortland-api HTTP server over Tailscale Serve.
    bool remoteEnabled() const { return flag("remote", "enabled", false); }
    QStringList remoteAllowedLogins() const { return stringList("remote", "allowed_logins"); }
    QStringList remoteAllowedOrigins() const { return stringList("remote", "allowed_origins"); }
    QString remoteBundleDir() const { return str("remote", "bundle_dir", ""); }
    QString remoteReleaseUrl() const { return str("remote", "release_url", ""); }
    // [[remote.hosts]]: remote cortlandd hosts (Step 3).
    QVariantList remoteHosts() const { return value("remote", "hosts").toList(); }
    Q_INVOKABLE bool remoteHostAlwaysUpdate(const QString& hostName) const;
    Q_INVOKABLE bool setRemoteHostAlwaysUpdate(const QString& hostName, bool enabled);
    // [skills]: optional skills Cortland can install alongside cortland-panes.
    bool skillsDelegate() const { return flag("skills", "delegate", true); }
    bool skillsSecondOpinion() const { return flag("skills", "second-opinion", true); }
    QString error() const { return m_error; }
    QString path() const { return m_path; }

    // Any value by section and key, for settings read elsewhere.
    Q_INVOKABLE QVariant value(const QString& section, const QString& key, const QVariant& fallback = {}) const;
    QVariantMap section(const QString& name) const { return m_values.value(name).toMap(); }
    // Sets one string key by editing just its line (adding the section or key
    // when missing), so comments and the rest of the file stay as written.
    Q_INVOKABLE bool setString(const QString& section, const QString& key, const QString& value);
    Q_INVOKABLE bool setBool(const QString& section, const QString& key, bool value);
    // Whole numbers are written without a decimal point.
    Q_INVOKABLE bool setNumber(const QString& section, const QString& key, double value);
    Q_INVOKABLE bool setStringList(const QString& section, const QString& key, const QStringList& values);

    static QString defaultText();
    // Parses TOML into nested maps; returns false (and sets `error`) on a
    // syntax error.
    static bool parse(const QByteArray& text, QVariantMap& out, QString& error);

signals:
    void changed();
    void errorChanged();

private:
    bool setRaw(const QString& section, const QString& key, const QString& value);
    void reload();
    void watch();
    QString str(const char* section, const char* key, const QString& fallback) const;
    qreal num(const char* section, const char* key, qreal fallback) const;
    // A duration as text ("15m"): a number is seconds ("0" when zero or
    // less), false is "off", anything else unset gets `fallback`.
    QString span(const char* section, const char* key, const QString& fallback) const;
    bool flag(const char* section, const char* key, bool fallback) const;
    QStringList stringList(const char* section, const char* key) const;

    QString m_path;
    QVariantMap m_values;
    QString m_error;
    QFileSystemWatcher m_watcher;
    QTimer m_debounce;
};
