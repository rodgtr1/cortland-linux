#include "integrations.h"

#include <QCryptographicHash>

#include "editor/editortext.h"
#include "portableruntime.h"

#include <QCoreApplication>
#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QProcess>
#include <QSaveFile>
#include <QStandardPaths>
#include <QTimer>
#include <memory>


Integrations::Integrations(const QString& home, const QString& ctlPath, QObject* parent)
    : QObject(parent), m_home(home.isEmpty() ? QDir::homePath() : home), m_ctl(ctlPath),
      m_runsCommands(home.isEmpty()) {
    // From the AppImage: the copy in ~/.local/bin (installed at startup), or
    // the stable runtime's, never the bundle's, which is gone once it quits.
    if (m_ctl.isEmpty() && portableruntime::active()) {
        for (const QString& c : {m_home + "/.local/bin/cortland-ctl", portableruntime::currentDirectory() + "/cortland-ctl"})
            if (QFileInfo(c).isExecutable()) {
                m_ctl = c;
                break;
            }
    }
    if (m_ctl.isEmpty()) {
        // Installed beside the app; in a development build, in build/tools.
        const QString dir = QCoreApplication::applicationDirPath();
        for (const QString& c : {dir + "/cortland-ctl", dir + "/tools/cortland-ctl"})
            if (QFileInfo(c).isExecutable()) {
                m_ctl = c;
                break;
            }
        if (m_ctl.isEmpty()) m_ctl = "cortland-ctl";
    }
    refresh();
}

QString Integrations::pluginDirectory() const { return m_home + "/.config/omarchy/plugins/cortland"; }
QString Integrations::terminalListPath() const { return m_home + "/.config/xdg-terminals.list"; }

QString Integrations::offeredMarkerPath() const { return m_home + "/.local/state/cortland/integrations-offered"; }

bool Integrations::offerPending() const {
    if (!m_omarchyShell || QFileInfo::exists(offeredMarkerPath())) return false;
    const bool terminalLeft = m_terminalChooser && m_desktopFile && !isDefaultTerminal();
    return !barWidgetInstalled() || terminalLeft;
}

void Integrations::dismissOffer() {
    QDir().mkpath(QFileInfo(offeredMarkerPath()).absolutePath());
    QFile f(offeredMarkerPath());
    if (f.open(QIODevice::WriteOnly)) f.write("Preferences → Integrations was offered once.\n");
    emit changed();
}

bool Integrations::barWidgetInstalled() const { return QFileInfo::exists(pluginDirectory() + "/manifest.json"); }

void Integrations::refresh() {
    m_omarchyShell = !QStandardPaths::findExecutable("omarchy-shell").isEmpty();
    m_waybar = !QStandardPaths::findExecutable("waybar").isEmpty();
    m_hyprland = qEnvironmentVariableIsSet("HYPRLAND_INSTANCE_SIGNATURE") ||
                 !QStandardPaths::findExecutable("Hyprland").isEmpty();
    m_terminalChooser = !QStandardPaths::findExecutable("xdg-terminal-exec").isEmpty();
    m_desktopFile = !QStandardPaths::locate(QStandardPaths::ApplicationsLocation, kDesktopId).isEmpty();
    m_defaultTerminal.clear();
    if (m_terminalChooser) {
        QProcess p;
        p.start("xdg-terminal-exec", {"--print-id"});
        if (p.waitForFinished(3000)) m_defaultTerminal = QString::fromUtf8(p.readAllStandardOutput()).trimmed().section(':', 0, 0);
    }
    emit changed();
}

void Integrations::setResult(const QString& error, const QString& message) {
    m_lastError = error;
    m_message = message;
    emit changed();
}

// Writes the plugin's files where they differ; true when any did.
bool Integrations::writePlugin() {
    if (!QDir().mkpath(pluginDirectory())) {
        m_lastError = tr("Couldn't create %1").arg(pluginDirectory());
        return false;
    }
    QString ctl = m_ctl;
    ctl.replace('\\', "\\\\").replace('"', "\\\"");
    QFile widgetSource(QStringLiteral(":/integrations/omarchy/BarWidget.qml"));
    QFile manifestSource(QStringLiteral(":/integrations/omarchy/manifest.json"));
    if (!widgetSource.open(QIODevice::ReadOnly) || !manifestSource.open(QIODevice::ReadOnly)) return false;
    QByteArray widget = widgetSource.readAll();
    widget.replace("@CORTLAND_CTL@", ctl.toUtf8());
    // The widget's file is named for its contents. omarchy-shell keeps the
    // component it first loaded from a URL for as long as it runs (Quickshell
    // has no Qt.clearComponentCache), so a new build's widget gets a new name
    // and is loaded fresh on the next plugin rescan.
    const QString widgetName = QStringLiteral("BarWidget-%1.qml")
                                   .arg(QString::fromLatin1(QCryptographicHash::hash(widget, QCryptographicHash::Sha1).toHex().left(10)));
    QByteArray manifest = manifestSource.readAll();
    manifest.replace("\"BarWidget.qml\"", "\"" + widgetName.toUtf8() + "\"");
    bool wrote = false;
    for (const auto& [name, bytes] : {std::pair{widgetName, widget}, std::pair{QStringLiteral("manifest.json"), manifest}}) {
        const QString path = pluginDirectory() + "/" + name;
        QFile existing(path);
        if (existing.open(QIODevice::ReadOnly) && existing.readAll() == bytes) continue;
        existing.close();
        QSaveFile out(path);
        if (!out.open(QIODevice::WriteOnly) || out.write(bytes) != bytes.size() || !out.commit()) {
            m_lastError = tr("Couldn't write %1").arg(path);
            return false;
        }
        wrote = true;
    }
    // Earlier builds' widgets.
    const QDir dir(pluginDirectory());
    for (const QString& old : dir.entryList({QStringLiteral("BarWidget*.qml")}, QDir::Files))
        if (old != widgetName) QFile::remove(dir.filePath(old));
    return wrote;
}

void Integrations::runOmarchy(const QStringList& args, CommandDone done) {
    if (!runsCommands()) {
        if (done) done(0, {});
        return;
    }
    auto* p = new QProcess(this);
    p->setProcessChannelMode(QProcess::MergedChannels);
    auto* deadline = new QTimer(p);
    deadline->setSingleShot(true);
    // finished and errorOccurred can both fire (a crash); answer once.
    auto answered = std::make_shared<bool>(false);
    auto answer = [p, done, answered](int code) {
        if (*answered) return;
        *answered = true;
        if (done) done(code, QString::fromUtf8(p->readAll()).trimmed());
        p->deleteLater();
    };
    connect(deadline, &QTimer::timeout, p, [p] { p->kill(); });
    connect(p, &QProcess::finished, this, [p, answer](int code, QProcess::ExitStatus status) {
        answer(status == QProcess::NormalExit ? code : -1);
    });
    connect(p, &QProcess::errorOccurred, this, [answer](QProcess::ProcessError e) {
        if (e == QProcess::FailedToStart) answer(-1);
    });
    deadline->start(m_commandTimeoutMs);
    p->start(args.first(), args.mid(1));
}

void Integrations::finishBarWidget(bool ok, const QString& error, const QString& message) {
    m_barWidgetBusy = false;
    setResult(error, message);
    emit barWidgetFinished(ok);
}

bool Integrations::installBarWidget() {
    if (m_barWidgetBusy) return false;
    m_lastError.clear();
    writePlugin();
    if (!m_lastError.isEmpty()) {
        setResult(m_lastError, {});
        return false;
    }
    if (!runsCommands()) {
        finishBarWidget(true, {}, tr("Added to the right side of your bar."));
        return true;
    }
    m_barWidgetBusy = true;
    emit changed();
    runOmarchy({"omarchy-shell", "shell", "rescanPlugins"}, [this](int, const QString&) { tryEnable(0); });
    return true;
}

void Integrations::tryEnable(int attempt) {
    // The shell rescans in the background, so the new plugin isn't known
    // for a moment; keep asking until it is.
    runOmarchy({"omarchy", "plugin", "enable", kPluginId, "right"}, [this, attempt](int code, const QString& output) {
        if (code == 0) {
            finishBarWidget(true, {}, tr("Added to the right side of your bar."));
        } else if (attempt + 1 < kEnableAttempts) {
            QTimer::singleShot(kEnableRetryMs, this, [this, attempt] { tryEnable(attempt + 1); });
        } else {
            finishBarWidget(false,
                            tr("The widget is installed but Omarchy didn't enable it (%1). Run: omarchy plugin enable %2")
                                .arg(output.isEmpty() ? tr("no answer") : output, kPluginId),
                            {});
        }
    });
}

bool Integrations::removeBarWidget() {
    if (m_barWidgetBusy) return false;
    m_barWidgetBusy = true;
    emit changed();
    runOmarchy({"omarchy", "plugin", "disable", kPluginId}, [this](int, const QString&) {
        if (!QDir(pluginDirectory()).removeRecursively()) {
            finishBarWidget(false, tr("Couldn't remove %1").arg(pluginDirectory()), {});
            return;
        }
        runOmarchy({"omarchy-shell", "shell", "rescanPlugins"});
        finishBarWidget(true, {}, tr("The Cortland widget is removed from the bar."));
    });
    return true;
}

bool Integrations::refreshBarWidget() {
    if (!barWidgetInstalled()) return false;
    m_lastError.clear();
    if (!writePlugin()) return false;
    // A running bar picks the new widget up now, not at its next restart.
    runOmarchy({"omarchy-shell", "-q", "shell", "rescanPlugins"});
    return true;
}

QStringList Integrations::withFirst(const QStringList& lines, const QString& id) {
    QStringList comments, entries;
    for (const QString& l : lines) {
        const QString t = l.trimmed();
        if (t.isEmpty()) continue;
        if (t.startsWith('#')) {
            // Only the comments above the first entry stay on top.
            if (entries.isEmpty()) comments << l;
            else entries << l;
            continue;
        }
        if (t != id) entries << l;
    }
    if (comments.isEmpty()) {
        comments << "# Terminal emulator preference order for xdg-terminal-exec"
                 << "# The first found and valid terminal will be used";
    }
    return comments + QStringList{id} + entries;
}

bool Integrations::makeDefaultTerminal() {
    const QString path = terminalListPath();
    QStringList lines;
    QFile in(path);
    if (in.open(QIODevice::ReadOnly)) lines = QString::fromUtf8(in.readAll()).split('\n');
    in.close();
    QDir().mkpath(QFileInfo(path).absolutePath());
    const QByteArray bytes = (withFirst(lines, kDesktopId).join('\n') + "\n").toUtf8();
    // Through a symlink to its target, so a stowed list stays a link.
    const QString error = editorfile::write(path, bytes);
    if (!error.isEmpty()) {
        setResult(tr("Couldn't write %1: %2").arg(path, error), {});
        return false;
    }
    refresh();
    // Super+Return is Omarchy's binding; elsewhere only xdg-terminal-exec is
    // known to follow the list.
    setResult({}, m_omarchyShell
                      ? tr("Cortland is the default terminal. Omarchy's Super+Return now opens it.")
                      : tr("Cortland is the default terminal. Anything that opens a terminal through xdg-terminal-exec now opens it."));
    return true;
}

// The command for a snippet: plain `cortland-ctl` when that is the one on
// PATH, so a pasted line survives reinstalls.
static QString snippetCtl(const QString& ctl) {
    return QStandardPaths::findExecutable("cortland-ctl") == ctl ? QStringLiteral("cortland-ctl") : ctl;
}

QString Integrations::waybarModule() const {
    return QStringLiteral(
               "\"custom/cortland\": {\n"
               "    \"exec\": \"%1 status --follow\",\n"
               "    \"return-type\": \"json\",\n"
               "    \"format\": \"\U000F018D {}\",\n"
               "    \"on-click\": \"%1 attention\",\n"
               "    \"tooltip\": true\n"
               "}")
        .arg(snippetCtl(m_ctl));
}

QString Integrations::keybinding() const {
    if (QFileInfo::exists(m_home + "/.config/hypr/bindings.lua"))
        return QStringLiteral("o.bind(\"SUPER + SHIFT + J\", \"Cortland: agent needing you\", \"%1 attention\")").arg(snippetCtl(m_ctl));
    return QStringLiteral("bind = SUPER SHIFT, J, exec, %1 attention").arg(snippetCtl(m_ctl));
}
