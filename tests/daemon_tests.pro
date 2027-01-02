QT = core concurrent testlib network
CONFIG += c++20 testcase console
include(../cortland_build_id.pri)
TARGET = daemon_tests
TEMPLATE = app

GHOSTTY = $$PWD/../third_party/ghostty-vt
INCLUDEPATH += ../src ../tools ../tools/daemon $$GHOSTTY/include
LIBS += $$GHOSTTY/lib/libghostty-vt.a -lutil

HEADERS += \
    ../src/sandboxproxy.h \
    bwraptest.h \
    egressrig.h \
    forgedgraph.h \
    ../src/streamscanner.h \
    ../src/agentmail.h \
    ../src/agytrust.h \
    ../src/allowedhosts.h \
    ../src/weblink.h \
    ../src/sandboxnet.h \
    ../src/agentstate.h \
    ../src/approvals.h \
    ../src/config.h \
    ../src/daemoncontrolclient.h \
    ../src/multiwindow.h \
    ../src/buildid.h \
    ../src/daemonprotocol.h \
    ../src/daemonpty.h \
    ../src/portableruntime.h \
    ../src/droppaths.h \
    ../src/ipcserver.h \
    ../src/panelaunch.h \
    ../src/panelayout.h \
    ../src/panenames.h \
    ../src/pathutil.h \
    ../src/ptybackend.h \
    ../src/ptyprocess.h \
    ../src/remotemux.h \
    ../src/remoteinstaller.h \
    ../src/remotetransport.h \
    ../src/remoteworkspacebackend.h \
    ../src/workspacebackend.h \
    ../src/filetreemodel.h \
    ../src/searchcore.h \
    ../src/searchmodel.h \
    ../src/gitbranch.h \
    ../src/gitservice.h ../src/gitguard.h \
    ../src/gitwatch.h \
    ../src/gitpanelmodel.h \
    ../src/gitdiff.h \
    ../src/reviewcomments.h \
    ../src/editor/editortext.h \
    ../src/riskalarm.h \
    ../src/riskcenter.h \
    ../src/riskscan.h \
    ../src/sandbox.h \
    ../src/sandboxsessions.h ../src/codexsandbox.h ../src/agysandbox.h ../src/groksandbox.h ../src/privatefiles.h \
    ../src/sessionstore.h \
    ../src/agenthooks.h \
    ../src/grokgate.h \
    ../src/shellintegration.h \
    ../src/singleinstance.h \
    ../src/sshhosts.h \
    ../src/taskboard.h \
    ../src/queue.h \
    ../src/queuetimeline.h \
    ../src/agentactivity.h \
    ../src/queueaudit.h \
    ../src/textdiff.h \
    ../src/turncoordinator.h \
    ../src/turnsnapshots.h \
    ../src/proof.h \
    ../src/proofask.h \
    ../src/proofdir.h \
    ../src/prooffiles.h \
    ../src/outputfile.h \
    ../src/keptproof.h \
    ../src/proofagain.h \
    ../src/proofsite.h \
    ../src/verify.h \
    ../src/worktrees.h \
    ../tools/agentancestry.h \
    ../tools/telemetrycore.h \
    ../tools/daemon/daemonserver.h \
    ../tools/daemon/daemonqueue_p.h \
    ../tools/daemon/egressproxy.h ../tools/daemon/codexlogin.h ../tools/daemon/groklogin.h ../tools/daemon/loginrenewal.h \
    ../tools/relay.h \
    ../tools/daemon/headlessvt.h

SOURCES += \
    ../src/buildid.cpp \
    ../src/sandboxproxy.cpp \
    ../src/streamscanner.cpp \
    daemon_tests.cpp \
    ../src/agentmail.cpp \
    ../src/agytrust.cpp \
    ../src/allowedhosts.cpp \
    ../src/weblink.cpp \
    ../src/agentstate.cpp \
    ../src/approvals.cpp \
    ../src/config.cpp \
    ../src/daemoncontrolclient.cpp \
    ../src/multiwindow.cpp \
    ../src/daemonpty.cpp \
    ../src/portableruntime.cpp \
    ../src/droppaths.cpp \
    ../src/ipcserver.cpp \
    ../src/panelaunch.cpp \
    ../src/panelayout.cpp \
    ../src/panenames.cpp \
    ../src/ptyprocess.cpp \
    ../src/remoteinstaller.cpp \
    ../src/remotetransport.cpp \
    ../src/remoteworkspacebackend.cpp \
    ../src/workspacebackend.cpp \
    ../src/filetreemodel.cpp \
    ../src/searchcore.cpp \
    ../src/searchmodel.cpp \
    ../src/gitbranch.cpp \
    ../src/gitservice.cpp ../src/gitguard.cpp \
    ../src/gitwatch.cpp \
    ../src/gitpanelmodel.cpp \
    ../src/gitdiff.cpp \
    ../src/reviewcomments.cpp \
    ../src/editor/editortext.cpp \
    ../src/riskalarm.cpp \
    ../src/riskcenter.cpp \
    ../src/riskscan.cpp \
    ../src/sandbox.cpp \
    ../src/sandboxsessions.cpp ../src/codexsandbox.cpp ../src/agysandbox.cpp ../src/groksandbox.cpp ../src/privatefiles.cpp \
    ../src/sessionstore.cpp \
    ../src/agenthooks.cpp \
    ../src/shellintegration.cpp \
    ../src/singleinstance.cpp \
    ../src/sshhosts.cpp \
    ../src/taskboard.cpp \
    ../src/sessionrecall_scan.cpp ../src/sessionrecall_search.cpp \
    ../src/queue.cpp \
    ../src/queuetimeline.cpp \
    ../src/agentactivity.cpp \
    ../src/queueaudit.cpp \
    ../src/queuenext.cpp \
    ../src/queueoverview.cpp \
    ../src/queueoverlap.cpp \
    ../src/queuefollowup.cpp \
    ../src/queuecandidate.cpp \
    ../src/queuererun.cpp \
    ../src/queueexplain.cpp \
    ../src/queueverification.cpp \
    ../src/textdiff.cpp \
    ../src/turncoordinator.cpp \
    ../src/turnsnapshots.cpp \
    ../src/proof.cpp \
    ../src/proofask.cpp \
    ../src/proofdir.cpp \
    ../src/prooffiles.cpp \
    ../src/outputfile.cpp \
    ../src/keptproof.cpp \
    ../src/proofagain.cpp \
    ../src/proofsite.cpp \
    ../src/verify.cpp \
    ../src/worktrees.cpp \
    ../tools/agentancestry.cpp \
    ../tools/telemetrycore.cpp \
    ../tools/daemon/daemonserver.cpp \
    ../tools/daemon/daemoncontrol.cpp \
    ../tools/daemon/daemontasks.cpp \
    ../tools/daemon/daemonqueue.cpp \
    ../tools/daemon/daemonqueue_rpc.cpp \
    ../tools/daemon/daemonqueue_runner.cpp \
    ../tools/daemon/daemonqueue_review.cpp \
    ../tools/daemon/daemonqueue_newlead.cpp \
    ../tools/daemon/daemonqueue_integration.cpp \
    ../tools/daemon/daemonqueue_pr.cpp \
    ../tools/daemon/daemonqueue_audit.cpp \
    ../tools/daemon/daemonqueue_overview.cpp \
    ../tools/daemon/daemonqueue_read.cpp \
    ../tools/daemon/daemonqueue_followup.cpp \
    ../tools/daemon/daemonqueue_fix.cpp \
    ../tools/daemon/daemonqueue_rerun.cpp \
    ../tools/daemon/daemonqueue_update.cpp \
    ../tools/daemon/daemonchecks.cpp \
    ../tools/daemon/daemongate.cpp \
    ../tools/daemon/daemonbaseline.cpp \
    ../tools/daemon/daemoncandidate.cpp \
    ../tools/daemon/daemonrisk.cpp \
    ../tools/daemon/daemonfs.cpp \
    ../tools/daemon/egressproxy.cpp ../tools/daemon/codexlogin.cpp ../tools/daemon/groklogin.cpp ../tools/daemon/loginrenewal.cpp \
    ../tools/daemon/headlessvt.cpp
