// Cortland: a terminal built for AI agents.

#include <QCommandLineParser>
#include <QFile>
#include <QGuiApplication>
#include <QIcon>
#include <QLoggingCategory>
#include <QQmlApplicationEngine>
#include <QQmlContext>
#include <QQuickStyle>
#include <QQuickWindow>
#include <QUrl>
#include <QtQml>

#include "agentinstaller.h"
#include "automation.h"
#include "config.h"
#include "ipcserver.h"
#include "notifier.h"
#include "panelayout.h"
#include "scriptrunner.h"
#include "sessionstore.h"
#include "shellintegration.h"
#include "terminalview.h"
#include "theme.h"
#include "translator.h"

int main(int argc, char* argv[]) {
    // GTK's accessibility bridge, loaded with the desktop's platform theme,
    // warns on every launch when no accessibility bus is running. Off while Qt
    // starts, then removed again so pane shells inherit a normal environment.
    const bool hadNoAtBridge = qEnvironmentVariableIsSet("NO_AT_BRIDGE");
    if (!hadNoAtBridge) qputenv("NO_AT_BRIDGE", "1");
    QGuiApplication app(argc, argv);
    if (!hadNoAtBridge) qunsetenv("NO_AT_BRIDGE");
    // The portal refuses a second app-ID registration for this connection;
    // nothing depends on it, so the warning is just noise.
    QLoggingCategory::setFilterRules(QStringLiteral("qt.qpa.services.warning=false"));
    app.setApplicationName("cortland");
    app.setApplicationVersion("0.1.0");

    // Matches the window to cortland.desktop, so the compositor (Wayland
    // app_id) and the launcher pick up the installed icon.
    app.setDesktopFileName("cortland");
    app.setWindowIcon(QIcon::fromTheme("cortland"));

    QQuickStyle::setStyle("Material");

    QCommandLineParser parser;
    parser.setApplicationDescription("A terminal built for AI agents.");
    parser.addHelpOption();
    parser.addVersionOption();
    QCommandLineOption execOpt({"e", "exec"}, "Run COMMAND in the first pane instead of the shell.", "command");
    QCommandLineOption dirOpt({"d", "working-directory"}, "Start the first pane in DIR.", "dir");
    QCommandLineOption scriptOpt("script", "Drive the window with a test script (developer option).", "file");
    QCommandLineOption hooksOpt("install-agent-hooks",
                                "Install Cortland's hooks for each agent CLI found (claude, codex, pi), then exit.");
    parser.addOptions({execOpt, dirOpt, scriptOpt, hooksOpt});

    // `cortland -e prog arg1 -x arg2`, as xdg-terminal-exec calls it:
    // everything after -e is the command, never Cortland's own options, so
    // split the arguments there before parsing.
    QStringList ours = app.arguments();
    QStringList commandParts;
    for (int i = 1; i < ours.size(); ++i) {
        if (ours[i] == "-e" || ours[i] == "--exec") {
            commandParts = ours.mid(i + 1);
            ours = ours.mid(0, i);
            break;
        }
    }
    parser.process(ours);
    QString command;
    if (commandParts.size() == 1) {
        command = commandParts.first();  // one string: a shell command line
    } else {
        for (QString& part : commandParts) part = "'" + part.replace("'", "'\\''") + "'";
        command = commandParts.join(' ');
    }
    if (command.isEmpty() && parser.isSet(execOpt)) command = parser.value(execOpt);  // --exec=CMD

    AgentInstaller agentInstaller;
    if (parser.isSet(hooksOpt)) {
        int failures = 0;
        for (const QString agent : {QStringLiteral("claude"), QStringLiteral("codex"), QStringLiteral("pi")}) {
            if (!agentInstaller.detected(agent)) {
                printf("%s: not detected, skipped\n", qPrintable(agent));
                continue;
            }
            const bool ok = agentInstaller.install(agent);
            printf("%s: %s\n", qPrintable(agent), ok ? "installed" : qPrintable(agentInstaller.lastError()));
            if (!ok) ++failures;
        }
        return failures ? 1 : 0;
    }
    // At launch, bring existing integrations up to this build (never create one).
    if (!parser.isSet(scriptOpt)) agentInstaller.refresh();

    // Installed before anything is translated, and every qsTr() binding is
    // re-evaluated when the Omarchy language changes.
    Translator translator;
    app.installTranslator(&translator);

    Theme theme;
    shellintegration::install();
    // Tests point these at temporary files so they never touch the real ones.
    Config config(qEnvironmentVariable("CORTLAND_CONFIG_FILE"));
    PaneLayout paneLayout;
    SessionStore session(qEnvironmentVariable("CORTLAND_SESSION_FILE"));

    // The control socket. CORTLAND_SOCKET_PATH (normally only read by
    // clients) moves it too, so a test instance never takes over the real one.
    Automation automation;
    IpcServer server(qEnvironmentVariable("CORTLAND_SOCKET_PATH"));
    Automation::setSocketPath(server.path());
    QObject::connect(&server, &IpcServer::request, &automation, &Automation::handle);
    server.listen();
    auto applyRates = [&] { automation.setRateOverrides(config.value("telemetry", "rates").toMap()); };
    QObject::connect(&config, &Config::changed, &automation, applyRates);
    applyRates();
    Notifier notifier(&automation, &config);
    qmlRegisterType<TerminalView>("Cortland", 1, 0, "TerminalView");
    qmlRegisterUncreatableType<Theme>("Cortland", 1, 0, "Theme", "Theme is provided by the app");

    QVariantMap launch;
    launch["command"] = command;
    launch["directory"] = parser.value(dirOpt);
    launch["scripted"] = parser.isSet(scriptOpt);
    // A scripted run saves and restores sessions only when given its own file.
    launch["sessionTest"] = qEnvironmentVariableIsSet("CORTLAND_SESSION_FILE");

    QQmlApplicationEngine engine;
    QObject::connect(&translator, &Translator::changed, &engine, &QQmlEngine::retranslate);
    engine.rootContext()->setContextProperty("translator", &translator);
    engine.rootContext()->setContextProperty("appTheme", &theme);
    engine.rootContext()->setContextProperty("config", &config);
    engine.rootContext()->setContextProperty("paneLayout", &paneLayout);
    engine.rootContext()->setContextProperty("session", &session);
    engine.rootContext()->setContextProperty("automation", &automation);
    engine.rootContext()->setContextProperty("notifier", &notifier);
    engine.rootContext()->setContextProperty("agentInstaller", &agentInstaller);
    engine.rootContext()->setContextProperty("launch", launch);
    engine.load(QUrl("qrc:/Main.qml"));
    if (engine.rootObjects().isEmpty())
        return 1;

    if (parser.isSet(scriptOpt)) {
        QFile f(parser.value(scriptOpt));
        if (!f.open(QIODevice::ReadOnly)) qFatal("cannot read script %s", qPrintable(f.fileName()));
        auto* window = qobject_cast<QQuickWindow*>(engine.rootObjects().first());
        new ScriptRunner(window, QString::fromUtf8(f.readAll()).split('\n'));
    }
    return app.exec();
}
