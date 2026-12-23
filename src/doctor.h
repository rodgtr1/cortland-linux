#pragma once

#include <QList>
#include <QString>

// `cortland doctor`: a read-only health report, safe to paste into a bug
// report. It runs before any window exists (main.cpp dispatches it ahead of
// QGuiApplication), so it works with no display and no running Cortland.
//
// What it never does: open a window or tab, start cortlandd, run an agent
// CLI, write settings or files, refresh hooks, touch the network or the
// clipboard. Every probe is local and bounded by a timeout.
//
// What it prints is an allowlist: each check has a fixed id and label, a
// status, and a detail and remedy built only from fixed sentences plus
// values that pass safeToken() (versions, build ids, known names). Raw
// errors, paths, user names, environment values, logs and pane text never
// reach the report.
namespace doctor {

// The app's version, shared with main.cpp's QCoreApplication version.
inline constexpr const char* kAppVersion = "1.1.0";

enum class Status {
    Ok,           // works
    Warn,         // works, but something needs attention (has a remedy)
    Fail,         // broken: Cortland won't work properly until fixed
    Unavailable,  // not there right now, and that's expected (no daemon yet)
    Unknown,      // can't be observed from here (the renderer before a window)
    Optional,     // an optional piece that isn't installed
};

struct Check {
    QString id;       // stable, e.g. "daemon.running"
    QString label;    // short, e.g. "cortlandd"
    Status status = Status::Unknown;
    QString detail;   // allowlisted text only
    QString remedy;   // empty unless there is something to do
};

struct Options {
    // Defaults are the real ones; tests point them at scratch locations.
    QString home;                // QDir::homePath() when empty
    QString controlSocket;       // as the window would resolve it when empty
    QString daemonSocket;        // as the window would resolve it when empty
    QString appDirectory;        // QCoreApplication::applicationDirPath() when empty
    int probeTimeoutMs = 1500;   // per local probe (git --version, sockets)
};

QList<Check> run(const Options& options = {});
// The report as plain text, one line per check, remedies indented below.
QString format(const QList<Check>& checks);
// 0 when nothing failed (warnings, unavailable, unknown and optional are
// fine), 1 when any check failed.
int exitCode(const QList<Check>& checks);
QString statusName(Status status);

// `value` when it is a short, plain token (letters, digits, . _ + -, at most
// 64 characters, starting with a letter or digit); `fallback` otherwise.
QString safeToken(const QString& value, const QString& fallback = QStringLiteral("unrecognized"));

// A build id for the report: a safeToken() that starts with a version, as every
// id from bin/build-id does. A key or a name is a plain token too, and the id
// can come from the environment or another process.
QString safeBuildId(const QString& value);

// How this copy was installed: "appimage", "package" (in /usr/bin) or "build"
// (a build directory or a copy made by hand).
QString installKind(bool portable, const QString& appDirectory);

// The whole command: runs, prints to stdout, returns the exit code. Needs a
// QCoreApplication (no display).
int runCommand();

} // namespace doctor
