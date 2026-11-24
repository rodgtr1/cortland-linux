# Phase 0 prototype: one Qt Quick window, one pane, a shell running through
# libghostty-vt. Throwaway code to prove the engine, not the app's structure.
TEMPLATE = app
TARGET = cortland-proto
QT += quick gui
CONFIG += c++20 release
DESTDIR = build
OBJECTS_DIR = build/obj
MOC_DIR = build/moc
RCC_DIR = build/rcc

GHOSTTY = $$PWD/../third_party/ghostty-vt
INCLUDEPATH += $$GHOSTTY/include
# Link the static library so the prototype runs without installing anything.
LIBS += $$GHOSTTY/lib/libghostty-vt.a -lutil

SOURCES += main.cpp ptyprocess.cpp terminalcore.cpp terminalitem.cpp
HEADERS += ptyprocess.h terminalcore.h terminalitem.h
RESOURCES += resources.qrc
