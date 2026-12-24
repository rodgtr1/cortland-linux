#pragma once

#include "proof.h"

#include <QElapsedTimer>
#include <QDir>
#include <QHash>
#include <QJsonObject>
#include <QList>
#include <QObject>
#include <QPointer>
#include <QProcess>
#include <QProcessEnvironment>
#include <QString>
#include <QStringList>
#include <QTimer>
#include <QUrl>

#include <functional>
#include <memory>

class QNetworkAccessManager;
class QNetworkReply;
class QSocketNotifier;
class QTemporaryDir;

// Screenshots for websites (proof.h, a "screenshot" part's `steps`): the
// site's server and the browser, kept apart from the card. Cortland starts
// the project's `[proof] serve` command in the agent's checkout, waits until
// `[proof] url` answers, drives a headless Chromium-family browser through
// the steps over the Chrome DevTools Protocol, then stops the browser, the
// server and everything they started.
//
// Processes: each runs in its own process group, which is killed whole when
// it's stopped, when the step that needed it fails, and when its owner goes
// away; the direct child also dies with Cortland (PR_SET_PDEATHSIG). Each
// group is written down in a registry folder while it runs, so one left
// behind by a Cortland that was killed outright is found and killed the next
// time (sweepOrphans).
//
// The browser is driven over a pipe (--remote-debugging-pipe), so no port
// is opened and nothing else can reach it. Only Chromium-family browsers:
// Chrome, Chromium, Brave and Edge.
namespace proofsite {

// --- the browser -------------------------------------------------------------------

// The executables looked for on PATH, in order.
const QStringList& browserNames();
// An installed Chromium-family browser: CORTLAND_PROOF_BROWSER in `env` when
// set (a path or a name on PATH; "none" for no browser, for tests), else the
// first of browserNames() on env's PATH. Empty when there's none.
QString findBrowser(const QProcessEnvironment& env);

// --- where a step goes -------------------------------------------------------------

// `path` (an "open" step's) on the site at `base`; invalid when it would
// leave the site (another scheme, host or port).
QUrl siteUrl(const QUrl& base, const QString& path);

// --- processes ---------------------------------------------------------------------

// Where running groups are written down: $XDG_RUNTIME_DIR/cortland/proof-procs
// (/tmp/cortland-<uid>/proof-procs without it).
QString registryDirectory();
// Kills the groups in `dir` whose owner (the Cortland that started them) is
// gone, and forgets them; and removes the browser profile folders in
// `profiles` whose Cortland is gone. Returns how many groups it killed.
int sweepOrphans(const QString& dir = registryDirectory(), const QString& profiles = QDir::tempPath());
// The start of this Cortland's browser profile folders' names:
// "cortland-browser-<pid>-<its start time>-", so sweepOrphans can tell
// whose a folder is.
QString profilePrefix();

// A program in its own process group. stop() (and the destructor) kill the
// whole group.
class Group : public QObject {
    Q_OBJECT
public:
    explicit Group(QObject* parent = nullptr);
    ~Group() override;
    // `setup` runs in the child before exec (async-signal-safe calls only).
    void start(const QString& program, const QStringList& args, const QString& workDir,
               const QProcessEnvironment& env, std::function<void()> setup = {},
               const QString& registry = registryDirectory());
    // SIGTERM to the group, SIGKILL a moment later; the destructor kills at once.
    void stop();
    bool running() const { return m_process && m_process->state() != QProcess::NotRunning; }
    qint64 pgid() const { return m_pgid; }
    // Each piece of what it prints as it comes, when set.
    std::function<void(const QByteArray&)> printed;
    // The last lines it printed (stdout and stderr), for an error.
    QString outputTail(int lines = 12) const;

signals:
    void started();
    // It ended on its own (not by stop()): its exit code, -1 when killed or
    // it couldn't start (`error` says why).
    void exited(int exitCode, const QString& error);

private:
    void forget();
    void take(const QByteArray& more);
    QPointer<QProcess> m_process;
    qint64 m_pgid = 0;
    QString m_record;  // its registry file
    QByteArray m_output;
    bool m_stopping = false;
};

// --- waiting for the site ----------------------------------------------------------

// Asks `url` until it answers with any HTTP response (an error page counts:
// the server is up), every `intervalMs`, for at most `timeoutMs`. A
// `timeoutMs` of 0 asks once. Proxies are never used.
class ReadyWait : public QObject {
    Q_OBJECT
public:
    explicit ReadyWait(QObject* parent = nullptr);
    ~ReadyWait() override;
    void start(const QUrl& url, int timeoutMs, int intervalMs = 250);
    void stop();

signals:
    void answered(int httpStatus);
    // It never answered; what the last try said.
    void timedOut(const QString& lastError);

private:
    void attempt();
    QNetworkAccessManager* m_net = nullptr;
    QPointer<QNetworkReply> m_reply;
    QTimer m_retry;
    QElapsedTimer m_clock;
    QUrl m_url;
    int m_timeoutMs = 0;
    int m_intervalMs = 250;
    QString m_lastError;
    bool m_active = false;
};

// --- the server --------------------------------------------------------------------

struct ServeOptions {
    QString program;  // "sh", or bwrap
    QStringList args; // {"-c", serve}, or bwrap's
    QString workDir;
    QProcessEnvironment env;
    QUrl url;
    int readyTimeoutSeconds = proof::kDefaultServeTimeout;
    QString registry = registryDirectory();
    QString log{};  // everything it prints goes here too (OutputFile); empty: nowhere
};

// The site's server: started, then waited for until `url` answers. If
// something already answers there before it starts, it isn't started at all
// (that would be some other checkout's site): failed says so.
class Server : public QObject {
    Q_OBJECT
public:
    explicit Server(QObject* parent = nullptr);
    ~Server() override;
    void start(const ServeOptions& options);
    void stop();
    bool isReady() const { return m_ready; }
    bool running() const { return m_group && m_group->running(); }
    QUrl url() const { return m_options.url; }

signals:
    void ready();
    void failed(const QString& why);
    // It stopped on its own after it was ready.
    void ended(const QString& why);

private:
    void launch();
    void fail(const QString& why);
    ServeOptions m_options;
    std::unique_ptr<Group> m_group;
    std::unique_ptr<ReadyWait> m_wait;
    bool m_ready = false;
    bool m_done = false;
};

// --- the browser, over the DevTools protocol -----------------------------------------

// A headless browser with one page, driven over --remote-debugging-pipe.
class Browser : public QObject {
    Q_OBJECT
public:
    using Reply = std::function<void(const QJsonObject& result, const QString& error)>;
    explicit Browser(QObject* parent = nullptr);
    ~Browser() override;
    // Starts `path` with a fresh profile in `profileDir` and opens a page;
    // ready or failed follows. The page is `width` × `height`.
    void start(const QString& path, const QString& profileDir, const QProcessEnvironment& env,
               int width = 1280, int height = 800, const QString& registry = registryDirectory());
    void stop();
    // It has stopped or failed: nothing more will be answered.
    bool stopped() const { return m_done; }
    // A command to the page (Page.navigate, Runtime.evaluate, …).
    void call(const QString& method, const QJsonObject& params, Reply reply);
    // Runtime.evaluate of `expression`, its value back (or the exception).
    void evaluate(const QString& expression, std::function<void(const QJsonValue& value, const QString& error)> done);

signals:
    void ready();
    void failed(const QString& why);
    // An event from the page.
    void pageEvent(const QString& method, const QJsonObject& params);

private:
    void send(const QString& method, const QJsonObject& params, const QString& session, Reply reply);
    // Writes what's waiting in m_outbox, as much as its side takes now; the
    // rest when it has read some (m_writeNotifier).
    void flush();
    void readMore();
    void received(const QByteArray& message);
    void fail(const QString& why);
    void closePipes();

    std::unique_ptr<Group> m_group;
    int m_toBrowser = -1;    // we write commands here
    int m_fromBrowser = -1;  // and read replies here
    int m_childIn = -1;      // the browser's ends, closed here once it's started
    int m_childOut = -1;
    QSocketNotifier* m_notifier = nullptr;
    QSocketNotifier* m_writeNotifier = nullptr;
    QByteArray m_outbox;      // commands not yet written
    qsizetype m_outSent = 0;  // how much of m_outbox has been
    QByteArray m_buffer;
    int m_nextId = 1;
    QHash<int, Reply> m_pending;
    QString m_session;  // the page's
    QTimer m_startTimer;
    bool m_ready = false;
    bool m_done = false;
};

// --- running the steps ---------------------------------------------------------------

constexpr int kShotTimeoutMs = 15000;

// Runs each part's steps on an open browser, saving screenshots under
// `outDir`. finished gives one Ran per part: "passed" with its shots;
// "failed" at the first step that didn't work or whose expected result
// didn't hold (failedStep, note), with a screenshot of the page as it was
// then. Whether a passed part is verified is proof::evidence's to say.
class Capture : public QObject {
    Q_OBJECT
public:
    Capture(Browser* browser, const QUrl& base, const QString& outDir, QObject* parent = nullptr);
    void run(const QList<QList<proof::Step>>& parts);
    // How long one step may take (tests shorten it).
    int stepTimeoutMs = proof::kStepTimeoutMs;
    // How long a screenshot may take; a page that doesn't give one by then
    // ends the run (abort).
    int shotTimeoutMs = kShotTimeoutMs;
    // Ends the run now: the part that's running fails with `why`, the parts
    // after it don't run, and finished follows (once).
    void abort(const QString& why);

signals:
    void finished(const QList<proof::Ran>& results);

private:
    void nextPart();
    void nextStep();
    // Starts a step's clock, and the watchdog that ends it however it goes.
    void arm();
    void stepDone(const QString& error);
    void open(const proof::Step& step);
    void click(const proof::Step& step);
    void type(const proof::Step& step);
    void wait(const proof::Step& step);
    // Reloads the page and waits until the new one has loaded.
    void reload();
    // "expect" and "gone": polls the page until what the step expects holds,
    // or its time is up (then it fails, saying what the page showed).
    void check(const proof::Step& step);
    void shot(const QString& label, bool failure, std::function<void(const QString& error)> done);
    // Polls for a visible match of `selector` until the step's time is up:
    // its centre, or an error.
    void locate(const QString& selector, bool focus, std::function<void(double x, double y, const QString& error)> done);
    void settle(std::function<void(const QString& error)> done);
    // After "open" or "reload": the step fails when the document that loaded
    // answered with an HTTP error (an error page is no page to check).
    void checkStatus(std::function<void(const QString& error)> done);
    bool browserGone() const { return !m_browser || m_browser->stopped(); }

    QPointer<Browser> m_browser;
    QUrl m_base;
    QString m_outDir;
    QList<QList<proof::Step>> m_parts;
    QList<proof::Ran> m_results;
    int m_part = -1;
    int m_step = -1;
    int m_shotCount = 0;
    QElapsedTimer m_stepClock;
    QElapsedTimer m_partClock;
    QStringList m_pageErrors;
    quint64 m_generation = 0;  // bumps per step, so late replies are dropped
    quint64 m_shotSeq = 0;
    quint64 m_shotWaiting = 0;  // the screenshot being waited for (0: none)
    bool m_finished = false;
};

// --- all of it -------------------------------------------------------------------------

struct ShootOptions {
    ServeOptions serve;
    QString browser;  // findBrowser(); empty: none, and nothing starts
    QString outDir;   // where the screenshots go (made if needed)
    int stepTimeoutMs = proof::kStepTimeoutMs;
    int shotTimeoutMs = kShotTimeoutMs;
};

// Starts the server, then the browser, runs the parts' steps, stops both,
// and gives one Ran per part. Destroying it stops everything at once.
class Shoot : public QObject {
    Q_OBJECT
public:
    explicit Shoot(QObject* parent = nullptr);
    ~Shoot() override;
    void start(const ShootOptions& options, const QList<QList<proof::Step>>& parts);

signals:
    void finished(const QList<proof::Ran>& results);

private:
    void finish(const QList<proof::Ran>& results);
    void failAll(const QString& why);
    ShootOptions m_options;
    QList<QList<proof::Step>> m_parts;
    std::unique_ptr<Server> m_server;
    std::unique_ptr<Browser> m_browser;
    std::unique_ptr<Capture> m_capture;
    std::unique_ptr<QTemporaryDir> m_profile;  // the browser's, gone with it
    bool m_done = false;
};

// Removes screenshot folders under `dir` older than `days`.
void pruneShots(const QString& dir, int days = 14);

}  // namespace proofsite
