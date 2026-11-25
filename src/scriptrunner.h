#pragma once

#include <QElapsedTimer>
#include <QEvent>
#include <QObject>
#include <QStringList>

class QQuickWindow;
class TerminalView;

// Drives the window from a script, for tests and screenshots without a
// display (run with QT_QPA_PLATFORM=offscreen). One command per line:
//
//   sleep MS          wait
//   type TEXT         type TEXT into the focused pane
//   run TEXT          type TEXT, then Enter
//   raw TEXT          type TEXT with \n \r \t \e escapes
//   key SEQ           a key event through the real input path (Shift+Return)
//   click X Y [N]     left-click at pixel X,Y in the focused pane (N clicks)
//   drag X1 Y1 X2 Y2  left-drag between two pixels
//   resize W H        resize the window
//   shot PATH         save a screenshot
//   dump PATH         write the focused pane's visible text
//   print TEXT        log TEXT
//   appstate active|inactive   as if Cortland gained or lost focus
//   eval JS           evaluate a QML expression against the root window
//   quit
class ScriptRunner : public QObject {
public:
    ScriptRunner(QQuickWindow* window, QStringList lines);

private:
    void next();
    TerminalView* pane() const;
    void sendKey(const QString& spec);
    void mouse(QEvent::Type type, QPointF pos, Qt::MouseButton button, Qt::MouseButtons buttons);

    QQuickWindow* m_window;
    QStringList m_lines;
    int m_pos = 0;
    QElapsedTimer m_clock;
};
