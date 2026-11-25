// Theme watching follows Omacut (MIT, David Heinemeier Hansson).
#include "theme.h"

#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QHash>
#include <QJsonDocument>
#include <QJsonObject>
#include <QRegularExpression>
#include <QStandardPaths>
#include <cmath>

TerminalPalette::TerminalPalette() {
    // Tokyo Night, Omarchy's default theme, so a machine without Omarchy
    // still gets a coherent palette.
    ansi = {QColor("#1a1b26"), QColor("#f7768e"), QColor("#9ece6a"), QColor("#e0af68"),
            QColor("#7aa2f7"), QColor("#ad8ee6"), QColor("#449dab"), QColor("#a9b1d6"),
            QColor("#414868"), QColor("#ff7a93"), QColor("#b9f27c"), QColor("#ff9e64"),
            QColor("#7da6ff"), QColor("#bb9af7"), QColor("#0db9d7"), QColor("#c0caf5")};
}

Theme::Theme(const QString& directory, QObject* parent, const QString& hyprctl)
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
    m_roundingPoll.setInterval(1000);
    connect(&m_roundingPoll, &QTimer::timeout, this, &Theme::refreshRounding);
    if (!m_hyprctl.isEmpty())
        m_roundingPoll.start();
    reload();
}

Theme::~Theme() {
    if (m_roundingProcess.state() != QProcess::NotRunning) {
        m_roundingProcess.kill();
        m_roundingProcess.waitForFinished(1000);
    }
}

void Theme::refreshRounding() {
    if (m_hyprctl.isEmpty() || m_roundingProcess.state() != QProcess::NotRunning)
        return;
    m_roundingProcess.start(m_hyprctl, {"-j", "getoption", "decoration:rounding"});
    m_roundingTimeout.start();
}

QString Theme::readAccent(const QString& path) {
    QFile file(path);
    if (file.open(QIODevice::ReadOnly)) {
        const QRegularExpression expression(R"re(^\s*accent\s*=\s*["'](#[0-9a-fA-F]{6})["'])re",
                                            QRegularExpression::MultilineOption);
        const auto match = expression.match(QString::fromUtf8(file.readAll()));
        if (match.hasMatch())
            return match.captured(1);
    }
    return "#FFD60A";
}

static QHash<QString, QColor> readColorKeys(const QString& path) {
    QHash<QString, QColor> keys;
    QFile file(path);
    if (!file.open(QIODevice::ReadOnly))
        return keys;
    static const QRegularExpression line(R"re(^\s*([a-z_]+)\s*=\s*["'](#[0-9a-fA-F]{6})["'])re",
                                         QRegularExpression::MultilineOption);
    auto it = line.globalMatch(QString::fromUtf8(file.readAll()));
    while (it.hasNext()) {
        const auto m = it.next();
        keys.insert(m.captured(1), QColor(m.captured(2)));
    }
    return keys;
}

// The same mapping Omarchy uses when it writes terminal configs (foot.ini,
// alacritty.toml) from colors.toml.
TerminalPalette Theme::readPalette(const QString& path, const TerminalPalette& fallback) {
    const auto keys = readColorKeys(path);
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

    const QString colors = m_directory + "/theme/colors.toml";
    const auto accent = readAccent(colors);
    const auto palette = readPalette(colors);
    const auto keys = readColorKeys(colors);
    const QColor muted = keys.value("muted", QColor("#414868"));
    const QColor surface = keys.value("dark_background", palette.background.darker(115));
    QFile file(colors);
    bool dark = true;
    if (file.open(QIODevice::ReadOnly))
        dark = !QString::fromUtf8(file.readAll()).contains(QRegularExpression(R"re(^\s*mode\s*=\s*["']light)re",
                                                                             QRegularExpression::MultilineOption));
    if (accent != m_accent || !(palette == m_palette) || muted != m_muted || surface != m_surface || dark != m_dark) {
        m_accent = accent;
        m_palette = palette;
        m_muted = muted;
        m_surface = surface;
        m_dark = dark;
        emit changed();
    }
}
