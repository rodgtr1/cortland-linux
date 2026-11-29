#include "ptyprocess.h"

#include <QFile>
#include <QFileInfo>
#include <QSocketNotifier>
#include <cerrno>
#include <csignal>
#include <cstdlib>
#include <thread>
#include <poll.h>
#include <fcntl.h>
#include <pty.h>
#include <sys/prctl.h>
#include <sys/syscall.h>
#include <linux/landlock.h>
#include <sys/ioctl.h>
#include <sys/wait.h>
#include <unistd.h>

namespace {

// Runs in the forked child: only raw syscalls.
void scopeToSelf() {
#if defined(LANDLOCK_SCOPE_ABSTRACT_UNIX_SOCKET) && defined(SYS_landlock_create_ruleset)
    const long abi = syscall(SYS_landlock_create_ruleset, nullptr, 0, LANDLOCK_CREATE_RULESET_VERSION);
    if (abi < 6) return;  // scopes arrived in ABI 6
    landlock_ruleset_attr attr{};
    attr.scoped = LANDLOCK_SCOPE_ABSTRACT_UNIX_SOCKET | LANDLOCK_SCOPE_SIGNAL;
    const int fd = int(syscall(SYS_landlock_create_ruleset, &attr, sizeof attr, 0));
    if (fd < 0) return;
    if (prctl(PR_SET_NO_NEW_PRIVS, 1, 0, 0, 0) == 0) syscall(SYS_landlock_restrict_self, fd, 0);
    close(fd);
#endif
}

// Runs in the forked child: closes every descriptor but stdio, so nothing
// the app has open (other panes' pty masters, the control socket, files)
// leaks into the shell. close_range() when the kernel has it, else a loop
// bounded by the descriptor limit.
void closeInheritedFds() {
#ifdef SYS_close_range
    if (syscall(SYS_close_range, 3u, ~0u, 0u) == 0) return;
#endif
    long max = sysconf(_SC_OPEN_MAX);
    if (max < 0 || max > 65536) max = 65536;
    for (int fd = 3; fd < max; ++fd) close(fd);
}

// The child's whole environment, built before forking: setenv()/putenv()
// allocate, and a forked child of a multithreaded process may only make
// async-signal-safe calls. The inherited environment, then TERM and
// COLORTERM, then `extra` ("NAME=value" sets, a bare "NAME" unsets, as
// putenv did); a later entry wins.
QList<QByteArray> childEnvironment(const QStringList& extra) {
    QList<QByteArray> env;
    auto set = [&env](const QByteArray& entry) {
        const qsizetype eq = entry.indexOf('=');
        const QByteArray name = eq < 0 ? entry : entry.left(eq);
        if (name.isEmpty()) return;
        for (qsizetype i = 0; i < env.size(); ++i) {
            if (env[i].startsWith(name) && env[i].size() > name.size() && env[i][name.size()] == '=') {
                env.removeAt(i);
                break;
            }
        }
        if (eq >= 0) env << entry;
    };
    for (char** e = environ; e && *e; ++e) env << QByteArray(*e);
    set("TERM=xterm-256color");
    set("COLORTERM=truecolor");
    for (const QString& e : extra) set(e.toLocal8Bit());
    return env;
}

QByteArray lookup(const QList<QByteArray>& env, const QByteArray& name) {
    for (const QByteArray& e : env)
        if (e.startsWith(name + '=')) return e.mid(name.size() + 1);
    return {};
}

// The program as execvp would find it on the child's PATH (execvpe searches
// the parent's). Unchanged when it has a slash or isn't found, so execvpe
// still reports the failure the usual way.
QByteArray resolveProgram(const QByteArray& program, const QList<QByteArray>& env) {
    if (program.isEmpty() || program.contains('/')) return program;
    QByteArray path = lookup(env, "PATH");
    if (path.isNull()) path = "/usr/local/bin:/usr/bin:/bin";
    for (const QByteArray& dir : path.split(':')) {
        const QByteArray candidate = (dir.isEmpty() ? QByteArray(".") : dir) + '/' + program;
        if (access(candidate.constData(), X_OK) == 0 && QFileInfo(QFile::decodeName(candidate)).isFile())
            return candidate;
    }
    return program;
}

} // namespace

bool Pty::canScopeToSelf() {
#if defined(LANDLOCK_SCOPE_ABSTRACT_UNIX_SOCKET) && defined(SYS_landlock_create_ruleset)
    return syscall(SYS_landlock_create_ruleset, nullptr, 0, LANDLOCK_CREATE_RULESET_VERSION) >= 6;
#else
    return false;
#endif
}

Pty::Pty(QObject* parent) : QObject(parent) {}

Pty::~Pty() {
    if (m_pid > 0 && !m_exited) {
        kill(m_pid, SIGHUP);
        // Reap it so it doesn't linger as a zombie for the app's lifetime. A
        // shell exits on the hangup almost at once; give it a moment, then
        // leave the wait to a thread that holds nothing but the pid, so a
        // child that ignores SIGHUP never blocks the window.
        bool reaped = waitpid(m_pid, nullptr, WNOHANG) == m_pid;
        if (!reaped && m_pidfd >= 0) {
            pollfd p{m_pidfd, POLLIN, 0};
            if (poll(&p, 1, 50) > 0) reaped = waitpid(m_pid, nullptr, WNOHANG) == m_pid;
        }
        if (!reaped) {
            const pid_t pid = m_pid;
            std::thread([pid] {
                while (waitpid(pid, nullptr, 0) < 0 && errno == EINTR) {
                }
            }).detach();
        }
    }
    // Notifiers go before the descriptors they watch.
    delete m_writeNotifier;
    delete m_notifier;
    delete m_exitNotifier;
    if (m_pidfd >= 0) close(m_pidfd);
    if (m_fd >= 0) close(m_fd);
}

bool Pty::start(const QString& program, const QStringList& args, const QString& workingDirectory,
                const QStringList& environment, int cols, int rows, int pixelWidth, int pixelHeight) {
    struct winsize ws = {};
    ws.ws_col = static_cast<unsigned short>(cols);
    ws.ws_row = static_cast<unsigned short>(rows);
    ws.ws_xpixel = static_cast<unsigned short>(pixelWidth);
    ws.ws_ypixel = static_cast<unsigned short>(pixelHeight);

    // Build argv before forking: only async-signal-safe calls are allowed in
    // the child of a multithreaded process.
    QByteArray shell = program.isEmpty() ? QByteArray(qgetenv("SHELL")) : program.toLocal8Bit();
    if (shell.isEmpty()) shell = "/bin/sh";
    QList<QByteArray> argStorage;
    argStorage << shell;
    for (const QString& a : args) argStorage << a.toLocal8Bit();
    std::vector<char*> argv;
    for (QByteArray& a : argStorage) argv.push_back(a.data());
    argv.push_back(nullptr);

    // The environment too: no setenv/putenv/getenv in the child.
    QList<QByteArray> envStorage = childEnvironment(environment);
    std::vector<char*> envp;
    for (QByteArray& e : envStorage) envp.push_back(e.data());
    envp.push_back(nullptr);
    const QByteArray home = lookup(envStorage, "HOME");
    const QByteArray exe = resolveProgram(shell, envStorage);
    const QByteArray cwd = workingDirectory.toLocal8Bit();

    pid_t pid = forkpty(&m_fd, nullptr, nullptr, &ws);
    if (pid < 0) return false;
    if (pid == 0) {
        if (!cwd.isEmpty() && chdir(cwd.constData()) != 0) {
            // Where the shell starts if even home is gone doesn't matter.
            if (!home.isEmpty()) [[maybe_unused]] const int ignored = chdir(home.constData());
        }
        // Children start with default signal handling, whatever Qt set up.
        signal(SIGPIPE, SIG_DFL);
        signal(SIGCHLD, SIG_DFL);
        closeInheritedFds();
        if (m_scoped) scopeToSelf();
        execvpe(exe.constData(), argv.data(), envp.data());
        _exit(127);
    }
    m_pid = pid;
    // Other panes' children must not inherit this master: it would keep the
    // pty open after this pane closes and let them read and type into it.
    fcntl(m_fd, F_SETFD, fcntl(m_fd, F_GETFD) | FD_CLOEXEC);
    fcntl(m_fd, F_SETFL, fcntl(m_fd, F_GETFL) | O_NONBLOCK);
    m_notifier = new QSocketNotifier(m_fd, QSocketNotifier::Read, this);
    connect(m_notifier, &QSocketNotifier::activated, this, &Pty::onReadable);

    // Exit is detected from the process, not from end-of-file on the pty: a
    // background job the shell left behind can hold the pty open long after
    // the shell itself has exited. A pidfd becomes readable when it exits.
    m_pidfd = int(syscall(SYS_pidfd_open, m_pid, 0));
    if (m_pidfd >= 0) {
        m_exitNotifier = new QSocketNotifier(m_pidfd, QSocketNotifier::Read, this);
        connect(m_exitNotifier, &QSocketNotifier::activated, this, &Pty::onExited);
    }
    return true;
}

void Pty::onReadable() {
    // Drain up to 1 MiB per wakeup so a flood of output can't starve input
    // and painting; the notifier fires again for whatever is left.
    QByteArray chunk;
    char buf[65536];
    while (chunk.size() < (1 << 20)) {
        ssize_t n = ::read(m_fd, buf, sizeof buf);
        if (n > 0) { chunk.append(buf, n); continue; }
        if (n < 0 && (errno == EAGAIN || errno == EINTR)) break;
        // EOF or EIO: every process closed its side.
        m_notifier->setEnabled(false);
        if (!chunk.isEmpty()) emit output(chunk);
        if (m_pidfd < 0) onExited();  // no pidfd: EOF is the only signal
        return;
    }
    if (!chunk.isEmpty()) emit output(chunk);
}

void Pty::onExited() {
    if (m_exited) return;
    int status = 0;
    if (waitpid(m_pid, &status, WNOHANG) <= 0 && m_pidfd >= 0) return;
    m_exited = true;
    if (m_exitNotifier) m_exitNotifier->setEnabled(false);
    // Whatever the shell printed last is still in the pty; show it.
    if (m_notifier && m_notifier->isEnabled()) onReadable();
    if (m_notifier) m_notifier->setEnabled(false);
    if (m_writeNotifier) m_writeNotifier->setEnabled(false);
    m_outbox.clear();
    m_outboxOffset = 0;
    emit finished(WIFEXITED(status) ? WEXITSTATUS(status) : -1);
}

void Pty::write(const QByteArray& data) { write(data.constData(), size_t(data.size())); }

void Pty::write(const char* data, size_t len) {
    if (m_fd < 0 || len == 0) return;
    // Behind queued bytes: append, so the order holds.
    if (pendingWrite() == 0) {
        while (len > 0) {
            const ssize_t n = ::write(m_fd, data, len);
            if (n > 0) { data += n; len -= size_t(n); continue; }
            if (n < 0 && errno == EINTR) continue;
            if (n < 0 && errno == EAGAIN) break;
            return;  // EIO and the like: the child is gone
        }
        if (len == 0) return;
    }
    if (pendingWrite() + qsizetype(len) > kMaxPendingWrite) {
        qWarning("pty: %zu bytes dropped, %lld already waiting for the child", len,
                 static_cast<long long>(pendingWrite()));
        return;
    }
    m_outbox.append(data, qsizetype(len));
    if (!m_writeNotifier) {
        m_writeNotifier = new QSocketNotifier(m_fd, QSocketNotifier::Write, this);
        connect(m_writeNotifier, &QSocketNotifier::activated, this, &Pty::onWritable);
    }
    m_writeNotifier->setEnabled(true);
}

void Pty::onWritable() { flushOutbox(); }

void Pty::flushOutbox() {
    while (m_fd >= 0 && pendingWrite() > 0) {
        const ssize_t n = ::write(m_fd, m_outbox.constData() + m_outboxOffset, size_t(pendingWrite()));
        if (n > 0) { m_outboxOffset += n; continue; }
        if (n < 0 && errno == EINTR) continue;
        if (n < 0 && errno == EAGAIN) {
            // Compact now and then, so a long paste doesn't hold every byte.
            if (m_outboxOffset > (1 << 20)) {
                m_outbox.remove(0, m_outboxOffset);
                m_outboxOffset = 0;
            }
            return;
        }
        break;  // the child is gone: drop the rest
    }
    m_outbox.clear();
    m_outboxOffset = 0;
    if (m_writeNotifier) m_writeNotifier->setEnabled(false);
}

void Pty::resize(int cols, int rows, int pixelWidth, int pixelHeight) {
    if (m_fd < 0) return;
    struct winsize ws = {};
    ws.ws_col = static_cast<unsigned short>(cols);
    ws.ws_row = static_cast<unsigned short>(rows);
    ws.ws_xpixel = static_cast<unsigned short>(pixelWidth);
    ws.ws_ypixel = static_cast<unsigned short>(pixelHeight);
    ioctl(m_fd, TIOCSWINSZ, &ws);
}

QString Pty::foregroundWorkingDirectory() const {
    if (m_fd < 0) return {};
    const pid_t pgid = tcgetpgrp(m_fd);
    const pid_t target = pgid > 0 ? pgid : m_pid;
    return QFileInfo(QStringLiteral("/proc/%1/cwd").arg(target)).symLinkTarget();
}

QString Pty::foregroundProcessName() const {
    if (m_fd < 0) return {};
    const pid_t pgid = tcgetpgrp(m_fd);
    QFile comm(QStringLiteral("/proc/%1/comm").arg(pgid > 0 ? pgid : m_pid));
    if (!comm.open(QIODevice::ReadOnly)) return {};
    return QString::fromUtf8(comm.readAll()).trimmed();
}
