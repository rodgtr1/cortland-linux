#pragma once

#include <QString>

namespace cortlandd {

// True when `binaryPath` resolves inside `$HOME/.local/share/cortland/remote/`.
bool isManagedRemoteBinary(const QString& binaryPath);

// Runs the stdio multiplexer (`cortlandd --bridge`) bridging stdin/stdout to
// local AF_UNIX connections against `socketPath` (auto-starting `cortlandd`
// if it is not yet listening). Never listens on TCP or accepts client paths.
int runBridge(const QString& socketPath, const QString& controlSocketPath, const QString& configPath,
              bool customSocket, bool noLingerCheck, bool remoteManaged = false);

// Queries `socketPath` for active (non-exited) session count and prints it to
// stdout (prints 0 if no daemon is listening). Returns 0 on success.
int runSessionCount(const QString& socketPath);

// Connects to `socketPath`, sends KillAll, and signals the listening daemon
// (via SO_PEERCRED pid, same uid only) with SIGTERM, waiting for clean exit.
int runStopDaemon(const QString& socketPath);

// Starts this cortlandd binary detached with `--takeover` against `socketPath`
// and waits until `cortlandd::buildId()` answers on `socketPath` (up to 5 s).
int runTakeoverDetached(const QString& socketPath, const QString& controlSocketPath, const QString& configPath,
                        bool customSocket, bool remoteManaged = false);

}  // namespace cortlandd
