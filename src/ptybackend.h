#pragma once

#include <QByteArray>
#include <QObject>
#include <QString>
#include <QStringList>
#include <sys/types.h>

// Abstract interface for a terminal pane's PTY process, implemented by both
// in-process Pty (src/ptyprocess.h) and cortlandd-backed DaemonPty
// (src/daemonpty.h). Keeps TerminalView decoupled from whether the PTY master
// fd lives in this process or in cortlandd.
class PtyBackend : public QObject {
    Q_OBJECT
public:
    explicit PtyBackend(QObject* parent = nullptr) : QObject(parent) {}
    ~PtyBackend() override = default;

    virtual bool start(const QString& program, const QStringList& args, const QString& workingDirectory,
                       const QStringList& environment, int cols, int rows, int pixelWidth, int pixelHeight) = 0;
    virtual void write(const QByteArray& data) = 0;
    virtual void write(const char* data, size_t len) = 0;
    virtual void resize(int cols, int rows, int pixelWidth, int pixelHeight) = 0;
    virtual pid_t pid() const = 0;
    virtual void setScopedToSelf(bool on) = 0;
    virtual bool scopedToSelf() const = 0;
    virtual QString foregroundWorkingDirectory() const = 0;
    virtual QString foregroundProcessName() const = 0;
    virtual pid_t foregroundPgrp() const = 0;

    // Stable daemon session id when backed by cortlandd; empty for in-process Pty.
    virtual QString sessionId() const { return {}; }
    virtual bool isDaemonBacked() const { return false; }

    // True while replaying buffered output on attach/reattach (between Attach
    // and ReplayDone, bounded by a safety timeout). Terminal-generated replies
    // to replayed queries must not be written back to the PTY while true.
    virtual bool isReplaying() const { return false; }

    // Explicitly terminates the underlying session (called when a pane or tab
    // is closed by the user, or on quit when keep_running_on_quit is false).
    // Destroying a DaemonPty without calling closeSession() only detaches.
    virtual void closeSession() {}

signals:
    void output(const QByteArray& data);
    void finished(int exitCode);
};

namespace ptyutil {

// Reads the controlling terminal's foreground process group (tpgid) from
// /proc/<pid>/stat without needing the PTY master fd. Returns -1 on failure.
pid_t foregroundPgrpForPid(pid_t pid);

// Foreground working directory and process name via /proc for a process group
// (falling back to `pid` when `pgid <= 0`).
QString workingDirectoryForPgrp(pid_t pgid, pid_t fallbackPid);
QString processNameForPgrp(pid_t pgid, pid_t fallbackPid);

// True for cortlandd's sandbox parent (Pty::setSandboxParent), the process
// that runs a sandboxed pane's bwrap, from its command line.
bool isSandboxParent(pid_t pid);

// Walks past bwrap wrappers and the sandbox parent (up to 5 levels) to find
// the shell/root process inside a sandboxed pane, or returns `rootPid`
// directly for unsandboxed panes. Returns 0 if the process is gone or bwrap has not yet spawned its child.
pid_t shellPidForRoot(pid_t rootPid);

// True when `pid` is an interactive/bare shell process (known shell comm and
// not invoked with -c/-lc/--command).
bool isBareShellProcess(pid_t pid);

// True when any descendant of `shellPid` is stopped (a job suspended with ^Z).
// A job sent to the background with `&` keeps running and doesn't count.
bool hasStoppedJob(pid_t shellPid);

// The script the group's leader runs when that's an interpreter (node, bun,
// deno, python): "codex" for "node /usr/bin/codex", whose process name says
// only "node". Empty otherwise.
QString scriptNameForPgrp(pid_t pgid);

// True when the session rooted at `rootPid` is busy: either it was launched as
// a command pane (`isCommandPane`), or something other than its bare shell is
// in the foreground (including inside bwrap), or the root/shell process is not
// a bare interactive shell, or the shell holds a stopped job. Pass `fgPgrp <= 0` to read tpgid from /proc.
bool isProcessBusy(pid_t rootPid, pid_t fgPgrp = -1, bool isCommandPane = false);

} // namespace ptyutil
