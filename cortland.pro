# Cortland: a terminal built for AI agents.
QT += core gui qml quick quickcontrols2 dbus
# The test driver delivers keys through the window-system path (QPA).
QT += gui-private
CONFIG += c++20 release
TARGET = cortland
TEMPLATE = app

# libghostty-vt, fetched and built by bin/fetch-ghostty-vt, linked statically
# so the package carries no extra shared library.
GHOSTTY = $$PWD/third_party/ghostty-vt
INCLUDEPATH += $$GHOSTTY/include
LIBS += $$GHOSTTY/lib/libghostty-vt.a -lutil

HEADERS += \
    src/boxdrawing.h \
    src/config.h \
    src/panelayout.h \
    src/sessionstore.h \
    src/keymap.h \
    src/scriptrunner.h \
    src/ptyprocess.h \
    src/terminalcore.h \
    src/terminalview.h \
    src/theme.h \
    src/translator.h

SOURCES += \
    src/main.cpp \
    src/boxdrawing.cpp \
    src/config.cpp \
    src/panelayout.cpp \
    src/sessionstore.cpp \
    src/keymap.cpp \
    src/scriptrunner.cpp \
    src/ptyprocess.cpp \
    src/terminalcore.cpp \
    src/terminalview.cpp \
    src/theme.cpp \
    src/translator.cpp

RESOURCES += src/resources.qrc
