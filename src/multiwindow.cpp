#include "multiwindow.h"

#include "panenames.h"

#include <QFileInfo>
#include <QJsonArray>
#include <QSet>

MultiWindowState::MultiWindowState(QObject* parent) : QObject(parent) {}

void MultiWindowState::setSelf(const QString& windowId, const QString& label) {
    m_selfWindowId = windowId;
    m_selfLabel = label;
}

bool MultiWindowState::isSelf(const QString& windowId, const QString& label) const {
    if (!m_selfWindowId.isEmpty() && !windowId.isEmpty()) return windowId == m_selfWindowId;
    return !m_selfLabel.isEmpty() && label == m_selfLabel;
}

void MultiWindowState::setWindows(const QJsonArray& windows) {
    QVariantList others;
    bool selfSeen = false;
    for (const QJsonValue& v : windows) {
        const QJsonObject w = v.toObject();
        const QString id = w.value(QStringLiteral("windowId")).toString();
        QString label = w.value(QStringLiteral("label")).toString().trimmed();
        // This window appears once; a second entry with its label (two
        // windows on one host, from a daemon without ids) is another window.
        if (!selfSeen && isSelf(id, label)) {
            selfSeen = true;
            continue;
        }
        if (label.isEmpty()) label = tr("another window");
        others.append(QVariantMap{
            {QStringLiteral("windowId"), id},
            {QStringLiteral("label"), label},
            {QStringLiteral("remote"), w.value(QStringLiteral("remote")).toBool(false)},
            {QStringLiteral("active"), w.value(QStringLiteral("active")).toBool(false)},
        });
    }
    // Without any way to find itself, the list still holds this window.
    if (!selfSeen && !others.isEmpty() && m_selfWindowId.isEmpty() && m_selfLabel.isEmpty()) others.removeFirst();
    if (others == m_otherWindows) return;
    m_otherWindows = others;
    emit windowsChanged();
}

void MultiWindowState::applySnapshot(const QJsonObject& snapshot) {
    setWindows(snapshot.value(QStringLiteral("windows")).toArray());
    const QJsonObject sessions = snapshot.value(QStringLiteral("sessions")).toObject();
    bool changed = false;
    for (qsizetype i = m_openedElsewhere.size() - 1; i >= 0; --i) {
        const QString sid = m_openedElsewhere.at(i).value(QStringLiteral("sessionId")).toString();
        if (!sessions.contains(sid)) {
            m_openedElsewhere.removeAt(i);
            changed = true;
        }
    }
    for (auto it = m_sizes.begin(); it != m_sizes.end();) {
        if (!sessions.contains(it.key()))
            it = m_sizes.erase(it);
        else
            ++it;
    }
    if (changed) emit openedElsewhereChanged();
}

QString MultiWindowState::applyStateEvent(const QJsonObject& event) {
    const QString kind = event.value(QStringLiteral("kind")).toString();
    if (kind == QLatin1String("window_list")) {
        setWindows(event.value(QStringLiteral("windows")).toArray());
        return {};
    }
    if (kind == QLatin1String("session_opened")) {
        const QString sid = event.value(QStringLiteral("sessionId")).toString().trimmed();
        if (sid.isEmpty() || (m_isOpenHere && m_isOpenHere(sid))) return {};
        // A worker started with no pane is listed in the Agents inbox instead.
        if (event.value(QStringLiteral("meta")).toObject().value(QStringLiteral("headless")).toBool()) return {};
        for (const QVariantMap& m : std::as_const(m_openedElsewhere)) {
            if (m.value(QStringLiteral("sessionId")).toString() == sid) return {};
        }
        m_openedElsewhere.append(descriptorFromMeta(sid, event.value(QStringLiteral("paneId")).toString(),
                                                    event.value(QStringLiteral("meta")).toObject()));
        emit openedElsewhereChanged();
        return {};
    }
    if (kind == QLatin1String("pane_renamed")) {
        const QString paneId = event.value(QStringLiteral("paneId")).toString();
        const QString name = event.value(QStringLiteral("name")).toString();
        if (paneId.isEmpty()) return {};
        for (QVariantMap& m : m_openedElsewhere) {
            if (m.value(QStringLiteral("paneId")).toString() != paneId) continue;
            m[QStringLiteral("name")] = name;
            QVariantMap relabeled = descriptorFromMeta(QString(), QString(), QJsonObject::fromVariantMap(m));
            m[QStringLiteral("label")] = relabeled.value(QStringLiteral("label"));
            emit openedElsewhereChanged();
        }
        return {};
    }
    if (kind == QLatin1String("session_closed")) {
        const QString sid = event.value(QStringLiteral("sessionId")).toString();
        for (qsizetype i = 0; i < m_openedElsewhere.size(); ++i) {
            if (m_openedElsewhere.at(i).value(QStringLiteral("sessionId")).toString() == sid) {
                m_openedElsewhere.removeAt(i);
                emit openedElsewhereChanged();
                break;
            }
        }
        return m_sizes.remove(sid) > 0 ? sid : QString();
    }
    if (kind == QLatin1String("session_size")) {
        const QString sid = event.value(QStringLiteral("sessionId")).toString();
        if (sid.isEmpty()) return {};
        SessionSize s;
        s.cols = event.value(QStringLiteral("cols")).toInt();
        s.rows = event.value(QStringLiteral("rows")).toInt();
        s.ownerLabel = event.value(QStringLiteral("ownerLabel")).toString().trimmed();
        s.ownerWindowId = event.value(QStringLiteral("ownerWindowId")).toString();
        m_sizes.insert(sid, s);
        return sid;
    }
    return {};
}

void MultiWindowState::clear() {
    m_sizes.clear();
    if (!m_otherWindows.isEmpty()) {
        m_otherWindows.clear();
        emit windowsChanged();
    }
    if (!m_openedElsewhere.isEmpty()) {
        m_openedElsewhere.clear();
        emit openedElsewhereChanged();
    }
}

std::optional<MultiWindowState::SessionSize> MultiWindowState::foreignSize(const QString& sessionId) const {
    const auto it = m_sizes.constFind(sessionId);
    if (it == m_sizes.constEnd()) return std::nullopt;
    const SessionSize& s = it.value();
    if (s.cols <= 0 || s.rows <= 0) return std::nullopt;
    if (isSelf(s.ownerWindowId, s.ownerLabel)) return std::nullopt;
    // A session nobody owns (between owners) imposes nothing.
    if (s.ownerWindowId.isEmpty() && s.ownerLabel.isEmpty()) return std::nullopt;
    return s;
}

QString MultiWindowState::sizeBadgeText(const SessionSize& size) {
    const QString owner = size.ownerLabel.isEmpty() ? tr("another window") : size.ownerLabel;
    return tr("%1x%2, sized by %3").arg(size.cols).arg(size.rows).arg(owner);
}

QString MultiWindowState::windowsSummary() const {
    if (m_otherWindows.isEmpty()) return {};
    return tr("%1 windows").arg(m_otherWindows.size() + 1);
}

QString MultiWindowState::windowsTooltip() const {
    if (m_otherWindows.isEmpty()) return {};
    QStringList lines{tr("Also attached:")};
    for (const QVariant& v : m_otherWindows) {
        const QVariantMap w = v.toMap();
        const QString label = w.value(QStringLiteral("label")).toString();
        lines << (w.value(QStringLiteral("active")).toBool() ? tr("%1 (last active)").arg(label) : label);
    }
    return lines.join(QLatin1Char('\n'));
}

QVariantList MultiWindowState::openedElsewhere() const {
    QVariantList out;
    for (const QVariantMap& m : m_openedElsewhere) {
        // A session this window opened since (by request, or through a
        // reconnect) no longer counts as elsewhere.
        if (m_isOpenHere && m_isOpenHere(m.value(QStringLiteral("sessionId")).toString())) continue;
        out.append(m);
    }
    return out;
}

QVariantMap MultiWindowState::takeOpenedElsewhere(const QString& sessionId) {
    for (qsizetype i = 0; i < m_openedElsewhere.size(); ++i) {
        if (m_openedElsewhere.at(i).value(QStringLiteral("sessionId")).toString() != sessionId) continue;
        QVariantMap m = m_openedElsewhere.takeAt(i);
        emit openedElsewhereChanged();
        return m;
    }
    return {};
}

QVariantMap MultiWindowState::descriptorFromMeta(const QString& sessionId, const QString& paneId,
                                                 const QJsonObject& meta) {
    QStringList argv;
    for (const QJsonValue& a : meta.value(QStringLiteral("argv")).toArray()) argv << a.toString();
    const QString command = meta.value(QStringLiteral("command")).toString();
    const QString cwd = meta.value(QStringLiteral("cwd")).toString();
    const QString name = panenames::unlessReserved(meta.value(QStringLiteral("name")).toString().trimmed());
    const QString title = meta.value(QStringLiteral("title")).toString().trimmed();

    QVariantMap sandbox;
    if (meta.contains(QStringLiteral("sandbox"))) {
        const QJsonValue sb = meta.value(QStringLiteral("sandbox"));
        // A descriptor fed back in (pane_renamed) already holds the map.
        if (sb.isObject()) {
            sandbox = sb.toObject().toVariantMap();
        } else {
            const bool isSandboxed = sb.toBool(false);
            sandbox[QStringLiteral("sandbox")] = isSandboxed;
            if (meta.contains(QStringLiteral("sandboxAllowNetwork")))
                sandbox[QStringLiteral("sandboxNetwork")] = meta.value(QStringLiteral("sandboxAllowNetwork")).toBool(true);
            if (isSandboxed && meta.contains(QStringLiteral("sandboxRoot"))) {
                sandbox[QStringLiteral("confine")] = QVariantMap{
                    {QStringLiteral("root"), meta.value(QStringLiteral("sandboxRoot")).toString()},
                    {QStringLiteral("gitCommonDir"), meta.value(QStringLiteral("sandboxGitCommonDir")).toString()},
                    {QStringLiteral("gitConfigProtected"),
                     meta.value(QStringLiteral("sandboxGitConfigProtected")).toBool()},
                };
                if (meta.contains(QStringLiteral("sandboxHosts"))) {
                    QVariantMap confine = sandbox.value(QStringLiteral("confine")).toMap();
                    confine[QStringLiteral("hosts")] =
                        meta.value(QStringLiteral("sandboxHosts")).toVariant().toStringList();
                    sandbox[QStringLiteral("confine")] = confine;
                }
            }
        }
    }

    QString label = name;
    if (label.isEmpty()) label = title;
    if (label.isEmpty() && !argv.isEmpty()) label = QFileInfo(argv.first()).fileName();
    if (label.isEmpty() && !command.isEmpty()) label = command.section(QLatin1Char(' '), 0, 0, QString::SectionSkipEmpty);
    if (label.isEmpty() && !cwd.isEmpty()) label = QFileInfo(cwd).fileName();
    if (label.isEmpty()) label = tr("Terminal");

    QVariantMap item{
        {QStringLiteral("sessionId"), sessionId.isEmpty() ? meta.value(QStringLiteral("sessionId")).toString() : sessionId},
        {QStringLiteral("paneId"), paneId.isEmpty() ? meta.value(QStringLiteral("paneId")).toString() : paneId},
        {QStringLiteral("cwd"), cwd},
        {QStringLiteral("name"), name},
        {QStringLiteral("title"), title},
        {QStringLiteral("command"), command},
        {QStringLiteral("argv"), argv},
        {QStringLiteral("label"), label},
    };
    if (!sandbox.isEmpty()) item[QStringLiteral("sandbox")] = sandbox;
    return item;
}
