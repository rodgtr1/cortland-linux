// New lead (docs/queue.md, "New lead"): an agent opened to take over what a
// closed lead led. It first reads the original discussion and the items, from
// two files that live as long as its pane.

#include "daemonserver.h"
#include "daemonqueue_p.h"

#include "agentstate.h"
#include "config.h"
#include "ipcserver.h"
#include "privatefiles.h"
#include "queue.h"
#include "sandbox.h"
#include "sessionrecall.h"

#include <QDateTime>
#include <QDir>
#include <QFileInfo>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QPointer>
#include <QTimer>
#include <QUuid>

#include <algorithm>

namespace cortlandd {

using namespace daemonqueue;

namespace {

// The most of the discussion that's kept: its start and, more of it, its end.
constexpr qsizetype kDiscussionFirst = 100000;
constexpr qsizetype kDiscussionLast = 300000;
constexpr int kLookMs = 250;
// A pane the window said it opened, and nothing runs in after this long, is gone.
constexpr qint64 kAppearMs = 15000;
// A first turn that ended before it was seen working.
constexpr qint64 kQuietSecs = 10;

bool unfinished(const queue::Item& x) { return x.state != queue::State::Done && x.state != queue::State::Dropped; }

// The discussions, in order, as one text; empty when none can be read. A
// sandboxed lead gets only one held in its own workspace: an agent that can
// write the queue's files must not name another project's.
QString discussionText(const QStringList& conversations, const QString& workspace) {
    namespace sr = sessionrecall;
    const sr::Roots roots = sr::Roots::forHome(QDir::homePath());
    QStringList texts;
    for (const QString& c : conversations) {
        const sr::HeldLog log = sr::findConversation(c, roots);
        if (!log.ok()) continue;
        if (!workspace.isEmpty()) {
            const QString folder = QFileInfo(sr::conversationFolder(log)).canonicalFilePath();
            if (folder != workspace && !folder.startsWith(workspace + QLatin1Char('/'))) continue;
        }
        const QString text = sr::transcript::discussionText(sr::transcript::discussion(log.path()), log.agent);
        if (!text.isEmpty()) texts << text;
    }
    return sr::transcript::cutMiddle(texts.join(QStringLiteral("---\n\nAnother discussion:\n\n")), kDiscussionFirst, kDiscussionLast);
}

}  // namespace

QJsonObject DaemonServer::NewLead::json() const {
    return {{QStringLiteral("root"), root}, {QStringLiteral("old"), old}, {QStringLiteral("pane"), pane},
            {QStringLiteral("workspace"), workspace}, {QStringLiteral("since"), since}, {QStringLiteral("items"), items},
            {QStringLiteral("discussion"), discussion}, {QStringLiteral("leads"), leads}, {QStringLiteral("done"), done}};
}

const DaemonServer::NewLead* DaemonServer::queueStartingLead(const QString& root, const QString& lead) const {
    for (const NewLead& n : m_newLeads)
        if (!n.done && n.root == root && !lead.isEmpty() && (n.old == lead || n.pane == lead)) return &n;
    return nullptr;
}

void DaemonServer::queueNewLead(IpcConnection* conn, const QString& root, const QString& id) {
    const QString qdir = queue::queueDir(root);
    auto fail = [conn](const QString& why) { conn->reply(qFail(why)); };
    const QList<queue::Item> all = queue::loadItems(qdir);

    // Whose lead: the item's, or a stack's first unfinished item's (as its line shows).
    std::optional<queue::Item> of;
    QString why;
    if (queue::isStackId(id)) {
        const auto st = queue::loadStack(qdir, id, &why);
        if (!st) return fail(why.isEmpty() ? QStringLiteral("No queue stack %1").arg(id) : why);
        if (const queue::Item* first = queue::firstUnfinished(*st, all)) of = *first;
    } else if (queue::isItemId(id)) {
        of = queue::loadItem(qdir, id, &why);
        if (!of) return fail(why.isEmpty() ? QStringLiteral("No queue item %1").arg(id) : why);
        if (!unfinished(*of)) of.reset();
    } else {
        return fail(QStringLiteral("queue_new_lead needs an item id (q…) or a stack id (s…)"));
    }
    if (!of) return fail(QStringLiteral("Nothing of %1 is left to lead").arg(id));
    const QString old = queue::leadOf(*of);
    if (old.isEmpty()) return fail(QStringLiteral("%1 has no lead to replace").arg(id));
    if (queueStartingLead(root, old)) return fail(QStringLiteral("%1's new lead is starting already").arg(id));
    if (queue::routeToLead(*of, queueLeadPane(*of, queueWorkerPane(*of))).toLead)
        return fail(QStringLiteral("%1 has a lead already").arg(id));
    const QString worker = m_config ? m_config->queueWorker() : QString();
    if (queue::newLeadArgv(worker, {}, {}).isEmpty()) return fail(QStringLiteral("No worker command to start ([queue] worker)"));

    // All it leads, in the queue's order, each stack with its finished phases.
    QList<queue::LeadUnit> units;
    QStringList conversations, workspaces;
    int items = 0;
    for (const queue::Item& it : all) {
        if (!unfinished(it) || queue::leadOf(it) != old) continue;
        ++items;
        if (const QString c = queue::discussionOf(it); !c.isEmpty() && !conversations.contains(c)) conversations << c;
        if (!it.leadWorkspace.isEmpty() && !workspaces.contains(it.leadWorkspace)) workspaces << it.leadWorkspace;
        if (std::any_of(units.cbegin(), units.cend(), [&](const queue::LeadUnit& u) { return u.stack == it.stack; })) continue;
        queue::LeadUnit u;
        u.stack = it.stack;
        QStringList order;
        if (!it.stack.isEmpty())
            if (const auto st = queue::loadStack(qdir, it.stack)) {
                u.title = st->title;
                u.intro = st->body;
                order = st->items;
            }
        for (const queue::Item& x : all) {
            if (x.stack != it.stack) continue;
            const bool phase = !x.stack.isEmpty() && x.state == queue::State::Done;
            if (!phase && (!unfinished(x) || queue::leadOf(x) != old)) continue;
            u.items << queue::LeadUnit::Entry{x, readAnswers(qdir, x.id), readText(queue::reportPath(qdir, x.id))};
        }
        std::stable_sort(u.items.begin(), u.items.end(), [&](const auto& a, const auto& b) {
            auto at = [&](const queue::Item& x) { const qsizetype i = order.indexOf(x.id); return i < 0 ? order.size() : i; };
            return at(a.item) < at(b.item);
        });
        units << u;
    }

    // A sandboxed lead's successor has the same sandbox, or doesn't start.
    // The item's file names the workspace, so it must be this repository's own.
    const QString cant = QStringLiteral("Couldn't open an agent's pane: %1");
    QString workspace;
    if (workspaces.size() > 1) return fail(cant.arg(QStringLiteral("its items name different sandbox workspaces")));
    if (!workspaces.isEmpty()) {
        workspace = QFileInfo(workspaces.first()).canonicalFilePath();
        const QString owner = queue::sandboxedRoot(workspaces.first(), &why);
        if (owner.isEmpty()) return fail(cant.arg(QStringLiteral("the lead was sandboxed, and %1").arg(why)));
        if (owner != QFileInfo(root).canonicalFilePath() || !Sandbox::mountsWorkspace(workspace) ||
            QFileInfo(Sandbox::place(workspace, {}).workspaceRoot).canonicalFilePath() != workspace)
            return fail(cant.arg(QStringLiteral("the lead was sandboxed, and %1 isn't a workspace of this repository").arg(workspace)));
        if (!Sandbox::available())
            return fail(cant.arg(QStringLiteral("the lead was sandboxed, and sandboxing needs bubblewrap")));
    }

    const QString key = QUuid::createUuid().toString(QUuid::WithoutBraces);
    NewLead n;
    n.root = root;
    n.old = old;
    n.dir = QDir(queue::newLeadsDir(m_controlSocketPath)).filePath(key);
    n.workspace = workspace;
    n.items = items;
    n.since = now(true);
    m_newLeads.insert(key, n);
    queueChanged(root);

    struct Written {
        bool ok = false;
        bool discussion = false;
    };
    QPointer<IpcConnection> c(conn);
    inBackground(
        this,
        [dir = n.dir, units, conversations, workspace] {
            Written w;
            if (!privatefiles::makePrivateFolder(dir)) return w;
            const QString discussion = QDir(dir).filePath(QStringLiteral("discussion.md"));
            const QString text = discussionText(conversations, workspace);
            w.discussion = !text.isEmpty() && privatefiles::save(discussion, text.toUtf8());
            w.ok = privatefiles::save(QDir(dir).filePath(QStringLiteral("brief.md")),
                                      queue::newLeadBrief(units, w.discussion ? discussion : QString()).toUtf8());
            return w;
        },
        [this, c, key, id, worker, cant](const Written& w) {
            if (!m_newLeads.contains(key)) return;
            auto failed = [this, c, key](const QString& why) {
                queueForgetNewLead(key);
                if (c && !c->closed()) c->reply(qFail(why));
            };
            if (!w.ok) return failed(QStringLiteral("Couldn't write the new lead's brief"));
            NewLead& n = m_newLeads[key];
            n.discussion = w.discussion;
            const QStringList argv = queue::newLeadArgv(worker, QUuid::createUuid().toString(QUuid::WithoutBraces),
                                                        QDir(n.dir).filePath(QStringLiteral("brief.md")));
            QJsonObject split{{QStringLiteral("action"), QStringLiteral("pane_split")},
                              {QStringLiteral("direction"), QStringLiteral("right")},
                              {QStringLiteral("new_tab_title"), QStringLiteral("Lead")},
                              {QStringLiteral("cwd"), n.workspace.isEmpty() ? n.root : n.workspace},
                              {QStringLiteral("command"), QJsonArray::fromStringList(argv)},
                              // Its files, should its pane be sandboxed (as [sandbox] says, or below).
                              {QStringLiteral("sandbox_ro"), QJsonArray{n.dir}}};
            if (!n.workspace.isEmpty()) split[QStringLiteral("sandbox")] = true;
            const QString token = QUuid::createUuid().toString(QUuid::WithoutBraces);
            split[QStringLiteral("spawn_token")] = token;
            DaemonClient* win = localWindowClient();
            if (!win) win = activeWindowClient(true);
            forwardToWindow(nullptr, split, QString(), [this, c, key, id, failed, cant, token](const QJsonObject& resp) {
                const QString pane = resp.value(QStringLiteral("result")).toObject().value(QStringLiteral("pane")).toObject()
                                         .value(QStringLiteral("pane_id")).toString();
                const bool opened = resp.value(QStringLiteral("ok")).toBool() && !pane.isEmpty();
                if (!opened) queueSpawnFailed(token);  // before its files go
                if (!m_newLeads.contains(key)) return;
                if (!opened) {
                    const QString why = resp.value(QStringLiteral("error")).toString();
                    return failed(cant.arg(why.isEmpty() ? QStringLiteral("the window didn't say which") : why));
                }
                NewLead& n = m_newLeads[key];
                n.pane = pane;
                n.since = now(true);
                n.openedMs = QDateTime::currentMSecsSinceEpoch();
                queueSaveNewLead(n);
                queueLookAtNewLeads();
                queueChanged(n.root);
                if (c && !c->closed())
                    c->reply(qOk({{QStringLiteral("id"), id}, {QStringLiteral("pane"), pane}, {QStringLiteral("items"), n.items},
                                  {QStringLiteral("discussion"), n.discussion}}));
            }, win);
        });
}

void DaemonServer::queueSaveNewLead(const NewLead& n) const {
    privatefiles::save(QDir(n.dir).filePath(QStringLiteral("lead.json")), QJsonDocument(n.json()).toJson());
}

void DaemonServer::queueForgetNewLead(const QString& key) {
    const NewLead n = m_newLeads.take(key);
    if (!n.dir.isEmpty()) QDir(n.dir).removeRecursively();
    if (!n.done) queueChanged(n.root);
}

void DaemonServer::queueNewLeadGone(const QString& paneId) {
    if (paneId.isEmpty() || m_handedOver) return;  // the new cortlandd has its pane
    const auto keys = m_newLeads.keys();
    for (const QString& key : keys)
        if (m_newLeads.value(key).pane == paneId) queueForgetNewLead(key);
}

void DaemonServer::queueLookAtNewLeads() {
    if (!m_newLeadWatch) {
        m_newLeadWatch = new QTimer(this);
        m_newLeadWatch->setInterval(kLookMs);
        connect(m_newLeadWatch, &QTimer::timeout, this, &DaemonServer::queueLookAtNewLeads);
    }
    bool waiting = false;
    const auto keys = m_shuttingDown || m_handedOver ? QStringList() : m_newLeads.keys();
    for (const QString& key : keys) {
        NewLead& n = m_newLeads[key];
        if (n.done || n.pane.isEmpty()) continue;
        const DaemonSession* s = findSessionByPaneId(n.pane);
        if (!s || s->exited) {
            if (s || QDateTime::currentMSecsSinceEpoch() - n.openedMs > kAppearMs) queueForgetNewLead(key);
            else waiting = true;
            continue;
        }
        waiting = true;
        if (!s->runsAgent()) continue;
        if (!n.leads) {
            if (!n.workspace.isEmpty() &&
                (!s->isSandboxed() || QFileInfo(s->sandboxRoot()).canonicalFilePath() != n.workspace)) {
                qWarning("cortlandd: the new lead's pane isn't in its sandbox: closed");
                const QString pane = n.pane;
                queueForgetNewLead(key);
                queueClosePane(pane);
                continue;
            }
            n.leads = true;
            queueSaveNewLead(n);
            const NewLead lead = n;
            const QString qdir = queue::queueDir(lead.root);
            QList<queue::Item> items;
            QList<queue::Stack> stacks;
            QStringList seen;
            for (const queue::Item& it : queue::loadItems(qdir)) {
                if (!unfinished(it) || queue::leadOf(it) != lead.old) continue;
                items << it;
                if (it.stack.isEmpty() || seen.contains(it.stack)) continue;
                seen << it.stack;
                if (const auto st = queue::loadStack(qdir, it.stack); st && st->lead.trimmed() == lead.old) stacks << *st;
            }
            QJsonObject out;
            if (const QString e = queueGiveLead(lead.root, stacks, items, lead.pane, &out); !e.isEmpty())
                qWarning("cortlandd: new lead: %s", qPrintable(e));
            continue;  // the rest once that's settled
        }
        // Its first turn, as its hooks tell it. Without them, nothing says when it ends.
        const AgentStateDetector::State state = s->agent->state();
        if (state == AgentStateDetector::Working || state == AgentStateDetector::Ready) n.worked = true;
        const bool ended = state == AgentStateDetector::Done || state == AgentStateDetector::Idle;
        if (s->agent->hookAuthoritative() &&
            !(ended && (n.worked || s->agent->changedAt().secsTo(QDateTime::currentDateTimeUtc()) >= kQuietSecs)))
            continue;
        n.done = true;
        queueSaveNewLead(n);
        queueChanged(n.root);
    }
    if (waiting && !m_newLeadWatch->isActive()) m_newLeadWatch->start();
    else if (!waiting) m_newLeadWatch->stop();
}

void DaemonServer::queueRecoverNewLeads() {
    const QDir base(queue::newLeadsDir(m_controlSocketPath));
    for (const QString& key : base.entryList(QDir::Dirs | QDir::Hidden | QDir::NoDotAndDotDot)) {
        if (m_newLeads.contains(key)) continue;
        NewLead n;
        n.dir = base.filePath(key);
        const QJsonObject o = QJsonDocument::fromJson(readText(QDir(n.dir).filePath(QStringLiteral("lead.json"))).toUtf8()).object();
        n.pane = o.value(QStringLiteral("pane")).toString();
        const DaemonSession* s = n.pane.isEmpty() ? nullptr : findSessionByPaneId(n.pane);
        if (!s || s->exited) {
            QDir(n.dir).removeRecursively();
            continue;
        }
        n.root = o.value(QStringLiteral("root")).toString();
        n.old = o.value(QStringLiteral("old")).toString();
        n.workspace = o.value(QStringLiteral("workspace")).toString();
        n.since = o.value(QStringLiteral("since")).toString();
        n.items = o.value(QStringLiteral("items")).toInt();
        n.discussion = o.value(QStringLiteral("discussion")).toBool();
        n.leads = o.value(QStringLiteral("leads")).toBool();
        n.done = o.value(QStringLiteral("done")).toBool();
        m_newLeads.insert(key, n);
    }
    if (!m_newLeads.isEmpty()) queueLookAtNewLeads();
}

}  // namespace cortlandd
