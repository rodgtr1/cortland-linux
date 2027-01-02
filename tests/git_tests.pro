QT = core gui testlib concurrent network
CONFIG += c++20 testcase
# Tests build structs from just the fields a case is about.
QMAKE_CXXFLAGS += -Wno-missing-field-initializers
TARGET = git_tests
TEMPLATE = app

INCLUDEPATH += ../src ../tools
# The fake gh and its JSON answers for the pull request tests.
DEFINES += GH_FIXTURES=\\\"$$PWD/fixtures/gh\\\"
# bin/checkout-lock, which the lock wait tests run as bin/build and bin/test do.
DEFINES += CORTLAND_SOURCE_DIR=\\\"$$PWD/..\\\"

HEADERS += \
    forgedgraph.h \
    ../src/allowedhosts.h \
    ../src/sandboxnet.h \
    ../src/sandboxproxy.h \
    ../tools/daemon/egressproxy.h \
    ../src/droppaths.h \
    ../src/pathutil.h \
    bwraptest.h \
    ../src/changes.h \
    ../src/changesmodel.h \
    ../src/gitdiff.h \
    ../src/changesselection.h \
    ../src/gitpanelmodel.h \
    ../src/filetreemodel.h \
    ../src/searchcore.h \
    ../src/searchmodel.h \
    ../src/workspacebackend.h \
    ../src/editor/editortext.h \
    ../src/palette.h \
    ../src/links.h \
    ../src/sshhosts.h \
    ../src/gitbranch.h \
    ../src/imagepreview.h \
    ../src/gitservice.h ../src/gitguard.h \
    ../src/github.h \
    ../src/gitwatch.h \
    ../src/mergeconflicts.h \
    ../src/reviewcomments.h \
    ../src/riskalarm.h \
    ../src/riskcenter.h \
    ../src/riskscan.h \
    ../src/turnsnapshots.h \
    ../src/turncoordinator.h \
    ../src/config.h \
    ../src/proof.h \
    ../src/proofask.h \
    ../src/proofsite.h \
    ../src/outputfile.h \
    ../src/proofcard.h \
    ../src/verify.h \
    ../src/sandbox.h \
    ../src/sandboxsessions.h ../src/codexsandbox.h ../src/agysandbox.h ../src/groksandbox.h ../src/privatefiles.h \
    ../src/worktrees.h

SOURCES += \
    ../src/allowedhosts.cpp \
    ../src/sandboxproxy.cpp \
    ../tools/daemon/egressproxy.cpp \
    ../src/droppaths.cpp \
    git_tests.cpp \
    ../src/changes.cpp \
    ../src/changesmodel.cpp \
    ../src/gitdiff.cpp \
    ../src/changesselection.cpp \
    ../src/gitpanelmodel.cpp \
    ../src/filetreemodel.cpp \
    ../src/searchcore.cpp \
    ../src/searchmodel.cpp \
    ../src/workspacebackend.cpp \
    ../src/editor/editortext.cpp \
    ../src/palette.cpp \
    ../src/links.cpp \
    ../src/sshhosts.cpp \
    ../src/gitbranch.cpp \
    ../src/imagepreview.cpp \
    ../src/gitservice.cpp ../src/gitguard.cpp \
    ../src/github.cpp \
    ../src/gitwatch.cpp \
    ../src/mergeconflicts.cpp \
    ../src/reviewcomments.cpp \
    ../src/riskalarm.cpp \
    ../src/riskcenter.cpp \
    ../src/riskscan.cpp \
    ../src/turnsnapshots.cpp \
    ../src/turncoordinator.cpp \
    ../src/config.cpp \
    ../src/proof.cpp \
    ../src/proofask.cpp \
    ../src/proofsite.cpp \
    ../src/outputfile.cpp \
    ../src/proofcard.cpp \
    ../src/verify.cpp \
    ../src/sandbox.cpp \
    ../src/sandboxsessions.cpp ../src/codexsandbox.cpp ../src/agysandbox.cpp ../src/groksandbox.cpp ../src/privatefiles.cpp \
    ../src/worktrees.cpp
