// Theme watching follows Omacut (MIT, David Heinemeier Hansson).
#include "theme.h"

#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QHash>
#include <QJsonDocument>
#include <QJsonObject>
#include <QRegularExpression>
#include <QSocketNotifier>
#include <QStandardPaths>
#include <cerrno>
#include <cmath>
#include <cstring>
#include <fcntl.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <unistd.h>

TerminalPalette::TerminalPalette() {
    // Tokyo Night, Omarchy's default theme, so a machine without Omarchy
    // still gets a coherent palette.
    ansi = {QColor("#1a1b26"), QColor("#f7768e"), QColor("#9ece6a"), QColor("#e0af68"),
            QColor("#7aa2f7"), QColor("#ad8ee6"), QColor("#449dab"), QColor("#a9b1d6"),
            QColor("#414868"), QColor("#ff7a93"), QColor("#b9f27c"), QColor("#ff9e64"),
            QColor("#7da6ff"), QColor("#bb9af7"), QColor("#0db9d7"), QColor("#c0caf5")};
}

Theme::Theme(const QString& directory, QObject* parent, const QString& hyprctl, const QString& eventSocket)
    : QObject(parent),
      m_directory(directory.isEmpty() ? QDir::homePath() + "/.local/state/omarchy/current" : directory) {
    m_debounce.setSingleShot(true);
    m_debounce.setInterval(80);
    connect(&m_watcher, &QFileSystemWatcher::directoryChanged, this, [this] { m_debounce.start(); });
    connect(&m_watcher, &QFileSystemWatcher::fileChanged, this, [this] { m_debounce.start(); });
    connect(&m_debounce, &QTimer::timeout, this, &Theme::reload);

    // Corners follow Hyprland's effective rounding, which themes and personal
    // overrides can both set, so ask hyprctl rather than reading its config.
    // Without Hyprland the corners stay sharp, like Omarchy's default.
    m_hyprctl = !hyprctl.isEmpty() ? hyprctl
              : directory.isEmpty() && !qEnvironmentVariableIsEmpty("HYPRLAND_INSTANCE_SIGNATURE")
                  ? QStandardPaths::findExecutable("hyprctl") : QString();
    m_roundingTimeout.setSingleShot(true);
    m_roundingTimeout.setInterval(500);
    connect(&m_roundingTimeout, &QTimer::timeout, &m_roundingProcess, &QProcess::kill);
    connect(&m_roundingProcess, &QProcess::errorOccurred, this, [this] { m_roundingTimeout.stop(); });
    connect(&m_roundingProcess, &QProcess::finished, this, [this](int code, QProcess::ExitStatus status) {
        m_roundingTimeout.stop();
        const auto value = QJsonDocument::fromJson(m_roundingProcess.readAllStandardOutput()).object().value("int");
        if (code != 0 || status != QProcess::NormalExit || !value.isDouble() || value.toInt(-1) < 0)
            return;
        if (value.toInt() != m_radius) {
            m_radius = value.toInt();
            emit changed();
        }
    });
    // Rounding changes only when Hyprland's config does (a theme switch
    // reloads it, as does saving hyprland.conf), and socket2 announces that
    // as "configreloaded>>". Reading it costs nothing between reloads, where
    // asking hyprctl every second cost a process a second.
    m_eventSocket = eventSocket;
    if (m_eventSocket.isEmpty() && !m_hyprctl.isEmpty() && hyprctl.isEmpty()) {
        // $XDG_RUNTIME_DIR/hypr since Hyprland 0.40, /tmp/hypr before.
        const QString signature = qEnvironmentVariable("HYPRLAND_INSTANCE_SIGNATURE");
        QStringList bases{QStringLiteral("/tmp/hypr/")};
        if (!qEnvironmentVariableIsEmpty("XDG_RUNTIME_DIR"))
            bases.prepend(qEnvironmentVariable("XDG_RUNTIME_DIR") + "/hypr/");
        for (const QString& base : bases)
            if (QFileInfo::exists(base + signature + "/.socket2.sock")) {
                m_eventSocket = base + signature + "/.socket2.sock";
                break;
            }
    }
    m_eventRetry.setSingleShot(true);
    m_eventRetry.setInterval(5000);
    connect(&m_eventRetry, &QTimer::timeout, this, &Theme::connectEvents);
    if (!m_hyprctl.isEmpty() && !m_eventSocket.isEmpty())
        connectEvents();
    reload();
}

void Theme::connectEvents() {
    closeEvents();
    const QByteArray path = QFile::encodeName(m_eventSocket);
    sockaddr_un addr{};
    addr.sun_family = AF_UNIX;
    if (path.isEmpty() || size_t(path.size()) >= sizeof addr.sun_path)
        return;
    memcpy(addr.sun_path, path.constData(), size_t(path.size()));
    const int fd = ::socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC | SOCK_NONBLOCK, 0);
    if (fd < 0)
        return;
    if (::connect(fd, reinterpret_cast<sockaddr*>(&addr), sizeof addr) != 0) {
        ::close(fd);
        m_eventRetry.start();  // Hyprland restarting, or not up yet
        return;
    }
    m_eventFd = fd;
    m_eventNotifier = new QSocketNotifier(fd, QSocketNotifier::Read, this);
    connect(m_eventNotifier, &QSocketNotifier::activated, this, &Theme::onEvents);
    // A reload may have happened while we weren't listening.
    if (m_roundingQueries > 0)
        refreshRounding();
}

void Theme::closeEvents() {
    delete m_eventNotifier;
    m_eventNotifier = nullptr;
    if (m_eventFd >= 0)
        ::close(m_eventFd);
    m_eventFd = -1;
    m_eventBuffer.clear();
}

void Theme::onEvents() {
    char buf[4096];
    bool reloaded = false;
    while (m_eventFd >= 0) {
        const ssize_t n = ::recv(m_eventFd, buf, sizeof buf, 0);
        if (n > 0) {
            m_eventBuffer.append(buf, n);
            continue;
        }
        if (n < 0 && (errno == EAGAIN || errno == EINTR))
            break;
        // Hyprland went away; try again in a while.
        closeEvents();
        m_eventRetry.start();
        return;
    }
    // Only whole lines; the rest waits for the next read.
    const qsizetype last = m_eventBuffer.lastIndexOf('\n');
    if (last < 0) {
        if (m_eventBuffer.size() > 65536)
            m_eventBuffer.clear();  // no newline in sight: not an event stream
        return;
    }
    for (const QByteArray& line : QByteArrayView(m_eventBuffer).left(last).toByteArray().split('\n'))
        if (line.startsWith("configreloaded>>"))
            reloaded = true;
    m_eventBuffer.remove(0, last + 1);
    if (reloaded)
        refreshRounding();
}

Theme::~Theme() {
    closeEvents();
    if (m_roundingProcess.state() != QProcess::NotRunning) {
        m_roundingProcess.kill();
        m_roundingProcess.waitForFinished(1000);
    }
}

void Theme::refreshRounding() {
    if (m_hyprctl.isEmpty() || m_roundingProcess.state() != QProcess::NotRunning)
        return;
    ++m_roundingQueries;
    m_roundingProcess.start(m_hyprctl, {"-j", "getoption", "decoration:rounding"});
    m_roundingTimeout.start();
}

namespace {

QString readText(const QString& path) {
    QFile file(path);
    return file.open(QIODevice::ReadOnly) ? QString::fromUtf8(file.readAll()) : QString();
}

// Every `name = "#rrggbb"` line of a colors.toml (a later one wins), and
// the first accent as written.
struct ColorKeys {
    QHash<QString, QColor> colors;
    QString accent;
    QColor value(const char* key, const QColor& fallback) const { return colors.value(key, fallback); }
    bool contains(const char* key) const { return colors.contains(key); }
    QColor value(const char* key) const { return colors.value(key); }
};

ColorKeys colorKeys(const QString& text) {
    ColorKeys keys;
    static const QRegularExpression line(R"re(^\s*([a-z_]+)\s*=\s*["'](#[0-9a-fA-F]{6})["'])re",
                                         QRegularExpression::MultilineOption);
    auto it = line.globalMatch(text);
    while (it.hasNext()) {
        const auto m = it.next();
        keys.colors.insert(m.captured(1), QColor(m.captured(2)));
        if (keys.accent.isEmpty() && m.capturedView(1) == u"accent")
            keys.accent = m.captured(2);
    }
    return keys;
}

QString accentOf(const ColorKeys& keys) { return keys.accent.isEmpty() ? QStringLiteral("#FFD60A") : keys.accent; }

// The same mapping Omarchy uses when it writes terminal configs (foot.ini,
// alacritty.toml) from colors.toml.
TerminalPalette paletteOf(const ColorKeys& keys, const TerminalPalette& fallback) {
    TerminalPalette p = fallback;
    auto pick = [&](const char* key, QColor& into) {
        if (keys.contains(key)) into = keys.value(key);
    };
    pick("background", p.background);
    pick("foreground", p.foreground);
    pick("selection", p.selection);
    pick("bright_foreground", p.cursor);
    static const char* order[16] = {"background", "red", "green", "yellow", "blue", "magenta", "cyan",
                                    "foreground", "muted", "bright_red", "bright_green", "bright_yellow",
                                    "bright_blue", "bright_magenta", "bright_cyan", "bright_foreground"};
    for (int i = 0; i < 16; ++i)
        pick(order[i], p.ansi[i]);
    return p;
}

} // namespace

QString Theme::readAccent(const QString& path) { return accentOf(colorKeys(readText(path))); }

TerminalPalette Theme::readPalette(const QString& path, const TerminalPalette& fallback) {
    return paletteOf(colorKeys(readText(path)), fallback);
}

// Black or white, whichever reads on the accent (WCAG relative luminance).
QString Theme::accentForeground() const {
    const QColor c(m_accent);
    auto linear = [](double v) { return v <= .04045 ? v / 12.92 : std::pow((v + .055) / 1.055, 2.4); };
    const double luminance = .2126 * linear(c.redF()) + .7152 * linear(c.greenF()) + .0722 * linear(c.blueF());
    return luminance > .179 ? "black" : "white";
}

void Theme::reload() {
    refreshRounding();
    const auto paths = m_watcher.files() + m_watcher.directories();
    if (!paths.isEmpty())
        m_watcher.removePaths(paths);

    // A theme switch replaces symlinks and files, so watch the parents too and
    // re-arm after every change. Watching the nearest existing ancestor means
    // installing Omarchy later works without restarting the app.
    QString ancestor = m_directory;
    while (!QFileInfo::exists(ancestor) && ancestor != "/")
        ancestor = QFileInfo(ancestor).absolutePath();
    QStringList candidates{ancestor, QFileInfo(ancestor).absolutePath(), m_directory,
                           m_directory + "/theme", m_directory + "/theme/colors.toml"};
    candidates.removeDuplicates();
    for (const auto& path : candidates)
        if (QFileInfo::exists(path))
            m_watcher.addPath(path);

    // One read and one pass per reload.
    const QString text = readText(m_directory + "/theme/colors.toml");
    const auto keys = colorKeys(text);
    const auto accent = accentOf(keys);
    const auto palette = paletteOf(keys, {});
    const QColor muted = keys.value("muted", QColor("#414868"));
    const QColor surface = keys.value("dark_background", palette.background.darker(115));
    static const QRegularExpression lightMode(R"re(^\s*mode\s*=\s*["']light)re", QRegularExpression::MultilineOption);
    const bool dark = !text.contains(lightMode);
    if (accent != m_accent || !(palette == m_palette) || muted != m_muted || surface != m_surface || dark != m_dark) {
        m_accent = accent;
        m_palette = palette;
        m_muted = muted;
        m_surface = surface;
        m_dark = dark;
        emit changed();
    }
}
