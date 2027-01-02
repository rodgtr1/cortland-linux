# The queue panel against a fake cortlandd (tests/queue_ui_tests.cpp): the
# real QueueView.qml and QueueModel over a control socket whose replies are
# slow, lost or late. No git, no GitHub, nothing published.
QT += core gui qml quick quickcontrols2 qmltest testlib network concurrent
CONFIG += c++20 testcase
QMAKE_CXXFLAGS += -Wno-missing-field-initializers
TARGET = queue_ui_tests
TEMPLATE = app
INCLUDEPATH += ../src ../tools
HEADERS += ../src/queue.h ../src/queuetimeline.h ../src/queuenext.h ../src/queuecandidate.h ../src/queuererun.h ../src/queueexplain.h ../src/queueverification.h ../src/queuemodel.h ../src/queuepictures.h ../src/taskboard.h \
    ../src/verify.h ../src/proof.h ../src/proofask.h ../src/outputfile.h \
    ../src/proofsite.h ../src/config.h ../src/gitservice.h ../src/gitguard.h ../src/workspacebackend.h ../src/gitbranch.h ../src/gitwatch.h ../src/reviewcomments.h ../src/searchcore.h ../src/editor/editortext.h ../src/ipcserver.h \
    ../src/theme.h ../src/markdowntext.h ../src/editor/markdownreader.h \
    ../src/sandbox.h ../src/sandboxnet.h ../src/sandboxproxy.h ../src/sandboxsessions.h ../src/codexsandbox.h ../src/agysandbox.h ../src/groksandbox.h ../src/privatefiles.h ../src/allowedhosts.h ../src/droppaths.h ../tools/daemon/egressproxy.h
SOURCES += queue_ui_tests.cpp ../src/queue.cpp ../src/queuetimeline.cpp ../src/queueoverlap.cpp ../src/queuenext.cpp ../src/queuecandidate.cpp ../src/queuererun.cpp ../src/queueexplain.cpp ../src/queueverification.cpp ../src/queuemodel.cpp ../src/queuepictures.cpp \
    ../src/taskboard.cpp ../src/verify.cpp ../src/proof.cpp ../src/proofask.cpp ../src/outputfile.cpp \
    ../src/proofsite.cpp ../src/config.cpp \
    ../src/gitservice.cpp ../src/gitguard.cpp ../src/workspacebackend.cpp ../src/gitbranch.cpp ../src/gitwatch.cpp ../src/reviewcomments.cpp ../src/searchcore.cpp ../src/editor/editortext.cpp ../src/ipcserver.cpp ../src/theme.cpp ../src/markdowntext.cpp ../src/editor/markdownreader.cpp \
    ../src/sandbox.cpp ../src/sandboxproxy.cpp ../src/sandboxsessions.cpp ../src/codexsandbox.cpp ../src/agysandbox.cpp ../src/groksandbox.cpp ../src/privatefiles.cpp ../src/allowedhosts.cpp ../src/droppaths.cpp ../tools/daemon/egressproxy.cpp
RESOURCES += ../src/resources.qrc
