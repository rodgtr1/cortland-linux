#include "sessionstore.h"

#include "panelayout.h"

#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QJsonDocument>
#include <QJsonObject>
#include <QSaveFile>

SessionStore::SessionStore(const QString& path, QObject* parent)
    : QObject(parent),
      m_path(path.isEmpty() ? QDir::homePath() + "/.local/state/cortland/session.json" : path) {}

QVariantMap SessionStore::load() {
    QFile f(m_path);
    if (!f.open(QIODevice::ReadOnly)) return {};
    const QByteArray data = f.readAll();
    f.close();
    if (data.trimmed().isEmpty()) return {};
    QJsonParseError err{};
    const QJsonDocument doc = QJsonDocument::fromJson(data, &err);
    QVariantMap session = doc.object().toVariantMap();
    const QVariantList saved = session.value("tabs").toList();
    QVariantList tabs;
    for (const QVariant& t : saved) {
        const QVariantMap tab = t.toMap();
        if (PaneLayout::valid(tab.value("tree").toMap())) tabs << tab;
    }
    // A session with no tabs is valid (the last one was closed); one whose
    // tabs are all unreadable is not.
    if (err.error != QJsonParseError::NoError || !doc.isObject() || (tabs.isEmpty() && !saved.isEmpty())) {
        // Unreadable: keep it for inspection rather than overwrite it later.
        QFile::remove(m_path + ".bak");
        QFile::rename(m_path, m_path + ".bak");
        return {};
    }
    if (tabs.isEmpty()) return {};
    session["tabs"] = tabs;
    return session;
}

bool SessionStore::save(const QVariantMap& session) {
    QDir().mkpath(QFileInfo(m_path).absolutePath());
    QSaveFile f(m_path);
    if (!f.open(QIODevice::WriteOnly)) return false;
    QVariantMap out = session;
    out["version"] = 1;
    f.write(QJsonDocument::fromVariant(out).toJson(QJsonDocument::Indented));
    return f.commit();
}
