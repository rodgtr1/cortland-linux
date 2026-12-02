QT = core testlib
CONFIG += c++20 testcase console
include(../cortland_build_id.pri)
TARGET = daemon_tests
TEMPLATE = app

INCLUDEPATH += ../src ../tools ../tools/daemon
LIBS += -lutil

HEADERS += \
    ../src/streamscanner.h \
    ../src/agentmail.h \
    ../src/agentstate.h \
    ../src/approvals.h \
    ../src/config.h \
    ../src/daemoncontrolclient.h \
    ../src/daemonprotocol.h \
    ../src/daemonpty.h \
    ../src/ipcserver.h \
    ../src/panelayout.h \
    ../src/panenames.h \
    ../src/pathutil.h \
    ../src/ptybackend.h \
    ../src/ptyprocess.h \
    ../src/sandbox.h \
    ../src/sessionstore.h \
    ../src/singleinstance.h \
    ../src/textdiff.h \
    ../tools/telemetrycore.h \
    ../tools/daemon/daemonserver.h

SOURCES += \
    ../src/streamscanner.cpp \
    daemon_tests.cpp \
    ../src/agentmail.cpp \
    ../src/agentstate.cpp \
    ../src/approvals.cpp \
    ../src/config.cpp \
    ../src/daemoncontrolclient.cpp \
    ../src/daemonpty.cpp \
    ../src/ipcserver.cpp \
    ../src/panelayout.cpp \
    ../src/panenames.cpp \
    ../src/ptyprocess.cpp \
    ../src/sandbox.cpp \
    ../src/sessionstore.cpp \
    ../src/singleinstance.cpp \
    ../src/textdiff.cpp \
    ../tools/telemetrycore.cpp \
    ../tools/daemon/daemonserver.cpp \
    ../tools/daemon/daemoncontrol.cpp
