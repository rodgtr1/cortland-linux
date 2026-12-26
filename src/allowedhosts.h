#pragma once

#include <QJsonArray>
#include <QJsonObject>
#include <QList>
#include <QString>
#include <QStringList>

// The hosts a sandboxed pane may reach, as the person lists them:
//
//   example.com          that name, on port 443
//   example.com:8443     that name, on that port only
//   *.example.com        every name below example.com, at any depth, but not
//                        example.com itself
//
// Names only, never addresses, and * nowhere else. An entry that isn't one of
// these is dropped, so it allows nothing; an empty list allows nothing.
class AllowedHosts {
public:
    static constexpr quint16 kDefaultPort = 443;

    AllowedHosts() = default;
    // Each dropped entry adds a line to `errors`, saying why.
    static AllowedHosts parse(const QStringList& entries, QStringList* errors = nullptr);

    bool allows(const QString& host, quint16 port) const;
    // Whether everything this list allows, `other` allows too.
    bool allowsNoMoreThan(const AllowedHosts& other) const;
    bool isEmpty() const { return m_entries.isEmpty(); }

    // A full host name in ASCII letters, digits, "-" and ".". Not an address in
    // any form a resolver takes for one (127.1, 0x7f000001): the last label
    // must begin with a letter.
    static bool isHostName(const QString& name);
    // Whether it could be an IP address, in one of those forms or as IPv6.
    static bool looksLikeAddress(const QString& name);
    // A port in plain decimal, 1 to 65535; 0 if it isn't one.
    static quint16 parsePort(const QString& text);

private:
    struct Entry {
        QString name;  // lower case; for a wildcard, what follows "*."
        quint16 port = kDefaultPort;
        bool wildcard = false;
        bool covers(const QString& host) const;
    };
    QList<Entry> m_entries;
};

// The hosts a sandbox's proxy refused: each one's name, port and how often.
// Never more of a request than that. Capped, as a program inside picks the names.
class RefusedHosts {
public:
    static constexpr int kMax = 50;
    struct Host {
        QString name;  // a host name in lower case, or an address
        quint16 port = 0;
        qint64 count = 0;
        // As allow_hosts would have it: "example.com", "example.com:8443".
        QString entry() const;
    };

    // False, and nothing kept, when `name` is neither a host name nor an address.
    // Past kMax the one refused longest ago makes way.
    bool add(const QString& name, quint16 port);
    // The latest refused first.
    const QList<Host>& hosts() const { return m_hosts; }
    bool isEmpty() const { return m_hosts.isEmpty(); }
    // Refusals of the hosts that made way.
    qint64 dropped() const { return m_dropped; }

    // {hosts: [{host, port, count}], dropped}, to hand to the next cortlandd.
    QJsonObject toJson() const;
    static RefusedHosts fromJson(const QJsonObject& o);
    // One host as Host::entry writes it; empty when `entry` isn't one.
    static RefusedHosts ofEntry(const QString& entry);

private:
    QList<Host> m_hosts;
    qint64 m_dropped = 0;
};
