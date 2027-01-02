# Cortland: a terminal built for AI agents.
QT += core gui qml quick quickcontrols2 dbus concurrent sql network
# The test driver delivers keys through the window-system path (QPA).
QT += gui-private
CONFIG += no_private_qt_headers_warning
CONFIG += c++20 release
!include(cortland_build_id.pri): error("cortland_build_id.pri is missing")
TARGET = cortland
TEMPLATE = app

# libghostty-vt, fetched and built by bin/fetch-ghostty-vt, linked statically
# so the package carries no extra shared library.
GHOSTTY = $$PWD/third_party/ghostty-vt
INCLUDEPATH += $$GHOSTTY/include $$PWD/tools $$PWD/src
LIBS += $$GHOSTTY/lib/libghostty-vt.a -lutil

# The built-in editor's tree-sitter grammars, fetched and built by
# bin/fetch-tree-sitter-grammars; the tree-sitter runtime is the system's.
LIBS += $$PWD/third_party/tree-sitter-grammars/libgrammars.a -ltree-sitter

HEADERS += \
    src/allowedhosts.h \
    src/weblink.h \
    src/sandboxnet.h \
    src/sandboxproxy.h \
    tools/daemon/egressproxy.h \
    src/singleinstance.h \
    src/agenthooks.h \
    src/grokgate.h \
    src/agentinstaller.h \
    src/agentquestion.h \
    src/agentstate.h \
    src/approvals.h \
    src/automation.h \
    src/boxdrawing.h \
    src/gitbranch.h \
    src/gitwatch.h \
    src/changesselection.h \
    src/gitpanelmodel.h \
    src/filetreemodel.h \
    src/searchcore.h \
    src/searchmodel.h \
    src/workspacebackend.h \
    src/remoteworkspacebackend.h \
    src/desktop.h \
    src/doctor.h \
    src/diagnostics.h \
    src/palette.h \
    src/links.h \
    src/sshhosts.h \
    src/droppaths.h \
    src/imagepreview.h \
    src/gitservice.h src/gitguard.h \
    src/github.h \
    src/riskalarm.h \
    src/riskcenter.h \
    src/riskscan.h \
    src/proof.h \
    src/proofask.h \
    src/proofdir.h \
    src/prooffiles.h \
    src/outputfile.h \
    src/keptproof.h \
    src/proofagain.h \
    src/proofsite.h \
    src/proofcard.h \
    src/verify.h \
    src/gitdiff.h \
    src/turnsnapshots.h \
    src/turncoordinator.h \
    src/reviewcomments.h \
    src/mergeconflicts.h \
    src/changes.h \
    src/changesmodel.h \
    src/handoff.h \
    src/sessionrecall.h \
    src/sessionrecall_p.h \
    src/sessionrecallmodel.h \
    src/handoffcoordinator.h \
    src/ipcserver.h \
    src/serverbanner.h \
    src/streamscanner.h \
    src/config.h \
    src/panelayout.h \
    src/panelaunch.h \
    src/panenames.h \
    src/pathutil.h \
    src/agentmail.h \
    src/agentinbox.h \
    src/taskboard.h \
    src/queue.h \
    src/queuetimeline.h \
    src/queuenext.h \
    src/queueoverlap.h \
    src/queueexplain.h \
    src/queueverification.h \
    src/queuemodel.h \
    src/queuepictures.h \
    src/markdowntext.h \
    src/sessionstore.h \
    src/sandbox.h \
    src/sandboxsessions.h src/codexsandbox.h src/agysandbox.h src/groksandbox.h src/privatefiles.h \
    src/shellintegration.h \
    src/keymap.h \
    src/notifier.h \
    src/scriptrunner.h \
    src/ptybackend.h \
    src/ptyprocess.h \
    src/buildid.h \
    src/daemonprotocol.h \
    src/daemonpty.h \
    src/portableruntime.h \
    src/daemoncontrolclient.h \
    src/multiwindow.h \
    src/windowstate.h \
    src/sizeclaim.h \
    src/remotemux.h \
    src/remoteinstaller.h \
    src/remotetransport.h \
    src/terminalcore.h \
    src/terminalview.h \
    src/textdiff.h \
    src/theme.h \
    src/translator.h \
    src/worktrees.h \
    src/integrations.h \
    src/sessioncosts.h \
    src/editor/treesitter.h \
    src/editor/syntaxhighlighter.h \
    src/editor/editortext.h \
    src/editor/formatter.h \
    src/editor/markdownreader.h \
    src/editor/editordocument.h \
    src/editor/recovery.h \
    src/editor/linegutter.h \
    tools/telemetrycore.h

SOURCES += \
    src/buildid.cpp \
    src/allowedhosts.cpp \
    src/weblink.cpp \
    src/sandboxproxy.cpp \
    tools/daemon/egressproxy.cpp \
    src/singleinstance.cpp \
    src/main.cpp \
    src/agenthooks.cpp \
    src/agentinstaller.cpp \
    src/agentquestion.cpp \
    src/agentstate.cpp \
    src/approvals.cpp \
    src/automation.cpp \
    src/boxdrawing.cpp \
    src/gitbranch.cpp \
    src/gitwatch.cpp \
    src/changesselection.cpp \
    src/gitpanelmodel.cpp \
    src/filetreemodel.cpp \
    src/searchcore.cpp \
    src/searchmodel.cpp \
    src/workspacebackend.cpp \
    src/remoteworkspacebackend.cpp \
    src/desktop.cpp \
    src/palette.cpp \
    src/links.cpp \
    src/sshhosts.cpp \
    src/droppaths.cpp \
    src/imagepreview.cpp \
    src/gitservice.cpp src/gitguard.cpp \
    src/github.cpp \
    src/riskalarm.cpp \
    src/riskcenter.cpp \
    src/riskscan.cpp \
    src/proof.cpp \
    src/proofask.cpp \
    src/proofdir.cpp \
    src/prooffiles.cpp \
    src/outputfile.cpp \
    src/keptproof.cpp \
    src/proofagain.cpp \
    src/proofsite.cpp \
    src/proofcard.cpp \
    src/verify.cpp \
    src/gitdiff.cpp \
    src/turnsnapshots.cpp \
    src/turncoordinator.cpp \
    src/reviewcomments.cpp \
    src/mergeconflicts.cpp \
    src/changes.cpp \
    src/changesmodel.cpp \
    src/handoff.cpp \
    src/sessionrecall.cpp \
    src/sessionrecall_scan.cpp \
    src/sessionrecall_search.cpp \
    src/sessionrecallmodel.cpp \
    src/handoffcoordinator.cpp \
    src/ipcserver.cpp \
    src/serverbanner.cpp \
    src/streamscanner.cpp \
    src/config.cpp \
    src/panelayout.cpp \
    src/panelaunch.cpp \
    src/panenames.cpp \
    src/agentmail.cpp \
    src/agentinbox.cpp \
    src/taskboard.cpp \
    src/queue.cpp \
    src/queuetimeline.cpp \
    src/queuenext.cpp \
    src/queueoverlap.cpp \
    src/queueexplain.cpp \
    src/queueverification.cpp \
    src/queuemodel.cpp \
    src/queuepictures.cpp \
    src/markdowntext.cpp \
    src/sessionstore.cpp \
    src/sandbox.cpp \
    src/sandboxsessions.cpp src/codexsandbox.cpp src/agysandbox.cpp src/groksandbox.cpp src/privatefiles.cpp \
    src/shellintegration.cpp \
    src/keymap.cpp \
    src/notifier.cpp \
    src/scriptrunner.cpp \
    src/ptyprocess.cpp \
    src/daemonpty.cpp \
    src/portableruntime.cpp \
    src/daemoncontrolclient.cpp \
    src/multiwindow.cpp \
    src/windowstate.cpp \
    src/remoteinstaller.cpp \
    src/remotetransport.cpp \
    src/terminalcore.cpp \
    src/terminalview.cpp \
    src/textdiff.cpp \
    src/theme.cpp \
    src/translator.cpp \
    src/worktrees.cpp \
    src/integrations.cpp \
    src/doctor.cpp \
    src/diagnostics.cpp \
    src/sessioncosts.cpp \
    src/editor/treesitter.cpp \
    src/editor/syntaxhighlighter.cpp \
    src/editor/editortext.cpp \
    src/editor/formatter.cpp \
    src/editor/markdownreader.cpp \
    src/editor/editordocument.cpp \
    src/editor/recovery.cpp \
    src/editor/linegutter.cpp \
    tools/telemetrycore.cpp

RESOURCES += src/resources.qrc
