#pragma once

#include <QObject>

class QWindow;

// Small desktop services for QML: the clipboard and the file manager.
class Desktop : public QObject {
    Q_OBJECT
public:
    using QObject::QObject;
    Q_INVOKABLE void copyText(const QString& text) const;
    // Opens the file manager on `path`'s folder with `path` selected, through
    // org.freedesktop.FileManager1 when one answers, else on the folder.
    Q_INVOKABLE void showInFileManager(const QString& path) const;
    // Installed fixed-pitch font families, sorted, for the font pickers.
    Q_INVOKABLE QStringList monospaceFamilies() const;
    // Brings `window` to the front: Qt's activation request, and on
    // Hyprland also a focus dispatch for this process's window, since a
    // request from outside the window (the bar, a global keybinding) has
    // no activation token and the compositor would otherwise ignore it.
    // Nothing else changes elsewhere.
    Q_INVOKABLE void raise(QWindow* window) const;
    // The home folder, for showing paths as ~/...
    Q_INVOKABLE QString homePath() const;
    // $XDG_RUNTIME_DIR, for expanding the api.sock path in Preferences -> Remote.
    Q_INVOKABLE QString runtimeDir() const;
    // Enables/starts or disables/stops the cortland-api user service asynchronously.
    Q_INVOKABLE void setRemoteApiEnabled(bool enabled) const;
};
