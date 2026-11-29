#pragma once

#include <QObject>
#include <QString>
#include <QStringList>
#include <functional>

// Preferences → Integrations: the optional desktop pieces, each offered only
// where it applies and installed only when the person asks. Nothing here
// runs or changes a file by itself.
//
// - Omarchy bar widget: a shell plugin in ~/.config/omarchy/plugins/cortland
//   (from :/integrations/omarchy), enabled with `omarchy plugin enable`.
//   Once installed, it is refreshed at launch so it follows this build.
// - Waybar: a custom module to copy into the person's own config.
// - Hyprland: a global keybinding to copy (Omarchy's bindings.lua form, or
//   hyprland.conf's), running `cortland-ctl attention`.
// - Default terminal: cortland.desktop first in ~/.config/xdg-terminals.list,
//   which xdg-terminal-exec (Omarchy's Super+Return) reads. Other entries are
//   kept below it, and a symlinked (stowed) list is written through.
class Integrations : public QObject {
    Q_OBJECT
    Q_PROPERTY(bool omarchyShell READ omarchyShell NOTIFY changed)
    Q_PROPERTY(bool barWidgetInstalled READ barWidgetInstalled NOTIFY changed)
    Q_PROPERTY(bool waybar READ waybar NOTIFY changed)
    Q_PROPERTY(bool hyprland READ hyprland NOTIFY changed)
    Q_PROPERTY(bool terminalChooser READ terminalChooser NOTIFY changed)
    Q_PROPERTY(bool desktopFileInstalled READ desktopFileInstalled NOTIFY changed)
    Q_PROPERTY(bool isDefaultTerminal READ isDefaultTerminal NOTIFY changed)
    Q_PROPERTY(QString defaultTerminal READ defaultTerminal NOTIFY changed)
    Q_PROPERTY(QString lastError READ lastError NOTIFY changed)
    Q_PROPERTY(QString message READ message NOTIFY changed)
    // The one-time first-launch card: on Omarchy, with something not yet set
    // up, until the person picks Set Up or Not now.
    Q_PROPERTY(bool offerPending READ offerPending NOTIFY changed)
    // Whether any integration applies here (for the palette entry).
    Q_PROPERTY(bool anyAvailable READ anyAvailable NOTIFY changed)
    // An Add to Bar or Remove is running Omarchy's commands.
    Q_PROPERTY(bool barWidgetBusy READ barWidgetBusy NOTIFY changed)

public:
    // `home` and `ctlPath` are for tests; by default the real home and the
    // cortland-ctl beside this binary (or on PATH).
    explicit Integrations(const QString& home = {}, const QString& ctlPath = {}, QObject* parent = nullptr);

    bool omarchyShell() const { return m_omarchyShell; }
    bool barWidgetInstalled() const;
    bool waybar() const { return m_waybar; }
    bool hyprland() const { return m_hyprland; }
    bool terminalChooser() const { return m_terminalChooser; }
    bool desktopFileInstalled() const { return m_desktopFile; }
    bool isDefaultTerminal() const { return m_defaultTerminal == kDesktopId; }
    QString defaultTerminal() const { return m_defaultTerminal; }
    QString lastError() const { return m_lastError; }
    QString message() const { return m_message; }
    bool offerPending() const;
    bool anyAvailable() const { return m_omarchyShell || m_waybar || m_hyprland || m_terminalChooser; }
    bool barWidgetBusy() const { return m_barWidgetBusy; }

    static inline const QString kDesktopId = QStringLiteral("cortland.desktop");
    static inline const QString kPluginId = QStringLiteral("cortland.agents");

    QString pluginDirectory() const;
    QString terminalListPath() const;

    // Looks again at what is installed and running.
    Q_INVOKABLE void refresh();
    // Writes the plugin, then (without blocking: Omarchy's commands run in
    // the background, each killed after commandTimeout()) asks the shell to
    // rescan and enable it, retrying while the rescan settles. Returns false
    // when it couldn't start (files unwritable, or already busy);
    // barWidgetFinished reports the outcome, at once when no commands run.
    Q_INVOKABLE bool installBarWidget();
    // Disables the plugin, then removes its files and rescans; the same
    // contract as installBarWidget.
    Q_INVOKABLE bool removeBarWidget();
    // An installed widget gets this build's files (and cortland-ctl's path);
    // returns whether anything changed. Called at launch; the rescan that
    // follows runs in the background.
    bool refreshBarWidget();
    // For tests: run Omarchy's commands (found on PATH) even with a test
    // home, and how long each may take.
    void setRunsCommands(bool on) { m_runsCommands = on; }
    void setCommandTimeout(int ms) { m_commandTimeoutMs = ms; }
    int commandTimeout() const { return m_commandTimeoutMs; }
    static constexpr int kEnableAttempts = 20;
    static constexpr int kEnableRetryMs = 250;
    Q_INVOKABLE bool makeDefaultTerminal();
    // Remembers that the card was answered, so it never comes back.
    Q_INVOKABLE void dismissOffer();
    QString offeredMarkerPath() const;
    // The Waybar module and the Hyprland keybinding, to copy.
    Q_INVOKABLE QString waybarModule() const;
    Q_INVOKABLE QString keybinding() const;

    // xdg-terminals.list's lines with `id` first and no other copy of it;
    // comments and other entries stay in order.
    static QStringList withFirst(const QStringList& lines, const QString& id);

signals:
    void changed();
    void barWidgetFinished(bool ok);

private:
    bool writePlugin();
    // Runs an Omarchy command in the background (when Omarchy is here) and
    // calls `done` with its exit code (-1 when it failed to start, crashed or
    // was killed for taking too long; 0 at once when there's no Omarchy) and
    // what it said.
    using CommandDone = std::function<void(int code, const QString& output)>;
    void runOmarchy(const QStringList& args, CommandDone done = {});
    bool runsCommands() const { return m_omarchyShell && m_runsCommands; }
    void tryEnable(int attempt);
    void finishBarWidget(bool ok, const QString& error, const QString& message);
    void setResult(const QString& error, const QString& message);

    QString m_home;
    QString m_ctl;
    // Omarchy's commands act on the desktop of whoever runs them, so only
    // the real home (not a test's) ever calls them.
    bool m_runsCommands = true;
    bool m_barWidgetBusy = false;
    int m_commandTimeoutMs = 8000;
    bool m_omarchyShell = false;
    bool m_waybar = false;
    bool m_hyprland = false;
    bool m_terminalChooser = false;
    bool m_desktopFile = false;
    QString m_defaultTerminal;
    QString m_lastError;
    QString m_message;
};
