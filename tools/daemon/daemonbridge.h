#pragma once

#include <QString>

namespace cortlandd {

// Runs the stdio multiplexer (`cortlandd --bridge`) bridging stdin/stdout to
// local AF_UNIX connections against `socketPath` (auto-starting `cortlandd`
// if it is not yet listening). Never listens on TCP or accepts client paths.
int runBridge(const QString& socketPath, const QString& controlSocketPath, const QString& configPath,
              bool customSocket, bool noLingerCheck);

}  // namespace cortlandd
