# Shared compile-time build id for cortland, cortlandd, and tests so all
# binaries built from the same source tree advertise the identical build id
# in cortlandd protocol v2 HelloAck. Overridable at runtime via
# CORTLAND_DAEMON_BUILD_ID for tests.
CORTLAND_ROOT = $$PWD
isEmpty(CORTLAND_BUILD_ID_OVERRIDE) {
    CORTLAND_BUILD_ID_OVERRIDE = $$(CORTLAND_BUILD_ID)
}
!isEmpty(CORTLAND_BUILD_ID_OVERRIDE) {
    CORTLAND_BUILD_ID_VAL = $$CORTLAND_BUILD_ID_OVERRIDE
} else {
    CORTLAND_GIT_DESC = $$system(git -C "$$CORTLAND_ROOT" describe --always --dirty --abbrev=12 2>/dev/null)
    CORTLAND_SRC_HASH = $$system(cat "$$CORTLAND_ROOT/src/daemonprotocol.h" "$$CORTLAND_ROOT/src/panelaunch.cpp" "$$CORTLAND_ROOT/tools/daemon/daemonserver.h" "$$CORTLAND_ROOT/tools/daemon/daemonserver.cpp" "$$CORTLAND_ROOT/tools/daemon/daemoncontrol.cpp" "$$CORTLAND_ROOT/tools/daemon/daemontasks.cpp" "$$CORTLAND_ROOT/tools/daemon/headlessvt.cpp" "$$CORTLAND_ROOT/tools/daemon/main.cpp" "$$CORTLAND_ROOT/src/ptyprocess.cpp" 2>/dev/null | sha256sum | cut -c1-12)
    isEmpty(CORTLAND_SRC_HASH): CORTLAND_SRC_HASH = dev
    !isEmpty(CORTLAND_GIT_DESC) {
        CORTLAND_BUILD_ID_VAL = 0.1.0-$$CORTLAND_GIT_DESC-$$CORTLAND_SRC_HASH
    } else {
        CORTLAND_BUILD_ID_VAL = 0.1.0-$$CORTLAND_SRC_HASH
    }
}
# The id goes into a generated header, not a -D define: make tracks the header
# (rewritten only when the id changes), so an incremental build recompiles
# what uses it. A define alone left old objects, and the old id, in place.
CORTLAND_BUILD_ID_H = $$OUT_PWD/cortland_build_id.h
CORTLAND_BUILD_ID_LINE = "$${LITERAL_HASH}define CORTLAND_BUILD_ID \"$$CORTLAND_BUILD_ID_VAL\""
CORTLAND_BUILD_ID_OLD = $$cat($$CORTLAND_BUILD_ID_H, lines)
!equals(CORTLAND_BUILD_ID_OLD, $$CORTLAND_BUILD_ID_LINE) {
    write_file($$CORTLAND_BUILD_ID_H, CORTLAND_BUILD_ID_LINE)|error("cannot write $$CORTLAND_BUILD_ID_H")
}
INCLUDEPATH += $$OUT_PWD
