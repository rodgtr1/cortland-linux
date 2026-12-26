#include "doctor.h"

#include "agentinstaller.h"
#include "config.h"
#include "daemonprotocol.h"
#include "daemonpty.h"
#include "integrations.h"
#include "pathutil.h"
#include "portableruntime.h"
#include "sandbox.h"
#include "sandboxnet.h"

#include <QCoreApplication>
#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QProcess>
#include <QRegularExpression>
#include <QStandardPaths>

#include <cerrno>
#include <cstdio>
#include <cstring>
#include <poll.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/un.h>
#include <unistd.h>

namespace doctor {

namespace {

Check make(const QString& id, const QString& label, Status status, const QString& detail,
           const QString& remedy = {}) {
    return Check{id, label, status, detail, remedy};
}

// Whether something accepts connections on a Unix socket, within timeoutMs.
// Connects and closes; sends nothing.
bool socketListening(const QString& path, int timeoutMs) {
    const QByteArray encoded = QFile::encodeName(path);
    sockaddr_un addr{};
    if (encoded.isEmpty() || encoded.size() >= qsizetype(sizeof(addr.sun_path))) return false;
    const int fd = ::socket(AF_UNIX, SOCK_STREAM | SOCK_NONBLOCK | SOCK_CLOEXEC, 0);
    if (fd < 0) return false;
    addr.sun_family = AF_UNIX;
    std::memcpy(addr.sun_path, encoded.constData(), size_t(encoded.size()));
    bool ok = ::connect(fd, reinterpret_cast<const sockaddr*>(&addr), sizeof(addr)) == 0;
    if (!ok && errno == EINPROGRESS) {
        pollfd p{fd, POLLOUT, 0};
        int soErr = 0;
        socklen_t len = sizeof(soErr);
        ok = ::poll(&p, 1, timeoutMs) == 1 && ::getsockopt(fd, SOL_SOCKET, SO_ERROR, &soErr, &len) == 0 && soErr == 0;
    }
    ::close(fd);
    return ok;
}

// A small file under /proc, trimmed; empty when unreadable.
QString readProc(const QString& path) {
    QFile f(path);
    if (!f.open(QIODevice::ReadOnly)) return {};
    return QString::fromLatin1(f.read(64)).trimmed();
}

// `git --version`, bounded.
struct ToolVersion {
    bool found = false;
    bool answered = false;  // it finished, and with exit code 0
    bool timedOut = false;
    QString version;
};

ToolVersion gitVersion(int timeoutMs) {
    ToolVersion out;
    const QString git = QStandardPaths::findExecutable(QStringLiteral("git"));
    if (git.isEmpty()) return out;
    out.found = true;
    QProcess p;
    // Nothing from the person's git config or repository is read for
    // --version; keep it that way whatever the environment says.
    QProcessEnvironment env = QProcessEnvironment::systemEnvironment();
    env.insert(QStringLiteral("GIT_CONFIG_NOSYSTEM"), QStringLiteral("1"));
    env.insert(QStringLiteral("GIT_CONFIG_GLOBAL"), QStringLiteral("/dev/null"));
    p.setProcessEnvironment(env);
    p.setStandardInputFile(QProcess::nullDevice());
    p.start(git, {QStringLiteral("--version")});
    if (!p.waitForFinished(timeoutMs)) {
        out.timedOut = p.error() == QProcess::Timedout;
        p.kill();
        p.waitForFinished(500);
        return out;
    }
    if (p.exitStatus() != QProcess::NormalExit || p.exitCode() != 0) return out;
    out.answered = true;
    static const QRegularExpression re(QStringLiteral("^git version (\\d+\\.\\d+(?:\\.\\d+)?)"));
    const auto m = re.match(QString::fromUtf8(p.readAllStandardOutput().left(200)).trimmed());
    out.version = m.hasMatch() ? m.captured(1) : QString();
    return out;
}

QString agentName(const QString& id) {
    if (id == QLatin1String("claude")) return QStringLiteral("Claude Code");
    if (id == QLatin1String("codex")) return QStringLiteral("Codex");
    if (id == QLatin1String("pi")) return QStringLiteral("Pi");
    if (id == QLatin1String("agy")) return QStringLiteral("Antigravity");
    return QStringLiteral("agent");
}

void appChecks(QList<Check>& out, const QString& appDir) {
    out << make(QStringLiteral("app.version"), QStringLiteral("Cortland"), Status::Ok,
                QStringLiteral("version %1, build %2")
                    .arg(QString::fromLatin1(kAppVersion), safeBuildId(cortlandd::buildId())));
    const QString kind = installKind(portableruntime::active(), appDir);
    out << make(QStringLiteral("app.install"), QStringLiteral("Install"), Status::Ok,
                kind == QLatin1String("appimage")  ? QStringLiteral("AppImage or portable bundle")
                : kind == QLatin1String("package") ? QStringLiteral("package")
                                                   : QStringLiteral("a build directory or a copy made by hand"));
}

void configChecks(QList<Check>& out, const QString& home) {
    const QFileInfo cfg(pathutil::configPath(home));
    if (!cfg.exists()) {
        out << make(QStringLiteral("config.file"), QStringLiteral("Settings"), Status::Unavailable,
                    QStringLiteral("not created yet (the first launch creates it)"));
    } else if (!cfg.isFile() || !cfg.isReadable()) {
        out << make(QStringLiteral("config.file"), QStringLiteral("Settings"), Status::Fail,
                    QStringLiteral("config.toml exists but can't be read"),
                    QStringLiteral("Check the permissions of ~/.config/cortland/config.toml."));
    } else {
        out << make(QStringLiteral("config.file"), QStringLiteral("Settings"), Status::Ok,
                    QStringLiteral("config.toml present"));
    }
}

QString daemonBinary(const QString& appDir) {
    const QString envBin = qEnvironmentVariable("CORTLAND_DAEMON_BIN");
    if (!envBin.isEmpty()) return QFileInfo(envBin).isExecutable() ? envBin : QString();
    // DaemonPty::daemonBinaryPath() would stage the bundle's runtime here;
    // only look at what is already staged.
    if (portableruntime::active()) {
        const QString cur = portableruntime::currentDirectory();
        const QString bin = cur.isEmpty() ? QString() : cur + QStringLiteral("/cortlandd");
        return QFileInfo(bin).isExecutable() ? bin : QString();
    }
    for (const QString& c : {appDir + QStringLiteral("/cortlandd"), appDir + QStringLiteral("/tools/cortlandd")})
        if (!appDir.isEmpty() && QFileInfo(c).isExecutable()) return c;
    return QStandardPaths::findExecutable(QStringLiteral("cortlandd"));
}

void daemonChecks(QList<Check>& out, const Options& o, const QString& appDir) {
    if (daemonBinary(appDir).isEmpty()) {
        if (portableruntime::active())
            out << make(QStringLiteral("daemon.binary"), QStringLiteral("cortlandd binary"), Status::Unavailable,
                        QStringLiteral("not staged yet (the AppImage sets it up when it opens a window)"));
        else
            out << make(QStringLiteral("daemon.binary"), QStringLiteral("cortlandd binary"), Status::Fail,
                        QStringLiteral("not found beside Cortland or on PATH"),
                        QStringLiteral("Reinstall Cortland: cortlandd ships with it and keeps sessions running."));
    } else {
        out << make(QStringLiteral("daemon.binary"), QStringLiteral("cortlandd binary"), Status::Ok,
                    QStringLiteral("found"));
    }

    const QString control = o.controlSocket.isEmpty() ? cortlandd::defaultControlSocketPath() : o.controlSocket;
    const QString daemon = o.daemonSocket.isEmpty() ? cortlandd::resolveSocketPath(control) : o.daemonSocket;

    const DaemonProbeResult probe = DaemonPty::probeDaemon(daemon, /*quiet=*/true);
    const QString version = QStringLiteral("protocol v%1").arg(probe.protocolVersion);
    const QString restart = QStringLiteral("Quit Cortland, then run `pkill -x cortlandd` (this ends any sessions it "
                                           "is running) and open Cortland again.");
    if (!probe.running) {
        if (probe.error.isEmpty())
            out << make(QStringLiteral("daemon.running"), QStringLiteral("cortlandd"), Status::Unavailable,
                        QStringLiteral("not running (it starts with the Cortland window)"));
        else
            out << make(QStringLiteral("daemon.running"), QStringLiteral("cortlandd"), Status::Fail,
                        QStringLiteral("its socket exists but can't be reached"),
                        restart);
    } else if (probe.legacyV1) {
        out << make(QStringLiteral("daemon.running"), QStringLiteral("cortlandd"), Status::Warn,
                    QStringLiteral("running an older protocol (v1)"),
                    QStringLiteral("Open Cortland: it offers to upgrade cortlandd and keep or end its sessions."));
    } else if (probe.protocolVersion < cortlandd::kMinProtocolVersion || !probe.error.isEmpty()) {
        out << make(QStringLiteral("daemon.running"), QStringLiteral("cortlandd"), Status::Fail,
                    QStringLiteral("running but didn't complete the handshake"),
                    restart);
    } else if (probe.buildMismatch) {
        out << make(QStringLiteral("daemon.running"), QStringLiteral("cortlandd"), Status::Warn,
                    QStringLiteral("running, %1, a different build (%2)").arg(version, safeBuildId(probe.buildId)),
                    QStringLiteral("Open Cortland: it replaces cortlandd with this build and keeps sessions."));
    } else if (probe.buildId.isEmpty()) {
        out << make(QStringLiteral("daemon.running"), QStringLiteral("cortlandd"), Status::Unknown,
                    QStringLiteral("running, %1, but it didn't say which build it is").arg(version));
    } else {
        out << make(QStringLiteral("daemon.running"), QStringLiteral("cortlandd"), Status::Ok,
                    QStringLiteral("running, %1, same build").arg(version));
    }

    if (socketListening(control, o.probeTimeoutMs))
        out << make(QStringLiteral("window.control"), QStringLiteral("Control socket"), Status::Ok,
                    QStringLiteral("listening (Cortland or cortlandd answers cortland-ctl)"));
    else
        out << make(QStringLiteral("window.control"), QStringLiteral("Control socket"), Status::Unavailable,
                    QStringLiteral("nothing listening (no Cortland running)"));
}

void displayChecks(QList<Check>& out) {
    const bool wayland = qEnvironmentVariableIsSet("WAYLAND_DISPLAY") && !qEnvironmentVariableIsEmpty("WAYLAND_DISPLAY");
    const bool x11 = qEnvironmentVariableIsSet("DISPLAY") && !qEnvironmentVariableIsEmpty("DISPLAY");
    const QString platform = qEnvironmentVariable("QT_QPA_PLATFORM").section(QLatin1Char(':'), 0, 0).trimmed();
    static const QStringList knownPlatforms = {QStringLiteral("wayland"), QStringLiteral("wayland-egl"),
                                               QStringLiteral("xcb"),     QStringLiteral("offscreen"),
                                               QStringLiteral("minimal"), QStringLiteral("eglfs"),
                                               QStringLiteral("vnc")};
    const QString platformText = platform.isEmpty()                 ? QString()
                                 : knownPlatforms.contains(platform) ? QStringLiteral(", QT_QPA_PLATFORM=%1").arg(platform)
                                                                     : QStringLiteral(", QT_QPA_PLATFORM set");
    if (wayland || x11) {
        out << make(QStringLiteral("display.session"), QStringLiteral("Display"), Status::Ok,
                    QStringLiteral("%1 session%2")
                        .arg(wayland ? (x11 ? QStringLiteral("Wayland (with X11)") : QStringLiteral("Wayland"))
                                     : QStringLiteral("X11"),
                             platformText));
    } else {
        out << make(QStringLiteral("display.session"), QStringLiteral("Display"), Status::Unavailable,
                    QStringLiteral("no display in this environment%1").arg(platformText),
                    QStringLiteral("Run Cortland from a graphical session to open a window."));
    }

    // The renderer is picked when a window opens; without one, only what is
    // forced in the environment can be told.
    static const QStringList knownBackends = {QStringLiteral("opengl"), QStringLiteral("vulkan"),
                                              QStringLiteral("software"), QStringLiteral("null")};
    QString rhi = qEnvironmentVariable("QSG_RHI_BACKEND").trimmed().toLower();
    if (rhi == QLatin1String("gl") || rhi == QLatin1String("gles2")) rhi = QStringLiteral("opengl");  // Qt's other names for it
    const bool softwareQuick = qEnvironmentVariable("QT_QUICK_BACKEND").trimmed().toLower() == QLatin1String("software");
    if (softwareQuick)
        out << make(QStringLiteral("display.renderer"), QStringLiteral("Renderer"), Status::Ok,
                    QStringLiteral("software (forced by QT_QUICK_BACKEND)"));
    else if (!rhi.isEmpty())
        out << make(QStringLiteral("display.renderer"), QStringLiteral("Renderer"), Status::Ok,
                    QStringLiteral("%1 (forced by QSG_RHI_BACKEND)")
                        .arg(knownBackends.contains(rhi) ? rhi : QStringLiteral("unrecognized")));
    else
        out << make(QStringLiteral("display.renderer"), QStringLiteral("Renderer"), Status::Unknown,
                    QStringLiteral("chosen when a window opens"));
}

void agentChecks(QList<Check>& out, const QString& home) {
    AgentInstaller installer(home);
    bool anyHooks = false;
    for (const QString& id : AgentInstaller::agentIds()) {
        const QString name = agentName(id);
        const bool cli = installer.onPath(id);
        const bool settings = installer.detected(id);
        const bool hooks = installer.installed(id);
        anyHooks = anyHooks || hooks;

        if (cli)
            out << make(QStringLiteral("agent.%1.cli").arg(id), name + QStringLiteral(" CLI"), Status::Ok,
                        QStringLiteral("`%1` on PATH").arg(AgentInstaller::command(id)));
        else if (settings || hooks)
            out << make(QStringLiteral("agent.%1.cli").arg(id), name + QStringLiteral(" CLI"), Status::Warn,
                        QStringLiteral("`%1` not on PATH, but its settings are here").arg(AgentInstaller::command(id)),
                        QStringLiteral("Put `%1` on PATH, or remove its hooks in Preferences > Agents.")
                            .arg(AgentInstaller::command(id)));
        else
            out << make(QStringLiteral("agent.%1.cli").arg(id), name + QStringLiteral(" CLI"), Status::Optional,
                        QStringLiteral("not installed"));

        if (settings)
            out << make(QStringLiteral("agent.%1.settings").arg(id), name + QStringLiteral(" settings"), Status::Ok,
                        QStringLiteral("settings folder present"));
        else if (cli)
            out << make(QStringLiteral("agent.%1.settings").arg(id), name + QStringLiteral(" settings"),
                        Status::Unavailable, QStringLiteral("no settings folder yet"),
                        QStringLiteral("Run `%1` once so it creates its settings.").arg(AgentInstaller::command(id)));
        else
            out << make(QStringLiteral("agent.%1.settings").arg(id), name + QStringLiteral(" settings"),
                        Status::Optional, QStringLiteral("none"));

        const QStringList missingSkills = hooks ? installer.missingSkills(id) : QStringList();
        if (!missingSkills.isEmpty())
            out << make(QStringLiteral("agent.%1.hooks").arg(id), name + QStringLiteral(" hooks"), Status::Warn,
                        QStringLiteral("Cortland's hooks installed, skills missing (%1)")
                            .arg(missingSkills.join(QStringLiteral(", "))),
                        QStringLiteral("Run `cortland --install-agent-hooks` to put them back, or use Preferences > Agents."));
        else if (hooks)
            out << make(QStringLiteral("agent.%1.hooks").arg(id), name + QStringLiteral(" hooks"), Status::Ok,
                        QStringLiteral("Cortland's hooks installed"));
        else if (cli && settings)
            out << make(QStringLiteral("agent.%1.hooks").arg(id), name + QStringLiteral(" hooks"), Status::Warn,
                        QStringLiteral("not installed: pane status and approvals won't show"),
                        QStringLiteral("Run `cortland --install-agent-hooks`, or use Preferences > Agents."));
        else
            out << make(QStringLiteral("agent.%1.hooks").arg(id), name + QStringLiteral(" hooks"), Status::Optional,
                        QStringLiteral("not installed"));
    }

    // Installed hooks run the helpers from ~/.local/bin: cortland-agent-status
    // for status and approvals, cortland-telemetry for token usage.
    const bool helper = QFileInfo(installer.binDirectory() + QStringLiteral("/cortland-agent-status")).isExecutable();
    const bool telemetry = QFileInfo(installer.binDirectory() + QStringLiteral("/cortland-telemetry")).isExecutable();
    if (helper && anyHooks && !telemetry)
        out << make(QStringLiteral("agent.helper"), QStringLiteral("Hook helper"), Status::Warn,
                    QStringLiteral("cortland-telemetry is missing: token usage won't show"),
                    QStringLiteral("Run `cortland --install-agent-hooks` to put the helpers back."));
    else if (helper)
        out << make(QStringLiteral("agent.helper"), QStringLiteral("Hook helper"), Status::Ok,
                    QStringLiteral("cortland-agent-status installed"));
    else if (anyHooks)
        out << make(QStringLiteral("agent.helper"), QStringLiteral("Hook helper"), Status::Fail,
                    QStringLiteral("hooks are installed but cortland-agent-status is missing"),
                    QStringLiteral("Run `cortland --install-agent-hooks` to put the helpers back."));
    else
        out << make(QStringLiteral("agent.helper"), QStringLiteral("Hook helper"), Status::Optional,
                    QStringLiteral("not installed (no hooks use it)"));
}

void toolChecks(QList<Check>& out, int timeoutMs) {
    const ToolVersion git = gitVersion(timeoutMs);
    if (!git.found)
        out << make(QStringLiteral("git"), QStringLiteral("Git"), Status::Fail, QStringLiteral("not found on PATH"),
                    QStringLiteral("Install git: changes, worktrees and the queue need it."));
    else if (!git.answered)
        out << make(QStringLiteral("git"), QStringLiteral("Git"), Status::Unknown,
                    git.timedOut ? QStringLiteral("found, but `git --version` didn't answer in time")
                                 : QStringLiteral("found, but `git --version` failed"));
    else
        out << make(QStringLiteral("git"), QStringLiteral("Git"), Status::Ok,
                    QStringLiteral("version %1").arg(safeToken(git.version)));

    if (QStandardPaths::findExecutable(QStringLiteral("gh")).isEmpty())
        out << make(QStringLiteral("github.cli"), QStringLiteral("GitHub CLI"), Status::Optional,
                    QStringLiteral("not installed (pull request features need `gh`)"));
    else
        out << make(QStringLiteral("github.cli"), QStringLiteral("GitHub CLI"), Status::Ok,
                    QStringLiteral("`gh` on PATH (sign-in not checked)"));
}

// [sandbox] allow_hosts, and what holds a pane to it. Counts only: the hosts
// are the person's to share.
void networkLimitChecks(QList<Check>& out, const QString& home, const QString& appDir) {
    QVariantMap values;
    QString error;
    QFile file(pathutil::configPath(home));
    const bool parsed = !file.exists() || (file.open(QIODevice::ReadOnly) && Config::parse(file.readAll(), values, error));
    int lists = 0, entries = 0;
    bool wrongType = false;
    QStringList bad;
    auto read = [&](const QVariant& value) {
        const auto hosts = Sandbox::hostList(value);
        if (!hosts) return;
        ++lists;
        wrongType = wrongType || (value.typeId() != QMetaType::QString && value.typeId() != QMetaType::QVariantList);
        entries += int(hosts->size());
        AllowedHosts::parse(*hosts, &bad);
    };
    const QVariantMap sandbox = values.value(QStringLiteral("sandbox")).toMap();
    read(sandbox.value(QStringLiteral("allow_hosts")));
    for (const QVariant& profile : sandbox.value(QStringLiteral("profile")).toList())
        read(profile.toMap().value(QStringLiteral("allow_hosts")));

    const QString id = QStringLiteral("sandbox.hosts"), label = QStringLiteral("Allowed hosts");
    if (!parsed)
        out << make(id, label, Status::Warn,
                    QStringLiteral("config.toml isn't valid TOML, so allow_hosts can't be read: new panes may have no limit"),
                    QStringLiteral("Fix ~/.config/cortland/config.toml: Cortland's window names the line."));
    else if (!lists)
        out << make(id, label, Status::Ok, QStringLiteral("not limited (no allow_hosts in config.toml)"));
    else if (wrongType)
        out << make(id, label, Status::Warn, QStringLiteral("an allow_hosts in config.toml isn't a list, so it allows nothing"),
                    QStringLiteral("Write it as allow_hosts = [\"example.com\"]."));
    else if (!bad.isEmpty())
        out << make(id, label, Status::Warn,
                    QStringLiteral("%1 of %2 allow_hosts entries can't be read and allow nothing").arg(bad.size()).arg(entries),
                    QStringLiteral("Use host names such as example.com, example.com:8443 or *.example.com. A new "
                                   "sandboxed pane names the bad ones."));
    else
        out << make(id, label, Status::Ok,
                    entries ? QStringLiteral("limited, %1 allow_hosts entries, all readable").arg(entries)
                            : QStringLiteral("limited to none (allow_hosts is empty)"));

    const QString helperId = QStringLiteral("sandbox.helper"), helperLabel = QStringLiteral("Network helper");
    const QString daemon = daemonBinary(appDir);
    if (daemon.isEmpty())
        out << make(helperId, helperLabel, Status::Unavailable, QStringLiteral("not looked for: it belongs beside cortlandd"));
    else if (QFileInfo(QFileInfo(daemon).absolutePath() + u'/' + QLatin1String(kSandboxNetHelper)).isExecutable())
        out << make(helperId, helperLabel, Status::Ok, QStringLiteral("cortland-sandbox-net installed"));
    else
        out << make(helperId, helperLabel, lists ? Status::Fail : Status::Warn,
                    lists ? QStringLiteral("cortland-sandbox-net is missing beside cortlandd: panes limited by allow_hosts can't start")
                          : QStringLiteral("cortland-sandbox-net is missing beside cortlandd: allow_hosts wouldn't work"),
                    QStringLiteral("Reinstall Cortland: the helper ships with it."));
}

void sandboxChecks(QList<Check>& out, const QString& home, const QString& appDir) {
    if (!Sandbox::available()) {
        out << make(QStringLiteral("sandbox.bwrap"), QStringLiteral("Sandbox"), Status::Optional,
                    QStringLiteral("bubblewrap not installed: sandboxed panes are off"),
                    QStringLiteral("Install bubblewrap (bwrap) to run panes sandboxed."));
        return;
    }
    out << make(QStringLiteral("sandbox.bwrap"), QStringLiteral("Sandbox"), Status::Ok,
                QStringLiteral("bubblewrap found"));
    // bwrap needs unprivileged user namespaces unless it is setuid.
    struct stat st {};
    const bool setuid = ::stat(QFile::encodeName(Sandbox::bwrapPath()).constData(), &st) == 0 && st.st_uid == 0 &&
                        (st.st_mode & S_ISUID);
    const QString clone = readProc(QStringLiteral("/proc/sys/kernel/unprivileged_userns_clone"));
    const QString maxNs = readProc(QStringLiteral("/proc/sys/user/max_user_namespaces"));
    const QString apparmor = readProc(QStringLiteral("/proc/sys/kernel/apparmor_restrict_unprivileged_userns"));
    if (setuid) {
        out << make(QStringLiteral("sandbox.userns"), QStringLiteral("User namespaces"), Status::Ok,
                    QStringLiteral("not needed (bwrap is setuid)"));
    } else if (clone == QLatin1String("0") || maxNs == QLatin1String("0")) {
        out << make(QStringLiteral("sandbox.userns"), QStringLiteral("User namespaces"), Status::Warn,
                    QStringLiteral("disabled by the kernel: sandboxed panes can't start"),
                    QStringLiteral("Enable unprivileged user namespaces (kernel.unprivileged_userns_clone=1)."));
    } else if (apparmor == QLatin1String("1")) {
        out << make(QStringLiteral("sandbox.userns"), QStringLiteral("User namespaces"), Status::Warn,
                    QStringLiteral("restricted by AppArmor: sandboxed panes may not start"),
                    QStringLiteral("Allow bwrap an AppArmor userns profile, or relax "
                                   "kernel.apparmor_restrict_unprivileged_userns."));
    } else if (clone.isEmpty() && maxNs.isEmpty()) {
        out << make(QStringLiteral("sandbox.userns"), QStringLiteral("User namespaces"), Status::Unknown,
                    QStringLiteral("couldn't be read"));
    } else {
        out << make(QStringLiteral("sandbox.userns"), QStringLiteral("User namespaces"), Status::Ok,
                    QStringLiteral("available"));
    }
    networkLimitChecks(out, home, appDir);
}

void desktopChecks(QList<Check>& out, const Options& o) {
    // Only looks: refresh() finds executables and asks xdg-terminal-exec
    // --print-id (bounded at 3 s); nothing is installed or enabled.
    Integrations in(o.home, QStringLiteral("cortland-ctl"));

    out << make(QStringLiteral("desktop.entry"), QStringLiteral("Launcher entry"),
                in.desktopFileInstalled() ? Status::Ok : Status::Optional,
                in.desktopFileInstalled() ? QStringLiteral("cortland.desktop installed")
                                          : QStringLiteral("cortland.desktop not found (app launchers won't list Cortland)"));
    if (!in.terminalChooser())
        out << make(QStringLiteral("desktop.terminal"), QStringLiteral("Default terminal"), Status::Optional,
                    QStringLiteral("xdg-terminal-exec not installed"));
    else if (in.defaultTerminal().isEmpty())
        out << make(QStringLiteral("desktop.terminal"), QStringLiteral("Default terminal"), Status::Unknown,
                    QStringLiteral("xdg-terminal-exec didn't name one"));
    else
        out << make(QStringLiteral("desktop.terminal"), QStringLiteral("Default terminal"),
                    in.isDefaultTerminal() ? Status::Ok : Status::Optional,
                    in.isDefaultTerminal() ? QStringLiteral("Cortland") : QStringLiteral("another terminal"),
                    in.isDefaultTerminal() ? QString()
                                           : QStringLiteral("To make Cortland the default: Preferences > Integrations."));
    if (in.omarchyShell())
        out << make(QStringLiteral("desktop.omarchy"), QStringLiteral("Omarchy bar widget"),
                    in.barWidgetInstalled() ? Status::Ok : Status::Optional,
                    in.barWidgetInstalled() ? QStringLiteral("installed") : QStringLiteral("not installed"),
                    in.barWidgetInstalled() ? QString() : QStringLiteral("Add it from Preferences > Integrations."));
    else
        out << make(QStringLiteral("desktop.omarchy"), QStringLiteral("Omarchy bar widget"), Status::Optional,
                    QStringLiteral("not on Omarchy"));
    out << make(QStringLiteral("desktop.hyprland"), QStringLiteral("Hyprland"),
                in.hyprland() ? Status::Ok : Status::Optional,
                in.hyprland() ? QStringLiteral("detected") : QStringLiteral("not detected"));
}

} // namespace

QString safeToken(const QString& value, const QString& fallback) {
    static const QRegularExpression re(QStringLiteral("^[A-Za-z0-9][A-Za-z0-9._+-]{0,63}\\z"));
    return re.match(value).hasMatch() ? value : fallback;
}

QString safeBuildId(const QString& value) {
    static const QRegularExpression re(QStringLiteral("^[0-9]+\\.[0-9]+"));
    return re.match(value).hasMatch() ? safeToken(value) : QStringLiteral("unrecognized");
}

QString installKind(bool portable, const QString& appDirectory) {
    if (portable) return QStringLiteral("appimage");
    if (QDir::cleanPath(appDirectory) == QLatin1String("/usr/bin")) return QStringLiteral("package");
    return QStringLiteral("build");
}

QString statusName(Status status) {
    switch (status) {
    case Status::Ok: return QStringLiteral("ok");
    case Status::Warn: return QStringLiteral("warn");
    case Status::Fail: return QStringLiteral("FAIL");
    case Status::Unavailable: return QStringLiteral("unavailable");
    case Status::Unknown: return QStringLiteral("unknown");
    case Status::Optional: return QStringLiteral("optional");
    }
    return QStringLiteral("unknown");
}

QList<Check> run(const Options& options) {
    const QString home = options.home.isEmpty() ? QDir::homePath() : options.home;
    QList<Check> out;
    const QString appDir = options.appDirectory.isEmpty() ? QCoreApplication::applicationDirPath() : options.appDirectory;
    appChecks(out, appDir);
    configChecks(out, home);
    daemonChecks(out, options, appDir);
    displayChecks(out);
    agentChecks(out, home);
    toolChecks(out, options.probeTimeoutMs);
    sandboxChecks(out, home, appDir);
    desktopChecks(out, options);
    return out;
}

QString format(const QList<Check>& checks) {
    int labelWidth = 0;
    for (const Check& c : checks) labelWidth = std::max(labelWidth, int(c.label.size()));
    QString text = QStringLiteral("Cortland doctor (read-only; nothing was changed)\n\n");
    int fails = 0, warns = 0;
    for (const Check& c : checks) {
        text += QStringLiteral("  %1  %2  %3\n")
                    .arg(statusName(c.status), -11)
                    .arg(c.label, -labelWidth)
                    .arg(c.detail);
        if (!c.remedy.isEmpty()) text += QStringLiteral("  %1  %2  -> %3\n").arg(QString(), -11).arg(QString(), -labelWidth).arg(c.remedy);
        if (c.status == Status::Fail) ++fails;
        if (c.status == Status::Warn) ++warns;
    }
    text += QStringLiteral("\n%1 failed, %2 to look at. Safe to share: no paths, names, keys or logs are included.\n")
                .arg(fails)
                .arg(warns);
    return text;
}

int exitCode(const QList<Check>& checks) {
    for (const Check& c : checks)
        if (c.status == Status::Fail) return 1;
    return 0;
}

int runCommand() {
    const QList<Check> checks = run();
    const QByteArray text = format(checks).toUtf8();
    std::fwrite(text.constData(), 1, size_t(text.size()), stdout);
    std::fflush(stdout);
    return exitCode(checks);
}

} // namespace doctor
