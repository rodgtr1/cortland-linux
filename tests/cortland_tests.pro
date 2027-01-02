QT += core gui qml quick quickcontrols2 testlib qmltest dbus concurrent sql network
CONFIG += c++20 testcase
include(../cortland_build_id.pri)
# Tests build structs from just the fields a case is about.
QMAKE_CXXFLAGS += -Wno-missing-field-initializers
# Tests that check the docs against install.sh read both from the source tree.
DEFINES += CORTLAND_SOURCE_DIR=\\\"$$PWD/..\\\"
TARGET = cortland_tests
TEMPLATE = app

GHOSTTY = $$PWD/../third_party/ghostty-vt
INCLUDEPATH += ../src ../tools $$GHOSTTY/include
LIBS += $$GHOSTTY/lib/libghostty-vt.a -lutil
# The editor, for closing panes with unsaved edits.
LIBS += $$PWD/../third_party/tree-sitter-grammars/libgrammars.a -ltree-sitter

HEADERS += \
    ../src/allowedhosts.h \
    ../src/weblink.h \
    ../src/sandboxnet.h \
    ../src/sandboxproxy.h \
    ../tools/daemon/egressproxy.h ../tools/daemon/codexlogin.h ../tools/daemon/groklogin.h ../tools/daemon/loginrenewal.h \
    bwraptest.h \
    nestedfixstack.h \
    ../src/singleinstance.h \
    ../src/agenthooks.h \
    ../src/grokgate.h \
    ../src/agentinstaller.h \
    ../src/agentquestion.h \
    ../src/agentstate.h \
    ../src/approvals.h \
    ../src/automation.h \
    ../src/gitbranch.h \
    ../src/gitpanelmodel.h \
    ../src/gitwatch.h \
    ../src/searchcore.h \
    ../src/workspacebackend.h \
    ../src/links.h \
    ../src/sessionrecall.h \
    ../src/sessionrecall_p.h \
    ../src/sessionrecallmodel.h \
    ../src/terminalview.h \
    ../src/multiwindow.h \
    ../src/windowstate.h \
    ../src/sizeclaim.h \
    ../tools/telemetrycore.h \
    ../src/sandbox.h \
    ../src/sandboxsessions.h ../src/codexsandbox.h ../src/agysandbox.h ../src/groksandbox.h ../src/privatefiles.h \
    ../src/textdiff.h \
    ../src/boxdrawing.h \
    ../src/serverbanner.h \
    ../src/streamscanner.h \
    ../src/shellintegration.h \
    ../src/config.h \
    ../src/proof.h \
    ../src/proofask.h \
    ../src/proofdir.h \
    ../src/prooffiles.h \
    ../src/outputfile.h \
    ../src/keptproof.h \
    ../src/proofagain.h \
    ../src/proofsite.h \
    ../src/proofcard.h \
    ../src/verify.h \
    ../src/handoff.h \
    ../src/handoffcoordinator.h \
    ../src/panelayout.h \
    ../src/panelaunch.h \
    ../src/panenames.h \
    ../src/agentmail.h \
    ../src/agentinbox.h \
    ../src/taskboard.h \
    ../src/queue.h \
    ../src/queuetimeline.h \
    ../src/queuemodel.h \
    ../src/markdowntext.h \
    ../src/editor/markdownreader.h \
    ../src/editor/editordocument.h \
    ../src/editor/recovery.h \
    ../src/editor/formatter.h \
    ../src/editor/linegutter.h \
    ../src/editor/syntaxhighlighter.h \
    ../src/editor/treesitter.h \
    ../src/turnsnapshots.h \
    ../src/sessionstore.h \
    ../src/keymap.h \
    ../src/terminalcore.h \
    ../src/droppaths.h \
    ../src/ipcserver.h \
    ../src/ptybackend.h \
    ../src/ptyprocess.h \
    ../src/buildid.h \
    ../src/daemonprotocol.h \
    ../src/daemonpty.h \
    ../src/portableruntime.h \
    ../src/remotemux.h \
    ../src/remoteinstaller.h \
    ../src/remotetransport.h \
    ../src/sshhosts.h \
    ../src/theme.h \
    ../src/translator.h \
    ../src/worktrees.h \
    ../src/integrations.h \
    ../src/doctor.h \
    ../src/diagnostics.h \
    ../src/sessioncosts.h \
    ../src/editor/editortext.h \
    ../src/reviewcomments.h \
    ../src/gitdiff.h \
    ../src/changes.h \
    ../src/changesmodel.h \
    ../src/mergeconflicts.h \
    ../src/imagepreview.h \
    ../src/turncoordinator.h \
    ../src/riskalarm.h \
    ../src/riskcenter.h \
    ../src/riskscan.h \
    ../tools/barstatus.h

SOURCES += \
    ../src/buildid.cpp \
    ../src/allowedhosts.cpp \
    ../src/weblink.cpp \
    ../src/sandboxproxy.cpp \
    ../tools/daemon/egressproxy.cpp ../tools/daemon/codexlogin.cpp ../tools/daemon/groklogin.cpp ../tools/daemon/loginrenewal.cpp \
    ../src/singleinstance.cpp \
    cortland_tests.cpp \
    ../src/agenthooks.cpp \
    ../src/agentinstaller.cpp \
    ../src/agentquestion.cpp \
    ../src/agentstate.cpp \
    ../src/approvals.cpp \
    ../src/automation.cpp \
    ../src/gitbranch.cpp \
    ../src/gitpanelmodel.cpp \
    ../src/gitwatch.cpp \
    ../src/searchcore.cpp \
    ../src/workspacebackend.cpp \
    ../src/links.cpp \
    ../src/sessionrecall.cpp \
    ../src/sessionrecall_scan.cpp \
    ../src/sessionrecall_search.cpp \
    ../src/sessionrecallmodel.cpp \
    ../src/terminalview.cpp \
    ../src/multiwindow.cpp \
    ../src/windowstate.cpp \
    ../tools/telemetrycore.cpp \
    ../src/sandbox.cpp \
    ../src/sandboxsessions.cpp ../src/codexsandbox.cpp ../src/agysandbox.cpp ../src/groksandbox.cpp ../src/privatefiles.cpp \
    ../src/textdiff.cpp \
    ../src/boxdrawing.cpp \
    ../src/serverbanner.cpp \
    ../src/streamscanner.cpp \
    ../src/shellintegration.cpp \
    ../src/config.cpp \
    ../src/proof.cpp \
    ../src/proofask.cpp \
    ../src/proofdir.cpp \
    ../src/prooffiles.cpp \
    ../src/outputfile.cpp \
    ../src/keptproof.cpp \
    ../src/proofagain.cpp \
    ../src/proofsite.cpp \
    ../src/proofcard.cpp \
    ../src/verify.cpp \
    ../src/handoff.cpp \
    ../src/handoffcoordinator.cpp \
    ../src/panelayout.cpp \
    ../src/panelaunch.cpp \
    ../src/panenames.cpp \
    ../src/agentmail.cpp \
    ../src/agentinbox.cpp \
    ../src/taskboard.cpp \
    ../src/queue.cpp \
    ../src/queuetimeline.cpp \
    ../src/queuenext.cpp \
    ../src/queuecandidate.cpp \
    ../src/queueoverlap.cpp \
    ../src/queueexplain.cpp \
    ../src/queueverification.cpp \
    ../src/queuemodel.cpp \
    ../src/markdowntext.cpp \
    ../src/editor/markdownreader.cpp \
    ../src/turnsnapshots.cpp \
    ../src/sessionstore.cpp \
    ../src/keymap.cpp \
    ../src/terminalcore.cpp \
    ../src/droppaths.cpp \
    ../src/ipcserver.cpp \
    ../src/ptyprocess.cpp \
    ../src/daemonpty.cpp \
    ../src/portableruntime.cpp \
    ../src/remotetransport.cpp \
    ../src/remoteinstaller.cpp \
    ../src/sshhosts.cpp \
    ../src/theme.cpp \
    ../src/translator.cpp \
    ../src/worktrees.cpp \
    ../tools/ipcclient.cpp \
    ../src/integrations.cpp \
    ../src/doctor.cpp \
    ../src/diagnostics.cpp \
    ../src/sessioncosts.cpp \
    ../src/editor/editortext.cpp \
    ../src/editor/editordocument.cpp \
    ../src/editor/recovery.cpp \
    ../src/editor/formatter.cpp \
    ../src/editor/linegutter.cpp \
    ../src/editor/syntaxhighlighter.cpp \
    ../src/editor/treesitter.cpp \
    ../src/reviewcomments.cpp \
    ../src/gitdiff.cpp \
    ../src/gitservice.cpp ../src/gitguard.cpp \
    ../src/changes.cpp \
    ../src/changesmodel.cpp \
    ../src/mergeconflicts.cpp \
    ../src/imagepreview.cpp \
    ../src/turncoordinator.cpp \
    ../src/riskalarm.cpp \
    ../src/riskcenter.cpp \
    ../src/riskscan.cpp \
    ../tools/barstatus.cpp
RESOURCES += ../src/resources.qrc
