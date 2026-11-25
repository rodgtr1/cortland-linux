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
// Tests construct it with a temp directory and a fake `hyprctl`.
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

public:
    explicit Theme(const QString& currentDirectory = {}, QObject* parent = nullptr,
                   const QString& hyprctl = {});
    ~Theme() override;

    QString accent() const { return m_accent; }
    QString accentForeground() const;
    int radius() const { return m_radius; }
    QColor background() const { return m_palette.background; }
    QColor foreground() const { return m_palette.foreground; }
    QColor muted() const { return m_muted; }
    QColor surface() const { return m_surface; }
    bool dark() const { return m_dark; }
    const TerminalPalette& palette() const { return m_palette; }
    // ANSI color `index` (0-15) of the terminal palette, for UI accents that
    // should match the theme's red, green, yellow, and so on.
    Q_INVOKABLE QColor palette(int index) const { return m_palette.ansi.value(index, m_palette.foreground); }

    static QString readAccent(const QString& path);
    // Reads colors.toml into a palette, keeping `fallback` for missing keys.
    static TerminalPalette readPalette(const QString& path, const TerminalPalette& fallback = {});

signals:
    void changed();

private:
    void reload();
    void refreshRounding();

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
    QTimer m_roundingPoll, m_roundingTimeout;
};
