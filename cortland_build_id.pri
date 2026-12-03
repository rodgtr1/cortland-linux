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
    # Same script bin/package-cortlandd uses, so the two never drift.
    CORTLAND_BUILD_ID_VAL = $$system(sh "$$CORTLAND_ROOT/bin/build-id")
    isEmpty(CORTLAND_BUILD_ID_VAL): CORTLAND_BUILD_ID_VAL = 0.1.0-dev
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
