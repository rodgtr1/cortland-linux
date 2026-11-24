#include <QClipboard>
#include <QCommandLineParser>
#include <QElapsedTimer>
#include <QFile>
#include <QGuiApplication>
#include <QKeyEvent>
#include <QKeySequence>
#include <QQmlApplicationEngine>
#include <QQmlContext>
#include <QQuickWindow>
#include <QTimer>
#include <QtQml>

#include "terminalitem.h"

// Settings QML reads (the command to run, whether a script drives the window).
class ProtoSettings : public QObject {
    Q_OBJECT
    Q_PROPERTY(QString command MEMBER command CONSTANT)
    Q_PROPERTY(bool scripted MEMBER scripted CONSTANT)
public:
    QString command;
    bool scripted = false;
};

// Runs a test script against the window, one command per line:
//   sleep MS | type TEXT | run TEXT (types it, then Enter) | raw TEXT (\n \e \t \r escapes)
//   key SEQ (e.g. Shift+Return)
//   shot PATH | dump PATH | resize W H | stats | quit
class ScriptRunner : public QObject {
public:
    ScriptRunner(QQuickWindow* w, TerminalItem* t, QStringList lines)
        : m_win(w), m_term(t), m_lines(std::move(lines)) {
        m_clock.start();
        QTimer::singleShot(300, this, [this] { next(); });
    }

private:
    static QString unescape(QString s) {
        s.replace("\\n", "\n").replace("\\r", "\r").replace("\\t", "\t").replace("\\e", "\x1b");
        return s;
    }

    void next() {
        while (m_pos < m_lines.size()) {
            const QString line = m_lines[m_pos++].trimmed();
            if (line.isEmpty() || line.startsWith('#')) continue;
            const QString cmd = line.section(' ', 0, 0);
            const QString arg = line.section(' ', 1);
            if (cmd == "sleep") { QTimer::singleShot(arg.toInt(), this, [this] { next(); }); return; }
            if (cmd == "type") m_term->typeText(arg);
            else if (cmd == "run") m_term->typeText(arg + "\r");
            else if (cmd == "raw") m_term->typeText(unescape(arg));
            else if (cmd == "key") sendKey(arg);
            else if (cmd == "shot") m_win->grabWindow().save(arg);
            else if (cmd == "dump") {
                QFile f(arg);
                if (f.open(QIODevice::WriteOnly)) f.write(m_term->visibleText().toUtf8() + "\n");
            } else if (cmd == "resize") m_win->resize(arg.section(' ', 0, 0).toInt(), arg.section(' ', 1, 1).toInt());
            else if (cmd == "stats") {
                qInfo().noquote() << QStringLiteral("stats: %1 bytes, %2 frames, %3 ms, grid %4x%5")
                                         .arg(m_term->bytesProcessed()).arg(m_term->framesPainted())
                                         .arg(m_clock.elapsed()).arg(m_term->columns()).arg(m_term->rows());
            } else if (cmd == "info") {
                qInfo().noquote() << "info: title=" << m_term->title() << " clipboard="
                                  << QGuiApplication::clipboard()->text().left(80)
                                  << " grid=" << m_term->columns() << "x" << m_term->rows();
            } else if (cmd == "quit") { QCoreApplication::quit(); return; }
            else qWarning() << "unknown script command" << cmd;
        }
        QCoreApplication::quit();
    }

    void sendKey(const QString& spec) {
        QKeySequence seq = QKeySequence::fromString(spec);
        if (seq.isEmpty()) { qWarning() << "bad key" << spec; return; }
        QKeyCombination kc = seq[0];
        QString text;
        int k = kc.key();
        if (k == Qt::Key_Return) text = "\r";
        else if (k == Qt::Key_Escape) text = "\x1b";
        else if (k == Qt::Key_Tab) text = "\t";
        else if (k == Qt::Key_Backspace) text = "\x7f";
        else if (k >= 0x20 && k < 0x7f) {
            text = QChar(k);
            if (!(kc.keyboardModifiers() & Qt::ShiftModifier)) text = text.toLower();
        }
        QKeyEvent press(QEvent::KeyPress, k, kc.keyboardModifiers(), text);
        QKeyEvent release(QEvent::KeyRelease, k, kc.keyboardModifiers(), text);
        QCoreApplication::sendEvent(m_term, &press);
        QCoreApplication::sendEvent(m_term, &release);
    }

    QQuickWindow* m_win;
    TerminalItem* m_term;
    QStringList m_lines;
    int m_pos = 0;
    QElapsedTimer m_clock;
};

int main(int argc, char** argv) {
    QGuiApplication app(argc, argv);
    app.setDesktopFileName(QStringLiteral("cortland"));

    QCommandLineParser parser;
    parser.addHelpOption();
    QCommandLineOption execOpt("exec", "Run COMMAND (via /bin/sh -c) instead of the shell.", "command");
    QCommandLineOption scriptOpt("script", "Drive the window with a test script.", "file");
    parser.addOptions({execOpt, scriptOpt});
    parser.process(app);

    qmlRegisterType<TerminalItem>("Cortland.Proto", 1, 0, "TerminalItem");
    ProtoSettings settings;
    settings.command = parser.value(execOpt);
    settings.scripted = parser.isSet(scriptOpt);

    QQmlApplicationEngine engine;
    engine.rootContext()->setContextProperty("proto", &settings);
    engine.load(QUrl(QStringLiteral("qrc:/Main.qml")));
    if (engine.rootObjects().isEmpty()) return 1;

    auto* win = qobject_cast<QQuickWindow*>(engine.rootObjects().first());
    auto* term = win->findChild<TerminalItem*>("terminal");
    if (settings.scripted) {
        QFile f(parser.value(scriptOpt));
        if (!f.open(QIODevice::ReadOnly)) qFatal("cannot read script");
        new ScriptRunner(win, term, QString::fromUtf8(f.readAll()).split('\n'));
    }
    return app.exec();
}

#include "main.moc"
