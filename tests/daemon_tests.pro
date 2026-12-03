QT = core concurrent testlib
CONFIG += c++20 testcase console
include(../cortland_build_id.pri)
TARGET = daemon_tests
TEMPLATE = app

GHOSTTY = $$PWD/../third_party/ghostty-vt
INCLUDEPATH += ../src ../tools ../tools/daemon $$GHOSTTY/include
LIBS += $$GHOSTTY/lib/libghostty-vt.a -lutil

HEADERS += \
    ../src/streamscanner.h \
    ../src/agentmail.h \
    ../src/agentstate.h \
    ../src/approvals.h \
    ../src/config.h \
    ../src/daemoncontrolclient.h \
    ../src/daemonprotocol.h \
    ../src/daemonpty.h \
    ../src/droppaths.h \
    ../src/ipcserver.h \
    ../src/panelaunch.h \
    ../src/panelayout.h \
    ../src/panenames.h \
    ../src/pathutil.h \
    ../src/ptybackend.h \
    ../src/ptyprocess.h \
    ../src/remotemux.h \
    ../src/remoteinstaller.h \
    ../src/remotetransport.h \
    ../src/sandbox.h \
    ../src/sessionstore.h \
    ../src/shellintegration.h \
    ../src/singleinstance.h \
    ../src/sshhosts.h \
    ../src/taskboard.h \
    ../src/textdiff.h \
    ../src/worktrees.h \
    ../tools/telemetrycore.h \
    ../tools/daemon/daemonserver.h \
    ../tools/daemon/headlessvt.h

SOURCES += \
    ../src/streamscanner.cpp \
    daemon_tests.cpp \
    ../src/agentmail.cpp \
    ../src/agentstate.cpp \
    ../src/approvals.cpp \
    ../src/config.cpp \
    ../src/daemoncontrolclient.cpp \
    ../src/daemonpty.cpp \
    ../src/droppaths.cpp \
    ../src/ipcserver.cpp \
    ../src/panelaunch.cpp \
    ../src/panelayout.cpp \
    ../src/panenames.cpp \
    ../src/ptyprocess.cpp \
    ../src/remoteinstaller.cpp \
    ../src/remotetransport.cpp \
    ../src/sandbox.cpp \
    ../src/sessionstore.cpp \
    ../src/shellintegration.cpp \
    ../src/singleinstance.cpp \
    ../src/sshhosts.cpp \
    ../src/taskboard.cpp \
    ../src/textdiff.cpp \
    ../src/worktrees.cpp \
    ../tools/telemetrycore.cpp \
    ../tools/daemon/daemonserver.cpp \
    ../tools/daemon/daemoncontrol.cpp \
    ../tools/daemon/daemontasks.cpp \
    ../tools/daemon/headlessvt.cpp
