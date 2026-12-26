// cortland-sandbox-net <socket> -- <program> [args…]
//
// Runs inside a sandbox that has no network but its own loopback. It listens on
// 127.0.0.1:kSandboxProxyPort, passes every connection on to the Unix socket
// (cortlandd's EgressProxy, outside), and becomes the program, which keeps this
// process's pid and terminal. A background process does the passing on, and ends
// when the program does. It decides nothing: what's allowed is up to the proxy.

#include "../src/sandboxnet.h"
#include "relay.h"

#include <arpa/inet.h>
#include <csignal>
#include <cstdio>
#include <cstring>
#include <fcntl.h>
#include <list>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <poll.h>
#include <sys/resource.h>
#include <sys/syscall.h>
#include <sys/un.h>
#include <sys/wait.h>
#include <unistd.h>
#include <vector>

namespace {

// At most this many, and fewer where the limit on open files is low: accept()
// failing for want of one would have poll() return at once, for ever.
size_t maxConnections() {
    rlimit limit{};
    if (::getrlimit(RLIMIT_NOFILE, &limit) != 0 || limit.rlim_cur > 1024) return 256;
    return limit.rlim_cur > 34 ? size_t(limit.rlim_cur - 32) / 2 : 1;
}

struct Connection {
    int program = -1;  // the TCP side
    int proxy = -1;    // the Unix socket
    Relay out, in;     // program to proxy, and back
    size_t slot = 0;   // where its two are in the poll list
};

int fail(const char* what) {
    std::fprintf(stderr, "cortland-sandbox-net: %s: %s\n", what, std::strerror(errno));
    return 125;
}

int listenOnLoopback() {
    const int fd = ::socket(AF_INET, SOCK_STREAM | SOCK_CLOEXEC | SOCK_NONBLOCK, 0);
    if (fd < 0) return -1;
    const int on = 1;
    ::setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, &on, sizeof on);
    sockaddr_in addr{};
    addr.sin_family = AF_INET;
    addr.sin_port = htons(kSandboxProxyPort);
    addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    if (::bind(fd, reinterpret_cast<sockaddr*>(&addr), sizeof addr) != 0 || ::listen(fd, 128) != 0) {
        const int err = errno;
        ::close(fd);
        errno = err;
        return -1;
    }
    return fd;
}

int connectToProxy(const sockaddr_un& addr) {
    // Blocking while it connects: on a Unix socket that waits only for room in
    // the queue, which cortlandd keeps emptying.
    const int fd = ::socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0);
    if (fd < 0) return -1;
    if (::connect(fd, reinterpret_cast<const sockaddr*>(&addr), sizeof addr) != 0) {
        ::close(fd);
        return -1;
    }
    ::fcntl(fd, F_SETFL, O_NONBLOCK);
    return fd;
}

void acceptAll(int listener, const sockaddr_un& proxy, std::list<Connection>& connections, size_t most) {
    while (connections.size() < most) {
        const int fd = ::accept4(listener, nullptr, nullptr, SOCK_CLOEXEC | SOCK_NONBLOCK);
        if (fd < 0) return;
        const int on = 1;
        ::setsockopt(fd, IPPROTO_TCP, TCP_NODELAY, &on, sizeof on);
        const int out = connectToProxy(proxy);
        if (out < 0) {
            // Said in the proxy's own terms, so the program reports something.
            static constexpr char kGone[] =
                "HTTP/1.1 502 Cortland's proxy isn't running\r\nContent-Length: 0\r\nConnection: close\r\n\r\n";
            (void)!::send(fd, kGone, sizeof kGone - 1, MSG_NOSIGNAL);
            ::close(fd);
            continue;
        }
        Connection& c = connections.emplace_back();
        c.program = fd;
        c.proxy = out;
    }
}

[[noreturn]] void serve(int listener, int programPidfd, const sockaddr_un& proxy) {
    std::list<Connection> connections;
    std::vector<pollfd> fds;
    const size_t most = maxConnections();
    for (;;) {
        // An fd nothing is wanted of is left out (-1): poll would report a
        // hangup on it again and again.
        const bool room = connections.size() < most;
        fds.assign({{programPidfd, POLLIN, 0}, {room ? listener : -1, POLLIN, 0}});
        for (Connection& c : connections) {
            const short program = short((c.out.wantsRead() ? POLLIN : 0) | (c.in.wantsWrite() ? POLLOUT : 0));
            const short proxySide = short((c.in.wantsRead() ? POLLIN : 0) | (c.out.wantsWrite() ? POLLOUT : 0));
            c.slot = fds.size();
            fds.push_back({program ? c.program : -1, program, 0});
            fds.push_back({proxySide ? c.proxy : -1, proxySide, 0});
        }
        if (::poll(fds.data(), nfds_t(fds.size()), -1) < 0) {
            if (errno == EINTR) continue;
            ::_exit(1);
        }
        if (fds[0].revents) ::_exit(0);
        for (auto it = connections.begin(); it != connections.end();) {
            if (fds[it->slot].revents || fds[it->slot + 1].revents) {
                it->out.pump(it->program, it->proxy);
                it->in.pump(it->proxy, it->program);
            }
            if (it->out.done() && it->in.done()) {
                ::close(it->program);
                ::close(it->proxy);
                it = connections.erase(it);
            } else {
                ++it;
            }
        }
        if (fds[1].revents) acceptAll(listener, proxy, connections, most);
    }
}

// The background process: nothing of the program's terminal or files.
[[noreturn]] void becomeServer(int listener, int programPidfd, const sockaddr_un& proxy) {
    ::setsid();
    ::signal(SIGHUP, SIG_IGN);
    (void)!::chdir("/");
    const int null = ::open("/dev/null", O_RDWR);
    for (int fd : {0, 1, 2}) {
        if (null >= 0) ::dup2(null, fd);
        else ::close(fd);
    }
    // The two it needs go to 3 and 4 (by way of copies, as either may be there
    // already), and everything else it was started with is closed.
    const int listenerCopy = ::fcntl(listener, F_DUPFD_CLOEXEC, 5);
    const int pidfdCopy = programPidfd >= 0 ? ::fcntl(programPidfd, F_DUPFD_CLOEXEC, 5) : -1;
    if (listenerCopy < 0) ::_exit(1);
    ::dup2(listenerCopy, 3);
    if (pidfdCopy >= 0) ::dup2(pidfdCopy, 4);
    else ::close(4);
    bool closed = false;
#ifdef SYS_close_range
    closed = ::syscall(SYS_close_range, 5u, ~0u, 0u) == 0;
#endif
    for (int fd = 5; !closed && fd < 1024; ++fd) ::close(fd);
    serve(3, pidfdCopy >= 0 ? 4 : -1, proxy);
}

}  // namespace

int main(int argc, char* argv[]) {
    if (argc < 4 || std::strcmp(argv[2], "--") != 0) {
        std::fprintf(stderr, "usage: cortland-sandbox-net <socket> -- <program> [args...]\n");
        return 2;
    }
    sockaddr_un proxy{};
    proxy.sun_family = AF_UNIX;
    if (std::strlen(argv[1]) >= sizeof proxy.sun_path) {
        errno = ENAMETOOLONG;
        return fail(argv[1]);
    }
    std::strcpy(proxy.sun_path, argv[1]);

    // Listening before the program starts, so its first request finds it.
    const int listener = listenOnLoopback();
    if (listener < 0) return fail("can't listen on 127.0.0.1");
    // Tells the background process when the program has ended. Without it (a
    // kernel before 5.3) the sandbox's own end stops that process.
    int pidfd = -1;
#ifdef SYS_pidfd_open
    pidfd = int(::syscall(SYS_pidfd_open, ::getpid(), 0));
#endif

    // Forked twice, so the program has no child it doesn't know about.
    const pid_t child = ::fork();
    if (child < 0) return fail("can't start");
    if (child == 0) {
        const pid_t server = ::fork();
        if (server == 0) becomeServer(listener, pidfd, proxy);
        ::_exit(server < 0 ? 1 : 0);
    }
    int status = 0;
    while (::waitpid(child, &status, 0) < 0 && errno == EINTR) {}
    if (WIFEXITED(status) && WEXITSTATUS(status) != 0) {
        errno = EAGAIN;
        return fail("can't start");
    }
    ::close(listener);
    if (pidfd >= 0) ::close(pidfd);
    ::execvp(argv[3], argv + 3);
    const int err = errno;
    std::fprintf(stderr, "cortland-sandbox-net: %s: %s\n", argv[3], std::strerror(err));
    return err == ENOENT ? 127 : 126;
}
