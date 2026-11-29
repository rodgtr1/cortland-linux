#pragma once

#include <QColor>
#include <QFileSystemWatcher>
#include <QObject>
#include <QProcess>
#include <QTimer>
#include <QVector>

// The terminal colors, read from an Omarchy theme's colors.toml.
struct TerminalPalette {
    QColor background{"#1a1b26"};
    QColor foreground{"#a9b1d6"};
    QColor cursor{"#c0caf5"};
    QColor selection{"#292e42"};
    QVector<QColor> ansi;  // the 16 ANSI colors

    TerminalPalette();
    bool operator==(const TerminalPalette& o) const {
        return background == o.background && foreground == o.foreground && cursor == o.cursor &&
               selection == o.selection && ansi == o.ansi;
    }
};

// Follows the Omarchy theme live: the accent and window colors for the UI,
// the terminal palette for panes, and Hyprland's window rounding as `radius`.
// Rounding is read with `hyprctl` at startup, on a theme change, and when
// Hyprland's event socket (socket2) says its config reloaded; nothing polls.
// Tests construct it with a temp directory, a fake `hyprctl`, and their own
// event socket.
class Theme : public QObject {
    Q_OBJECT
    Q_PROPERTY(QString accent READ accent NOTIFY changed)
    Q_PROPERTY(QString accentForeground READ accentForeground NOTIFY changed)
    Q_PROPERTY(int radius READ radius NOTIFY changed)
    Q_PROPERTY(QColor background READ background NOTIFY changed)
    Q_PROPERTY(QColor foreground READ foreground NOTIFY changed)
    Q_PROPERTY(QColor muted READ muted NOTIFY changed)
    Q_PROPERTY(QColor surface READ surface NOTIFY changed)
    Q_PROPERTY(bool dark READ dark NOTIFY changed)
    // The Mac app's Catppuccin roles, derived from the Omarchy theme: the
    // window background steps darker (mantle, crust) and lighter toward the
    // text (surface0..2, overlay0, subtext0); the status colors are the
    // theme's own red, green, and yellow.
    Q_PROPERTY(QColor mantle READ mantle NOTIFY changed)
    Q_PROPERTY(QColor crust READ crust NOTIFY changed)
    Q_PROPERTY(QColor surface0 READ surface0 NOTIFY changed)
    Q_PROPERTY(QColor surface1 READ surface1 NOTIFY changed)
    Q_PROPERTY(QColor surface2 READ surface2 NOTIFY changed)
    Q_PROPERTY(QColor overlay0 READ overlay0 NOTIFY changed)
    Q_PROPERTY(QColor subtext0 READ subtext0 NOTIFY changed)
    Q_PROPERTY(QColor success READ success NOTIFY changed)
    Q_PROPERTY(QColor warning READ warning NOTIFY changed)
    Q_PROPERTY(QColor error READ error NOTIFY changed)

public:
    // `eventSocket`: Hyprland's socket2; by default found from
    // HYPRLAND_INSTANCE_SIGNATURE when hyprctl is used.
    explicit Theme(const QString& currentDirectory = {}, QObject* parent = nullptr,
                   const QString& hyprctl = {}, const QString& eventSocket = {});
    ~Theme() override;

    QString accent() const { return m_accent; }
    QString accentForeground() const;
    int radius() const { return m_radius; }
    QColor background() const { return m_palette.background; }
    QColor foreground() const { return m_palette.foreground; }
    QColor muted() const { return m_muted; }
    QColor surface() const { return m_surface; }
    bool dark() const { return m_dark; }
    QColor mantle() const { return toward(QColor(Qt::black), m_dark ? 0.18 : 0.04); }
    QColor crust() const { return toward(QColor(Qt::black), m_dark ? 0.32 : 0.08); }
    QColor surface0() const { return toward(m_palette.foreground, 0.12); }
    QColor surface1() const { return toward(m_palette.foreground, 0.20); }
    QColor surface2() const { return toward(m_palette.foreground, 0.28); }
    QColor overlay0() const { return toward(m_palette.foreground, 0.45); }
    QColor subtext0() const { return toward(m_palette.foreground, 0.75); }
    QColor success() const { return palette(2); }
    QColor warning() const { return palette(3); }
    QColor error() const { return palette(1); }
    const TerminalPalette& palette() const { return m_palette; }
    // ANSI color `index` (0-15) of the terminal palette, for UI accents that
    // should match the theme's red, green, yellow, and so on.
    Q_INVOKABLE QColor palette(int index) const { return m_palette.ansi.value(index, m_palette.foreground); }

    static QString readAccent(const QString& path);
    // Whether the event socket is connected (for tests).
    bool followingHyprland() const { return m_eventFd >= 0; }
    // How many times hyprctl has been started (for tests).
    int roundingQueries() const { return m_roundingQueries; }
    // The window background moved `amount` (0..1) of the way to `target`.
    QColor toward(const QColor& target, double amount) const {
        const QColor b = m_palette.background;
        return QColor::fromRgbF(b.redF() + (target.redF() - b.redF()) * amount,
                                b.greenF() + (target.greenF() - b.greenF()) * amount,
                                b.blueF() + (target.blueF() - b.blueF()) * amount);
    }
    // Reads colors.toml into a palette, keeping `fallback` for missing keys.
    static TerminalPalette readPalette(const QString& path, const TerminalPalette& fallback = {});

signals:
    void changed();

private:
    void reload();
    void refreshRounding();
    void connectEvents();
    void onEvents();
    void closeEvents();

    QString m_directory;
    QString m_accent = "#FFD60A";
    TerminalPalette m_palette;
    QColor m_muted{"#414868"};
    QColor m_surface{"#13141c"};
    bool m_dark = true;
    QFileSystemWatcher m_watcher;
    QTimer m_debounce;
    QString m_hyprctl;
    int m_radius = 0;
    QProcess m_roundingProcess;
    QTimer m_roundingTimeout;
    // Hyprland's event socket, and a retry while it isn't there.
    QString m_eventSocket;
    int m_eventFd = -1;
    class QSocketNotifier* m_eventNotifier = nullptr;
    QByteArray m_eventBuffer;
    QTimer m_eventRetry;
    int m_roundingQueries = 0;
};
