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
#include "queuetimeline.h"
#include "queueverification.h"
#include "theme.h"

#include <QDateTime>
#include <QDesktopServices>
#include <QElapsedTimer>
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
    QHash<QString, QJsonArray> items, stacks;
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
            if (!roots.contains(cwd)) return c->reply({{"ok", false}, {"error", "No queue here"}});
            return say({{"root", cwd}, {"default_branch", "main"}, {"items", items[cwd]}, {"stacks", stacks[cwd]}});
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

// The panel over ManyRepos, with the real Config (the switch is kept there):
// in the real sidebar with its rail badge, or as a pane. `web` is the focused
// pane's repository.
struct Everywhere {
    static inline QtMessageHandler s_previous = nullptr;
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
    QObject* panel = nullptr;     // the QueuePanel
    QString web, api, docs;

    Everywhere() {
        // The sidebar's other panels have nothing to show here.
        s_previous = qInstallMessageHandler([](QtMsgType t, const QMessageLogContext& ctx, const QString& msg) {
            static const QRegularExpression others("^qrc:/(?!Queue)|^qrc:/QueueLeadLine");
            if (!others.match(msg).hasMatch()) s_previous(t, ctx, msg);
        });
        QDesktopServices::setUrlHandler("https", &urls, "open");
        remote.insert("isRemote", false);
        remote.insert("fsSupported", true);
        config = std::make_unique<Config>(dir.filePath("config.toml"));
    }
    ~Everywhere() {
        window.reset();
        QDesktopServices::unsetUrlHandler("https");
        QueueModel::setSocketPath({});
        qInstallMessageHandler(s_previous);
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
    void open(int width = 360, int height = 700) {
        if (QueueModel::socketPath() != daemon.path()) {
            QVERIFY(daemon.listen());
            QueueModel::setSocketPath(daemon.path());
        }
        window = std::make_unique<QQuickView>();
        QQmlContext* ctx = window->rootContext();
        for (const char* name : {"automation", "approvals", "gitModel", "fileTree", "searchModel", "worktreeModel",
                                 "changesSelection", "prModel", "verifyModel", "paletteHelper", "queueEvents"})
            ctx->setContextProperty(name, &stub);
        ctx->setContextProperty("appTheme", &theme);
        ctx->setContextProperty("config", config.get());
        ctx->setContextProperty("desktop", &desktop);
        ctx->setContextProperty("riskCenter", &risks);
        ctx->setContextProperty("remoteHelper", &remote);
        const bool wide = width >= 620;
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
    // The one on screen: each repository opened has a drawer of its own.
    QQuickItem* find(const QString& name, QQuickItem* in = nullptr) {
        if (!in) in = host;
        if (!in->isVisible()) return nullptr;
        if (in->objectName() == name) return in;
        for (QQuickItem* c : in->childItems())
            if (QQuickItem* hit = find(name, c)) return hit;
        return nullptr;
    }
    QString text(const QString& name) {
        QQuickItem* i = find(name);
        return i ? i->property("text").toString() : QString();
    }
    void tap(const QString& name) {
        QQuickTest::qWaitForPolish(window.get());
        QQuickItem* i = find(name);
        QVERIFY2(i, qPrintable(name));
        QTest::mouseClick(window.get(), Qt::LeftButton, {}, i->mapToScene(QPointF(i->width() / 2, i->height() / 2)).toPoint());
    }
    QObject* view() { return panel->property("view").value<QObject*>(); }
    bool focusIn(const QString& name) {
        for (QQuickItem* i = window->activeFocusItem(); i; i = i->parentItem())
            if (i->objectName() == name) return true;
        return false;
    }
    // The focused pane's queue shows, whole.
    bool thisRepo() { return find("queueLooseCount") || find("queueLooseLine:qtim1"); }
    bool drawer() { return view()->property("drawerOpen").toBool(); }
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

            queue::TimelineLive own;
            own.ownRunMs = at(4).toMSecsSinceEpoch();
            own.progress = QJsonObject{{"passed", 3}, {"failed", 0}, {"total", 5}};
            show(own, records);
            shot("own-checks");
            QTRY_COMPARE(line(0), QString("Running the checks · 3 of 5 passed · 4m"));
            QCOMPARE(p.text("queueDrawerHeadline"), QString("Running the checks · 38m so far"));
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
        QTest::newRow("needs you") << QJsonObject{{"verdict", "needs_you"}, {"verdict_text", "Is *this* the default?"}, {"reviews", QJsonArray{}}}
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
        QCOMPARE(p.text("queueNeedsVerdict:qrev1Signoff"), acted);

        QMetaObject::invokeMethod(p.view, "openReview", Q_ARG(QVariant, "qrev1"), Q_ARG(QVariant, false));
        QTRY_COMPARE(p.text("queueReviewVerifiedText"), closed);
        p.settle();
        QCOMPARE(said("queueReviewExceptions"), exceptions);
        QCOMPARE(p.text("queueReviewVerdictBannerSignoff"), acted);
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
        QCOMPARE(p.text("queueDrawerVerdictBannerSignoff"), back ? QString() : acted);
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
            QVERIFY2(y >= 0 && y < 900, qPrintable(QString("%1 at %2").arg(shows).arg(y)));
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

    // All: each repository's name, its entries and one line for what isn't
    // moving, the same at both widths; the badge counts them all.
    void allListsEveryRepository_data() {
        QTest::addColumn<int>("width");
        QTest::newRow("sidebar") << 360;
        QTest::newRow("sidebar at its default width") << 240;
        QTest::newRow("pane") << 1100;
    }
    void allListsEveryRepository() {
        QFETCH(int, width);
        Everywhere e;
        e.threeRepos();
        e.open(width);
        e.shot(QString("this-repo-%1").arg(width));
        QCOMPARE(e.panel->property("attention").toInt(), 0);  // this repo's
        QCOMPARE(e.daemon.overviews, 0);
        e.tap("queueScopeAll");
        QTRY_VERIFY(e.find("queueAllRepo:" + e.web) && e.find("queueAllRepo:" + e.api) && e.find("queueAllRepo:" + e.docs));
        QCOMPARE(e.text("queueAllStatus:" + e.web + ":qtim1"), QString("Running tests · 1h 16m"));
        QCOMPARE(e.text("queueAllStatus:" + e.web + ":qsig1"), QString("Fixing what the reviewer found · round 3"));
        QCOMPARE(e.text("queueAllIdleText:" + e.web), QString("3 waiting · 1 draft"));
        QCOMPARE(e.text("queueAllStatus:" + e.api + ":qexp1"), QString("Needs your answer"));
        QCOMPARE(e.text("queueAllAction:" + e.api + ":qexp1"), QString("Answer…"));
        QCOMPARE(e.text("queueAllAction:" + e.api + ":qlim1"), QString("Review"));
        QVERIFY(!e.find("queueAllAction:" + e.web + ":qtim1"));
        // The stack is one entry, at its current phase.
        QCOMPARE(e.text("queueAllTitle:" + e.docs + ":qtwo1"), QString("Write the first chapters"));
        QCOMPARE(e.text("queueAllCount:" + e.docs + ":qtwo1"), QString("2 of 5"));
        QVERIFY(!e.find("queueAllEntry:" + e.docs + ":qthr1") && !e.find("queueAllIdle:" + e.docs));
        QCOMPARE(e.panel->property("attention").toInt(), 2);
        if (width >= 620) QCOMPARE(e.text("queueAllNeeds"), QString("2 need you"));
        else QCOMPARE(e.text("sidebarQueueRepo"), QString("2 need you"));
        e.settle();
        e.shot(QString("all-%1").arg(width));

        // An entry opens its drawer, in its own repository.
        e.tap("queueAllEntry:" + e.docs + ":qtwo1");
        QTRY_VERIFY(e.drawer());
        QCOMPARE(e.view()->property("selected").toString(), QString("qtwo1"));
        QCOMPARE(e.daemon.lists.last(), e.docs);
        QTest::qWait(300);
        e.shot(QString("all-drawer-%1").arg(width));
        QTest::keyClick(e.window.get(), Qt::Key_Escape);
        if (e.drawer()) e.tap("queueDrawerClose");
        QTRY_VERIFY(!e.drawer());
        QTest::qWait(300);

        // Its name opens its whole queue; All goes back to the list.
        e.tap("queueAllRepo:" + e.docs);
        QTRY_VERIFY(!e.find("queueAllList"));
        QTRY_VERIFY(e.find("queueTracksSection"));
        QCOMPARE(e.view()->property("directory").toString(), e.docs);
        QCOMPARE(e.panel->property("attention").toInt(), 2);
        e.settle();
        e.shot(QString("one-of-all-%1").arg(width));
        e.tap("queueScopeAll");
        QTRY_VERIFY(e.find("queueAllList"));
        // So does the line for what isn't moving.
        e.tap("queueAllIdle:" + e.web);
        QTRY_COMPARE(e.panel->property("repo").toString(), e.web);
        // This repo: the focused pane's again.
        e.tap("queueScopeHere");
        QTRY_VERIFY(!e.panel->property("all").toBool());
        QTRY_VERIFY(e.thisRepo());
        QCOMPARE(e.panel->property("attention").toInt(), 0);
    }

    // The sidebar's switch has a row of its own under the title row, which has
    // room for the repository's name or how many things need you.
    void switchHasItsOwnRow_data() {
        QTest::addColumn<int>("width");
        QTest::newRow("240") << 240;
        QTest::newRow("360") << 360;
    }
    void switchHasItsOwnRow() {
        QFETCH(int, width);
        Everywhere e;
        e.threeRepos();
        e.open(width);
        auto rect = [&](const QString& name) {
            QQuickItem* i = e.find(name);
            return i ? i->mapRectToScene(QRectF(0, 0, i->width(), i->height())) : QRectF();
        };
        // Where the panel starts: the header's height.
        auto headerHeight = [&] { return qobject_cast<QQuickItem*>(e.panel)->mapToScene(QPointF()).y(); };
        auto laidOut = [&](const QString& says) {
            QCOMPARE(e.text("sidebarQueueRepo"), says);
            QVERIFY(!e.find("sidebarQueueRepo")->property("truncated").toBool());
            QCOMPARE(rect("queueScope"), QRectF(12, 32, width - 24, 24));
            QVERIFY(rect("sidebarQueueRepo").bottom() <= 32);
            QVERIFY(rect("sidebarQueueRepo").right() <= rect("sidebarQueueExpand").left());
            QCOMPARE(rect("queueScopeHere"), QRectF(12, 32, (width - 24) / 2.0, 24));
            QCOMPARE(rect("queueScopeAll"), QRectF(width / 2.0, 32, (width - 24) / 2.0, 24));
            QCOMPARE(headerHeight(), 66.0);
        };
        laidOut("cortland-linux");
        e.tap("queueScopeAll");
        QTRY_VERIFY(e.find("queueAllRepo:" + e.docs));
        e.settle();
        laidOut("2 need you");
        e.tap("queueAllRepo:" + e.docs);
        QTRY_COMPARE(e.panel->property("repo").toString(), e.docs);
        e.settle();
        laidOut("handbook");

        // It grows with the sidebar's text.
        QVERIFY(e.config->setNumber("sidebar", "font_size", 19.5));
        e.settle();
        QCOMPARE(rect("queueScope").height(), 36.0);
        QCOMPARE(headerHeight(), 48.0 + 36 + 15);
        QVERIFY(e.config->setNumber("sidebar", "font_size", 13));

        // Other panels' headers are the title row alone, and so is the queue's
        // in a remote window.
        for (const char* other : {"agents", "changes", "files", "search"}) {
            e.host->setProperty("panel", other);
            e.settle();
            QVERIFY(!e.find("queueScope"));
            QCOMPARE(qobject_cast<QQuickItem*>(e.panel)->parentItem()->y(), 32.0);
        }
        e.host->setProperty("panel", "queue");
        e.remote.insert("isRemote", true);
        e.settle();
        QVERIFY(!e.find("queueScope"));
        QCOMPARE(headerHeight(), 32.0);
    }

    // A repository opened from All: its name in the title row, All still lit.
    void allStaysLitOverOneRepository_data() {
        QTest::addColumn<int>("width");
        QTest::newRow("sidebar at its default width") << 240;
        QTest::newRow("sidebar") << 360;
        QTest::newRow("pane") << 1100;
    }
    void allStaysLitOverOneRepository() {
        QFETCH(int, width);
        Everywhere e;
        e.threeRepos();
        e.open(width);
        auto lit = [&](const QString& side) { return e.find(side) && e.find(side)->property("on").toBool(); };
        QVERIFY(lit("queueScopeHere") && !lit("queueScopeAll"));
        e.tap("queueScopeAll");
        QTRY_VERIFY(e.find("queueAllRepo:" + e.docs));
        QVERIFY(!lit("queueScopeHere") && lit("queueScopeAll"));
        e.tap("queueAllRepo:" + e.docs);
        QTRY_VERIFY(e.find("queueTracksSection"));
        QVERIFY(!lit("queueScopeHere") && lit("queueScopeAll"));
        QTRY_VERIFY(e.text(width < 620 ? "sidebarQueueRepo" : "queueRepoName").startsWith("handbook"));
        e.tap("queueScopeAll");
        QTRY_VERIFY(e.find("queueAllList"));
        QVERIFY(!lit("queueScopeHere") && lit("queueScopeAll"));
        e.tap("queueAllRepo:" + e.docs);
        QTRY_VERIFY(e.find("queueTracksSection"));
        e.tap("queueScopeHere");
        QTRY_VERIFY(e.thisRepo());
        QVERIFY(lit("queueScopeHere") && !lit("queueScopeAll"));
    }

    // An answer and an accept in a repository that isn't the focused pane's,
    // the focus changing between every step: each goes to the item's own.
    void allActsInTheItemsOwnRepository_data() {
        QTest::addColumn<int>("width");
        QTest::newRow("sidebar") << 360;
        QTest::newRow("pane") << 1100;
    }
    void allActsInTheItemsOwnRepository() {
        QFETCH(int, width);
        Everywhere e;
        e.threeRepos();
        e.config->setBool("queue", "all_repos", true);
        e.open(width);
        auto focus = [&](const QString& root) { if (width < 620) e.focus(root, "elsewhere"); };
        e.tap("queueAllAction:" + e.api + ":qexp1");
        focus(e.docs);
        QTRY_VERIFY(e.drawer());
        QTRY_VERIFY(e.focusIn("queueAnswer"));
        QTest::qWait(300);
        for (const char ch : QByteArray("commas")) QTest::keyClick(e.window.get(), ch);
        focus(e.web);
        e.settle();
        QVERIFY(e.drawer());
        QCOMPARE(e.text("queueAnswer"), QString("commas"));
        e.shot(QString("answer-%1").arg(width));
        e.tap("queueSendAnswer");
        QTRY_COMPARE(e.daemon.asked.size(), 1);
        QCOMPARE(e.daemon.asked[0]["action"].toString(), QString("pane_message"));
        QCOMPARE(e.daemon.asked[0]["pane_id"].toString(), QString("p3"));
        QCOMPARE(e.daemon.asked[0]["text"].toString(), QString("commas"));
        e.daemon.ok(0);
        e.daemon.set(e.api, "qexp1", "state", "running");
        QTRY_COMPARE(e.panel->property("attention").toInt(), 1);
        e.tap("queueDrawerClose");
        QTest::qWait(300);

        e.tap("queueAllAction:" + e.api + ":qlim1");
        QTRY_VERIFY(e.view()->property("reviewOpen").toBool());
        focus(e.docs);
        QTest::qWait(300);
        e.shot(QString("review-%1").arg(width));
        e.tap("queueReviewAccept");
        QTRY_COMPARE(e.daemon.asked.size(), 2);
        focus(e.web);
        QCOMPARE(e.daemon.asked[1]["action"].toString(), QString("queue_accept"));
        QCOMPARE(e.daemon.asked[1]["id"].toString(), QString("qlim1"));
        QCOMPARE(e.daemon.asked[1]["cwd"].toString(), e.api);
        e.daemon.ok(1);
        e.daemon.set(e.api, "qlim1", "state", "done");
        QTRY_VERIFY(!e.view()->property("reviewOpen").toBool());
        QTRY_VERIFY(!e.find("queueAllEntry:" + e.api + ":qlim1"));
        QCOMPARE(e.panel->property("attention").toInt(), 0);
        // Nothing was asked of another repository's queue but its list.
        for (const QJsonObject& r : std::as_const(e.daemon.asked))
            if (r.contains("cwd")) QCOMPARE(r["cwd"].toString(), e.api);
    }

    // Accept & start next: the accept's answer comes after another
    // repository's item was opened, and the next phase is still its own's.
    void allStartsTheNextPhaseInItsOwnRepository() {
        Everywhere e;
        e.threeRepos();
        e.daemon.set(e.docs, "qtwo1", "state", "review");
        e.config->setBool("queue", "all_repos", true);
        e.open();
        e.tap("queueAllAction:" + e.docs + ":qtwo1");
        QTRY_VERIFY(e.find("queueReviewAcceptNext"));
        QTest::qWait(300);
        e.tap("queueReviewAcceptNext");
        QTRY_COMPARE(e.daemon.asked.size(), 1);
        QMetaObject::invokeMethod(e.panel, "openItem", Q_ARG(QVariant, e.api), Q_ARG(QVariant, "qexp1"), Q_ARG(QVariant, ""));
        QTRY_VERIFY(e.drawer());
        e.daemon.ok(0);
        QTRY_COMPARE(e.daemon.asked.size(), 2);
        QCOMPARE(e.daemon.asked[1]["action"].toString(), QString("queue_ready"));
        QCOMPARE(e.daemon.asked[1]["id"].toString(), QString("qthr1"));
        for (const QJsonObject& r : std::as_const(e.daemon.asked)) QCOMPARE(r["cwd"].toString(), e.docs);
        QCOMPARE(e.view()->property("selected").toString(), QString("qexp1"));
    }

    // The focused pane changing moves, scrolls and closes nothing in All.
    void allSitsStillAsTheFocusChanges() {
        Everywhere e;
        e.threeRepos();
        e.config->setBool("queue", "all_repos", true);
        e.open(360, 260);
        QTRY_VERIFY(e.find("queueAllList"));
        QQuickItem* flick = e.find("queueAllList");
        const qreal bottom = flick->property("contentHeight").toReal() - flick->height();
        QVERIFY(bottom > 60);
        flick->setProperty("contentY", bottom);
        QPointer<QQuickItem> row = e.find("queueAllEntry:" + e.docs + ":qtwo1");
        QVERIFY(row);
        const QPointF at = row->mapToScene({0, 0});
        const int asked = e.daemon.overviews;
        const QStringList lists = e.daemon.lists;
        for (const QString& root : {e.api, QStringLiteral("/tmp"), QString(), e.docs}) {
            e.focus(root, "pane " + root);
            e.settle();
            QVERIFY(row);  // the very same rows
            QCOMPARE(row->mapToScene({0, 0}), at);
            QCOMPARE(flick->property("contentY").toReal(), bottom);
        }
        QCOMPARE(e.daemon.overviews, asked);
        QCOMPARE(e.daemon.lists, lists);
        // With a drawer open, and with a repository's whole queue.
        e.tap("queueAllEntry:" + e.docs + ":qtwo1");
        QTRY_VERIFY(e.drawer());
        e.focus(e.api, "p");
        e.settle();
        QVERIFY(e.drawer());
        QCOMPARE(e.view()->property("selected").toString(), QString("qtwo1"));
        QMetaObject::invokeMethod(e.panel, "showRepo", Q_ARG(QVariant, e.docs));
        e.focus(e.web, "q");
        e.settle();
        QCOMPARE(e.view()->property("directory").toString(), e.docs);
    }

    // A repository with nothing left open drops off; the others, and the
    // drawer open on one of them, stay.
    void allDropsARepositoryWithNothingOpen() {
        Everywhere e;
        e.threeRepos();
        e.config->setBool("queue", "all_repos", true);
        e.open(1100);
        e.tap("queueAllEntry:" + e.api + ":qexp1");
        QTRY_VERIFY(e.drawer());
        e.daemon.items[e.docs] = {};
        e.daemon.changed(e.docs);
        QTRY_VERIFY(!e.find("queueAllRepo:" + e.docs));
        QVERIFY(e.find("queueAllRepo:" + e.web) && e.drawer());
        // The one whose drawer is open: its item is gone, so the drawer is too.
        e.daemon.items[e.api] = {};
        e.daemon.changed(e.api);
        QTRY_VERIFY(!e.find("queueAllRepo:" + e.api));
        QTRY_VERIFY(!e.drawer());
        QVERIFY(e.find("queueAllRepo:" + e.web));
    }

    // Each open PR is an entry with its card's headline and button, View PR
    // beside it; one that can't be asked about says what it last did, and when.
    void allHasEachOpenPr_data() { allListsEveryRepository_data(); }
    void allHasEachOpenPr() {
        QFETCH(int, width);
        using M = ManyRepos;
        Everywhere e;
        e.threeRepos();
        e.daemon.addPr(e.web, "qrel1", "Release notes", 37, {{"pr", M::pr(37, "app-tests", "FAILURE")}});
        e.daemon.addPr(e.web, "qkey1", "Shortcuts", 38, {{"pr", M::pr(38, "app-tests", "")}});
        e.daemon.addPr(e.api, "qlog1", "Request log", 12, {{"pr", M::pr(12, "build", "SUCCESS")}});
        QJsonObject clash = M::pr(13, "build", "SUCCESS");
        clash["merge_state"] = "DIRTY";
        clash["mergeable"] = "CONFLICTING";
        e.daemon.addPr(e.api, "qkeys", "API keys", 13, {{"pr", clash}});
        e.daemon.addPr(e.docs, "qidx1", "New index", 5, {{"status", "unknown"}, {"next_action", "refresh"}, {"reason", "GitHub can't be asked"}});
        e.daemon.known["qidx1"] = QJsonObject{
            {"at", QDateTime::currentDateTimeUtc().addSecs(-2 * 3600 - 60).toString(Qt::ISODate)},
            {"integration", QJsonObject{{"status", "published"}, {"next_action", "none"}, {"accepted", QJsonObject{{"commit", "f00dfeed"}}},
                                        {"base", QJsonObject{{"onto", "main"}}}, {"pr", M::pr(5, "spelling", "FAILURE")}}}};
        e.config->setBool("queue", "all_repos", true);
        e.open(width, 1000);
        const QString rel = e.web + ":qrel1", key = e.web + ":qkey1", log = e.api + ":qlog1", keys = e.api + ":qkeys", idx = e.docs + ":qidx1";
        QTRY_COMPARE(e.text("queueAllTitle:" + rel), QString("PR #37 · Release notes"));
        const QList<QStringList> want{{rel, "CI failed · app-tests", "Fix with an agent"}, {key, "CI running", "View PR"},
                                      {log, "All checks passed · Ready to merge", "View PR"}, {keys, "Conflict with main", "Fix with an agent"},
                                      {idx, "CI failed · spelling", "Refresh"}};
        for (const QStringList& w : want) {
            QCOMPARE(e.text("queueAllStatus:" + w[0]), w[1]);
            QCOMPARE(e.text("queueAllAction:" + w[0]), w[2]);
            // View PR is there once, whichever button it is.
            QCOMPARE(!!e.find("queueAllViewPr:" + w[0]), w[2] != "View PR");
            // Its buttons are inside the list.
            for (const char* b : {"queueAllAction:", "queueAllViewPr:"})
                if (QQuickItem* i = e.find(b + w[0])) QVERIFY(i->mapToItem(e.host, QPointF(i->width(), 0)).x() <= width);
        }
        QCOMPARE(e.text("queueAllChecked:" + idx), QString("Last checked 2h ago"));
        QVERIFY(!e.find("queueAllChecked:" + rel));
        e.settle();
        e.shot(QString("all-prs-%1").arg(width));

        e.tap("queueAllViewPr:" + rel);
        QTRY_COMPARE(e.urls.urls, QStringList{"https://example.invalid/pull/37"});
        e.tap("queueAllAction:" + log);
        QTRY_COMPARE(e.urls.urls.size(), 2);
        QCOMPARE(e.urls.urls.last(), QString("https://example.invalid/pull/12"));
        QVERIFY(e.daemon.asked.isEmpty());
        // A click opens what its card opens.
        e.tap("queueAllTitle:" + keys);
        QTRY_VERIFY(e.drawer());
        QCOMPARE(e.view()->property("selected").toString(), QString("qkeys"));
        QCOMPARE(e.daemon.lists.last(), e.api);
        e.settle();
        e.shot(QString("all-pr-drawer-%1").arg(width));
        // Merged: the entry goes.
        e.tap("queueDrawerClose");
        e.daemon.stacks[e.docs] = QJsonArray{e.daemon.stacks[e.docs][0]};
        e.daemon.changed(e.docs);
        QTRY_VERIFY(!e.find("queueAllEntry:" + idx));
    }

    // Accepted work with no PR has its card's status and button: the fix is
    // started in its own repository, then its agent is where to go.
    void allSaysAcceptedWorkAsItsCard_data() { allListsEveryRepository_data(); }
    void allSaysAcceptedWorkAsItsCard() {
        QFETCH(int, width);
        using M = ManyRepos;
        Everywhere e;
        e.threeRepos();
        e.daemon.addAccepted(e.api, "simp1", "Import from CSV", {{"candidate", M::conflict()}});
        e.daemon.addAccepted(e.docs, "sgls1", "Glossary", {});
        e.config->setBool("queue", "all_repos", true);
        e.open(width, 900);
        const QString imp = e.api + ":simp1", gls = e.docs + ":sgls1", button = "queueAllAction:" + imp;
        QTRY_COMPARE(e.text("queueAllStatus:" + imp), QString("Conflict with main · 1 file"));
        QCOMPARE(e.text(button), QString("Fix with an agent"));
        QCOMPARE(e.text("queueAllStatus:" + gls), QString("Accepted, ready for a PR"));
        QCOMPARE(e.text("queueAllAction:" + gls), QString("Open PR"));
        QVERIFY(!e.find("queueAllViewPr:" + imp));
        QQuickItem* b = e.find(button);
        QVERIFY(b->mapToItem(e.host, QPointF(b->width(), 0)).x() <= width);
        e.settle();
        e.shot(QString("all-conflict-%1").arg(width));

        e.tap(button);
        QTRY_COMPARE(e.daemon.asked.size(), 1);
        QCOMPARE(e.daemon.asked[0]["action"].toString(), QString("queue_start_fix"));
        QCOMPARE(e.daemon.asked[0]["id"].toString(), QString("simp1"));
        QCOMPARE(e.daemon.asked[0]["cwd"].toString(), e.api);
        e.daemon.ok(0, {{"existing", true}, {"pane", "p9"}});

        e.daemon.say(e.api, "simp1", {{"fix_pane", "p9"}});
        QTRY_COMPARE(e.text(button), QString("Go to agent"));
        QCOMPARE(e.text("queueAllStatus:" + imp), QString("Conflict with main · 1 file"));
        e.settle();
        e.shot(QString("all-conflict-agent-%1").arg(width));
        // The same stack's card, in its own queue.
        e.tap("queueAllRepo:" + e.api);
        QTRY_VERIFY(!e.find("queueAllList"));
        e.settle();
        e.shot(QString("card-conflict-agent-%1").arg(width));
        e.daemon.say(e.api, "simp1", {{"fix_pane", QJsonValue()}});
        e.settle();
        e.shot(QString("card-conflict-%1").arg(width));
    }

    // What a fix's agent is doing, under what it's fixing, in All, on the card
    // and in the drawer. At work, nothing there asks for you; waiting, Go to
    // agent is the filled button. It changes with no answer from cortlandd.
    void aFixsAgentSaysWhatItIsDoing_data() { allListsEveryRepository_data(); }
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
        e.config->setBool("queue", "all_repos", true);
        e.open(width, 900);
        const QString imp = e.api + ":simp1", rel = e.web + ":qrel1";
        const auto filled = [&](const QString& button) { return e.find(button)->property("primary").toBool(); };
        const auto now = [&](const QJsonObject& a) { QueueEvents::instance()->notifyFix(e.api, "simp1", a); };

        QTRY_COMPARE(e.text("queueAllAgent:" + rel), QString("An agent is fixing it · Running the checks · 4m"));
        QCOMPARE(e.text("queueAllStatus:" + rel), QString("CI failed · app-tests"));
        QCOMPARE(e.text("queueAllAgent:" + imp), QString("An agent is open on this fix"));
        const int asked = e.daemon.overviews;
        struct Say { QJsonObject agent; QString text, name; bool fills; };
        const QList<Say> all{{working, "An agent is fixing it · Working · 12m", "working", false},
                             {checks, "An agent is fixing it · Running the checks · 4m", "checks", false},
                             {waiting, "The fix's agent is waiting for you · 3m", "waiting", true},
                             {unknown, "An agent is open on this fix", "unknown", true}};
        for (const Say& s : all) {
            now(s.agent);
            QTRY_COMPARE(e.text("queueAllAgent:" + imp), s.text);
            QCOMPARE(e.text("queueAllStatus:" + imp), QString("Conflict with main · 1 file"));
            QCOMPARE(e.text("queueAllAction:" + imp), QString("Go to agent"));
            QCOMPARE(filled("queueAllAction:" + imp), s.fills);
            QQuickItem* line = e.find("queueAllAgent:" + imp);
            QVERIFY(line->mapToItem(e.host, QPointF(line->width(), 0)).x() <= width);
            e.settle();
            e.shot(QString("all-%1-%2").arg(s.name).arg(width));
        }
        now({});  // its pane closed
        QTRY_VERIFY(!e.find("queueAllAgent:" + imp));
        QCOMPARE(e.daemon.overviews, asked);

        // Its card, then the drawer.
        e.tap("queueAllRepo:" + e.api);
        QTRY_VERIFY(!e.find("queueAllList"));
        for (const Say& s : all) {
            now(s.agent);
            QTRY_COMPARE(e.text("queueNextAgent:simp1"), s.text);
            QCOMPARE(e.text("queueNextHeadline:simp1"), QString("Conflict with main · 1 file"));
            QCOMPARE(filled("queueStackPr:simp1"), s.fills);
            e.settle();
            e.shot(QString("card-%1-%2").arg(s.name).arg(width));
        }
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

        QMetaObject::invokeMethod(e.panel, "openItem", Q_ARG(QVariant, e.web), Q_ARG(QVariant, "qrel1"), Q_ARG(QVariant, ""));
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

    // A worker that runs tests itself says so on its row and in All, beside a
    // fix's agent that runs the checks.
    void rowsSayWhenAWorkerRunsTests_data() { allListsEveryRepository_data(); }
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
        e.config->setBool("queue", "all_repos", true);
        QTRY_COMPARE(e.text("queueAllStatus:" + e.web + ":qczcd"), QString("Running tests · 6m"));
        QCOMPARE(e.text("queueAllStatus:" + e.web + ":qread"), QString("Working · 12m"));
        e.settle();
        e.shot(QString("all-tests-%1").arg(width));
    }

    // Its button, in a repository that isn't the focused one: that queue is
    // read again first, the action goes there, and only when it's still the
    // one shown. An update over someone else's push is confirmed in the drawer.
    void allRunsAPrsNextStepInItsOwnRepository_data() { allActsInTheItemsOwnRepository_data(); }
    void allRunsAPrsNextStepInItsOwnRepository() {
        QFETCH(int, width);
        using M = ManyRepos;
        Everywhere e;
        e.threeRepos();
        e.daemon.addPr(e.api, "qlog1", "Request log", 12, {{"pr", M::pr(12, "build", "CANCELLED")}});
        e.config->setBool("queue", "all_repos", true);
        e.open(width);
        const QString log = e.api + ":qlog1", button = "queueAllAction:" + log;
        QTRY_COMPARE(e.text(button), QString("Re-run CI"));
        e.daemon.lists.clear();
        e.tap(button);
        QTRY_COMPARE(e.daemon.asked.size(), 1);
        QVERIFY(e.daemon.lists.contains(e.api));
        QCOMPARE(e.daemon.asked[0]["action"].toString(), QString("queue_rerun_ci"));
        QCOMPARE(e.daemon.asked[0]["id"].toString(), QString("qlog1"));
        QCOMPARE(e.daemon.asked[0]["cwd"].toString(), e.api);
        QTRY_VERIFY(e.text(button).startsWith("Re-running CI") && !e.find(button)->isEnabled());
        e.shot(QString("all-pr-rerunning-%1").arg(width));
        if (e.daemon.waiting[0]) e.daemon.waiting[0]->reply({{"ok", false}, {"error", "GitHub refused: too old to re-run"}});
        QTRY_COMPARE(e.text("queueAllProblem:" + log), QString("GitHub refused: too old to re-run"));
        QTRY_COMPARE(e.text(button), QString("Re-run CI"));
        e.settle();
        e.shot(QString("all-pr-refused-%1").arg(width));

        // It conflicts by now, which the list hasn't heard: nothing is done.
        e.daemon.quiet = true;
        QJsonObject clash = M::pr(12, "build", "SUCCESS");
        clash["mergeable"] = "CONFLICTING";
        e.daemon.say(e.api, "qlog1", {{"pr", clash}});
        e.settle();
        e.tap(button);
        QTRY_VERIFY2(e.view()->property("notice").toString().contains("Conflict with main"), qPrintable(e.view()->property("notice").toString()));
        QCOMPARE(e.daemon.asked.size(), 1);
        e.daemon.quiet = false;

        // Someone else pushed: the preview, then Update PR in the drawer.
        e.daemon.say(e.api, "qlog1", {{"status", "outstanding"}, {"next_action", "push_to_pr"}, {"external_push", true}, {"pr", M::pr(12)}});
        QTRY_COMPARE(e.text(button), QString("Preview update"));
        e.settle();
        e.tap(button);
        QTRY_COMPARE(e.daemon.asked.size(), 2);
        QCOMPARE(e.daemon.asked[1]["action"].toString(), QString("queue_stack_pr"));
        QVERIFY(e.daemon.asked[1]["preview"].toBool());
        QCOMPARE(e.daemon.asked[1]["cwd"].toString(), e.api);
        QTRY_VERIFY(e.drawer());
        e.daemon.ok(1, {{"remote_head", "beefcafe"}, {"commit", "f00dfeed"}, {"pr_branch", "queue/qlog1"}});
        QTRY_VERIFY(e.find("queueDrawerPushAnyway"));
        e.settle();
        e.shot(QString("all-pr-confirm-%1").arg(width));
        QCOMPARE(e.daemon.asked.size(), 2);
        e.tap("queueDrawerPushAnyway");
        QTRY_COMPARE(e.daemon.asked.size(), 3);
        QVERIFY(!e.daemon.asked[2]["preview"].toBool());
        QCOMPARE(e.daemon.asked[2]["expect_remote"].toString(), QString("beefcafe"));
        QCOMPARE(e.daemon.asked[2]["cwd"].toString(), e.api);
    }

    // Nothing open anywhere: a line, and the ways to add work, which go to
    // the focused pane's repository.
    void allWithNothingOpen_data() { allActsInTheItemsOwnRepository_data(); }
    void allWithNothingOpen() {
        QFETCH(int, width);
        Everywhere e;
        e.web = e.daemon.add("cortland-linux", {});
        e.api = e.daemon.add("orchard-api", {});
        e.config->setBool("queue", "all_repos", true);
        e.open(width);
        QTRY_COMPARE(e.text("queueAllEmptyLine"), QString("Nothing is open in any repository."));
        QTRY_VERIFY(e.find("queueAllAdd"));
        e.shot(QString("nothing-open-%1").arg(width));
        QString root = e.web;
        if (width < 620) {
            root = e.api;
            e.focus(root, "p");
            QTRY_COMPARE(e.panel->property("here").value<QObject*>()->property("model").value<QueueModel*>()->root(), root);
        }
        e.tap("queueAllAdd");
        QTRY_COMPARE(e.daemon.asked.size(), 1);
        QCOMPARE(e.daemon.asked[0]["action"].toString(), QString("queue_template"));
        QCOMPARE(e.daemon.asked[0]["cwd"].toString(), root);
        e.tap("queueAllPlan");
        QTRY_COMPARE(e.asks.agents.size(), 1);
        QCOMPARE(e.asks.agents[0][0].toString(), root);
    }

    // The switch is kept: a window opened afterwards, with the config read
    // again, has All on, and once it's switched back, This repo.
    void allIsKeptAfterARestart() {
        Everywhere e;
        e.threeRepos();
        e.open();
        QVERIFY(!e.panel->property("all").toBool());
        e.tap("queueScopeAll");
        QTRY_VERIFY(e.find("queueAllRepo:" + e.api));
        auto restart = [&] {
            e.window.reset();
            e.config = std::make_unique<Config>(e.dir.filePath("config.toml"));
            e.open();
        };
        restart();
        QTRY_VERIFY(e.find("queueAllRepo:" + e.api));
        QCOMPARE(e.panel->property("attention").toInt(), 2);
        e.tap("queueScopeHere");
        QTRY_VERIFY(e.thisRepo());
        restart();
        QVERIFY(!e.panel->property("all").toBool());
        QTRY_VERIFY(e.thisRepo());
        QVERIFY(!e.find("queueAllList"));
    }

    // Add item from the palette with the panel hidden: the focused pane's
    // repository, not the one the panel last showed.
    void addItemWhileHiddenIsForTheFocusedPane() {
        for (const bool all : {false, true}) {
            Everywhere e;
            e.threeRepos();
            e.config->setBool("queue", "all_repos", all);
            e.open();
            e.host->setProperty("panel", "files");
            e.focus(e.docs, "p");
            e.settle();
            QMetaObject::invokeMethod(e.host, "addQueueItem");
            QTRY_COMPARE(e.daemon.asked.size(), 1);
            QCOMPARE(e.daemon.asked[0]["cwd"].toString(), e.docs);
        }
    }
};

QTEST_MAIN(QueueUiTests)
#include "queue_ui_tests.moc"
