QT = core concurrent network
CONFIG += c++20 console release force_debug_info
DEFINES += CORTLANDD_DAEMON
!include(../../cortland_build_id.pri): error("cortland_build_id.pri is missing")
CONFIG -= app_bundle
TARGET = cortlandd
TEMPLATE = app
DESTDIR = $$OUT_PWD/..
OBJECTS_DIR = obj
MOC_DIR = moc
GHOSTTY = $$PWD/../../third_party/ghostty-vt
INCLUDEPATH += ../../src .. $$GHOSTTY/include
LIBS += $$GHOSTTY/lib/libghostty-vt.a -lutil

HEADERS += \
    ../../src/sandboxnet.h \
    ../../src/sandboxproxy.h \
    ../../src/streamscanner.h \
    daemonbridge.h \
    daemonserver.h \
    daemonqueue_p.h \
    egressproxy.h codexlogin.h groklogin.h loginrenewal.h \
    headlessvt.h \
    ../../src/remotemux.h \
    ../../src/agenthooks.h \
    ../../src/agentmail.h \
    ../../src/agytrust.h \
    ../../src/allowedhosts.h \
    ../../src/weblink.h \
    ../../src/agentstate.h \
    ../../src/approvals.h \
    ../../src/config.h \
    ../../src/buildid.h \
    ../../src/daemonprotocol.h \
    ../../src/droppaths.h \
    ../../src/gitbranch.h \
    ../../src/gitservice.h ../../src/gitguard.h \
    ../../src/gitwatch.h \
    ../../src/ipcserver.h \
    ../../src/panelaunch.h \
    ../../src/panenames.h \
    ../../src/pathutil.h \
    ../../src/ptybackend.h \
    ../../src/ptyprocess.h \
    ../../src/riskalarm.h \
    ../../src/riskscan.h \
    ../../src/sandbox.h \
    ../../src/sandboxsessions.h ../../src/codexsandbox.h ../../src/agysandbox.h ../../src/groksandbox.h ../../src/privatefiles.h \
    ../../src/searchcore.h \
    ../../src/shellintegration.h \
    ../../src/taskboard.h \
    ../../src/queue.h \
    ../../src/queuetimeline.h \
    ../../src/agentactivity.h \
    ../../src/queueaudit.h \
    ../../src/textdiff.h \
    ../../src/turncoordinator.h \
    ../../src/turnsnapshots.h \
    ../../src/proof.h \
    ../../src/proofask.h \
    ../../src/proofdir.h \
    ../../src/prooffiles.h \
    ../../src/outputfile.h \
    ../../src/keptproof.h \
    ../../src/proofagain.h \
    ../../src/proofsite.h \
    ../../src/verify.h \
    ../../src/worktrees.h \
    ../relay.h \
    ../telemetrycore.h

SOURCES += \
    ../../src/buildid.cpp \
    ../../src/sandboxproxy.cpp \
    ../../src/streamscanner.cpp \
    main.cpp \
    daemonbridge.cpp \
    daemonserver.cpp \
    daemoncontrol.cpp \
    daemontasks.cpp \
    daemonqueue.cpp \
    daemonqueue_rpc.cpp \
    daemonqueue_runner.cpp \
    daemonqueue_review.cpp \
    daemonqueue_newlead.cpp \
    daemonqueue_integration.cpp \
    daemonqueue_pr.cpp \
    daemonqueue_audit.cpp \
    daemonqueue_overview.cpp \
    daemonqueue_read.cpp \
    daemonqueue_followup.cpp \
    daemonqueue_fix.cpp \
    daemonqueue_rerun.cpp \
    daemonqueue_update.cpp \
    daemonchecks.cpp \
    daemongate.cpp \
    daemonbaseline.cpp \
    daemoncandidate.cpp \
    daemonrisk.cpp \
    daemonfs.cpp \
    egressproxy.cpp codexlogin.cpp groklogin.cpp loginrenewal.cpp \
    headlessvt.cpp \
    ../../src/agenthooks.cpp \
    ../../src/agentmail.cpp \
    ../../src/agytrust.cpp \
    ../../src/allowedhosts.cpp \
    ../../src/weblink.cpp \
    ../../src/agentstate.cpp \
    ../../src/approvals.cpp \
    ../../src/config.cpp \
    ../../src/droppaths.cpp \
    ../../src/gitbranch.cpp \
    ../../src/gitservice.cpp ../../src/gitguard.cpp \
    ../../src/gitwatch.cpp \
    ../../src/glibccompat.cpp \
    ../../src/ipcserver.cpp \
    ../../src/panelaunch.cpp \
    ../../src/panenames.cpp \
    ../../src/ptyprocess.cpp \
    ../../src/riskalarm.cpp \
    ../../src/riskscan.cpp \
    ../../src/sandbox.cpp \
    ../../src/sandboxsessions.cpp ../../src/codexsandbox.cpp ../../src/agysandbox.cpp ../../src/groksandbox.cpp ../../src/privatefiles.cpp \
    ../../src/searchcore.cpp \
    ../../src/shellintegration.cpp \
    ../../src/taskboard.cpp \
    ../../src/sessionrecall_scan.cpp ../../src/sessionrecall_search.cpp \
    ../../src/queue.cpp \
    ../../src/queuetimeline.cpp \
    ../../src/agentactivity.cpp \
    ../../src/queueaudit.cpp \
    ../../src/queuenext.cpp \
    ../../src/queueoverview.cpp \
    ../../src/queueoverlap.cpp \
    ../../src/queuefollowup.cpp \
    ../../src/queuecandidate.cpp \
    ../../src/queuererun.cpp \
    ../../src/queueexplain.cpp \
    ../../src/queueverification.cpp \
    ../../src/textdiff.cpp \
    ../../src/turncoordinator.cpp \
    ../../src/turnsnapshots.cpp \
    ../../src/proof.cpp \
    ../../src/proofask.cpp \
    ../../src/proofdir.cpp \
    ../../src/prooffiles.cpp \
    ../../src/outputfile.cpp \
    ../../src/keptproof.cpp \
    ../../src/proofagain.cpp \
    ../../src/proofsite.cpp \
    ../../src/verify.cpp \
    ../../src/worktrees.cpp \
    ../telemetrycore.cpp
