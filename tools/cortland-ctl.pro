QT = core
CONFIG += c++20 console release force_debug_info
CONFIG -= app_bundle
TARGET = cortland-ctl
TEMPLATE = app
# Its build id, to tell an older running Cortland from an unknown command.
!include(../cortland_build_id.pri): error("cortland_build_id.pri is missing")
DESTDIR = $$OUT_PWD
OBJECTS_DIR = obj/ctl
MOC_DIR = moc/ctl
HEADERS += ipcclient.h barstatus.h ../src/buildid.h ../src/proof.h ../src/proofask.h ../src/queuenext.h ../src/queueexplain.h
SOURCES += cortland-ctl.cpp ipcclient.cpp barstatus.cpp ../src/buildid.cpp ../src/proof.cpp ../src/proofask.cpp ../src/queuenext.cpp ../src/queueexplain.cpp
