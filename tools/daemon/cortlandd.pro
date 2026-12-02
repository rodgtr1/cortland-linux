QT = core
CONFIG += c++20 console release force_debug_info
!include(../../cortland_build_id.pri): error("cortland_build_id.pri is missing")
CONFIG -= app_bundle
TARGET = cortlandd
TEMPLATE = app
DESTDIR = $$OUT_PWD/..
OBJECTS_DIR = obj
MOC_DIR = moc
INCLUDEPATH += ../../src ..
LIBS += -lutil

HEADERS += \
    ../../src/streamscanner.h \
    daemonserver.h \
    ../../src/agentmail.h \
    ../../src/agentstate.h \
    ../../src/approvals.h \
    ../../src/config.h \
    ../../src/daemonprotocol.h \
    ../../src/ipcserver.h \
    ../../src/panenames.h \
    ../../src/pathutil.h \
    ../../src/ptybackend.h \
    ../../src/ptyprocess.h \
    ../../src/sandbox.h \
    ../../src/textdiff.h \
    ../telemetrycore.h

SOURCES += \
    ../../src/streamscanner.cpp \
    main.cpp \
    daemonserver.cpp \
    daemoncontrol.cpp \
    ../../src/agentmail.cpp \
    ../../src/agentstate.cpp \
    ../../src/approvals.cpp \
    ../../src/config.cpp \
    ../../src/ipcserver.cpp \
    ../../src/panenames.cpp \
    ../../src/ptyprocess.cpp \
    ../../src/sandbox.cpp \
    ../../src/textdiff.cpp \
    ../telemetrycore.cpp
