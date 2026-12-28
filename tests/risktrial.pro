# Developer tool, not built by tools.pro or installed: how often the risky
# change rules (src/riskscan.cpp) warn over the history of real repositories.
#   mkdir -p build/risktrial && cd build/risktrial && qmake6 ../../tests/risktrial.pro && make
QT = core
CONFIG += c++20 console release
CONFIG -= app_bundle
DEFINES += CORTLANDD_DAEMON
TARGET = risktrial
TEMPLATE = app
INCLUDEPATH += ../src
HEADERS += ../src/riskscan.h ../src/gitservice.h ../src/gitguard.h
SOURCES += risktrial.cpp ../src/riskscan.cpp ../src/gitservice.cpp ../src/gitguard.cpp
