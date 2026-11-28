#pragma once

#include <QByteArray>
#include <QObject>
#include <QStringList>

class QSocketNotifier;

// A child process on a pseudo-terminal. Reads arrive as `output` signals on
// the main thread; writes go straight to the master fd.
class Pty : public QObject {
    Q_OBJECT
public:
    explicit Pty(QObject* parent = nullptr);
    ~Pty() override;

    // Starts `program` with `args` (the user's shell when program is empty) in
    // `workingDirectory`, adding `environment` ("NAME=value") to the inherited
    // environment.
    bool start(const QString& program, const QStringList& args, const QString& workingDirectory,
               const QStringList& environment, int cols, int rows, int pixelWidth, int pixelHeight);
    void write(const QByteArray& data);
    void write(const char* data, size_t len);
    void resize(int cols, int rows, int pixelWidth, int pixelHeight);
    pid_t pid() const { return m_pid; }
    // For a sandboxed pane, before start: the child is put in a Landlock
    // domain scoped to itself (kernel 6.12+, best effort), so nothing it runs
    // can connect to an abstract unix socket made outside it (X11, some
    // D-Bus setups; the network namespace is shared) or signal a process
    // outside it.
    void setScopedToSelf(bool on) { m_scoped = on; }
    bool scopedToSelf() const { return m_scoped; }
    // Whether this kernel can scope a process that way (Landlock ABI 6+).
    static bool canScopeToSelf();
    int fd() const { return m_fd; }
    // The foreground process group's working directory, from /proc.
    QString foregroundWorkingDirectory() const;
    QString foregroundProcessName() const;

signals:
    void output(const QByteArray& data);
    void finished(int exitCode);

private:
    void onReadable();
    void onExited();

    int m_fd = -1;
    pid_t m_pid = -1;
    QSocketNotifier* m_notifier = nullptr;
    QSocketNotifier* m_exitNotifier = nullptr;
    int m_pidfd = -1;
    bool m_scoped = false;
    bool m_exited = false;
};
