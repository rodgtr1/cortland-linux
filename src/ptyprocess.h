#pragma once

#include "ptybackend.h"

class QSocketNotifier;

// A child process on a pseudo-terminal. Reads arrive as `output` signals on
// the main thread. Writes go to the master fd; whatever it can't take at once
// (a big paste into a busy program) is queued and drained when the fd is
// writable again, so the GUI thread never waits on the child.
class Pty : public PtyBackend {
    Q_OBJECT
public:
    explicit Pty(QObject* parent = nullptr);
    ~Pty() override;

    // Starts `program` with `args` (the user's shell when program is empty) in
    // `workingDirectory`, adding `environment` ("NAME=value") to the inherited
    // environment.
    bool start(const QString& program, const QStringList& args, const QString& workingDirectory,
               const QStringList& environment, int cols, int rows, int pixelWidth, int pixelHeight) override;
    void write(const QByteArray& data) override;
    void write(const char* data, size_t len) override;
    // Bytes written but not yet taken by the pty.
    qsizetype pendingWrite() const { return m_outbox.size() - m_outboxOffset; }
    // Most bytes ever queued; a write past it is dropped (and warned about).
    static constexpr qsizetype kMaxPendingWrite = 64 << 20;
    void resize(int cols, int rows, int pixelWidth, int pixelHeight) override;
    // Sends SIGWINCH to the foreground process group (used on daemon reattach
    // when the window size did not change, so full-screen TUIs still redraw).
    void sendWinch();
    // Terminates the child and its process group cleanly (SIGHUP, then SIGKILL
    // if still alive after a short grace). Used when closing a daemon session.
    void terminate();
    // Whether the child has ended. terminate() reaps it itself when it goes
    // within its grace, and then no finished() follows.
    bool hasExited() const { return m_exited; }
    // Detaches ownership of the PTY master fd, pidfd, and child without sending
    // any signal. Used during live daemon upgrade handoff after fds have been
    // transferred over SCM_RIGHTS.
    void release();
    // Adopts an already-running process and its PTY master fd + pidfd received
    // during live daemon upgrade handoff. Because the process is not a direct
    // child of this daemon, exit detection uses the pidfd (poll/QSocketNotifier)
    // and the exit code is reported as -1 (waitid/waitpid only work on children).
    bool adopt(int masterFd, int pidfd, pid_t pid);
    pid_t pid() const override { return m_pid; }
    int pidfd() const { return m_pidfd; }
    // For a sandboxed pane, before start: the child is put in a Landlock
    // domain scoped to itself (kernel 6.12+, best effort), so nothing it runs
    // can connect to an abstract unix socket made outside it (X11, some
    // D-Bus setups; the network namespace is shared) or signal a process
    // outside it.
    void setScopedToSelf(bool on) override { m_scoped = on; }
    bool scopedToSelf() const override { return m_scoped; }
    // Whether this kernel can scope a process that way (Landlock ABI 6+).
    static bool canScopeToSelf();

    // The sandbox parent (cortlandd only). bwrap runs with --die-with-parent,
    // so whatever spawned it must stay alive as long as the sandbox: cortlandd
    // can't, since a live-upgrade takeover replaces it. Once `executable` is
    // set (cortlandd sets /proc/self/exe), start() runs a program named bwrap
    // as `executable --sandbox-parent <bwrap> <args>`: a small process that
    // stays bwrap's parent, outlives a takeover with the pane (it holds no
    // daemon state), and exits on the pty's hangup, when the last daemon
    // holding the master is gone, taking the sandbox with it.
    static void setSandboxParent(const QString& executable);
    static constexpr const char* kSandboxParentFlag = "--sandbox-parent";
    // The sandbox parent's whole life, for main() when argv[1] is
    // kSandboxParentFlag: `argv` is the bwrap command (argv[0] its path).
    // Exits with bwrap's exit status, or ends by bwrap's signal.
    [[noreturn]] static void runSandboxParent(char** argv);
    // Builds the full child environment from the caller's `environ` plus
    // TERM/COLORTERM and `extra` ("NAME=value" sets, bare "NAME" unsets).
    static QStringList buildEnvironment(const QStringList& extra);
    // Same, starting from an explicit `base` environment ("NAME=value" entries)
    // instead of the current process's `environ`.
    static QStringList buildEnvironment(const QStringList& base, const QStringList& extra);
    // When true, `environment` passed to start() is used as the child's
    // complete environment instead of merging onto this process's `environ`.
    void setReplaceEnvironment(bool on) { m_replaceEnv = on; }
    bool replaceEnvironment() const { return m_replaceEnv; }
    int fd() const { return m_fd; }
    // The foreground process group's working directory, from /proc; the one
    // start() was given until the child has changed into it.
    QString foregroundWorkingDirectory() const override;
    QString foregroundProcessName() const override;
    pid_t foregroundPgrp() const override;

private:
    void onReadable();
    void onExited();
    void onWritable();
    void flushOutbox();

    int m_fd = -1;
    pid_t m_pid = -1;
    QSocketNotifier* m_notifier = nullptr;
    QSocketNotifier* m_exitNotifier = nullptr;
    QSocketNotifier* m_writeNotifier = nullptr;
    QByteArray m_outbox;
    qsizetype m_outboxOffset = 0;
    int m_pidfd = -1;
    // Until the child has changed into its folder, /proc shows this process's.
    // The child marks this eventfd once it has; closed when that's seen.
    mutable int m_inFolderFd = -1;
    QString m_startFolder;
    bool m_scoped = false;
    bool m_replaceEnv = false;
    bool m_exited = false;
    bool m_adopted = false;
};
