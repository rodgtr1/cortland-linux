#pragma once

#include <QObject>
#include <QString>
#include <QVariantList>
#include <QVariantMap>

// Wires Claude Code, Codex, Pi, Antigravity (agy, Google's Gemini CLI) and Grok to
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
    // [{id, name, command, detected, installed, skills, onPath, executable,
    // configDir, status, guidance}] for Preferences and first run.
    // Three separate facts: `onPath` (the CLI is on Cortland's PATH),
    // `detected` (its settings folder exists) and `installed` (Cortland's
    // hooks are in it). `status` combines them (see status()) and
    // `guidance` says what to do about it. None of it runs the CLI or says
    // anything about sign-in.
    Q_PROPERTY(QVariantList agents READ agents NOTIFY changed)
    Q_PROPERTY(QString lastError READ lastError NOTIFY changed)
    // Why the last install() couldn't write a skill, or empty. The hooks are
    // what install() promises, so it still returns true.
    Q_PROPERTY(QString skillError READ skillError NOTIFY changed)
    Q_PROPERTY(bool delegateSkillEnabled READ delegateSkillEnabled NOTIFY changed)
    // Display names of agents where a user-owned (unmarked or symlinked)
    // delegate skill directory exists and is left alone by Cortland.
    Q_PROPERTY(QStringList userDelegateAgents READ userDelegateAgents NOTIFY changed)
    // The same two for the second-opinion skill ([skills] second-opinion).
    Q_PROPERTY(bool secondOpinionSkillEnabled READ secondOpinionSkillEnabled NOTIFY changed)
    Q_PROPERTY(QStringList userSecondOpinionAgents READ userSecondOpinionAgents NOTIFY changed)

public:
    // `home` and `helperSource` are injectable for tests. helperSource is the
    // directory holding this build's helpers; empty means next to the app.
    explicit AgentInstaller(const QString& home = {}, const QString& helperSource = {}, QObject* parent = nullptr);

    QVariantList agents() const;
    QString lastError() const { return m_lastError; }
    QString skillError() const { return m_skillError; }
    bool delegateSkillEnabled() const { return m_delegateSkillEnabled; }
    void setDelegateSkillEnabled(bool enabled);
    QStringList userDelegateAgents() const;
    bool secondOpinionSkillEnabled() const { return m_secondOpinionSkillEnabled; }
    void setSecondOpinionSkillEnabled(bool enabled);
    QStringList userSecondOpinionAgents() const;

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
    // The cortland-panes and cortland-queue skills are both there (a link or
    // an edited copy counts). A launch never puts back a missing
    // cortland-panes, so Preferences says when one is gone.
    bool skillsInstalled(const QString& agent) const { return missingSkills(agent).isEmpty(); }
    // Those of the two that aren't, by name.
    QStringList missingSkills(const QString& agent) const;
    // The command the agent is started with ("claude", "codex", "pi", "agy", "grok").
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

    // What remove(agent) would do, without doing it: {agent, name, ok,
    // error, changes: [..], keeps: [..]}. `ok` false means remove() would
    // refuse (`error` says why) and change nothing. Read only.
    Q_INVOKABLE QVariantMap removalPreview(const QString& agent) const;
    // Removes Cortland's hooks for one agent and the skills Cortland put
    // there, nothing else: the person's own hooks, settings, skills and
    // symlinks stay, and so do the helpers in ~/.local/bin (cortland-ctl and
    // the hooks other agents still run). Refuses, changing nothing, when the
    // settings can't be parsed or something mentions Cortland's helpers in a
    // way it didn't write. Afterwards installed() is false, so refresh()
    // never brings the hooks back. false with lastError set on failure,
    // including a skill that couldn't be deleted after the hooks were gone.
    Q_INVOKABLE bool remove(const QString& agent);
    // Cortland's hooks or managed skills are there to remove.
    bool removable(const QString& agent) const;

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
    struct RemovalPlan {
        QString error;          // non-empty: refuse, change nothing
        QStringList changes;    // what will go, for the preview
        QStringList keeps;      // what stays, for the preview
        QString hooksPath;      // the settings file to rewrite or delete
        QByteArray hooksContent;
        bool deleteHooksFile = false;
        QStringList skillDirs;  // Cortland's skill copies to delete
    };
    RemovalPlan planRemoval(const QString& agent) const;
    void planClaudeRemoval(RemovalPlan& plan) const;
    void planCodexRemoval(RemovalPlan& plan) const;
    void planPiRemoval(RemovalPlan& plan) const;
    void planAgyRemoval(RemovalPlan& plan) const;
    void planGrokRemoval(RemovalPlan& plan) const;
    void planSkillRemoval(const QString& agent, RemovalPlan& plan) const;
    QString display(const QString& path) const;

    bool installClaude();
    bool installCodex();
    QByteArray piExtension() const;
    QJsonObject agyHookSet() const;
    bool installPi();
    bool installAgy();
    bool installGrok();
    // The cortland-panes skill, which teaches the agent to drive panes
    // through cortland-ctl and the MCP tools. A refresh only updates a copy
    // that is already there.
    void installSkill(const QString& agent, bool refreshOnly);
    // The delegate skill ([skills] delegate, on by default), installed beside
    // cortland-panes. Only installs/updates/removes directories created by
    // Cortland (marked with .cortland-installed); symlinks and unmarked user
    // directories are never modified.
    void syncDelegateSkill(const QString& agent);
    // The second-opinion skill ([skills] second-opinion), by the same rules.
    void syncSecondOpinionSkill(const QString& agent);
    void syncMarkedSkill(const QString& agent, const QString& name, bool enabled);
    bool copySkillFiles(const QString& skillName, const QString& dir);
    bool isUserMarkedSkill(const QString& agent, const QString& name) const;
    QStringList userMarkedSkillAgents(const QString& name) const;
    QString skillRoot(const QString& agent) const;
    bool writeIfChanged(const QString& path, const QByteArray& content);
    QString helper(const QString& name) const;
    QString readText(const QString& path) const;

    QString m_home;
    QString m_helperSource;
    QString m_lastError;
    QString m_skillError;
    bool m_delegateSkillEnabled = true;
    bool m_secondOpinionSkillEnabled = true;
};
