#include "egressproxy.h"

#include "relay.h"

#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QHostInfo>
#include <QSocketNotifier>
#include <QTimer>

#include <algorithm>
#include <cerrno>
#include <cstring>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <sys/resource.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/un.h>
#include <unistd.h>

namespace cortlandd {

bool isPublicAddress(const QHostAddress& address) {
    auto within = [&](std::initializer_list<const char*> ranges) {
        for (const char* range : ranges)
            if (address.isInSubnet(QHostAddress::parseSubnet(QLatin1String(range)))) return true;
        return false;
    };
    if (address.protocol() == QAbstractSocket::IPv4Protocol)
        return !within({"0.0.0.0/8", "10.0.0.0/8", "100.64.0.0/10", "127.0.0.0/8", "169.254.0.0/16", "172.16.0.0/12",
                        "192.0.0.0/24", "192.0.2.0/24", "192.88.99.0/24", "192.168.0.0/16", "198.18.0.0/15",
                        "198.51.100.0/24", "203.0.113.0/24", "224.0.0.0/4", "240.0.0.0/4"});
    if (address.protocol() == QAbstractSocket::IPv6Protocol)
        // Only 2000::/3 is given out for public use: that leaves out loopback,
        // fc00::/7, fe80::/10, multicast, ::ffff:0:0/96 and 64:ff9b::/96. Within
        // it, Teredo (in 2001::/23), 6to4 and documentation.
        return within({"2000::/3"}) && !within({"2001::/23", "2001:db8::/32", "2002::/16", "3fff::/20"});
    return false;
}

namespace {

void resolveHost(const QString& host, QObject* context, EgressProxy::Resolved done) {
    // The final dot keeps the resolver from trying the name with this machine's
    // search domains added, which would be another name than the one listed.
    QHostInfo::lookupHost(host + u'.', context, [done](const QHostInfo& info) { done(info.addresses()); });
}

int connectTo(const QHostAddress& address, quint16 port) {
    sockaddr_storage storage{};
    socklen_t size = 0;
    if (address.protocol() == QAbstractSocket::IPv4Protocol) {
        auto* in = reinterpret_cast<sockaddr_in*>(&storage);
        in->sin_family = AF_INET;
        in->sin_port = htons(port);
        in->sin_addr.s_addr = htonl(address.toIPv4Address());
        size = sizeof *in;
    } else {
        auto* in6 = reinterpret_cast<sockaddr_in6*>(&storage);
        in6->sin6_family = AF_INET6;
        in6->sin6_port = htons(port);
        const Q_IPV6ADDR bytes = address.toIPv6Address();
        std::memcpy(&in6->sin6_addr, &bytes, sizeof bytes);
        size = sizeof *in6;
    }
    const int fd = ::socket(storage.ss_family, SOCK_STREAM | SOCK_CLOEXEC | SOCK_NONBLOCK, 0);
    if (fd < 0) return -1;
    if (::connect(fd, reinterpret_cast<sockaddr*>(&storage), size) != 0 && errno != EINPROGRESS) {
        const int err = errno;
        ::close(fd);
        errno = err;
        return -1;
    }
    return fd;
}

struct Request {
    int status = 0;  // 0 when it can be taken
    QString why;
    QString host;
    quint16 port = 0;
};

bool isTokenChar(char c) {
    return (c >= '0' && c <= '9') || (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') ||
           (c != '\0' && std::strchr("!#$%&'*+-.^_`|~", c));
}

bool isToken(const QByteArray& text) { return !text.isEmpty() && std::all_of(text.begin(), text.end(), isTokenChar); }

// `head` is everything before the blank line. Only the request line counts
// here; the headers go nowhere, but must still be well formed.
Request parseRequest(const QByteArray& head) {
    auto refuse = [](int status, const char* why) { return Request{status, QString::fromLatin1(why), {}, 0}; };
    const QByteArray flat = QByteArray(head).replace("\r\n", "\n");
    for (const uchar c : flat)
        if ((c < 0x20 || c == 0x7f) && c != '\n' && c != '\t')
            return refuse(400, "The request has a control character");
    if (flat.count('\n') != head.count("\r\n")) return refuse(400, "The request's lines must end in CRLF");

    QList<QByteArray> lines = flat.split('\n');
    const QList<QByteArray> words = lines.takeFirst().split(' ');
    if (words.size() != 3 || !isToken(words[0]) || words[1].isEmpty() ||
        (words[2] != "HTTP/1.1" && words[2] != "HTTP/1.0"))
        return refuse(400, "Malformed request line");
    for (const QByteArray& line : std::as_const(lines)) {
        const qsizetype colon = line.indexOf(':');
        if (colon < 0 || !isToken(line.left(colon))) return refuse(400, "Malformed header");
        const QByteArray name = line.left(colon).toLower();
        if (name == "content-length" || name == "transfer-encoding")
            return refuse(400, "A CONNECT request has no body");
    }
    if (words[0] != "CONNECT") return refuse(405, "Only CONNECT (https) goes through this proxy");

    const QString target = QString::fromLatin1(words[1]);
    const qsizetype colon = target.lastIndexOf(u':');
    Request out;
    out.host = target.left(qMax(colon, qsizetype(0))).toLower();
    out.port = colon < 0 ? 0 : AllowedHosts::parsePort(target.mid(colon + 1));
    if (!out.port) return refuse(400, "CONNECT needs host:port");
    if (AllowedHosts::looksLikeAddress(out.host)) {
        out.status = 403;
        out.why = QStringLiteral("Addresses aren't allowed, only listed host names");
        return out;
    }
    if (!AllowedHosts::isHostName(out.host)) return refuse(400, "Malformed host name");
    return out;
}

const char* statusName(int status) {
    switch (status) {
    case 400: return "Bad Request";
    case 403: return "Forbidden";
    case 405: return "Method Not Allowed";
    case 408: return "Request Timeout";
    case 431: return "Request Header Fields Too Large";
    case 502: return "Bad Gateway";
    case 503: return "Service Unavailable";
    case 504: return "Gateway Timeout";
    }
    return "Error";
}

// cortlandd needs files for its panes: a sandbox that opens connection after
// connection must not use them up. New files get the lowest free number, so a
// high one means many are open.
bool shortOfFiles(int fd) {
    rlimit limit{};
    return ::getrlimit(RLIMIT_NOFILE, &limit) == 0 && limit.rlim_cur != RLIM_INFINITY &&
           rlim_t(fd) >= limit.rlim_cur / 2;
}

}  // namespace

class EgressProxy::Connection : public QObject {
public:
    Connection(int client, EgressProxy* proxy)
        : QObject(proxy), m_proxy(proxy), m_client(client), m_clientRead(client, QSocketNotifier::Read),
          m_clientWrite(client, QSocketNotifier::Write) {
        m_clientWrite.setEnabled(false);
        connect(&m_clientRead, &QSocketNotifier::activated, this, &Connection::onClient);
        connect(&m_clientWrite, &QSocketNotifier::activated, this, &Connection::onClient);
        m_timer.setSingleShot(true);
        connect(&m_timer, &QTimer::timeout, this, &Connection::onTimeout);
        m_connectTimer.setSingleShot(true);
        connect(&m_connectTimer, &QTimer::timeout, this, [this] {
            m_timedOut = true;
            tryNextAddress();
        });
        m_timer.start(proxy->m_limits.requestMs);
    }

    ~Connection() override {
        dropServer();
        m_clientRead.setEnabled(false);
        m_clientWrite.setEnabled(false);
        ::close(m_client);
    }

    void answer(int status, const QString& why) {
        dropServer();
        m_connectTimer.stop();
        if (status == 403 && m_proxy->onRefused) m_proxy->onRefused(m_request.host, m_request.port);
        const QByteArray body = "Cortland: " + why.toUtf8() + ".\n";
        const QByteArray reply = "HTTP/1.1 " + QByteArray::number(status) + ' ' + statusName(status) +
                                 (status == 405 ? "\r\nAllow: CONNECT" : "") +
                                 "\r\nContent-Type: text/plain; charset=utf-8\r\nContent-Length: " +
                                 QByteArray::number(body.size()) + "\r\nConnection: close\r\n\r\n" + body;
        // The first thing sent on this socket, so there's room for it.
        (void)!::send(m_client, reply.constData(), size_t(reply.size()), MSG_NOSIGNAL);
        ::shutdown(m_client, SHUT_WR);
        // Closing with input unread could lose the answer on its way: read what
        // still comes, but not for long.
        m_state = State::Answered;
        m_clientRead.setEnabled(true);
        m_timer.start(1000);
    }

private:
    enum class State { Request, Opening, Relaying, Answered };

    void finish() {
        m_timer.stop();
        m_connectTimer.stop();
        m_clientRead.setEnabled(false);
        m_clientWrite.setEnabled(false);
        dropServer();
        deleteLater();
    }

    // deleteLater, as this may be one of the notifier's own signals.
    void dropServer() {
        for (QSocketNotifier** n : {&m_serverRead, &m_serverWrite}) {
            if (!*n) continue;
            (*n)->setEnabled(false);
            (*n)->deleteLater();
            *n = nullptr;
        }
        if (m_server >= 0) ::close(m_server);
        m_server = -1;
    }

    void onTimeout() {
        switch (m_state) {
        case State::Request: return answer(408, QStringLiteral("The request took too long"));
        case State::Opening: return answer(504, QStringLiteral("%1 didn't answer in time").arg(m_request.host));
        case State::Relaying:
        case State::Answered: return finish();
        }
    }

    void onClient() {
        if (m_state == State::Relaying) return relay();
        char buf[4096];
        const ssize_t n = ::recv(m_client, buf, sizeof buf, 0);
        if (n < 0 && (errno == EAGAIN || errno == EWOULDBLOCK || errno == EINTR)) return;
        if (m_state == State::Answered) {
            if (n <= 0) finish();
            return;
        }
        if (n < 0 || (n == 0 && m_input.isEmpty())) return finish();
        if (n == 0) return answer(400, QStringLiteral("The request is incomplete"));
        m_input.append(buf, n);
        const qsizetype end = m_input.indexOf("\r\n\r\n");
        if ((end < 0 ? m_input.size() : end + 4) > kMaxRequestBytes)
            return answer(431, QStringLiteral("The request is too large"));
        if (end >= 0) open(end);
    }

    void open(qsizetype end) {
        // Nothing more is read until it's connected.
        m_clientRead.setEnabled(false);
        m_state = State::Opening;
        m_request = parseRequest(m_input.left(end));
        m_input.remove(0, end + 4);
        if (m_request.status) return answer(m_request.status, m_request.why);
        // Before the lookup: that alone would tell a name's DNS server something.
        if (!m_proxy->m_hosts.allows(m_request.host, m_request.port))
            return answer(403, QStringLiteral("%1:%2 isn't on the list of allowed hosts")
                                   .arg(m_request.host).arg(m_request.port));
        m_timer.start(m_proxy->m_limits.openMs);
        m_proxy->m_resolver(m_request.host, this, [this](const QList<QHostAddress>& found) {
            if (m_state != State::Opening) return;  // it took too long
            if (found.isEmpty()) return answer(502, QStringLiteral("%1 couldn't be found").arg(m_request.host));
            for (const QHostAddress& address : found)
                if (isPublicAddress(address) && m_addresses.size() < kMaxAddressesTried) m_addresses.append(address);
            if (m_addresses.isEmpty())
                return answer(403, QStringLiteral("%1 has no public address").arg(m_request.host));
            tryNextAddress();
        });
    }

    void tryNextAddress() {
        dropServer();
        m_connectTimer.stop();
        while (!m_addresses.isEmpty()) {
            m_server = m_proxy->m_connector(m_addresses.takeFirst(), m_request.port);
            if (m_server < 0) {
                m_error = errno;
                continue;
            }
            m_serverWrite = new QSocketNotifier(m_server, QSocketNotifier::Write, this);
            connect(m_serverWrite, &QSocketNotifier::activated, this, &Connection::onServer);
            m_connectTimer.start(m_proxy->m_limits.connectMs);
            return;
        }
        if (m_timedOut) return answer(504, QStringLiteral("%1 didn't answer in time").arg(m_request.host));
        answer(502, QStringLiteral("Couldn't connect to %1: %2")
                        .arg(m_request.host, QString::fromLocal8Bit(std::strerror(m_error))));
    }

    void onServer() {
        if (m_state == State::Relaying) return relay();
        int err = 0;
        socklen_t size = sizeof err;
        if (::getsockopt(m_server, SOL_SOCKET, SO_ERROR, &err, &size) != 0) err = errno;
        if (err) {
            m_error = err;
            return tryNextAddress();
        }
        m_connectTimer.stop();
        m_timer.stop();
        const int on = 1;
        ::setsockopt(m_server, IPPROTO_TCP, TCP_NODELAY, &on, sizeof on);
        ::setsockopt(m_server, SOL_SOCKET, SO_KEEPALIVE, &on, sizeof on);  // a server that vanished
        m_serverRead = new QSocketNotifier(m_server, QSocketNotifier::Read, this);
        connect(m_serverRead, &QSocketNotifier::activated, this, &Connection::onServer);
        static constexpr char kConnected[] = "HTTP/1.1 200 Connection established\r\n\r\n";
        m_in.preload(kConnected, sizeof kConnected - 1);
        m_out.preload(m_input.constData(), size_t(m_input.size()));  // sent before the answer came
        m_input.clear();
        m_state = State::Relaying;
        relay();
    }

    void relay() {
        const bool sent = m_out.pump(m_client, m_server);
        const size_t before = m_in.bytesRead();
        const bool received = m_in.pump(m_server, m_client);
        if (m_in.bytesRead() > before && m_proxy->onReceived) m_proxy->onReceived();
        if (m_out.done() && m_in.done()) return finish();
        // Quiet is fine while both sides are open; once one has finished, the
        // other may never say it has too.
        if ((m_out.done() || m_in.done()) && (sent || received || !m_timer.isActive()))
            m_timer.start(m_proxy->m_limits.halfClosedMs);
        m_clientRead.setEnabled(m_out.wantsRead());
        m_serverWrite->setEnabled(m_out.wantsWrite());
        m_serverRead->setEnabled(m_in.wantsRead());
        m_clientWrite.setEnabled(m_in.wantsWrite());
    }

    EgressProxy* const m_proxy;
    const int m_client;
    int m_server = -1;
    State m_state = State::Request;
    QByteArray m_input;
    Request m_request;
    QList<QHostAddress> m_addresses;  // checked, and still to try
    int m_error = 0;
    bool m_timedOut = false;
    Relay m_out, m_in;  // client to server, and back
    QSocketNotifier m_clientRead, m_clientWrite;
    QSocketNotifier* m_serverRead = nullptr;
    QSocketNotifier* m_serverWrite = nullptr;
    QTimer m_timer, m_connectTimer;
};

EgressProxy::EgressProxy(const AllowedHosts& hosts, QObject* parent)
    : EgressProxy(hosts, resolveHost, connectTo, Limits(), parent) {}

EgressProxy::EgressProxy(const AllowedHosts& hosts, Resolver resolver, Connector connector, const Limits& limits,
                         QObject* parent)
    : QObject(parent), m_hosts(hosts), m_resolver(std::move(resolver)), m_connector(std::move(connector)),
      m_limits(limits) {}

EgressProxy::~EgressProxy() { close(); }

bool EgressProxy::listen(const QString& socketPath, QString* error) {
    close();
    const QByteArray path = QFile::encodeName(socketPath);
    auto failed = [&](const QString& why) {
        if (error) *error = QStringLiteral("%1: %2").arg(socketPath, why);
        if (m_fd >= 0) ::close(m_fd);
        m_fd = -1;
        return false;
    };
    sockaddr_un addr{};
    addr.sun_family = AF_UNIX;
    if (path.isEmpty() || size_t(path.size()) >= sizeof addr.sun_path)
        return failed(QStringLiteral("the path is empty or too long for a socket"));
    std::memcpy(addr.sun_path, path.constData(), size_t(path.size()));

    // Made for this user only from the start. QDir::mkpath can't do that in the
    // Qt 6.7 that packaged cortlandds are built with.
    const QString folder = QFileInfo(socketPath).absolutePath();
    if (!QFileInfo::exists(folder) &&
        (!QDir().mkpath(QFileInfo(folder).path()) ||
         (::mkdir(QFile::encodeName(folder).constData(), 0700) != 0 && errno != EEXIST)))
        return failed(QStringLiteral("can't create its folder"));
    struct stat info{};
    if (::lstat(path.constData(), &info) == 0) {
        if (!S_ISSOCK(info.st_mode)) return failed(QStringLiteral("something else is there"));
        ::unlink(path.constData());  // left by an earlier cortlandd
    }

    m_fd = ::socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC | SOCK_NONBLOCK, 0);
    if (m_fd < 0) return failed(QString::fromLocal8Bit(std::strerror(errno)));
    // Nobody can connect before listen(), by when only this user may.
    if (::bind(m_fd, reinterpret_cast<sockaddr*>(&addr), sizeof addr) != 0)
        return failed(QString::fromLocal8Bit(std::strerror(errno)));
    if (::chmod(path.constData(), 0600) != 0 || ::lstat(path.constData(), &info) != 0 || ::listen(m_fd, 128) != 0) {
        const QString why = QString::fromLocal8Bit(std::strerror(errno));
        ::unlink(path.constData());
        return failed(why);
    }
    m_path = socketPath;
    m_device = info.st_dev;
    m_inode = info.st_ino;
    m_notifier = new QSocketNotifier(m_fd, QSocketNotifier::Read, this);
    connect(m_notifier, &QSocketNotifier::activated, this, &EgressProxy::onAcceptable);
    return true;
}

void EgressProxy::close() {
    if (m_fd < 0) return;
    delete m_notifier;
    m_notifier = nullptr;
    ::close(m_fd);
    m_fd = -1;
    // Unless another cortlandd, taking over, has its own there by now.
    const QByteArray path = QFile::encodeName(m_path);
    struct stat info{};
    if (::lstat(path.constData(), &info) == 0 && info.st_dev == m_device && info.st_ino == m_inode)
        ::unlink(path.constData());
    const QObjectList all = children();
    for (QObject* child : all) delete dynamic_cast<Connection*>(child);
}

void EgressProxy::onAcceptable() {
    while (m_fd >= 0) {
        const int fd = ::accept4(m_fd, nullptr, nullptr, SOCK_CLOEXEC | SOCK_NONBLOCK);
        if (fd < 0) {
            if (errno == EINTR || errno == ECONNABORTED) continue;
            if (errno != EAGAIN && errno != EWOULDBLOCK) {
                // Out of files, say: the notifier would fire again at once.
                m_notifier->setEnabled(false);
                QTimer::singleShot(1000, m_notifier, [n = m_notifier] { n->setEnabled(true); });
            }
            return;
        }
        ucred peer{};
        socklen_t size = sizeof peer;
        if (::getsockopt(fd, SOL_SOCKET, SO_PEERCRED, &peer, &size) != 0 || peer.uid != ::getuid()) {
            ::close(fd);
            continue;
        }
        // Past the limit, even an answer would hold on to a file for a while.
        if (m_connections >= m_limits.maxConnections * 2) {
            ::close(fd);
            continue;
        }
        auto* c = new Connection(fd, this);
        ++m_connections;
        connect(c, &QObject::destroyed, this, [this] { --m_connections; });
        if (m_connections > m_limits.maxConnections || shortOfFiles(fd))
            c->answer(503, QStringLiteral("Too many connections at once"));
    }
}

}  // namespace cortlandd
