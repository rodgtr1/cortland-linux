// For the tests of EgressProxy: a proxy whose resolver and connector are the
// test's, with servers on this machine standing in for hosts on the internet.
#pragma once
#include <QHash>
#include <QLocalSocket>
#include <QTemporaryDir>
#include <QTimer>

#include <arpa/inet.h>
#include <list>
#include <memory>
#include <netinet/in.h>
#include <sys/socket.h>
#include <thread>
#include <unistd.h>
#include <vector>

#include "egressproxy.h"

namespace egresstest {

// A program's connection to the proxy.
struct Client {
    QLocalSocket socket;
    QByteArray got;

    explicit Client(const QString& path, const QByteArray& request = {}) {
        QObject::connect(&socket, &QLocalSocket::readyRead, &socket, [this] { got += socket.readAll(); });
        socket.connectToServer(path);
        if (!request.isEmpty()) send(request);
    }
    void send(const QByteArray& data) {
        socket.write(data);
        socket.flush();
    }
    void finishSending() { ::shutdown(int(socket.socketDescriptor()), SHUT_WR); }
    bool ended() const { return socket.state() == QLocalSocket::UnconnectedState; }
    int status() const { return got.startsWith("HTTP/1.1 ") ? got.mid(9, 3).toInt() : 0; }
};

inline QByteArray connectRequest(const QByteArray& target) {
    return "CONNECT " + target + " HTTP/1.1\r\nHost: " + target + "\r\n\r\n";
}

// Sends back what each client sends, then ends its side when the client has. In
// threads with plain sockets: a QTcpSocket whose peer has finished sending
// drops what it had still to write.
class EchoServer {
public:
    EchoServer() : m_fd(::socket(AF_INET, SOCK_STREAM | SOCK_CLOEXEC, 0)) {
        sockaddr_in at{};
        at.sin_family = AF_INET;
        at.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
        socklen_t size = sizeof at;
        if (::bind(m_fd, reinterpret_cast<sockaddr*>(&at), size) != 0 || ::listen(m_fd, 64) != 0 ||
            ::getsockname(m_fd, reinterpret_cast<sockaddr*>(&at), &size) != 0)
            return;
        m_port = ntohs(at.sin_port);
        m_threads.emplace_back([this] {
            for (int fd; (fd = ::accept4(m_fd, nullptr, nullptr, SOCK_CLOEXEC)) >= 0;) {
                m_clients.push_back(fd);
                m_threads.emplace_back([fd] {
                    char buf[16384];
                    for (ssize_t n; (n = ::recv(fd, buf, sizeof buf, 0)) > 0;)
                        if (::send(fd, buf, size_t(n), MSG_NOSIGNAL) != n) break;
                    ::shutdown(fd, SHUT_WR);
                });
            }
        });
    }
    ~EchoServer() {
        ::shutdown(m_fd, SHUT_RDWR);  // ends accept4
        if (!m_threads.empty()) m_threads.front().join();
        for (int fd : m_clients) ::shutdown(fd, SHUT_RDWR);
        for (auto it = m_threads.begin(); it != m_threads.end(); ++it)
            if (it->joinable()) it->join();
        for (int fd : m_clients) ::close(fd);
        ::close(m_fd);
    }
    quint16 serverPort() const { return m_port; }  // 0 if it couldn't start

private:
    const int m_fd;
    quint16 m_port = 0;
    std::vector<int> m_clients;
    std::list<std::thread> m_threads;  // the first one accepts, and adds the rest
};

struct Rig {
    QTemporaryDir dir{QStringLiteral("/tmp/egress-XXXXXX")};
    QString path = dir.filePath(QStringLiteral("out/p.sock"));
    QHash<QString, QList<QHostAddress>> names;  // what each resolves to
    QHash<QString, quint16> servers;            // address to a port here; others refuse
    QStringList lookedUp, connected;            // in order
    int lookupMs = 0;
    cortlandd::EgressProxy::Limits limits;
    std::unique_ptr<cortlandd::EgressProxy> proxy;
    EchoServer echo;

    bool start(const QStringList& hosts) {
        if (!echo.serverPort()) return false;
        proxy = std::make_unique<cortlandd::EgressProxy>(
            AllowedHosts::parse(hosts),
            [this](const QString& host, QObject* context, cortlandd::EgressProxy::Resolved done) {
                lookedUp << host;
                QTimer::singleShot(lookupMs, context, [done, found = names.value(host)] { done(found); });
            },
            [this](const QHostAddress& address, quint16 port) {
                connected << QStringLiteral("%1 %2").arg(address.toString()).arg(port);
                sockaddr_in to{};
                to.sin_family = AF_INET;
                to.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
                // Port 1 here: nothing listens, so the connection is refused.
                to.sin_port = htons(servers.value(address.toString(), 1));
                const int fd = ::socket(AF_INET, SOCK_STREAM | SOCK_CLOEXEC | SOCK_NONBLOCK, 0);
                (void)!::connect(fd, reinterpret_cast<sockaddr*>(&to), sizeof to);
                return fd;
            },
            limits);
        return proxy->listen(path);
    }
    // A listed name that reaches `echo`.
    void serve(const QString& host, const QString& address = QStringLiteral("93.184.215.14")) {
        names[host] << QHostAddress(address);
        servers[address] = echo.serverPort();
    }
};

}  // namespace egresstest
