#include "queuemodel.h"
#include "queuenext.h"

#include "queue.h"
#include "queueverification.h"
#include "verify.h"

#include <QDateTime>
#include <QDesktopServices>
#include <QUrl>
#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QHash>
#include <QJSEngine>
#include <QJsonDocument>
#include <QLocalSocket>
#include <QPointer>
#include <QQmlEngine>

#include <memory>
#include <utility>

namespace {
QString g_socketPath;
int g_replyTimeoutMs = 60000;
// How long a refresh may be at work before another starts beside it.
constexpr int kSlowRefreshMs = 3000;
// The longest a press holds refreshes back.
constexpr int kMaxHoldMs = 5000;

QJsonObject failed(const QString& error) {
    return {{QStringLiteral("ok"), false}, {QStringLiteral("error"), error}};
}

// Whether a ready card's accepted work has everything its target has: the
// target's commit is one an item of it was branched from. `ready.behind`
// alone can't say so: it counts from this repository's own default branch,
// which may lag origin's and isn't every card's target. False when not known.
bool atTarget(const QJsonObject& card, const QHash<QString, QString>& baseCommits, const QString& defaultBranch) {
    const QJsonObject merge = card[QStringLiteral("next")][QStringLiteral("merge")].toObject();
    const QJsonObject ready = card[QStringLiteral("ready")].toObject();
    const QString target = merge[QStringLiteral("target")].toString();
    if (target.isEmpty()) return false;
    if (merge[QStringLiteral("target_branch")].toString() == defaultBranch && ready[QStringLiteral("behind")].toInt() > 0)
        return false;
    for (const char* kind : {"phases", "fixes"})
        for (const QJsonValue& v : ready[QLatin1String(kind)].toArray())
            if (baseCommits.value(v[QStringLiteral("id")].toString()) == target) return true;
    return false;
}
}  // namespace

QueueEvents* QueueEvents::instance() {
    static QueueEvents events;
    return &events;
}

QueueModel::QueueModel(QObject* parent) : QObject(parent) {
    m_debounce.setSingleShot(true);
    m_debounce.setInterval(120);
    connect(&m_debounce, &QTimer::timeout, this, &QueueModel::refresh);
    m_heldLimit.setSingleShot(true);
    m_heldLimit.setInterval(kMaxHoldMs);
    connect(&m_heldLimit, &QTimer::timeout, this, [this] { setHeld(false); });
    m_slow.setSingleShot(true);
    m_slow.setInterval(kSlowRefreshMs);
    connect(&m_slow, &QTimer::timeout, this, [this] {
        if (m_again) startRefresh(false);
    });
    // The times shown move once a minute.
    m_clock.setInterval(30000);
    connect(&m_clock, &QTimer::timeout, this, [this] {
        if (m_held) return;
        reshape();
        emit changed();
    });
    connect(QueueEvents::instance(), &QueueEvents::changed, this, [this](const QString& root, const QVariantList&) {
        // The count's root too: while hidden, the focused pane can be in
        // another repository than the one last shown.
        if (root.isEmpty() || (m_root.isEmpty() && m_countRoot.isEmpty()) || root == m_root || root == m_countRoot)
            scheduleRefresh();
    });
    connect(QueueEvents::instance(), &QueueEvents::doingChanged, this, &QueueModel::doingChanged);
    connect(this, &QueueModel::changed, this, [this] {
        if (std::exchange(m_doingRoot, m_root) != m_root) emit doingChanged();
    });
    connect(QueueEvents::instance(), &QueueEvents::mergeLine, this, [this](const QString& root, const QVariantMap& line) {
        if (!root.isEmpty() && root == m_root) emit mergeLine(line);
    });
}

QueueModel::~QueueModel() {
    // A socket says it disconnected as it's deleted, which would answer its
    // request into what's left of this.
    for (QLocalSocket* sock : findChildren<QLocalSocket*>(Qt::FindDirectChildrenOnly)) {
        sock->disconnect();
        delete sock;
    }
}

void QueueModel::setSocketPath(const QString& path) { g_socketPath = path; }
QString QueueModel::socketPath() { return g_socketPath; }
void QueueModel::setReplyTimeoutForTest(int ms) { g_replyTimeoutMs = ms; }

void QueueModel::setDirectory(const QString& dir) {
    if (dir == m_directory) return;
    m_directory = dir;
    emit directoryChanged();
    // Another repository, or a directory in the same one: either way ask.
    m_dirty = true;
    scheduleRefresh();
}

void QueueModel::setPaneId(const QString& id) {
    if (id == m_paneId) return;
    m_paneId = id;
    emit paneIdChanged();
    m_dirty = true;
    scheduleRefresh();
}

QString QueueModel::askDirectory() const {
    if (!m_root.isEmpty() && !QFileInfo(m_directory).isDir()) return m_root;
    return m_directory;
}

void QueueModel::setActive(bool on) {
    if (on == m_active) return;
    m_active = on;
    emit activeChanged();
    if (m_active && (m_dirty || !m_loaded)) scheduleRefresh();
}

void QueueModel::setCounting(bool on) {
    if (on == m_counting) return;
    m_counting = on;
    emit countingChanged();
    if (m_counting) scheduleRefresh();
    else if (!m_active) {
        ++m_countGeneration;
        setAttention(0);
    }
}

void QueueModel::setAttention(int n) {
    if (n == m_attention) return;
    m_attention = n;
    emit attentionChanged();
}

QString QueueModel::repoName() const { return QFileInfo(m_root).fileName(); }

void QueueModel::scheduleRefresh() {
    m_dirty = true;
    if (m_active || m_counting) m_debounce.start();
}

void QueueModel::refresh() {
    if (!m_active) {
        m_dirty = true;
        if (m_counting) refreshCount();
        return;
    }
    m_dirty = false;
    if (m_directory.isEmpty() || !m_directory.startsWith(QLatin1Char('/'))) {
        // What's still at work is for another folder.
        m_again = false;
        m_shown = ++m_generation;
        m_items = {};
        askOffers();
        m_stacks = {};
        m_root.clear();
        m_status.clear();
        m_errors.clear();
        m_error = tr("Focus a pane in a git repository to see its queue.");
        m_loaded = true;
        reshape();
        emit changed();
        m_remoteNext = false;
        QList<QJSValue> callbacks = std::exchange(m_remoteWaiting, {});
        for (const Waiter& w : std::exchange(m_waiters, {})) callbacks << w.callback;
        callBack(callbacks, false);
        return;
    }
    // One that asks origin and GitHub can take long: it never holds up a
    // plain one, nor the other way round.
    const bool remote = std::exchange(m_remoteNext, false);
    if (!remote && m_localGeneration && m_localKey == refreshKey()) {
        m_again = true;
        if (!m_slow.isActive()) startRefresh(false);
        return;
    }
    startRefresh(remote);
}

void QueueModel::startRefresh(bool remote) {
    auto r = std::make_shared<Refresh>();
    r->generation = ++m_generation;
    r->remote = remote;
    r->key = refreshKey();
    if (remote) {
        r->waiting = std::exchange(m_remoteWaiting, {});
    } else {
        m_debounce.stop();  // this one has what that was for
        m_again = false;
        m_localGeneration = r->generation;
        m_localKey = r->key;
        m_slow.start();
    }
    if (++m_refreshes == 1) emit loadingChanged();
    auto oneDone = [this, r] {
        if (--r->pending > 0) return;
        if (--m_refreshes == 0) emit loadingChanged();
        finishRefresh(r);
    };
    QJsonObject cwd{{QStringLiteral("cwd"), askDirectory()}};
    if (!m_paneId.isEmpty()) cwd[QStringLiteral("pane_id")] = m_paneId;
    QJsonObject list = cwd, status = cwd;
    list[QStringLiteral("action")] = QStringLiteral("queue_list");
    if (remote) list[QStringLiteral("refresh")] = true;
    status[QStringLiteral("action")] = QStringLiteral("queue_status");
    send(list, this, [r, oneDone](const QJsonObject& reply) {
        r->list = reply;
        oneDone();
    });
    send(status, this, [r, oneDone](const QJsonObject& reply) {
        r->status = reply;
        oneDone();
    });
}

void QueueModel::finishRefresh(const std::shared_ptr<Refresh>& r) {
    if (m_held) {
        // Shown when the press ends (setHeld). One that's passed over for a
        // newer keeps its callbacks' promise there.
        if (m_heldRefresh) {
            const bool newer = r->generation > m_heldRefresh->generation;
            const std::shared_ptr<Refresh> keep = newer ? r : m_heldRefresh, drop = newer ? m_heldRefresh : r;
            for (const QJSValue& cb : std::as_const(drop->waiting)) m_waiters.append({keep->generation, cb});
            m_heldRefresh = keep;
        } else {
            m_heldRefresh = r;
        }
    } else {
        const bool mine = r->key == refreshKey() && r->generation > m_shown;
        const bool ok = r->list.value(QStringLiteral("ok")).toBool();
        if (r->remote && (!mine || !ok)) {
            // Passed over by a plain one asked for later, or it couldn't be
            // had: the panel keeps what it shows, refreshed with what
            // cortlandd knows by now.
            if (ok && r->key == refreshKey()) {
                for (const QJSValue& cb : std::as_const(r->waiting)) m_waiters.append({m_generation + 1, cb});
                if (m_active) startRefresh(false);
                else m_dirty = true;
            } else {
                callBack(r->waiting, false);
                scheduleRefresh();
            }
        } else if (mine) {
            m_shown = r->generation;
            finish(r->list, r->status);
            QList<QJSValue> callbacks = r->waiting;
            for (qsizetype i = 0; i < m_waiters.size();)
                if (m_waiters[i].generation <= m_shown) callbacks << m_waiters.takeAt(i).callback;
                else ++i;
            callBack(callbacks, ok);
        }
    }
    if (!r->remote && r->generation == m_localGeneration) {
        m_localGeneration = 0;
        m_slow.stop();
        if (m_again) {
            m_again = false;
            refresh();
        }
    }
}

void QueueModel::callBack(const QList<QJSValue>& callbacks, bool ok) {
    for (QJSValue cb : callbacks)
        if (cb.isCallable()) cb.call({QJSValue(ok)});
}

void QueueModel::setHeld(bool on) {
    if (on == m_held) return;
    m_held = on;
    emit heldChanged();
    if (on) return m_heldLimit.start();
    m_heldLimit.stop();
    // Not now: the release that ends the press is still being delivered.
    QTimer::singleShot(0, this, [this] {
        if (m_held) return;
        if (m_heldRefresh) finishRefresh(std::exchange(m_heldRefresh, nullptr));
        setOffers(m_nextOffers);
    });
}

void QueueModel::refreshRemote(const QJSValue& callback) {
    m_remoteNext = true;
    if (callback.isCallable()) m_remoteWaiting << callback;
    refresh();
}

void QueueModel::whenCurrent(const QJSValue& callback) {
    if (callback.isCallable()) m_waiters.append({m_generation + 1, callback});
    // Not after the one at work, which may have been asked too early.
    if (m_active && m_directory.startsWith(QLatin1Char('/'))) startRefresh(false);
    else refresh();
}

QVariantMap QueueModel::nextStep(const QVariantMap& integration) const {
    if (integration.isEmpty()) return {};
    return queue::nextStep(QJsonObject::fromVariantMap(integration), m_status.value(QStringLiteral("gh"), true).toBool())
        .toVariantMap();
}

void QueueModel::refreshCount() {
    const int generation = ++m_countGeneration;
    if (m_directory.isEmpty() || !m_directory.startsWith(QLatin1Char('/'))) {
        setAttention(0);
        return;
    }
    QJsonObject list{{QStringLiteral("action"), QStringLiteral("queue_list")}, {QStringLiteral("cwd"), askDirectory()}};
    if (!m_paneId.isEmpty()) list[QStringLiteral("pane_id")] = m_paneId;
    QPointer<QueueModel> self(this);
    send(list, this, [self, generation](const QJsonObject& r) {
        // A newer count, or the panel showing (its full refresh counts too).
        if (!self || generation != self->m_countGeneration || self->m_active) return;
        if (!r.value(QStringLiteral("ok")).toBool()) return self->setAttention(0);
        const QJsonObject res = r.value(QStringLiteral("result")).toObject();
        self->m_countRoot = res.value(QStringLiteral("root")).toString();
        // panelView decides what's in Needs you; the runner's state and the
        // default worker only change wording, so no queue_status here.
        const QJsonObject v = queue::panelView(res.value(QStringLiteral("items")).toArray(),
                                               res.value(QStringLiteral("stacks")).toArray(),
                                               QDateTime::currentMSecsSinceEpoch());
        self->setAttention(queue::needsYou(v.value(QStringLiteral("counts")).toObject(),
                                       res.value(QStringLiteral("proposals")).toArray().size()));
    });
}

void QueueModel::finish(const QJsonObject& list, const QJsonObject& status) {
    m_loaded = true;
    if (!list.value(QStringLiteral("ok")).toBool()) {
        m_error = list.value(QStringLiteral("error")).toString();
        if (m_error.isEmpty()) m_error = tr("Cortland's daemon didn't answer.");
        // The daemon's wording for a request it can't take ("Invalid
        // arguments for command: queue_list (cwd: …)") is for scripts: here
        // the folder asked about is gone or isn't one.
        else if (m_error.startsWith(QLatin1String("Invalid arguments")))
            m_error = tr("This pane's folder is gone. Focus a pane in a git repository to see its queue.");
        m_noRepository = !QFileInfo::exists(m_directory) || m_error.startsWith(QLatin1String("Not in a git repository"));
        m_items = {};
        m_stacks = {};
        m_status.clear();
        m_errors.clear();
        m_proposals.clear();
        m_root.clear();
        askOffers();
        reshape();
        emit changed();
        return;
    }
    const QJsonObject res = list.value(QStringLiteral("result")).toObject();
    m_error.clear();
    m_noRepository = false;
    m_root = res.value(QStringLiteral("root")).toString();
    m_defaultBranch = res.value(QStringLiteral("default_branch")).toString();
    m_items = res.value(QStringLiteral("items")).toArray();
    m_stacks = res.value(QStringLiteral("stacks")).toArray();
    m_proposals = res.value(QStringLiteral("proposals")).toArray().toVariantList();
    QStringList revision{m_root};
    for (const QJsonArray& list : {m_items, m_stacks})
        for (const QJsonValue& v : list)
            for (const char* k : {"id", "state", "accepted_commit", "stack", "fix_of", "pr_url", "pr"}) revision << v[QLatin1String(k)].toString();
    m_revision = QString::number(qHash(revision.join(QLatin1Char('\n')), 0), 16);
    m_errors.clear();
    for (const QJsonValue& e : res.value(QStringLiteral("errors")).toArray()) m_errors << e.toString();
    m_status = status.value(QStringLiteral("ok")).toBool()
                   ? status.value(QStringLiteral("result")).toObject().toVariantMap()
                   : QVariantMap();
    askOffers();
    reshape();
    emit changed();
}

QString QueueModel::questionOf(const QString& id) const {
    for (const QJsonValue& v : m_items) {
        if (v[QStringLiteral("id")].toString() != id) continue;
        if (v[QStringLiteral("state")].toString() != QLatin1String("blocked") ||
            v[QStringLiteral("blocked_kind")].toString() != QLatin1String("question") ||
            !v[QStringLiteral("lead_asked")].toString().isEmpty())
            return {};
        // The list has no question_at: its run, and the question's start.
        return QStringList{m_root, v[QStringLiteral("task")].toString(), v[QStringLiteral("reason")].toString()}.join(QLatin1Char('\n'));
    }
    return {};
}

void QueueModel::askOffers() {
    // What was for a question no longer waited on goes with it.
    for (const QString& id : m_offerQuestions.keys()) {
        if (questionOf(id) == m_offerQuestions.value(id)) continue;
        m_nextOffers.remove(id);
        m_offerQuestions.remove(id);
    }
    setOffers(m_nextOffers);
    if (!m_active) {
        // Hidden as the list came: they're asked for once it's shown again.
        m_dirty = true;
        return;
    }
    for (const QJsonValue& v : std::as_const(m_items)) {
        const QString id = v[QStringLiteral("id")].toString(), question = questionOf(id);
        if (question.isEmpty()) continue;
        const int ask = ++m_offerAsks;
        send({{QStringLiteral("action"), QStringLiteral("queue_show")}, {QStringLiteral("cwd"), m_root}, {QStringLiteral("id"), id}},
             this, [this, id, question, ask](const QJsonObject& r) {
                 const QJsonObject item = r[QStringLiteral("result")][QStringLiteral("item")].toObject();
                 // Not over a newer answer, nor for a question that changed
                 // since, in the list or by the time this was answered.
                 if (item.isEmpty() || ask < m_offersShown.value(id) || question != questionOf(id)) return;
                 m_offersShown[id] = ask;
                 m_nextOffers.remove(id);
                 if (item[QStringLiteral("reason")].toString() == question.section(QLatin1Char('\n'), 2)) {
                     auto keep = [&](QVariantMap& in, const QString& key) {
                         QJsonObject o = item[key].toObject();
                         if (o.isEmpty()) return;
                         o[QStringLiteral("question_at")] = item[QStringLiteral("question_at")];
                         in[id] = o.toVariantMap();
                     };
                     keep(m_nextOffers.drafts, QStringLiteral("draft"));
                     keep(m_nextOffers.advice, QStringLiteral("lead_advice"));
                     m_offerQuestions[id] = question;
                 }
                 // As a refresh, a card doesn't change under a press.
                 if (!m_held) setOffers(m_nextOffers);
             });
    }
}

void QueueModel::setOffers(const Offers& offers) {
    const Offers was = std::exchange(m_offers, offers);
    if (was.drafts != offers.drafts) emit draftsChanged();
    if (was.advice != offers.advice) emit adviceChanged();
}

void QueueModel::reshape() {
    const QString worker = m_status.value(QStringLiteral("default_worker")).toString();
    QJsonObject v = queue::panelView(m_items, m_stacks, QDateTime::currentMSecsSinceEpoch(), worker,
                                     m_status.value(QStringLiteral("running"), true).toBool(),
                                     m_status.value(QStringLiteral("gh"), true).toBool());
    QHash<QString, QString> baseCommits;
    for (const QJsonValue& i : std::as_const(m_items))
        baseCommits.insert(i[QStringLiteral("id")].toString(), i[QStringLiteral("base_commit")].toString());
    QJsonArray needs = v.value(QStringLiteral("needs")).toArray();
    for (QJsonValueRef n : needs) {
        QJsonObject card = n.toObject();
        if (!atTarget(card, baseCommits, m_defaultBranch)) continue;
        card[QStringLiteral("at_target")] = true;
        n = card;
    }
    v[QStringLiteral("needs")] = needs;
    v[QStringLiteral("folded")] = queue::foldedRows(v);
    m_view = v.toVariantMap();
    setAttention(m_error.isEmpty() ? queue::needsYou(v.value(QStringLiteral("counts")).toObject(), m_proposals.size()) : 0);
    // A running item's time moves, and how long one has waited for you.
    const QJsonObject counts = v.value(QStringLiteral("counts")).toObject();
    const bool timed = counts.value(QStringLiteral("running")).toInt() + counts.value(QStringLiteral("review")).toInt() > 0;
    if (timed && !m_clock.isActive()) m_clock.start();
    else if (!timed) m_clock.stop();
}

void QueueModel::call(const QJsonObject& request, const QJSValue& callback) {
    QPointer<QueueModel> self(this);
    // Only reading changes nothing to refresh for: the drawer reads its item
    // on every refresh, so refreshing for that would never end.
    const QString action = request.value(QStringLiteral("action")).toString();
    const bool reads = action == QLatin1String("queue_show") || action == QLatin1String("queue_lead_panes") ||
                       action == QLatin1String("queue_audit") || action == QLatin1String("queue_merge_output");
    send(request, this, [self, callback, reads, action](QJsonObject r) {
        if (!self) return;
        // An older cortlandd doesn't say how it was verified: from what it did say.
        if (QJsonObject res = r.value(QStringLiteral("result")).toObject(), item = res.value(QStringLiteral("item")).toObject();
            action == QLatin1String("queue_show") && !item.isEmpty() && !item.contains(QStringLiteral("verification"))) {
            item[QStringLiteral("verification")] =
                queue::verification(item, item.value(QStringLiteral("check_attempts")).toArray().last().toObject(),
                                    item.value(QStringLiteral("review")).toString(), true);
            res[QStringLiteral("item")] = item;
            r[QStringLiteral("result")] = res;
        }
        const bool ok = r.value(QStringLiteral("ok")).toBool();
        const int before = self->m_generation;
        if (QJSEngine* engine = callback.isCallable() ? qjsEngine(self) : nullptr) {
            const QVariant payload = ok ? QVariant(r.value(QStringLiteral("result")).toObject().toVariantMap())
                                        : QVariant(r.value(QStringLiteral("error")).toString());
            QJSValue(callback).call({QJSValue(ok), engine->toScriptValue(payload),
                                     QJSValue(r.value(QStringLiteral("unanswered")).toBool())});
        }
        // Unless the callback had it refreshed already.
        if (self && ok && !reads && self->m_generation == before) {
            if (self->m_active) self->refresh();
            else self->scheduleRefresh();
        }
    });
}

void QueueModel::request(const QVariantMap& request, const QJSValue& callback) {
    QJsonObject r = QJsonObject::fromVariantMap(request);
    if (!r.contains(QStringLiteral("cwd"))) r[QStringLiteral("cwd")] = m_root.isEmpty() ? m_directory : m_root;
    call(r, callback);
}

bool QueueModel::openEvidenceVideo(const QString& id, const QString& path) {
    if (m_root.isEmpty()) return false;
    const QString video = queue::evidenceVideo(queue::queueDir(m_root), id, path);
    return !video.isEmpty() && QDesktopServices::openUrl(QUrl::fromLocalFile(video));
}

QStringList QueueModel::planAgentArgv() const {
    return queue::planAgentArgv(m_status.value(QStringLiteral("default_worker")).toString());
}

QString QueueModel::checksFile() {
    if (m_root.isEmpty()) return {};
    const QString dir = QDir(m_root).filePath(QStringLiteral(".cortland"));
    const QString path = QDir(dir).filePath(QStringLiteral("verify.toml"));
    if (QFileInfo::exists(path)) return path;
    if (!QDir().mkpath(dir)) return {};
    QFile f(path);
    if (!f.open(QIODevice::WriteOnly | QIODevice::NewOnly)) return QFileInfo::exists(path) ? path : QString();
    f.write(verify::starterFile());
    f.close();
    scheduleRefresh();
    return path;
}

void QueueModel::message(const QString& paneId, const QString& text, const QJSValue& callback, const QString& draftOf,
                         const QString& draftBy) {
    QJsonObject r{{QStringLiteral("action"), QStringLiteral("pane_message")},
                  {QStringLiteral("pane_id"), paneId},
                  {QStringLiteral("text"), text}};
    if (!draftOf.isEmpty()) r[QStringLiteral("queue_draft")] = draftOf;
    if (!draftOf.isEmpty() && !draftBy.isEmpty()) r[QStringLiteral("queue_draft_by")] = draftBy;
    call(r, callback);
}

void QueueModel::reorder(const QStringList& ids, const QJSValue& callback) {
    request({{QStringLiteral("action"), QStringLiteral("queue_order")}, {QStringLiteral("ids"), ids}}, callback);
}

void QueueModel::send(const QJsonObject& request, QObject* context, std::function<void(const QJsonObject&)> done) {
    if (g_socketPath.isEmpty()) {
        done(failed(QObject::tr("No control socket: the queue needs Cortland's daemon.")));
        return;
    }
    auto* sock = new QLocalSocket(context);
    auto* timeout = new QTimer(sock);
    auto buffer = std::make_shared<QByteArray>();
    auto over = std::make_shared<bool>(false);
    auto sent = std::make_shared<bool>(false);
    auto unanswered = [sent](const QString& error) {
        QJsonObject o = failed(error);
        if (*sent) o[QStringLiteral("unanswered")] = true;
        return o;
    };
    auto finish = [sock, done, over](const QJsonObject& reply) {
        if (*over) return;
        *over = true;
        sock->disconnect();
        sock->abort();
        sock->deleteLater();
        done(reply);
    };
    auto parse = [buffer, finish, unanswered](bool final) {
        const qsizetype nl = buffer->indexOf('\n');
        if (nl < 0 && !final) return;
        const QByteArray line = nl < 0 ? *buffer : buffer->left(nl);
        const QJsonDocument doc = QJsonDocument::fromJson(line);
        finish(doc.isObject() ? doc.object() : unanswered(QObject::tr("Cortland's daemon sent no answer.")));
    };
    QObject::connect(sock, &QLocalSocket::connected, sock, [sock, request, sent] {
        *sent = true;
        sock->write(QJsonDocument(request).toJson(QJsonDocument::Compact) + '\n');
    });
    QObject::connect(sock, &QLocalSocket::readyRead, sock, [sock, buffer, parse] {
        buffer->append(sock->readAll());
        parse(false);
    });
    QObject::connect(sock, &QLocalSocket::disconnected, sock, [parse] { parse(true); });
    QObject::connect(sock, &QLocalSocket::errorOccurred, sock, [sock, buffer, parse, finish, unanswered](QLocalSocket::LocalSocketError e) {
        if (e == QLocalSocket::PeerClosedError) return parse(true);
        finish(unanswered(QObject::tr("Couldn't reach Cortland's daemon: %1").arg(sock->errorString())));
    });
    timeout->setSingleShot(true);
    QObject::connect(timeout, &QTimer::timeout, sock, [finish, unanswered] {
        finish(unanswered(QObject::tr("Cortland's daemon didn't answer in time.")));
    });
    timeout->start(g_replyTimeoutMs);
    sock->connectToServer(g_socketPath);
}

QueueOverview::QueueOverview(QObject* parent) : QObject(parent) {
    m_debounce.setSingleShot(true);
    m_debounce.setInterval(120);
    connect(&m_debounce, &QTimer::timeout, this, &QueueOverview::refresh);
    connect(QueueEvents::instance(), &QueueEvents::changed, this, [this] {
        m_dirty = true;
        // Not started over: a stream of changes would put it off for good.
        if (m_active && !m_debounce.isActive()) m_debounce.start();
    });
}

QueueOverview::~QueueOverview() {
    // As ~QueueModel: no answer into what's left of this.
    for (QLocalSocket* sock : findChildren<QLocalSocket*>(Qt::FindDirectChildrenOnly)) {
        sock->disconnect();
        delete sock;
    }
}

void QueueOverview::setActive(bool on) {
    if (on == m_active) return;
    m_active = on;
    emit activeChanged();
    if (m_active && m_dirty) refresh();
}

void QueueOverview::setHeld(bool on) {
    if (on == m_held) return;
    m_held = on;
    emit heldChanged();
    // Not now: the release that ends the press is still being delivered.
    if (!on) QTimer::singleShot(0, this, &QueueOverview::show);
}

void QueueOverview::refresh() {
    if (!m_active || m_asking) return;  // asked again once it's answered, or shown
    m_dirty = false;
    m_asking = true;
    QueueModel::send({{QStringLiteral("action"), QStringLiteral("queue_overview")}}, this, [this](const QJsonObject& r) {
        m_asking = false;
        if (r.value(QStringLiteral("ok")).toBool()) {
            m_answer = r.value(QStringLiteral("result")).toObject();
            m_failed.clear();
            m_answered = true;
        } else {
            m_failed = r.value(QStringLiteral("error")).toString();
            if (m_failed.isEmpty()) m_failed = tr("Cortland's daemon didn't answer.");
        }
        show();
        if (m_dirty && m_active) m_debounce.start();
    });
}

void QueueOverview::show() {
    if (m_held) return;
    QVariantList repos;
    for (const QJsonValue& r : m_answer.value(QStringLiteral("repos")).toArray())
        repos << QVariantMap{{QStringLiteral("root"), r[QStringLiteral("root")].toString()},
                             {QStringLiteral("needsYou"), r[QStringLiteral("needs_you")].toInt()}};
    const int needs = m_answer.value(QStringLiteral("needs_you")).toInt();
    const bool other = repos != m_repos;
    const bool more = needs != m_needsYou || m_error != m_failed || m_loaded != m_answered;
    m_repos = repos;
    m_needsYou = needs;
    m_error = m_failed;
    m_loaded = m_answered;
    if (other) emit reposChanged();
    if (more) emit changed();
}

QVariantMap QueueOverview::labels(const QStringList& roots) const {
    QVariantMap out;
    const QHash<QString, QString> names = queue::repoLabels(roots);
    for (auto it = names.cbegin(); it != names.cend(); ++it) out.insert(it.key(), it.value());
    return out;
}

QueueFolds::QueueFolds(QObject* parent) : QObject(parent), m_folded(queue::FoldStore().folded()) {}

void QueueFolds::set(const QStringList& roots, bool on) {
    QStringList now = m_folded;
    for (const QString& root : roots) {
        now.removeAll(root);
        if (on) now << root;
    }
    QString error;
    if (!queue::FoldStore().set(roots, on, &error)) qWarning("Folded repositories weren't saved: %s", qPrintable(error));
    if (now == m_folded) return;
    m_folded = now;
    emit changed();
}
