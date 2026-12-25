#pragma once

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
