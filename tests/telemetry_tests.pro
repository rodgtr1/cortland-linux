# Tests for the telemetry core shared by cortland-telemetry and the app. It
# needs only QtCore, so it builds without the app's GUI dependencies.
QT = core testlib
CONFIG += c++20 testcase console
# Tests build structs from just the fields a case is about.
QMAKE_CXXFLAGS += -Wno-missing-field-initializers
CONFIG -= app_bundle
TARGET = telemetry_tests
TEMPLATE = app

INCLUDEPATH += ../tools
HEADERS += ../tools/telemetrycore.h ../tools/grokturn.h
SOURCES += telemetry_tests.cpp ../tools/telemetrycore.cpp ../tools/grokturn.cpp
