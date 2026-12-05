import QtQuick

// The checks at a glance, before their pills (verify.h): "All 2 passed",
// "1 of 2 failed" or "Running 1 of 3…", then "· 12s ago", or "· Out of date"
// once a later turn changed files. Empty when there are no results to sum up.
Text {
    id: summary

    // VerifyModel::stateFor's map.
    property var vs: ({})
    property int fontSize: 11

    readonly property var checks: vs.checks || []
    readonly property string status: vs.status || "off"
    readonly property bool hasResults: (status === "running" || status === "done") && checks.length > 0
    readonly property int total: checks.length
    readonly property int passed: vs.passed || 0
    readonly property int failed: vs.failed || 0
    readonly property bool running: status === "running"
    readonly property bool allPassed: status === "done" && total > 0 && passed === total
    readonly property bool stale: !!vs.stale

    // The age of the results, kept current while shown.
    property double now: Date.now()
    Timer {
        interval: 5000
        repeat: true
        running: summary.visible && summary.hasResults && !summary.running && (summary.vs.finishedMs || 0) > 0
        onTriggered: summary.now = Date.now()
        onRunningChanged: if (running) summary.now = Date.now()
    }
    function ago(ms) {
        if (!ms) return ""
        const s = Math.max(0, Math.round((now - ms) / 1000))
        if (s < 10) return qsTr("just now")
        if (s < 60) return qsTr("%1s ago").arg(s)
        if (s < 3600) return qsTr("%1m ago").arg(Math.floor(s / 60))
        if (s < 86400) return qsTr("%1h ago").arg(Math.floor(s / 3600))
        return qsTr("%1d ago").arg(Math.floor(s / 86400))
    }
    // "12s ago", "Out of date" or nothing (while running).
    readonly property string when: running ? "" : stale ? qsTr("Out of date") : ago(vs.finishedMs || 0)

    readonly property string headline: {
        if (!hasResults) return ""
        if (running) {
            const done = checks.filter(c => c.state !== "running" && c.state !== "queued").length
            return qsTr("Running %1 of %2…").arg(Math.min(done + 1, total)).arg(total)
        }
        if (failed > 0) return qsTr("%1 of %2 failed").arg(failed).arg(total)
        if (allPassed) return total === 1 ? qsTr("Passed") : qsTr("All %1 passed").arg(total)
        return qsTr("%1 of %2 passed").arg(passed).arg(total)
    }
    readonly property color headlineTone: running ? appTheme.warning
                                         : failed > 0 ? appTheme.error
                                         : allPassed ? appTheme.success : appTheme.overlay0
    // Deeper on a light theme, as on CheckPill.
    readonly property color headlineColor: appTheme.dark ? headlineTone : Qt.darker(headlineTone, 1.45)

    visible: headline.length > 0
    textFormat: Text.StyledText
    font.pixelSize: fontSize
    color: appTheme.overlay0
    text: "<b><font color='" + headlineColor + "'>" + headline + "</font></b>"
          + (when.length === 0 ? ""
             : "&nbsp;&nbsp;·&nbsp;&nbsp;" + (stale ? "<font color='" + (appTheme.dark ? appTheme.warning : Qt.darker(appTheme.warning, 1.45)) + "'>" + when + "</font>" : when))
}
