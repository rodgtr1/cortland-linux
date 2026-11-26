#pragma once

#include <QObject>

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
    // The home folder, for showing paths as ~/...
    Q_INVOKABLE QString homePath() const;
};
