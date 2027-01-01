// The queue panel's buttons against a slow, silent or failing cortlandd: the
// real QueueView.qml and QueueModel, over a control socket whose replies this
// test holds back. cortlandd, origin and GitHub are all fake here: nothing is
// pushed. CORTLAND_QUEUE_UI_SHOTS names a folder for screenshots.
#include "config.h"
#include "ipcserver.h"
#include "markdowntext.h"
#include "queue.h"
#include "queuecandidate.h"
#include "queuererun.h"
#include "queuemodel.h"
#include "queuepictures.h"
#include "queuetimeline.h"
#include "queueverification.h"
#include "theme.h"

#include <QAccessible>
#include <QDateTime>
#include <QDesktopServices>
#include <QElapsedTimer>
#include <QImage>
#include <QImageReader>
#include <QPainter>
#include <QQmlContext>
#include <QQmlPropertyMap>
#include <QQuickItem>
#include <QQuickView>
#include <QRegularExpression>
#include <QTextLayout>
#include <QtQuickTest/quicktest.h>
#include <QtTest>

class UrlCatcher : public QObject {
    Q_OBJECT
public:
    QStringList urls;
public slots:
    void open(const QUrl& url) { urls << url.toString(); }
};

// What the panel asks its window for: a new agent tab, {directory, argv,
// title}, or a pane to go to.
class WindowAsks : public QObject {
    Q_OBJECT
public:
    QList<QVariantList> agents;
    QStringList wentTo;
public slots:
    void agent(const QString& directory, const QVariant& argv, const QString& title) {
        agents << QVariantList{directory, argv.toList(), title};
    }
    void pane(const QString& id) { wentTo << id; }
};

class FakeDesktop : public QObject {
    Q_OBJECT
public:
    QString copied;
    Q_INVOKABLE void copyText(const QString& text) { copied = text; }
};

// cortlandd as the panel sees it: the queue it would list, each action
// recorded, and each reply sent when (and if) the test says.
class FakeDaemon : public QObject {
    Q_OBJECT
public:
    using Reply = QPointer<IpcConnection>;
    explicit FakeDaemon(const QString& dir) : root(dir), m_server(dir + "/cortland.sock") {
        connect(&m_server, &IpcServer::request, this, &FakeDaemon::onRequest);
    }
    bool listen() { return m_server.listen(); }
    QString path() const { return m_server.path(); }

    QString root;
    QHash<QString, QString> state;    // item → its state, where it isn't "draft"
    QHash<QString, QJsonObject> integ;  // unit → what its integration view says over "not_published"
    QHash<QString, QJsonObject> ready;  // unit → what its card says over the plain one
    QHash<QString, QJsonObject> extra;  // item → what it says besides
    QString older;                    // the item an older cortlandd would list: no `verification`
    QHash<QString, QJsonObject> lastChecks;  // item → its checks' last attempt
    QHash<QString, QString> baseCommit;  // item → the commit it was branched from
    QStringList units{"sone1"};       // the stacks with a card
    // A loose item and its fixes, its card and view as cortlandd makes them
    // (looseReady, integration), and origin's head of its PR #83.
    QList<queue::Item> loose;
    QString remoteHead;
    QString looseWaits;               // what its PR's base waits for; empty: it goes onto main
    bool gh = true;
    int listMs = 0;                   // how long queue_list takes
    bool remoteAnswers = true;        // queue_list with refresh is answered
    bool remoteHeld = false;          // … but only once the test says (releaseRemote)
    int listsShown = 0, remoteAsked = 0;
    // The actions asked for, and their connections, unanswered.
    QList<QJsonObject> asked;
    QList<Reply> waiting;

    int count(const QString& action, const QString& id = {}) const {
        int n = 0;
        for (const QJsonObject& r : asked)
            if (r["action"].toString() == action && (id.isEmpty() || r["id"].toString() == id)) ++n;
        return n;
    }
    void ok(int i, const QJsonObject& result = {}) { send(i, {{"ok", true}, {"result", result}}); }
    void fail(int i, const QString& error) { send(i, {{"ok", false}, {"error", error}}); }
    void releaseRemote() {
        remoteHeld = false;
        for (const Reply& c : std::exchange(m_remote, {}))
            if (c) c->reply(list());
    }
    void changed() { QueueEvents::instance()->notify(root); }

private:
    void send(int i, const QJsonObject& o) {
        if (waiting.value(i)) waiting[i]->reply(o);
    }
    QJsonObject item(const QString& id, const QString& stack, bool whole = false) const {
        QJsonObject o{{"id", id}, {"title", "Item " + id}, {"state", state.value(id, "draft")}};
        if (!stack.isEmpty()) o["stack"] = stack;
        if (baseCommit.contains(id)) o["base_commit"] = baseCommit[id];
        const QJsonObject more = extra.value(id);
        for (auto i = more.begin(); i != more.end(); ++i) o[i.key()] = i.value();
        // As cortlandd says it: the list's without what it would have to read.
        if (id != older) o["verification"] = queue::verification(o, lastChecks.value(id), "suggest", whole);
        if (id != older) {
            const QJsonArray files = o["evidence"].toArray();
            const int pictures = int(std::count_if(files.begin(), files.end(), [](const QJsonValue& f) { return f.toObject()["kind"] == "image"; }));
            if (const QJsonObject ask = queue::reviewAsk(o, o["reviews"].toArray(), pictures); !ask.isEmpty()) o["ask"] = ask;
        }
        if (!whole)
            for (const char* k : {"report", "reviews", "evidence", "checks_results", "check_attempts", "spec"}) o.remove(QLatin1String(k));
        return o;
    }
    QJsonObject looseView() const {
        queue::IntegrationFacts f;
        f.defaultBranch = "main";
        if (looseWaits.isEmpty()) f.onto.onto = "main";
        else f.onto.waits = looseWaits;
        f.now = QDateTime::currentMSecsSinceEpoch();
        f.targetLocal = QString(40, '0');
        // Each commit holds those before it: 000…, aaa…, bbb…
        f.contains = [](const QString& a, const QString& b) -> std::optional<bool> { return a <= b; };
        f.heads.asked = f.heads.ok = true;
        f.heads.at = f.now;
        f.heads.heads = {{"main", f.targetLocal}, {loose[0].prBranch, remoteHead}};
        if (!loose[0].prUrl.isEmpty()) {
            f.pr.asked = f.pr.ok = true;
            f.pr.at = f.now;
            f.pr.url = loose[0].prUrl;
            f.pr.number = queue::prNumber(f.pr.url);
            f.pr.state = "OPEN";
            f.pr.headRefName = loose[0].prBranch;
            f.pr.headRefOid = remoteHead;
            f.pr.baseRefName = "main";
        }
        return queue::integration(*queue::looseUnit(loose[0], loose, "main"), loose, f);
    }
    QJsonObject list() {
        QJsonArray items{item("qdon1", "strak"), item("qdra1", "strak"), item("qdra2", "strak"), item("qlos1", {}), item("qrev1", {})};
        QJsonArray stacks{QJsonObject{{"id", "strak"}, {"title", "A track"}, {"items", QJsonArray{"qdon1", "qdra1", "qdra2"}}}};
        for (const QString& u : units) {
            const QString q = "q" + u.mid(1);
            QJsonObject it = item(q, u);
            it["state"] = "done";
            items << it;
            // Its age makes every answer differ, as cortlandd's do.
            QJsonObject v{{"unit", u}, {"kind", "stack"}, {"title", "Stack " + u}, {"status", "not_published"},
                          {"next_action", "open_pr"}, {"accepted", QJsonObject{{"commit", "f00dfeed"}}},
                          {"base", QJsonObject{{"onto", "main"}}}, {"evidence", QJsonObject{{"age_secs", ++m_age}}}};
            const QJsonObject more = integ.value(u);
            for (auto i = more.begin(); i != more.end(); ++i) v[i.key()] = i.value();
            QJsonObject card{{"branch", "queue/" + q}, {"base", "main"}, {"exists", true}};
            const QJsonObject says = ready.value(u);
            for (auto i = says.begin(); i != says.end(); ++i) card[i.key()] = i.value();
            stacks << QJsonObject{{"id", u}, {"title", "Stack " + u}, {"items", QJsonArray{q}}, {"integration", v}, {"ready", card}};
        }
        for (const queue::Item& it : std::as_const(loose)) items << queue::toJson(it);
        if (!loose.isEmpty()) {
            const queue::StackReady r = queue::looseReady(loose[0], loose, "main");
            QJsonObject card = queue::stackReadyJson(r, loose);
            QJsonObject only = card["phases"].toArray()[0].toObject();
            only["label"] = loose[0].title;
            card["phases"] = QJsonArray{only};
            stacks << QJsonObject{{"id", loose[0].id}, {"title", loose[0].title}, {"items", QJsonArray{loose[0].id}}, {"loose", true},
                                  {"integration", looseView()}, {r.ready ? "ready" : "held", card}};
        }
        return {{"ok", true},
                {"result", QJsonObject{{"root", root}, {"default_branch", "main"}, {"items", items}, {"stacks", stacks}}}};
    }
    void onRequest(IpcConnection* c, const QByteArray& line) {
        const QJsonObject r = QJsonDocument::fromJson(line).object();
        const QString action = r["action"].toString();
        if (action == "queue_list") {
            if (r["refresh"].toBool()) {
                ++remoteAsked;
                if (remoteHeld) m_remote << Reply(c);
                else if (remoteAnswers) c->reply(list());
                return;
            }
            const QJsonObject answer = list();  // as the queue is when asked
            QTimer::singleShot(listMs, this, [this, p = Reply(c), answer] {
                if (p) p->reply(answer);
                ++listsShown;
            });
            return;
        }
        if (action == "queue_status")
            return c->reply({{"ok", true}, {"result", QJsonObject{{"running", true}, {"gh", gh}, {"has_checks", true}}}});
        if (action == "queue_show") {
            const QString id = r["id"].toString();
            QJsonObject o = item(id, {}, true);
            for (const queue::Item& it : std::as_const(loose))
                if (it.id == id) {
                    o = queue::toJson(it);
                    o["integration"] = looseView();
                }
            for (const QString& u : std::as_const(units))
                if (id == "q" + u.mid(1))
                    for (const QJsonValue& s : list()["result"].toObject()["stacks"].toArray())
                        if (s.toObject()["id"].toString() == u) o["integration"] = s.toObject()["integration"];
            return c->reply({{"ok", true}, {"result", QJsonObject{{"item", o}}}});
        }
        asked << r;
        waiting << Reply(c);
    }

    IpcServer m_server;
    QList<Reply> m_remote;
    int m_age = 0;
};

// The risky change alarm with nothing to warn about.
class NoRisks : public QObject {
    Q_OBJECT
    Q_PROPERTY(int revision READ revision CONSTANT)
public:
    int revision() const { return 0; }
    Q_INVOKABLE QVariantList warnings(const QString&) const { return {}; }
};

// The panel in a window over a FakeDaemon.
struct Panel {
    NoRisks risks;
    QTemporaryDir dir, themeDir;
    FakeDaemon daemon{dir.path()};
    Theme theme{themeDir.path()};
    FakeDesktop desktop;
    QQmlPropertyMap config;
    UrlCatcher urls;
    WindowAsks asks;
    QList<QVariantList>& agents = asks.agents;
    QStringList& wentTo = asks.wentTo;
    QQuickView window;
    QQuickItem* view = nullptr;

    void open(int width = 1000, int height = 1400) {
        QVERIFY(daemon.listen());
        daemon.state["qdon1"] = "done";
        daemon.state["qrev1"] = "review";
        QueueModel::setSocketPath(daemon.path());
        QDesktopServices::setUrlHandler("https", &urls, "open");
        config.insert("fontFamily", QString());
        config.insert("sidebarTextScale", 1.0);
        config.insert("queueEnabled", true);
        config.insert("queueMaxRunning", 2);
        config.insert("queueRetainDays", 14);
        window.engine()->addImageProvider(QueuePictures::kName, new QueuePictures);
        window.rootContext()->setContextProperty("appTheme", &theme);
        window.rootContext()->setContextProperty("config", &config);
        window.rootContext()->setContextProperty("desktop", &desktop);
        window.rootContext()->setContextProperty("riskCenter", &risks);
        window.setResizeMode(QQuickView::SizeRootObjectToView);
        window.resize(width, height);
        window.setSource(QUrl("qrc:/QueueView.qml"));
        view = window.rootObject();
        QVERIFY(view);
        view->setProperty("directory", daemon.root);
        QVERIFY(QObject::connect(view, SIGNAL(openAgent(QString,QVariant,QString)), &asks, SLOT(agent(QString,QVariant,QString))));
        QVERIFY(QObject::connect(view, SIGNAL(goToPane(QString)), &asks, SLOT(pane(QString))));
        window.show();
        QVERIFY(QTest::qWaitForWindowExposed(&window));
        QTRY_VERIFY(find("queueReady:qlos1"));
        settle();
    }
    ~Panel() {
        QDesktopServices::unsetUrlHandler("https");
        QueueModel::setSocketPath({});
        QueueModel::setReplyTimeoutForTest(60000);
    }
    QueueModel* model() { return view->property("model").value<QueueModel*>(); }
    // Nothing at work, and the last answer laid out.
    void settle(int line = __builtin_LINE()) {
        QTest::qWait(200);
        QTRY_VERIFY2(!model()->loading(), qPrintable(QString("settle from line %1").arg(line)));
        QVERIFY(QQuickTest::qWaitForPolish(&window));
    }
    // Afresh each time: a refresh makes the cards anew.
    QQuickItem* find(const QString& name, QQuickItem* in = nullptr) {
        if (!in) in = view;
        if (in->objectName() == name) return in;
        for (QQuickItem* c : in->childItems())
            if (QQuickItem* hit = find(name, c)) return hit;
        return nullptr;
    }
    bool shown(const QString& name) {
        QQuickItem* i = find(name);
        return i && i->isVisible();
    }
    bool enabled(const QString& name) {
        QQuickItem* i = find(name);
        return i && i->isVisible() && i->isEnabled() && !i->property("pending").toBool();
    }
    QString text(const QString& name) {
        QQuickItem* i = find(name);
        return i && i->isVisible() ? i->property("text").toString() : QString();
    }
    QString notice() { return view->property("notice").toString(); }
    QPoint at(const QString& name) {
        QQuickTest::qWaitForPolish(&window);
        QQuickItem* i = find(name);
        return i ? i->mapToScene(QPointF(i->width() / 2, i->height() / 2)).toPoint() : QPoint(-1, -1);
    }
    void tap(const QString& name) { QTest::mouseClick(&window, Qt::LeftButton, {}, at(name)); }
    void type(const char* text) {
        for (; *text; ++text) QTest::keyClick(&window, *text);
    }
    void shot(const QString& name) {
        const QString to = qEnvironmentVariable("CORTLAND_QUEUE_UI_SHOTS");
        if (to.isEmpty()) return;
        QTest::qWait(250);
        QVERIFY(window.grabWindow().save(to + "/" + name + ".png"));
    }
};

// A made-up timeline (queue_show's `timeline`) in an item's drawer.
namespace TimelineSteps {
QJsonObject step(const char* state, const char* text, int minutes = -1, QJsonObject more = {}) {
    more["key"] = QString("%1:%2").arg(QLatin1String(text)).arg(minutes);
    more["state"] = QLatin1String(state);
    more["text"] = QLatin1String(text);
    if (minutes >= 0) more["ms"] = minutes * 60000;
    return more;
}
QJsonObject now(const char* text, int minutesAgo) {
    return step("now", text, -1, {{"since", QDateTime::currentDateTimeUtc().addSecs(-60 * minutesAgo - 5).toString(Qt::ISODateWithMs)}});
}
void show(Panel& p, const char* state, const QList<QJsonObject>& steps, const QString& id = "qlos1") {
    QJsonArray all;
    for (const QJsonObject& s : steps) all << s;
    p.daemon.state[id] = QLatin1String(state);
    p.daemon.extra[id] = QJsonObject{{"title", "Say when the checks run"}, {"timeline", QJsonObject{{"steps", all}}}};
    p.daemon.changed();
    QMetaObject::invokeMethod(p.view, "select", Q_ARG(QVariant, id));
    QTRY_VERIFY(p.view->property("drawerOpen").toBool());
    p.settle();
}
}  // namespace TimelineSteps

// One finished item and one finished stack on every surface that says how
// work was verified (docs/queue.md, "How it was verified"), and what each of
// those surfaces takes up: its height, and the words on it.
namespace Verified {
const QString kModel = "gemini-4-neon-medium";
const QString kHead = "5fb73d5c0a1b2c3d4e5f60718293a4b5c6d7e8f9";
const QString kSignoff =
    "Accepted. Each step now says how long it took, and the running one counts up from its own start. I read the diff "
    "against the spec, ran the suites it names on the branch, and tried the drawer at both widths. The times add up to "
    "the item's own, also over a restart. The fold keeps its place when the item changes. No tests were removed or "
    "skipped. One small thing for later, not worth a round: the tooltip repeats the step's name.";
const QString kReport =
    "Done, and committed. Every step in the drawer now says how long it took.\n\n- The running step counts up.\n"
    "- Earlier rounds fold into one row.\n\nChecks pass, and both files are in the evidence folder.";

// Words as they're drawn: of a text cut short, only what its lines hold.
int wordsIn(QQuickItem* text) {
    static const QRegularExpression markup("<[^>]*>"), space("\\s+");
    QString all = text->property("text").toString();
    if (text->property("textFormat").toInt() != Qt::PlainText) all.remove(markup);
    if (text->property("truncated").toBool()) {
        QTextLayout layout(QString(all).replace('\n', QChar::LineSeparator), text->property("font").value<QFont>());
        layout.beginLayout();
        int end = 0;
        for (int i = 0; i < text->property("lineCount").toInt(); ++i) {
            QTextLine line = layout.createLine();
            if (!line.isValid()) break;
            line.setLineWidth(text->width());
            end = line.textStart() + line.textLength();
        }
        layout.endLayout();
        all = all.left(end);
    }
    int n = 0;
    for (const QString& w : all.split(space, Qt::SkipEmptyParts))
        if (std::any_of(w.cbegin(), w.cend(), [](QChar c) { return c.isLetterOrNumber(); })) ++n;
    return n;
}
// The words shown in `in`, and the bottom of its lowest one, from its top.
void measure(QQuickItem* in, QQuickItem* top, int& words, qreal& bottom) {
    if (!in->isVisible() || in->opacity() == 0) return;
    if ((in->inherits("QQuickText") || in->inherits("QQuickTextEdit")) && !in->property("text").toString().isEmpty()) {
        words += wordsIn(in);
        bottom = std::max(bottom, in->mapToItem(top, QPointF(0, in->height())).y());
    }
    for (QQuickItem* c : in->childItems()) measure(c, top, words, bottom);
}

// The item, in review with its checks passed and its agent review in.
QJsonObject item() {
    return {{"title", "Phase 2: Say how long each step took"}, {"checks", "pass"}, {"verdict", "accept"},
            {"verdict_label", "approved"}, {"verdict_text", kSignoff}, {"review_model", kModel}, {"review_round", 1},
            {"review_head", kHead}, {"diff", "+412 \u221238"}, {"worker", "claude"}, {"worktree", "/tmp/none"},
            {"branch", "queue/qrev1"}, {"spec", "Show each step's time.\n\n## Done when\n\nThe checks pass, and each step says its time."},
            {"report", kReport},
            {"reviews", QJsonArray{QJsonObject{{"round", 1}, {"verdict", "accept"}, {"label", "approved"}, {"text", kSignoff},
                                               {"by", "reviewer"}, {"action", "for_you"}, {"review_model", kModel}}}},
            {"checks_results", QJsonArray{QJsonObject{{"name", "build"}, {"state", "passed"}, {"output_tail", "ok"}},
                                          QJsonObject{{"name", "app"}, {"state", "passed"}}, QJsonObject{{"name", "queue"}, {"state", "passed"}},
                                          QJsonObject{{"name", "queueui"}, {"state", "passed"}}, QJsonObject{{"name", "panel"}, {"state", "passed"}}}},
            {"evidence", QJsonArray{QJsonObject{{"name", "before.txt"}, {"path", "/tmp/none/before.txt"}, {"kind", "file"}},
                                    QJsonObject{{"name", "after.txt"}, {"path", "/tmp/none/after.txt"}, {"kind", "file"}}}}};
}
// Its checks' last attempt: five passed.
QJsonObject fivePassed() {
    QJsonArray checks;
    for (const char* n : {"build", "app", "queue", "queueui", "panel"}) checks << QJsonObject{{"name", n}, {"state", "passed"}};
    return {{"outcome", "pass"}, {"checks", checks}, {"evidence", QJsonObject{{"revision", kHead}}}};
}
// The same item, with what its worker and its reviewer say they ran, and four
// of its checks with nothing to run.
QJsonObject withClaims() {
    QJsonObject o = item();
    const auto claim = [](const char* what, const char* result, const char* file = nullptr) {
        QJsonObject c{{"what", what}, {"result", result}};
        if (file) c["file"] = file;
        return c;
    };
    o["report_claims"] = QJsonObject{{"claims", QJsonArray{claim("bin/test daemon", "674 passed", "after.txt"), claim("The drawer at 240 px", "<b>nothing</b> cut off")}},
                                     {"not_shown", QJsonArray{"the new failure message was never seen failing"}}};
    QJsonObject r = o["reviews"][0].toObject();
    r["claims"] = QJsonArray{claim("The one new test, by itself", "passed"), claim("before.txt against after.txt", "[only](x) the times differ", "before.txt")};
    r["not_shown"] = QJsonArray{"a restart in the middle of a step"};
    o["reviews"] = QJsonArray{r};
    QJsonArray results = o["checks_results"].toArray();
    for (int i = 1; i < results.size(); ++i) {
        QJsonObject c = results[i].toObject();
        c["unchanged"] = true;
        results[i] = c;
    }
    o["checks_results"] = results;
    return o;
}
QJsonObject fourUnchanged() {
    QJsonObject last = fivePassed();
    last["checks"] = withClaims()["checks_results"];
    return last;
}
// A stack of three accepted phases, the second with uncommitted changes left
// behind (its card made as cortlandd makes it).
QJsonObject stack(const std::function<void(QList<queue::Item>&)>& change = {}) {
    QList<queue::Item> items;
    for (int i = 0; i < 3; ++i) {
        queue::Item it;
        it.id = QString("qph%1a").arg(i + 1);
        it.title = QStringList{"Phase 1: Keep each step's start", "Phase 2: Say how long each step took", "Phase 3: Fold earlier rounds"}[i];
        it.state = queue::State::Done;
        it.checks = "pass";
        it.verdict = "accept";
        it.verdictText = kSignoff;
        it.reviewModel = kModel;
        it.acceptedBy = "you";
        it.branch = "queue/" + it.id;
        items << it;
    }
    items[1].worktreeNote = "left in place: it has uncommitted changes";
    if (change) change(items);
    queue::StackReady r;
    r.branch = "queue/qph3a";
    r.base = "main";
    r.phases = {"qph1a", "qph2a", "qph3a"};
    return queue::stackReadyJson(r, items);
}
}  // namespace Verified

// A review that's yours to decide, as cortlandd keeps it.
namespace Asks {
// Its reviewer gave `given`; `why` it was held, if it was; `own`: its words.
QJsonObject held(const char* given, const char* why, const QString& own = Verified::kSignoff) {
    const QString text = !*why && *given ? own
                                         : "It weakens tests, so its verdict (approved) isn't acted on.\n\n" + own +
                                               "\n\nWeakened tests: 19 fewer assertions in queue_tests.cpp";
    QJsonObject entry{{"round", 1}, {"verdict", "needs_you"}, {"label", "needs you"}, {"text", text}, {"by", "reviewer"},
                      {"action", "for_you"}, {"review_model", Verified::kModel}};
    QJsonObject o{{"verdict", "needs_you"}, {"verdict_label", "needs you"}, {"verdict_text", queue::shortReason(text, 2000)}};
    if (*given) o["verdict_given"] = given;
    if (*why) {
        o["verdict_held"] = why;
        o["weakened_text"] = "Weakened tests: 19 fewer assertions in queue_tests.cpp";
        entry["said"] = own;
    }
    o["reviews"] = QJsonArray{entry};
    return o;
}
// The item, `more` over it, with `pictures` pictures in `dir` and a file. It
// has waited 12 minutes for you, of two hours in all.
QJsonObject item(const QString& dir, const QJsonObject& more, int pictures) {
    QJsonObject o = Verified::item();
    if (more.contains("verdict") && !more.contains("reviews")) o["reviews"] = QJsonArray{};
    for (auto i = more.begin(); i != more.end(); ++i) o[i.key()] = i.value();
    QJsonArray evidence;
    for (int i = 1; i <= pictures; ++i) {
        const QString name = QString("shot-%1.png").arg(i), path = dir + "/" + name;
        QImage image(480, 320, QImage::Format_RGB32);
        image.fill(QColor::fromHsv(i * 70 % 360, 90, 190));
        QPainter paint(&image);
        paint.fillRect(40, 40, 400, 60, QColor(250, 250, 250));
        paint.fillRect(40, 130, 90 * i, 150, QColor(40, 50, 70));
        paint.end();
        image.save(path);
        evidence << QJsonObject{{"name", name}, {"path", path}, {"kind", "image"}};
    }
    evidence << QJsonObject{{"name", "notes.txt"}, {"path", dir + "/notes.txt"}, {"kind", "file"}};
    o["evidence"] = evidence;
    const auto ago = [](int minutes) { return QDateTime::currentDateTimeUtc().addSecs(-60 * minutes - 10).toString(Qt::ISODate); };
    o["step"] = QJsonObject{{"text", "Waiting for you to decide"}, {"round", 1}, {"since", ago(12)}, {"began", ago(120)}};
    return o;
}
// Its review's whole text.
QString text(const QJsonObject& item) {
    const QJsonArray reviews = item["reviews"].toArray();
    return reviews.isEmpty() ? QString() : reviews.first().toObject()["text"].toString();
}
// The visible texts in `in` that are cut short with no link beside them to
// open the rest, by name.
QStringList cutShort(QQuickItem* in) {
    if (!in) return {"(not there)"};
    if (!in->isVisible()) return {};
    QStringList out;
    if (in->inherits("QQuickText") && in->property("truncated").toBool()) {
        bool linked = false;
        for (QQuickItem* c : in->parentItem()->childItems())
            linked |= c->isVisible() && c->objectName().endsWith("More");
        if (!linked) out << in->objectName() + ": " + in->property("text").toString();
    }
    for (QQuickItem* c : in->childItems()) out << cutShort(c);
    return out;
}
bool says(QQuickItem* in, const QString& word) {
    if (!in->isVisible()) return false;
    if (in->inherits("QQuickText") && in->property("text").toString().contains(word)) return true;
    const QList<QQuickItem*> children = in->childItems();
    return std::any_of(children.cbegin(), children.cend(), [&](QQuickItem* c) { return says(c, word); });
}
int count(QQuickItem* in, const QString& name) {
    int n = in->objectName() == name && in->isVisible();
    for (QQuickItem* c : in->childItems()) n += count(c, name);
    return n;
}
}  // namespace Asks

// cortlandd with several repositories: each request answered from the one its
// `cwd` names, and every action recorded whole.
class ManyRepos : public QObject {
    Q_OBJECT
public:
    using Reply = QPointer<IpcConnection>;
    explicit ManyRepos(const QString& dir) : m_dir(dir), m_server(dir + "/cortland.sock") {
        connect(&m_server, &IpcServer::request, this, &ManyRepos::onRequest);
    }
    bool listen() { return m_server.listen(); }
    QString path() const { return m_server.path(); }
    QString add(const QString& name, const QJsonArray& items, const QJsonArray& stacks = {}) {
        const QString root = m_dir + "/" + name;
        QDir().mkpath(root);
        roots << root;
        this->items[root] = items;
        this->stacks[root] = stacks;
        return root;
    }
    static QJsonObject item(const QString& id, const QString& title, const QString& state, QJsonObject more = {}) {
        more["id"] = id;
        more["title"] = title;
        more["state"] = state;
        return more;
    }
    static QJsonObject step(const QString& text, int minutesAgo, int round = 1) {
        const QString at = QDateTime::currentDateTimeUtc().addSecs(-60 * minutesAgo - 20).toString(Qt::ISODate);
        return {{"text", text}, {"since", at}, {"began", at}, {"round", round}};
    }
    void set(const QString& root, const QString& id, const QString& key, const QJsonValue& value) {
        QJsonArray a = items[root];
        for (int i = 0; i < a.size(); ++i)
            if (a[i].toObject()["id"].toString() == id) {
                QJsonObject o = a[i].toObject();
                o[key] = value;
                a[i] = o;
            }
        items[root] = a;
        changed(root);
    }
    void changed(const QString& root) { QueueEvents::instance()->notify(root); }
    // A loose item that's accepted, with its PR #n, and what its view says.
    void addPr(const QString& root, const QString& id, const QString& title, int n, const QJsonObject& says) {
        items[root] << item(id, title, "done");
        QJsonArray a = stacks[root];
        a << QJsonObject{{"id", id}, {"title", title}, {"items", QJsonArray{id}}, {"loose", true},
                         {"integration", QJsonObject{{"unit", id}, {"kind", "loose"}, {"title", title}, {"status", "published"}, {"next_action", "none"},
                                                     {"accepted", QJsonObject{{"commit", "f00dfeed"}}}, {"base", QJsonObject{{"onto", "main"}}},
                                                     {"pr", pr(n)}}},
                         {"ready", QJsonObject{{"branch", "queue/" + id}, {"base", "main"}, {"exists", true},
                                               {"phases", QJsonArray{QJsonObject{{"id", id}, {"label", title}, {"accepted_by", "you"}}}}}}};
        stacks[root] = a;
        say(root, id, says);
    }
    // A stack of two phases, both accepted, with no PR, and what its view says.
    void addAccepted(const QString& root, const QString& sid, const QString& title, const QJsonObject& says) {
        const QStringList ids{"q" + sid.mid(1, 3) + "2", "q" + sid.mid(1, 3) + "3"}, names{"Read the file", "Show the rows"};
        QJsonArray phases;
        for (int i = 0; i < 2; ++i) {
            items[root] << item(ids[i], names[i], "done", {{"stack", sid}});
            phases << QJsonObject{{"id", ids[i]}, {"label", QString("%1 · %2").arg(i + 1).arg(names[i])}, {"accepted_by", "you"}};
        }
        QJsonArray a = stacks[root];
        a << QJsonObject{{"id", sid}, {"title", title}, {"items", QJsonArray::fromStringList(ids)},
                         {"integration", QJsonObject{{"unit", sid}, {"kind", "stack"}, {"title", title}, {"status", "not_published"}, {"next_action", "open_pr"},
                                                     {"reason", "queue/x isn't on a PR yet"}, {"base", QJsonObject{{"onto", "main"}}},
                                                     {"accepted", QJsonObject{{"commit", "f00dfeed"}, {"branch", "queue/x"}}}}},
                         {"ready", QJsonObject{{"branch", "queue/x"}, {"base", "main"}, {"exists", true}, {"phases", phases}}}};
        stacks[root] = a;
        say(root, sid, says);
    }
    static QJsonObject conflict() {
        queue::CandidateFacts f;
        f.branch = "queue/x";
        f.head = f.branchTip = "f00dfeed";
        f.targetBranch = "main";
        f.target = "beefcafe";
        f.targetHere = f.trial.ok = true;
        f.trial.files = {QJsonObject{{"path", "src/rows.cpp"}, {"kind", "contents"}, {"why", "both changed the same lines"}}};
        return queue::candidateView(f);
    }
    static QJsonObject pr(int n, const QString& check = {}, const QString& conclusion = {}) {
        QJsonObject o{{"url", QString("https://example.invalid/pull/%1").arg(n)}, {"number", n}, {"state", "OPEN"}, {"base", "main"},
                      {"head", "f00dfeed"}, {"branch", "queue/x"}, {"merge_state", "CLEAN"}, {"mergeable", "MERGEABLE"}};
        if (check.isEmpty()) return o;
        QString state;
        const QJsonArray checks = queue::prChecksFrom({QJsonObject{{"__typename", "CheckRun"}, {"name", check}, {"conclusion", conclusion},
                                                                   {"status", conclusion.isEmpty() ? "IN_PROGRESS" : "COMPLETED"}}}, &state);
        o["ci"] = QJsonObject{{"state", state}, {"checks", checks}};
        return o;
    }
    // Its view says this too, here and in the list of all.
    void say(const QString& root, const QString& unit, const QJsonObject& says) {
        QJsonArray a = stacks[root];
        for (int i = 0; i < a.size(); ++i) {
            QJsonObject st = a[i].toObject(), v = st["integration"].toObject();
            if (st["id"].toString() != unit) continue;
            for (auto k = says.begin(); k != says.end(); ++k) v[k.key()] = k.value();
            st["integration"] = v;
            a[i] = st;
        }
        stacks[root] = a;
        changed(root);
    }

    QHash<QString, QJsonObject> known;  // unit → what the list of all knew before
    bool quiet = false;                 // the list of all isn't told of a change
    QStringList roots;
    QStringList unreadable;             // queue_list there fails
    QStringList silent;                 // and there it isn't answered
    QStringList unlisted;               // not in the list of all
    QHash<QString, QJsonArray> items, stacks, proposals;
    int overviews = 0;
    QStringList lists;          // the folder of each queue_list
    QList<QJsonObject> asked;   // the actions, unanswered until the test says
    QList<Reply> waiting;
    void ok(int i, const QJsonObject& result = {}) {
        if (waiting.value(i)) waiting[i]->reply({{"ok", true}, {"result", result}});
    }

private:
    QJsonObject overview() const {
        QJsonArray repos;
        int all = 0;
        for (const QString& root : roots) {
            if (unlisted.contains(root)) continue;
            QJsonArray open;
            int needs = 0;
            for (const QJsonValue& v : items[root]) {
                QJsonObject o = v.toObject();
                const QString state = o["state"].toString();
                if (state == "done") continue;
                if (const QString sid = o["stack"].toString(); !sid.isEmpty())
                    for (const QJsonValue& s : stacks[root])
                        if (s["id"].toString() == sid) {
                            const QJsonArray ids = s["items"].toArray();
                            for (int i = 0; i < ids.size(); ++i)
                                if (ids[i] == o["id"]) o["phase"] = QJsonObject{{"number", i + 1}, {"total", ids.size()}};
                            o["stack"] = QJsonObject{{"id", sid}, {"title", s["title"]}};
                        }
                if (state == "review" || state == "blocked") {
                    ++needs;
                    o["needs"] = QJsonObject{{"kind", state == "review" ? "review" : "question"}, {"text", o["reason"]}};
                }
                open << o;
            }
            QJsonArray prs, ready;
            for (const QJsonValue& s : stacks[root]) {
                const QJsonObject v = s["integration"].toObject();
                if (v["pr"].toObject().isEmpty()) {
                    if (v.isEmpty()) continue;
                    ++needs;
                    ready << QJsonObject{{"id", s["id"]}, {"title", s["title"]}, {"loose", false}, {"text", "2 phases accepted"}, {"integration", v}};
                    continue;
                }
                QJsonObject p{{"id", s["id"]}, {"title", s["title"]}, {"loose", s["loose"]}, {"pr", v["pr"]}, {"integration", v}};
                if (known.contains(s["id"].toString())) p["known"] = known[s["id"].toString()];
                prs << p;
            }
            if (open.isEmpty() && prs.isEmpty() && ready.isEmpty()) continue;
            all += needs;
            repos << QJsonObject{{"root", root}, {"name", QFileInfo(root).fileName()}, {"label", QFileInfo(root).fileName()},
                                 {"needs_you", needs}, {"items", open}, {"prs", prs}, {"ready", ready},
                                 {"runner", QJsonObject{{"running", true}}}};
        }
        return {{"repos", repos}, {"needs_you", all}, {"gh", true}};
    }
    void onRequest(IpcConnection* c, const QByteArray& line) {
        const QJsonObject r = QJsonDocument::fromJson(line).object();
        const QString action = r["action"].toString(), cwd = r["cwd"].toString();
        auto say = [&](const QJsonObject& result) { c->reply({{"ok", true}, {"result", result}}); };
        if (action == "queue_overview") {
            ++overviews;
            if (!quiet) m_overview = overview();
            return say(m_overview);
        }
        if (action == "queue_list") {
            lists << cwd;
            if (!roots.contains(cwd)) return c->reply({{"ok", false}, {"error", "Not in a git repository: " + cwd}});
            if (unreadable.contains(cwd)) return c->reply({{"ok", false}, {"error", "Can't read the queue there"}});
            if (silent.contains(cwd)) return;
            return say({{"root", cwd}, {"default_branch", "main"}, {"items", items[cwd]}, {"stacks", stacks[cwd]},
                        {"proposals", proposals[cwd]}});
        }
        if (action == "queue_status") return say({{"running", true}, {"gh", true}, {"has_checks", true}, {"default_worker", "claude"}});
        if (action == "queue_show") {
            for (const QJsonValue& v : items[cwd])
                if (v["id"] == r["id"]) {
                    QJsonObject o = v.toObject();
                    for (const QJsonValue& s : stacks[cwd])
                        if (s["items"].toArray().contains(v["id"]) && s.toObject().contains("integration")) o["integration"] = s["integration"];
                    return say({{"item", o}});
                }
            return c->reply({{"ok", false}, {"error", "No such item in " + cwd}});
        }
        asked << r;
        waiting << Reply(c);
    }

    QString m_dir;
    QJsonObject m_overview;
    IpcServer m_server;
};

// The queue over ManyRepos, with the real Config: in the real sidebar with its
// rail badge, or as the full-width page. `web` is the focused pane's repository.
struct Everywhere {
    static inline QtMessageHandler s_previous = nullptr;
    static inline int s_live = 0;  // two at once: the handler goes in once, or it would call itself
    QTemporaryDir dir, themeDir;
    ManyRepos daemon{dir.path()};
    Theme theme{themeDir.path()};
    NoRisks risks;
    FakeDesktop desktop;
    std::unique_ptr<Config> config;
    QQmlPropertyMap remote, stub;
    WindowAsks asks;
    UrlCatcher urls;
    std::unique_ptr<QQuickView> window;
    QQuickItem* host = nullptr;   // the Sidebar, or the QueuePane
    QObject* panel = nullptr;     // the QueuePanel, or the QueuePage
    QString web, api, docs;

    Everywhere() {
        // The sidebar's other panels have nothing to show here.
        if (s_live++ == 0) s_previous = qInstallMessageHandler([](QtMsgType t, const QMessageLogContext& ctx, const QString& msg) {
            static const QRegularExpression others("^qrc:/(?!Queue)|^qrc:/QueueLeadLine");
            if (!others.match(msg).hasMatch()) s_previous(t, ctx, msg);
        });
        QDesktopServices::setUrlHandler("https", &urls, "open");
        remote.insert("isRemote", false);
        remote.insert("fsSupported", true);
        config = std::make_unique<Config>(dir.filePath("config.toml"));
        qputenv("XDG_STATE_HOME", dir.filePath("state").toUtf8());  // what's folded
    }
    ~Everywhere() {
        window.reset();
        QDesktopServices::unsetUrlHandler("https");
        QueueModel::setSocketPath({});
        if (--s_live == 0) qInstallMessageHandler(s_previous);
    }
    void threeRepos() {
        using M = ManyRepos;
        web = daemon.add("cortland-linux",
            {M::item("qtim1", "Queue drawer timeline", "running", {{"task", "t1"}, {"pane", "p1"}, {"step", M::step("Running tests", 76)}}),
             M::item("qsig1", "Sign-in message", "running",
                     {{"task", "t2"}, {"pane", "p2"}, {"step", M::step("Fixing what the reviewer found", 9, 3)}}),
             M::item("qrea1", "Shorter names", "ready"), M::item("qrea2", "Search sort", "ready"),
             M::item("qrea3", "Faster start", "ready"), M::item("qdra1", "Dark icons", "draft")});
        api = daemon.add("orchard-api",
            {M::item("qexp1", "Export as CSV", "blocked",
                     {{"task", "t3"}, {"pane", "p3"}, {"blocked_kind", "question"}, {"reason", "Commas or semicolons?"},
                      {"question_at", "2026-12-28T10:00:00Z"}}),
             M::item("qlim1", "Rate limits", "review", {{"task", "t4"}, {"checks", "pass"}, {"worktree", "/tmp/w"}, {"review_round", 1}})});
        docs = daemon.add("handbook",
            {M::item("qone1", "Outline", "done", {{"stack", "sbook"}}),
             M::item("qtwo1", "Write the first chapters", "running",
                     {{"stack", "sbook"}, {"task", "t5"}, {"step", M::step("Working", 12)}}),
             M::item("qthr1", "Pictures", "draft", {{"stack", "sbook"}}), M::item("qfou1", "Index", "draft", {{"stack", "sbook"}}),
             M::item("qfiv1", "Print", "draft", {{"stack", "sbook"}})},
            {QJsonObject{{"id", "sbook"}, {"title", "The handbook"}, {"items", QJsonArray{"qone1", "qtwo1", "qthr1", "qfou1", "qfiv1"}}}});
    }
    void open(int width = 360, int height = 700) { show(width >= 620, width, height); }
    void openPage(int width = 1100, int height = 900) { show(true, width, height); }
    void show(bool wide, int width, int height) {
        if (QueueModel::socketPath() != daemon.path()) {
            QVERIFY(daemon.listen());
            QueueModel::setSocketPath(daemon.path());
        }
        window = std::make_unique<QQuickView>();
        window->engine()->addImageProvider(QueuePictures::kName, new QueuePictures);
        QQmlContext* ctx = window->rootContext();
        for (const char* name : {"automation", "approvals", "gitModel", "fileTree", "searchModel", "worktreeModel",
                                 "changesSelection", "prModel", "verifyModel", "paletteHelper", "queueEvents"})
            ctx->setContextProperty(name, &stub);
        ctx->setContextProperty("appTheme", &theme);
        ctx->setContextProperty("config", config.get());
        ctx->setContextProperty("desktop", &desktop);
        ctx->setContextProperty("riskCenter", &risks);
        ctx->setContextProperty("remoteHelper", &remote);
        const QUrl url("qrc:/EverywhereHarness.qml");
        auto* c = new QQmlComponent(window->engine(), window.get());
        c->setData(wide ? "import QtQuick\nQueuePane { objectName: \"host\"; paneId: \"queue\" }"
                        : "import QtQuick\nSidebar { objectName: \"host\"; panel: \"queue\" }", url);
        QObject* root = c->create();
        QVERIFY2(root, qPrintable(c->errorString()));
        host = qobject_cast<QQuickItem*>(root);
        host->setProperty(wide ? "root" : "directory", web);
        window->setContent(url, c, root);
        window->setResizeMode(QQuickView::SizeRootObjectToView);
        window->resize(width, height);
        window->show();
        window->requestActivate();
        QVERIFY(QTest::qWaitForWindowActive(window.get()));
        panel = host->property(wide ? "panel" : "queuePanel").value<QObject*>();
        QVERIFY(panel);
        QVERIFY(QObject::connect(panel, SIGNAL(openAgent(QString,QVariant,QString)), &asks, SLOT(agent(QString,QVariant,QString))));
        settle();
    }
    // Another pane has the focus, in `directory`.
    void focus(const QString& directory, const QString& pane) {
        host->setProperty("directory", directory);
        host->setProperty("paneId", pane);
    }
    void settle() {
        QTest::qWait(300);
        QVERIFY(QQuickTest::qWaitForPolish(window.get()));
    }
    // The one on screen: each repository has a drawer of its own.
    QQuickItem* find(const QString& name, QQuickItem* in = nullptr) {
        if (!in) in = host;
        if (!in->isVisible()) return nullptr;
        if (in->objectName() == name) return in;
        for (QQuickItem* c : in->childItems())
            if (QQuickItem* hit = find(name, c)) return hit;
        return nullptr;
    }
    QString text(const QString& name, QQuickItem* in = nullptr) {
        QQuickItem* i = find(name, in);
        return i ? i->property("text").toString() : QString();
    }
    void tap(const QString& name, QQuickItem* in = nullptr) {
        QQuickTest::qWaitForPolish(window.get());
        QQuickItem* i = find(name, in);
        QVERIFY2(i, qPrintable(name));
        QTest::mouseClick(window.get(), Qt::LeftButton, {}, i->mapToScene(QPointF(i->width() / 2, i->height() / 2)).toPoint());
    }
    QObject* view() { return panel->property("view").value<QObject*>(); }
    bool focusIn(const QString& name) {
        for (QQuickItem* i = window->activeFocusItem(); i; i = i->parentItem())
            if (i->objectName() == name) return true;
        return false;
    }
    // The page's section for a repository, and which it has, top to bottom.
    QQuickItem* section(const QString& root) { return find("queueSection:" + root); }
    QStringList sections() {
        QMap<qreal, QString> at;
        for (const QString& r : std::as_const(daemon.roots))
            if (QQuickItem* i = section(r)) at[i->mapToScene({0, 0}).y()] = r;
        return at.values();
    }
    void openItem(const QString& root, const QString& id) {
        QMetaObject::invokeMethod(panel, "openItem", Q_ARG(QVariant, root), Q_ARG(QVariant, id));
    }
    void type(const char* text) {
        for (; *text; ++text) QTest::keyClick(window.get(), *text);
    }
    bool drawer() { return view()->property("drawerOpen").toBool(); }
    void lightTheme() {
        QDir().mkpath(themeDir.path() + "/theme");
        QFile f(themeDir.path() + "/theme/colors.toml");
        QVERIFY(f.open(QIODevice::WriteOnly));
        f.write("mode = \"light\"\nbackground = \"#eff1f5\"\nforeground = \"#4c4f69\"\naccent = \"#1e66f5\"\n"
                "red = \"#d20f39\"\ngreen = \"#40a02b\"\nyellow = \"#df8e1d\"\nblue = \"#1e66f5\"\nmagenta = \"#ea76cb\"\n");
        f.close();
        QTRY_VERIFY(!theme.dark());  // it watches its folder
    }
    void shot(const QString& name) {
        const QString to = qEnvironmentVariable("CORTLAND_QUEUE_UI_SHOTS");
        if (to.isEmpty()) return;
        QTest::mouseMove(window.get(), QPoint(1, window->height() - 2));
        QTest::qWait(300);
        QVERIFY(window->grabWindow().save(to + "/" + name + ".png"));
    }
};

static const QString kMarking = QStringLiteral("Marking…");
static const QString kFix = QStringLiteral("Fix with an agent");
static const QString kOpenPr = QStringLiteral("Open PR");
static const QString kOpening = QStringLiteral("Opening PR…");
static const QString kChecking = QStringLiteral("Checking…");

// An item's pictures, and the viewer over the whole window (QueuePictureViewer.qml).
namespace Pictures {
// A page of `width` by `height`, with lines like text and its edges marked.
QJsonObject picture(const QString& dir, const QString& name, int width, int height, const QColor& color = QColor(0, 150, 160)) {
    QImage image(width, height, QImage::Format_RGB32);
    image.fill(Qt::white);
    QPainter paint(&image);
    paint.fillRect(0, 0, width, 60, color);
    paint.fillRect(0, height - 20, width, 20, color);
    QFont font = paint.font();
    font.setPixelSize(18);
    paint.setFont(font);
    for (int y = 100, n = 1; y < height - 40; y += 28, ++n) paint.drawText(24, y, QString("Line %1 of %2").arg(n).arg(name));
    paint.end();
    image.save(dir + "/" + name);
    return {{"name", name}, {"path", dir + "/" + name}, {"kind", "image"}};
}
QJsonArray some(const QString& dir, int n) {
    QJsonArray all;
    for (int i = 1; i <= n; ++i) all << picture(dir, QString("shot-%1.png").arg(i), 240, 160);
    return all;
}
QJsonObject file(const QString& path, const char* kind, const QByteArray& data) {
    QFile f(path);
    if (!f.open(QIODevice::WriteOnly) || f.write(data) != data.size()) qFatal("can't write a file");
    return {{"name", QFileInfo(path).fileName()}, {"path", path}, {"kind", kind}};
}
// A review that's yours, whose worker left `evidence` and names `claims` of it.
QJsonObject item(const QJsonArray& evidence, const QStringList& claims = {}) {
    QJsonObject o = Asks::item({}, Asks::held("accept", ""), 0);
    o["evidence"] = evidence;
    QJsonArray list;
    for (const QString& c : claims) list << QJsonObject{{"what", "Looked at " + c}, {"result", "fine"}, {"file", c}};
    o["report_claims"] = QJsonObject{{"claims", list}, {"not_shown", QJsonArray{}}};
    return o;
}
struct Viewer {
    QQuickWindow& window;
    QQuickItem* find(const QString& name, QQuickItem* in = nullptr) const {
        if (!in) in = window.contentItem();
        if (!in->isVisible()) return nullptr;
        if (in->objectName() == name) return in;
        for (QQuickItem* c : in->childItems())
            if (QQuickItem* hit = find(name, c)) return hit;
        return nullptr;
    }
    bool isOpen() const { return find("queuePictureBackdrop"); }
    // What it says it shows: "shot-3.png, 3 of 6".
    QString said() const {
        QStringList all;
        for (const char* name : {"queuePictureName", "queuePictureCount"})
            if (QQuickItem* i = find(name)) all << i->property("text").toString();
        return all.join(", ");
    }
    QList<QQuickItem*> images() const {
        QQuickItem* flick = find("queuePictureFlick");
        return flick ? flick->property("contentItem").value<QQuickItem*>()->childItems() : QList<QQuickItem*>();
    }
    // The picture that's drawn, or none.
    QQuickItem* picture() const {
        const QList<QQuickItem*> all = images();
        for (QQuickItem* i : all)
            if (i->isVisible() && i->objectName().startsWith("queuePicture:")) return i;
        return nullptr;
    }
    // The name of the picture that's drawn.
    QString drawn() const {
        QQuickItem* i = picture();
        return i ? i->objectName().mid(13) : QString();
    }
    // How many pictures are in memory, or on their way there.
    int held() const {
        int n = 0;
        const QList<QQuickItem*> all = images();
        for (QQuickItem* i : all) n += i->objectName().startsWith("queuePicture:") && !i->property("source").toUrl().isEmpty();
        return n;
    }
    QRectF rect() const {
        QQuickItem* i = picture();
        return i ? i->mapRectToScene({0, 0, i->width(), i->height()}) : QRectF();
    }
    QRectF room() const {
        QQuickItem* i = find("queuePictureFlick");
        return i->mapRectToScene({0, 0, i->width(), i->height()});
    }
    void key(Qt::Key k, Qt::KeyboardModifiers m = {}) const { QTest::keyClick(&window, k, m); }
    void click(const QPointF& at) const { QTest::mouseClick(&window, Qt::LeftButton, {}, at.toPoint()); }
    void tap(const QString& name) const {
        QQuickItem* i = find(name);
        QVERIFY2(i, qPrintable(name));
        click(i->mapToScene(QPointF(i->width() / 2, i->height() / 2)));
    }
};
// The item's drawer, open.
void drawer(Panel& p, const QString& id = "qrev1") {
    QMetaObject::invokeMethod(p.view, "select", Q_ARG(QVariant, id));
    QTRY_COMPARE(p.find("queueDrawer")->property("opacity").toReal(), 1.0);
    p.settle();
}
// A click on it, scrolled into view first.
void click(QQuickWindow& window, QQuickItem* i) {
    QVERIFY(i && i->isVisible());
    QQuickItem* flick = i;
    while (flick && !flick->inherits("QQuickFlickable")) flick = flick->parentItem();
    QVERIFY(flick);
    const qreal most = qMax(0.0, flick->property("contentHeight").toReal() - flick->height());
    const qreal y = flick->property("contentY").toReal() + i->mapToItem(flick, QPointF(0, 0)).y() - flick->height() / 2;
    flick->setProperty("contentY", qBound(0.0, y, most));
    QVERIFY(QQuickTest::qWaitForPolish(&window));
    QTest::mouseClick(&window, Qt::LeftButton, {}, i->mapToScene(QPointF(i->width() / 2, i->height() / 2)).toPoint());
}
}  // namespace Pictures

class QueueUiTests : public QObject {
    Q_OBJECT

    static QJsonObject published() {
        return {{"status", "published"}, {"next_action", "none"},
                {"pr", QJsonObject{{"url", "https://example.invalid/pull/9"}, {"number", 9}, {"state", "OPEN"}}}};
    }
    static QJsonObject opened() {
        return {{"url", "https://example.invalid/pull/9"}, {"branch", "queue/qone1"}, {"base", "main"}, {"existing", false}};
    }

private slots:
    void initTestCase() {
        qmlRegisterType<QueueModel>("Cortland", 1, 0, "QueueModel");
        qmlRegisterType<QueueOverview>("Cortland", 1, 0, "QueueOverview");
        qmlRegisterType<QueueFolds>("Cortland", 1, 0, "QueueFolds");
        qmlRegisterType<MarkdownText>("Cortland", 1, 0, "MarkdownText");
    }

    // Mark ready says so on the click, sends once however often it's
    // clicked, and the item is ready only when cortlandd lists it so.
    void readyIsPendingUntilConfirmed_data() {
        QTest::addColumn<int>("width");
        QTest::addColumn<QString>("button");
        QTest::addColumn<QString>("id");
        QTest::addColumn<QString>("also");  // a button its click covers
        QTest::newRow("loose") << 1000 << "queueReady:qlos1" << "qlos1" << "";
        QTest::newRow("track") << 1000 << "queueTrackReady:strak" << "strak" << "queueReady:qdra1";
        QTest::newRow("loose, sidebar") << 360 << "queueReady:qlos1" << "qlos1" << "";
        QTest::newRow("track, sidebar") << 360 << "queueTrackReady:strak" << "strak" << "";
    }
    void readyIsPendingUntilConfirmed() {
        QFETCH(int, width);
        QFETCH(QString, button);
        QFETCH(QString, id);
        QFETCH(QString, also);
        Panel p;
        p.open(width);
        p.daemon.listMs = 300;
        const qreal wide = p.find(button)->width();
        p.tap(button);
        QCOMPARE(p.text(button), kMarking);  // at once, before cortlandd has even read it
        QVERIFY(!p.enabled(button));
        QVERIFY(QQuickTest::qWaitForPolish(&p.window));
        QCOMPARE(p.find(button)->width(), wide);  // nothing around it moves
        if (!also.isEmpty()) QCOMPARE(p.text(also), kMarking);
        p.tap(button);
        if (!also.isEmpty()) p.tap(also);
        // A second click isn't a click on the item under the button either.
        QTest::qWait(50);
        QVERIFY(!p.view->property("drawerOpen").toBool());
        QTRY_COMPARE(p.daemon.waiting.size(), 1);
        p.shot(QString("ready-pending-%1-%2").arg(id).arg(width));

        // Other changes refresh the panel meanwhile: still pending, still a draft.
        const int lists = p.daemon.listsShown;
        p.daemon.changed();
        QTRY_VERIFY(p.daemon.listsShown > lists);
        p.settle();
        QCOMPARE(p.text(button), kMarking);
        p.tap(button);

        // cortlandd did it: pending until the panel has asked again, then gone.
        for (const QString& q : id == "strak" ? QStringList{"qdra1", "qdra2"} : QStringList{id}) p.daemon.state[q] = "ready";
        p.daemon.ok(0, {{"ready", QJsonArray{id}}});
        QTest::qWait(100);
        QCOMPARE(p.text(button), kMarking);
        QTRY_VERIFY(!p.shown(button));
        QTest::qWait(400);
        QCOMPARE(p.daemon.count("queue_ready"), 1);
        QCOMPARE(p.notice(), QString());
    }

    // The same item in its drawer and on its track: one request, both pending.
    void readyInTheDrawerIsTheTracksToo() {
        Panel p;
        p.open(1300);
        QMetaObject::invokeMethod(p.view, "select", Q_ARG(QVariant, "qlos1"));
        QTRY_VERIFY(p.enabled("queueDrawerReady"));
        QTest::qWait(300);  // slid in
        p.tap("queueDrawerReady");
        QCOMPARE(p.text("queueDrawerReady"), kMarking);
        QCOMPARE(p.text("queueReady:qlos1"), kMarking);
        p.tap("queueReady:qlos1");
        QTRY_COMPARE(p.daemon.waiting.size(), 1);
        // Refused: why, and it can be clicked again.
        p.daemon.fail(0, "qlos1: not now");
        QTRY_COMPARE(p.text("queueDrawerNotice"), QString("qlos1: not now"));
        QVERIFY(p.enabled("queueDrawerReady") && p.enabled("queueReady:qlos1"));
        QCOMPARE(p.text("queueReady:qlos1"), QString("Mark ready"));
        QCOMPARE(p.daemon.count("queue_ready"), 1);
    }

    // No answer to Mark ready: the queue, asked again, says if it was done.
    void readyWithoutAnAnswer() {
        Panel p;
        p.open();
        QueueModel::setReplyTimeoutForTest(400);
        p.tap("queueReady:qlos1");
        QTRY_COMPARE(p.daemon.waiting.size(), 1);
        p.daemon.state["qlos1"] = "ready";
        QTRY_VERIFY(!p.shown("queueReady:qlos1"));
        QTest::qWait(500);
        QCOMPARE(p.notice(), QString());
        // Not done: it says so, and can be tried again.
        p.tap("queueReady:qdra1");
        QTRY_VERIFY(p.notice().contains("didn't answer in time"));
        QTRY_VERIFY(p.enabled("queueReady:qdra1"));
        QCOMPARE(p.daemon.count("queue_ready"), 2);
    }

    // A stream of changes, each before the last one's answer came: what's
    // shown still follows, rather than waiting for the stream to end.
    void changesDontStarveTheView() {
        Panel p;
        p.open();
        p.daemon.listMs = 300;
        QTimer stream;
        connect(&stream, &QTimer::timeout, this, [&] { p.daemon.changed(); });
        stream.start(200);
        QTest::qWait(300);
        p.daemon.state["qlos1"] = "ready";
        QElapsedTimer clock;
        clock.start();
        QTRY_VERIFY_WITH_TIMEOUT(!p.shown("queueReady:qlos1"), 3000);
        QVERIFY(stream.isActive());
        stream.stop();
        // The folder's debounce, the answer at work, and one more.
        QVERIFY2(clock.elapsed() < 1500, qPrintable(QString::number(clock.elapsed())));
    }

    // The drawer reads its item on each refresh; that read isn't a change to
    // refresh for again, round and round for as long as it's open.
    void anOpenDrawerSitsStill() {
        Panel p;
        p.open(1300);
        QMetaObject::invokeMethod(p.view, "select", Q_ARG(QVariant, "qlos1"));
        QTRY_VERIFY(p.enabled("queueDrawerReady"));
        p.settle();
        const int lists = p.daemon.listsShown;
        QTest::qWait(1000);
        QCOMPARE(p.daemon.listsShown, lists);
    }

    // A row and the drawer while its worker works, while the checks run (the
    // worker's own, then the queue's) and while it's reviewed. How far the
    // checks are is in the drawer only, under the step going on.
    void theChecksSayHowFarTheyAre() {
        const auto at = [](int minsAgo) { return QDateTime::currentDateTimeUtc().addSecs(-60 * minsAgo - 5); };
        const auto iso = [&](int minsAgo) { return at(minsAgo).toString(Qt::ISODateWithMs); };
        queue::Item it;
        it.id = "qlos1";
        it.state = queue::State::Running;
        it.task = "tabcd";
        it.workerId = "tabcd.1";
        queue::TimelineRecords records;
        records.journal << QJsonObject{{"state", "running"}, {"at", iso(38)}, {"task", "tabcd"}, {"worker", "tabcd.1"}};
        for (const int width : {360, 1100}) {
            Panel p;
            const auto says = [&](const queue::TimelineLive& live, const queue::TimelineRecords& r) {
                const QJsonObject tl = queue::timeline(it, r, live, QDateTime::currentMSecsSinceEpoch());
                p.daemon.state["qlos1"] = queue::stateName(it.state);
                p.daemon.extra["qlos1"] = QJsonObject{{"title", "Say when the checks run"}, {"task", "tabcd"}, {"pane", "p1"},
                                                      {"started", iso(38)}, {"timeline", tl}, {"step", tl["now"]}};
            };
            const auto show = [&](const queue::TimelineLive& live, const queue::TimelineRecords& r) {
                says(live, r);
                p.daemon.changed();
                p.settle();
            };
            const auto shot = [&](const char* name) {
                QMetaObject::invokeMethod(p.view, "closeDrawer");
                p.settle();
                p.shot(QString("%1-row-%2").arg(name).arg(width));
                QMetaObject::invokeMethod(p.view, "select", Q_ARG(QVariant, "qlos1"));
                QTRY_VERIFY(p.view->property("drawerOpen").toBool());
                p.settle();
                p.shot(QString("%1-drawer-%2").arg(name).arg(width));
            };
            const auto line = [&](int i) { return p.text("queueStepDoing:" + QString::number(i)); };
            it.state = queue::State::Running;
            p.open(width);
            show({}, records);
            shot("working");
            QTRY_COMPARE(p.text("queueStepText:0"), QString("Worker is working on it"));
            QCOMPARE(line(0), QString());
            QCOMPARE(p.text("queueDrawerHeadline"), QString("Working · 38m so far"));
            // Its row's words, which the open drawer may hide: the sidebar's
            // compact row has no times, the full page's station has them.
            const bool compact = width == 360;
            const auto row = [&] {
                QQuickItem* i = p.find(compact ? "queueLooseStatus:qlos1" : "queueStationStatus:qlos1");
                return i ? i->property("text").toString() : QString();
            };
            const auto rowSays = [&](const QString& words, const QString& times) { return "qlos1 · " + words + (compact ? QString() : times); };
            QTRY_COMPARE(row(), rowSays("Working", " · 38m"));

            queue::TimelineLive own;
            own.ownRunMs = at(4).toMSecsSinceEpoch();
            own.progress = QJsonObject{{"passed", 3}, {"failed", 0}, {"total", 5}};
            show(own, records);
            shot("own-checks");
            QTRY_COMPARE(line(0), QString("Running the checks · 3 of 5 passed · 4m"));
            QCOMPARE(p.text("queueDrawerHeadline"), QString("Working · running its checks · 38m so far"));
            QTRY_COMPARE(row(), rowSays("Working · running its checks", " · 4m (38m in all)"));
            own.progress["failed"] = 1;
            show(own, records);
            QTRY_COMPARE(line(0), QString("Running the checks · 3 of 5 passed · 1 failed · 4m"));
            // Live, its run ended: not the count of a run that's over.
            QueueEvents::instance()->notifyDoing(p.daemon.root, "qlos1", {{"text", "Editing files"}, {"since", iso(0)}});
            QTRY_COMPARE(line(0), QString("Editing files"));
            QueueEvents::instance()->notifyDoing(p.daemon.root, "qlos1", {});
            QTRY_COMPARE(line(0), QString());

            queue::TimelineRecords later = records;
            later.journal << QJsonObject{{"state", "checking"}, {"at", iso(4)}, {"task", "tabcd"}, {"worker", "tabcd.1"}};
            it.state = queue::State::Checking;
            queue::TimelineLive queues;
            queues.progress = QJsonObject{{"passed", 3}, {"failed", 1}, {"total", 5}};
            show(queues, later);
            shot("checks");
            QTRY_COMPARE(p.text("queueStepText:1"), QString("Running the checks"));
            QTRY_COMPARE(row(), rowSays("Running the checks", " · 4m (38m in all)"));
            QCOMPARE(line(1), QString("3 of 5 passed · 1 failed"));
            show({}, later);
            QTRY_COMPARE(line(1), QString());  // not known

            later.journal << QJsonObject{{"state", "review"}, {"with", "agent"}, {"at", iso(2)}, {"task", "tabcd"}};
            it.state = queue::State::Review;
            it.reviewStarted = iso(2);
            show({}, later);
            shot("reviewed");
            QCOMPARE(p.text("queueDrawerHeadline"), QString("Being reviewed · 38m so far"));
            it.reviewStarted.clear();
            QueueEvents::instance()->notify(QString());
        }
    }

    // The drawer's steps (docs/queue.md, "The timeline"): a drawn mark for each
    // state, level with its first line of text, and a line from each to the
    // next in its column, also with a step or a fold open, in the sidebar, at
    // full width and with large text.
    void theStepsHaveMarksAndALine_data() {
        QTest::addColumn<int>("width");
        QTest::addColumn<double>("scale");
        QTest::newRow("sidebar") << 360 << 1.0;
        QTest::newRow("narrow") << 240 << 1.0;
        QTest::newRow("narrow, large text") << 240 << 24 / 13.0;
        QTest::newRow("full width") << 1100 << 1.0;
        QTest::newRow("full width, large text") << 1100 << 24 / 13.0;
    }
    void theStepsHaveMarksAndALine() {
        QFETCH(int, width);
        QFETCH(double, scale);
        Panel p;
        p.open(width, 3200);
        p.config.insert("sidebarTextScale", scale);
        const QList<QJsonObject> inner{TimelineSteps::step("done", "Worker finished its work", 50), TimelineSteps::step("wait", "Waited for a checks slot", 12),
                                       TimelineSteps::step("failed", "Checks failed: daemon", 3)};
        const QList<QJsonObject> steps{
            TimelineSteps::step("fold", "2 earlier rounds", 70, {{"steps", QJsonArray{inner[0], inner[1], inner[2]}}}),
            TimelineSteps::step("done", "Worker fixed it", 18, {{"body", "What came of it.\n\nAnd more."}}),
            TimelineSteps::step("wait", "Waited for a window to open for its reviewer", 76),
            TimelineSteps::step("failed", "Reviewer sent it back", 1,
                                {{"reason", "An update loses track of whether Enter is safe."},
                                 {"body", "An update loses track of whether Enter is safe.\n\nIt has to be asked again after each one."}}),
            TimelineSteps::now("Worker is fixing it", 12), TimelineSteps::step("next", "Checks"), TimelineSteps::step("next", "Review")};
        TimelineSteps::show(p, "running", steps);
        QTRY_VERIFY(p.shown("queueStep:6"));
        p.settle();
        const auto px = [&](double n) { return std::round(n * scale); };
        const auto item = [&](const char* what, int i) { return p.find(QString("%1:%2").arg(QLatin1String(what)).arg(i)); };
        const auto colorOf = [&](const char* name) { return p.view->property(name).value<QColor>(); };
        const auto box = [&](QQuickItem* i) { return i->mapRectToScene(QRectF(0, 0, i->width(), i->height())); };
        // Each row's mark and what it's joined to: `next[i]`, or -1.
        const auto check = [&](const QStringList& kinds, const QList<int>& next) {
            QVERIFY(QQuickTest::qWaitForPolish(&p.window));
            const QRectF drawer = box(p.find("queueTimeline"));
            for (int i = 0; i < kinds.size(); ++i) {
                const QByteArray at = QString("row %1, %2").arg(i).arg(kinds[i]).toUtf8();
                const QString kind = kinds[i];
                QQuickItem *mark = item("queueStepMark", i), *disc = item("queueStepDisc", i), *icon = item("queueStepIcon", i);
                QQuickItem *ring = item("queueStepRing", i), *line = item("queueStepLine", i), *words = item("queueStepText", i);
                QQuickItem *time = item("queueStepTime", i), *row = item("queueStep", i);
                QVERIFY2(mark && disc && icon && ring && line && words && time && row, at.constData());
                QCOMPARE(mark->property("kind").toString(), kind);
                const bool big = kind == "done" || kind == "failed";
                QCOMPARE(disc->isVisible(), kind != "fold");
                QCOMPARE(icon->isVisible(), big || kind == "fold");
                QCOMPARE(ring->isVisible(), kind == "now");
                const QColor ink = colorOf(kind == "done" ? "cDone" : kind == "failed" ? "cDanger" : kind == "now" ? "cRunning" : "cSub");
                if (kind == "next") {
                    QCOMPARE(disc->property("color").value<QColor>().alpha(), 0);
                } else if (kind != "fold") {
                    QCOMPARE(disc->property("color").value<QColor>(), ink);
                    QVERIFY2(std::abs(disc->width() - px(big ? 20 : 12)) <= 1, at.constData());
                }
                if (big) QCOMPARE(icon->property("color").value<QColor>(), p.find("queueDrawer")->property("color").value<QColor>());
                // Level with the first line of text, and clear of it.
                const double lineHeight = words->property("implicitHeight").toDouble() / words->property("lineCount").toInt();
                QVERIFY2(std::abs(box(mark).center().y() - (box(words).top() + lineHeight / 2)) <= 1, at.constData());
                QVERIFY2(std::abs(box(words).left() - box(mark).right() - px(12)) <= 1, at.constData());
                // Nothing overlaps or is cut.
                QVERIFY2(words->property("contentWidth").toDouble() <= words->width() + 0.5, at.constData());
                QVERIFY2(!box(words).intersects(box(time)) || time->property("text").toString().isEmpty(), at.constData());
                QVERIFY2(box(time).right() <= drawer.right() + 0.5 && box(words).right() <= drawer.right() + 0.5, at.constData());
                QVERIFY2(box(mark).left() >= drawer.left() && box(mark).top() >= drawer.top() - 0.5, at.constData());
                if (i > 0) {
                    const double space = box(row).top() - box(item("queueStep", i - 1)).bottom();
                    QVERIFY2(std::abs(space - px(16)) <= 1, at.constData());
                }
                // Its line: from just under the mark to just above the next.
                QCOMPARE(line->isVisible(), next[i] >= 0);
                if (next[i] < 0) continue;
                QQuickItem *to = item("queueStepMark", next[i]), *toDisc = item("queueStepDisc", next[i]);
                const QRectF l = box(line);
                QCOMPARE(line->width(), px(2));
                QCOMPARE(line->property("color").value<QColor>(), colorOf("cLine"));
                QVERIFY2(std::abs(l.center().x() - box(mark).center().x()) <= 0.5 && std::abs(l.center().x() - box(to).center().x()) <= 0.5, at.constData());
                const double from = kind == "now" ? box(ring).bottom() : box(disc).bottom();
                const double end = kinds[next[i]] == "now" ? box(to).top() : box(toDisc).top();
                QVERIFY2(l.height() > 0 && std::abs(l.top() - from - px(3)) <= 1 && std::abs(end - l.bottom() - px(3)) <= 1, at.constData());
            }
        };
        const QStringList closed{"fold", "done", "wait", "failed", "now", "next", "next"};
        const QList<int> closedNext{1, 2, 3, 4, 5, 6, -1};
        check(closed, closedNext);
        if (QTest::currentTestFailed()) return;

        // A step open: its line is as much longer.
        const double before = item("queueStepLine", 3)->height();
        p.tap("queueStepText:3");
        QTRY_VERIFY(p.shown("queueStepBody:3"));
        QTRY_VERIFY(item("queueStepLine", 3)->height() > before);
        check(closed, closedNext);
        if (QTest::currentTestFailed()) return;

        // The fold too: its own steps have their own line, and its line goes
        // on past them.
        p.tap("queueStepText:0");
        QTRY_COMPARE(p.text("queueStepText:1"), QString("Worker finished its work"));
        const QStringList open{"fold", "done", "wait", "failed", "done", "wait", "failed", "now", "next", "next"};
        const QList<int> openNext{4, 2, 3, -1, 5, 6, 7, 8, 9, -1};
        check(open, openNext);
        if (QTest::currentTestFailed()) return;
        QVERIFY(item("queueStep", 1)->x() > item("queueStep", 0)->x());

        // A refresh keeps both open.
        TimelineSteps::show(p, "running", steps);
        QTRY_VERIFY(p.shown("queueStepBody:6"));
        QCOMPARE(p.text("queueStepText:1"), QString("Worker finished its work"));
        check(open, openNext);
    }

    // The ring around what goes on now pulses only while it's seen and the
    // desktop hasn't asked for less motion; else nothing moves.
    void theStepGoingOnPulses() {
        Panel p;
        p.open(360);
        const QList<QJsonObject> steps{TimelineSteps::step("done", "Worker finished its work", 50), TimelineSteps::now("Running the checks", 2)};
        TimelineSteps::show(p, "running", steps);
        QTRY_VERIFY(p.shown("queueStepRing:1"));
        const auto view = [&] { return p.find("queueTimeline"); };
        const auto pulse = [&] { return view()->property("pulse").toDouble(); };
        QTRY_VERIFY(pulse() < 0.9);
        view()->setProperty("still", true);
        QTRY_COMPARE(pulse(), 1.0);
        QVERIFY(!view()->property("pulsing").toBool());
        QTest::qWait(300);
        QCOMPARE(pulse(), 1.0);
        QVERIFY(p.shown("queueStepRing:1"));
        view()->setProperty("still", false);
        QTRY_VERIFY(pulse() < 0.9);
        QMetaObject::invokeMethod(p.view, "closeDrawer");
        QTRY_VERIFY(!view()->property("pulsing").toBool());
        QCOMPARE(pulse(), 1.0);
        // Nothing going on: nothing to pulse.
        TimelineSteps::show(p, "done", {steps[0], TimelineSteps::step("done", "Accepted")}, "qdon1");
        QTRY_COMPARE(p.text("queueStepText:1"), QString("Accepted"));
        QVERIFY(!view()->property("pulsing").toBool());
    }

    // Pictures of the timeline, for a person to look at.
    void timelineShots() {
        if (qEnvironmentVariable("CORTLAND_QUEUE_UI_SHOTS").isEmpty()) QSKIP("CORTLAND_QUEUE_UI_SHOTS isn't set");
        const auto S = [](const char* state, const char* text, int min = -1, const QJsonObject& more = {}) { return TimelineSteps::step(state, text, min, more); };
        const QJsonObject back{{"reason", "An update loses track of whether Enter is safe, so a key pressed during one can answer the wrong prompt."},
                               {"body", "An update loses track of whether Enter is safe, so a key pressed during one can answer the wrong prompt.\n\n"
                                        "Ask again after each update, and test it with one that lands between press and release."}};
        const QJsonObject report{{"body", "It's done, with a test for each state."}, {"tests_ms", 22 * 60000}};
        const QList<QJsonObject> first{S("wait", "Waited for the item it's after", 14), TimelineSteps::now("Worker is working on it", 38), S("next", "Checks"),
                                       S("next", "Review")};
        const QList<QJsonObject> later{
            S("fold", "2 earlier rounds", 70, {{"steps", QJsonArray{S("done", "Worker finished its work", 50), S("failed", "Checks failed: daemon", 3),
                                                                   S("done", "Worker fixed it", 17)}}}),
            S("done", "Worker fixed it", 18, report), S("done", "Checks passed", 4), S("failed", "Reviewer sent it back", 2, back),
            TimelineSteps::now("Worker is fixing it", 12), S("next", "Checks"), S("next", "Review")};
        const QList<QJsonObject> finished{S("done", "Worker finished its work", 50, report), S("done", "Checks passed", 4),
                                          S("failed", "Reviewer sent it back", 2, back), S("done", "Worker fixed it", 18), S("done", "Checks passed", 4),
                                          S("done", "Reviewer approved it", 3), S("done", "Accepted")};
        for (const bool light : {false, true})
            for (const int width : {240, 360, 1100}) {
                Panel p;
                p.open(width, 1000);
                if (light) {
                    QDir().mkpath(p.themeDir.path() + "/theme");
                    QFile f(p.themeDir.path() + "/theme/colors.toml");
                    QVERIFY(f.open(QIODevice::WriteOnly));
                    f.write("mode = \"light\"\nbackground = \"#eff1f5\"\nforeground = \"#4c4f69\"\naccent = \"#1e66f5\"\n"
                            "red = \"#d20f39\"\ngreen = \"#40a02b\"\nyellow = \"#df8e1d\"\nblue = \"#1e66f5\"\nmagenta = \"#ea76cb\"\n");
                    f.close();
                    QTRY_VERIFY(!p.theme.dark());  // it watches its folder
                }
                const auto shot = [&](const char* name) { p.shot(QString("%1-%2%3").arg(name).arg(width).arg(light ? "-light" : "")); };
                TimelineSteps::show(p, "running", first);
                p.settle();
                shot("first-turn");
                TimelineSteps::show(p, "running", later);
                p.settle();
                shot("later-round");
                p.tap("queueStepText:3");
                p.tap("queueStepText:0");
                p.settle();
                shot("later-round-opened");
                TimelineSteps::show(p, "done", finished, "qdon1");
                p.settle();
                shot("finished");
                if (width == 240) {
                    p.config.insert("sidebarTextScale", 24 / 13.0);
                    TimelineSteps::show(p, "running", later);
                    p.settle();
                    shot("later-round-large-text");
                }
            }
    }

    // What you're asked of a review that's yours, on its card and in the
    // drawer, wide and in a narrow sidebar.
    void aReviewAsksYou_data() {
        QTest::addColumn<int>("width");
        QTest::addColumn<QJsonObject>("more");
        QTest::addColumn<int>("pictures");
        QTest::addColumn<QString>("headline");
        QTest::addColumn<QString>("todo");
        QTest::addColumn<QString>("said");  // the reviewer's own words, in view
        QTest::addColumn<QString>("why");
        QTest::addColumn<QString>("more_");  // the link to the whole review
        const QString right = "Does this look right to you?", ok = "Is this OK to accept?", read = "Read the full review";
        const QString look = "The work is finished and the reviewer approved it. Look at the pictures, then accept it or say what to change.";
        const QString over = "The work is finished and the reviewer approved it. Look over the changes, then accept it or say what to change.";
        const QString plain = "The work is finished. Look it over, then accept it or say what to change.";
        for (const int width : {240, 1000}) {
            const auto row = [&](const char* name) -> QTestData& { return QTest::newRow(qPrintable(QString("%1, %2").arg(name).arg(width))) << width; };
            row("tests removed, pictures") << Asks::held("accept", "tests_removed") << 4 << right << look << ""
                << "Why you: it removes some of the project's automatic tests, so an agent can't accept it alone." << read;
            row("tests removed") << Asks::held("accept", "tests_removed") << 0 << ok << over << ""
                << "Why you: it removes some of the project's automatic tests, so an agent can't accept it alone." << read;
            row("tests unchecked") << Asks::held("accept", "tests_unchecked") << 0 << ok << over << ""
                << "Why you: Cortland couldn't check whether it removes tests, so an agent can't accept it alone." << read;
            row("files changed") << Asks::held("accept", "files_changed") << 0 << ok << over << ""
                << "Why you: its files changed while it was being reviewed, so an agent can't accept it alone." << read;
            row("left to you") << Asks::held("needs_you", "", "Keep the old name, or not?") << 0 << ok
                << "The work is finished, but the reviewer wants you to decide:" << "Keep the old name, or not?" << "" << "";
            row("no reviewer") << QJsonObject{{"verdict", ""}, {"verdict_text", ""}, {"review_model", ""}, {"reviews", QJsonArray{}}} << 0
                << ok << plain << "" << "" << "";
            row("from before") << Asks::held("", "") << 1 << right << plain << "" << "" << read;
        }
    }
    void aReviewAsksYou() {
        QFETCH(int, width);
        QFETCH(QJsonObject, more);
        QFETCH(int, pictures);
        QFETCH(QString, headline);
        QFETCH(QString, todo);
        QFETCH(QString, said);
        QFETCH(QString, why);
        QFETCH(QString, more_);
        Panel p;
        p.daemon.extra["qrev1"] = Asks::item(p.dir.path(), more, pictures);
        p.daemon.lastChecks["qrev1"] = Verified::fivePassed();
        p.open(width);
        const QString full = Asks::text(p.daemon.extra["qrev1"]);
        const auto check = [&](const QString& ask) {
            QCOMPARE(p.text(ask + "Headline"), headline);
            QCOMPARE(p.text(ask + "Todo"), todo);
            QCOMPARE(p.text(ask + "Said"), said);
            QCOMPARE(p.text(ask + "Why"), why);
            QCOMPARE(p.shown(ask + "More"), !more_.isEmpty());
            if (more_.isEmpty()) return;
            QCOMPARE(p.find(ask + "More")->property("text").toString(), more_);
            QVERIFY(!p.shown(ask + "Full"));
        };
        QCOMPARE(p.text("queueNeedsStatus:qrev1"), QString("Waiting for you \u00b7 12m"));
        check("queueNeedsAsk:qrev1");
        QVERIFY(!p.shown("queueNeedsVerdict:qrev1"));
        // The count and the file are in the full review, not here.
        QVERIFY(!Asks::says(p.find("queueNeedsCard:qrev1"), "assertions"));
        QCOMPARE(p.shown("queueNeedsAsk:qrev1PictureCount"), pictures > 0);
        QCOMPARE(Asks::cutShort(p.find("queueNeedsCard:qrev1")), QStringList());
        // The review opens whole on the card, through a refresh, and closes.
        if (!more_.isEmpty()) {
            p.tap("queueNeedsAsk:qrev1More");
            QTRY_COMPARE(p.text("queueNeedsAsk:qrev1Full"), full);
            QVERIFY(!p.view->property("reviewOpen").toBool());  // the card's own tap isn't taken
            p.daemon.changed();
            p.settle();
            QCOMPARE(p.text("queueNeedsAsk:qrev1Full"), full);
            QCOMPARE(Asks::cutShort(p.find("queueNeedsCard:qrev1")), QStringList());
            QMetaObject::invokeMethod(p.find("queueNeedsAsk:qrev1More"), "tapped");
            QTRY_VERIFY(!p.shown("queueNeedsAsk:qrev1Full"));
        }
        // The pictures, or else the title and then Full details, open the drawer.
        if (pictures) {
            QCOMPARE(p.find("queueNeedsAsk:qrev1PictureCount")->property("text").toString(),
                     pictures == 1 ? QString("1 picture to look at") : QString("%1 pictures to look at").arg(pictures));
            QVERIFY(!p.find("queueEvidenceThumb:shot-1.png", p.find("queueNeedsCard:qrev1")));
            p.settle();
            p.tap("queueNeedsAsk:qrev1PictureCount");
        } else {
            QMetaObject::invokeMethod(p.view, "openReview", Q_ARG(QVariant, "qrev1"), Q_ARG(QVariant, false));
            p.settle();
            check("queueReviewAsk");
            QMetaObject::invokeMethod(p.view, "fullDetails");
        }
        QTRY_COMPARE(p.find("queueDrawer")->property("opacity").toReal(), 1.0);
        QVERIFY(p.view->property("drawerOpen").toBool() && !p.view->property("reviewOpen").toBool());
        p.settle();
        QCOMPARE(p.text("queueDrawerHeadline"), QString("Waiting for you \u00b7 12m"));
        check("queueDrawerAsk");
        QVERIFY(!Asks::says(p.find("queueDrawer"), "assertions"));
        QVERIFY(!p.shown("queueDrawerVerdictBanner") && !p.shown("queueDrawerAskPictureCount"));
        QCOMPARE(Asks::cutShort(p.find("queueDrawerDecision")), QStringList());
        // The pictures, once: under what to do and above why, not in How this
        // was verified too.
        QMetaObject::invokeMethod(p.find("queueDrawer"), "setOpen", Q_ARG(QVariant, "verified"), Q_ARG(QVariant, true));
        QMetaObject::invokeMethod(p.find("queueDrawer"), "setOpen", Q_ARG(QVariant, "evidence"), Q_ARG(QVariant, true));
        p.settle();
        QCOMPARE(Asks::count(p.view, "queueEvidenceThumb:shot-1.png"), pictures ? 1 : 0);
        QVERIFY(p.shown("queueEvidenceLink:notes.txt"));
        if (pictures) {
            const auto y = [&](const QString& name) { return p.find(name)->mapToScene({0, 0}).y(); };
            QVERIFY(y("queueDrawerAskTodo") < y("queueEvidenceThumb:shot-1.png"));
            QVERIFY(y("queueEvidenceThumb:shot-1.png") < y("queueDrawerAskMore"));
            if (!why.isEmpty()) QVERIFY(y("queueEvidenceThumb:shot-1.png") < y("queueDrawerAskWhy"));
            QSignalSpy opened(p.view, SIGNAL(openFile(QString)));
            p.tap("queueEvidenceThumb:shot-1.png");
            QTRY_VERIFY(p.find("queuePictureBackdrop", p.window.contentItem()));
            QCOMPARE(opened.count(), 0);
        }
    }

    // The reviewer says to send it back: its headline and feedback as they
    // were, whole behind the link.
    void aReviewThatSaysSendItBack() {
        const QString feedback = QString("The empty case isn't handled. ").repeated(40).trimmed();
        for (const int width : {240, 1000}) {
            Panel p;
            p.daemon.extra["qrev1"] = Asks::item(p.dir.path(), {{"verdict", "send_back"}, {"verdict_text", feedback}}, 2);
            p.open(width);
            QVERIFY(!p.shown("queueNeedsAsk:qrev1"));
            QCOMPARE(p.text("queueNeedsVerdict:qrev1Headline"), QString("Agent says send it back"));
            QCOMPARE(p.text("queueNeedsVerdict:qrev1Signoff"), feedback);
            QVERIFY(p.find("queueNeedsVerdict:qrev1Signoff")->property("truncated").toBool());
            QCOMPARE(p.find("queueNeedsVerdict:qrev1More")->property("text").toString(), QString("Read the full review"));
            p.tap("queueNeedsVerdict:qrev1More");
            QTRY_VERIFY(!p.find("queueNeedsVerdict:qrev1Signoff")->property("truncated").toBool());
            QCOMPARE(p.find("queueNeedsVerdict:qrev1More")->property("text").toString(), QString("Show less"));
            QMetaObject::invokeMethod(p.view, "select", Q_ARG(QVariant, "qrev1"));
            QTRY_COMPARE(p.text("queueDrawerVerdictBannerHeadline"), QString("Agent says send it back"));
            QTRY_COMPARE(p.text("queueFeedback"), feedback);
            QVERIFY(!p.shown("queueDrawerAsk"));
        }
    }

    // A long review opens whole and closes in the drawer; a typed draft stays
    // as it is, and Accept and Send back do what they did.
    void aLongReviewOpensWholeBesideADraft() {
        const QString text = QString("I read the change and tried it. ").repeated(150).trimmed() + "\n\nThe last line.";
        for (const bool asks : {false, true}) {
            Panel p;
            p.daemon.extra["qrev1"] = Asks::item(p.dir.path(), asks ? Asks::held("needs_you", "", text) : Asks::held("accept", "tests_removed", text), 0);
            // The lead's note, cut on the item, whole behind its own link.
            const QString note = QString("The plan doesn't say. ").repeated(60).trimmed();
            p.daemon.extra["qrev1"]["lead_note"] = note;
            p.open(1000);
            QMetaObject::invokeMethod(p.view, "select", Q_ARG(QVariant, "qrev1"));
            QTRY_COMPARE(p.find("queueDrawer")->property("opacity").toReal(), 1.0);
            p.settle();
            p.find("queueFeedback")->setProperty("text", "My draft.");
            const QString body = asks ? "queueDrawerAskSaid" : "queueDrawerAskFull";
            const QString full = Asks::text(p.daemon.extra["qrev1"]);
            QCOMPARE(p.shown(body), asks);
            const qreal closed = p.find("queueDrawerAsk")->height();
            QCOMPARE(Asks::cutShort(p.find("queueDrawerDecision")), QStringList());
            p.tap("queueDrawerAskMore");
            QTRY_COMPARE(p.text(body), full);
            QVERIFY(!p.find(body)->property("truncated").toBool());
            QVERIFY(QQuickTest::qWaitForPolish(&p.window));
            QVERIFY(p.find("queueDrawerAsk")->height() > closed + 200);
            QCOMPARE(p.find("queueDrawerAskMore")->property("text").toString(), QString("Show less"));
            p.daemon.changed();
            p.settle();
            QCOMPARE(p.text(body), full);
            QCOMPARE(p.text("queueFeedback"), QString("My draft."));
            QMetaObject::invokeMethod(p.find("queueDrawerAskMore"), "tapped");
            QVERIFY(QQuickTest::qWaitForPolish(&p.window));
            QCOMPARE(p.find("queueDrawerAsk")->height(), closed);
            QCOMPARE(p.text("queueFeedback"), QString("My draft."));

            QVERIFY(p.find("queueDrawerLeadVerdictSignoff")->property("truncated").toBool());
            QMetaObject::invokeMethod(p.find("queueDrawerLeadVerdictMore"), "tapped");
            QTRY_VERIFY(!p.find("queueDrawerLeadVerdictSignoff")->property("truncated").toBool());
            QCOMPARE(p.text("queueDrawerLeadVerdictSignoff"), note);
            QMetaObject::invokeMethod(p.find("queueDrawerLeadVerdictMore"), "tapped");
            QTRY_VERIFY(p.find("queueDrawerLeadVerdictSignoff")->property("truncated").toBool());
            QVERIFY(QQuickTest::qWaitForPolish(&p.window));

            p.tap(asks ? "queueDrawerAccept" : "queueDrawerSendBack");
            const QString action = asks ? "queue_accept" : "queue_send_back";
            QTRY_COMPARE(p.daemon.count(action, "qrev1"), 1);
            if (!asks) QCOMPARE(p.daemon.asked.last()["text"].toString(), QString("My draft."));
        }
    }

    // The pictures for a look by eye: CORTLAND_QUEUE_UI_SHOTS names a folder.
    void aReviewAsksYouLooks() {
        if (qEnvironmentVariable("CORTLAND_QUEUE_UI_SHOTS").isEmpty()) QSKIP("only for screenshots");
        for (const int width : {240, 1100}) {
            Panel p;
            p.daemon.extra["qrev1"] = Asks::item(p.dir.path(), Asks::held("accept", "tests_removed", Verified::kSignoff), 4);
            p.daemon.lastChecks["qrev1"] = Verified::fivePassed();
            p.open(width, 900);
            const QString tag = width == 240 ? "narrow" : "wide";
            p.shot("ask-card-" + tag);
            p.tap("queueNeedsAsk:qrev1PictureCount");
            QTRY_COMPARE(p.find("queueDrawer")->property("opacity").toReal(), 1.0);
            p.settle();
            p.shot("ask-drawer-" + tag);
            p.tap("queueDrawerAskMore");
            p.settle();
            p.shot("ask-drawer-open-" + tag);
        }
    }

    // How it was verified, on each surface: one line that opens to who did
    // what, exceptions in view when it's closed, and what you act on whole.
    void howItWasVerified_data() {
        QTest::addColumn<QJsonObject>("more");       // over an approved item
        QTest::addColumn<QString>("closed");         // the line in the review box
        QTest::addColumn<QStringList>("exceptions");  // in the drawer and the box
        QTest::addColumn<QString>("acted");          // the verdict's text in view
        QTest::newRow("approved") << QJsonObject{} << "5 checks passed · reviewed by Neon · 2 files" << QStringList{} << "";
        QTest::newRow("checks failed")
            << QJsonObject{{"checks", "fail"}, {"verdict", ""}, {"checks_explain", QJsonObject{{"status", "fail"}, {"tone", "danger"}, {"headline", "1 new failure against the base"},
                                                                                            {"reason", "app: a fails here."}, {"cleared", false},
                                                                                            {"next", QJsonObject{{"action", "review"}, {"text", "Send it back."}}}}}}
            << "2 files" << QStringList{"1 new failure against the base"} << "";
        QTest::newRow("no checks") << QJsonObject{{"checks", "none"}} << "reviewed by Neon · 2 files" << QStringList{"No checks in this repo"} << "";
        QTest::newRow("no reviewer") << QJsonObject{{"verdict", ""}, {"reviews", QJsonArray{}}} << "5 checks passed · 2 files"
                                     << QStringList{"Not reviewed by an agent"} << "";
        QTest::newRow("send back") << QJsonObject{{"verdict", "send_back"}, {"verdict_text", "Handle <b>none</b>."}, {"reviews", QJsonArray{}}}
                                   << "5 checks passed · reviewed by Neon · 2 files" << QStringList{} << "Handle <b>none</b>.";
        QTest::newRow("needs you") << QJsonObject{{"verdict", "needs_you"}, {"verdict_given", "needs_you"}, {"verdict_text", "Is *this* the default?"}, {"reviews", QJsonArray{}}}
                                   << "5 checks passed · 2 files" << QStringList{} << "Is *this* the default?";
        QTest::newRow("weakened tests") << QJsonObject{{"weakened_text", "Weakened tests: <i>a</i> skipped"}}
                                        << "5 checks passed · reviewed by Neon · 2 files" << QStringList{"Weakened tests: <i>a</i> skipped"} << "";
        QTest::newRow("commits after the review") << QJsonObject{{"reviewed_commit", Verified::kHead}} << "5 checks passed · reviewed by Neon · 2 files"
                                                  << QStringList{"Commits since 5fb73d5 are from a fix, not reviewed"} << "";
        QTest::newRow("uncommitted") << QJsonObject{{"uncommitted", QJsonArray{"a.txt"}}} << "5 checks passed · reviewed by Neon · 2 files"
                                     << QStringList{"Uncommitted, so not on the branch: a.txt"} << "";
    }
    void howItWasVerified() {
        QFETCH(QJsonObject, more);
        QFETCH(QString, closed);
        QFETCH(QStringList, exceptions);
        QFETCH(QString, acted);
        const QString tag = QString(QTest::currentDataTag()).replace(' ', '-');
        Panel p;
        QJsonObject item = Verified::item();
        for (auto i = more.begin(); i != more.end(); ++i) item[i.key()] = i.value();
        p.daemon.extra["qrev1"] = item;
        p.daemon.lastChecks["qrev1"] = Verified::fivePassed();
        p.open(240, 1300);
        const auto said = [&](const QString& list) {
            QStringList out;
            for (int i = 0; p.shown(list + ":" + QString::number(i)); ++i) out << p.text(QString("%1:%2:text").arg(list).arg(i));
            return out;
        };
        // The card: what's wrong with its checks starts its line, the rest is under it.
        const bool checksWrong = item["checks"] != "pass";
        QCOMPARE(said("queueNeedsExceptions:qrev1"), checksWrong ? exceptions.mid(1) : exceptions);
        if (checksWrong) QVERIFY(p.text("queueNeedsMeta:qrev1").startsWith(exceptions.first()));
        QCOMPARE(p.text("queueNeedsVerdict:qrev1Signoff") + p.text("queueNeedsAsk:qrev1Said"), acted);

        QMetaObject::invokeMethod(p.view, "openReview", Q_ARG(QVariant, "qrev1"), Q_ARG(QVariant, false));
        QTRY_COMPARE(p.text("queueReviewVerifiedText"), closed);
        p.settle();
        QCOMPARE(said("queueReviewExceptions"), exceptions);
        QCOMPARE(p.text("queueReviewVerdictBannerSignoff") + p.text("queueReviewAskSaid"), acted);
        QCOMPARE(p.shown("queueReviewCheckList"), item["checks"] == "fail");  // why, and what's next
        p.shot("case-" + tag + "-box");
        p.tap("queueReviewVerified");
        p.settle();
        p.shot("case-" + tag + "-box-open");
        QCOMPARE(p.text("queueReviewVerifiedText"), QString("How this was verified"));
        QCOMPARE(said("queueReviewExceptions"), exceptions);

        QMetaObject::invokeMethod(p.view, "fullDetails");
        QTRY_COMPARE(p.text("queueFoldVerifiedSummary"), closed);
        p.settle();
        QTest::qWait(250);
        QCOMPARE(said("queueDrawerExceptions"), exceptions);
        QCOMPARE(p.shown("queueDrawerChecksWhy"), item["checks"] == "fail");
        // Sent back, its feedback fills the box instead.
        const bool back = item["verdict"] == "send_back";
        QCOMPARE(p.text("queueDrawerVerdictBannerSignoff") + p.text("queueDrawerAskSaid"), back ? QString() : acted);
        if (back) QCOMPARE(p.text("queueFeedback"), acted);
        p.shot("case-" + tag + "-drawer");
        // Two clicks to everything it names.
        QVERIFY(!p.shown("queueDrawerChecks") && !p.shown("queueDrawerReview") && !p.shown("queueEvidence") && !p.shown("queueReport"));
        QQuickItem* drawer = p.find("queueDrawer");
        p.tap("queueFoldVerifiedRow");
        p.settle();
        const QList<QPair<const char*, const char*>> all{{"checks", "queueDrawerChecks"}, {"review", "queueDrawerReview"},
                                                         {"evidence", "queueEvidence"}, {"report", "queueReport"}};
        for (const auto& [what, shows] : all) {
            const QString link = QString("queueVerifiedOpen:") + what;
            const bool has = !(what == QByteArray("checks") && item["checks"] == "none") && !(what == QByteArray("review") && item["verdict"] == "" && item["reviews"].toArray().isEmpty());
            QQuickItem* l = p.find(link, drawer);
            QCOMPARE(l && l->isVisible(), has);
            if (!has) continue;
            QMetaObject::invokeMethod(drawer, "toggleVerified", Q_ARG(QVariant, what));
            p.settle();
            QVERIFY2(p.shown(shows), shows);
        }
        p.shot("case-" + tag + "-drawer-open");
        // A refresh keeps them open.
        p.daemon.changed();
        p.settle();
        QVERIFY(p.shown("queueReport") && p.shown("queueEvidence"));
    }

    // The review box's links go where they did: Output there, the rest to the
    // drawer, open at it.
    void verifiedLinksOpenWhatTheyName() {
        for (const auto& [what, shows] : {std::pair{"review", "queueDrawerReview"}, {"evidence", "queueEvidence"}, {"report", "queueReport"}}) {
            Panel p;
            p.daemon.extra["qrev1"] = Verified::item();
            p.daemon.lastChecks["qrev1"] = Verified::fivePassed();
            p.open(240, 900);
            QMetaObject::invokeMethod(p.view, "openReview", Q_ARG(QVariant, "qrev1"), Q_ARG(QVariant, false));
            QTRY_VERIFY(p.text("queueReviewVerifiedText").endsWith("2 files"));
            p.settle();
            p.tap("queueReviewVerified");
            p.settle();
            QQuickItem* box = p.find("queueReviewBox");
            const auto tap = [&](const QString& name, QQuickItem* in) {
                QQuickItem* l = p.find(name, in);
                QVERIFY2(l && l->isVisible(), qPrintable(name));
                QTest::mouseClick(&p.window, Qt::LeftButton, {}, l->mapToScene(QPointF(l->width() / 2, l->height() / 2)).toPoint());
            };
            tap("queueVerifiedOpen:checks", box);
            p.settle();
            QVERIFY(p.shown("queueReviewCheckList") && p.view->property("reviewOpen").toBool());
            tap(QString("queueVerifiedOpen:") + what, box);
            QTRY_VERIFY(p.view->property("drawerOpen").toBool());
            p.settle();
            QTRY_VERIFY(p.shown(shows));
            const qreal y = p.find(shows)->mapToScene(QPointF(0, 0)).y();
            // Scrolled to, not only somewhere in view: near the top, or as far as it goes.
            QQuickItem* flick = p.find(shows);
            while (flick && !flick->inherits("QQuickFlickable")) flick = flick->parentItem();
            QVERIFY(flick);
            QVERIFY2(y >= 0 && y < 900 && (y < 300 || flick->property("atYEnd").toBool()), qPrintable(QString("%1 at %2").arg(shows).arg(y)));
            // A tap on it again hides it.
            tap(QString("queueVerifiedOpen:") + what, p.find("queueDrawer"));
            QTRY_VERIFY(!p.shown(shows));
        }
    }

    // What the worker and the reviewer say they ran: lines in their own groups
    // once it's open, as they wrote them, and nothing more when it's closed. A
    // file one names opens as evidence does.
    void verifiedSaysWhatTheyRan() {
        for (const int width : {240, 1100}) {
            Panel p;
            p.daemon.extra["qrev1"] = Verified::item();
            p.daemon.lastChecks["qrev1"] = Verified::fivePassed();
            p.open(width, 1500);
            // Closed, it's as tall as without a list or a skipped check.
            QMetaObject::invokeMethod(p.view, "openReview", Q_ARG(QVariant, "qrev1"), Q_ARG(QVariant, false));
            QTRY_VERIFY(p.text("queueReviewVerifiedText").endsWith("2 files"));
            p.settle();
            const qreal boxHeight = p.find("queueReviewCard")->height(), cardHeight = p.find("queueNeedsCard:qrev1")->height();
            p.daemon.extra["qrev1"] = Verified::withClaims();
            p.daemon.lastChecks["qrev1"] = Verified::fourUnchanged();
            p.daemon.changed();
            QTRY_VERIFY(QJsonDocument::fromVariant(p.view->property("detail")).toJson().contains("report_claims"));
            p.settle();
            QCOMPARE(p.find("queueReviewCard")->height(), boxHeight);
            QCOMPARE(p.find("queueNeedsCard:qrev1")->height(), cardHeight);
            QSignalSpy opened(p.view, SIGNAL(openFile(QString)));
            QVERIFY(opened.isValid());
            const auto textIn = [&](QQuickItem* in, const QString& name) {
                QQuickItem* i = p.find(name, in);
                if (i && i->isVisible() && i->property("textFormat").toInt() != Qt::PlainText) return QString("not plain text");
                return i && i->isVisible() ? i->property("text").toString() : QString();
            };
            const auto tapIn = [&](QQuickItem* in, const QString& name) {
                QQuickItem* i = p.find(name, in);
                QVERIFY2(i && i->isVisible(), qPrintable(name));
                QTest::mouseClick(&p.window, Qt::LeftButton, {}, i->mapToScene(QPointF(i->width() / 2, i->height() / 2)).toPoint());
            };
            const auto says = [&](QQuickItem* in) {
                QCOMPARE(textIn(in, "queueVerifiedLine:cortland"), QString("5 checks passed, 4 unchanged since last pass"));
                QCOMPARE(textIn(in, "queueVerifiedLine:cortland:1"), QString());
                QCOMPARE(textIn(in, "queueVerifiedLine:reviewer:1"), QString("The one new test, by itself: passed"));
                QCOMPARE(textIn(in, "queueVerifiedLine:reviewer:2"), QString("before.txt against after.txt: [only](x) the times differ"));
                QCOMPARE(textIn(in, "queueVerifiedLine:worker:1"), QString("bin/test daemon: 674 passed"));
                QCOMPARE(textIn(in, "queueVerifiedLine:worker:2"), QString("The drawer at 240 px: <b>nothing</b> cut off"));
                QCOMPARE(textIn(in, "queueVerifiedLine:not_shown"), QString("Worker: the new failure message was never seen failing"));
                QCOMPARE(textIn(in, "queueVerifiedLine:not_shown:1"), QString("Reviewer: a restart in the middle of a step"));
            };
            const QString shot = width == 240 ? "240" : "full";
            const QString closed = "5 checks passed · reviewed by Neon · 2 files";
            QMetaObject::invokeMethod(p.view, "openReview", Q_ARG(QVariant, "qrev1"), Q_ARG(QVariant, false));
            QTRY_COMPARE(p.text("queueReviewVerifiedText"), closed);
            p.settle();
            p.shot("claims-box-closed-" + shot);
            p.tap("queueReviewVerified");
            p.settle();
            p.shot("claims-box-open-" + shot);
            QQuickItem* box = p.find("queueReviewBox");
            says(box);
            tapIn(box, "queueVerifiedOpen:checks");
            p.settle();
            p.shot("claims-box-open-output-" + shot);
            QCOMPARE(p.find("queueCheckSays:build", p.find("queueReviewCheckList", box))->property("text").toString(), QString("pass"));
            QCOMPARE(p.find("queueCheckSays:queueui", p.find("queueReviewCheckList", box))->property("text").toString(), QString("unchanged"));
            tapIn(box, "queueVerifiedOpen:file:before.txt");
            QTRY_COMPARE(opened.count(), 1);
            QCOMPARE(opened[0][0].toString(), QString("/tmp/none/before.txt"));

            QMetaObject::invokeMethod(p.view, "fullDetails");
            QTRY_COMPARE(p.text("queueFoldVerifiedSummary"), closed);
            p.settle();
            QTest::qWait(250);
            p.shot("claims-drawer-closed-" + shot);
            p.tap("queueFoldVerifiedRow");
            p.settle();
            p.shot("claims-drawer-open-" + shot);
            QQuickItem* drawer = p.find("queueDrawer");
            says(drawer);
            tapIn(drawer, "queueVerifiedOpen:file:after.txt");
            QTRY_COMPARE(opened.count(), 2);
            QCOMPARE(opened[1][0].toString(), QString("/tmp/none/after.txt"));
        }
    }

    // Past runs: the same row, read only, with nothing to press in it.
    void verifiedInPastRuns() {
        Panel p;
        QJsonObject item = Verified::item();
        item["accepted_by"] = "you";
        item["reviewed_commit"] = Verified::kHead;
        item["checks_explain"] = QJsonObject{{"status", "pass"}, {"headline", "Checks passed on an earlier commit"}, {"reason", "Moved."}, {"cleared", false},
                                             {"current", false}, {"next", QJsonObject{{"action", "recheck"}, {"label", "Recheck"}, {"enabled", true}}}};
        p.daemon.extra["qone1"] = item;
        p.daemon.lastChecks["qone1"] = Verified::fivePassed();
        p.open(1000, 1500);
        QMetaObject::invokeMethod(p.view, "selectPast", Q_ARG(QVariant, "qone1"));
        QTRY_COMPARE(p.text("queueFoldVerifiedSummary"), QString("reviewed by Neon · 2 files"));
        p.settle();
        QCOMPARE(p.text("queueDrawerExceptions:1:text"), QString("Commits since 5fb73d5 are from a fix, not reviewed"));
        QVERIFY(!p.shown("queueDrawerChecksWhy") && !p.shown("queueDrawerAccept"));
        for (const char* what : {"checks", "review", "evidence", "report"})
            QMetaObject::invokeMethod(p.find("queueDrawer"), "scrollToVerified", Q_ARG(QVariant, what));
        p.settle();
        for (const char* shows : {"queueDrawerChecks", "queueDrawerReview", "queueEvidence", "queueReport"}) QVERIFY2(p.shown(shows), shows);
        QVERIFY(!p.shown("queueChecksRecheck"));
        p.shot("case-past-run");
    }

    // A review still running, and an item from before any of this was kept
    // (with an older cortlandd, which doesn't say how it was verified).
    void verifiedWithLessToSay() {
        Panel p;
        QJsonObject item = Verified::item();
        for (const char* k : {"verdict", "verdict_label", "verdict_text", "reviews"}) item.remove(QLatin1String(k));
        item["agent_review"] = "reviewing";
        p.daemon.extra["qrev1"] = item;
        p.daemon.lastChecks["qrev1"] = Verified::fivePassed();
        p.daemon.extra["qdon1"] = QJsonObject{{"checks", "pass"}, {"report", "Did it."}};
        p.daemon.older = "qdon1";
        p.open(240, 1300);
        QVERIFY(!p.shown("queueNeedsCard:qrev1"));  // not yours yet
        QMetaObject::invokeMethod(p.view, "select", Q_ARG(QVariant, "qrev1"));
        QTRY_COMPARE(p.text("queueFoldVerifiedSummary"), QString("5 checks passed · Neon reviewing\u2026 · 2 files"));
        QVERIFY(!p.shown("queueDrawerExceptions"));
        QMetaObject::invokeMethod(p.view, "select", Q_ARG(QVariant, "qdon1"));
        QTRY_COMPARE(p.text("queueFoldVerifiedSummary"), QString("Checks passed"));
        QVERIFY(!p.shown("queueDrawerExceptions"));
        QMetaObject::invokeMethod(p.find("queueDrawer"), "scrollToVerified", Q_ARG(QVariant, "report"));
        QTRY_VERIFY(p.shown("queueReport"));
    }

    // Stack ready: full width, a line for each phase with its exceptions
    // under it; in the sidebar the counts, and the exceptions naming theirs.
    void stackReadySaysItsExceptions() {
        for (const int width : {240, 1000}) {
            Panel p;
            p.daemon.ready["sone1"] = Verified::stack([](QList<queue::Item>& items) { items[1].reviewedCommit = Verified::kHead; });
            p.open(width);
            const bool wide = width > 620;
            QCOMPARE(p.shown("queueStackPhase:qph1a"), wide);
            QCOMPARE(p.shown("queueStackPhase:qph2a"), wide);
            const QString phase = wide ? "" : "Phase 2: ";
            QCOMPARE(p.text("queueStackPhaseExceptions:qph2a:0:text"), phase + "Commits since 5fb73d5 are from a fix, not reviewed");
            QCOMPARE(p.text("queueStackPhaseExceptions:qph2a:1:text"), phase + "Uncommitted changes left in its worktree");
            QVERIFY(!p.shown("queueStackPhaseExceptions:qph1a") && !p.shown("queueStackPhaseExceptions:qph3a"));
            QVERIFY(!p.shown("queueStackUncommitted:qph2a"));
            QVERIFY(p.text("queueNeedsMeta:sone1").startsWith("3 phases accepted"));
            p.shot(QString("case-stack-two-exceptions-%1").arg(width));
        }
    }

    // A click opens that picture among all of the item's, over the whole
    // window; a claim's link opens the same viewer at the one it names.
    void aPictureOpensAmongAllOfTheItems() {
        Panel p;
        QJsonArray evidence = Pictures::some(p.dir.path(), 6);
        evidence.insert(2, Pictures::file(p.dir.path() + "/a.log", "text", "ok\n"));
        p.daemon.extra["qrev1"] = Pictures::item(evidence, {"shot-5.png"});
        p.open(1100, 900);
        QSignalSpy opened(p.view, SIGNAL(openFile(QString)));
        Pictures::drawer(p);
        const Pictures::Viewer v{p.window};
        QVERIFY(!v.isOpen());
        p.tap("queueEvidenceThumb:shot-3.png");
        QTRY_VERIFY(v.isOpen());
        QCOMPARE(v.said(), QString("shot-3.png, 3 of 6"));
        QTRY_COMPARE(v.drawn(), QString("shot-3.png"));
        QCOMPARE(v.picture()->size(), QSizeF(240, 160));  // never enlarged
        // Nor does the thumbnail's tooltip (its path) come up over it.
        QTest::qWait(800);
        QVERIFY(!Asks::says(p.window.contentItem(), "/shot-3.png"));
        QQuickItem* backdrop = v.find("queuePictureBackdrop");
        QCOMPARE(backdrop->mapRectToScene({0, 0, backdrop->width(), backdrop->height()}), QRectF(0, 0, 1100, 900));
        QCOMPARE(backdrop->property("color").value<QColor>(), QColor::fromRgbF(0, 0, 0, 0.88f));
        for (const auto& [name, says] : {std::pair{"queuePicturePrevious", "Previous picture"}, {"queuePictureNext", "Next picture"}, {"queuePictureClose", "Close"}}) {
            QQuickItem* b = v.find(name);
            QVERIFY2(b, name);
            QAccessibleInterface* a = QAccessible::queryAccessibleInterface(b);
            QVERIFY2(a, name);
            QCOMPARE(a->text(QAccessible::Name), QString(says));
            QCOMPARE(a->role(), QAccessible::Button);
            // Its tooltip, which every item in a window shares.
            QTest::mouseMove(&p.window, b->mapToScene({20, 20}).toPoint());
            QTRY_VERIFY(Asks::says(p.window.contentItem(), says));
        }
        v.key(Qt::Key_Escape);
        QTRY_VERIFY(!v.isOpen());

        QMetaObject::invokeMethod(p.find("queueDrawer"), "setOpen", Q_ARG(QVariant, "verified"), Q_ARG(QVariant, true));
        p.settle();
        Pictures::click(p.window, p.find("queueVerifiedOpen:file:shot-5.png", p.find("queueDrawer")));
        QTRY_COMPARE(v.said(), QString("shot-5.png, 5 of 6"));
        QTRY_COMPARE(v.drawn(), QString("shot-5.png"));
        QCOMPARE(opened.count(), 0);
    }

    void picturesGoRoundByKeysAndButtons() {
        Panel p;
        p.daemon.extra["qrev1"] = Pictures::item(Pictures::some(p.dir.path(), 3));
        p.open(1100, 900);
        Pictures::drawer(p);
        const Pictures::Viewer v{p.window};
        p.tap("queueEvidenceThumb:shot-1.png");
        QTRY_VERIFY(v.isOpen());
        const auto shows = [&](int n) {
            QCOMPARE(v.said(), QString("shot-%1.png, %1 of 3").arg(n));
            QTRY_COMPARE(v.drawn(), QString("shot-%1.png").arg(n));
        };
        shows(1);
        for (const int n : {2, 3, 1}) { v.key(Qt::Key_Right); shows(n); }
        for (const int n : {3, 2, 1}) { v.key(Qt::Key_Left); shows(n); }
        for (const int n : {2, 3, 1}) { v.tap("queuePictureNext"); shows(n); }
        for (const int n : {3, 2, 1}) { v.tap("queuePicturePrevious"); shows(n); }
    }

    void onePictureHasNoArrowsNorCount() {
        Panel p;
        p.daemon.extra["qrev1"] = Pictures::item(Pictures::some(p.dir.path(), 1));
        p.open(1100, 900);
        Pictures::drawer(p);
        const Pictures::Viewer v{p.window};
        p.tap("queueEvidenceThumb:shot-1.png");
        QTRY_COMPARE(v.drawn(), QString("shot-1.png"));
        QCOMPARE(v.said(), QString("shot-1.png"));
        QVERIFY(!v.find("queuePicturePrevious") && !v.find("queuePictureNext") && !v.find("queuePictureCount"));
        QVERIFY(v.find("queuePictureClose"));
        v.key(Qt::Key_Right);
        QCOMPARE(v.said(), QString("shot-1.png"));
        QCOMPARE(v.drawn(), QString("shot-1.png"));
    }

    // Each way closes the viewer and nothing else, and leaves the keyboard and
    // the drawer where they were. Until then no key gets behind it.
    void closingPicturesLeavesTheDrawer() {
        Panel p;
        p.daemon.extra["qrev1"] = Pictures::item(Pictures::some(p.dir.path(), 2));
        p.open(1100, 420);
        QQmlComponent c(p.window.engine());
        c.setData("import QtQuick\nItem { id: top; property int n: 0\n"
                  "Shortcut { sequence: \"Ctrl+Shift+W\"; context: Qt.ApplicationShortcut; onActivated: top.n++ } }", {});
        std::unique_ptr<QObject> shortcut(c.create());
        QVERIFY2(shortcut, qPrintable(c.errorString()));
        qobject_cast<QQuickItem*>(shortcut.get())->setParentItem(p.view);
        p.window.requestActivate();
        QVERIFY(QTest::qWaitForWindowActive(&p.window));
        Pictures::drawer(p);
        QMetaObject::invokeMethod(p.find("queueDrawer"), "focusFeedback");
        p.settle();
        QQuickItem* had = p.window.activeFocusItem();
        QVERIFY(had && had->inherits("QQuickTextEdit"));
        const QString typed = had->property("text").toString();
        QTest::keyClick(&p.window, Qt::Key_W, Qt::ControlModifier | Qt::ShiftModifier);
        QCOMPARE(shortcut->property("n").toInt(), 1);

        QQuickItem* flick = p.find("queueEvidenceThumb:shot-1.png");
        while (flick && !flick->inherits("QQuickFlickable")) flick = flick->parentItem();
        QVERIFY(flick);
        // The top half of the thumbnail in view, and not the drawer's top.
        QQuickItem* thumb = p.find("queueEvidenceThumb:shot-1.png");
        flick->setProperty("contentY", flick->property("contentY").toReal() + thumb->mapToItem(flick, QPointF(0, 0)).y() - 100);
        flick->setProperty("contentY", qRound(flick->property("contentY").toReal()));
        p.settle();
        const qreal at = flick->property("contentY").toReal();
        QVERIFY(at > 0);

        const Pictures::Viewer v{p.window};
        const QList<std::pair<const char*, std::function<void()>>> ways{
            {"Esc", [&] { v.key(Qt::Key_Escape); }},
            {"the button", [&] { v.tap("queuePictureClose"); }},
            {"beside the picture", [&] { v.click(v.room().topLeft() + QPointF(5, 5)); }},
            {"the edge", [&] { v.click({8, 8}); }},
        };
        for (const auto& [way, close] : ways) {
            p.tap("queueEvidenceThumb:shot-1.png");
            QTRY_COMPARE(v.drawn(), QString("shot-1.png"));
            QVERIFY(p.window.activeFocusItem() != had);
            p.type("ab");
            v.key(Qt::Key_Tab);
            v.key(Qt::Key_W, Qt::ControlModifier | Qt::ShiftModifier);
            QCOMPARE(shortcut->property("n").toInt(), 1);
            // Something behind asks for the keyboard: it stays here.
            p.view->forceActiveFocus();
            QTRY_VERIFY(!p.window.activeFocusItem()->property("text").isValid() && p.window.activeFocusItem() != p.view);
            had->forceActiveFocus();
            QTRY_VERIFY(p.window.activeFocusItem() != had);
            QTest::wheelEvent(&p.window, QPointF(900, 200), QPoint(0, -120));
            QVERIFY2(v.isOpen(), way);
            close();
            QTRY_VERIFY2(!v.isOpen(), way);
            QVERIFY2(p.view->property("drawerOpen").toBool(), way);
            QTRY_VERIFY2(p.window.activeFocusItem() == had, way);
            QCOMPARE(had->property("text").toString(), typed);
            QCOMPARE(flick->property("contentY").toReal(), at);
        }
        v.key(Qt::Key_Escape);  // now it's the drawer's
        QTRY_VERIFY(!p.view->property("drawerOpen").toBool());
    }

    // From the review box too: the first Esc leaves it open.
    void aClaimsPictureOpensOverTheReviewBox() {
        Panel p;
        p.daemon.extra["qrev1"] = Pictures::item(Pictures::some(p.dir.path(), 3), {"shot-2.png"});
        p.open(1100, 900);
        QMetaObject::invokeMethod(p.view, "openReview", Q_ARG(QVariant, "qrev1"), Q_ARG(QVariant, false));
        p.settle();
        p.tap("queueReviewVerified");
        p.settle();
        Pictures::click(p.window, p.find("queueVerifiedOpen:file:shot-2.png", p.find("queueReviewBox")));
        const Pictures::Viewer v{p.window};
        QTRY_COMPARE(v.drawn(), QString("shot-2.png"));
        QCOMPARE(v.said(), QString("shot-2.png, 2 of 3"));
        v.key(Qt::Key_Escape);
        QTRY_VERIFY(!v.isOpen());
        QVERIFY(p.view->property("reviewOpen").toBool());
    }

    void aPictureThatCantBeReadSaysSo() {
        Panel p;
        const QString dir = p.dir.path();
        const QJsonObject gone{{"name", "gone.png"}, {"path", dir + "/gone.png"}, {"kind", "image"}};
        p.daemon.extra["qrev1"] = Pictures::item({Pictures::picture(dir, "shot-1.png", 240, 160), Pictures::file(dir + "/bad.png", "image", "not a picture"),
                                                  gone, Pictures::picture(dir, "50% of #2?.png", 240, 160)});
        p.open(1100, 900);
        Pictures::drawer(p);
        const Pictures::Viewer v{p.window};
        p.tap("queueEvidenceThumb:shot-1.png");
        QTRY_COMPARE(v.drawn(), QString("shot-1.png"));
        QVERIFY(!v.find("queuePictureProblem"));
        for (const char* name : {"bad.png", "gone.png"}) {
            v.key(Qt::Key_Right);
            QTRY_VERIFY(v.find("queuePictureProblem"));
            QVERIFY(v.said().startsWith(name));
            QCOMPARE(v.find("queuePictureProblem")->property("text").toString(), QString("This picture can't be shown."));
            QVERIFY(!v.picture());
        }
        v.key(Qt::Key_Right);
        QCOMPARE(v.said(), QString("50% of #2?.png, 4 of 4"));
        QTRY_COMPARE(v.drawn(), QString("50% of #2?.png"));
        QVERIFY(!v.find("queuePictureProblem"));
    }

    void onlyPicturesOpenInTheViewer() {
        Everywhere e;
        e.web = e.daemon.add("cortland-linux", {});
        // A video plays only from the item's own evidence folder.
        const QString folder = queue::evidenceDir(queue::queueDir(e.web), "qpica");
        QVERIFY(QDir().mkpath(folder));
        QByteArray mp4("\0\0\0\x18" "ftypmp42" "\0\0\0\0" "mp42isom", 24);
        mp4 += QByteArray(64, '\0');
        QJsonArray evidence{Pictures::file(folder + "/run.log", "text", "ok\n"), Pictures::file(folder + "/real.mp4", "video", mp4)};
        for (const QJsonValue& x : Pictures::some(folder, 2)) evidence << x;
        QJsonObject item = Pictures::item(evidence, {"run.log", "real.mp4", "shot-2.png"});
        item["ask"] = queue::reviewAsk(item, item["reviews"].toArray(), 2);
        item["verification"] = queue::verification(item, {}, "suggest", true);
        e.daemon.items[e.web] = {ManyRepos::item("qpica", "Flip through the pictures", "review", item)};
        UrlCatcher files;
        QDesktopServices::setUrlHandler("file", &files, "open");
        const auto unset = qScopeGuard([] { QDesktopServices::unsetUrlHandler("file"); });
        e.openPage(1100, 1100);
        QSignalSpy opened(e.panel, SIGNAL(openFile(QString)));
        QVERIFY(opened.isValid());
        e.openItem(e.web, "qpica");
        QTRY_VERIFY(e.find("queueEvidenceThumb:shot-1.png"));
        QMetaObject::invokeMethod(e.find("queueDrawer"), "setOpen", Q_ARG(QVariant, "verified"), Q_ARG(QVariant, true));
        e.settle();
        const Pictures::Viewer v{*e.window};
        const auto link = [&](const QString& name) { Pictures::click(*e.window, e.find("queueVerifiedOpen:file:" + name)); };
        link("run.log");
        QTRY_COMPARE(opened.count(), 1);
        QCOMPARE(opened[0][0].toString(), folder + "/run.log");
        link("real.mp4");
        QTRY_COMPARE(files.urls, QStringList{QUrl::fromLocalFile(QFileInfo(folder + "/real.mp4").canonicalFilePath()).toString()});
        QVERIFY(!v.isOpen());

        link("shot-2.png");
        QTRY_COMPARE(v.drawn(), QString("shot-2.png"));
        v.key(Qt::Key_Escape);
        QTRY_VERIFY(!v.isOpen());
        Pictures::click(*e.window, e.find("queueEvidenceThumb:shot-1.png"));
        QTRY_COMPARE(v.drawn(), QString("shot-1.png"));
        QCOMPARE(opened.count(), 1);      // no picture in the editor
        QCOMPARE(files.urls.size(), 1);   // nor in another app
    }

    void aRefreshKeepsThePicture() {
        Panel p;
        const QJsonArray all = Pictures::some(p.dir.path(), 4);
        QJsonArray three = all;
        three.removeFirst();
        p.daemon.extra["qrev1"] = Pictures::item(three);
        p.daemon.state["qlos1"] = "review";
        p.daemon.extra["qlos1"] = Pictures::item({Pictures::picture(p.dir.path(), "other.png", 100, 100)});
        p.open(1100, 900);
        Pictures::drawer(p);
        const Pictures::Viewer v{p.window};
        p.tap("queueEvidenceThumb:shot-3.png");
        QTRY_COMPARE(v.drawn(), QString("shot-3.png"));
        QCOMPARE(v.said(), QString("shot-3.png, 2 of 3"));
        v.click(v.rect().center());
        QQuickItem* before = v.picture();
        p.daemon.changed();
        p.settle();
        QCOMPARE(v.picture(), before);  // nothing new: it isn't even read again
        // The worker left one more.
        p.daemon.extra["qrev1"] = Pictures::item(all);
        p.daemon.changed();
        QTRY_COMPARE(v.said(), QString("shot-3.png, 3 of 4"));
        QTRY_COMPARE(v.drawn(), QString("shot-3.png"));
        // Its picture isn't listed any more: it stays.
        p.daemon.extra["qrev1"] = Pictures::item({all[0]});
        p.daemon.changed();
        p.settle();
        QCOMPARE(v.said(), QString("shot-3.png, 3 of 4"));
        QCOMPARE(v.drawn(), QString("shot-3.png"));

        QMetaObject::invokeMethod(p.view, "select", Q_ARG(QVariant, "qlos1"));
        QTRY_VERIFY(!v.isOpen());
        p.settle();
        p.tap("queueEvidenceThumb:other.png");
        QTRY_COMPARE(v.drawn(), QString("other.png"));
        QCOMPARE(v.said(), QString("other.png"));
        QMetaObject::invokeMethod(p.view, "closeDrawer");
        QTRY_VERIFY(!v.isOpen());
    }

    // However fast, a picture never shows under another's name, and only it
    // and its neighbours are in memory.
    void goingFastShowsNoOtherPicture() {
        Panel p;
        QJsonArray all;
        for (int i = 1; i <= 9; ++i) all << Pictures::picture(p.dir.path(), QString("wide-%1.png").arg(i), 1000 + i, 1500);
        p.daemon.extra["qrev1"] = Pictures::item(all);
        p.open(1100, 900);
        Pictures::drawer(p);
        const Pictures::Viewer v{p.window};
        p.tap("queueEvidenceThumb:wide-1.png");
        QTRY_COMPARE(v.drawn(), QString("wide-1.png"));
        const auto look = [&] {
            QCOMPARE(v.held(), 3);
            if (QQuickItem* i = v.picture()) QVERIFY(v.said().startsWith(QString("wide-%1.png,").arg(i->implicitWidth() - 1000)));
        };
        for (int i = 0; i < 60; ++i) {
            v.key(i % 7 == 0 ? Qt::Key_Left : Qt::Key_Right);
            look();
            QTest::qWait(i % 4 * 4);
            look();
        }
        QTRY_VERIFY(v.picture());
        look();
    }

    // One with too many pixels is scaled down as it's read, and keeps its size.
    void aHugePictureIsScaledDown() {
        QTemporaryDir dir;
        QImage image(3000, 1000, QImage::Format_RGB32);
        image.fill(Qt::red);
        QVERIFY(image.save(dir.filePath("huge.png")));
        QSize own;
        const QImage read = QueuePictures::read(dir.filePath("huge.png"), &own, 750'000);
        QCOMPARE(own, QSize(3000, 1000));
        QCOMPARE(read.size(), QSize(1500, 500));
        QCOMPARE(read.pixelColor(700, 200), QColor(Qt::red));
        QCOMPARE(QueuePictures::read(dir.filePath("huge.png"), &own).size(), QSize(3000, 1000));
        // One that Qt's own limit would refuse (here 4 MB) is read, and the limit is back after.
        const int limit = QImageReader::allocationLimit();
        const auto back = qScopeGuard([limit] { QImageReader::setAllocationLimit(limit); });
        QImageReader::setAllocationLimit(4);
        QVERIFY(QImageReader(dir.filePath("huge.png")).read().isNull());
        QCOMPARE(QueuePictures::read(dir.filePath("huge.png"), &own, 750'000).size(), QSize(1500, 500));
        QCOMPARE(QImageReader::allocationLimit(), 4);
        QVERIFY(QueuePictures::read(dir.path(), &own).isNull());
    }

    // Fitted, then at its own size from its top left, in both themes, on the
    // page too. The tall one is taller than the window.
    void picturesFitAndShowAtFullSize_data() {
        QTest::addColumn<bool>("light");
        QTest::newRow("dark") << false;
        QTest::newRow("light") << true;
    }
    void picturesFitAndShowAtFullSize() {
        QFETCH(bool, light);
        Everywhere e;
        const QString tag = light ? "light" : "dark";
        const QJsonArray all{Pictures::picture(e.dir.path(), "wide.png", 2400, 900, QColor(140, 70, 200)),
                             Pictures::picture(e.dir.path(), "tall.png", 900, 5000, QColor(230, 130, 30))};
        QJsonObject item = Pictures::item(all);
        item["ask"] = queue::reviewAsk(item, item["reviews"].toArray(), 2);
        e.web = e.daemon.add("cortland-linux", {ManyRepos::item("qpic1", "Flip through the pictures", "review", item)});
        e.daemon.add("handbook", {ManyRepos::item("qdra1", "Outline", "draft")});
        if (light) e.lightTheme();
        e.openPage(1100, 800);
        e.openItem(e.web, "qpic1");
        QTRY_VERIFY(e.find("queueEvidenceThumb:wide.png"));
        e.settle();
        e.tap("queueEvidenceThumb:wide.png");
        const Pictures::Viewer v{*e.window};
        QTRY_COMPARE(v.drawn(), QString("wide.png"));
        QCOMPARE(v.said(), QString("wide.png, 1 of 2"));
        const QRectF room = v.room();
        QCOMPARE(v.rect().width(), room.width());
        QVERIFY(qAbs(v.rect().width() / v.rect().height() - 2400.0 / 900) < 0.01);
        e.shot("wide-fitted-" + tag);

        v.key(Qt::Key_Right);
        QTRY_COMPARE(v.drawn(), QString("tall.png"));
        QCOMPARE(v.rect().height(), room.height());
        QVERIFY(qAbs(v.rect().width() / v.rect().height() - 900.0 / 5000) < 0.01);
        e.shot("tall-fitted-" + tag);

        v.click(v.rect().center());
        QCOMPARE(v.rect().size(), QSizeF(900, 5000));
        QCOMPARE(v.rect().top(), room.top());
        e.shot("tall-full-size-" + tag);
        // A Flickable drops a wheel event made up too close to the last one.
        for (int i = 0; i < 20 && v.rect().top() >= room.top(); ++i) {
            QTest::wheelEvent(e.window.get(), room.center(), QPoint(0, -240));
            QTest::qWait(50);
        }
        QVERIFY(v.rect().top() < room.top());
        QTRY_VERIFY(!v.find("queuePictureFlick")->property("moving").toBool());  // a click while it moves only stops it
        v.click(room.center());
        QCOMPARE(v.rect().height(), room.height());  // fitted again

        // Each starts fitted; a wide one at its own size starts at its left.
        v.click(v.rect().center());
        v.key(Qt::Key_Left);
        QTRY_COMPARE(v.drawn(), QString("wide.png"));
        QCOMPARE(v.rect().width(), room.width());
        v.click(v.rect().center());
        QCOMPARE(v.rect().size(), QSizeF(2400, 900));
        QCOMPARE(v.rect().topLeft(), room.topLeft());
    }

    // Every surface that says how work was verified, at both widths, dark and
    // light, and what it takes up (CORTLAND_QUEUE_UI_SHOTS: pictures and sizes.tsv).
    void verificationShots() {
        const QString to = qEnvironmentVariable("CORTLAND_QUEUE_UI_SHOTS");
        if (to.isEmpty()) QSKIP("CORTLAND_QUEUE_UI_SHOTS isn't set");
        QFile sizes(to + "/sizes.tsv");
        QVERIFY(sizes.open(QIODevice::WriteOnly));
        sizes.write("surface\twidth\theight\twords\n");
        for (const bool light : {false, true})
            for (const int width : {240, 1100}) {
                Panel p;
                p.daemon.extra["qrev1"] = Verified::item();
                p.daemon.lastChecks["qrev1"] = Verified::fivePassed();
                p.daemon.ready["sone1"] = Verified::stack();
                p.open(width, 1500);
                if (light) {
                    QDir().mkpath(p.themeDir.path() + "/theme");
                    QFile f(p.themeDir.path() + "/theme/colors.toml");
                    QVERIFY(f.open(QIODevice::WriteOnly));
                    f.write("mode = \"light\"\nbackground = \"#eff1f5\"\nforeground = \"#4c4f69\"\naccent = \"#1e66f5\"\n"
                            "red = \"#d20f39\"\ngreen = \"#40a02b\"\nyellow = \"#df8e1d\"\nblue = \"#1e66f5\"\nmagenta = \"#ea76cb\"\n");
                    f.close();
                    QTRY_VERIFY(!p.theme.dark());  // it watches its folder
                }
                // The surface alone, and its size.
                const auto take = [&](const char* name, const QString& object, bool whole) {
                    p.settle();
                    QTest::qWait(250);
                    QQuickItem* surface = p.find(object);
                    QVERIFY2(surface && surface->isVisible(), qPrintable(object));
                    int words = 0;
                    qreal bottom = 0;
                    Verified::measure(surface, surface, words, bottom);
                    const qreal height = whole ? surface->height() : bottom;
                    const QRectF at = surface->mapRectToScene(QRectF(0, 0, surface->width(), std::min(surface->height(), height + 16)));
                    const QImage all = p.window.grabWindow();
                    const qreal dpr = all.devicePixelRatio();
                    QVERIFY(all.copy(QRectF(at.topLeft() * dpr, at.size() * dpr).toAlignedRect().intersected(all.rect()))
                                .save(QString("%1/%2-%3-%4.png").arg(to, name, width == 240 ? "240" : "full", light ? "light" : "dark")));
                    if (!light) sizes.write(QString("%1\t%2\t%3\t%4\n").arg(name).arg(width).arg(qRound(height)).arg(words).toUtf8());
                };
                take("needs-you-card", "queueNeedsCard:qrev1", true);
                take("stack-ready-card", "queueNeedsCard:sone1", true);
                QMetaObject::invokeMethod(p.view, "openReview", Q_ARG(QVariant, "qrev1"), Q_ARG(QVariant, false));
                take("review-box", "queueReviewCard", true);
                QMetaObject::invokeMethod(p.view, "fullDetails");
                take("drawer", "queueDrawer", false);
            }
    }

    // An answer lands between press and release. The cards are made anew for
    // it, so it waits for the release: the click counts.
    void aRefreshMidPressKeepsTheClick() {
        Panel p;
        p.open();
        const QPoint at = p.at("queueStackPr:sone1");
        QPointer<QQuickItem> button = p.find("queueStackPr:sone1");
        const int lists = p.daemon.listsShown;
        QTest::mousePress(&p.window, Qt::LeftButton, {}, at);
        p.daemon.state["qlos1"] = "ready";
        p.daemon.changed();
        QTRY_VERIFY(p.daemon.listsShown > lists);
        QTest::qWait(150);
        QVERIFY(button);
        QVERIFY(p.shown("queueReady:qlos1"));  // held back
        QTest::mouseRelease(&p.window, Qt::LeftButton, {}, at);
        QCOMPARE(p.text("queueStackPr:sone1"), kOpening);
        QTRY_COMPARE(p.daemon.count("queue_stack_pr"), 1);
        QTRY_VERIFY(!p.shown("queueReady:qlos1"));  // and shown after it
        QVERIFY(!p.model()->held());
    }

    // Open PR on two cards: both at work, each with its own outcome, and a
    // second click on either (a double click, after a refresh) sends nothing.
    void twoCardsAtOnce() {
        Panel p;
        p.daemon.units = {"sone1", "stwo2"};
        p.open();
        p.tap("queueStackPr:sone1");
        p.tap("queueStackPr:sone1");
        QCOMPARE(p.text("queueStackPr:sone1"), kOpening);
        QVERIFY(p.enabled("queueStackPr:stwo2"));
        p.tap("queueStackPr:stwo2");
        QCOMPARE(p.text("queueStackPr:stwo2"), kOpening);
        QTRY_COMPARE(p.daemon.waiting.size(), 2);
        p.shot("pr-two-at-once");
        p.daemon.changed();
        p.settle();
        QCOMPARE(p.text("queueStackPr:sone1"), kOpening);
        QVERIFY(!p.enabled("queueStackPr:sone1"));
        p.tap("queueStackPr:sone1");

        // The second fails: why, on its own card. The first is still at work.
        p.daemon.fail(1, "Couldn't push queue/qtwo2: rejected");
        QTRY_COMPARE(p.text("queueStackPrProblem:stwo2"), QString("Couldn't push queue/qtwo2: rejected"));
        QVERIFY(p.enabled("queueStackPr:stwo2"));
        QCOMPARE(p.text("queueStackPr:stwo2"), QString("Open PR"));
        QCOMPARE(p.text("queueStackPr:sone1"), kOpening);
        QVERIFY(!p.shown("queueStackPrProblem:sone1"));
        p.settle();
        QVERIFY(p.shown("queueStackPrProblem:stwo2"));  // a refresh doesn't take it away
        p.shot("pr-one-failed");

        // The first succeeds: not Open PR again in between, however slow
        // GitHub's answer is.
        p.daemon.remoteHeld = true;
        p.daemon.integ["sone1"] = published();
        p.daemon.ok(0, opened());
        QTRY_COMPARE(p.urls.urls, QStringList{"https://example.invalid/pull/9"});
        QCOMPARE(p.text("queueStackPr:sone1"), kChecking);
        QVERIFY(!p.enabled("queueStackPr:sone1"));
        p.daemon.releaseRemote();
        QTRY_COMPARE(p.text("queueStackPr:sone1"), QString("View PR"));
        QTRY_VERIFY(p.enabled("queueStackPr:sone1"));
        QCOMPARE(p.daemon.count("queue_stack_pr"), 2);
        // What the cards showed went with each.
        QCOMPARE(p.daemon.asked[0]["expect_commit"].toString(), QString("f00dfeed"));
        QCOMPARE(p.daemon.asked[0]["expect_base"].toString(), QString("main"));
    }

    // The card and the drawer offer the same PR: one click, both at work.
    void theDrawersButtonIsTheCards() {
        Panel p;
        p.open(1300);
        // A finished stack's item: its drawer, from Past runs' data.
        p.view->setProperty("selected", "qlos1");
        QTRY_VERIFY(p.view->property("drawerOpen").toBool());
        p.settle();
        QJsonObject v{{"unit", "sone1"}, {"kind", "stack"}, {"title", "x"}, {"status", "not_published"}, {"next_action", "open_pr"}};
        p.view->setProperty("detail", QVariantMap{{"id", "qlos1"}, {"integration", v.toVariantMap()}});
        QTRY_COMPARE(p.text("queueDrawerNext"), QString("Open PR"));
        p.tap("queueStackPr:sone1");
        QCOMPARE(p.text("queueDrawerNext"), kOpening);
        QVERIFY(!p.enabled("queueDrawerNext"));
        p.tap("queueDrawerNext");
        QTRY_COMPARE(p.daemon.waiting.size(), 1);
        QTest::qWait(100);
        QCOMPARE(p.daemon.count("queue_stack_pr"), 1);
    }

    // It offers the same fix, and the way to its agent while that's open.
    void theDrawerOffersTheFixToo() {
        Panel p;
        p.open(1300);
        p.view->setProperty("selected", "qlos1");
        QTRY_VERIFY(p.view->property("drawerOpen").toBool());
        p.settle();
        QJsonObject v{{"unit", "sone1"}, {"kind", "stack"}, {"title", "x"}, {"status", "not_published"}, {"next_action", "open_pr"},
                      {"candidate", QJsonObject{{"state", "conflict"}, {"headline", "Conflict with main · 1 file"},
                                                {"action", "start_fix"}, {"label", kFix}}}};
        auto show = [&] { p.view->setProperty("detail", QVariantMap{{"id", "qlos1"}, {"integration", v.toVariantMap()}}); };
        show();
        QTRY_COMPARE(p.text("queueDrawerNext"), kFix);
        QVERIFY(!p.find("queueMergeAction:sone1", p.find("queueDrawer"))->isVisible());  // one button, not two
        p.tap("queueDrawerNext");
        QTRY_COMPARE(p.daemon.count("queue_start_fix", "sone1"), 1);
        p.daemon.ok(0, {{"existing", false}, {"worktree", "/r/wt"}, {"argv", QJsonArray{"claude", "Fix it"}}});
        QTRY_COMPARE(p.agents.size(), 1);
        p.settle();
        v["fix_pane"] = "p2";
        show();
        QTRY_COMPARE(p.text("queueDrawerNext"), QString("Go to agent"));
        p.tap("queueDrawerNext");
        QTRY_COMPARE(p.wentTo, QStringList{"p2"});
        QCOMPARE(p.daemon.count("queue_start_fix"), 1);
    }

    // No answer in time, and cortlandd is at it still: nothing is sent
    // again, the card says it's being opened, then shows the PR.
    void prTimeoutWhileStillAtWork() {
        Panel p;
        p.open();
        QueueModel::setReplyTimeoutForTest(500);
        p.daemon.remoteHeld = true;
        p.tap("queueStackPr:sone1");
        p.daemon.integ["sone1"] = {{"publishing", true}};
        QTRY_COMPARE(p.daemon.remoteAsked, 1);
        QCOMPARE(p.text("queueStackPr:sone1"), kChecking);
        QVERIFY(!p.enabled("queueStackPr:sone1"));
        QVERIFY(p.text("queueStackPrProblem:sone1").contains("before anything is sent again"));
        p.shot("pr-timeout-checking");
        p.daemon.releaseRemote();
        QTRY_COMPARE(p.text("queueStackPr:sone1"), kOpening);
        QVERIFY(!p.enabled("queueStackPr:sone1"));
        QTRY_VERIFY(!p.shown("queueStackPrProblem:sone1"));
        p.daemon.integ["sone1"] = published();
        p.daemon.changed();
        QTRY_COMPARE(p.text("queueStackPr:sone1"), QString("View PR"));
        QCOMPARE(p.daemon.count("queue_stack_pr"), 1);
    }

    // No answer, and origin and GitHub can't be asked either: only Check
    // again, which sends no push. Once they say it isn't there, Open PR is
    // back with why, and goes with what the card shows by then.
    void prTimeoutNothingKnown() {
        Panel p;
        p.open();
        QueueModel::setReplyTimeoutForTest(400);
        p.daemon.remoteAnswers = false;
        p.tap("queueStackPr:sone1");
        QTRY_COMPARE(p.text("queueStackPr:sone1"), QString("Check again"));
        QVERIFY(p.enabled("queueStackPr:sone1"));
        QVERIFY(p.text("queueStackPrProblem:sone1").startsWith("Couldn't find out"));
        QVERIFY(p.shown("queueReady:qlos1"));  // the panel keeps what it had
        p.shot("pr-timeout-unsure");
        p.daemon.remoteAnswers = true;
        p.daemon.integ["sone1"] = {{"accepted", QJsonObject{{"commit", "beefcafe"}}}};
        p.settle();
        p.tap("queueStackPr:sone1");
        QTRY_COMPARE(p.text("queueStackPr:sone1"), QString("Open PR"));
        QCOMPARE(p.daemon.count("queue_stack_pr"), 1);
        QVERIFY(p.text("queueStackPrProblem:sone1").contains("You can try Open PR again"));
        p.settle();
        p.tap("queueStackPr:sone1");
        QTRY_COMPARE(p.daemon.count("queue_stack_pr"), 2);
        QCOMPARE(p.daemon.asked.last()["expect_commit"].toString(), QString("beefcafe"));
        QVERIFY(!p.shown("queueStackPrProblem:sone1"));
    }

    // It failed after the panel had stopped waiting: cortlandd kept why.
    void prFailureNobodyHeard() {
        Panel p;
        p.daemon.integ["sone1"] = {{"publish_error", "Couldn't push queue/qone1: rejected"}};
        p.open();
        QCOMPARE(p.text("queueStackPrProblem:sone1"), QString("The last try failed: Couldn't push queue/qone1: rejected"));
        QVERIFY(p.enabled("queueStackPr:sone1"));
    }

    // #83: a loose item accepted with a reviewer's draft fix waiting. Its
    // card and drawer offer no PR, and name the draft with Mark ready and
    // Drop. Once it's settled they offer the PR; a late draft of a fix takes
    // Push to PR away again, a preview's too, and keeps the PR's link.
    void looseHeldByDraftFix_data() {
        QTest::addColumn<int>("width");
        QTest::newRow("pane") << 1300;
        QTest::newRow("sidebar") << 360;
    }
    void looseHeldByDraftFix() {
        QFETCH(int, width);
        auto fixture = [](const char* id, const char* title, queue::State s, const char* fixOf, char commit) {
            queue::Item it;
            it.id = id;
            it.title = title;
            it.state = s;
            it.fixOf = fixOf;
            if (s == queue::State::Done) {
                it.branch = QString("queue/") + id;
                it.acceptedCommit = QString(40, commit);
            }
            return it;
        };
        using S = queue::State;
        Panel p;
        p.daemon.units.clear();
        queue::Item root = fixture("qfzna", "Explain lead changes on the card", S::Done, "", 'a');
        root.followups = QStringList{"qjdra"};
        p.daemon.loose = {root, fixture("qjdra", "Fix: Explain lead changes on the card", S::Draft, "qfzna", 'b')};
        p.open(width);
        auto shot = [&](const char* what) { p.shot(QString("loose-%1-%2").arg(what).arg(width)); };
        auto refresh = [&] {
            const int lists = p.daemon.listsShown;
            p.daemon.changed();
            QTRY_VERIFY(p.daemon.listsShown > lists);
            p.settle();
        };
        auto drawer = [&](bool open) {
            if (open) QMetaObject::invokeMethod(p.view, "select", Q_ARG(QVariant, "qfzna"));
            else QMetaObject::invokeMethod(p.view, "closeDrawer");
            QTest::qWait(350);
            p.settle();
        };
        // The card's own (hidden while held) has the same name.
        auto drawerText = [&](const char* name) {
            QQuickItem* i = p.find(name, p.find("queueDrawer"));
            return i && i->isVisible() ? i->property("text").toString() : QString();
        };
        const QStringList prButtons{"queueStackPr:qfzna", "queueStackPushAnyway:qfzna", "queueStackDiff:qfzna",
                                    "queueStackDismiss:qfzna", "queueDrawerNext", "queueDrawerPushAnyway"};
        auto noPr = [&] {
            for (const QString& b : prButtons)
                if (p.shown(b)) return b;
            return QString();
        };

        QVERIFY(p.shown("queueStackHeld:qfzna"));
        QCOMPARE(noPr(), QString());
        // Why it holds it: on the card, or in the sidebar on hover only.
        QCOMPARE(p.text("queueStackHeldReason:qjdra").contains("from its review, not marked ready"), width > 620);
        if (width < 620) {
            // Under the item, one line; its drawer lists the fix with its action.
            QCOMPARE(p.text("queueFixBadge:qfzna:text"), QString("1 fix open"));
            p.tap("queueFixBadge:qfzna");
            QTRY_COMPARE(p.view->property("selected").toString(), QString("qfzna"));
            QTest::qWait(350);
            QVERIFY(p.enabled("queueDrawerFixReady:qjdra"));
            QVERIFY(p.text("queueDrawerFixStatus:qjdra").startsWith("qjdra · Draft"));
            shot("fixes-drawer");
            drawer(false);
        }
        shot("held-card");
        p.tap("queueStackHeldTitle:qjdra");  // its drawer
        QTRY_COMPARE(p.view->property("selected").toString(), QString("qjdra"));
        drawer(false);
        p.tap("queueStackHeldReady:qjdra");
        QTRY_COMPARE(p.daemon.count("queue_ready", "qjdra"), 1);
        p.daemon.fail(0, "not now");
        QTRY_VERIFY(p.enabled("queueStackHeldReady:qjdra"));
        p.tap("queueStackHeldDrop:qjdra");
        p.tap("queueStackHeldDrop:qjdra");
        QTRY_COMPARE(p.daemon.count("queue_drop", "qjdra"), 1);
        drawer(true);
        QVERIFY(drawerText("queueNextWhy:qfzna").contains("qjdra"));
        QCOMPARE(noPr(), QString());
        shot("held-drawer");

        // Dropped: Open PR, in both.
        p.daemon.loose[1].state = S::Dropped;
        p.daemon.ok(1);
        refresh();
        QTRY_COMPARE(p.text("queueDrawerNext"), QString("Open PR"));
        drawer(false);
        QVERIFY(!p.shown("queueStackHeld:qfzna"));
        QCOMPARE(p.text("queueStackPr:qfzna"), QString("Open PR"));
        shot("ready-card");

        // On PR #83, a fix accepted since, and someone else pushed: previewed.
        queue::Item& it = p.daemon.loose[0];
        it.prUrl = "https://example.invalid/pull/83";
        it.prBranch = it.branch;
        it.publishedCommit = it.acceptedCommit;
        p.daemon.remoteHead = QString(40, 'b');
        p.daemon.loose[1] = fixture("qfixa", "Fix: Explain lead changes on the card", S::Done, "qfzna", 'c');
        refresh();
        QCOMPARE(p.text("queueStackPr:qfzna"), QString("Preview update"));
        p.tap("queueStackPr:qfzna");
        QTRY_COMPARE(p.daemon.count("queue_stack_pr"), 1);
        p.daemon.ok(2, {{"preview", true}, {"remote_head", p.daemon.remoteHead}, {"commit", QString(40, 'c')}});
        QTRY_COMPARE(p.text("queueStackPushAnyway:qfzna"), QString("Update PR"));

        // A late draft of that fix.
        p.daemon.loose << fixture("qfixb", "Fix: Fix: Explain lead changes on the card", S::Draft, "qfixa", 'd');
        refresh();
        QCOMPARE(noPr(), QString());
        QCOMPARE(p.text("queueStackHeldPr:qfzna"), QString("PR #83 is open"));
        shot("late-draft-card");
        p.tap("queueStackHeldPr:qfzna");
        QTRY_COMPARE(p.urls.urls, QStringList{"https://example.invalid/pull/83"});
        drawer(true);
        QCOMPARE(noPr(), QString());
        QVERIFY(drawerText("queueNextPr:qfzna").contains("PR #83"));
        shot("late-draft-drawer");
        drawer(false);

        // Accepted: its own preview, not the one from before it.
        p.daemon.loose[2] = fixture("qfixb", "Fix: Fix: Explain lead changes on the card", S::Done, "qfixa", 'd');
        refresh();
        QCOMPARE(p.text("queueStackPr:qfzna"), QString("Preview update"));
        QVERIFY(!p.shown("queueStackPushAnyway:qfzna"));
        p.daemon.loose[0].publishedCommit = p.daemon.remoteHead;
        refresh();
        QCOMPARE(p.text("queueStackPr:qfzna"), QString("Update PR"));
        shot("push-card");
        p.tap("queueStackPr:qfzna");
        QTRY_COMPARE(p.daemon.count("queue_stack_pr"), 2);
        QCOMPARE(p.daemon.asked.last()["expect_commit"].toString(), QString(40, 'd'));
    }

    // The sidebar's card says where its PR stands in a headline: why, and
    // what's left, are on hover and in the drawer. With no button to say
    // what's next, the why stays, in two lines at most. The pane has it all.
    void sidebarCardIsBrief_data() {
        QTest::addColumn<int>("width");
        QTest::newRow("pane") << 1000;
        QTest::newRow("sidebar") << 360;
    }
    void sidebarCardIsBrief() {
        QFETCH(int, width);
        const bool brief = width < 620;
        const QString why = "Phase 2 was accepted after the PR was opened. Push to PR adds it to the same branch, and nothing else changes. "
                            "GitHub runs its checks again once it's there.";
        const QJsonObject pr{{"url", "https://example.invalid/pull/9"}, {"number", 9}, {"state", "OPEN"}};
        const QJsonArray left{QJsonObject{{"id", "qone1"}, {"kind", "phase"}, {"title", "Item qone1"}, {"in", "nowhere"}}};
        Panel p;
        p.daemon.integ["sone1"] = {{"status", "outstanding"}, {"next_action", "push_to_pr"}, {"pr", pr},
                                   {"reason", why}, {"outstanding", left}};
        p.open(width);
        QCOMPARE(p.text("queueNextHeadline:sone1"), QString("PR is missing 1 accepted item"));
        QCOMPARE(p.text("queueStackPr:sone1"), QString("Update PR"));
        QCOMPARE(p.text("queueNextWhy:sone1"), brief ? QString() : why);
        QCOMPARE(p.shown("queueNextRemains:qone1"), !brief);
        p.shot(QString("next-push-%1").arg(width));

        // Nothing to press: the why shows.
        p.daemon.integ["sone1"] = {{"status", "in_progress"}, {"next_action", "wait"}, {"reason", why}};
        p.daemon.changed();
        QTRY_VERIFY(!p.shown("queueStackPr:sone1"));
        p.settle();
        QCOMPARE(p.text("queueNextWhy:sone1"), why);
        QVERIFY(p.find("queueNextWhy:sone1")->property("lineCount").toInt() <= (brief ? 2 : 100));
        p.shot(QString("next-wait-%1").arg(width));
    }

    // Commits of a fix you started: the card says how many, and Update PR
    // sends the tip it showed. Accepted, the drawer says they weren't reviewed.
    void fixCommitsOfferUpdatePr_data() {
        QTest::addColumn<int>("width");
        QTest::newRow("pane") << 1300;
        QTest::newRow("sidebar") << 360;
    }
    void fixCommitsOfferUpdatePr() {
        QFETCH(int, width);
        const QString a(40, 'a'), tip(40, 'b');
        Panel p;
        p.open(width);
        QJsonObject v = published();
        v["status"] = "fix_commits";
        v["next_action"] = "push_to_pr";
        v["accepted"] = QJsonObject{{"commit", a}};
        v["fix"] = QJsonObject{{"tip", tip}, {"commits", 1}, {"text", queue::fixCommitsText(1)}};
        p.daemon.integ["sone1"] = v;
        p.daemon.changed();
        QTRY_COMPARE(p.text("queueNextHeadline:sone1"), QString("1 new commit from your fix"));
        p.settle();
        QCOMPARE(p.text("queueStackPr:sone1"), QString("Update PR"));
        p.shot(QString("fix-commits-card-%1").arg(width));
        p.tap("queueStackPr:sone1");
        QTRY_COMPARE(p.daemon.count("queue_stack_pr", "sone1"), 1);
        QCOMPARE(p.daemon.asked.last()["expect_commit"].toString(), tip);

        p.daemon.integ["sone1"] = published();
        p.daemon.extra["qone1"] = QJsonObject{
            {"accepted_commit", tip}, {"accepted_by", "you"}, {"reviewed_commit", a},
            {"reviews", QJsonArray{QJsonObject{{"round", 1}, {"verdict", "accept"}, {"label", "accept"}, {"text", "Reads well."},
                                               {"by", "agent"}, {"action", "accepted"}, {"at", "2026-12-21T10:00:00Z"}},
                                   QJsonObject{{"verdict", ""}, {"label", "not reviewed"}, {"text", queue::fixHistoryText(1, a, tip)},
                                               {"by", "you"}, {"action", "fix_accepted"}, {"at", "2026-12-21T11:00:00Z"}}}}};
        p.daemon.ok(0, {{"url", "https://example.invalid/pull/9"}, {"accepted_commit", tip}});
        p.settle();
        QMetaObject::invokeMethod(p.view, "selectPast", Q_ARG(QVariant, "qone1"));
        QTRY_COMPARE(p.text("queueDrawerExceptions:0:text"), QString("Commits since aaaaaaa are from a fix, not reviewed"));
        QTest::qWait(350);
        p.shot(QString("fix-accepted-drawer-%1").arg(width));
    }

    // Its work conflicts with main: the card says with what and in how many
    // files, once, and Fix with an agent is the one button in Open PR's place.
    // Which files is the drawer's (and the tooltip's) at any width. A click
    // opens the agent cortlandd answers with, or goes to the open one.
    void conflictOffersOneFix_data() {
        QTest::addColumn<int>("width");
        QTest::newRow("pane") << 1300;
        QTest::newRow("sidebar") << 360;
    }
    void conflictOffersOneFix() {
        QFETCH(int, width);
        queue::CandidateFacts f;
        f.branch = "queue/qone1";
        f.head = f.branchTip = "f00dfeed";
        f.targetBranch = "main";
        f.target = "9d497a9000";
        f.targetHere = f.fresh = f.trial.ok = true;
        for (const char* path : {"tools/daemon/daemonqueue_integration.cpp", "src/QueueView.qml", "docs/queue.md"})
            f.trial.files << QJsonObject{{"path", path}, {"kind", "contents"}, {"why", "both changed the same lines"},
                                         {"target", QJsonArray{"42aa83e Move to draft"}}, {"accepted", QJsonArray{"437bc26 Clear unsent mail"}}};
        const QJsonObject conflict{{"candidate", queue::candidateView(f)}};
        Panel p;
        p.open(width);
        QCOMPARE(p.text("queueStackPr:sone1"), kOpenPr);
        // Open PR finds it out: refused, then the card says it, not both.
        p.tap("queueStackPr:sone1");
        QTRY_COMPARE(p.daemon.count("queue_stack_pr"), 1);
        p.daemon.integ["sone1"] = conflict;
        p.daemon.fail(0, "Nothing was pushed: it conflicts with main in 3 files.");
        QTRY_COMPARE(p.text("queueStackPr:sone1"), kFix);
        p.settle();
        QCOMPARE(p.text("queueStackPrProblem:sone1"), QString());
        QMetaObject::invokeMethod(p.view, "say", Q_ARG(QVariant, ""), Q_ARG(QVariant, false));
        QCOMPARE(p.text("queueNextHeadline:sone1"), QString("Conflict with main · 3 files"));
        QVERIFY(!p.find("queueNextHeadline:sone1")->property("truncated").toBool());
        QCOMPARE(p.find("queueNextHeadline:sone1")->property("lineCount").toInt(), 1);
        QVERIFY(!p.shown("queueMerge:sone1") && !p.shown("queueMergeAction:sone1"));  // one line and one button, not two
        QVERIFY(!p.shown("queueMergeLine:0") && !p.shown("queueMergeWhy:sone1"));
        p.shot(QString("conflict-card-%1").arg(width));

        // The drawer has every file.
        QMetaObject::invokeMethod(p.view, "selectPast", Q_ARG(QVariant, "qone1"));
        QTRY_VERIFY(p.shown("queueDrawerIntegration"));
        QTest::qWait(350);
        QQuickItem* drawer = p.find("queueDrawer");
        for (int i = 0; i < 3; ++i) {
            QQuickItem* line = p.find(QString("queueMergeLine:%1").arg(i), drawer);
            QVERIFY(line && line->isVisible());
            QVERIFY(line->property("text").toString().contains(f.trial.files[i].toObject()["path"].toString()));
        }
        QVERIFY(!p.find("queueMergeAction:sone1", drawer)->isVisible());  // read only: no fix from here
        QVERIFY(p.find("queueNextHeadline:sone1", drawer)->isVisible());
        QVERIFY(!p.find("queueMergeHeadline:sone1", drawer)->isVisible());  // the same words, said once
        p.shot(QString("conflict-drawer-%1").arg(width));
        QMetaObject::invokeMethod(p.view, "closeDrawer");
        QTest::qWait(350);

        p.tap("queueStackPr:sone1");
        p.tap("queueStackPr:sone1");
        QTRY_COMPARE(p.daemon.count("queue_start_fix", "sone1"), 1);
        QVERIFY(!p.enabled("queueStackPr:sone1"));
        p.daemon.ok(1, {{"existing", false}, {"worktree", "/r/wt"}, {"argv", QJsonArray{"claude", "Fix it"}}});
        QTRY_COMPARE(p.agents.size(), 1);
        QCOMPARE(p.agents[0], (QVariantList{"/r/wt", QVariantList{"claude", "Fix it"}, "Fix · Stack sone1"}));
        QCOMPARE(p.daemon.count("queue_start_fix"), 1);
        QVERIFY(p.wentTo.isEmpty());
        QCOMPARE(p.notice(), QString());
        // Open already, though the card hadn't heard: its pane.
        p.settle();
        p.tap("queueStackPr:sone1");
        QTRY_COMPARE(p.daemon.count("queue_start_fix"), 2);
        p.daemon.ok(2, {{"existing", true}, {"pane", "p1"}});
        QTRY_COMPARE(p.wentTo, QStringList{"p1"});
        QCOMPARE(p.agents.size(), 1);
        // Refused: why stays beside the button, and it's offered again.
        p.settle();
        p.tap("queueStackPr:sone1");
        QTRY_COMPARE(p.daemon.count("queue_start_fix"), 3);
        const QString no = "Nothing was started: /r/wt has uncommitted changes (a.txt). Commit or remove them first";
        p.daemon.fail(3, no);
        QTRY_COMPARE(p.text("queueStackPrProblem:sone1"), no);
        p.daemon.changed();
        p.settle();
        QCOMPARE(p.text("queueStackPrProblem:sone1"), no);
        QVERIFY(p.enabled("queueStackPr:sone1"));
        QCOMPARE(p.daemon.count("queue_stack_pr"), 1);

        // Its agent's tab is open: the button goes there and asks nothing.
        QJsonObject open = conflict;
        open["fix_pane"] = "p2";
        p.daemon.integ["sone1"] = open;
        p.daemon.changed();
        QTRY_COMPARE(p.text("queueStackPr:sone1"), QString("Go to agent"));
        p.settle();
        QCOMPARE(p.text("queueNextHeadline:sone1"), QString("Conflict with main · 3 files"));
        QVERIFY(!p.shown("queueStackPrProblem:sone1") && !p.shown("queueMergeAction:sone1"));
        QMetaObject::invokeMethod(p.view, "say", Q_ARG(QVariant, ""), Q_ARG(QVariant, false));
        p.shot(QString("conflict-go-to-agent-%1").arg(width));
        p.tap("queueStackPr:sone1");
        QTRY_COMPARE(p.wentTo, (QStringList{"p1", "p2"}));
        QCOMPARE(p.daemon.count("queue_start_fix"), 3);

        // On its PR already: the same one line and one button, and the PR's
        // own line still opens it.
        QJsonObject onPr = published();
        onPr["candidate"] = conflict["candidate"];
        p.daemon.integ["sone1"] = onPr;
        p.daemon.changed();
        QTRY_VERIFY(p.text("queueNextPr:sone1").startsWith("PR #9"));
        p.settle();
        QCOMPARE(p.text("queueNextHeadline:sone1"), QString("Conflict with main · 3 files"));
        QCOMPARE(p.text("queueStackPr:sone1"), kFix);
        QVERIFY(!p.shown("queueMerge:sone1"));
        p.shot(QString("pr-conflict-%1").arg(width));
        p.tap("queueStackPr:sone1");
        QTRY_COMPARE(p.daemon.count("queue_start_fix"), 4);
    }

    // With its PR open the card stays: the PR, one line saying how it does on
    // GitHub, and one filled button. Each check is the drawer's. Fix with
    // an agent asks once a click, and opens the agent; it never pushes.
    void openPrSaysHowItDoes_data() {
        QTest::addColumn<int>("width");
        QTest::newRow("pane") << 1300;
        QTest::newRow("sidebar") << 360;
    }
    void openPrSaysHowItDoes() {
        QFETCH(int, width);
        auto check = [](const char* name, const char* status, const char* conclusion) {
            return QJsonObject{{"__typename", "CheckRun"}, {"name", name}, {"status", status}, {"conclusion", conclusion},
                               {"detailsUrl", QString("https://example.invalid/checks/%1").arg(name)}};
        };
        Panel p;
        auto set = [&](const QJsonArray& rollup, const QString& mergeState = "CLEAN", const QString& mergeable = "MERGEABLE") {
            QString state;
            const QJsonArray checks = queue::prChecksFrom(rollup, &state);
            QJsonObject v = published();
            QJsonObject pr = v["pr"].toObject();
            pr["head"] = "f00dfeed";
            pr["base"] = "main";
            pr["branch"] = "queue/qone1";
            pr["merge_state"] = mergeState;
            pr["mergeable"] = mergeable;
            pr["ci"] = QJsonObject{{"state", state}, {"checks", checks}};
            v["pr"] = pr;
            v["reason"] = "PR #9 has f00dfee, everything accepted";
            p.daemon.integ["sone1"] = v;
        };
        auto refresh = [&] {
            const int lists = p.daemon.listsShown;
            p.daemon.changed();
            QTRY_VERIFY(p.daemon.listsShown > lists);
            p.settle();
        };
        const QString headline = "queueNextHeadline:sone1", button = "queueStackPr:sone1";
        // Short headlines stay on one line; longer ones wrap cleanly to at most two
        // under wider offscreen fonts. Nothing beside it but the PR; one filled button.
        auto calm = [&](const QString& line, const QString& label) {
            QCOMPARE(p.text(headline), line);
            const int lines = p.find(headline)->property("lineCount").toInt();
            QVERIFY2(lines >= 1 && lines <= (line.size() > 36 ? 2 : 1), qPrintable(QString("%1: %2 lines").arg(line).arg(lines)));
            QCOMPARE(p.text(button), label);
            QVERIFY(p.find(button)->property("primary").toBool());
            QVERIFY(p.shown("queueStackDismiss:sone1") && !p.find("queueStackDismiss:sone1")->property("primary").toBool());
            for (const char* gone : {"queueNextWhy:sone1", "queueMerge:sone1", "queueCi:sone1", "queueStackBranch:sone1", "queueStackPhase:qone1"})
                QVERIFY2(!p.shown(gone), gone);
        };
        p.daemon.ready["sone1"] = {{"phases", QJsonArray{QJsonObject{{"id", "qone1"}, {"label", "1 · tokens"}, {"accepted_by", "you"}}}}};

        set({check("build", "COMPLETED", "SUCCESS"), check("app-tests", "IN_PROGRESS", "")});
        p.open(width);
        calm("CI running", "View PR");
        QCOMPARE(p.text("queueNextPr:sone1"), QString("PR #9 · queue/qone1"));
        QVERIFY(p.text("queueNeedsCount").startsWith("1 PR open"));
        p.shot(QString("pr-ci-running-%1").arg(width));

        set({check("build", "COMPLETED", "SUCCESS"), check("app-tests", "COMPLETED", "SUCCESS")});
        refresh();
        calm("All checks passed · Ready to merge", "View PR");
        p.shot(QString("pr-ci-passed-%1").arg(width));
        p.tap(button);
        QTRY_COMPARE(p.urls.urls, QStringList{"https://example.invalid/pull/9"});
        // Passing isn't ready to merge while GitHub holds it.
        set({check("build", "COMPLETED", "SUCCESS")}, "BLOCKED");
        refresh();
        calm("All checks passed · GitHub blocks the merge", "View PR");
        // GitHub's word on a conflict, where git here had no say.
        set({check("build", "COMPLETED", "SUCCESS")}, "DIRTY", "CONFLICTING");
        refresh();
        calm("Conflict with main", kFix);

        set({check("build", "COMPLETED", "SUCCESS"), check("app-tests", "COMPLETED", "FAILURE")});
        refresh();
        calm("CI failed · app-tests", kFix);
        p.shot(QString("pr-ci-failed-%1").arg(width));
        // The drawer has each check, the failed one first.
        QMetaObject::invokeMethod(p.view, "selectPast", Q_ARG(QVariant, "qone1"));
        QTRY_VERIFY(p.shown("queueDrawerIntegration"));
        QTest::qWait(350);
        QQuickItem* drawer = p.find("queueDrawer");
        QCOMPARE(p.find("queueCiCheck:0", drawer)->property("text").toString(), QString("• app-tests: failed"));
        QCOMPARE(p.find("queueCiCheck:1", drawer)->property("text").toString(), QString("• build: passed"));
        p.shot(QString("pr-ci-drawer-%1").arg(width));
        QMetaObject::invokeMethod(p.view, "closeDrawer");
        QTest::qWait(350);

        p.tap(button);
        p.tap(button);
        QTRY_COMPARE(p.daemon.count("queue_start_fix", "sone1"), 1);
        QVERIFY(!p.enabled(button));
        p.daemon.ok(0, {{"existing", false}, {"worktree", "/r/wt"}, {"argv", QJsonArray{"claude", "Fix it"}}});
        QTRY_COMPARE(p.agents.size(), 1);
        QCOMPARE(p.daemon.count("queue_start_fix"), 1);
        p.settle();
        p.tap(button);
        QTRY_COMPARE(p.daemon.count("queue_start_fix"), 2);
        const QString no = "Nothing was started: someone else pushed to it";
        p.daemon.fail(1, no);
        QTRY_COMPARE(p.text("queueStackPrProblem:sone1"), no);
        refresh();  // as after every refusal: it's still why
        QCOMPARE(p.text("queueStackPrProblem:sone1"), no);
        QCOMPARE(p.daemon.count("queue_stack_pr"), 0);
        // Its agent's tab is open: the check is still what's wrong.
        p.daemon.integ["sone1"]["fix_pane"] = "p1";
        refresh();
        calm("CI failed · app-tests", "Go to agent");
        QVERIFY(!p.shown("queueStackPrProblem:sone1"));
        p.tap(button);
        QTRY_COMPARE(p.wentTo, QStringList{"p1"});
        QCOMPARE(p.daemon.count("queue_start_fix"), 2);

        // Merged: the card is gone.
        p.daemon.integ["sone1"] = {{"status", "merged"}, {"next_action", "none"}};
        refresh();
        QVERIFY(!p.find("queueNeedsCard:sone1"));
    }

    // Checks GitHub stopped: what that means and Re-run CI, which asks once a
    // click; beside Fix with an agent for one that failed. Why GitHub refused
    // stays, on the card and in the drawer.
    void stoppedChecksAreReRun_data() {
        QTest::addColumn<int>("width");
        QTest::newRow("pane") << 1300;
        QTest::newRow("sidebar") << 360;
    }
    void stoppedChecksAreReRun() {
        QFETCH(int, width);
        const QString url = "https://github.com/o/r/actions/runs/7/job/%1", why = "This workflow run cannot be retried";
        auto check = [&](const char* name, const char* conclusion, int id) {
            return QJsonObject{{"__typename", "CheckRun"}, {"name", name}, {"status", "COMPLETED"}, {"conclusion", conclusion}, {"detailsUrl", url.arg(id)}};
        };
        Panel p;
        auto set = [&](const QJsonArray& rollup, const QHash<QString, queue::Rerun>& reruns = {}) {
            queue::RemotePr pr;
            pr.checkList = queue::withStopReasons(queue::prChecksFrom(rollup, &pr.checks), {{url.arg(1), {true, "Linux"}}});
            pr = queue::withReruns(pr, reruns);
            QJsonObject v = published(), o = v["pr"].toObject();
            for (const auto& [k, x] : {std::pair("head", "f00dfeed"), std::pair("base", "main"), std::pair("branch", "queue/qone1")}) o[k] = x;
            o["ci"] = QJsonObject{{"state", pr.checks}, {"checks", pr.checkList}};
            v["pr"] = o;
            v["reason"] = "PR #9 has f00dfee, everything accepted";
            p.daemon.integ["sone1"] = v;
        };
        auto refresh = [&] {
            const int lists = p.daemon.listsShown;
            p.daemon.changed();
            QTRY_VERIFY(p.daemon.listsShown > lists);
            p.settle();
        };
        const QString headline = "queueNextHeadline:sone1", note = "queueNextNote:sone1", button = "queueStackPr:sone1",
                      also = "queueStackAlso:sone1", problem = "queueStackPrProblem:sone1", rerun = "Re-run CI";
        p.daemon.ready["sone1"] = {{"phases", QJsonArray{QJsonObject{{"id", "qone1"}, {"label", "1 · tokens"}, {"accepted_by", "you"}}}}};
        auto shot = [&](const char* name) { p.shot(QString("rerun-%1-%2").arg(name).arg(width)); };

        const QJsonArray unstarted{check("linux", "CANCELLED", 1)};
        set(unstarted);
        p.open(width);
        QCOMPARE(p.text(headline), QString("GitHub couldn't find a Linux runner"));
        QCOMPARE(p.text(note), QString("Your tests never started. Nothing is wrong with the code."));
        QVERIFY(!p.find(note)->property("truncated").toBool());
        QCOMPARE(p.text(button), rerun);
        QVERIFY(p.find(button)->property("primary").toBool() && !p.shown(also));
        shot("no-runner");
        p.tap(button);
        p.tap(button);
        QTRY_COMPARE(p.daemon.count("queue_rerun_ci", "sone1"), 1);
        QCOMPARE(p.text(button), QString("Re-running CI…"));
        QVERIFY(!p.enabled(button));
        // Refused: said at once, and still once cortlandd's own record says it.
        p.daemon.fail(0, "Re-run CI failed: " + why);
        QTRY_COMPARE(p.text(problem), "Re-run CI failed: " + why);
        set(unstarted, {{url.arg(1), {1, why}}});
        refresh();
        QCOMPARE(p.text(problem), "Re-run CI failed: " + why);
        QCOMPARE(p.text(button), rerun);
        shot("refused");
        p.tap(button);
        QTRY_COMPARE(p.daemon.count("queue_rerun_ci"), 2);
        QVERIFY(!p.shown(problem));
        p.daemon.ok(1, {{"unit", "sone1"}, {"ci", "pending"}, {"runs", QJsonArray{"7"}}});
        QTRY_COMPARE(p.notice(), QString("GitHub is running the checks again."));
        set(unstarted, {{url.arg(1), {1, {}}}});
        refresh();
        QCOMPARE(p.text(headline), QString("CI running"));
        QVERIFY(!p.shown(problem) && !p.shown(note) && p.text(button) == "View PR");

        set({check("app", "CANCELLED", 2), check("docs", "CANCELLED", 3)});
        refresh();
        QCOMPARE(p.text(headline), QString("CI was cancelled · app +1"));
        QVERIFY(!p.shown(note));
        shot("cancelled");

        // One that failed: the fix is the filled button, the re-run beside it.
        const QJsonArray failed{check("linux", "CANCELLED", 1), check("lint", "FAILURE", 4)};
        set(failed);
        refresh();
        QCOMPARE(p.text(headline), QString("CI failed · lint"));
        QCOMPARE(p.text(button), kFix);
        QCOMPARE(p.text(also), rerun);
        QVERIFY(p.find(button)->property("primary").toBool() && !p.find(also)->property("primary").toBool());
        const QPoint a = p.at(button), b = p.at(also);
        QVERIFY(b.y() > a.y() || b.x() > a.x());
        QVERIFY(p.find(also)->mapToScene(QPointF(p.find(also)->width(), 0)).x() <= width);
        shot("failed");
        p.tap(also);
        QTRY_COMPARE(p.daemon.count("queue_rerun_ci"), 3);
        QCOMPARE(p.text(also), QString("Re-running CI…"));
        QCOMPARE(p.text(button), kFix);
        QVERIFY(!p.enabled(button) && !p.enabled(also));
        p.daemon.fail(2, "Re-run CI failed: " + why);
        set(failed, {{url.arg(4), {1, why}}});
        refresh();
        QTRY_COMPARE(p.text(problem), "Re-run CI failed: " + why);
        shot("failed-refused");
        QCOMPARE(p.daemon.count("queue_start_fix"), 0);

        // The drawer says and offers the same, with why for each check.
        p.view->setProperty("selected", "qlos1");
        QTRY_VERIFY(p.view->property("drawerOpen").toBool());
        p.settle();
        QJsonObject shown = p.daemon.integ["sone1"];
        shown["unit"] = "sone1";
        shown["accepted"] = QJsonObject{{"commit", "f00dfeed"}};
        p.view->setProperty("detail", QVariantMap{{"id", "qlos1"}, {"integration", shown.toVariantMap()}});
        QTRY_VERIFY(p.shown("queueDrawerIntegration"));
        QTest::qWait(350);
        QQuickItem* drawer = p.find("queueDrawer");
        QCOMPARE(p.find(headline, drawer)->property("text").toString(), QString("CI failed · lint"));
        QCOMPARE(p.find("queueCiCheck:0", drawer)->property("text").toString(), QString("• lint: failed"));
        QCOMPARE(p.find("queueCiCheck:1", drawer)->property("text").toString(), QString("• linux: no Linux runner found"));
        QCOMPARE(p.text("queueDrawerNext"), kFix);
        QCOMPARE(p.text("queueDrawerAlso"), rerun);
        QCOMPARE(p.text("queueDrawerPrProblem"), "Re-run CI failed: " + why);
        shot("drawer");
        p.tap("queueDrawerAlso");
        QTRY_COMPARE(p.daemon.count("queue_rerun_ci", "sone1"), 4);
        p.daemon.ok(3, {{"unit", "sone1"}, {"ci", "pass"}, {"runs", QJsonArray{}}});
        QTRY_COMPARE(p.notice(), QString("Nothing was re-run: all checks passed by now."));
        QMetaObject::invokeMethod(p.view, "closeDrawer");
        QTest::qWait(350);

        // Its agent's tab is open: that alone.
        p.daemon.integ["sone1"]["fix_pane"] = "p1";
        refresh();
        QCOMPARE(p.text(button), QString("Go to agent"));
        QVERIFY(!p.shown(also) && !p.shown(problem));

        // No gh: it can't be clicked, and the note says why, whole.
        p.daemon.gh = false;
        set(unstarted);
        p.model()->refresh();
        refresh();
        QTRY_VERIFY(p.shown(button) && !p.enabled(button));
        QVERIFY2(p.text(note).endsWith("Re-run CI needs the GitHub CLI (gh) on cortlandd's PATH"), qPrintable(p.text(note)));
        QVERIFY(!p.find(note)->property("truncated").toBool());
        shot("no-gh");
    }

    // Update branch, for a PR behind its base: after the card's own buttons,
    // never the filled one, asked for once a click, and what came of it.
    void aPrBehindIsUpdated_data() { stoppedChecksAreReRun_data(); }
    void aPrBehindIsUpdated() {
        QFETCH(int, width);
        const QString why = "Update branch failed: merge conflict between base and head", working = "Updating branch…";
        Panel p;
        auto set = [&](const char* conclusion, const QJsonObject& more = {}, const char* state = "BEHIND") {
            QJsonObject v = published(), o = v["pr"].toObject();
            QString ci;
            const QJsonArray checks = queue::prChecksFrom(
                {QJsonObject{{"__typename", "CheckRun"}, {"name", "test"}, {"status", "COMPLETED"}, {"conclusion", conclusion}}}, &ci);
            for (const auto& [k, x] : {std::pair("head", "f00dfeed"), std::pair("base", "main"), std::pair("branch", "queue/qone1"),
                                       std::pair("merge_state", state)}) o[k] = x;
            o["ci"] = QJsonObject{{"state", ci}, {"checks", checks}};
            for (auto i = more.begin(); i != more.end(); ++i) o[i.key()] = i.value();
            v["pr"] = o;
            v["reason"] = "PR #9 has f00dfee, everything accepted";
            p.daemon.integ["sone1"] = v;
        };
        auto refresh = [&] {
            const int lists = p.daemon.listsShown;
            p.daemon.changed();
            QTRY_VERIFY(p.daemon.listsShown > lists);
            p.settle();
        };
        auto after = [&](const QString& a, const QString& b) {
            const QPoint x = p.at(a), y = p.at(b);
            return (y.y() > x.y() || y.x() > x.x()) && p.find(b)->mapToScene(QPointF(p.find(b)->width(), 0)).x() <= width;
        };
        const QString button = "queueStackPr:sone1", also = "queueStackAlso:sone1", update = "queueStackUpdate:sone1",
                      problem = "queueStackPrProblem:sone1";
        p.daemon.ready["sone1"] = {{"phases", QJsonArray{QJsonObject{{"id", "qone1"}, {"label", "1 · tokens"}, {"accepted_by", "you"}}}}};
        auto shot = [&](const char* name) { p.shot(QString("update-%1-%2").arg(name).arg(width)); };

        set("SUCCESS", {}, "CLEAN");
        p.open(width);
        QCOMPARE(p.text(button), QString("View PR"));
        QVERIFY(!p.shown(update));
        set("SUCCESS");
        refresh();
        QCOMPARE(p.text(button), QString("View PR"));
        QCOMPARE(p.text(update), QString("Update branch"));
        QVERIFY(!p.find(update)->property("primary").toBool() && after(button, update));
        shot("behind");
        p.tap(update);
        p.tap(update);
        QTRY_COMPARE(p.daemon.count("queue_update_branch", "sone1"), 1);
        QCOMPARE(p.text(update), working);
        QCOMPARE(p.text(button), QString("View PR"));
        QVERIFY(!p.enabled(update));
        // Refused: said at once, and still once cortlandd's own record says it.
        p.daemon.fail(0, why);
        QTRY_COMPARE(p.text(problem), why);
        set("SUCCESS", {{"update_error", "merge conflict between base and head"}});
        refresh();
        QCOMPARE(p.text(problem), why);
        QVERIFY(p.enabled(update));
        shot("refused");
        p.tap(update);
        QTRY_COMPARE(p.daemon.count("queue_update_branch"), 2);
        QVERIFY(!p.shown(problem));
        // GitHub is at it, until its merge is there.
        set("SUCCESS", {{"updating", true}});
        p.daemon.ok(1, {{"unit", "sone1"}, {"updating", true}});
        refresh();
        QCOMPARE(p.text(update), working);
        QVERIFY(!p.enabled(update) && p.enabled(button) && !p.shown(problem));
        shot("updating");

        set("FAILURE");
        refresh();
        QCOMPARE(p.text(button) + "/" + p.text(also) + "/" + p.text(update), kFix + "/Re-run CI/Update branch");
        QVERIFY(p.find(button)->property("primary").toBool() && !p.find(update)->property("primary").toBool());
        QVERIFY(after(button, also) && after(also, update));
        QVERIFY(p.text("queueNextNote:sone1").endsWith("try updating PR #9's branch from main first"));
        shot("ci-failed");

        p.view->setProperty("selected", "qlos1");
        QTRY_VERIFY(p.view->property("drawerOpen").toBool());
        p.settle();
        QJsonObject shown = p.daemon.integ["sone1"];
        shown["unit"] = "sone1";
        shown["accepted"] = QJsonObject{{"commit", "f00dfeed"}};
        p.view->setProperty("detail", QVariantMap{{"id", "qlos1"}, {"integration", shown.toVariantMap()}});
        QTRY_VERIFY(p.shown("queueDrawerIntegration"));
        QTest::qWait(350);
        QCOMPARE(p.text("queueDrawerUpdate"), QString("Update branch"));
        QVERIFY(after("queueDrawerNext", "queueDrawerAlso") && after("queueDrawerAlso", "queueDrawerUpdate"));
        shot("drawer");
        p.tap("queueDrawerUpdate");
        QTRY_COMPARE(p.daemon.count("queue_update_branch", "sone1"), 3);
        QCOMPARE(p.text("queueDrawerUpdate"), working);
        p.daemon.ok(2, {{"unit", "sone1"}, {"updating", true}});
        QTRY_COMPARE(p.notice(), QString("GitHub is updating the branch."));
        QMetaObject::invokeMethod(p.view, "closeDrawer");
        QTest::qWait(350);

        // Its agent's tab is open: that fix couldn't be pushed over the merge.
        p.daemon.integ["sone1"]["fix_pane"] = "p1";
        refresh();
        QCOMPARE(p.text(button), QString("Go to agent"));
        QVERIFY(!p.shown(update));
        QCOMPARE(p.daemon.count("queue_start_fix") + p.daemon.count("queue_rerun_ci"), 0);
    }

    // Ready for a PR and merging cleanly, with all of its target in it: the
    // card says so once and leaves the check to the drawer. It's on the card
    // once there's something to act on, or Cortland can't tell; and however
    // long the target's name, its button stays inside the card.
    void mergeShowsOnTheCardOnlyWhenItMatters_data() {
        QTest::addColumn<int>("width");
        QTest::newRow("pane") << 1300;
        QTest::newRow("sidebar") << 360;
    }
    void mergeShowsOnTheCardOnlyWhenItMatters() {
        QFETCH(int, width);
        const QString longName = "queue/qzcb3-chain-new-fix-items-onto-the-latest-accepted-fix";
        QCOMPARE(longName.size(), 60);
        const QString at(40, 'a'), later(40, 'b');
        Panel p;
        // The card for work branched from `at`, aimed at `onto`, which is at
        // `target` now; `behind` as cortlandd counts it from the default branch.
        auto set = [&](const QString& onto, const QString& target, int behind, auto change) {
            queue::CandidateFacts f;
            f.branch = "queue/qone1";
            f.head = f.branchTip = "f00dfeed";
            f.targetBranch = onto;
            f.target = target;
            f.targetHere = f.fresh = f.trial.ok = f.trial.clean = true;
            change(f);
            p.daemon.integ["sone1"] = {{"candidate", queue::candidateView(f)}, {"base", QJsonObject{{"onto", onto}}},
                                       {"reason", "queue/qone1 (accepted f00dfee) isn't on a PR yet: Open PR publishes it onto " + onto}};
            p.daemon.ready["sone1"] = {{"base", onto}, {"pr_base", onto}, {"behind", behind}, {"diff", "+120 −14"},
                                       {"behind_text", QString("behind main by %1").arg(behind)},
                                       {"phases", QJsonArray{QJsonObject{{"id", "qone1"}, {"label", "1 · tokens"}, {"accepted_by", "you"}}}}};
        };
        auto refresh = [&] {
            const int lists = p.daemon.listsShown;
            p.daemon.changed();
            QTRY_VERIFY(p.daemon.listsShown > lists);
            p.settle();
        };
        auto same = [](queue::CandidateFacts&) {};
        auto last = [&](const char* outcome) {
            return [outcome](queue::CandidateFacts& f) {
                f.last = {{"head", f.head}, {"target", f.target}, {"outcome", outcome}, {"why", "tests didn't pass"}, {"at", "2026-12-16T10:00:00Z"},
                          {"checks", QJsonArray{QJsonObject{{"name", "tests"}, {"state", "failed"}, {"reason", "2 failed"}}}}};
            };
        };
        p.daemon.baseCommit["qone1"] = at;
        set("main", at, 0, same);
        p.open(width);

        // Nothing moved: no check on the card, and where it stands said once.
        QVERIFY(p.shown("queueStackNext:sone1") && p.enabled("queueStackPr:sone1"));
        QVERIFY(!p.shown("queueMerge:sone1") && !p.shown("queueMergeAction:sone1"));
        QCOMPARE(p.text("queueNextHeadline:sone1"), QString("Not on a PR yet · onto main"));
        QCOMPARE(p.text("queueNeedsMeta:sone1"), QString("1 phase accepted"));
        QCOMPARE(p.text("queueStackBase:sone1"), QString("behind main by 0 · +120 −14"));
        QVERIFY(!p.shown("queueNextWhy:sone1"));
        p.shot(QString("merge-current-card-%1").arg(width));
        // The drawer (under Past runs, as it's all accepted) has it all, with
        // its button.
        QMetaObject::invokeMethod(p.view, "selectPast", Q_ARG(QVariant, "qone1"));
        QTRY_VERIFY(p.shown("queueDrawerIntegration"));
        QTest::qWait(350);
        QQuickItem* drawer = p.find("queueDrawer");
        for (const char* name : {"queueMergeHeadline:sone1", "queueMergeAction:sone1", "queueNextWhy:sone1"}) {
            QQuickItem* i = p.find(name, drawer);
            QVERIFY2(i && i->isVisible(), name);
        }
        QCOMPARE(p.find("queueMergeAction:sone1", drawer)->property("text").toString(), QString("Check with main"));
        p.shot(QString("merge-current-drawer-%1").arg(width));
        QVERIFY(QMetaObject::invokeMethod(p.find("queueMergeAction:sone1", drawer), "clicked"));
        QTRY_COMPARE(p.daemon.count("queue_merge_check", "sone1"), 1);
        p.daemon.ok(0);
        QMetaObject::invokeMethod(p.view, "closeDrawer");
        QTest::qWait(350);

        // Passed: as little to do.
        set("main", at, 0, last("passed"));
        refresh();
        QVERIFY(!p.shown("queueMerge:sone1"));

        // Conflicts, failed checks and checks that couldn't finish show.
        set("main", at, 0, [](queue::CandidateFacts& f) {
            f.trial.clean = false;
            f.trial.files = {QJsonObject{{"path", "src/QueueView.qml"}, {"kind", "contents"}, {"why", "both changed the same lines"}}};
        });
        refresh();
        QCOMPARE(p.text("queueNextHeadline:sone1"), QString("Conflict with main · 1 file"));
        QCOMPARE(p.text("queueStackPr:sone1"), kFix);
        for (const char* outcome : {"failed", "error"}) {
            set("main", at, 0, last(outcome));
            refresh();
            QVERIFY(p.shown("queueMergeHeadline:sone1"));
            QCOMPARE(p.text("queueMergeAction:sone1"), QString("Check again"));
        }

        // The target moved: by cortlandd's count, or on origin alone while
        // this repository's own main still says 0.
        set("main", later, 3, same);
        refresh();
        QCOMPARE(p.text("queueMergeAction:sone1"), QString("Check with main"));
        QCOMPARE(p.text("queueStackBase:sone1"), QString("behind main by 3 · +120 −14"));
        p.shot(QString("merge-moved-card-%1").arg(width));
        set("main", later, 0, same);
        refresh();
        QCOMPARE(p.text("queueMergeAction:sone1"), QString("Check with main"));

        // Onto another branch, behind main says nothing about it.
        set(longName, at, 3, same);
        refresh();
        QVERIFY(p.shown("queueStackNext:sone1") && !p.shown("queueMerge:sone1"));
        set(longName, later, 0, same);
        refresh();
        QCOMPARE(p.text("queueMergeAction:sone1"), "Check with " + longName);
        QQuickItem* button = p.find("queueMergeAction:sone1");
        QQuickItem* card = p.find("queueStackNext:sone1");
        QVERIFY(button->width() > 0);
        QVERIFY2(button->mapToItem(card, QPointF(button->width(), 0)).x() <= card->width() + 0.5,
                 qPrintable(QString("%1 wide in %2").arg(button->width()).arg(card->width())));
        p.shot(QString("merge-long-name-%1").arg(width));
    }

    // A merge check under way: the card and the drawer say which command
    // runs, of how many, for how long (counted here each second, with no
    // more asking cortlandd), and how long it may take; a new step comes
    // with cortlandd's next queue event. Waiting, they say what for.
    void mergeCheckShowsStepAndElapsed_data() {
        QTest::addColumn<int>("width");
        QTest::newRow("pane") << 1300;
        QTest::newRow("sidebar") << 360;
    }
    void mergeCheckShowsStepAndElapsed() {
        QFETCH(int, width);
        Panel p;
        const QString since = QDateTime::currentDateTimeUtc().addSecs(-160).toString(Qt::ISODate);
        auto set = [&](const QJsonObject& running, const QJsonObject& last = {}) {
            queue::CandidateFacts f;
            f.branch = "queue/qone1";
            f.head = f.branchTip = "f00dfeed";
            f.targetBranch = "main";
            f.target = "9d497a9000";
            f.targetHere = f.fresh = f.trial.ok = f.trial.clean = true;
            f.running = running;
            f.running["head"] = f.head;
            f.running["target"] = f.target;
            f.last = last;
            p.daemon.integ["sone1"] = {{"candidate", queue::candidateView(f)}, {"base", QJsonObject{{"onto", "main"}}},
                                       {"reason", "queue/qone1 (accepted f00dfee) isn't on a PR yet: Open PR publishes it onto main"}};
        };
        auto refresh = [&] {
            const int lists = p.daemon.listsShown;
            p.daemon.changed();
            QTRY_VERIFY(p.daemon.listsShown > lists);
            p.settle();
        };
        set({{"state", "checking"}, {"started", since}, {"step", "build"}, {"step_index", 1}, {"steps", 3}});
        p.open(width);

        QCOMPARE(p.text("queueMergeHeadline:sone1"), QString("Checking with main · build (1 of 3)"));
        const QRegularExpression fresh("^2m 4\\ds so far · it builds and tests from scratch, which can take several minutes\\.$");
        QVERIFY2(fresh.match(p.text("queueMergeProgress:sone1")).hasMatch(), qPrintable(p.text("queueMergeProgress:sone1")));
        QCOMPARE(p.text("queueMergeAction:sone1"), QString("Stop checking"));
        p.shot(QString("merge-checking-card-%1").arg(width));
        // It counts up by itself.
        const int lists = p.daemon.listsShown;
        const QString before = p.text("queueMergeProgress:sone1");
        QTRY_VERIFY_WITH_TIMEOUT(p.text("queueMergeProgress:sone1") != before, 3000);
        QVERIFY(fresh.match(p.text("queueMergeProgress:sone1")).hasMatch());
        QCOMPARE(p.daemon.listsShown, lists);

        // The next command, with an earlier result's times to go by.
        const QJsonObject earlier{{"head", "0ldc0mm1t"}, {"target", "9d497a9000"}, {"outcome", "passed"}, {"at", "2026-12-16T10:00:00Z"},
                                  {"checks", QJsonArray{QJsonObject{{"name", "build"}, {"state", "passed"}, {"duration_ms", 250000}},
                                                        QJsonObject{{"name", "tests"}, {"state", "passed"}, {"duration_ms", 110000}}}}};
        set({{"state", "checking"}, {"started", since}, {"step", "tests"}, {"step_index", 2}, {"steps", 3}}, earlier);
        refresh();
        QCOMPARE(p.text("queueMergeHeadline:sone1"), QString("Checking with main · tests (2 of 3)"));
        const QRegularExpression timed("^2m [45]\\ds so far · the last check took about 6 min\\.$");
        QVERIFY2(timed.match(p.text("queueMergeProgress:sone1")).hasMatch(), qPrintable(p.text("queueMergeProgress:sone1")));
        p.shot(QString("merge-checking-step2-card-%1").arg(width));

        // The drawer says the same.
        QMetaObject::invokeMethod(p.view, "selectPast", Q_ARG(QVariant, "qone1"));
        QTRY_VERIFY(p.shown("queueDrawerIntegration"));
        QTest::qWait(350);
        QQuickItem* drawer = p.find("queueDrawer");
        QQuickItem* headline = p.find("queueMergeHeadline:sone1", drawer);
        QQuickItem* progress = p.find("queueMergeProgress:sone1", drawer);
        QVERIFY(headline && headline->isVisible() && progress && progress->isVisible());
        QCOMPARE(headline->property("text").toString(), QString("Checking with main · tests (2 of 3)"));
        QVERIFY2(timed.match(progress->property("text").toString()).hasMatch(), qPrintable(progress->property("text").toString()));
        p.shot(QString("merge-checking-drawer-%1").arg(width));
        QMetaObject::invokeMethod(p.view, "closeDrawer");
        QTest::qWait(350);

        // Waiting its turn: what for, how long it may take, and no clock.
        set({{"state", "waiting"}, {"reason", "1st in line"}});
        refresh();
        QCOMPARE(p.text("queueMergeHeadline:sone1"), QString("Waiting to be checked with main"));
        QCOMPARE(p.text("queueMergeProgress:sone1"), QString("It builds and tests from scratch, which can take several minutes."));
        if (width > 1000) QVERIFY2(p.text("queueMergeWhy:sone1").contains("(1st in line)"), qPrintable(p.text("queueMergeWhy:sone1")));
        p.shot(QString("merge-waiting-card-%1").arg(width));
    }

    // The drawer, while a merge check runs: the running command's last line
    // (from the list, then from cortlandd's line events, with no refresh),
    // and Show output's text so far, plain and read only. The card says
    // neither.
    void mergeCheckShowsTheStepsOutput_data() {
        QTest::addColumn<int>("width");
        QTest::newRow("pane") << 1300;
        QTest::newRow("sidebar") << 360;
    }
    void mergeCheckShowsTheStepsOutput() {
        QFETCH(int, width);
        Panel p;
        const QString since = QDateTime::currentDateTimeUtc().addSecs(-160).toString(Qt::ISODate);
        auto set = [&](const QJsonObject& running) {
            queue::CandidateFacts f;
            f.branch = "queue/qone1";
            f.head = f.branchTip = "f00dfeed";
            f.targetBranch = "main";
            f.target = "9d497a9000";
            f.targetHere = f.fresh = f.trial.ok = f.trial.clean = true;
            f.running = running;
            f.running["head"] = f.head;
            f.running["target"] = f.target;
            p.daemon.integ["sone1"] = {{"candidate", queue::candidateView(f)}, {"base", QJsonObject{{"onto", "main"}}},
                                       {"reason", "queue/qone1 (accepted f00dfee) isn't on a PR yet: Open PR publishes it onto main"}};
        };
        auto line = [&](const QString& text, int step = 1, const QString& unit = "sone1") {
            QueueEvents::instance()->notifyMergeLine(
                p.daemon.root, {{"unit", unit}, {"head", "f00dfeed"}, {"step_index", step}, {"line", text}});
        };
        auto outputAsked = [&] {
            QList<int> at;
            for (int i = 0; i < p.daemon.asked.size(); ++i)
                if (p.daemon.asked[i]["action"].toString() == "queue_merge_output") at << i;
            return at;
        };
        set({{"state", "checking"}, {"started", since}, {"step", "build"}, {"step_index", 1}, {"steps", 3},
             {"line", QString::fromUtf8("Building libghostty-vt\xe2\x80\xa6")}});
        p.open(width);
        // Not on the card.
        QVERIFY(!p.shown("queueMergeOutputLine:sone1"));
        QVERIFY(!p.shown("queueMergeShowOutput:sone1"));

        QMetaObject::invokeMethod(p.view, "selectPast", Q_ARG(QVariant, "qone1"));
        QTRY_VERIFY(p.shown("queueDrawerIntegration"));
        QTest::qWait(350);
        QQuickItem* drawer = p.find("queueDrawer");
        QQuickItem* last = p.find("queueMergeOutputLine:sone1", drawer);
        QQuickItem* show = p.find("queueMergeShowOutput:sone1", drawer);
        QQuickItem* box = p.find("queueMergeOutput:sone1", drawer);
        QQuickItem* text = p.find("queueMergeOutputText:sone1", drawer);
        QVERIFY(last && show && box && text);
        QVERIFY(last->isVisible() && show->isVisible() && !box->isVisible());
        QCOMPARE(last->property("text").toString(), QString::fromUtf8("Building libghostty-vt\xe2\x80\xa6"));

        // A newer line: shown as it comes, nothing listed again.
        const int lists = p.daemon.listsShown;
        line("[84/145] compiling src/verify.cpp");
        QTRY_COMPARE(last->property("text").toString(), QString("[84/145] compiling src/verify.cpp"));
        // Another step's, or another card's: not this one's.
        line("from step 2", 2);
        line("another unit's", 1, "stwo2");
        QTest::qWait(50);
        QCOMPARE(last->property("text").toString(), QString("[84/145] compiling src/verify.cpp"));
        QCOMPARE(p.daemon.listsShown, lists);
        p.shot(QString("merge-line-drawer-%1").arg(width));

        // Show output: what it has printed so far, as text, never markup.
        auto click = [&](QQuickItem* i) {
            QQuickTest::qWaitForPolish(&p.window);
            QTest::mouseClick(&p.window, Qt::LeftButton, {}, i->mapToScene(QPointF(i->width() / 2, i->height() / 2)).toPoint());
        };
        QCOMPARE(show->property("text").toString(), QString("Show output"));
        click(show);
        QTRY_COMPARE(outputAsked().size(), 1);
        QCOMPARE(p.daemon.asked[outputAsked()[0]]["id"].toString(), QString("sone1"));
        QTRY_VERIFY(box->isVisible());
        QString printed;
        for (int i = 60; i <= 84; ++i) printed += QString("[%1/145] compiling src/file%1.cpp\n").arg(i);
        printed += "<b>not bold</b> <a href=\"https://example.invalid\">not a link</a>\n[84/145] compiling src/verify.cpp";
        p.daemon.ok(outputAsked()[0], {{"unit", "sone1"}, {"running", true}, {"head", "f00dfeed"}, {"step", "build"},
                                       {"step_index", 1}, {"steps", 3}, {"output", printed}, {"cut", true}});
        QTRY_VERIFY(text->property("text").toString().endsWith("[84/145] compiling src/verify.cpp"));
        QCOMPARE(text->property("text").toString(), "(earlier output cut: the last 200 KB)\n" + printed);
        QCOMPARE(text->property("textFormat").toInt(), int(Qt::PlainText));
        QVERIFY(text->property("readOnly").toBool());
        QCOMPARE(show->property("text").toString(), QString("Hide output"));
        p.shot(QString("merge-output-drawer-%1").arg(width));

        // Open, it follows each new line.
        line("[85/145] compiling src/queue.cpp");
        QTRY_COMPARE(outputAsked().size(), 2);
        QTRY_COMPARE(last->property("text").toString(), QString("[85/145] compiling src/queue.cpp"));
        p.daemon.ok(outputAsked()[1], {{"unit", "sone1"}, {"running", true}, {"head", "f00dfeed"}, {"step_index", 1},
                                       {"steps", 3}, {"output", printed + "\n[85/145] compiling src/queue.cpp"}});
        QTRY_VERIFY(text->property("text").toString().endsWith("[85/145] compiling src/queue.cpp"));
        QVERIFY(!text->property("text").toString().startsWith("(earlier output cut"));

        click(show);
        QTRY_VERIFY(!box->isVisible());
        QCOMPARE(show->property("text").toString(), QString("Show output"));

        // The next command: no line until it prints one.
        set({{"state", "checking"}, {"started", since}, {"step", "tests"}, {"step_index", 2}, {"steps", 3}});
        p.daemon.changed();
        QTRY_VERIFY(!last->isVisible());
        line("PASS   : QueueTests::initTestCase()", 2);
        QTRY_VERIFY(last->isVisible());
        QCOMPARE(last->property("text").toString(), QString("PASS   : QueueTests::initTestCase()"));

        // Once it ends, neither shows.
        p.daemon.integ["sone1"].remove("candidate");
        p.daemon.changed();
        QTRY_VERIFY(!show->isVisible());
        QVERIFY(!last->isVisible());
    }

    // Open PR that can't: disabled, and why, where it is.
    void blockedPrSaysWhy() {
        Panel p;
        p.daemon.gh = false;
        p.open();
        QVERIFY(p.shown("queueStackPr:sone1") && !p.enabled("queueStackPr:sone1"));
        QVERIFY(p.text("queueNextNote:sone1").contains("needs the GitHub CLI"));
    }

    // Blocked on a host its sandbox refused: which, how often and the line for
    // config.toml, to copy; no path to allow, and a fresh run to pick it up.
    void refusedHostSaysHowToAllowIt() {
        Panel p;
        const QString line = "allow_hosts = [\"api.anthropic.com\", \"registry.npmjs.org\"]";
        p.daemon.state["qlos1"] = "blocked";
        p.daemon.extra["qlos1"] = {
            {"reason", "sandbox denied: registry.npmjs.org"}, {"blocked_kind", "sandbox"}, {"network_mode", "listed"},
            {"denied_host", "registry.npmjs.org"},
            {"refused_hosts", QJsonArray{QJsonObject{{"host", "registry.npmjs.org"}, {"port", 443}, {"count", 4},
                                                     {"config_line", line}, {"config_table", "[sandbox]"}},
                                         QJsonObject{{"host", "10.0.0.5"}, {"port", 8080}, {"count", 1},
                                                     {"note", "An address can't be allowed, only a host name."}}}}};
        p.open(1300);
        QMetaObject::invokeMethod(p.view, "select", Q_ARG(QVariant, "qlos1"));
        QTRY_VERIFY(p.shown("refusedHost"));
        QCOMPARE(p.text("refusedHost"), QString("registry.npmjs.org:443 · refused 4 times"));
        QCOMPARE(p.text("refusedConfigLine"), line);
        QVERIFY(!p.shown("queueAllowBox"));
        p.shot("refused-host-drawer");
        p.tap("refusedCopy");
        QTRY_COMPARE(p.desktop.copied, line);
        p.tap("queueRunAgain");
        QTRY_COMPARE(p.daemon.count("queue_retry", "qlos1"), 1);
        // Any other denial still asks for a path.
        p.daemon.extra["qlos1"] = {{"reason", "sandbox denied: /usr/x"}, {"blocked_kind", "sandbox"}};
        p.daemon.ok(0);
        p.daemon.changed();
        QTRY_VERIFY(p.shown("queueAllowBox"));
        QVERIFY(!p.shown("queueRunAgain") && !p.shown("refusedHost"));
    }

    // Scrolled down, an action's error still shows; and neither it nor a PR
    // at work moves the panel, or takes the focus and the text being typed.
    void errorsShowAndFocusStays() {
        {
            Panel p;
            p.open(360, 420);
            QQuickItem* flick = p.find("queueReady:qlos1");
            while (flick && !flick->inherits("QQuickFlickable")) flick = flick->parentItem();
            QVERIFY(flick);
            const qreal bottom = flick->property("contentHeight").toReal() - flick->height();
            QVERIFY(bottom > 100);
            flick->setProperty("contentY", bottom);
            QVERIFY(!p.shown("queueNoticeFloat"));
            p.tap("queueReady:qlos1");
            QTRY_COMPARE(p.daemon.waiting.size(), 1);
            p.daemon.fail(0, "qlos1: this repository has no checks");
            QTRY_VERIFY(p.shown("queueNoticeFloat"));
            p.shot("error-while-scrolled");
            p.daemon.changed();
            p.settle();
            QVERIFY(flick->property("contentY").toReal() > 100);
            p.tap("queueNoticeFloat");
            QTRY_VERIFY(!p.shown("queueNoticeFloat"));
        }
        Panel p;
        p.open(1300);
        QMetaObject::invokeMethod(p.view, "select", Q_ARG(QVariant, "qrev1"));
        QTRY_VERIFY(p.shown("queueFeedback"));
        QTest::qWait(300);
        p.window.requestActivate();
        p.tap("queueFeedback");
        QTRY_VERIFY(p.window.activeFocusItem());
        p.type("half a thou");
        QPointer<QQuickItem> focus = p.window.activeFocusItem();
        p.tap("queueStackPr:sone1");
        QTRY_COMPARE(p.daemon.waiting.size(), 1);
        p.daemon.fail(0, "nope");
        QTRY_COMPARE(p.text("queueStackPrProblem:sone1"), QString("nope"));
        p.settle();
        QCOMPARE(p.window.activeFocusItem(), focus.data());
        p.type("ght");
        QCOMPARE(p.find("queueFeedback")->property("text").toString(), QString("half a thought"));
    }

    // Checks that came to no result: the card's filled button is Recheck, and
    // Accept is there but never the one it points at. Checked, it is again.
    void uncheckedWorkOffersRecheck_data() {
        QTest::addColumn<int>("width");
        QTest::newRow("pane") << 1000;
        QTest::newRow("sidebar") << 360;
    }
    void uncheckedWorkOffersRecheck() {
        QFETCH(int, width);
        auto couldntRun = [](const QJsonObject& next) {
            return QJsonObject{{"checks", "fail"}, {"checks_detail", "No window attached"},
                               {"checks_explain",
                                QJsonObject{{"status", "couldnt_run"}, {"tone", "blocked"}, {"headline", "Checks couldn't run"},
                                            {"reason", "No window attached. Not the worker's to fix."}, {"cleared", false}, {"next", next}}}};
        };
        Panel p;
        p.daemon.extra["qrev1"] = couldntRun({{"action", "recheck"}, {"label", "Recheck"}, {"enabled", true}});
        p.open(width);
        const QString recheck = "queueNeedsRecheck:qrev1", accept = "queueNeedsAccept:qrev1";
        QCOMPARE(p.text(recheck), QString("Recheck"));
        QVERIFY(p.find(recheck)->property("primary").toBool());
        QVERIFY(p.shown(accept));
        QVERIFY(!p.find(accept)->property("primary").toBool());
        p.shot(QString("recheck-card-%1").arg(width));
        p.tap(recheck);
        QTRY_COMPARE(p.daemon.count("queue_recheck", "qrev1"), 1);
        QCOMPARE(p.daemon.count("queue_accept"), 0);
        QVERIFY(!p.view->property("reviewOpen").toBool());
        p.daemon.ok(0, {{"id", "qrev1"}, {"state", "checking"}, {"rechecking", true}});
        QTRY_COMPARE(p.notice(), QString("qrev1's checks run again."));

        // No Recheck possible now (its worker's pane is gone): still unchecked.
        p.daemon.extra["qrev1"] = couldntRun({{"action", "review"}, {"text", "Yours."}, {"enabled", true}});
        p.daemon.changed();
        QTRY_VERIFY(p.find(accept) && !p.shown(recheck));
        p.settle();
        QVERIFY(!p.find(accept)->property("primary").toBool());

        p.daemon.extra["qrev1"] = {{"checks", "pass"}, {"checks_explain", QJsonObject{{"status", "pass"}, {"current", true}, {"cleared", true},
                                                                                      {"headline", "Checks pass"}, {"next", QJsonObject{{"action", "none"}}}}}};
        p.daemon.changed();
        QTRY_VERIFY(p.find(accept) && p.find(accept)->property("primary").toBool());
        QVERIFY(!p.shown(recheck));
        p.shot(QString("recheck-card-checked-%1").arg(width));
    }

    // The rail's badge counts a stack ready for its PR, not an accepted item
    // that waits for its base, nor a PR that's open.
    void badgeCountsReadyCards() {
        auto attention = [](const QString& id, bool loose, const QJsonObject& integration) {
            QJsonObject item{{"id", "qone1"}, {"title", "One"}, {"state", "done"}};
            if (!loose) item["stack"] = id;
            const QJsonObject unit{{"id", id}, {"title", "Parser"}, {"items", QJsonArray{"qone1"}}, {"loose", loose},
                                   {"ready", QJsonObject{{"branch", "queue/qone1"}, {"base", "main"}}}, {"integration", integration}};
            return queue::needsYou(queue::panelView({item}, {unit}, 0)["counts"].toObject(), 0);
        };
        const QJsonObject open{{"status", "not_published"}, {"next_action", "open_pr"}, {"base", QJsonObject{{"onto", "main"}}}};
        const QJsonObject waits{{"status", "waiting"}, {"next_action", "wait"}, {"base", QJsonObject{{"waits", "Waits for it"}}}};
        QCOMPARE(attention("sone1", false, open), 1);
        QCOMPARE(attention("qone1", true, open), 1);
        QCOMPARE(attention("qone1", true, waits), 0);
        QCOMPARE(attention("sone1", false, published()), 0);
    }

    // An accepted loose item whose base has no PR yet: a row under Loose
    // items that says so, with its drawer, and no card until the base merges.
    void waitingForItsBaseIsUnderLooseItems_data() {
        QTest::addColumn<int>("width");
        QTest::newRow("pane") << 1000;
        QTest::newRow("sidebar") << 360;
    }
    void waitingForItsBaseIsUnderLooseItems() {
        QFETCH(int, width);
        const bool wide = width > 620;
        Panel p;
        p.daemon.units.clear();
        queue::Item it;
        it.id = "qwait";
        it.title = "Use the parser";
        it.state = queue::State::Done;
        it.branch = "queue/qwait";
        it.base = "queue/qdra1";
        it.acceptedCommit = QString(40, 'a');
        p.daemon.loose = {it};
        p.daemon.looseWaits = "Waits for A track to have a PR: this builds on it";
        p.open(width);
        const QString status = wide ? "queueStationStatus:qwait" : "queueLooseStatus:qwait";
        const QString said = "qwait · Accepted · waits for A track to have a PR: this builds on it";
        QCOMPARE(p.text(status), said);
        QVERIFY(!p.find("queueStackPr:qwait"));
        QVERIFY(!p.find("queueStackBase:qwait"));
        QVERIFY(p.view->property("past").toList().isEmpty());
        if (wide) QCOMPARE(p.text("queueLooseCount"), QString("2 open · 1 waiting for a PR"));
        p.shot(QString("waiting-%1").arg(width));
        p.tap(status);
        QTRY_COMPARE(p.view->property("selected").toString(), QString("qwait"));
        QTest::qWait(350);
        p.settle();
        QVERIFY(p.shown("queueDrawer"));
        QVERIFY(!p.shown("queueDrawerNext"));
        p.shot(QString("waiting-drawer-%1").arg(width));
        QMetaObject::invokeMethod(p.view, "closeDrawer");

        // Only it is left there: the count has no "0 open".
        p.daemon.state["qlos1"] = p.daemon.state["qrev1"] = "done";
        p.daemon.changed();
        QTRY_VERIFY(!p.find("queueReady:qlos1"));
        p.settle();
        if (wide) QCOMPARE(p.text("queueLooseCount"), QString("1 waiting for a PR"));
        p.shot(QString("waiting-alone-%1").arg(width));

        // The base merged: its card, and no row.
        p.daemon.looseWaits.clear();
        p.daemon.changed();
        QTRY_COMPARE(p.text("queueStackPr:qwait"), kOpenPr);
        QVERIFY(!p.find(status));
        p.settle();
        p.shot(QString("base-merged-%1").arg(width));
    }

    // The landed-work audit is cortland-ctl queue audit's: the panel neither
    // offers it nor asks for it.
    void landedAuditIsNotInThePanel_data() {
        QTest::addColumn<int>("width");
        QTest::newRow("pane") << 1000;
        QTest::newRow("sidebar") << 360;
    }
    void landedAuditIsNotInThePanel() {
        QFETCH(int, width);
        Panel p;
        p.open(width, 2000);
        QVERIFY(p.shown("queueTrackReady:strak"));
        QVERIFY(!p.find("queueAuditRun"));
        QVERIFY(!p.find("queueAuditScope"));
        QCOMPARE(p.daemon.count("queue_audit"), 0);
        p.shot(QString("no-audit-%1").arg(width));
    }

    // The full-width page: every repository's cards in one grid, each saying
    // whose it is, those that need you first; then a section for each, the one
    // it was opened for first.
    void pageShowsEveryRepository_data() {
        QTest::addColumn<int>("width");
        QTest::newRow("pane") << 1100;
        QTest::newRow("narrow pane") << 480;
    }
    void pageShowsEveryRepository() {
        QFETCH(int, width);
        using M = ManyRepos;
        Everywhere e;
        e.threeRepos();
        e.daemon.addPr(e.web, "qrel1", "Release notes", 37, {{"pr", M::pr(37, "app-tests", "FAILURE")}});
        e.daemon.addAccepted(e.docs, "sgls1", "Glossary", {});
        e.openPage(width, 1900);
        QTRY_VERIFY(e.section(e.web) && e.section(e.api) && e.section(e.docs));
        e.settle();
        QCOMPARE(e.text("queueTotals"), QString("3 running · 3 need you"));
        QCOMPARE(e.sections(), (QStringList{e.web, e.docs, e.api}));  // then by name
        QCOMPARE(e.text("queueSectionName", e.section(e.web)), QString("cortland-linux"));
        // Each card, with its repository's name; the open PR last.
        const QList<QStringList> cards{{"sgls1", "handbook · Stack ready"}, {"qlim1", "orchard-api · Review"},
                                       {"qexp1", "orchard-api · Blocked"}, {"qrel1", "cortland-linux · PR #37 open"}};
        QPointF at(-1, -1);
        for (const QStringList& c : cards) {
            QQuickItem* card = e.find("queueNeedsCard:" + c[0]);
            QVERIFY2(card, qPrintable(c[0]));
            QVERIFY2(e.text("queueNeedsWhere:" + c[0]).startsWith(c[1]), qPrintable(e.text("queueNeedsWhere:" + c[0])));
            const QPointF p = card->mapToScene({0, 0});
            QVERIFY(p.y() > at.y() || (p.y() == at.y() && p.x() > at.x()));
            at = p;
        }
        QCOMPARE(e.text("queueStackPr:qrel1"), kFix);
        QCOMPARE(e.text("queueNeedsCount"), QString("1 ready for a PR · 1 PR open · 1 to review · 1 blocked"));
        // Its own work in each section, with its runner and + Add; no switch,
        // no title for the tracks, and the legend once.
        const bool wide = width >= 620;
        QVERIFY(e.find(wide ? "queueStation:qtim1" : "queueLooseLine:qtim1", e.section(e.web)));
        QVERIFY(e.find(wide ? "queueStation:qtwo1" : "queueTrackLead:sbook", e.section(e.docs)) || !wide);
        for (const QString& root : {e.web, e.api, e.docs}) {
            QVERIFY(e.find(wide ? "queueAdd" : "queueNarrowAdd", e.section(root)));
            QVERIFY(e.find(wide ? "queueRunnerButton" : "queueNarrowRunner", e.section(root)));
        }
        QVERIFY(!e.find("queueScope") && !e.find("queueRepoName"));
        QCOMPARE(!!e.find("queueLegend"), wide);
        // Nothing is wider than the page.
        for (const QStringList& c : cards) {
            QQuickItem* card = e.find("queueNeedsCard:" + c[0]);
            QVERIFY(card->mapToScene({card->width(), 0}).x() <= width);
        }
        e.shot(QString("page-%1").arg(width));

        // An open PR's button and its drawer.
        e.tap("queueNeedsWhere:qrel1");
        QTRY_VERIFY(e.drawer());
        QCOMPARE(e.view()->property("directory").toString(), e.web);
        QTest::qWait(300);
        e.shot(QString("page-drawer-%1").arg(width));
        QTest::keyClick(e.window.get(), Qt::Key_Escape);
        QTRY_VERIFY(!e.drawer());
    }

    // A plan proposed in another repository, above the cards: whose it is, and
    // Add goes there. It isn't made anew by an update elsewhere.
    void pageShowsProposedPlans() {
        Everywhere e;
        e.threeRepos();
        queue::Proposal p;
        p.id = "pabcd";
        p.text = "---\ntitle: Search sort\nstack: true\n---\n## Sort in the query layer\nNewest first.\n## Sort control\nA menu.\n";
        QJsonObject preview = *queue::proposalPreview(p);
        preview["modes"] = queue::handsOffJson();
        e.daemon.proposals[e.api] = {preview};
        e.openPage(1100, 1900);
        QTRY_VERIFY(e.find("queueProposal:pabcd"));
        e.settle();
        QPointer<QQuickItem> card = e.find("queueProposal:pabcd");
        QVERIFY(card->mapToScene({0, 0}).y() < e.find("queueNeedsCard:qexp1")->mapToScene({0, 0}).y());
        QVERIFY(e.text("queueProposalWhere:pabcd").startsWith("orchard-api · "));
        e.shot("page-proposal");
        e.daemon.set(e.docs, "qtwo1", "state", "review");
        QTRY_VERIFY(e.find("queueNeedsCard:qtwo1"));
        QVERIFY(card);
        e.tap("queueProposalAdd");
        QTRY_COMPARE(e.daemon.asked.size(), 1);
        QCOMPARE(e.daemon.asked[0]["cwd"].toString(), e.api);
    }

    // A drag reorders within its own repository.
    void pageDragsWithinOneRepository() {
        Everywhere e;
        e.threeRepos();
        e.openPage(480, 1700);
        QTRY_VERIFY(e.find("queueLooseLine:qrea1") && e.section(e.docs));
        e.settle();
        const QPoint from = e.find("queueLooseLine:qrea1")->mapToScene({40, 12}).toPoint();
        const int toY = int(e.window->height()) - 40;  // past every other repository
        QTest::mousePress(e.window.get(), Qt::LeftButton, {}, from);
        for (int y = from.y() + 4; y <= toY; y += 8) QTest::mouseMove(e.window.get(), QPoint(from.x(), y), 2);
        QTest::mouseRelease(e.window.get(), Qt::LeftButton, {}, QPoint(from.x(), toY));
        QTRY_COMPARE(e.daemon.asked.size(), 1);
        QCOMPARE(e.daemon.asked[0]["action"].toString(), QString("queue_order"));
        QCOMPARE(e.daemon.asked[0]["cwd"].toString(), e.web);
        const QJsonArray ids = e.daemon.asked[0]["ids"].toArray();
        QCOMPARE(ids.last().toString(), QString("qrea1"));
        for (const QJsonValue& id : ids) QVERIFY(!QStringList({"qexp1", "qlim1", "qtwo1"}).contains(id.toString()));
    }

    // Two repositories whose folders have the same name are told apart.
    void pageTellsSameNamesApart() {
        using M = ManyRepos;
        Everywhere e;
        e.web = e.daemon.add("work/api", {M::item("qaaa1", "One", "ready")});
        e.api = e.daemon.add("home/api", {M::item("qbbb1", "Two", "review", {{"task", "t"}, {"review_round", 1}})});
        e.openPage();
        QTRY_VERIFY(e.section(e.api));
        QTRY_COMPARE(e.text("queueSectionName", e.section(e.web)), QString("work/api"));
        QCOMPARE(e.text("queueSectionName", e.section(e.api)), QString("home/api"));
        QTRY_VERIFY(e.text("queueNeedsWhere:qbbb1").startsWith("home/api · Review"));
    }

    // Pressed for a repository that isn't the one the page is for, each goes
    // to its own, also when the page is opened for another before the answer.
    void pageActsInTheItemsOwnRepository() {
        using M = ManyRepos;
        Everywhere e;
        e.threeRepos();
        e.daemon.addPr(e.api, "qlog1", "Request log", 12, {{"pr", M::pr(12, "build", "CANCELLED")}});
        e.openPage(1100, 1500);
        QTRY_VERIFY(e.find("queueStackPr:qlog1") && e.section(e.docs));
        e.settle();
        auto asked = [&](int i, const char* action, const QString& id = {}) {
            const QJsonObject r = e.daemon.asked.value(i);
            return r["action"].toString() == QLatin1String(action) && r["id"].toString() == id && r["cwd"].toString() == e.api;
        };
        // Its answer.
        e.tap("queueNeedsAnswer:qexp1");
        QTRY_VERIFY(e.drawer() && e.focusIn("queueAnswer"));
        QTest::qWait(300);
        e.type("commas");
        e.tap("queueSendAnswer");
        QTRY_COMPARE(e.daemon.asked.size(), 1);
        QCOMPARE(e.daemon.asked[0]["action"].toString(), QString("pane_message"));
        QCOMPARE(e.daemon.asked[0]["pane_id"].toString(), QString("p3"));
        QCOMPARE(e.daemon.asked[0]["text"].toString(), QString("commas"));
        e.host->setProperty("root", e.docs);  // opened for another meanwhile
        QTRY_COMPARE(e.sections().first(), e.docs);
        QVERIFY(e.drawer());
        e.daemon.ok(0);
        QTRY_COMPARE(e.view()->property("notice").toString(), QString("Sent to the worker."));
        QCOMPARE(e.view()->property("directory").toString(), e.api);
        e.tap("queueDrawerClose");
        QTRY_VERIFY(!e.drawer());
        QTest::qWait(300);

        // Accept, from its card, then Send back.
        e.tap("queueNeedsAccept:qlim1");
        QTRY_COMPARE(e.daemon.asked.size(), 2);
        QVERIFY(asked(1, "queue_accept", "qlim1"));
        e.host->setProperty("root", e.web);
        e.settle();
        if (e.daemon.waiting[1]) e.daemon.waiting[1]->reply({{"ok", false}, {"error", "qlim1: its branch moved"}});
        QTRY_COMPARE(e.text("queueNoticeText"), QString("orchard-api: qlim1: its branch moved"));
        e.shot("page-notice");
        e.tap("queueNoticeFloat");
        e.tap("queueNeedsSendBack:qlim1");
        QTRY_VERIFY(e.view()->property("reviewOpen").toBool());
        QTest::qWait(300);
        QTRY_VERIFY(e.focusIn("queueReviewFeedback"));
        e.type("shorter");
        e.shot("page-review");
        e.tap("queueReviewSendBack");
        QTRY_COMPARE(e.daemon.asked.size(), 3);
        QVERIFY(asked(2, "queue_send_back", "qlim1"));
        QCOMPARE(e.daemon.asked[2]["text"].toString(), QString("shorter"));
        e.daemon.ok(2);
        e.daemon.set(e.api, "qlim1", "state", "running");
        QTRY_VERIFY(!e.view()->property("reviewOpen").toBool());
        if (e.drawer()) e.tap("queueDrawerClose");
        QTRY_VERIFY(!e.drawer());
        QTest::qWait(300);

        // + Add, its runner, and its PR's next step.
        e.tap("queueAdd", e.section(e.api));
        QTRY_COMPARE(e.daemon.asked.size(), 4);
        QVERIFY(asked(3, "queue_template"));
        e.tap("queueRunnerButton", e.section(e.api));
        QTRY_COMPARE(e.daemon.asked.size(), 5);
        QVERIFY(asked(4, "queue_stop"));
        e.tap("queueStackPr:qlog1");
        QTRY_COMPARE(e.daemon.asked.size(), 6);
        QVERIFY(asked(5, "queue_rerun_ci", "qlog1"));
        QCOMPARE(e.text("queueStackPr:qlog1"), QString("Re-running CI…"));
        e.host->setProperty("root", e.docs);
        e.settle();
        if (e.daemon.waiting[5]) e.daemon.waiting[5]->reply({{"ok", false}, {"error", "GitHub refused: too old to re-run"}});
        QTRY_COMPARE(e.text("queueStackPrProblem:qlog1"), QString("GitHub refused: too old to re-run"));
    }

    // Accept & start next: the accept's answer comes after another
    // repository's item was opened, and the next phase is still its own's.
    void pageStartsTheNextPhaseInItsOwnRepository() {
        Everywhere e;
        e.threeRepos();
        e.daemon.set(e.docs, "qtwo1", "state", "review");
        e.openPage(1100, 1200);
        QTRY_VERIFY(e.find("queueNeedsWhere:qtwo1"));
        e.settle();
        e.tap("queueNeedsWhere:qtwo1");
        QTRY_VERIFY(e.find("queueReviewAcceptNext"));
        QTest::qWait(300);
        e.tap("queueReviewAcceptNext");
        QTRY_COMPARE(e.daemon.asked.size(), 1);
        e.openItem(e.api, "qexp1");
        QTRY_VERIFY(e.drawer());
        e.daemon.ok(0);
        QTRY_COMPARE(e.daemon.asked.size(), 2);
        QCOMPARE(e.daemon.asked[1]["action"].toString(), QString("queue_ready"));
        QCOMPARE(e.daemon.asked[1]["id"].toString(), QString("qthr1"));
        for (const QJsonObject& r : std::as_const(e.daemon.asked)) QCOMPARE(r["cwd"].toString(), e.docs);
        QCOMPARE(e.view()->property("selected").toString(), QString("qexp1"));
        // One drawer at a time.
        int open = 0;
        for (const QVariant& v : e.panel->property("views").toList())
            if (v.value<QObject*>()->property("selected").toString().size()) ++open;
        QCOMPARE(open, 1);
    }

    // While an answer is being typed for one repository's item, updates in
    // another, in that one, and one that can't be had leave the draft, the
    // drawer, the focus and the scroll position.
    void pageKeepsADraftThroughUpdates() {
        using M = ManyRepos;
        Everywhere e;
        e.threeRepos();
        e.openPage(1100, 420);
        QTRY_VERIFY(e.section(e.docs) && e.find("queueNeedsCard:qexp1"));
        e.settle();
        e.openItem(e.api, "qexp1");
        QTRY_VERIFY(e.drawer());
        QTest::qWait(300);
        e.tap("queueAnswer");
        e.type("semi");
        QQuickItem* flick = e.find("queuePage");
        const qreal y = 120;
        QVERIFY(flick->property("contentHeight").toReal() - flick->height() > y);
        flick->setProperty("contentY", y);
        QPointer<QQuickItem> focus = e.window->activeFocusItem(), card = e.find("queueNeedsCard:qlim1");
        QVERIFY(focus && card);
        auto same = [&] {
            return e.drawer() && e.text("queueAnswer") == "semi" && flick->property("contentY").toReal() == y
                   && e.window->activeFocusItem() == focus;
        };
        QVERIFY(same());
        e.daemon.items[e.web] << M::item("qnew1", "New here", "review", {{"task", "t9"}, {"review_round", 1}});
        e.daemon.changed(e.web);
        QTRY_VERIFY(e.find("queueNeedsCard:qnew1"));
        e.settle();
        QVERIFY(same());
        QVERIFY(card);  // the other repository's cards weren't made anew
        e.daemon.add("aardvark", {M::item("qaar1", "First by name", "running", {{"task", "t8"}})});
        e.daemon.changed(e.daemon.roots.last());
        QTRY_COMPARE(e.sections().size(), 4);
        e.daemon.set(e.api, "qlim1", "title", "Rate limits, again");
        e.settle();
        QVERIFY(same());
        // Done elsewhere: that section goes, and nothing else.
        e.daemon.items[e.docs] = {};
        e.daemon.changed(e.docs);
        QTRY_VERIFY(!e.section(e.docs));
        e.settle();
        QVERIFY(same());
        // Its own queue can't be read for a moment.
        e.daemon.unreadable << e.api;
        e.daemon.changed(e.api);
        QTRY_COMPARE(e.text("queueError", e.section(e.api)), QString("Can't read the queue there"));
        e.daemon.unreadable.clear();
        e.daemon.changed(e.api);
        QTRY_VERIFY(e.drawer());
        e.settle();
        QCOMPARE(e.text("queueAnswer"), QString("semi"));
        QCOMPARE(e.daemon.asked.size(), 0);
    }

    // The one it was opened for, even with nothing open, then by name; work
    // starting in the last one, or a new one's, moves none of them.
    void pageKeepsItsOrder() {
        using M = ManyRepos;
        Everywhere e;
        e.threeRepos();
        const QString last = e.daemon.add("Zebra", {M::item("qzeb1", "Stripes", "ready")});
        e.web = e.daemon.add("nothing-here", {});
        e.openPage(1100, 1500);
        const QStringList want{e.web, e.daemon.roots[0], e.docs, e.api, last};
        QTRY_COMPARE(e.sections(), want);
        QTRY_VERIFY(e.find("queueAdd", e.section(e.web)));  // nothing's open there, and still
        QVERIFY(!e.find("queueEmptyState"));
        e.daemon.set(last, "qzeb1", "state", "running");
        QTRY_VERIFY(e.text("queueTotals").startsWith("4 running"));
        e.settle();
        QCOMPARE(e.sections(), want);
        e.tap("queueAdd", e.section(e.web));
        QTRY_COMPARE(e.daemon.asked.size(), 1);
        QCOMPARE(e.daemon.asked[0]["cwd"].toString(), e.web);
        // A drag is among one repository's own: its reorder goes there.
        QCOMPARE(e.find("queueStation:qzeb1", e.section(last)) != nullptr, true);
        QVERIFY(!e.find("queueStation:qzeb1", e.section(e.api)));
        // Nothing left open there: it goes; the one the page is for never does.
        e.daemon.items[last] = {};
        e.daemon.changed(last);
        QTRY_COMPARE(e.sections(), want.mid(0, 4));
    }

    // One that can't be read says so in its section, one that's slow says that,
    // and the others show and work meanwhile.
    void pageShowsTheOthersWhenOneCantBeRead() {
        Everywhere e;
        e.threeRepos();
        e.daemon.unreadable << e.docs;
        e.daemon.silent << e.api;
        e.openPage(1100, 1200);
        QTRY_VERIFY(e.section(e.docs));
        QTRY_COMPARE(e.text("queueError", e.section(e.docs)), QString("Can't read the queue there"));
        QTRY_COMPARE(e.text("queueReading", e.section(e.api)), QString("Still reading this queue…"));
        QCOMPARE(e.text("queueSectionName", e.section(e.docs)), QString("handbook"));
        QVERIFY(e.find("queueStation:qtim1", e.section(e.web)));
        e.shot("page-unreadable");
        e.tap("queueReady:qdra1");
        QTRY_COMPARE(e.daemon.asked.size(), 1);
        QCOMPARE(e.daemon.asked[0]["cwd"].toString(), e.web);
        // Each once it can be.
        e.daemon.unreadable.clear();
        e.daemon.changed(e.docs);
        QTRY_VERIFY(e.find("queueStation:qtwo1", e.section(e.docs)));
        QVERIFY(e.text("queueError", e.section(e.docs)).isEmpty());
        // Read before, and now it can't be, and it's off the list: still there.
        e.daemon.unreadable << e.docs;
        e.daemon.unlisted << e.docs;
        e.daemon.changed(e.docs);
        QTRY_VERIFY(!e.text("queueError", e.section(e.docs)).isEmpty());
        e.settle();
        QVERIFY(e.section(e.docs));
    }

    // Past runs: one folded list, newest first, each with its repository's.
    void pageHasOneListOfPastRuns() {
        using M = ManyRepos;
        Everywhere e;
        e.web = e.daemon.add("cortland-linux", {M::item("qold1", "Older", "done", {{"finished", "2026-12-01T10:00:00Z"}}),
                                                M::item("qrun1", "Now", "running", {{"task", "t"}}),
                                                M::item("qold3", "Oldest", "dropped", {{"finished", "2026-11-01T10:00:00Z"}})});
        e.api = e.daemon.add("orchard-api", {M::item("qold2", "Newer", "done", {{"finished", "2026-12-20T10:00:00Z"}}),
                                             M::item("qrun2", "Too", "running", {{"task", "t"}})});
        e.openPage(1100, 1000);
        QTRY_COMPARE(e.text("queuePastCount"), QString("3"));
        e.settle();
        QVERIFY(!e.find("queuePastRun:qold1"));
        e.tap("queuePastToggle");
        QTRY_VERIFY(e.find("queuePastRun:qold1") && e.find("queuePastRun:qold2") && e.find("queuePastRun:qold3"));
        QCOMPARE(e.text("queuePastRunMeta:qold2"), QString("orchard-api · qold2 · Done · Dec 20, 2026"));
        QCOMPARE(e.text("queuePastRunMeta:qold1"), QString("cortland-linux · qold1 · Done · Dec 1, 2026"));
        e.settle();
        auto y = [&](const QString& id) { return e.find("queuePastRun:" + id)->mapToScene({0, 0}).y(); };
        QVERIFY(y("qold2") < y("qold1") && y("qold1") < y("qold3"));
        e.shot("page-past");
        e.tap("queuePastRunMeta:qold2");
        QTRY_VERIFY(e.drawer());
        QCOMPARE(e.view()->property("directory").toString(), e.api);
        QVERIFY(e.view()->property("pastSelected").toBool());
    }

    // Nothing open anywhere: the empty queue's message, for the repository the
    // page was opened for.
    void pageWithNothingOpen() {
        Everywhere e;
        e.web = e.daemon.add("cortland-linux", {});
        e.api = e.daemon.add("orchard-api", {});
        e.openPage();
        QTRY_VERIFY(e.find("queueEmptyState"));
        QCOMPARE(e.sections(), QStringList{e.web});
        QVERIFY(!e.find("queueRunnerButton") && !e.find("queueAdd"));
        e.settle();
        e.shot("page-nothing-open");
        e.tap("queueEmptyAdd");
        QTRY_COMPARE(e.daemon.asked.size(), 1);
        QCOMPARE(e.daemon.asked[0]["action"].toString(), QString("queue_template"));
        QCOMPARE(e.daemon.asked[0]["cwd"].toString(), e.web);
        e.tap("queuePlanWithAgent");
        QTRY_COMPARE(e.asks.agents.size(), 1);
        QCOMPARE(e.asks.agents[0][0].toString(), e.web);
        // Work starts elsewhere: that's there, and this one keeps its + Add.
        e.daemon.items[e.api] = {ManyRepos::item("qone1", "One", "ready")};
        e.daemon.changed(e.api);
        QTRY_VERIFY(e.section(e.api));
        QTRY_VERIFY(!e.find("queueEmptyState") && e.find("queueAdd", e.section(e.web)));
    }

    // Opened from a pane that's in no repository: said only when nothing else
    // is there to show.
    void pageOpenedOutsideOfARepository() {
        Everywhere e;
        e.threeRepos();
        const QString first = e.web;
        e.web = e.dir.filePath("plain");
        QVERIFY(QDir().mkpath(e.web));
        e.openPage(1100, 1200);
        QTRY_COMPARE(e.sections(), (QStringList{first, e.docs, e.api}));
        QTRY_VERIFY(!e.find("queueError"));
        e.daemon.unlisted = e.daemon.roots;
        for (const QString& r : std::as_const(e.daemon.roots)) e.daemon.items[r] = {};
        for (const QString& r : std::as_const(e.daemon.roots)) e.daemon.changed(r);
        QTRY_COMPARE(e.sections(), QStringList());
        QTRY_COMPARE(e.text("queueError"), "Not in a git repository: " + e.web);
    }

    // An item that's opened from outside (a notification, a pane's header), in
    // a repository the page has nothing of: there, or said to be gone.
    void pageOpensAnItemOfAnyRepository() {
        Everywhere e;
        e.threeRepos();
        e.openPage(1100, 1200);
        QTRY_VERIFY(e.section(e.docs));
        e.openItem(e.docs, "qtwo1");
        QTRY_VERIFY(e.drawer());
        QCOMPARE(e.view()->property("directory").toString(), e.docs);
        e.openItem(e.api, "qgone");
        QTRY_COMPARE(e.text("queueNoticeText"), QString("orchard-api: That isn't open any more."));
        QVERIFY(!e.drawer());
        e.tap("queueNoticeFloat");
        QTRY_VERIFY(!e.find("queueNoticeText"));
        const QString idle = e.daemon.add("idle", {ManyRepos::item("qold1", "Older", "done", {{"finished", "2026-12-01T10:00:00Z"}})});
        e.openItem(idle, "qold9");
        QTRY_COMPARE(e.text("queueNoticeText"), QString("idle: That isn't open any more."));
        QCOMPARE(e.sections().first(), e.web);
    }

    // --- folded repositories ---------------------------------------------------------------------------

    // Its dots as they show: "d" done, "o" hollow, else the role it's at.
    // The texts that show in `in`.
    static QList<QQuickItem*> textsIn(QQuickItem* in) {
        QList<QQuickItem*> out;
        if (!in->isVisible() || in->opacity() == 0) return out;
        if (in->inherits("QQuickText") && !in->property("text").toString().isEmpty()) out << in;
        for (QQuickItem* c : in->childItems()) out << textsIn(c);
        return out;
    }
    static QStringList dots(Everywhere& e, const QString& id) {
        QMap<qreal, QString> at;
        std::function<void(QQuickItem*)> look = [&](QQuickItem* in) {
            if (in->objectName() == "queueStepDot") {
                const QString role = in->property("role").toString(), kind = in->property("kind").toString();
                at[in->mapToScene({0, 0}).x()] = role == "done" ? "d" : role == "waiting" && kind == "ring" ? "o" : role;
            }
            for (QQuickItem* c : in->childItems()) look(c);
        };
        if (QQuickItem* steps = e.find("queueRowSteps:" + id)) look(steps);
        return at.values();
    }
    static QString spoken(QQuickItem* i) {
        QAccessibleInterface* a = i ? QAccessible::queryAccessibleInterface(i) : nullptr;
        return a ? a->text(QAccessible::Name) : QString();
    }

    void pageFoldsARepository_data() {
        QTest::addColumn<int>("width");
        QTest::newRow("pane") << 1100;
        QTest::newRow("narrow pane") << 480;
        QTest::newRow("thin pane") << 300;
    }
    void pageFoldsARepository() {
        QFETCH(int, width);
        const bool wide = width >= 620;
        Everywhere e;
        e.threeRepos();
        e.daemon.set(e.web, "qtim1", "title", "Queue drawer timeline, with a title that is much longer than any row has room for beside its steps");
        e.daemon.items[e.web] << ManyRepos::item("qfix1", "Shorter", "running", {{"fix_of", "qsig1"}, {"task", "t7"}});
        e.daemon.addPr(e.web, "qrel1", "Release notes", 37, {});
        e.openPage(width, 1900);
        QTRY_VERIFY(e.section(e.web) && e.section(e.docs) && e.section(e.api));
        e.settle();
        // Open is the default.
        QVERIFY(!e.find("queueFoldedRows"));
        QVERIFY(e.find("queueTracksSection", e.section(e.web)));
        QCOMPARE(spoken(e.find("queueFold", e.section(e.web))), QString("Fold cortland-linux"));
        e.tap("queueFold", e.section(e.web));
        QTRY_VERIFY(e.find("queueFoldedRows", e.section(e.web)));
        e.settle();
        // Only that one, its runner and + Add away with its tracks; the cards stay.
        QVERIFY(!e.find("queueTracksSection", e.section(e.web)));
        QVERIFY(!e.find("queueAdd", e.section(e.web)) && !e.find("queueNarrowAdd", e.section(e.web)));
        QVERIFY(e.find("queueTracksSection", e.section(e.api)) && e.find("queueTracksSection", e.section(e.docs)));
        for (const char* card : {"queueNeedsCard:qexp1", "queueNeedsCard:qlim1", "queueNeedsCard:qrel1"}) QVERIFY(e.find(card));
        QCOMPARE(e.text("queueFoldedCount"), QString("3 running"));
        QCOMPARE(e.text("queueFoldedDrafts"), QString("1 draft"));
        QVERIFY(!e.find("queueRow:qdra1"));
        // Each row's words, dots and what's read out.
        QCOMPARE(dots(e, "qtim1"), (QStringList{"running", "o", "o", "o", "o"}));
        QCOMPARE(dots(e, "qrea1"), (QStringList{"o", "o", "o", "o", "o"}));
        QCOMPARE(dots(e, "qrel1"), (QStringList{"d", "d", "d", "d", "d"}));
        QCOMPARE(e.text("queueRowStatus:qrel1"), QString("PR #37 open"));
        QVERIFY(e.text("queueRowStatus:qsig1").startsWith("Fixing what the reviewer found · round 3"));
        QCOMPARE(e.text("queueRowFixes:qsig1:text"), QString("1 fix open"));
        QCOMPARE(spoken(e.find("queueRow:qsig1")), "Sign-in message, " + e.text("queueRowStatus:qsig1") + ", step: Work");
        QCOMPARE(spoken(e.find("queueRow:qrea1")), "Shorter names, " + e.text("queueRowStatus:qrea1") + ", not started");
        // The steps are named once, over their dots, and nothing runs into them.
        QQuickItem* names = e.find("queueStepNames", e.section(e.web));
        QVERIFY(names);
        QQuickItem* title = e.find("queueRowTitle:qtim1");
        QVERIFY(title->property("truncated").toBool());
        QVERIFY(spoken(e.find("queueRow:qtim1")).contains("any row has room for"));
        for (const char* id : {"qtim1", "qsig1", "qrea1", "qrel1"}) {
            QQuickItem* steps = e.find(QString("queueRowSteps:") + id);
            QCOMPARE(steps->mapToScene({0, 0}).x(), names->mapToScene({0, 0}).x());
            QVERIFY(steps->mapToScene({steps->width(), 0}).x() <= width);
            QVERIFY(steps->mapToScene({0, 0}).y() > names->mapToScene({0, 0}).y());
            for (const char* part : {"queueRowTitle:", "queueRowStatus:"}) {
                QQuickItem* t = e.find(QLatin1String(part) + QLatin1String(id));
                const QRectF a = t->mapRectToScene({0, 0, t->width(), t->height()}), b = steps->mapRectToScene({0, 0, steps->width(), steps->height()});
                QVERIFY2(!a.intersects(b), part);
            }
        }
        e.shot(QString("fold-one-%1").arg(width));
        // A stack with its phase, in the same columns.
        e.tap("queueFold", e.section(e.docs));
        QTRY_COMPARE(e.text("queueRowPhase:sbook"), QString("2 of 5"));
        e.settle();
        QCOMPARE(e.text("queueRowTitle:sbook"), QString("The handbook"));
        QCOMPARE(dots(e, "sbook"), (QStringList{"running", "o", "o", "o", "o"}));
        QCOMPARE(e.find("queueRowSteps:sbook")->mapToScene({0, 0}).x(), names->mapToScene({0, 0}).x());
        QVERIFY(spoken(e.find("queueRow:sbook")).startsWith("The handbook, 2 of 5, Working"));
        QVERIFY(!e.find("queueFoldedDrafts", e.section(e.docs)));  // its later phases aren't pieces of their own
        e.shot(QString("fold-two-of-three-%1").arg(width));
        // And open again.
        e.tap("queueFold", e.section(e.web));
        QTRY_VERIFY(e.find("queueTracksSection", e.section(e.web)));
        QVERIFY(e.find(wide ? "queueStation:qtim1" : "queueLooseLine:qtim1", e.section(e.web)));
        QVERIFY(e.find("queueFoldedRows", e.section(e.docs)));
        QCOMPARE(e.daemon.asked.size(), 0);
    }

    // Three repositories, one folded: each a panel of its own with its heading
    // and all of its work inside, further apart than anything in them. In a
    // narrow window too, where nothing is cut off or runs into anything else.
    void pagePanelsForEachRepository_data() {
        QTest::addColumn<int>("width");
        QTest::addColumn<bool>("light");
        QTest::newRow("dark") << 1100 << false;
        QTest::newRow("light") << 1100 << true;
        QTest::newRow("just wide") << 640 << false;
        QTest::newRow("narrow") << 480 << false;
        QTest::newRow("narrow, light") << 480 << true;
        QTest::newRow("thin") << 300 << false;
    }
    void pagePanelsForEachRepository() {
        QFETCH(int, width);
        QFETCH(bool, light);
        Everywhere e;
        e.threeRepos();
        e.daemon.addPr(e.docs, "qrel1", "Release notes", 37, {});
        e.openPage(width, width < 620 ? 2600 : 1900);
        QTRY_VERIFY(e.section(e.web) && e.section(e.api) && e.section(e.docs));
        e.settle();
        e.tap("queueFold", e.section(e.docs));
        QTRY_VERIFY(e.find("queueFoldedRows", e.section(e.docs)));
        if (light) e.lightTheme();  // while it's open
        e.settle();
        e.shot(QString("panels-%1-%2").arg(width).arg(light ? "light" : "dark"));

        const auto box = [](QQuickItem* i) { return i->mapRectToScene({0, 0, i->width(), i->height()}); };
        const QList<QQuickItem*> panels{e.section(e.web), e.section(e.docs), e.section(e.api)};
        QCOMPARE(e.sections(), (QStringList{e.web, e.docs, e.api}));
        QCOMPARE(e.theme.dark(), !light);
        qreal pad = 0;
        for (QQuickItem* p : panels) {
            const QRectF all = box(p);
            QCOMPARE(p->property("color").value<QColor>(), e.theme.surface0());
            QVERIFY(p->property("color").value<QColor>() != e.theme.background());
            QVERIFY(p->property("radius").toReal() > 0);
            QVERIFY(all.left() > 0 && all.right() < width);
            QCOMPARE(all.width(), box(panels[0]).width());
            // Its heading: the folder, then the name, larger and heavier than a track's title.
            QQuickItem *name = e.find("queueSectionName", p), *folder = e.find("queueSectionFolder", p);
            QVERIFY(name && folder);
            const QFont f = name->property("font").value<QFont>();
            QVERIFY(f.pixelSize() > 15 && f.weight() > QFont::DemiBold);
            QCOMPARE(f.capitalization(), QFont::MixedCase);
            QVERIFY(box(folder).right() <= box(name).left() + name->property("leftPadding").toReal());
            QVERIFY(!name->property("truncated").toBool());
            pad = box(name).left() - all.left();
            // Everything in it is inside its padding, and no text runs into another.
            QList<QQuickItem*> texts = textsIn(p);
            texts.removeIf([](QQuickItem* t) { return t->property("text").toString() == "›"; });  // turned, in a tall box
            QVERIFY(texts.size() > 4);
            const QRectF inside = all.adjusted(pad - 1, pad - 1, 1 - pad, 1 - pad);
            for (int i = 0; i < texts.size(); ++i) {
                const QRectF a = box(texts[i]);
                const QString said = texts[i]->property("text").toString();
                QVERIFY2(inside.contains(a), qPrintable(said));
                if (texts[i] == name) continue;  // the chevron is in its left padding
                for (int j = i + 1; j < texts.size(); ++j)
                    if (texts[j] != name)
                        QVERIFY2(!a.adjusted(1, 1, -1, -1).intersects(box(texts[j])),
                                 qPrintable(said + " / " + texts[j]->property("text").toString()));
            }
        }
        for (int i = 1; i < panels.size(); ++i) QVERIFY(box(panels[i]).top() - box(panels[i - 1]).bottom() >= 1.5 * pad);
        // The runner and + Add, on the heading's right where there's room.
        if (width >= 1100) {
            const QRectF name = box(e.find("queueSectionName", panels[0])), add = box(e.find("queueAdd", panels[0]));
            QVERIFY(add.top() < name.bottom() && add.bottom() > name.top());
            QCOMPARE(qRound(box(panels[0]).right() - add.right()), qRound(pad));
        }
        // The folded one is shorter, and has neither.
        QVERIFY(panels[1]->height() < panels[0]->height());
        QVERIFY(!e.find("queueAdd", panels[1]) && !e.find("queueNarrowAdd", panels[1]));
        // Status colors are the theme's own, as they were.
        QCOMPARE(e.find("queueRowStatus:sbook")->property("color").value<QColor>(), e.theme.palette(4));
        // The cards, the legend and past runs are on the page itself.
        for (const char* out : {"queueNeedsSection", "queueLegend"}) {
            QQuickItem* i = e.find(out);
            QCOMPARE(!!i, width >= 620 || QByteArray(out) != "queueLegend");
            for (QQuickItem* p : panels) QVERIFY(!i || !box(i).intersects(box(p)));
        }
    }

    // Past runs stay below the panels, outside of them.
    void pagePanelsLeavePastRunsOut() {
        Everywhere e;
        e.threeRepos();
        e.daemon.items[e.web] << ManyRepos::item("qold1", "An old one", "dropped", {{"finished", "2026-12-20T10:00:00Z"}});
        e.openPage(1100, 1900);
        QTRY_VERIFY(e.section(e.api) && e.find("queuePastSection"));
        e.settle();
        QQuickItem *past = e.find("queuePastSection"), *last = e.section(e.api);
        QVERIFY(past->mapToScene({0, 0}).y() >= last->mapToScene({0, last->height()}).y());
    }

    // One repository has no panel: its section is as it was. With a second,
    // both have one, and it goes again with that one.
    void pageWithOneRepositoryHasNoPanel() {
        using M = ManyRepos;
        Everywhere e;
        e.web = e.daemon.add("only", {M::item("qaaa1", "One", "ready")});
        e.openPage(1100, 900);
        QTRY_VERIFY(e.find("queueStation:qaaa1"));
        e.settle();
        const auto plain = [&] {
            QQuickItem *p = e.section(e.web), *name = e.find("queueSectionName", p);
            const QFont f = name->property("font").value<QFont>();
            return p->property("color").value<QColor>().alpha() == 0 && !e.find("queueSectionFolder", p)
                   && name->mapToScene({0, 0}).x() == p->mapToScene({0, 0}).x()
                   && f.pixelSize() == 16 && f.weight() == QFont::DemiBold;
        };
        QVERIFY(plain());
        e.shot("panels-one");
        const QString other = e.daemon.add("second", {M::item("qbbb1", "Two", "ready")});
        e.daemon.changed(other);
        QTRY_VERIFY(e.section(other) && e.find("queueSectionFolder", e.section(e.web)));
        QVERIFY(!plain());
        e.daemon.set(other, "qbbb1", "state", "done");
        QTRY_VERIFY(!e.section(other));
        QTRY_VERIFY(plain());
    }

    // A long name is cut short beside the runner and + Add, or its steps, and
    // its tooltip has it whole.
    void pageElidesALongName_data() {
        QTest::addColumn<int>("width");
        QTest::addColumn<bool>("folded");
        QTest::newRow("pane") << 1100 << false;
        QTest::newRow("folded") << 1100 << true;
        QTest::newRow("just wide") << 640 << false;
        QTest::newRow("narrow") << 480 << false;
        QTest::newRow("narrow, folded") << 480 << true;
    }
    void pageElidesALongName() {
        QFETCH(int, width);
        QFETCH(bool, folded);
        using M = ManyRepos;
        Everywhere e;
        const QString longName = "a-repository-whose-Name-goes-on-for-much-longer-than-any-heading-on-this-page-could-ever-have-the-room-to-show-whole-beside-its-runner";
        e.web = e.daemon.add(longName, {M::item("qaaa1", "One", "running", {{"task", "t"}, {"step", M::step("Working", 3)}})});
        e.api = e.daemon.add("api", {M::item("qbbb1", "Two", "ready")});
        e.openPage(width, 900);
        QTRY_VERIFY(e.section(e.web) && e.section(e.api));
        e.settle();
        if (folded) e.tap("queueFold", e.section(e.web));
        e.settle();
        QQuickItem *p = e.section(e.web), *name = e.find("queueSectionName", p);
        QCOMPARE(e.text("queueSectionName", p), longName);  // as its folder is written
        QVERIFY(name->property("truncated").toBool());
        const auto box = [](QQuickItem* i) { return i->mapRectToScene({0, 0, i->width(), i->height()}); };
        QVERIFY(box(p).contains(box(name)));
        for (const char* other : {"queueRunnerButton", "queueNarrowRunner", "queueAdd", "queueNarrowAdd", "queueFoldedCount", "queueStepNames"})
            if (QQuickItem* i = e.find(other, p)) QVERIFY2(!box(i).intersects(box(name)), other);
        if (width == 1100 && !folded) {
            const QRectF add = box(e.find("queueAdd", p));  // still on its right
            QVERIFY(add.top() < box(name).bottom() && add.left() > box(name).right());
        }
        e.shot(QString("panels-long-name-%1%2").arg(width).arg(folded ? "-folded" : ""));
        QTest::mouseMove(e.window.get(), box(name).center().toPoint());
        QTRY_VERIFY(Asks::says(e.window->contentItem(), longName + " · main"));
    }

    // Fold all, then Open all; and each repository as it was left, in a page
    // made anew as after a restart.
    void pageFoldsAllAndRemembers() {
        Everywhere e;
        e.threeRepos();
        e.openPage(1100, 1100);
        QTRY_VERIFY(e.section(e.docs) && e.section(e.api));
        e.settle();
        const QStringList all{e.web, e.docs, e.api};
        auto settings = [&] {
            QFile f(e.dir.filePath("config.toml"));
            return f.open(QIODevice::ReadOnly) ? f.readAll() : QByteArray();
        };
        const QByteArray before = settings();
        auto folded = [&] {
            QStringList out;
            for (const QString& r : all)
                if (e.section(r) && e.section(r)->property("folded").toBool()) out << r;
            return out;
        };
        QCOMPARE(e.text("queueFoldAllText"), QString("Fold all"));
        e.tap("queueFold", e.section(e.docs));
        QTRY_COMPARE(folded(), QStringList{e.docs});
        QCOMPARE(e.text("queueFoldAllText"), QString("Fold all"));  // not all yet
        e.tap("queueFoldAll");
        QTRY_COMPARE(folded(), all);
        QCOMPARE(e.text("queueFoldAllText"), QString("Open all"));
        QVERIFY(e.find("queueNeedsCard:qexp1") && e.find("queueNeedsCard:qlim1"));
        QCOMPARE(dots(e, "qexp1"), (QStringList{"blocked", "o", "o", "o", "o"}));
        QCOMPARE(dots(e, "qlim1"), (QStringList{"d", "d", "d", "review", "o"}));
        e.settle();
        e.shot("fold-all");
        e.tap("queueFold", e.section(e.api));
        QTRY_COMPARE(folded(), (QStringList{e.web, e.docs}));

        // Restarted: as they were, and a new one is open.
        e.window.reset();
        const QString fresh = e.daemon.add("brand-new", {ManyRepos::item("qnew1", "First", "ready")});
        e.openPage(1100, 1100);
        QTRY_VERIFY(e.section(fresh) && e.find("queueStation:qnew1"));
        QTRY_COMPARE(folded(), (QStringList{e.web, e.docs}));
        QVERIFY(e.find("queueStation:qlim1", e.section(e.api)));
        e.tap("queueFoldAll");
        QTRY_COMPARE(e.text("queueFoldAllText"), QString("Open all"));
        e.tap("queueFoldAll");
        QTRY_VERIFY(folded().isEmpty());
        QCOMPARE(e.text("queueFoldAllText"), QString("Fold all"));
        e.window.reset();
        e.openPage(1100, 1100);
        QTRY_VERIFY(e.section(e.docs));
        QVERIFY(folded().isEmpty());
        QCOMPARE(settings(), before);  // it isn't one

        // With one repository there's nothing to fold all of.
        Everywhere one;
        one.web = one.daemon.add("only", {ManyRepos::item("qaaa1", "One", "ready")});
        one.openPage();
        QTRY_VERIFY(one.find("queueStation:qaaa1"));
        QVERIFY(!one.find("queueFoldAll"));
        one.tap("queueFold");
        QTRY_VERIFY(one.find("queueRow:qaaa1"));
    }

    // Folded, a card's Accept and a row's drawer are still its own
    // repository's, and accepted work opens as its card does.
    void foldedRowsActInTheirOwnRepository() {
        Everywhere e;
        e.threeRepos();
        // The same id in two repositories.
        e.daemon.items[e.web] << ManyRepos::item("qlim1", "Another repository's", "running", {{"task", "t9"}});
        e.daemon.addPr(e.docs, "qrel1", "Release notes", 37, {});
        e.daemon.addAccepted(e.docs, "sgls1", "Glossary", {});
        e.openPage(1100, 2100);
        QTRY_VERIFY(e.section(e.docs) && e.section(e.api));
        e.tap("queueFoldAll");
        QTRY_VERIFY(e.find("queueRow:qlim1", e.section(e.api)));
        e.settle();
        e.tap("queueNeedsAccept:qlim1");
        QTRY_COMPARE(e.daemon.asked.size(), 1);
        QCOMPARE(e.daemon.asked[0]["action"].toString(), QString("queue_accept"));
        QCOMPARE(e.daemon.asked[0]["id"].toString(), QString("qlim1"));
        QCOMPARE(e.daemon.asked[0]["cwd"].toString(), e.api);
        e.daemon.ok(0);
        e.settle();
        auto opens = [&](const QString& row, const QString& root, const QString& id) {
            e.tap(row, e.section(root));
            QTRY_VERIFY(e.drawer());
            QCOMPARE(e.view()->property("directory").toString(), root);
            QCOMPARE(e.view()->property("selected").toString(), id);
            QTest::qWait(300);
            QVERIFY(e.section(root)->property("folded").toBool());
            e.tap("queueDrawerClose");
            QTRY_VERIFY(!e.drawer());
            QTest::qWait(300);
        };
        opens("queueRowTitle:qlim1", e.api, "qlim1");
        opens("queueRowTitle:qlim1", e.web, "qlim1");
        opens("queueRowStatus:sbook", e.docs, "qtwo1");  // its current phase
        opens("queueRowTitle:qrel1", e.docs, "qrel1");
        // An accepted stack's last phase, from its card and from its row.
        e.tap("queueNeedsWhere:sgls1");
        QTRY_VERIFY(e.drawer());
        QCOMPARE(e.view()->property("selected").toString(), QString("qgls3"));
        QTest::qWait(300);
        e.tap("queueDrawerClose");
        QTRY_VERIFY(!e.drawer());
        QTest::qWait(300);
        opens("queueRowTitle:sgls1", e.docs, "qgls3");
        // It answers from its drawer, to its own worker.
        e.tap("queueRowTitle:qexp1");
        QTRY_VERIFY(e.drawer());
        QTest::qWait(300);
        e.tap("queueAnswer");
        e.type("commas");
        e.tap("queueSendAnswer");
        QTRY_COMPARE(e.daemon.asked.size(), 2);
        QCOMPARE(e.daemon.asked[1]["pane_id"].toString(), QString("p3"));
        e.tap("queueDrawerClose");
        QTRY_VERIFY(!e.drawer());
        QTest::qWait(300);
        // A double click on a card's button is one push, and opens nothing.
        e.tap("queueStackPr:sgls1");
        e.tap("queueStackPr:sgls1");
        QTRY_COMPARE(e.daemon.asked.size(), 3);
        QCOMPARE(e.daemon.asked[2]["cwd"].toString(), e.docs);
        e.settle();
        QVERIFY(!e.drawer());
        QCOMPARE(e.daemon.asked.size(), 3);
    }

    // Its work moves on while it's folded: the same row, with its dots and
    // status, from the first turn to its PR.
    void foldedRowsFollowTheirItems() {
        using M = ManyRepos;
        Everywhere e;
        e.threeRepos();
        e.openPage(1100, 1900);
        QTRY_VERIFY(e.section(e.docs));
        e.tap("queueFoldAll");
        QTRY_VERIFY(e.find("queueRow:qrea1"));
        e.settle();
        QCOMPARE(dots(e, "qrea1"), (QStringList{"o", "o", "o", "o", "o"}));
        const QJsonObject working = M::step("Working", 3);
        e.daemon.set(e.web, "qrea1", "step", working);
        e.daemon.set(e.web, "qrea1", "state", "running");
        QTRY_COMPARE(dots(e, "qrea1"), (QStringList{"running", "o", "o", "o", "o"}));
        QPointer<QQuickItem> row = e.find("queueRow:qrea1");
        QVERIFY(e.text("queueRowStatus:qrea1").startsWith("Working · 3m"));
        QCOMPARE(e.text("queueFoldedCount", e.section(e.web)), QString("3 running"));
        e.daemon.set(e.web, "qrea1", "step", M::step("Running the checks", 1));
        e.daemon.set(e.web, "qrea1", "state", "checking");
        QTRY_COMPARE(dots(e, "qrea1"), (QStringList{"d", "running", "o", "o", "o"}));
        QVERIFY(e.text("queueRowStatus:qrea1").startsWith("Running the checks · 1m"));
        e.daemon.set(e.web, "qrea1", "agent_review", "reviewing");
        e.daemon.set(e.web, "qrea1", "checks", "pass");
        e.daemon.set(e.web, "qrea1", "state", "review");
        QTRY_COMPARE(dots(e, "qrea1"), (QStringList{"d", "d", "review", "o", "o"}));
        e.daemon.set(e.web, "qrea1", "step", M::step("Fixing what the reviewer found", 2, 2));
        e.daemon.set(e.web, "qrea1", "agent_review", "");
        e.daemon.set(e.web, "qrea1", "state", "running");
        QTRY_COMPARE(dots(e, "qrea1"), (QStringList{"running", "o", "o", "o", "o"}));
        QVERIFY(e.text("queueRowStatus:qrea1").contains("round 2"));
        e.daemon.set(e.web, "qrea1", "step", M::step("Waiting for your review", 1, 2));
        e.daemon.set(e.web, "qrea1", "state", "review");
        QTRY_COMPARE(dots(e, "qrea1"), (QStringList{"d", "d", "d", "review", "o"}));
        QVERIFY(e.find("queueNeedsCard:qrea1"));
        QVERIFY(row);  // one row all along
        // A stack goes on to its next phase.
        e.daemon.set(e.docs, "qtwo1", "state", "done");
        QTRY_COMPARE(e.text("queueRowPhase:sbook"), QString("3 of 5"));
        QCOMPARE(dots(e, "sbook"), (QStringList{"o", "o", "o", "o", "o"}));
    }

    // Folding, that repository or all of them, leaves an open drawer and the
    // answer being typed in it.
    void foldingKeepsADraft() {
        Everywhere e;
        e.threeRepos();
        e.openPage(1100, 2100);
        QTRY_VERIFY(e.section(e.docs) && e.section(e.api));
        e.settle();
        e.openItem(e.api, "qexp1");
        QTRY_VERIFY(e.drawer());
        QTest::qWait(300);
        e.tap("queueAnswer");
        e.type("semi");
        QPointer<QQuickItem> focus = e.window->activeFocusItem();
        auto same = [&] {
            return e.drawer() && e.view()->property("selected").toString() == "qexp1" && e.text("queueAnswer") == "semi"
                   && e.window->activeFocusItem() == focus;
        };
        QVERIFY(focus && same());
        e.tap("queueFold", e.section(e.api));
        QTRY_VERIFY(e.find("queueRow:qexp1"));
        e.settle();
        QVERIFY(same());
        e.shot("fold-drawer");
        e.tap("queueFoldAll");
        QTRY_VERIFY(e.find("queueRow:qtim1"));
        e.settle();
        QVERIFY(same());
        e.tap("queueFoldAll");
        QTRY_VERIFY(e.find("queueStation:qexp1"));
        e.settle();
        QVERIFY(same());
        e.type("colons");
        e.tap("queueSendAnswer");
        QTRY_COMPARE(e.daemon.asked.size(), 1);
        QCOMPARE(e.daemon.asked[0]["text"].toString(), QString("semicolons"));
        QCOMPARE(e.daemon.asked[0]["pane_id"].toString(), QString("p3"));
    }

    // The sidebar is the focused pane's queue, with one line when others need
    // you: how many, never its own, and gone with the last. A click opens the page.
    void sidebarSaysWhatOthersNeed_data() {
        QTest::addColumn<int>("width");
        QTest::newRow("sidebar at its default width") << 240;
        QTest::newRow("sidebar") << 360;
    }
    void sidebarSaysWhatOthersNeed() {
        QFETCH(int, width);
        Everywhere e;
        e.threeRepos();
        e.open(width);
        QTRY_VERIFY(e.find("queueLooseLine:qtim1"));
        QTRY_COMPARE(e.text("queueOthersText"), QString("2 need you in other repos"));
        QCOMPARE(e.text("sidebarQueueRepo"), QString("cortland-linux"));
        QVERIFY(!e.find("queueScope"));
        QQuickItem* line = e.find("queueOthers");
        QCOMPARE(line->mapToScene({0, line->height()}).y(), qreal(e.window->height()));
        e.shot(QString("sidebar-%1").arg(width));
        QSignalSpy opened(e.host, SIGNAL(openQueue(QString)));
        e.tap("queueOthersText");
        QCOMPARE(opened.count(), 1);
        QCOMPARE(opened.takeFirst()[0].toString(), e.web);
        e.tap("sidebarQueueExpand");
        QCOMPARE(opened.count(), 1);
        QCOMPARE(opened[0][0].toString(), e.web);

        // The one that needs you has the focus: not counted.
        e.focus(e.api, "p");
        QTRY_VERIFY(e.find("queueNeedsCard:qexp1"));
        e.settle();
        QVERIFY(!e.find("queueOthers"));
        // Neither when it can't be read.
        e.daemon.unreadable << e.api;
        e.daemon.changed(e.api);
        QTRY_VERIFY(!e.find("queueNeedsCard:qexp1"));
        e.settle();
        QVERIFY(!e.find("queueOthers"));
        e.daemon.unreadable.clear();
        e.focus(e.docs, "q");
        QTRY_COMPARE(e.text("queueOthersText"), QString("2 need you in other repos"));
        e.daemon.set(e.api, "qexp1", "state", "running");
        QTRY_COMPARE(e.text("queueOthersText"), QString("1 needs you in another repo"));
        e.daemon.set(e.docs, "qtwo1", "state", "review");  // its own
        QTRY_COMPARE(e.panel->property("attention").toInt(), 2);
        QCOMPARE(e.text("queueOthersText"), QString("1 needs you in another repo"));
        e.daemon.set(e.api, "qlim1", "state", "done");
        QTRY_VERIFY(!e.find("queueOthers"));
        QCOMPARE(e.panel->property("attention").toInt(), 1);
    }

    // The badge counts every repository, also with another panel showing.
    void badgeCountsEveryRepository() {
        Everywhere e;
        e.threeRepos();
        e.open();
        QTRY_COMPARE(e.host->property("queueAttention").toInt(), 2);
        e.host->setProperty("panel", "files");
        e.settle();
        QVERIFY(!e.find("queueOthers"));
        e.daemon.set(e.docs, "qtwo1", "state", "blocked");
        QTRY_COMPARE(e.host->property("queueAttention").toInt(), 3);
        e.focus(e.api, "p");
        e.settle();
        QCOMPARE(e.host->property("queueAttention").toInt(), 3);
        e.daemon.set(e.api, "qexp1", "state", "done");
        QTRY_COMPARE(e.host->property("queueAttention").toInt(), 2);
    }

    // `[queue] all_repos` from before: neither value changes anything, or is
    // complained about, and it's left as it is.
    void oldAllReposSettingChangesNothing_data() {
        QTest::addColumn<QByteArray>("value");
        QTest::newRow("true") << QByteArray("true");
        QTest::newRow("false") << QByteArray("false");
    }
    void oldAllReposSettingChangesNothing() {
        QFETCH(QByteArray, value);
        const QByteArray toml = "[queue]\nall_repos = " + value + "\n";
        for (const bool page : {false, true}) {
            Everywhere e;
            QFile f(e.dir.filePath("config.toml"));
            QVERIFY(f.open(QIODevice::WriteOnly) && f.write(toml) == toml.size());
            f.close();
            QStringList said;
            static QStringList* into = nullptr;
            into = &said;
            const QtMessageHandler was = qInstallMessageHandler([](QtMsgType t, const QMessageLogContext&, const QString& m) {
                if (t != QtDebugMsg && t != QtInfoMsg) *into << m;
            });
            e.config = std::make_unique<Config>(f.fileName());
            qInstallMessageHandler(was);
            QCOMPARE(said, QStringList());
            QVERIFY(e.config->queueEnabled());
            e.threeRepos();
            if (page) {
                e.openPage(1100, 1200);
                QTRY_COMPARE(e.sections(), (QStringList{e.web, e.docs, e.api}));
            } else {
                e.open();
                QTRY_VERIFY(e.find("queueLooseLine:qtim1"));
                QTRY_COMPARE(e.text("queueOthersText"), QString("2 need you in other repos"));
                QVERIFY(!e.find("queueNeedsCard:qexp1"));
            }
            QVERIFY(f.open(QIODevice::ReadOnly));
            QCOMPARE(f.readAll(), toml);
        }
    }

    // A remote window has this machine's other queues nowhere: the page is the
    // one repository, as it was, and the sidebar has no line.
    void remoteWindowShowsOneRepository() {
        {
            Everywhere e;
            e.threeRepos();
            e.remote.insert("isRemote", true);
            e.openPage(1100, 900);
            QTRY_VERIFY(e.find("queueStation:qtim1"));
            e.settle();
            QCOMPARE(e.text("queueRepoName"), QString("cortland-linux · main"));
            QVERIFY(e.find("queueTracksSection") && e.sections().isEmpty() && !e.find("queueNeedsCard:qexp1"));
            QCOMPARE(e.daemon.overviews, 0);
            QCOMPARE(QSet<QString>(e.daemon.lists.cbegin(), e.daemon.lists.cend()), QSet<QString>{e.web});
            e.openItem(e.web, "qtim1");
            QTRY_VERIFY(e.drawer());
        }
        Everywhere e;
        e.threeRepos();
        e.remote.insert("isRemote", true);
        e.open();
        e.settle();
        QVERIFY(!e.find("queueOthers"));
        QCOMPARE(e.daemon.overviews, 0);
    }

    // A repository's queue is read only while the page shows.
    void hiddenPageReadsNothing() {
        Everywhere e;
        e.threeRepos();
        e.openPage();
        QTRY_VERIFY(e.section(e.docs));
        e.settle();
        e.host->setVisible(false);
        e.settle();
        e.daemon.lists.clear();
        const int overviews = e.daemon.overviews;
        e.daemon.set(e.docs, "qtwo1", "state", "review");
        e.settle();
        QCOMPARE(e.daemon.lists, QStringList());
        QCOMPARE(e.daemon.overviews, overviews);
        e.host->setVisible(true);
        QTRY_VERIFY(e.find("queueNeedsCard:qtwo1"));
    }

    // What a fix's agent is doing, under what it's fixing, on the card and in
    // the drawer. At work, nothing there asks for you; waiting, Go to
    // agent is the filled button. It changes with no answer from cortlandd.
    void aFixsAgentSaysWhatItIsDoing_data() {
        QTest::addColumn<int>("width");
        QTest::newRow("sidebar") << 360;
        QTest::newRow("page") << 1100;
    }
    void aFixsAgentSaysWhatItIsDoing() {
        QFETCH(int, width);
        using M = ManyRepos;
        Everywhere e;
        e.threeRepos();
        const auto agent = [](const char* state, const char* text, int minutes, bool ended = false) {
            QJsonObject o{{"state", state}};
            if (*text) o["text"] = text;
            if (minutes >= 0) o["since"] = QDateTime::currentDateTimeUtc().addSecs(-60 * minutes - 5).toString(Qt::ISODateWithMs);
            if (ended) o["ended"] = true;
            return o;
        };
        const QJsonObject working = agent("working", "Working", 12), checks = agent("working", "Running the checks", 4),
                          waiting = agent("waiting", "", 3, true), unknown = agent("unknown", "", -1);
        e.daemon.addAccepted(e.api, "simp1", "Import from CSV", {{"candidate", M::conflict()}, {"fix_pane", "p9"}, {"fix_agent", unknown}});
        e.daemon.addPr(e.web, "qrel1", "Release notes", 37,
                       {{"pr", M::pr(37, "app-tests", "FAILURE")}, {"fix_pane", "p8"}, {"fix_agent", checks}});
        e.open(width, 1200);
        if (width < 620) e.focus(e.api, "p");
        const auto filled = [&](const QString& button) { return e.find(button)->property("primary").toBool(); };
        const auto now = [&](const QJsonObject& a) { QueueEvents::instance()->notifyFix(e.api, "simp1", a); };
        struct Say { QJsonObject agent; QString text, name; bool fills; };
        const QList<Say> all{{working, "An agent is fixing it · Working · 12m", "working", false},
                             {checks, "An agent is fixing it · Running the checks · 4m", "checks", false},
                             {waiting, "The fix's agent is waiting for you · 3m", "waiting", true},
                             {unknown, "An agent is open on this fix", "unknown", true}};

        // Its card, then the drawer.
        QTRY_COMPARE(e.text("queueNextAgent:simp1"), all.last().text);
        e.settle();
        const qsizetype asked = e.daemon.lists.size();
        for (const Say& s : all) {
            now(s.agent);
            QTRY_COMPARE(e.text("queueNextAgent:simp1"), s.text);
            QCOMPARE(e.text("queueNextHeadline:simp1"), QString("Conflict with main · 1 file"));
            QCOMPARE(e.text("queueStackPr:simp1"), QString("Go to agent"));
            QCOMPARE(filled("queueStackPr:simp1"), s.fills);
            QQuickItem* line = e.find("queueNextAgent:simp1");
            QVERIFY(line->mapToItem(e.host, QPointF(line->width(), 0)).x() <= width);
            e.settle();
            e.shot(QString("card-%1-%2").arg(s.name).arg(width));
        }
        now({});  // its pane closed
        QTRY_VERIFY(e.text("queueNextAgent:simp1").isEmpty());
        QCOMPARE(e.daemon.lists.size(), asked);
        // Commits, while it's still at it, and after.
        now(checks);
        e.daemon.say(e.api, "simp1", {{"candidate", QJsonValue()}, {"status", "fix_commits"},
                                      {"fix", QJsonObject{{"tip", "beef"}, {"commits", 1}, {"text", "1 new commit from your fix"}}}});
        QTRY_COMPARE(e.text("queueNextAgent:simp1"), QString("The fix's agent is still working · Running the checks · 4m"));
        QCOMPARE(e.text("queueNextHeadline:simp1"), QString("1 new commit from your fix"));
        QCOMPARE(e.text("queueStackPr:simp1"), QString("Open PR"));
        e.settle();
        e.shot(QString("card-commits-%1").arg(width));
        now(waiting);
        QTRY_VERIFY(e.text("queueNextAgent:simp1").isEmpty());

        if (width < 620) {
            e.focus(e.web, "q");
            QTRY_VERIFY(e.find("queueLooseLine:qtim1"));
        }
        e.openItem(e.web, "qrel1");
        QTRY_VERIFY(e.drawer());
        for (const Say& s : {all[1], all[2]}) {
            QueueEvents::instance()->notifyFix(e.web, "qrel1", s.agent);
            QTRY_VERIFY(e.find("queueDrawerNext"));
            QTRY_COMPARE(e.text("queueDrawerNext"), QString("Go to agent"));
            QTRY_COMPARE(filled("queueDrawerNext"), s.fills);
            QTRY_COMPARE(e.text("queueNextAgent:qrel1"), s.text);
            e.settle();
            e.shot(QString("drawer-%1-%2").arg(s.name).arg(width));
        }
    }

    // A worker that runs tests itself says so on its row, beside a fix's agent
    // that runs the checks.
    void rowsSayWhenAWorkerRunsTests_data() {
        QTest::addColumn<int>("width");
        QTest::newRow("sidebar") << 360;
        QTest::newRow("page") << 1100;
    }
    void rowsSayWhenAWorkerRunsTests() {
        QFETCH(int, width);
        using M = ManyRepos;
        Everywhere e;
        e.web = e.daemon.add("cortland-linux",
            {M::item("qczcd", "Stop the remote helpers test timing out", "running", {{"task", "t1"}, {"pane", "p1"}, {"step", M::step("Running tests", 6)}}),
             M::item("qread", "Shorter names", "running", {{"task", "t2"}, {"pane", "p2"}, {"step", M::step("Working", 12)}})});
        const QJsonObject checks{{"state", "working"}, {"text", "Running the checks"},
                                 {"since", QDateTime::currentDateTimeUtc().addSecs(-245).toString(Qt::ISODateWithMs)}};
        e.daemon.addAccepted(e.web, "sswvc", "Import from CSV", {{"candidate", M::conflict()}, {"fix_pane", "p9"}, {"fix_agent", checks}});
        e.open(width, 900);
        // In the sidebar with its id, and the time in its tooltip, as any step's.
        const bool wide = width >= 620;
        const QString row = wide ? "queueStationStatus:" : "queueLooseStatus:";
        QTRY_COMPARE(e.text(row + "qczcd"), QString("qczcd · Running tests") + (wide ? " · 6m" : ""));
        QCOMPARE(e.text(row + "qread"), QString("qread · Working") + (wide ? " · 12m" : ""));
        QCOMPARE(e.text("queueNextAgent:sswvc"), QString("An agent is fixing it · Running the checks · 4m"));
        e.settle();
        e.shot(QString("rows-tests-%1").arg(width));
    }

    // Add item from the palette with the panel hidden: the focused pane's
    // repository, not the one the panel last showed.
    void addItemWhileHiddenIsForTheFocusedPane() {
        Everywhere e;
        e.threeRepos();
        e.open();
        e.host->setProperty("panel", "files");
        e.focus(e.docs, "p");
        e.settle();
        QMetaObject::invokeMethod(e.host, "addQueueItem");
        QTRY_COMPARE(e.daemon.asked.size(), 1);
        QCOMPARE(e.daemon.asked[0]["cwd"].toString(), e.docs);
    }
};

QTEST_MAIN(QueueUiTests)
#include "queue_ui_tests.moc"
