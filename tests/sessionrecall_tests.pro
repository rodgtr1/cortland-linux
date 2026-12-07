# Tests for the Session Recall core (src/sessionrecall*). It needs no GUI,
# so it builds without the app's GUI dependencies.
QT = core concurrent testlib sql
CONFIG += c++20 testcase console
# Tests build structs from just the fields a case is about.
QMAKE_CXXFLAGS += -Wno-missing-field-initializers
CONFIG -= app_bundle
TARGET = sessionrecall_tests
TEMPLATE = app

# The golden fixtures ported from the Mac app's Tests/Fixtures/SessionRecall.
DEFINES += SESSIONRECALL_FIXTURES=\\\"$$PWD/fixtures/sessionrecall\\\"

INCLUDEPATH += ../src
HEADERS += ../src/sessionrecall.h ../src/sessionrecall_p.h ../src/sessionrecallmodel.h ../src/ollamamodels.h
SOURCES += sessionrecall_tests.cpp \
    ../src/sessionrecall.cpp \
    ../src/sessionrecallmodel.cpp \
    ../src/sessionrecall_scan.cpp \
    ../src/sessionrecall_search.cpp \
    ../src/ollamamodels.cpp
