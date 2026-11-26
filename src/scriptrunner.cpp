#include "scriptrunner.h"

#include "terminalview.h"

#include <QClipboard>
#include <QCoreApplication>
#include <QDropEvent>
#include <QImage>
#include <QMimeData>
#include <QFile>
#include <QGuiApplication>
#include <QJSValue>
#include <QKeyEvent>
#include <QKeySequence>
#include <QMouseEvent>
#include <QQmlContext>
#include <QQmlEngine>
#include <QQmlExpression>
#include <QQuickWindow>
#include <QTimer>
#include <qpa/qwindowsysteminterface.h>

ScriptRunner::ScriptRunner(QQuickWindow* window, QStringList lines)
    : QObject(window), m_window(window), m_lines(std::move(lines)) {
    m_clock.start();
    QTimer::singleShot(300, this, [this] { next(); });
}

TerminalView* ScriptRunner::pane() const {
    if (auto* v = qobject_cast<TerminalView*>(m_window->activeFocusItem())) return v;
    return m_window->contentItem()->findChild<TerminalView*>();
}

static QString unescape(QString s) {
    s.replace("\\n", "\n").replace("\\r", "\r").replace("\\t", "\t").replace("\\e", "\x1b");
    return s;
}

// A point in a terminal pane's coordinates, or the window's when no
// terminal pane is found (another kind of pane has focus).
static QPointF at(QQuickItem* view, const QString& x, const QString& y) {
    const QPointF p(x.toDouble(), y.toDouble());
    return view ? view->mapToScene(p) : p;
}

void ScriptRunner::next() {
    while (m_pos < m_lines.size()) {
        const QString line = m_lines[m_pos++].trimmed();
        if (line.isEmpty() || line.startsWith('#')) continue;
        const QString cmd = line.section(' ', 0, 0);
        const QString arg = line.section(' ', 1);
        const QStringList nums = arg.split(' ', Qt::SkipEmptyParts);
        TerminalView* view = pane();
        if (cmd == "sleep") {
            QTimer::singleShot(arg.toInt(), this, [this] { next(); });
            return;
        }
        if (cmd == "type" && view) view->sendText(arg);
        else if (cmd == "run" && view) view->sendText(arg + "\r");
        else if (cmd == "raw" && view) view->sendText(unescape(arg));
        else if (cmd == "key") sendKey(arg);
        else if (cmd == "click" && nums.size() >= 2) {
            const QPointF p = at(view, nums[0], nums[1]);
            const int n = nums.size() > 2 ? nums[2].toInt() : 1;
            for (int i = 0; i < n; ++i) {
                mouse(i == 0 ? QEvent::MouseButtonPress : QEvent::MouseButtonDblClick, p, Qt::LeftButton, Qt::LeftButton);
                mouse(QEvent::MouseButtonRelease, p, Qt::LeftButton, Qt::NoButton);
            }
        } else if (cmd == "ctrlclick" && nums.size() >= 2) {
            const QPointF p = at(view, nums[0], nums[1]);
            mouse(QEvent::MouseButtonPress, p, Qt::LeftButton, Qt::LeftButton, Qt::ControlModifier);
            mouse(QEvent::MouseButtonRelease, p, Qt::LeftButton, Qt::NoButton, Qt::ControlModifier);
        } else if (cmd == "clipimage") {
            // The clipboard holds only this image file's picture.
            auto* md = new QMimeData;
            md->setImageData(QImage(arg));
            QGuiApplication::clipboard()->setMimeData(md);
        } else if (cmd == "drop" && view && nums.size() >= 3) {
            // A drag of one file (or, with "image:", of a picture with no
            // file behind it) dropped at x, y.
            const QPointF p = view->mapToScene(QPointF(nums[0].toDouble(), nums[1].toDouble()));
            QMimeData md;
            const QString what = arg.section(' ', 2);
            if (what.startsWith("image:")) md.setImageData(QImage(what.mid(6)));
            else md.setUrls({QUrl::fromLocalFile(what)});
            QDragEnterEvent enter(p, Qt::CopyAction, &md, Qt::LeftButton, Qt::NoModifier);
            QCoreApplication::sendEvent(m_window, &enter);
            QDragMoveEvent move(p, Qt::CopyAction, &md, Qt::LeftButton, Qt::NoModifier);
            QCoreApplication::sendEvent(m_window, &move);
            QDropEvent drop(p, Qt::CopyAction, &md, Qt::LeftButton, Qt::NoModifier);
            QCoreApplication::sendEvent(m_window, &drop);
        } else if ((cmd == "drag" || cmd == "shiftdrag") && nums.size() >= 4) {
            // shiftdrag: the Shift+drag that selects inside a program
            // tracking the mouse.
            const Qt::KeyboardModifiers mods = cmd == "shiftdrag" ? Qt::ShiftModifier : Qt::NoModifier;
            const QPointF a = at(view, nums[0], nums[1]);
            const QPointF b = at(view, nums[2], nums[3]);
            mouse(QEvent::MouseButtonPress, a, Qt::LeftButton, Qt::LeftButton, mods);
            for (int i = 1; i <= 8; ++i)
                mouse(QEvent::MouseMove, a + (b - a) * (i / 8.0), Qt::NoButton, Qt::LeftButton, mods);
            mouse(QEvent::MouseButtonRelease, b, Qt::LeftButton, Qt::NoButton, mods);
        } else if (cmd == "resize" && nums.size() >= 2) m_window->resize(nums[0].toInt(), nums[1].toInt());
        else if (cmd == "shot") m_window->grabWindow().save(arg);
        else if (cmd == "dump" && view) {
            QFile f(arg);
            if (f.open(QIODevice::WriteOnly)) f.write(view->visibleText().toUtf8() + "\n");
        } else if (cmd == "print") qInfo().noquote() << arg;
        else if (cmd == "eval") {
            QQmlExpression expr(qmlContext(m_window), m_window, arg);
            const QVariant v = expr.evaluate();
            qInfo().noquote() << "eval:" << arg << "=>" << v.toString()
                              << (expr.hasError() ? expr.error().toString() : QString());
        } else if (cmd == "quit") {
            QCoreApplication::quit();
            return;
        } else qWarning() << "script: unknown command" << cmd;
    }
    QCoreApplication::quit();
}

void ScriptRunner::mouse(QEvent::Type type, QPointF pos, Qt::MouseButton button, Qt::MouseButtons buttons,
                         Qt::KeyboardModifiers mods) {
    // Through the window-system input path, like real input (and the keys),
    // so pointer grabs and Qt Quick's MouseAreas see it as they would.
    const QEvent::Type t = type == QEvent::MouseButtonDblClick ? QEvent::MouseButtonPress : type;
    QWindowSystemInterface::handleMouseEvent<QWindowSystemInterface::SynchronousDelivery>(
        m_window, ulong(m_clock.elapsed()), pos, m_window->mapToGlobal(pos), buttons, button, t, mods);
}

void ScriptRunner::sendKey(const QString& spec) {
    const QKeySequence seq = QKeySequence::fromString(spec);
    if (seq.isEmpty()) {
        qWarning() << "script: bad key" << spec;
        return;
    }
    const QKeyCombination kc = seq[0];
    const int k = kc.key();
    QString text;
    if (k == Qt::Key_Return) text = "\r";
    else if (k == Qt::Key_Escape) text = "\x1b";
    else if (k == Qt::Key_Tab) text = "\t";
    else if (k == Qt::Key_Backspace) text = "\x7f";
    else if (k >= 0x20 && k < 0x7f && !(kc.keyboardModifiers() & Qt::ControlModifier)) {
        text = QChar(k);
        if (!(kc.keyboardModifiers() & Qt::ShiftModifier)) text = text.toLower();
    }
    // Delivered through the window-system input path, exactly like a real
    // key press, so application shortcuts get first refusal.
    QWindowSystemInterface::handleKeyEvent<QWindowSystemInterface::SynchronousDelivery>(
        m_window, QEvent::KeyPress, k, kc.keyboardModifiers(), text);
    QWindowSystemInterface::handleKeyEvent<QWindowSystemInterface::SynchronousDelivery>(
        m_window, QEvent::KeyRelease, k, kc.keyboardModifiers(), text);
}
