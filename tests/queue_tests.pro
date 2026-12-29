# Tests for the queue's pure core (docs/queue.md): item and stack files, ids,
# the state machine and its rules. Needs only QtCore.
QT = core testlib
CONFIG += c++20 testcase console
QMAKE_CXXFLAGS += -Wno-missing-field-initializers
CONFIG -= app_bundle
TARGET = queue_tests
TEMPLATE = app

INCLUDEPATH += ../src
HEADERS += nestedfixstack.h followupfixture.h ../src/queue.h ../src/queuetimeline.h ../src/queueaudit.h ../src/queuenext.h ../src/queueoverview.h ../src/queueoverlap.h ../src/queuefollowup.h ../src/queuecandidate.h ../src/queuererun.h ../src/queueexplain.h ../src/queueverification.h ../src/taskboard.h ../src/agentactivity.h
SOURCES += queue_tests.cpp ../src/queue.cpp ../src/queuetimeline.cpp ../src/queueaudit.cpp ../src/queuenext.cpp ../src/queueoverview.cpp ../src/queueoverlap.cpp ../src/queuefollowup.cpp ../src/queuecandidate.cpp ../src/queuererun.cpp ../src/queueexplain.cpp ../src/queueverification.cpp ../src/taskboard.cpp ../src/agentactivity.cpp ../src/proof.cpp ../src/proofask.cpp

# RapidCheck, for the property_ tests (bin/fetch-rapidcheck).
QMAKE_CXXFLAGS += -isystem $$PWD/../third_party/rapidcheck/include
LIBS += $$PWD/../third_party/rapidcheck/librapidcheck.a
