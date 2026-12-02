# Shared compile-time build id for cortland, cortlandd, and tests so all
# binaries built from the same source tree advertise the identical build id
# in cortlandd protocol v2 HelloAck. Overridable at runtime via
# CORTLAND_DAEMON_BUILD_ID for tests.
CORTLAND_ROOT = $$PWD
CORTLAND_GIT_DESC = $$system(git -C "$$CORTLAND_ROOT" describe --always --dirty --abbrev=12 2>/dev/null)
CORTLAND_SRC_HASH = $$system(cat "$$CORTLAND_ROOT/src/daemonprotocol.h" "$$CORTLAND_ROOT/tools/daemon/daemonserver.h" "$$CORTLAND_ROOT/tools/daemon/daemonserver.cpp" "$$CORTLAND_ROOT/tools/daemon/main.cpp" "$$CORTLAND_ROOT/src/ptyprocess.cpp" 2>/dev/null | sha256sum | cut -c1-12)
isEmpty(CORTLAND_SRC_HASH): CORTLAND_SRC_HASH = dev
!isEmpty(CORTLAND_GIT_DESC) {
    CORTLAND_BUILD_ID_VAL = 0.1.0-$$CORTLAND_GIT_DESC-$$CORTLAND_SRC_HASH
} else {
    CORTLAND_BUILD_ID_VAL = 0.1.0-$$CORTLAND_SRC_HASH
}
DEFINES += CORTLAND_BUILD_ID=\\\"$$CORTLAND_BUILD_ID_VAL\\\"
