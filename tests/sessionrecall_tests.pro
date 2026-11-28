# Tests for the Session Recall core (src/sessionrecall*). It needs only QtCore,
# so it builds without the app's GUI dependencies.
QT = core testlib sql
CONFIG += c++20 testcase console
# Tests build structs from just the fields a case is about.
QMAKE_CXXFLAGS += -Wno-missing-field-initializers
CONFIG -= app_bundle
TARGET = sessionrecall_tests
TEMPLATE = app

# The golden fixtures ported from the Mac app's Tests/Fixtures/SessionRecall.
DEFINES += SESSIONRECALL_FIXTURES=\\\"$$PWD/fixtures/sessionrecall\\\"

INCLUDEPATH += ../src
HEADERS += ../src/sessionrecall.h ../src/sessionrecall_p.h ../src/ollamamodels.h
SOURCES += sessionrecall_tests.cpp \
    ../src/sessionrecall.cpp \
    ../src/sessionrecall_scan.cpp \
    ../src/sessionrecall_search.cpp \
    ../src/ollamamodels.cpp
