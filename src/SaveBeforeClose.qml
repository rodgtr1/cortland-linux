import QtQuick

// Saves the edited files in what's closing, one at a time, and closes it only
// once each has been saved. Each goes through its editor's own save, whose
// questions (changed on disk, encoding) and errors show as they do for Ctrl+S.
QtObject {
    id: saver

    // The editor being saved; null when nothing is.
    property var editor: null
    property var unsaved: null
    property var done: null
    property int run: 0

    // `editor` is about to ask something, or say why it couldn't save.
    signal attention(var editor)

    // `unsaved()`: the editors still to save. It's asked again after each one,
    // so what's typed during a slow save is saved too. `done()` closes.
    function start(unsaved, done) {
        stop()
        saver.unsaved = unsaved
        saver.done = done
        next(run)
    }

    // Closes nothing: a save failed or was cancelled, or something else is
    // closing now. A save already on its way still finishes.
    function stop() {
        ++run
        editor = null
        unsaved = null
        done = null
    }

    function next(forRun) {
        if (forRun !== run) return
        const left = unsaved()
        if (left.length === 0) {
            const close = done
            stop()
            close()
            return
        }
        editor = left[0]
        editor.save(false, false)
    }

    property Connections saving: Connections {
        target: saver.editor
        function onSaveNeedsPerson() { saver.attention(saver.editor) }
        function onSaveSettled(ok) {
            // Later: this is inside the editor's save, and closing removes it.
            if (ok) Qt.callLater(saver.next, saver.run)
            else saver.stop()
        }
    }
}
