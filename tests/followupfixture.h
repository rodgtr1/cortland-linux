// What stack sdbqm's workers and reviewers found, as they wrote it, and the
// items that had some of it already: #71 (qzhv8) and #75 (q5wjn) on main, and
// qr5m5, a fix of a fix in the stack. For the model's and cortlandd's tests.
#pragma once
#include "queue.h"

namespace followupfixture {

inline queue::Item item(const char* id, queue::State state, const char* title, const char* spec, const char* fixOf = "",
                        const char* stack = "") {
    queue::Item it;
    it.id = QString::fromUtf8(id);
    it.state = state;
    it.title = QString::fromUtf8(title);
    it.body = QString::fromUtf8(spec) + QLatin1Char('\n');
    it.fixOf = QString::fromUtf8(fixOf);
    it.stack = QString::fromUtf8(stack);
    return it;
}

// #71, accepted and merged.
inline constexpr const char* kQzhv8 =
    "Two daemon_tests fail now and then, on main at 2da73c5 too (seen while doing qf8xv). (1) agentMailQuestionToTheLead, "
    "tests/daemon_tests.cpp near line 11431: in the 'ignored' case QVERIFY(m.r.needsYou(id)) runs as soon as the item file has "
    "unsent set, before the window has received the needs event. (2) splitPinnedToTheQueueRepositoryRunsNoPlantedHook, near line "
    "13622: the split's cwd is sometimes the test's own folder, not the new worktree.";
// #75, accepted and merged.
inline constexpr const char* kQ5wjn =
    "On current main, investigate DaemonTests::headlessChecksSurviveTakeover failing rig.waitState(\"fixing\", 2) immediately "
    "after the restarted third run. Inspect tests/daemon_tests.cpp and HeadlessChecksRig synchronization.";
// A fix of q6psn, itself a fix of phase 3.
inline constexpr const char* kQr5m5 =
    "Flaky: DaemonTests::restoreSessionClaimedSkipsDuplicatesAndNoticeCounts (tests/daemon_tests.cpp, near line 1957), "
    "reconcileOrphanSessions({sid1}) counts 0 sessions where 1 is expected. Likely fix: after the DaemonPty block, wait until both "
    "sessions are listed as detached, as tabLayoutsStoredListedAndPruned now does (detachedSessionCount).";

// What was found again on the stack.
inline constexpr const char* kAgain71 =
    "Test race in DaemonTests::agentMailQuestionToTheLead (tests/daemon_tests.cpp:11431): it waits for the item's file to say "
    "unsent=question, then checks QVERIFY(m.r.needsYou(id)) at once. Fix: wait for it (QTRY_VERIFY_WITH_TIMEOUT).";
inline constexpr const char* kAgain71Cwd =
    "A pane just started reports cortlandd's own folder as its cwd. Where: DaemonSession::currentCwd() "
    "(tools/daemon/daemonserver.cpp) believes /proc/<pid>/cwd (ptyutil::workingDirectoryForPgrp, src/ptyprocess.cpp). It makes "
    "daemon tests agyWorktreeSplitOutsideTheQueueTrustsNothing and splitPinnedToTheQueueRepositoryRunsNoPlantedHook fail.";
inline constexpr const char* kAgain75 =
    "Flaky: DaemonTests::headlessChecksSurviveTakeover (tests/daemon_tests.cpp:16273 and the waitState(\"fixing\", 2) after the "
    "takeover). Failed 12 of 35 runs alone. Not diagnosed.";
// One test qr5m5 has, and one nobody had.
inline constexpr const char* kPartly =
    "Two flaky tests: DaemonTests::restoreSessionClaimedSkipsDuplicatesAndNoticeCounts and "
    "DaemonTests::statusSurvivesWindowDetachAndReattach fail under load.";
inline constexpr const char* kRest =
    "DaemonTests::statusSurvivesWindowDetachAndReattach fails with 'Another window is already attached'. Leave "
    "restoreSessionClaimedSkipsDuplicatesAndNoticeCounts to the item that has it.";

}  // namespace followupfixture
