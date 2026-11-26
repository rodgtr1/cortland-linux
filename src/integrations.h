#pragma once

#include <QObject>
#include <QString>
#include <QStringList>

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

    static inline const QString kDesktopId = QStringLiteral("cortland.desktop");
    static inline const QString kPluginId = QStringLiteral("cortland.agents");

    QString pluginDirectory() const;
    QString terminalListPath() const;

    // Looks again at what is installed and running.
    Q_INVOKABLE void refresh();
    Q_INVOKABLE bool installBarWidget();
    Q_INVOKABLE bool removeBarWidget();
    // An installed widget gets this build's files (and cortland-ctl's path);
    // returns whether anything changed. Called at launch.
    bool refreshBarWidget();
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

private:
    bool writePlugin();
    // Runs an Omarchy command (when Omarchy is here): its exit code, -1 when
    // it didn't finish, 0 when there's no Omarchy; `output` gets what it said.
    int runOmarchy(const QStringList& args, QString* output = nullptr);
    void setResult(const QString& error, const QString& message);

    QString m_home;
    QString m_ctl;
    // Omarchy's commands act on the desktop of whoever runs them, so only
    // the real home (not a test's) ever calls them.
    bool m_runsCommands = true;
    bool m_omarchyShell = false;
    bool m_waybar = false;
    bool m_hyprland = false;
    bool m_terminalChooser = false;
    bool m_desktopFile = false;
    QString m_defaultTerminal;
    QString m_lastError;
    QString m_message;
};
