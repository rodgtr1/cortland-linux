#include "allowedhosts.h"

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
