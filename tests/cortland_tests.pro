QT += core gui quick quickcontrols2 testlib dbus
CONFIG += c++20 testcase
TARGET = cortland_tests
TEMPLATE = app

GHOSTTY = $$PWD/../third_party/ghostty-vt
INCLUDEPATH += ../src $$GHOSTTY/include
LIBS += $$GHOSTTY/lib/libghostty-vt.a -lutil

HEADERS += \
    ../src/boxdrawing.h \
    ../src/config.h \
    ../src/panelayout.h \
    ../src/sessionstore.h \
    ../src/keymap.h \
    ../src/terminalcore.h \
    ../src/theme.h \
    ../src/translator.h

SOURCES += \
    cortland_tests.cpp \
    ../src/boxdrawing.cpp \
    ../src/config.cpp \
    ../src/panelayout.cpp \
    ../src/sessionstore.cpp \
    ../src/keymap.cpp \
    ../src/terminalcore.cpp \
    ../src/theme.cpp \
    ../src/translator.cpp
