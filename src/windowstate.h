#pragma once

#include <QObject>
#include <QString>

// What a new window takes over from the last one, in window.json in
// Cortland's state folder: {"sidebar_width": 320}.
class WindowState : public QObject {
    Q_OBJECT
public:
    static constexpr int kSidebarDefault = 240;
    static constexpr int kSidebarMin = 180;
    static constexpr int kSidebarMax = 600;

    explicit WindowState(const QString& path = {}, QObject* parent = nullptr);

    // The saved width, within the limits; the default without a usable one.
    // A window narrower than this shows less (Main.qml's sidebarShownWidth).
    Q_INVOKABLE int sidebarWidth() const;
    // Replaces the file whole, keeping keys this build doesn't know. False if
    // it couldn't, or if there's a file that can't be read to keep them from.
    Q_INVOKABLE bool saveSidebarWidth(double width);
    QString path() const { return m_path; }

private:
    QString m_path;
};
