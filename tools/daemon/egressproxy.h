#pragma once

#include "allowedhosts.h"

#include <QHostAddress>
#include <QObject>

#include <functional>
#include <sys/types.h>

class QSocketNotifier;

namespace cortlandd {

// Whether an address is on the public internet. Everything else is refused:
// loopback, private, shared (100.64.0.0/10), link-local, multicast,
// unspecified, reserved and documentation ranges, and any IPv6 form that
// carries an IPv4 address (mapped, NAT64, 6to4, Teredo), even a public one.
bool isPublicAddress(const QHostAddress& address);

// The way out of a sandbox that has no network: an HTTP proxy on a Unix socket
// mounted into it, reached through cortland-sandbox-net. It takes only CONNECT,
// only to the hosts and ports listed, and passes the bytes on unread. It looks
// names up itself, and connects to the very address it checked.
//
// Answers: 200 once connected. 403 is a refusal: not listed, an address in
// place of a name, or a name with no public address. 502 and 504 mean it was
// allowed but the host couldn't be found or reached. 400, 405, 408 and 431 are
// for a request it won't take, 503 for too many at once.
//
// Nothing blocks. It lives on the thread that calls listen().
class EgressProxy : public QObject {
    Q_OBJECT
public:
    struct Limits {
        int requestMs = 10000;     // to send the whole request
        int connectMs = 10000;     // for one address
        int openMs = 30000;        // for the lookup and every address tried
        int halfClosedMs = 60000;  // with one side finished and the other silent
        int maxConnections = 128;
    };
    static constexpr qsizetype kMaxRequestBytes = 8 * 1024;
    static constexpr int kMaxAddressesTried = 8;

    using Resolved = std::function<void(const QList<QHostAddress>&)>;
    // Calls back on `context`'s thread, and not once it's gone.
    using Resolver = std::function<void(const QString& host, QObject* context, Resolved done)>;
    // A non-blocking socket, connected or connecting; -1 with errno set.
    using Connector = std::function<int(const QHostAddress& address, quint16 port)>;

    explicit EgressProxy(const AllowedHosts& hosts, QObject* parent = nullptr);
    // For tests, which have no internet to reach.
    EgressProxy(const AllowedHosts& hosts, Resolver resolver, Connector connector, const Limits& limits,
                QObject* parent = nullptr);
    ~EgressProxy() override;

    // On a socket only this user can open. Makes its folder if need be, but
    // leaves an existing one's permissions alone.
    bool listen(const QString& socketPath, QString* error = nullptr);
    // Ends every connection too.
    void close();
    int connectionCount() const { return m_connections; }

    // Each time it answers 403: whom the program asked for, and nothing else of it.
    std::function<void(const QString& host, quint16 port)> onRefused;
    // Each time a listed host has sent something.
    std::function<void()> onReceived;

private:
    class Connection;

    void onAcceptable();

    const AllowedHosts m_hosts;
    const Resolver m_resolver;
    const Connector m_connector;
    const Limits m_limits;
    QString m_path;
    int m_fd = -1;
    dev_t m_device = 0;  // of the socket file it made
    ino_t m_inode = 0;
    QSocketNotifier* m_notifier = nullptr;
    int m_connections = 0;
};

}  // namespace cortlandd
