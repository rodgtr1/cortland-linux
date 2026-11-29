#include "desktop.h"

#include <QClipboard>
#include <QDir>
#include <QWindow>
#include <QProcess>
#include <QCoreApplication>
#include <QDBusConnection>
#include <QDBusMessage>
#include <QDesktopServices>
#include <QFileInfo>
#include <QFontDatabase>
#include <QGuiApplication>
#include <QUrl>

#include <algorithm>

void Desktop::copyText(const QString& text) const { QGuiApplication::clipboard()->setText(text); }

void Desktop::showInFileManager(const QString& path) const {
    const QFileInfo info(path);
    QDBusMessage call = QDBusMessage::createMethodCall("org.freedesktop.FileManager1", "/org/freedesktop/FileManager1",
                                                       "org.freedesktop.FileManager1", "ShowItems");
    call << QStringList{QUrl::fromLocalFile(info.absoluteFilePath()).toString()} << QString();
    const QDBusMessage reply = QDBusConnection::sessionBus().call(call, QDBus::Block, 2000);
    if (reply.type() == QDBusMessage::ReplyMessage) return;
    QDesktopServices::openUrl(QUrl::fromLocalFile(info.isDir() ? info.absoluteFilePath() : info.absolutePath()));
}

QStringList Desktop::monospaceFamilies() const {
    QStringList out;
    for (const QString& family : QFontDatabase::families())
        if (QFontDatabase::isFixedPitch(family) && !QFontDatabase::isPrivateFamily(family)) out << family;
    out.removeDuplicates();
    std::sort(out.begin(), out.end(), [](const QString& a, const QString& b) { return a.compare(b, Qt::CaseInsensitive) < 0; });
    return out;
}

QString Desktop::homePath() const { return QDir::homePath(); }

QString Desktop::runtimeDir() const { return qEnvironmentVariable("XDG_RUNTIME_DIR"); }

void Desktop::setRemoteApiEnabled(bool enabled) const {
    QProcess::startDetached(
        QStringLiteral("systemctl"),
        {QStringLiteral("--user"), enabled ? QStringLiteral("enable") : QStringLiteral("disable"),
         QStringLiteral("--now"), QStringLiteral("cortland-api")});
}

void Desktop::raise(QWindow* window) const {
    if (!window) return;
    window->requestActivate();
    if (!qEnvironmentVariableIsSet("HYPRLAND_INSTANCE_SIGNATURE")) return;
    // Hyprland 0.55+ takes Lua dispatches; older ones the classic dispatcher.
    const QString pid = QString::number(QCoreApplication::applicationPid());
    const QString lua = QStringLiteral("hl.dsp.focus({ window = \"pid:%1\" })").arg(pid);
    QProcess::startDetached("sh", {"-c", "hyprctl dispatch \"$1\" >/dev/null 2>&1 || hyprctl dispatch focuswindow \"pid:$2\" >/dev/null 2>&1",
                                   "sh", lua, pid});
}
