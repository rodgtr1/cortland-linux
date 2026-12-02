QT = core testlib
CONFIG += c++20 testcase console
include(../cortland_build_id.pri)
TARGET = daemon_tests
TEMPLATE = app

INCLUDEPATH += ../src ../tools/daemon
LIBS += -lutil

HEADERS += \
    ../src/ptybackend.h \
    ../src/ptyprocess.h \
    ../src/daemonprotocol.h \
    ../src/daemonpty.h \
    ../src/panelayout.h \
    ../src/panenames.h \
    ../src/sessionstore.h \
    ../src/sandbox.h \
    ../src/config.h \
    ../tools/daemon/daemonserver.h

SOURCES += \
    daemon_tests.cpp \
    ../src/ptyprocess.cpp \
    ../src/daemonpty.cpp \
    ../src/panelayout.cpp \
    ../src/panenames.cpp \
    ../src/sessionstore.cpp \
    ../src/sandbox.cpp \
    ../src/config.cpp \
    ../tools/daemon/daemonserver.cpp
