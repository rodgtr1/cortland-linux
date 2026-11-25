QT += core gui quick quickcontrols2 testlib dbus concurrent
CONFIG += c++20 testcase
TARGET = cortland_tests
TEMPLATE = app

GHOSTTY = $$PWD/../third_party/ghostty-vt
INCLUDEPATH += ../src ../tools $$GHOSTTY/include
LIBS += $$GHOSTTY/lib/libghostty-vt.a -lutil

HEADERS += \
    ../src/agentinstaller.h \
    ../src/agentstate.h \
    ../src/approvals.h \
    ../src/textdiff.h \
    ../src/boxdrawing.h \
    ../src/streamscanner.h \
    ../src/config.h \
    ../src/handoff.h \
    ../src/panelayout.h \
    ../src/panenames.h \
    ../src/agentmail.h \
    ../src/taskboard.h \
    ../src/sessionstore.h \
    ../src/keymap.h \
    ../src/terminalcore.h \
    ../src/droppaths.h \
    ../src/theme.h \
    ../src/translator.h \
    ../src/worktrees.h

SOURCES += \
    cortland_tests.cpp \
    ../src/agentinstaller.cpp \
    ../src/agentstate.cpp \
    ../src/approvals.cpp \
    ../src/textdiff.cpp \
    ../src/boxdrawing.cpp \
    ../src/streamscanner.cpp \
    ../src/config.cpp \
    ../src/handoff.cpp \
    ../src/panelayout.cpp \
    ../src/panenames.cpp \
    ../src/agentmail.cpp \
    ../src/taskboard.cpp \
    ../src/sessionstore.cpp \
    ../src/keymap.cpp \
    ../src/terminalcore.cpp \
    ../src/droppaths.cpp \
    ../src/theme.cpp \
    ../src/translator.cpp \
    ../src/worktrees.cpp \
    ../tools/ipcclient.cpp \
    ../tools/mcpcatalog.cpp
RESOURCES += ../src/resources.qrc
