# Tests for cortland-api (tools/api).
QT = core network testlib
CONFIG += c++20 testcase console
QMAKE_CXXFLAGS += -Wno-missing-field-initializers
CONFIG -= app_bundle
TARGET = api_tests
TEMPLATE = app

INCLUDEPATH += ../tools/api ../src

HEADERS += \
    ../src/allowedhosts.h \
    bwraptest.h \
    ../tools/api/http.h \
    ../tools/api/checks.h \
    ../tools/api/apiserver.h \
    ../src/config.h \
    ../src/pathutil.h \
    ../src/sandbox.h \
    ../src/sandboxsessions.h ../src/codexsandbox.h ../src/agysandbox.h ../src/groksandbox.h ../src/privatefiles.h

SOURCES += \
    ../src/allowedhosts.cpp \
    api_tests.cpp \
    ../tools/api/http.cpp \
    ../tools/api/checks.cpp \
    ../tools/api/apiserver.cpp \
    ../src/config.cpp \
    ../src/sandbox.cpp \
    ../src/sandboxsessions.cpp ../src/codexsandbox.cpp ../src/agysandbox.cpp ../src/groksandbox.cpp ../src/privatefiles.cpp
