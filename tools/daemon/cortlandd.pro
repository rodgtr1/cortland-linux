QT = core
CONFIG += c++20 console release force_debug_info
include(../../cortland_build_id.pri)
CONFIG -= app_bundle
TARGET = cortlandd
TEMPLATE = app
DESTDIR = $$OUT_PWD/..
OBJECTS_DIR = obj
MOC_DIR = moc
INCLUDEPATH += ../../src
LIBS += -lutil

HEADERS += \
    daemonserver.h \
    ../../src/ptybackend.h \
    ../../src/ptyprocess.h \
    ../../src/daemonprotocol.h

SOURCES += \
    main.cpp \
    daemonserver.cpp \
    ../../src/ptyprocess.cpp
