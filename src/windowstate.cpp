#include "windowstate.h"

#include "pathutil.h"

#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QJsonDocument>
#include <QJsonObject>
#include <QSaveFile>

namespace {

const QLatin1String kSidebarKey("sidebar_width");

// The file's object; empty when there's no file or it isn't one. `readable`
// is false when something is there that can't be read.
QJsonObject readObject(const QString& path, bool* readable = nullptr) {
    if (readable) *readable = true;
    const QFileInfo info(path);
    if (!info.exists()) return {};
    QFile f(path);
    // Only a regular file: opening a pipe would hang the window.
    if (!info.isFile() || !f.open(QIODevice::ReadOnly)) {
        if (readable) *readable = false;
        return {};
    }
    return QJsonDocument::fromJson(f.readAll()).object();
}

}  // namespace

WindowState::WindowState(const QString& path, QObject* parent)
    : QObject(parent),
      m_path(path.isEmpty() ? pathutil::stateDir() + QStringLiteral("/window.json") : path) {}

int WindowState::sidebarWidth() const {
    const QJsonValue saved = readObject(m_path).value(kSidebarKey);
    if (!saved.isDouble()) return kSidebarDefault;
    return qRound(qBound(double(kSidebarMin), saved.toDouble(), double(kSidebarMax)));
}

bool WindowState::saveSidebarWidth(double width) {
    bool readable = false;
    QJsonObject state = readObject(m_path, &readable);
    if (!readable || !QDir().mkpath(QFileInfo(m_path).absolutePath())) return false;
    state.insert(kSidebarKey, qRound(width));
    QSaveFile f(m_path);
    if (!f.open(QIODevice::WriteOnly)) return false;
    f.write(QJsonDocument(state).toJson(QJsonDocument::Indented));
    return f.commit();
}
