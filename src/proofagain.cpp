#include "proofagain.h"

#include "prooffiles.h"

#include <QDateTime>
#include <QDir>
#include <QFileInfo>
#include <QPointer>

#include <algorithm>

namespace {

// Far more than the proofs still shown: each open pane's last, and the kept
// ones (keptproof::kMax).
constexpr int kMaxSenders = 100;

// VerifyModel runs these beside the pane's own proof runs, and doesn't end
// them when the pane closes.
QString runName(const QString& paneId) { return QStringLiteral("again:") + paneId; }

QString canonical(const QString& path) {
    const QString real = QFileInfo(path).canonicalFilePath();
    return real.isEmpty() ? QDir::cleanPath(path) : real;
}

// `known` is where the pane was: `root` itself, or (its repository not looked
// up yet) a folder of the repository `root`.
bool isCheckoutOf(const QString& root, const QString& known) {
    if (known.isEmpty()) return false;
    const QString r = canonical(root), k = canonical(known);
    return k == r || (k.startsWith(r + QLatin1Char('/')) && QFileInfo::exists(r + QStringLiteral("/.git")));
}

}  // namespace

ProofAgain::ProofAgain(VerifyModel* verify, Environment env, QObject* parent)
    : QObject(parent), m_verify(verify), m_env(std::move(env)) {}

QString ProofAgain::notFromAgentsText() {
    return QStringLiteral("Only the proof card runs a proof again; an agent sends a new one");
}

void ProofAgain::sent(const QString& paneId, const proof::Proof& p, const QString& root) {
    stop(paneId, tr("The agent sent a new proof"));
    remember(paneId, p.at.toMSecsSinceEpoch(), root);
}

void ProofAgain::remember(const QString& paneId, qint64 atMs, const QString& root) {
    const std::optional<VerifyModel::PaneInfo> pane = m_verify->paneInfo(paneId);
    if (!pane) return;
    Sender s;
    s.paneId = paneId;
    s.atMs = atMs;
    s.root = root;
    s.sandboxed = pane->sandboxed;
    if (s.sandboxed) {
        s.sandboxRoot = pane->sandboxRoot;
        s.sandboxArgs = verify::sandboxMounts(pane->sandboxArgs);
    }
    m_senders.prepend(s);
    while (m_senders.size() > kMaxSenders) m_senders.removeLast();
}

std::optional<ProofAgain::Sender> ProofAgain::senderOf(const QString& paneId, qint64 atMs, const QString& root) {
    if (atMs <= 0) return std::nullopt;
    auto find = [&]() -> std::optional<Sender> {
        for (const Sender& s : std::as_const(m_senders))
            if (s.paneId == paneId && s.atMs == atMs) return s;
        return std::nullopt;
    };
    if (const std::optional<Sender> s = find()) return s;
    // Sent to a cortlandd from before senders were kept: the pane, still open
    // with that proof, is its sender.
    const QJsonObject stored = m_env.stored ? m_env.stored(paneId) : QJsonObject{};
    if (qint64(stored.value(QStringLiteral("atMs")).toInteger(0)) != atMs || !m_env.sameSession ||
        !m_env.sameSession(paneId, atMs))
        return std::nullopt;
    const QStringList roots = m_env.roots ? m_env.roots(paneId) : QStringList{};
    if (std::none_of(roots.cbegin(), roots.cend(), [&](const QString& r) { return isCheckoutOf(root, r); }))
        return std::nullopt;
    remember(paneId, atMs, root);
    return find();
}

void ProofAgain::run(const QString& paneId, const QString& root, const QJsonObject& json, Done done) {
    auto refuse = [&](const QString& why) { done(false, {}, why); };
    // As strictly as one just sent; `at` is what says which proof it is.
    proof::Proof p;
    QString error;
    if (!proof::fromJson(json, &p, &error)) return refuse(error);
    const qint64 atMs = qint64(json.value(QStringLiteral("atMs")).toInteger(0));
    p.at = proof::stored(json).at;
    if (m_runs.contains(paneId)) return refuse(tr("It's already running again"));
    const proof::Proof stored = proof::stored(m_env.stored ? m_env.stored(paneId) : QJsonObject{});
    if (m_verify->runningProof(paneId) || m_verify->runningShots(paneId) ||
        std::any_of(stored.parts.cbegin(), stored.parts.cend(), proof::pending))
        return refuse(tr("The agent's proof is still running"));
    if (!QDir::isAbsolutePath(root) || !QFileInfo(root).isDir()) return refuse(tr("the agent's checkout isn't here"));
    if (std::none_of(p.parts.cbegin(), p.parts.cend(),
                     [](const proof::Part& part) { return proof::runs(part) || proof::shoots(part); }))
        return refuse(tr("Nothing in this proof is run by Cortland"));
    const std::optional<Sender> sender = senderOf(paneId, atMs, root);
    if (!sender)
        return refuse(tr("Cortland no longer knows whether this agent ran in a sandbox, so it can't run its proof again"));
    if (sender->sandboxed && sender->sandboxArgs.isEmpty())
        return refuse(tr("This agent ran in a sandbox that Cortland can't set up again, so its proof can't run again"));
    QStringList roots{sender->root};
    if (m_env.roots) roots << m_env.roots(paneId);
    if (std::none_of(roots.cbegin(), roots.cend(), [&](const QString& r) { return isCheckoutOf(root, r); }))
        return refuse(tr("That folder isn't this agent's checkout"));

    const proof::Config config = verify::proofConfig(root);
    const QStringList commands = proof::prepareCommands(&p, config);
    QList<QList<proof::Step>> shots = proof::prepareShots(&p, config);
    if (!p.site.isEmpty())
        if (const QString why = m_verify->siteRefusal(root); !why.isEmpty()) {
            proof::refuseShots(&p, why);
            shots.clear();
        }
    auto run = std::make_shared<Run>();
    run->proof = p;
    // Made again if it has gone: the card may still show the proof.
    run->files = prooffiles::ensure(paneId, atMs);
    prooffiles::discardOutput(run->files);
    run->left = int(!commands.isEmpty()) + int(!shots.isEmpty());
    run->done = std::move(done);
    m_runs.insert(paneId, run);
    if (run->left == 0) {  // skipped or refused, every one
        run->left = 1;
        return ran(paneId, run, {}, false);
    }
    VerifyModel::PaneInfo pane;
    pane.id = paneId;
    pane.root = sender->root;
    pane.sandboxed = sender->sandboxed;
    pane.sandboxRoot = sender->sandboxRoot;
    pane.sandboxArgs = sender->sandboxArgs;
    auto finished = [self = QPointer<ProofAgain>(this), paneId, weak = std::weak_ptr<Run>(run)](bool shots) {
        return [self, paneId, weak, shots](const QList<proof::Ran>& results) {
            if (self) self->ran(paneId, weak, results, shots);
        };
    };
    if (!commands.isEmpty())
        m_verify->runProofCommands(runName(paneId), root, commands, config.commandTimeout, finished(false), {}, pane,
                                   prooffiles::commandFiles(run->files, p));
    if (!shots.isEmpty())
        m_verify->runProofShots(runName(paneId), root, shots, config, finished(true), pane,
                                run->files.isEmpty() ? QString() : prooffiles::sitePath(run->files));
}

void ProofAgain::ran(const QString& paneId, const std::weak_ptr<Run>& weak, const QList<proof::Ran>& results, bool shots) {
    const std::shared_ptr<Run> run = weak.lock();
    if (!run || m_runs.value(paneId) != run) return;
    if (shots) proof::applyShots(&run->proof, results);
    else proof::applyRan(&run->proof, results);
    if (--run->left > 0) return;
    m_runs.remove(paneId);
    prooffiles::takeOutput(run->files, run->proof, true, true);
    if (m_env.store) m_env.store(paneId, run->proof);
    run->done(true, run->proof, {});
}

void ProofAgain::stop(const QString& paneId, const QString& why) {
    const std::shared_ptr<Run> run = m_runs.take(paneId);
    if (!run) return;
    m_verify->dropProof(runName(paneId));
    prooffiles::discardOutput(run->files);
    run->done(false, {}, why);
}

void ProofAgain::stopAll(const QString& why) {
    for (const QString& paneId : m_runs.keys()) stop(paneId, why);
}

QJsonArray ProofAgain::save() const {
    QJsonArray out;
    for (const Sender& s : m_senders) {
        QJsonObject o{{QStringLiteral("paneId"), s.paneId},
                      {QStringLiteral("atMs"), s.atMs},
                      {QStringLiteral("root"), s.root},
                      {QStringLiteral("sandboxed"), s.sandboxed}};
        if (s.sandboxed) {
            o[QStringLiteral("sandboxRoot")] = s.sandboxRoot;
            o[QStringLiteral("sandboxArgs")] = QJsonArray::fromStringList(s.sandboxArgs);
        }
        out.append(o);
    }
    return out;
}

void ProofAgain::restore(const QJsonArray& saved) {
    for (const QJsonValue& v : saved) {
        const QJsonObject o = v.toObject();
        Sender s;
        s.paneId = o.value(QStringLiteral("paneId")).toString();
        s.atMs = qint64(o.value(QStringLiteral("atMs")).toInteger(0));
        s.root = o.value(QStringLiteral("root")).toString();
        // Without an answer it's taken as sandboxed, with nothing to run it in.
        s.sandboxed = o.value(QStringLiteral("sandboxed")).toBool(true);
        s.sandboxRoot = o.value(QStringLiteral("sandboxRoot")).toString();
        for (const QJsonValue& a : o.value(QStringLiteral("sandboxArgs")).toArray()) s.sandboxArgs << a.toString();
        if (!s.paneId.isEmpty() && s.atMs > 0 && m_senders.size() < kMaxSenders) m_senders << s;
    }
}
