#pragma once

#include <QString>

// The build id, from cortland_build_id.pri. It changes with every commit, so
// only buildid.cpp includes the generated header: anything else that did would
// recompile after each commit, and ccache couldn't reuse it.
namespace cortlandd {

// The id compiled in; empty if the build had none.
QString compiledBuildId();

// The id cortland and cortlandd compare: CORTLAND_DAEMON_BUILD_ID if it's set (for
// tests), else the one compiled in.
QString buildId();

}  // namespace cortlandd
