#include "queuemodel.h"
#include "queuenext.h"

#include "queue.h"
#include "verify.h"

#include <QDateTime>
#include <QDesktopServices>
#include <QUrl>
#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QJSEngine>
#include <QJsonDocument>
#include <QLocalSocket>
#include <QPointer>
#include <QQmlEngine>

#include <memory>
#include <utility>

namespace {
QString g_socketPath;

QJsonObject failed(const QString& error) {
    return {{QStringLiteral("ok"), false}, {QStringLiteral("error"), error}};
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
    // Elapsed times on running items move once a minute.
    m_clock.setInterval(30000);
    connect(&m_clock, &QTimer::timeout, this, [this] {
        reshape();
        emit changed();
    });
    connect(QueueEvents::instance(), &QueueEvents::changed, this, [this](const QString& root, const QVariantList&) {
        // The count's root too: while hidden, the focused pane can be in
        // another repository than the one last shown.
        if (root.isEmpty() || (m_root.isEmpty() && m_countRoot.isEmpty()) || root == m_root || root == m_countRoot)
            scheduleRefresh();
    });
}

void QueueModel::setSocketPath(const QString& path) { g_socketPath = path; }
QString QueueModel::socketPath() { return g_socketPath; }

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

int QueueModel::attentionOf(const QJsonObject& counts, qsizetype proposals) {
    int n = int(proposals);
    for (const char* k : {"review", "blocked", "stale"}) n += counts.value(QLatin1String(k)).toInt();
    return n;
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
        m_items = {};
        m_stacks = {};
        m_root.clear();
        m_status.clear();
        m_errors.clear();
        m_error = tr("Focus a pane in a git repository to see its queue.");
        m_loaded = true;
        reshape();
        emit changed();
        return;
    }
    const int generation = ++m_generation;
    const bool wasLoading = loading();
    m_pending = 2;
    if (!wasLoading) emit loadingChanged();
    auto results = std::make_shared<std::pair<QJsonObject, QJsonObject>>();
    auto oneDone = [this, results, generation] {
        if (generation != m_generation) return;
        if (--m_pending > 0) return;
        emit loadingChanged();
        finish(results->first, results->second, generation);
    };
    QJsonObject cwd{{QStringLiteral("cwd"), askDirectory()}};
    if (!m_paneId.isEmpty()) cwd[QStringLiteral("pane_id")] = m_paneId;
    QJsonObject list = cwd, status = cwd;
    list[QStringLiteral("action")] = QStringLiteral("queue_list");
    if (std::exchange(m_remoteNext, false)) list[QStringLiteral("refresh")] = true;
    status[QStringLiteral("action")] = QStringLiteral("queue_status");
    send(list, this, [results, oneDone](const QJsonObject& r) {
        results->first = r;
        oneDone();
    });
    send(status, this, [results, oneDone](const QJsonObject& r) {
        results->second = r;
        oneDone();
    });
}

void QueueModel::refreshRemote() {
    m_remoteNext = true;
    refresh();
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
        self->setAttention(attentionOf(v.value(QStringLiteral("counts")).toObject(),
                                       res.value(QStringLiteral("proposals")).toArray().size()));
    });
}

void QueueModel::finish(const QJsonObject& list, const QJsonObject& status, int generation) {
    if (generation != m_generation) return;
    m_loaded = true;
    if (!list.value(QStringLiteral("ok")).toBool()) {
        m_error = list.value(QStringLiteral("error")).toString();
        if (m_error.isEmpty()) m_error = tr("Cortland's daemon didn't answer.");
        // The daemon's wording for a request it can't take ("Invalid
        // arguments for command: queue_list (cwd: …)") is for scripts: here
        // the folder asked about is gone or isn't one.
        else if (m_error.startsWith(QLatin1String("Invalid arguments")))
            m_error = tr("This pane's folder is gone. Focus a pane in a git repository to see its queue.");
        m_items = {};
        m_stacks = {};
        m_status.clear();
        m_errors.clear();
        m_proposals.clear();
        m_root.clear();
        reshape();
        emit changed();
        return;
    }
    const QJsonObject res = list.value(QStringLiteral("result")).toObject();
    m_error.clear();
    m_root = res.value(QStringLiteral("root")).toString();
    m_defaultBranch = res.value(QStringLiteral("default_branch")).toString();
    m_items = res.value(QStringLiteral("items")).toArray();
    m_stacks = res.value(QStringLiteral("stacks")).toArray();
    m_proposals = res.value(QStringLiteral("proposals")).toArray().toVariantList();
    m_errors.clear();
    for (const QJsonValue& e : res.value(QStringLiteral("errors")).toArray()) m_errors << e.toString();
    m_status = status.value(QStringLiteral("ok")).toBool()
                   ? status.value(QStringLiteral("result")).toObject().toVariantMap()
                   : QVariantMap();
    reshape();
    emit changed();
}

void QueueModel::reshape() {
    const QString worker = m_status.value(QStringLiteral("default_worker")).toString();
    const QJsonObject v = queue::panelView(m_items, m_stacks, QDateTime::currentMSecsSinceEpoch(), worker,
                                           m_status.value(QStringLiteral("running"), true).toBool(),
                                           m_status.value(QStringLiteral("gh"), true).toBool());
    m_view = v.toVariantMap();
    setAttention(m_error.isEmpty() ? attentionOf(v.value(QStringLiteral("counts")).toObject(), m_proposals.size()) : 0);
    const bool running = v.value(QStringLiteral("counts")).toObject().value(QStringLiteral("running")).toInt() > 0;
    if (running && !m_clock.isActive()) m_clock.start();
    else if (!running) m_clock.stop();
}

void QueueModel::call(const QJsonObject& request, const QJSValue& callback) {
    QPointer<QueueModel> self(this);
    send(request, this, [self, callback](const QJsonObject& r) {
        if (!self) return;
        const bool ok = r.value(QStringLiteral("ok")).toBool();
        if (ok) self->scheduleRefresh();
        if (!callback.isCallable()) return;
        QJSEngine* engine = qjsEngine(self);
        if (!engine) return;
        const QVariant payload = ok ? QVariant(r.value(QStringLiteral("result")).toObject().toVariantMap())
                                    : QVariant(r.value(QStringLiteral("error")).toString());
        QJSValue(callback).call({QJSValue(ok), engine->toScriptValue(payload)});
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

void QueueModel::message(const QString& paneId, const QString& text, const QJSValue& callback, const QString& draftOf) {
    QJsonObject r{{QStringLiteral("action"), QStringLiteral("pane_message")},
                  {QStringLiteral("pane_id"), paneId},
                  {QStringLiteral("text"), text}};
    if (!draftOf.isEmpty()) r[QStringLiteral("queue_draft")] = draftOf;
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
    auto finish = [sock, done, over](const QJsonObject& reply) {
        if (*over) return;
        *over = true;
        sock->disconnect();
        sock->abort();
        sock->deleteLater();
        done(reply);
    };
    auto parse = [buffer, finish](bool final) {
        const qsizetype nl = buffer->indexOf('\n');
        if (nl < 0 && !final) return;
        const QByteArray line = nl < 0 ? *buffer : buffer->left(nl);
        const QJsonDocument doc = QJsonDocument::fromJson(line);
        finish(doc.isObject() ? doc.object() : failed(QObject::tr("Cortland's daemon sent no answer.")));
    };
    QObject::connect(sock, &QLocalSocket::connected, sock, [sock, request] {
        sock->write(QJsonDocument(request).toJson(QJsonDocument::Compact) + '\n');
    });
    QObject::connect(sock, &QLocalSocket::readyRead, sock, [sock, buffer, parse] {
        buffer->append(sock->readAll());
        parse(false);
    });
    QObject::connect(sock, &QLocalSocket::disconnected, sock, [parse] { parse(true); });
    QObject::connect(sock, &QLocalSocket::errorOccurred, sock, [sock, buffer, parse, finish](QLocalSocket::LocalSocketError e) {
        if (e == QLocalSocket::PeerClosedError) return parse(true);
        finish(failed(QObject::tr("Couldn't reach Cortland's daemon: %1").arg(sock->errorString())));
    });
    timeout->setSingleShot(true);
    QObject::connect(timeout, &QTimer::timeout, sock, [finish] {
        finish(failed(QObject::tr("Cortland's daemon didn't answer in time.")));
    });
    timeout->start(60000);
    sock->connectToServer(g_socketPath);
}
