#pragma once

#include <QDir>
#include <QString>

namespace pathutil {

// Expands a leading "~" or "~/..." against `home` (defaults to the current
// user's home directory).
inline QString expandHome(const QString& path, const QString& home = QDir::homePath()) {
    if (path == QLatin1String("~")) return home;
    if (path.startsWith(QLatin1String("~/"))) return home + path.mid(1);
    return path;
}

// Whether `path` is `root` or inside it, by whole path components.
// Rejects empty `path` or `root` so an unset root never matches "/...".
inline bool isWithin(const QString& path, const QString& root) {
    if (path.isEmpty() || root.isEmpty()) return false;
    if (path == root) return true;
    return path.startsWith(root.endsWith(QLatin1Char('/')) ? root : root + QLatin1Char('/'));
}

inline QString configDir(const QString& home = QDir::homePath()) {
    return home + QStringLiteral("/.config/cortland");
}

inline QString configPath(const QString& home = QDir::homePath()) {
    return configDir(home) + QStringLiteral("/config.toml");
}

inline QString stateDir(const QString& home = QDir::homePath()) {
    return home + QStringLiteral("/.local/state/cortland");
}

}  // namespace pathutil
