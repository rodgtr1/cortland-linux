QT = core network
CONFIG += c++20 console release force_debug_info
CONFIG -= app_bundle
TARGET = cortland-api
TEMPLATE = app
DESTDIR = $$OUT_PWD/..
OBJECTS_DIR = $$OUT_PWD/../obj/api
MOC_DIR = $$OUT_PWD/../moc/api

INCLUDEPATH += $$PWD ../../src

HEADERS += \
    http.h \
    checks.h \
    apiserver.h \
    ../../src/config.h \
    ../../src/pathutil.h

SOURCES += \
    main.cpp \
    http.cpp \
    checks.cpp \
    apiserver.cpp \
    ../../src/config.cpp
