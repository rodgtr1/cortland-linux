#include "verify.h"
#include "config.h"

#include <QCryptographicHash>
#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QJsonDocument>
#include <QJsonObject>
#include <QProcess>
#include <QProcessEnvironment>
#include <QRegularExpression>
#include <QSaveFile>
#include <QTimer>
#include <algorithm>
#include <csignal>
#include <unistd.h>

namespace verify {

// --- settings ------------------------------------------------------------------------

QList<Command> parseCommands(const QVariant& value) {
    QList<Command> out;
    QHash<QString, int> seen;
    for (const QVariant& entry : value.toList()) {
        Command c;
        if (entry.typeId() == QMetaType::QString) {
            c.command = entry.toString().trimmed();
            c.name = c.command.section(QRegularExpression(QStringLiteral("\\s+")), 0, 0);
        } else if (entry.typeId() == QMetaType::QVariantMap) {
            const QVariantMap m = entry.toMap();
            c.command = m.value(QStringLiteral("run")).toString().trimmed();
            c.name = m.value(QStringLiteral("name")).toString().trimmed();
            if (c.name.isEmpty()) c.name = c.command.section(QRegularExpression(QStringLiteral("\\s+")), 0, 0);
        }
        if (c.command.isEmpty()) continue;
        // A path as the first word names it by the file: ./scripts/check.sh is check.sh.
        if (c.name.contains('/')) c.name = c.name.section('/', -1);
        const int n = ++seen[c.name];
        if (n > 1) c.name += QStringLiteral(" %1").arg(n);
        out << c;
    }
    return out;
}

Settings settingsFrom(const QVariantMap& table) {
    Settings s;
    if (table.contains(QStringLiteral("commands"))) {
        s.hasCommands = true;
        s.commands = parseCommands(table.value(QStringLiteral("commands")));
    }
    bool ok = false;
    const int t = table.value(QStringLiteral("timeout_seconds")).toInt(&ok);
    if (ok && t > 0) s.timeoutSeconds = std::min(t, 24 * 3600);
    if (table.contains(QStringLiteral("auto_send"))) s.autoSend = table.value(QStringLiteral("auto_send")).toBool();
    const int rounds = table.value(QStringLiteral("max_auto_rounds")).toInt(&ok);
    if (ok && rounds >= 0) s.maxAutoRounds = std::min(rounds, 20);
    return s;
}

Settings merge(const Settings& global, const Settings& repo, const QVariantMap& repoTable) {
    Settings s = global;
    if (repo.hasCommands) {
        s.commands = repo.commands;
        s.hasCommands = true;
    }
    if (repoTable.contains(QStringLiteral("timeout_seconds"))) s.timeoutSeconds = repo.timeoutSeconds;
    if (repoTable.contains(QStringLiteral("auto_send"))) s.autoSend = repo.autoSend;
    if (repoTable.contains(QStringLiteral("max_auto_rounds"))) s.maxAutoRounds = repo.maxAutoRounds;
    return s;
}

QString repoFilePath(const QString& root) { return QDir(root).filePath(QStringLiteral(".cortland/verify.toml")); }

RepoFile parseRepoFile(const QByteArray& content) {
    RepoFile f;
    f.exists = true;
    f.content = content;
    f.hash = QString::fromLatin1(QCryptographicHash::hash(content, QCryptographicHash::Sha256).toHex());
    QVariantMap top;
    QString error;
    if (!Config::parse(content, top, error)) {
        f.error = error;
        return f;
    }
    f.table = top.value(QStringLiteral("verify")).typeId() == QMetaType::QVariantMap
                  ? top.value(QStringLiteral("verify")).toMap()
                  : top;
    f.settings = settingsFrom(f.table);
    return f;
}

RepoFile readRepoFile(const QString& root) {
    QFile file(repoFilePath(root));
    if (root.isEmpty() || !file.open(QIODevice::ReadOnly)) return {};
    // A verify.toml is a few lines; anything huge isn't one.
    return parseRepoFile(file.read(256 * 1024));
}

QString mainRepository(const QString& root) {
    const QString dotGit = QDir(root).filePath(QStringLiteral(".git"));
    const QFileInfo info(dotGit);
    if (!info.isFile()) return QDir::cleanPath(root);
    QFile f(dotGit);
    if (!f.open(QIODevice::ReadOnly)) return QDir::cleanPath(root);
    const QString line = QString::fromUtf8(f.readLine()).trimmed();
    if (!line.startsWith(QStringLiteral("gitdir:"))) return QDir::cleanPath(root);
    QString gitdir = line.mid(7).trimmed();
    if (QDir::isRelativePath(gitdir)) gitdir = QDir(root).filePath(gitdir);
    gitdir = QDir::cleanPath(gitdir);
    // <main>/.git/worktrees/<name>
    const int at = gitdir.lastIndexOf(QStringLiteral("/.git/worktrees/"));
    if (at < 0) return QDir::cleanPath(root);
    return gitdir.left(at);
}

// --- trust ---------------------------------------------------------------------------

TrustStore::TrustStore(const QString& path) : m_path(path.isEmpty() ? defaultPath() : path) {}

QString TrustStore::defaultPath() {
    const QString state = qEnvironmentVariable("XDG_STATE_HOME");
    const QString base = state.isEmpty() ? QDir::homePath() + QStringLiteral("/.local/state") : state;
    return base + QStringLiteral("/cortland/verify-trust.json");
}

QHash<QString, QString> TrustStore::load() const {
    QHash<QString, QString> out;
    QFile f(m_path);
    if (!f.open(QIODevice::ReadOnly)) return out;
    const QJsonObject o = QJsonDocument::fromJson(f.readAll()).object();
    for (auto it = o.begin(); it != o.end(); ++it) out.insert(it.key(), it.value().toString());
    return out;
}

bool TrustStore::isAllowed(const QString& repository, const QString& hash) const {
    if (repository.isEmpty() || hash.isEmpty()) return false;
    return load().value(QDir::cleanPath(repository)) == hash;
}

bool TrustStore::allow(const QString& repository, const QString& hash) {
    if (repository.isEmpty() || hash.isEmpty()) return false;
    QHash<QString, QString> all = load();
    all.insert(QDir::cleanPath(repository), hash);
    QJsonObject o;
    for (auto it = all.cbegin(); it != all.cend(); ++it) o.insert(it.key(), it.value());
    QDir().mkpath(QFileInfo(m_path).absolutePath());
    QSaveFile f(m_path);
    if (!f.open(QIODevice::WriteOnly)) return false;
    f.setPermissions(QFileDevice::ReadOwner | QFileDevice::WriteOwner);
    f.write(QJsonDocument(o).toJson(QJsonDocument::Indented));
    return f.commit();
}

// --- output --------------------------------------------------------------------------

QString stripAnsi(const QString& text) {
    // CSI (colours, cursor moves), OSC (titles, hyperlinks) ended by BEL or
    // ST, charset selection, other two-character escapes, then any control
    // character left but tab and newline.
    static const QRegularExpression csi(QStringLiteral("\x1b\\[[0-?]*[ -/]*[@-~]"));
    static const QRegularExpression osc(QStringLiteral("\x1b\\][^\x07\x1b]*(?:\x07|\x1b\\\\)?"));
    static const QRegularExpression charset(QStringLiteral("\x1b[()*+][0-9A-Za-z]"));
    static const QRegularExpression other(QStringLiteral("\x1b[@-Z\\\\-_=>78]?"));
    static const QRegularExpression controls(QStringLiteral("[\\x00-\\x08\\x0b\\x0c\\x0e-\\x1f\\x7f]"));
    QString s = text;
    s.remove(csi);
    s.remove(osc);
    s.remove(charset);
    s.remove(other);
    s.remove(controls);
    return s;
}

QString tidyOutput(const QByteArray& raw, int maxLines) {
    QString text = QString::fromUtf8(raw);
    text.replace(QStringLiteral("\r\n"), QStringLiteral("\n"));
    QStringList out;
    for (const QString& line : text.split('\n')) {
        QString kept = line;
        if (kept.contains('\r')) {
            // A progress line rewritten in place: what was last drawn.
            const QStringList parts = kept.split('\r');
            kept.clear();
            for (auto it = parts.crbegin(); it != parts.crend(); ++it)
                if (!stripAnsi(*it).trimmed().isEmpty()) {
                    kept = *it;
                    break;
                }
        }
        kept = stripAnsi(kept);
        while (kept.endsWith(' ') || kept.endsWith('\t')) kept.chop(1);
        out << kept;
    }
    while (!out.isEmpty() && out.last().isEmpty()) out.removeLast();
    while (!out.isEmpty() && out.first().isEmpty()) out.removeFirst();
    if (maxLines > 0 && out.size() > maxLines) out = out.mid(out.size() - maxLines);
    return out.join('\n');
}

QString stateName(State s) {
    switch (s) {
    case State::Queued: return QStringLiteral("queued");
    case State::Running: return QStringLiteral("running");
    case State::Passed: return QStringLiteral("passed");
    case State::Failed: return QStringLiteral("failed");
    case State::TimedOut: return QStringLiteral("timedOut");
    case State::Cancelled: return QStringLiteral("cancelled");
    }
    return {};
}

// --- prompts -------------------------------------------------------------------------

QString failurePrompt(const QList<CheckResult>& checks, int timeoutSeconds, int maxLines) {
    QList<const CheckResult*> failed;
    for (const CheckResult& c : checks)
        if (c.state == State::Failed || c.state == State::TimedOut) failed << &c;
    if (failed.isEmpty()) return {};
    const int each = std::max(1, maxLines / int(failed.size()));
    QStringList p;
    p << (failed.size() == 1 ? QStringLiteral("This project's check failed after your changes. Please fix it:")
                             : QStringLiteral("%1 of this project's checks failed after your changes. Please fix them:")
                                   .arg(failed.size()));
    for (const CheckResult* c : failed) {
        p << QString();
        const QString how = c->state == State::TimedOut
                                ? QStringLiteral("timed out after %1 s").arg(timeoutSeconds)
                                : QStringLiteral("exit code %1").arg(c->exitCode);
        p << QStringLiteral("%1: `%2` (%3)").arg(c->name, c->command, how);
        QStringList lines = c->outputTail.split('\n');
        if (c->outputTail.isEmpty()) lines.clear();
        const bool cut = lines.size() > each;
        if (cut) lines = lines.mid(lines.size() - each);
        if (lines.isEmpty()) {
            p << QStringLiteral("(no output)");
            continue;
        }
        p << (cut ? QStringLiteral("Last %1 lines of its output:").arg(each) : QStringLiteral("Its output:"));
        p << QStringLiteral("```");
        p << lines;
        p << QStringLiteral("```");
    }
    p << QString();
    p << QStringLiteral("Run the failing commands yourself to check your fix.");
    return p.join('\n');
}

bool shouldAutoSend(const Settings& s, int roundsSoFar) { return s.autoSend && roundsSoFar < s.maxAutoRounds; }

// --- sandbox -------------------------------------------------------------------------

QStringList sandboxedArgs(const QStringList& paneArgs, const QString& sandboxRoot, const QString& root,
                          const QString& command, QString* error) {
    auto fail = [&](const QString& why) {
        if (error) *error = why;
        return QStringList{};
    };
    const QString ws = QDir::cleanPath(sandboxRoot);
    const QString r = QDir::cleanPath(root);
    if (sandboxRoot.isEmpty())
        return fail(QStringLiteral("its sandbox has no workspace mounted"));
    if (!(r == ws || r.startsWith(ws + '/')))
        return fail(QStringLiteral("this repository isn't its sandbox's workspace"));
    const qsizetype end = paneArgs.indexOf(QStringLiteral("--"));
    if (end < 0) return fail(QStringLiteral("its sandbox arguments are unreadable"));
    QStringList out = paneArgs.mid(0, end);
    bool chdir = false;
    for (qsizetype i = 0; i + 1 < out.size(); ++i) {
        if (out[i] == QLatin1String("--chdir")) {
            out[i + 1] = r;
            chdir = true;
            ++i;
        }
    }
    if (!chdir) out << QStringLiteral("--chdir") << r;
    out << QStringLiteral("--") << QStringLiteral("sh") << QStringLiteral("-c") << command;
    if (error) error->clear();
    return out;
}

QVariantMap toVariant(const CheckResult& c) {
    return {{QStringLiteral("name"), c.name},
            {QStringLiteral("command"), c.command},
            {QStringLiteral("state"), stateName(c.state)},
            {QStringLiteral("exitCode"), c.exitCode},
            {QStringLiteral("durationMs"), c.durationMs},
            {QStringLiteral("outputTail"), c.outputTail}};
}

} // namespace verify

// --- VerifyModel -------------------------------------------------------------------------

using namespace verify;

struct VerifyModel::Run {
    QList<Command> commands;
    QString program;           // sh, or bwrap
    QStringList sandboxArgs;   // the pane's, when sandboxed
    QString sandboxRoot;
    int index = -1;
    int seq = 0;
    bool timedOut = false;
    QPointer<QProcess> process;
    QTimer* timer = nullptr;
    QElapsedTimer clock;
    QByteArray output;

    ~Run() {
        delete timer;
        stop();
    }
    void stop() {
        if (!process) return;
        QProcess* p = process;
        process = nullptr;
        QObject::disconnect(p, nullptr, nullptr, nullptr);
        const qint64 pid = p->processId();
        if (pid > 0) ::kill(-pid_t(pid), SIGKILL);
        if (p->state() != QProcess::NotRunning) p->kill();
        QObject::connect(p, &QProcess::finished, p, &QObject::deleteLater);
        if (p->state() == QProcess::NotRunning) p->deleteLater();
    }
};

VerifyModel::VerifyModel(QObject* parent, const QString& trustPath)
    : QObject(parent), m_trust(std::make_unique<TrustStore>(trustPath)) {}

VerifyModel::~VerifyModel() {
    for (Root* r : std::as_const(m_roots)) delete r;
}

void VerifyModel::bump() {
    ++m_revision;
    emit changed();
}

QVariantMap VerifyModel::failedPanes() const {
    QVariantMap out;
    for (const QString& p : m_failedPanes) out.insert(p, true);
    return out;
}

bool VerifyModel::isRunning(const QString& root) const {
    const Root* r = m_roots.value(QDir::cleanPath(root));
    return r && r->run;
}

std::optional<VerifyModel::PaneInfo> VerifyModel::paneInfo(const QString& paneId) const {
    if (paneId.isEmpty() || !m_env.panes) return std::nullopt;
    for (const PaneInfo& p : m_env.panes())
        if (p.id == paneId) return p;
    return std::nullopt;
}

VerifyModel::Root& VerifyModel::load(const QString& rootIn) {
    const QString root = QDir::cleanPath(rootIn);
    Root*& slot = m_roots[root];
    if (!slot) {
        slot = new Root;
        slot->root = root;
        slot->repository = mainRepository(root);
    }
    Root& r = *slot;
    if (r.run) return r;  // settings stay as the run started with them

    r.reason.clear();
    r.fromFile = false;
    r.fileHash.clear();
    r.fileCommands.clear();
    if (m_env.isRemote && m_env.isRemote()) {
        r.status = "off";
        r.settings = {};
        return r;
    }
    const Settings global = settingsFrom(m_env.globalTable ? m_env.globalTable() : QVariantMap{});
    const RepoFile file = readRepoFile(root);
    r.settings = global;
    QString status;
    if (file.exists) {
        r.fileHash = file.hash;
        if (!file.error.isEmpty()) {
            status = "error";
            r.reason = tr(".cortland/verify.toml: %1").arg(file.error);
            r.settings = {};
        } else if (file.settings.hasCommands && !file.settings.commands.isEmpty()) {
            r.fromFile = true;
            for (const Command& c : file.settings.commands) r.fileCommands << c.command;
            if (m_trust->isAllowed(r.repository, file.hash)) {
                r.settings = merge(global, file.settings, file.table);
            } else {
                status = r.declinedHash == file.hash ? "declined" : "untrusted";
                r.settings = {};
            }
        } else {
            // No commands of its own (or an explicit empty list): nothing in
            // it runs anything, so it applies without asking.
            r.settings = merge(global, file.settings, file.table);
        }
    }
    if (status.isEmpty()) status = r.settings.commands.isEmpty() ? "off" : r.checks.isEmpty() ? "idle" : "done";
    r.status = status;
    return r;
}

void VerifyModel::refresh(const QString& root) {
    if (root.isEmpty()) return;
    load(root);
    bump();
}

void VerifyModel::reloadAll() {
    for (Root* r : std::as_const(m_roots)) load(r->root);
    bump();
}

QVariantMap VerifyModel::stateFor(const QString& root) {
    if (root.isEmpty()) return {{QStringLiteral("status"), QStringLiteral("off")}};
    const QString key = QDir::cleanPath(root);
    if (!m_roots.contains(key)) load(key);
    return stateOf(*m_roots.value(key));
}

QVariantMap VerifyModel::stateOf(const Root& r) const {
    QVariantList checks;
    int passed = 0, failed = 0;
    for (const CheckResult& c : r.checks) {
        checks << toVariant(c);
        if (c.state == State::Passed) ++passed;
        if (c.state == State::Failed || c.state == State::TimedOut) ++failed;
    }
    QString trigger = r.trigger == Trigger::Turn ? "turn" : r.trigger == Trigger::Control ? "control" : "manual";
    return {{QStringLiteral("root"), r.root},
            {QStringLiteral("status"), r.run ? QStringLiteral("running") : r.status},
            {QStringLiteral("reason"), r.reason},
            {QStringLiteral("commands"), r.fileCommands},
            {QStringLiteral("file"), repoFilePath(r.root)},
            {QStringLiteral("checks"), checks},
            {QStringLiteral("running"), bool(r.run)},
            {QStringLiteral("stale"), !r.run && r.ranSeq >= 0 && r.ranSeq < r.changeSeq},
            {QStringLiteral("passed"), passed},
            {QStringLiteral("failed"), failed},
            {QStringLiteral("timeoutSeconds"), r.checksTimeout},
            {QStringLiteral("pane"), r.pane},
            {QStringLiteral("note"), r.note},
            {QStringLiteral("trigger"), trigger}};
}

void VerifyModel::turnFinished(const QString& paneId, const QString& rootIn) {
    if (rootIn.isEmpty()) return;
    if (m_env.isRemote && m_env.isRemote()) return;
    const QString root = QDir::cleanPath(rootIn);
    // A run in progress tests code this turn has changed: start over.
    if (Root* existing = m_roots.value(root); existing && existing->run) cancel(*existing);
    Root& r = load(root);
    ++r.changeSeq;
    r.pane = paneId;
    if (r.status == "idle" || r.status == "done") start(r, paneId, Trigger::Turn);
    if (!r.run) failWaiters(r);
    bump();
}

void VerifyModel::failWaiters(Root& r) {
    const auto waiters = std::exchange(r.waiters, {});
    const QString why = r.reason.isEmpty() ? tr("The checks stopped before finishing (status: %1)").arg(r.status)
                                           : r.reason;
    for (const auto& w : waiters) w({{QStringLiteral("ok"), false}, {QStringLiteral("error"), why}});
}

bool VerifyModel::run(const QString& rootIn) {
    if (rootIn.isEmpty()) return false;
    const QString root = QDir::cleanPath(rootIn);
    if (Root* existing = m_roots.value(root); existing && existing->run) cancel(*existing);
    Root& r = load(root);
    bool started = false;
    if (r.status == "idle" || r.status == "done") started = start(r, r.pane, Trigger::Manual);
    if (!r.run) failWaiters(r);
    bump();
    return started;
}

void VerifyModel::allow(const QString& rootIn) {
    const QString root = QDir::cleanPath(rootIn);
    Root* r = m_roots.value(root);
    if (!r || r->run || (r->status != "untrusted" && r->status != "declined")) return;
    const QString shown = r->fileHash;
    // Allow exactly what the prompt showed: re-read, and if the file has
    // changed since, ask about the new content instead.
    const RepoFile now = readRepoFile(root);
    if (now.hash != shown) {
        load(root);
        bump();
        return;
    }
    m_trust->allow(r->repository, shown);
    r->declinedHash.clear();
    load(root);
    // The turn that asked is still waiting for its checks.
    if (r->status == "idle" || r->status == "done") start(*r, r->pane, r->changeSeq > 0 ? Trigger::Turn : Trigger::Manual);
    bump();
}

void VerifyModel::notNow(const QString& rootIn) {
    Root* r = m_roots.value(QDir::cleanPath(rootIn));
    if (!r || r->status != "untrusted") return;
    r->declinedHash = r->fileHash;
    r->status = "declined";
    bump();
}

void VerifyModel::reconsider(const QString& rootIn) {
    Root* r = m_roots.value(QDir::cleanPath(rootIn));
    if (!r) return;
    r->declinedHash.clear();
    load(r->root);
    bump();
}

void VerifyModel::clearNote(const QString& rootIn) {
    Root* r = m_roots.value(QDir::cleanPath(rootIn));
    if (!r || r->note.isEmpty()) return;
    r->note.clear();
    bump();
}

bool VerifyModel::start(Root& r, const QString& paneId, Trigger trigger, QString* error) {
    auto unavailable = [&](const QString& why) {
        r.status = "unavailable";
        r.reason = why;
        if (error) *error = why;
        return false;
    };
    if (r.settings.commands.isEmpty()) return false;

    // Code a sandboxed agent wrote runs in its sandbox: the turn's pane when
    // it is sandboxed, else any sandboxed pane in this checkout.
    std::optional<PaneInfo> sandbox;
    const QList<PaneInfo> panes = m_env.panes ? m_env.panes() : QList<PaneInfo>{};
    for (const PaneInfo& p : panes)
        if (p.id == paneId && p.sandboxed) sandbox = p;
    if (!sandbox)
        for (const PaneInfo& p : panes)
            if (p.sandboxed && (QDir::cleanPath(p.root) == r.root || QDir::cleanPath(p.sandboxRoot) == r.root)) {
                sandbox = p;
                break;
            }

    auto run = std::make_unique<Run>();
    run->commands = r.settings.commands;
    run->seq = r.changeSeq;
    run->program = QStringLiteral("sh");
    if (sandbox) {
        const QString bwrap = m_env.bwrapPath ? m_env.bwrapPath() : QString();
        if (bwrap.isEmpty())
            return unavailable(tr("Checks don't run for a sandboxed agent without bubblewrap installed."));
        QString why;
        if (sandboxedArgs(sandbox->sandboxArgs, sandbox->sandboxRoot, r.root, QStringLiteral("true"), &why).isEmpty())
            return unavailable(tr("Checks don't run here: a sandboxed agent works in this repository, and %1.").arg(why));
        run->program = bwrap;
        run->sandboxArgs = sandbox->sandboxArgs;
        run->sandboxRoot = sandbox->sandboxRoot;
    }

    r.reason.clear();
    r.trigger = trigger;
    r.pane = paneId.isEmpty() ? r.pane : paneId;
    r.checksTimeout = r.settings.timeoutSeconds;
    r.checks.clear();
    for (const Command& c : run->commands) r.checks << CheckResult{c.name, c.command, State::Queued, -1, 0, {}};
    r.run = std::move(run);
    r.status = "running";
    const QString root = r.root;
    QTimer::singleShot(0, this, [this, root] { startNext(root); });
    return true;
}

void VerifyModel::cancel(Root& r) {
    if (!r.run) return;
    r.run.reset();
    for (CheckResult& c : r.checks)
        if (c.state == State::Queued || c.state == State::Running) c.state = State::Cancelled;
    r.status = r.checks.isEmpty() ? "idle" : "done";
}

void VerifyModel::startNext(const QString& root) {
    Root* r = m_roots.value(root);
    if (!r || !r->run) return;
    Run* run = r->run.get();
    if (run->process) return;  // already started (a duplicate singleShot)
    const int index = run->index + 1;
    if (index >= run->commands.size()) {
        complete(*r);
        return;
    }
    run->index = index;
    run->timedOut = false;
    run->output.clear();
    r->checks[index].state = State::Running;

    auto* p = new QProcess;
    run->process = p;
    p->setWorkingDirectory(root);
    p->setProcessChannelMode(QProcess::MergedChannels);
    p->setStandardInputFile(QProcess::nullDevice());
    QProcessEnvironment env = QProcessEnvironment::systemEnvironment();
    env.insert(QStringLiteral("NO_COLOR"), QStringLiteral("1"));
    env.insert(QStringLiteral("CORTLAND_VERIFY"), QStringLiteral("1"));
    p->setProcessEnvironment(env);
    // Its own process group, so a timeout or a restart stops what it started too.
    p->setChildProcessModifier([] { ::setpgid(0, 0); });
    const QString command = run->commands[index].command;
    QStringList args;
    if (run->sandboxArgs.isEmpty()) args = {QStringLiteral("-c"), command};
    else args = sandboxedArgs(run->sandboxArgs, run->sandboxRoot, root, command);

    connect(p, &QProcess::readyRead, this, [run, p] {
        if (run->process != p) return;
        run->output += p->readAll();
        if (run->output.size() > kMaxOutputBytes) run->output = run->output.right(kMaxOutputBytes);
    });
    connect(p, &QProcess::finished, this, [this, root, run, p, index](int code, QProcess::ExitStatus status) {
        Root* r = m_roots.value(root);
        if (!r || r->run.get() != run || run->process != p) return;
        run->output += p->readAll();
        const State s = run->timedOut ? State::TimedOut
                        : status == QProcess::NormalExit && code == 0 ? State::Passed
                                                                      : State::Failed;
        finishCommand(root, index, s, status == QProcess::NormalExit ? code : -1);
    });
    connect(p, &QProcess::errorOccurred, this, [this, root, run, p, index](QProcess::ProcessError e) {
        if (e != QProcess::FailedToStart) return;
        Root* r = m_roots.value(root);
        if (!r || r->run.get() != run || run->process != p) return;
        run->output += tr("Couldn't start: %1").arg(p->errorString()).toUtf8();
        finishCommand(root, index, State::Failed, -1);
    });

    delete run->timer;
    run->timer = new QTimer;
    run->timer->setSingleShot(true);
    connect(run->timer, &QTimer::timeout, this, [run, p] {
        if (run->process != p) return;
        run->timedOut = true;
        const qint64 pid = p->processId();
        if (pid > 0) ::kill(-pid_t(pid), SIGKILL);
        p->kill();
    });
    run->clock.start();
    p->start(run->program, args);
    run->timer->start(r->settings.timeoutSeconds * 1000);
    bump();
}

void VerifyModel::finishCommand(const QString& root, int index, State state, int exitCode) {
    Root* r = m_roots.value(root);
    if (!r || !r->run) return;
    Run* run = r->run.get();
    if (run->timer) run->timer->stop();
    CheckResult& c = r->checks[index];
    c.state = state;
    c.exitCode = exitCode;
    c.durationMs = run->clock.elapsed();
    c.outputTail = tidyOutput(run->output, kTailLines);
    // Kill whatever it left behind in its group, then let the process go.
    if (QProcess* p = run->process) {
        run->process = nullptr;
        const qint64 pid = p->processId();
        if (pid > 0) ::kill(-pid_t(pid), SIGKILL);
        QObject::disconnect(p, nullptr, this, nullptr);
        p->deleteLater();
    }
    bump();
    QTimer::singleShot(0, this, [this, root] { startNext(root); });
}

void VerifyModel::complete(Root& r) {
    const int seq = r.run ? r.run->seq : r.changeSeq;
    r.run.reset();
    r.ranSeq = seq;
    r.status = "done";
    int failed = 0;
    for (const CheckResult& c : r.checks)
        if (c.state == State::Failed || c.state == State::TimedOut) ++failed;
    if (!r.pane.isEmpty()) {
        if (failed > 0) m_failedPanes.insert(r.pane);
        else m_failedPanes.remove(r.pane);
    }
    if (failed == 0) {
        if (!r.pane.isEmpty()) m_autoRounds.remove(r.pane);
        r.note.clear();
    } else if (r.trigger == Trigger::Turn && !r.pane.isEmpty() && r.settings.autoSend) {
        const int rounds = m_autoRounds.value(r.pane);
        if (shouldAutoSend(r.settings, rounds)) {
            m_autoRounds[r.pane] = rounds + 1;
            deliver(r, true);
        } else {
            r.note = tr("Checks failed again after %n automatic round(s); send them yourself when you're ready.", "",
                        r.settings.maxAutoRounds);
        }
    }
    const QVariantMap state = stateOf(r);
    const auto waiters = std::exchange(r.waiters, {});
    for (const auto& w : waiters) {
        QVariantMap m = state;
        m.insert(QStringLiteral("ok"), true);
        w(m);
    }
    bump();
    emit finished(r.root, state);
}

QString VerifyModel::deliver(Root& r, bool automatic) {
    const QString text = failurePrompt(r.checks, r.checksTimeout);
    if (text.isEmpty()) return {};
    // The agent whose turn it was, else any agent in this checkout.
    const QList<PaneInfo> panes = m_env.panes ? m_env.panes() : QList<PaneInfo>{};
    QList<PaneInfo> targets;
    for (const PaneInfo& p : panes)
        if (p.id == r.pane && p.runsAgent) targets << p;
    for (const PaneInfo& p : panes)
        if (p.id != r.pane && p.runsAgent && QDir::cleanPath(p.root) == r.root) targets << p;
    for (const PaneInfo& p : targets) {
        if (m_env.sendToAgent && m_env.sendToAgent(p.id, text)) {
            const QString who = p.label.isEmpty() ? tr("the agent") : p.label;
            r.note = automatic ? tr("Sent the failures to %1 automatically (round %2 of %3).")
                                     .arg(who)
                                     .arg(m_autoRounds.value(r.pane))
                                     .arg(r.settings.maxAutoRounds)
                               : tr("Sent the failures to %1.").arg(who);
            emit handedOff(r.root, r.note);
            return p.id;
        }
    }
    if (automatic) {
        r.note = tr("Checks failed, and no agent is running here to send them to.");
    } else {
        if (m_env.copyToClipboard) m_env.copyToClipboard(text);
        r.note = tr("No agent is running in this repository, so the failures were copied to the clipboard.");
    }
    emit handedOff(r.root, r.note);
    return {};
}

void VerifyModel::sendFailures(const QString& rootIn) {
    Root* r = m_roots.value(QDir::cleanPath(rootIn));
    if (!r || r->run) return;
    deliver(*r, false);
    bump();
}

void VerifyModel::runForPane(const QString& paneId, bool wait, std::function<void(const QVariantMap&)> done) {
    auto fail = [&](const QString& why) { done({{QStringLiteral("ok"), false}, {QStringLiteral("error"), why}}); };
    if (m_env.isRemote && m_env.isRemote()) return fail(tr("Checks don't run in a remote window"));
    const std::optional<PaneInfo> info = paneInfo(paneId);
    if (!info) return fail(tr("Terminal pane not found"));
    if (info->root.isEmpty()) return fail(tr("That pane isn't in a git repository"));
    const QString root = QDir::cleanPath(info->root);
    Root* existing = m_roots.value(root);
    if (!existing || !existing->run) {
        Root& r = load(root);
        if (r.status == "untrusted" || r.status == "declined")
            return fail(tr("This repository's .cortland/verify.toml hasn't been allowed yet: allow it in the "
                           "changes pane first"));
        if (r.status == "error") return fail(r.reason);
        if (r.status == "off")
            return fail(tr("No checks for this repository: set [verify] commands in config.toml or the repository's "
                           ".cortland/verify.toml"));
        QString error;
        if (!start(r, paneId, Trigger::Control, &error)) {
            bump();
            return fail(error.isEmpty() ? tr("The checks couldn't start") : error);
        }
        bump();
    }
    Root& r = *m_roots.value(root);
    if (!wait) {
        done({{QStringLiteral("ok"), true}, {QStringLiteral("root"), root}, {QStringLiteral("status"), "running"}});
        return;
    }
    r.waiters << std::move(done);
}
