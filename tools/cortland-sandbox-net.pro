# No Qt: it runs in every sandbox that has a list of allowed hosts.
CONFIG += c++20 console release force_debug_info
CONFIG -= qt app_bundle
TARGET = cortland-sandbox-net
TEMPLATE = app
DESTDIR = $$OUT_PWD
OBJECTS_DIR = obj/sandboxnet
HEADERS += relay.h ../src/sandboxnet.h
SOURCES += cortland-sandbox-net.cpp
