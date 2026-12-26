#include "allowedhosts.h"

#include <QHostAddress>

#include <algorithm>

namespace {

bool isDigit(QChar c) { return c >= u'0' && c <= u'9'; }
bool isLetter(QChar c) { return (c >= u'a' && c <= u'z') || (c >= u'A' && c <= u'Z'); }

}  // namespace

bool AllowedHosts::isHostName(const QString& name) {
    if (name.isEmpty() || name.size() > 253) return false;
    const QStringList labels = name.split(u'.');
    for (const QString& label : labels) {
        if (label.isEmpty() || label.size() > 63 || label.startsWith(u'-') || label.endsWith(u'-')) return false;
        if (!std::all_of(label.begin(), label.end(), [](QChar c) { return isDigit(c) || isLetter(c) || c == u'-'; }))
            return false;
    }
    return isLetter(labels.last().front());
}

bool AllowedHosts::looksLikeAddress(const QString& name) {
    if (name.contains(u':')) return true;
    const QString last = name.section(u'.', -1);
    return !last.isEmpty() && isDigit(last.front());
}

quint16 AllowedHosts::parsePort(const QString& text) {
    if (text.isEmpty() || text.size() > 5 || text.startsWith(u'0') || !std::all_of(text.begin(), text.end(), isDigit))
        return 0;
    const uint port = text.toUInt();
    return port <= 65535 ? quint16(port) : 0;
}

AllowedHosts AllowedHosts::parse(const QStringList& entries, QStringList* errors) {
    AllowedHosts out;
    for (const QString& text : entries) {
        auto bad = [&](const QString& why) {
            if (errors) errors->append(QStringLiteral("\"%1\": %2").arg(text, why));
        };
        Entry e;
        QString name = text;
        if (text.contains(QLatin1String("://"))) {
            bad(QStringLiteral("give the host name alone, without %1").arg(text.left(text.indexOf(u':') + 3)));
            continue;
        }
        if (text.count(u':') == 1) {
            name = text.section(u':', 0, 0);
            e.port = parsePort(text.section(u':', 1));
            if (!e.port) {
                bad(QStringLiteral("the port must be a number from 1 to 65535"));
                continue;
            }
        }
        e.wildcard = name.startsWith(QLatin1String("*."));
        if (e.wildcard) name = name.mid(2);
        if (name.contains(u'*')) {
            bad(QStringLiteral("* can only be the whole first part, as in *.example.com"));
        } else if (looksLikeAddress(name)) {
            bad(QStringLiteral("must be a host name, not an address"));
        } else if (!isHostName(name)) {
            bad(QStringLiteral("isn't a host name (for one with other letters, use its xn-- form)"));
        } else {
            e.name = name.toLower();
            out.m_entries.append(e);
        }
    }
    return out;
}

bool AllowedHosts::Entry::covers(const QString& host) const {
    return wildcard ? host.size() > name.size() + 1 && host.endsWith(u'.' + name) : host == name;
}

bool AllowedHosts::allows(const QString& host, quint16 port) const {
    if (!isHostName(host)) return false;
    const QString name = host.toLower();
    return std::any_of(m_entries.begin(), m_entries.end(),
                       [&](const Entry& e) { return e.port == port && e.covers(name); });
}

bool AllowedHosts::allowsNoMoreThan(const AllowedHosts& other) const {
    // One entry at a time is enough: no set of narrower entries adds up to a
    // wildcard, which allows names without end.
    return std::all_of(m_entries.begin(), m_entries.end(), [&](const Entry& mine) {
        return std::any_of(other.m_entries.begin(), other.m_entries.end(), [&](const Entry& theirs) {
            if (theirs.port != mine.port) return false;
            if (!mine.wildcard) return theirs.covers(mine.name);
            return theirs.wildcard && (mine.name == theirs.name || theirs.covers(mine.name));
        });
    });
}

QString RefusedHosts::Host::entry() const {
    if (port == AllowedHosts::kDefaultPort) return name;
    return (name.contains(u':') ? QStringLiteral("[%1]:%2") : QStringLiteral("%1:%2")).arg(name).arg(port);
}

bool RefusedHosts::add(const QString& name, quint16 port) {
    QString host = name.toLower();
    if (!AllowedHosts::isHostName(host)) {
        // An address only as Qt writes it: what a program sent in its place may
        // be anything with a colon in it, a URL say.
        if (host.startsWith(u'[') && host.endsWith(u']')) host = host.mid(1, host.size() - 2);
        const QHostAddress address(host);
        if (address.isNull() || !address.scopeId().isEmpty()) return false;
        host = address.toString();
    }
    const auto at = std::find_if(m_hosts.begin(), m_hosts.end(),
                                 [&](const Host& h) { return h.name == host && h.port == port; });
    if (at != m_hosts.end()) {
        ++at->count;
        std::rotate(m_hosts.begin(), at, at + 1);
        return true;
    }
    if (m_hosts.size() >= kMax) m_dropped += m_hosts.takeLast().count;
    m_hosts.prepend({host, port, 1});
    return true;
}

QJsonObject RefusedHosts::toJson() const {
    QJsonArray list;
    for (const Host& h : m_hosts)
        list << QJsonObject{{QStringLiteral("host"), h.name}, {QStringLiteral("port"), h.port}, {QStringLiteral("count"), h.count}};
    return {{QStringLiteral("hosts"), list}, {QStringLiteral("dropped"), m_dropped}};
}

RefusedHosts RefusedHosts::fromJson(const QJsonObject& o) {
    RefusedHosts out;
    const QJsonArray list = o.value(QStringLiteral("hosts")).toArray();
    for (auto it = list.end(); it != list.begin();) {  // the latest is added last
        const QJsonObject h = (--it)->toObject();
        const int port = h.value(QStringLiteral("port")).toInt();
        if (port < 1 || port > 65535 || !out.add(h.value(QStringLiteral("host")).toString(), quint16(port))) continue;
        out.m_hosts.first().count = std::max<qint64>(1, h.value(QStringLiteral("count")).toInteger(1));
    }
    out.m_dropped += std::max<qint64>(0, o.value(QStringLiteral("dropped")).toInteger());
    return out;
}

RefusedHosts RefusedHosts::ofEntry(const QString& entry) {
    RefusedHosts out;
    const qsizetype colon = entry.lastIndexOf(u':');
    const bool hasPort = colon > 0 && (entry.count(u':') == 1 || entry.at(colon - 1) == u']');
    const quint16 port = hasPort ? AllowedHosts::parsePort(entry.mid(colon + 1)) : AllowedHosts::kDefaultPort;
    if (port) out.add(hasPort ? entry.left(colon) : entry, port);
    return out;
}
