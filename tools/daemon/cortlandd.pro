QT = core concurrent
CONFIG += c++20 console release force_debug_info
!include(../../cortland_build_id.pri): error("cortland_build_id.pri is missing")
CONFIG -= app_bundle
TARGET = cortlandd
TEMPLATE = app
DESTDIR = $$OUT_PWD/..
OBJECTS_DIR = obj
MOC_DIR = moc
GHOSTTY = $$PWD/../../third_party/ghostty-vt
INCLUDEPATH += ../../src .. $$GHOSTTY/include
LIBS += $$GHOSTTY/lib/libghostty-vt.a -lutil

HEADERS += \
    ../../src/streamscanner.h \
    daemonbridge.h \
    daemonserver.h \
    headlessvt.h \
    ../../src/remotemux.h \
    ../../src/agentmail.h \
    ../../src/agentstate.h \
    ../../src/approvals.h \
    ../../src/config.h \
    ../../src/daemonprotocol.h \
    ../../src/droppaths.h \
    ../../src/ipcserver.h \
    ../../src/panelaunch.h \
    ../../src/panenames.h \
    ../../src/pathutil.h \
    ../../src/ptybackend.h \
    ../../src/ptyprocess.h \
    ../../src/sandbox.h \
    ../../src/shellintegration.h \
    ../../src/taskboard.h \
    ../../src/textdiff.h \
    ../../src/worktrees.h \
    ../telemetrycore.h

SOURCES += \
    ../../src/streamscanner.cpp \
    main.cpp \
    daemonbridge.cpp \
    daemonserver.cpp \
    daemoncontrol.cpp \
    daemontasks.cpp \
    headlessvt.cpp \
    ../../src/agentmail.cpp \
    ../../src/agentstate.cpp \
    ../../src/approvals.cpp \
    ../../src/config.cpp \
    ../../src/droppaths.cpp \
    ../../src/glibccompat.cpp \
    ../../src/ipcserver.cpp \
    ../../src/panelaunch.cpp \
    ../../src/panenames.cpp \
    ../../src/ptyprocess.cpp \
    ../../src/sandbox.cpp \
    ../../src/shellintegration.cpp \
    ../../src/taskboard.cpp \
    ../../src/textdiff.cpp \
    ../../src/worktrees.cpp \
    ../telemetrycore.cpp
