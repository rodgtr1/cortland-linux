#include "ptyprocess.h"

#include <QFile>
#include <QFileInfo>
#include <QSocketNotifier>
#include <cerrno>
#include <csignal>
#include <cstdlib>
#include <chrono>
#include <iterator>
#include <thread>
#include <poll.h>
#include <fcntl.h>
#include <pty.h>
#include <sys/eventfd.h>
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
QList<QByteArray> childEnvironmentFrom(const QList<QByteArray>& base, const QStringList& extra) {
    QList<QByteArray> env = base;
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
    set("TERM=xterm-256color");
    set("COLORTERM=truecolor");
    for (const QString& e : extra) set(e.toLocal8Bit());
    return env;
}

QList<QByteArray> childEnvironment(const QStringList& extra) {
    QList<QByteArray> base;
    for (char** e = environ; e && *e; ++e) base << QByteArray(*e);
    return childEnvironmentFrom(base, extra);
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

QStringList Pty::buildEnvironment(const QStringList& extra) {
    QStringList out;
    const QList<QByteArray> merged = childEnvironment(extra);
    out.reserve(merged.size());
    for (const QByteArray& e : merged) out << QString::fromLocal8Bit(e);
    return out;
}

QStringList Pty::buildEnvironment(const QStringList& base, const QStringList& extra) {
    QList<QByteArray> rawBase;
    rawBase.reserve(base.size());
    for (const QString& e : base) rawBase << e.toLocal8Bit();
    const QList<QByteArray> merged = childEnvironmentFrom(rawBase, extra);
    QStringList out;
    out.reserve(merged.size());
    for (const QByteArray& e : merged) out << QString::fromLocal8Bit(e);
    return out;
}

namespace {

QString g_sandboxParent;

// The sandbox parent's SIGHUP/SIGTERM: the pty hung up (no daemon holds the
// master any more) or the pane is closing. The sandbox's foreground got the
// hangup too; give it a second to end on its own, then SIGALRM ends this
// process and bwrap's --die-with-parent ends the whole sandbox.
volatile sig_atomic_t g_hangupArmed = 0;
void onSandboxParentHangup(int) {
    if (g_hangupArmed) return;
    g_hangupArmed = 1;
    alarm(1);
}

} // namespace

void Pty::setSandboxParent(const QString& executable) { g_sandboxParent = executable; }

void Pty::runSandboxParent(char** argv) {
    if (!argv || !argv[0]) _exit(127);
    prctl(PR_SET_NAME, "sandbox-parent", 0, 0, 0);

    // What bwrap gets is what the pane would have had without this process:
    // the mask and dispositions as they came in.
    sigset_t inherited;
    sigprocmask(SIG_SETMASK, nullptr, &inherited);
    const int quiet[] = {SIGINT, SIGQUIT, SIGTSTP, SIGTTIN, SIGTTOU, SIGPIPE};
    struct sigaction saved[std::size(quiet)];
    struct sigaction ign {};
    ign.sa_handler = SIG_IGN;
    sigemptyset(&ign.sa_mask);
    // Keys typed at the terminal and job control are for the sandbox, never
    // this process: it must not stop or die while bwrap runs.
    for (size_t i = 0; i < std::size(quiet); ++i) sigaction(quiet[i], &ign, &saved[i]);
    struct sigaction hup {};
    hup.sa_handler = onSandboxParentHangup;
    sigemptyset(&hup.sa_mask);  // no SA_RESTART: waitpid below just retries
    struct sigaction savedHup {}, savedTerm {};
    sigaction(SIGHUP, &hup, &savedHup);
    sigaction(SIGTERM, &hup, &savedTerm);
    signal(SIGALRM, SIG_DFL);
    sigset_t none;
    sigemptyset(&none);
    sigprocmask(SIG_SETMASK, &none, nullptr);

    const pid_t self = getpid();
    const pid_t child = fork();
    if (child < 0) _exit(127);
    if (child == 0) {
        for (size_t i = 0; i < std::size(quiet); ++i) sigaction(quiet[i], &saved[i], nullptr);
        sigaction(SIGHUP, &savedHup, nullptr);
        sigaction(SIGTERM, &savedTerm, nullptr);
        sigprocmask(SIG_SETMASK, &inherited, nullptr);
        // Until bwrap sets its own --die-with-parent: gone with this process
        // even in the moment before.
        prctl(PR_SET_PDEATHSIG, SIGKILL, 0, 0, 0);
        if (getppid() != self) _exit(127);
        execv(argv[0], argv);
        _exit(127);
    }
    int status = 0;
    for (;;) {
        const pid_t r = waitpid(child, &status, 0);
        if (r == child) break;
        if (r < 0 && errno != EINTR) _exit(127);
    }
    if (WIFEXITED(status)) _exit(WEXITSTATUS(status));
    // Ended by a signal: end the same way, so the daemon reports what it
    // would have for bwrap itself. No core file of this process for it.
    const int sig = WIFSIGNALED(status) ? WTERMSIG(status) : SIGKILL;
    prctl(PR_SET_DUMPABLE, 0, 0, 0, 0);
    signal(sig, SIG_DFL);
    sigprocmask(SIG_SETMASK, &none, nullptr);
    kill(self, sig);
    _exit(128 + sig);
}

Pty::Pty(QObject* parent) : PtyBackend(parent) {}

Pty::~Pty() {
    if (m_pid > 0 && !m_exited) {
        kill(m_pid, SIGHUP);
        if (!m_adopted) {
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
    }
    // Notifiers go before the descriptors they watch.
    delete m_writeNotifier;
    delete m_notifier;
    delete m_exitNotifier;
    if (m_pidfd >= 0) close(m_pidfd);
    if (m_inFolderFd >= 0) close(m_inFolderFd);
    if (m_fd >= 0) close(m_fd);
}

void Pty::release() {
    delete m_writeNotifier;
    delete m_notifier;
    delete m_exitNotifier;
    m_writeNotifier = nullptr;
    m_notifier = nullptr;
    m_exitNotifier = nullptr;
    if (m_pidfd >= 0) {
        close(m_pidfd);
        m_pidfd = -1;
    }
    if (m_inFolderFd >= 0) {
        close(m_inFolderFd);
        m_inFolderFd = -1;
    }
    if (m_fd >= 0) {
        close(m_fd);
        m_fd = -1;
    }
    m_outbox.clear();
    m_outboxOffset = 0;
    m_pid = -1;
    m_exited = true;
    m_adopted = false;
}

bool Pty::adopt(int masterFd, int pidfd, pid_t pid) {
    if (masterFd < 0 || pid <= 0) return false;
    m_fd = masterFd;
    m_pidfd = pidfd;
    m_pid = pid;
    m_adopted = true;
    m_exited = false;

    fcntl(m_fd, F_SETFD, fcntl(m_fd, F_GETFD) | FD_CLOEXEC);
    fcntl(m_fd, F_SETFL, fcntl(m_fd, F_GETFL) | O_NONBLOCK);
    m_notifier = new QSocketNotifier(m_fd, QSocketNotifier::Read, this);
    connect(m_notifier, &QSocketNotifier::activated, this, &Pty::onReadable);

    if (m_pidfd >= 0) {
        fcntl(m_pidfd, F_SETFD, fcntl(m_pidfd, F_GETFD) | FD_CLOEXEC);
        m_exitNotifier = new QSocketNotifier(m_pidfd, QSocketNotifier::Read, this);
        connect(m_exitNotifier, &QSocketNotifier::activated, this, &Pty::onExited);
    }
    return true;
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

    // The environment too: no setenv/putenv/getenv in the child.
    QList<QByteArray> envStorage;
    if (m_replaceEnv) {
        envStorage.reserve(environment.size());
        for (const QString& e : environment) {
            if (e.contains(QLatin1Char('='))) envStorage << e.toLocal8Bit();
        }
    } else {
        envStorage = childEnvironment(environment);
    }
    std::vector<char*> envp;
    for (QByteArray& e : envStorage) envp.push_back(e.data());
    envp.push_back(nullptr);
    const QByteArray home = lookup(envStorage, "HOME");
    QByteArray exe = resolveProgram(shell, envStorage);
    // bwrap under the sandbox parent (setSandboxParent), which then runs it
    // as argv[0] here would have.
    if (!g_sandboxParent.isEmpty() && QFileInfo(QFile::decodeName(shell)).fileName() == QLatin1String("bwrap")) {
        argStorage[0] = exe;
        argStorage.prepend(kSandboxParentFlag);
        argStorage.prepend("cortland-sandbox-parent");
        exe = QFile::encodeName(g_sandboxParent);
    }
    std::vector<char*> argv;
    for (QByteArray& a : argStorage) argv.push_back(a.data());
    argv.push_back(nullptr);
    const QByteArray cwd = workingDirectory.toLocal8Bit();

    // Nothing to wait for without a folder: the child stays in this one.
    const int inFolder = cwd.isEmpty() ? -1 : eventfd(0, EFD_CLOEXEC | EFD_NONBLOCK);

    pid_t pid = forkpty(&m_fd, nullptr, nullptr, &ws);
    if (pid < 0) {
        if (inFolder >= 0) close(inFolder);
        return false;
    }
    if (pid == 0) {
        if (!cwd.isEmpty() && chdir(cwd.constData()) != 0) {
            // Where the shell starts if even home is gone doesn't matter.
            if (!home.isEmpty()) [[maybe_unused]] const int ignored = chdir(home.constData());
        }
        if (inFolder >= 0) {
            const uint64_t one = 1;
            [[maybe_unused]] const ssize_t ignored = ::write(inFolder, &one, sizeof one);
        }
        // Children start with default signal handling, whatever Qt set up.
        signal(SIGPIPE, SIG_DFL);
        signal(SIGCHLD, SIG_DFL);
        // cortlandd ignores hangups, and a program would inherit that: closing
        // its pane would then leave it running with no terminal.
        signal(SIGHUP, SIG_DFL);
        closeInheritedFds();
        if (m_scoped) scopeToSelf();
        execvpe(exe.constData(), argv.data(), envp.data());
        _exit(127);
    }
    m_pid = pid;
    m_inFolderFd = inFolder;
    m_startFolder = workingDirectory;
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
    int exitCode = -1;
    if (m_adopted) {
        // Adopted processes are not direct children of this daemon (they were
        // reparented when the previous cortlandd exited), so waitpid returns
        // ECHILD and exit status is unavailable; pidfd readability confirms exit.
        if (m_pidfd >= 0) {
            pollfd p{m_pidfd, POLLIN, 0};
            if (poll(&p, 1, 0) <= 0 || !(p.revents & POLLIN)) return;
        }
    } else {
        const pid_t w = waitpid(m_pid, &status, WNOHANG);
        if (w <= 0) {
            if (w < 0 && errno == ECHILD && m_pidfd >= 0) {
                pollfd p{m_pidfd, POLLIN, 0};
                if (poll(&p, 1, 0) <= 0 || !(p.revents & POLLIN)) return;
            } else if (m_pidfd >= 0) {
                return;
            }
        } else {
            exitCode = WIFEXITED(status) ? WEXITSTATUS(status) : -1;
        }
    }
    m_exited = true;
    if (m_exitNotifier) m_exitNotifier->setEnabled(false);
    // Whatever the shell printed last is still in the pty; show it.
    if (m_notifier && m_notifier->isEnabled()) onReadable();
    if (m_notifier) m_notifier->setEnabled(false);
    if (m_writeNotifier) m_writeNotifier->setEnabled(false);
    m_outbox.clear();
    m_outboxOffset = 0;
    emit finished(exitCode);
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

void Pty::sendWinch() {
    if (m_fd < 0) return;
    const pid_t pgid = tcgetpgrp(m_fd);
    if (pgid > 0) kill(-pgid, SIGWINCH);
    else if (m_pid > 0) kill(m_pid, SIGWINCH);
}

void Pty::terminate() {
    if (m_pid <= 0 || m_exited) return;
    const pid_t pgid = m_fd >= 0 ? tcgetpgrp(m_fd) : -1;
    if (pgid > 0 && pgid != m_pid) kill(-pgid, SIGHUP);
    kill(-m_pid, SIGHUP);
    kill(m_pid, SIGHUP);
    auto checkExited = [this](int timeoutMs) -> bool {
        if (!m_adopted && waitpid(m_pid, nullptr, WNOHANG) == m_pid) return true;
        if (m_pidfd >= 0) {
            pollfd p{m_pidfd, POLLIN, 0};
            if (poll(&p, 1, timeoutMs) > 0 && (p.revents & POLLIN)) {
                if (!m_adopted) waitpid(m_pid, nullptr, WNOHANG);
                return true;
            }
        }
        return false;
    };
    bool reaped = checkExited(150);
    if (!reaped) {
        if (pgid > 0 && pgid != m_pid) kill(-pgid, SIGKILL);
        kill(-m_pid, SIGKILL);
        kill(m_pid, SIGKILL);
        reaped = checkExited(150);
    }
    if (reaped) m_exited = true;
    // The shell is gone, but what ran in front of it may have ignored the
    // hangup. Off this thread, with time to clean up first.
    if (pgid > 0 && pgid != m_pid && kill(-pgid, 0) == 0) {
        std::thread([pgid] {
            for (const int sig : {SIGTERM, SIGKILL}) {
                for (int i = 0; i < 10; ++i) {
                    std::this_thread::sleep_for(std::chrono::milliseconds(100));
                    if (kill(-pgid, 0) != 0) return;
                }
                kill(-pgid, sig);
            }
        }).detach();
    }
}

pid_t Pty::foregroundPgrp() const {
    return m_fd >= 0 ? tcgetpgrp(m_fd) : -1;
}

QString Pty::foregroundWorkingDirectory() const {
    if (m_fd < 0) return {};
    if (m_inFolderFd >= 0) {
        // Asked, not waited for: a folder on a hung mount must not hold up
        // the daemon.
        pollfd p{m_inFolderFd, POLLIN, 0};
        if (poll(&p, 1, 0) <= 0) return m_startFolder;
        close(m_inFolderFd);
        m_inFolderFd = -1;
    }
    return ptyutil::workingDirectoryForPgrp(tcgetpgrp(m_fd), m_pid);
}

QString Pty::foregroundProcessName() const {
    if (m_fd < 0) return {};
    return ptyutil::processNameForPgrp(tcgetpgrp(m_fd), m_pid);
}

namespace ptyutil {

pid_t foregroundPgrpForPid(pid_t pid) {
    if (pid <= 0) return -1;
    QFile stat(QStringLiteral("/proc/%1/stat").arg(pid));
    if (!stat.open(QIODevice::ReadOnly)) return -1;
    const QByteArray raw = stat.readAll();
    const qsizetype rparen = raw.lastIndexOf(')');
    if (rparen < 0) return -1;
    // Fields after ') ': 0=state 1=ppid 2=pgrp 3=session 4=tty_nr 5=tpgid
    const QList<QByteArray> fields = raw.mid(rparen + 2).split(' ');
    if (fields.size() <= 5) return -1;
    bool ok = false;
    const pid_t tpgid = pid_t(fields[5].toLongLong(&ok));
    return ok && tpgid > 0 ? tpgid : -1;
}

QString workingDirectoryForPgrp(pid_t pgid, pid_t fallbackPid) {
    const pid_t target = pgid > 0 ? pgid : fallbackPid;
    if (target <= 0) return {};
    return QFileInfo(QStringLiteral("/proc/%1/cwd").arg(target)).symLinkTarget();
}

QString processNameForPgrp(pid_t pgid, pid_t fallbackPid) {
    const pid_t target = pgid > 0 ? pgid : fallbackPid;
    if (target <= 0) return {};
    QFile comm(QStringLiteral("/proc/%1/comm").arg(target));
    if (!comm.open(QIODevice::ReadOnly)) return {};
    return QString::fromUtf8(comm.readAll()).trimmed();
}

QString scriptNameForPgrp(pid_t pgid) {
    if (pgid <= 0) return {};
    QFile cmdline(QStringLiteral("/proc/%1/cmdline").arg(pgid));
    if (!cmdline.open(QIODevice::ReadOnly)) return {};
    const QList<QByteArray> argv = cmdline.readAll().split('\0');
    const QByteArray program = argv.first().mid(argv.first().lastIndexOf('/') + 1);
    if (program != "node" && program != "bun" && program != "deno" && !program.startsWith("python")) return {};
    for (const QByteArray& arg : argv.mid(1))
        if (!arg.isEmpty() && !arg.startsWith('-')) return QString::fromUtf8(arg.mid(arg.lastIndexOf('/') + 1));
    return {};
}

bool isSandboxParent(pid_t pid) {
    if (pid <= 0) return false;
    QFile cmdline(QStringLiteral("/proc/%1/cmdline").arg(pid));
    if (!cmdline.open(QIODevice::ReadOnly)) return false;
    const QList<QByteArray> argv = cmdline.readAll().split('\0');
    return argv.size() > 1 && argv.at(1) == Pty::kSandboxParentFlag;
}

pid_t shellPidForRoot(pid_t rootPid) {
    if (rootPid <= 0) return 0;
    pid_t pid = rootPid;
    for (int depth = 0; pid > 0 && depth < 5; ++depth) {
        QFile comm(QStringLiteral("/proc/%1/comm").arg(pid));
        if (!comm.open(QIODevice::ReadOnly)) return 0;
        if (comm.readAll().trimmed() != "bwrap" && !isSandboxParent(pid)) return pid;
        QFile children(QStringLiteral("/proc/%1/task/%1/children").arg(pid));
        if (!children.open(QIODevice::ReadOnly)) return 0;
        pid = pid_t(QString::fromLatin1(children.readAll()).section(' ', 0, 0, QString::SectionSkipEmpty).toInt());
    }
    return 0;
}

bool isBareShellProcess(pid_t pid) {
    if (pid <= 0) return false;
    QFile commFile(QStringLiteral("/proc/%1/comm").arg(pid));
    if (!commFile.open(QIODevice::ReadOnly)) return false;
    const QByteArray comm = commFile.readAll().trimmed();
    static const QList<QByteArray> kShells = {
        "bash", "zsh", "fish", "sh", "dash", "ash", "ksh", "mksh", "tcsh", "csh", "nu", "elvish", "xonsh", "pwsh",
    };
    if (!kShells.contains(comm)) return false;

    QFile cmdlineFile(QStringLiteral("/proc/%1/cmdline").arg(pid));
    if (!cmdlineFile.open(QIODevice::ReadOnly)) return true;
    const QList<QByteArray> argv = cmdlineFile.readAll().split('\0');
    for (qsizetype i = 1; i < argv.size(); ++i) {
        const QByteArray& arg = argv[i];
        if (arg.isEmpty()) continue;
        if (arg == "--") break;
        if (arg == "-c" || arg == "-lc" || arg == "-ic" || arg == "-cl" || arg == "-ci" || arg == "-ilc" ||
            arg == "-lic" || arg == "--command") {
            return false;
        }
    }
    return true;
}

bool hasStoppedJob(pid_t shellPid) {
    if (shellPid <= 0) return false;
    // Walk the shell's descendants: a job suspended with ^Z sits in state T
    // (stopped) or t (tracing stop) while the shell is back at its prompt.
    QList<pid_t> queue{shellPid};
    for (int visited = 0; !queue.isEmpty() && visited < 256; ++visited) {
        const pid_t pid = queue.takeFirst();
        QFile children(QStringLiteral("/proc/%1/task/%1/children").arg(pid));
        if (!children.open(QIODevice::ReadOnly)) continue;
        for (const QByteArray& c : children.readAll().split(' ')) {
            bool ok = false;
            const pid_t child = pid_t(c.trimmed().toLongLong(&ok));
            if (!ok || child <= 0) continue;
            QFile stat(QStringLiteral("/proc/%1/stat").arg(child));
            if (!stat.open(QIODevice::ReadOnly)) continue;
            const QByteArray raw = stat.readAll();
            const qsizetype rparen = raw.lastIndexOf(')');
            if (rparen >= 0 && rparen + 2 < raw.size()) {
                const char state = raw.at(rparen + 2);
                if (state == 'T' || state == 't') return true;
            }
            queue << child;
        }
    }
    return false;
}

bool isProcessBusy(pid_t rootPid, pid_t fgPgrp, bool isCommandPane) {
    if (isCommandPane) return true;
    if (rootPid <= 0) return false;
    const pid_t shell = shellPidForRoot(rootPid);
    if (shell <= 0) return false;
    const pid_t pgrp = fgPgrp > 0 ? fgPgrp : foregroundPgrpForPid(rootPid);
    if (pgrp > 0 && pgrp != rootPid && pgrp != shell) return true;
    if (!isBareShellProcess(shell)) return true;
    if (hasStoppedJob(shell)) return true;
    return false;
}

} // namespace ptyutil
