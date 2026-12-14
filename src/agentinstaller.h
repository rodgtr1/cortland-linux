#pragma once

#include <QObject>
#include <QString>
#include <QVariantList>

// Wires Claude Code, Codex, Pi, and Antigravity (agy, Google's Gemini CLI) to
// Cortland: the status and telemetry hooks, Claude Code's edit gate, and Pi's
// extension (docs/protocol.md §7).
// The same entries as the Mac app's installer, pointing at helpers copied to
// ~/.local/bin.
//
// Files are written only when their content changes, through any symlink to
// its target (a dotfiles repo keeps its link). At launch, refresh() replaces
// helpers that differ from this build's and adds any hook entry the contract
// has gained, but only for agents already integrated: nothing is created
// that the person never installed.
class AgentInstaller : public QObject {
    Q_OBJECT
    // [{id, name, command, detected, installed, onPath, executable,
    // configDir, status, guidance}] for Preferences and first run.
    // Three separate facts: `onPath` (the CLI is on Cortland's PATH),
    // `detected` (its settings folder exists) and `installed` (Cortland's
    // hooks are in it). `status` combines them (see status()) and
    // `guidance` says what to do about it. None of it runs the CLI or says
    // anything about sign-in.
    Q_PROPERTY(QVariantList agents READ agents NOTIFY changed)
    Q_PROPERTY(QString lastError READ lastError NOTIFY changed)
    Q_PROPERTY(bool delegateSkillEnabled READ delegateSkillEnabled NOTIFY changed)
    // Display names of agents where a user-owned (unmarked or symlinked)
    // delegate skill directory exists and is left alone by Cortland.
    Q_PROPERTY(QStringList userDelegateAgents READ userDelegateAgents NOTIFY changed)

public:
    // `home` and `helperSource` are injectable for tests. helperSource is the
    // directory holding this build's helpers; empty means next to the app.
    explicit AgentInstaller(const QString& home = {}, const QString& helperSource = {}, QObject* parent = nullptr);

    QVariantList agents() const;
    QString lastError() const { return m_lastError; }
    bool delegateSkillEnabled() const { return m_delegateSkillEnabled; }
    void setDelegateSkillEnabled(bool enabled);
    QStringList userDelegateAgents() const;

    // Every agent id the installer knows, in Preferences order.
    static QStringList agentIds();
    // Installs one agent's integration (one of agentIds()); false with
    // lastError set on failure.
    Q_INVOKABLE bool install(const QString& agent);
    // The settings folder exists (unchanged meaning: Install needs it, and a
    // custom installation off PATH still counts).
    bool detected(const QString& agent) const;
    // Cortland's hooks are in the agent's settings.
    bool installed(const QString& agent) const;
    // The command the agent is started with ("claude", "codex", "pi", "agy").
    static QString command(const QString& agent);
    // Where that command is on PATH, or empty. Looked up, never run.
    QString executable(const QString& agent) const;
    bool onPath(const QString& agent) const { return !executable(agent).isEmpty(); }
    // The folder detected() looks for, as "~/…" for display.
    static QString configDirectory(const QString& agent);
    // One of:
    //   "missing"        no command on PATH, no settings folder
    //   "neverLaunched"  command on PATH, no settings folder yet
    //   "ready"          command and settings folder, no hooks
    //   "connected"      command on PATH and hooks installed
    //   "stale"          settings folder (or hooks) but no command on PATH:
    //                    left over from an uninstall, or installed off PATH
    QString status(const QString& agent) const;
    // What to do about status(), in a sentence or two.
    QString guidance(const QString& agent) const;
    void refresh();

    // Exposed for tests.
    QString binDirectory() const;
    static QString shellQuotedIfNeeded(const QString& path);
    static QString ensureCodexHooksEnabled(const QString& config);

    // Copies cortland-ctl and the hook helpers into binDirectory(); run at
    // startup by the AppImage, whose own copies vanish when it quits.
    bool installHelpers();

signals:
    void changed();

private:
    bool installClaude();
    bool installCodex();
    bool installPi();
    bool installAgy();
    // The cortland-panes skill, which teaches the agent to drive panes
    // through cortland-ctl and the MCP tools. A refresh only updates a copy
    // that is already there.
    void installSkill(const QString& agent, bool refreshOnly);
    // The delegate skill ([skills] delegate, on by default), installed beside
    // cortland-panes. Only installs/updates/removes directories created by
    // Cortland (marked with .cortland-installed); symlinks and unmarked user
    // directories are never modified.
    void syncDelegateSkill(const QString& agent);
    bool copySkillFiles(const QString& skillName, const QString& dir);
    bool isUserDelegateSkill(const QString& agent) const;
    QString skillRoot(const QString& agent) const;
    bool writeIfChanged(const QString& path, const QByteArray& content);
    QString helper(const QString& name) const;
    QString readText(const QString& path) const;

    QString m_home;
    QString m_helperSource;
    QString m_lastError;
    bool m_delegateSkillEnabled = true;
};
