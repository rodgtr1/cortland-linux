#include "agentstate.h"

#include "streamscanner.h"

#include <QRegularExpression>
#include <QStringList>

namespace {

// From the Mac app. "esc to cancel" is left out on purpose: it is in the
// ordinary running-spinner footer too.
const QStringList kPromptMarkers = {
    "do you want to proceed?",
    "do you want to continue?",
    "don't ask again",
    "allow command?",
    "press enter to confirm or esc to cancel",
    "enter to submit answer",
    "enter to submit all",
    // Claude's folder-trust prompt, new and old wording. It comes before any
    // hook starts, so only the text shows a worker waiting there.
    "is this a project you created or one you trust?",
    "do you trust the files in this folder?",
    // agy's, likewise.
    "do you trust the contents of this project?",
    // Grok's, likewise.
    "do you trust the contents of this directory?",
};

const QStringList kTrustMarkers = {
    "is this a project you created or one you trust?",
    "do you trust the files in this folder?",
    "do you trust the contents of this project?",
    "do you trust the contents of this directory?",
};

// agy's menus (a permission, a question), by their layout: the question's
// wording differs with what it asks for.
const QString kAgyMenu = QStringLiteral("agy menu");

// Grok's permission prompt, by its layout too. It only says that a prompt is
// open: Grok's hooks report the state.
const QString kGrokPrompt = QStringLiteral("grok prompt");

// Claude draws some prompts with cursor moves between the words, not spaces,
// so once escapes are gone the words run together: compare without spaces.
QString squash(const QString& s) {
    QString out;
    out.reserve(s.size());
    for (const QChar c : s)
        if (!c.isSpace()) out += c;
    return out;
}

bool containsLoose(const QString& squashedHay, const QString& marker) { return squashedHay.contains(squash(marker)); }

// Enter, or a single menu digit: what answers a prompt. Arrow keys only move
// within it.
bool isAnswerKey(const QByteArray& bytes) {
    if (bytes.isEmpty()) return false;
    const char last = bytes.back();
    const bool digit = bytes.size() == 1 && last >= '1' && last <= '9';
    return last == '\r' || last == '\n' || digit;
}

// Grok's folder-trust question also takes a bare y ("Yes, proceed   y").
bool isGrokTrustPrompt(const QString& lowered) {
    const QString hay = squash(lowered);
    return containsLoose(hay, "do you trust the contents of this directory?") && containsLoose(hay, "yes, proceed");
}

// A marker must start a line once leading spaces and box borders are
// removed, so a file or diff that merely contains the phrase doesn't count.
QString stripChrome(const QString& line) {
    static const QString chrome = QStringLiteral(" \t│┃║▌▏▎▍");
    int i = 0;
    while (i < line.size() && chrome.contains(line[i])) ++i;
    return line.mid(i);
}

// Grok 1.0.116's: choices in a block with a bar down its left, and below it,
// last on the screen, the keys that pick one ("2/3:select"). An idle Grok ends
// with another footer, and so does one whose answer quotes a prompt.
bool isGrokPrompt(const QStringList& lines) {
    static const QRegularExpression footer(QStringLiteral("^\\s*\\d+/\\d+:select(?:\\s|│|$)"));
    static const QRegularExpression choice(QStringLiteral("^\\s*┃\\s*(?:\\d+\\s*)?\\([●○]\\)"));
    qsizetype i = lines.size() - 1;
    while (i >= 0 && lines[i].trimmed().isEmpty()) --i;
    if (i < 1 || !footer.match(lines[i]).hasMatch()) return false;
    for (--i; i >= 0 && lines[i].trimmed().startsWith(QChar(0x2503)); --i)
        if (choice.match(lines[i]).hasMatch()) return true;
    // Only the screen's last lines are read: in a narrow pane one choice can
    // wrap over all of them.
    return i < 0;
}

bool workingCue(const QString& lower) {
    if (lower.contains("esc to interrupt")) return true;
    for (const char* cue : {"running", "thinking", "working", "generating"}) {
        const QString c = QString::fromLatin1(cue);
        if (lower.contains(c + "...") || lower.contains(c + QChar(0x2026))) return true;
    }
    return false;
}

} // namespace

AgentStateDetector::AgentStateDetector(QObject* parent) : QObject(parent) {
    // Without hooks, 2.5 s of quiet after working means the agent finished.
    m_quiet.setSingleShot(true);
    m_quiet.setInterval(2500);
    connect(&m_quiet, &QTimer::timeout, this, [this] {
        if (!m_explicit && m_state == Working) apply(Done, false);
    });
    m_gatedPoll.setInterval(1500);
    connect(&m_gatedPoll, &QTimer::timeout, this, &AgentStateDetector::pollGated);
}

QString AgentStateDetector::name(State s) {
    switch (s) {
    case Working: return QStringLiteral("working");
    case Ready: return QStringLiteral("ready");
    case Done: return QStringLiteral("done");
    default: return QStringLiteral("idle");
    }
}

bool AgentStateDetector::stateFromName(const QString& raw, State& out) {
    if (raw == QLatin1String("working")) {
        out = Working;
        return true;
    }
    if (raw == QLatin1String("ready")) {
        out = Ready;
        return true;
    }
    if (raw == QLatin1String("done")) {
        out = Done;
        return true;
    }
    if (raw == QLatin1String("idle")) {
        out = Idle;
        return true;
    }
    return false;
}

bool AgentStateDetector::stateForToken(const QString& raw, State& out) {
    const QString t = raw.trimmed().toLower();
    if (t == "busy" || t == "working" || t == "running" || t == "gated") out = Working;
    else if (t == "ready" || t == "prompt" || t == "waiting" || t == "needs-user" || t == "needs_user") out = Ready;
    else if (t == "done" || t == "finished" || t == "complete") out = Done;
    else if (t == "idle" || t == "clear" || t == "reset") out = Idle;
    else return false;
    return true;
}

bool AgentStateDetector::isGated(const QString& token) { return token.trimmed().toLower() == "gated"; }

QSet<QString> AgentStateDetector::promptMarkers(const QString& lowered, bool lineAnchored) {
    QSet<QString> out;
    if (!lineAnchored) {
        const QString hay = squash(lowered);
        for (const QString& m : kPromptMarkers)
            if (containsLoose(hay, m)) out.insert(m);
        if (containsLoose(hay, "do you want to") && containsLoose(hay, "1. yes")) out.insert("do you want to");
        return out;
    }
    QStringList lines = lowered.split('\n');
    if (isGrokPrompt(lines)) out.insert(kGrokPrompt);
    for (QString& l : lines) l = squash(stripChrome(l));
    auto anyStarts = [&](const QString& m) {
        const QString sm = squash(m);
        for (const QString& l : lines)
            if (l.startsWith(sm)) return true;
        return false;
    };
    for (const QString& m : kPromptMarkers)
        if (anyStarts(m)) out.insert(m);
    if (anyStarts("do you want to") && anyStarts("1. yes")) out.insert("do you want to");
    // Its key hints, its footer, and a first choice, selected or not.
    if (anyStarts(QStringLiteral("↑/↓ navigate")) && anyStarts("esc to cancel") && (anyStarts("1. ") || anyStarts("> 1. ")))
        out.insert(kAgyMenu);
    return out;
}

QSet<QString> AgentStateDetector::staleMarkers() const {
    if (!m_readScreen) return {};
    // agy redraws its menu away once it's answered: one on screen is open.
    return promptMarkers(m_readScreen().toLower(), true) - QSet<QString>{kAgyMenu};
}

bool AgentStateDetector::agyMenuOpen() const {
    return m_readScreen && promptMarkers(m_readScreen().toLower(), true).contains(kAgyMenu);
}

void AgentStateDetector::restoreState(State s, const QDateTime& changedAt, bool authoritative) {
    m_quiet.stop();
    m_gatedPoll.stop();
    m_gated = false;
    m_explicit = authoritative;
    const bool changed = (s != m_state);
    if (changed) ++m_changes;
    m_state = s;
    if (changedAt.isValid()) m_changedAt = changedAt;
    if (changed) emit stateChanged(s);
}

void AgentStateDetector::apply(State s, bool authoritative) {
    if (authoritative) m_explicit = true;
    if (s == m_state) return;
    m_state = s;
    ++m_changes;
    m_changedAt = QDateTime::currentDateTimeUtc();
    emit stateChanged(s);
}

void AgentStateDetector::reset() {
    m_explicit = false;
    m_promptReady = false;
    m_promptTakesY = false;
    m_promptTail.clear();
    m_gatedPoll.stop();
    m_gated = false;
    m_quiet.stop();
    m_recent.clear();
    m_suppressed.clear();
    apply(Idle, false);
}

bool AgentStateDetector::isTrustPrompt(const QString& lowered) {
    const QString hay = squash(lowered);
    for (const QString& m : kTrustMarkers)
        if (containsLoose(hay, m)) return true;
    return false;
}

void AgentStateDetector::watchPromptBeforeHooks(const QByteArray& raw) {
    if (m_explicit || raw.isEmpty() || m_state == Ready) return;
    // Raw bytes, so an escape sequence or a character split between reads
    // is whole when the tail is read.
    m_promptTail += raw;
    if (m_promptTail.size() > 4096) m_promptTail = m_promptTail.right(4096);
    const QString text = StreamScanner::transcript(QString::fromUtf8(m_promptTail)).toLower();
    if (promptMarkers(text, false).isEmpty()) return;
    m_promptReady = true;
    m_promptTakesY = isGrokTrustPrompt(text);
    apply(Ready, false);
}

bool AgentStateDetector::handleToken(const QString& token) {
    State s;
    if (!stateForToken(token, s)) return false;
    // Hooks run now: the watch for a prompt before them is over for good.
    m_promptReady = false;
    m_promptTail.clear();
    const State before = m_state;
    m_quiet.stop();
    // agy runs several tools at once: one of them starting or ending says
    // nothing about the menu another has open. An answer (handleInput) has
    // moved it on from ready already.
    if (s == Working && before == Ready && m_explicit && agyMenuOpen()) return true;
    if (isGated(token)) {
        // A machine reviewer has the question. Stay working, but watch the
        // screen: if the reviewer hands it to the person, a prompt appears.
        // Markers already on screen (an old prompt) don't count.
        m_suppressed = staleMarkers();
        m_gated = true;
        m_gatedPoll.start();
    } else if (s != before) {
        m_gated = false;
        m_gatedPoll.stop();
    }
    apply(s, true);
    return true;
}

void AgentStateDetector::pollGated() {
    if (!m_readScreen || m_state != Working) return;
    const QSet<QString> markers = promptMarkers(m_readScreen().toLower(), true) - m_suppressed - QSet<QString>{kGrokPrompt};
    if (!markers.isEmpty()) {
        m_gatedPoll.stop();
        apply(Ready, true);
    }
}

void AgentStateDetector::handleOutput(const QString& text) {
    if (m_explicit || text.isEmpty()) return;
    m_recent += text.toLower();
    if (m_recent.size() > 8000) m_recent = m_recent.right(4000);
    if (!(promptMarkers(m_recent, false) - m_suppressed).isEmpty()) {
        m_quiet.stop();
        // The trust prompt comes before the hooks: answered, it is idle again.
        if (isTrustPrompt(m_recent)) m_promptReady = true;
        m_promptTakesY = isGrokTrustPrompt(m_recent);
        apply(Ready, false);
        return;
    }
    if (workingCue(text.toLower())) {
        apply(Working, false);
        m_quiet.start();
    } else if (m_state == Working) {
        m_quiet.start();
    }
}

void AgentStateDetector::handleInput(const QByteArray& bytes) {
    if (bytes.isEmpty()) return;
    if (m_explicit) {
        // No hook fires when a permission prompt is answered, so an answer
        // (Enter, or a single menu digit) is what moves ready to working.
        if (m_state == Ready && isAnswerKey(bytes)) {
            // One tool can ask more than once: keep watching for the next.
            if (m_gated) {
                m_suppressed = staleMarkers();
                m_gatedPoll.start();
            }
            apply(Working, true);
        }
        return;
    }
    // A prompt on screen with no hook to say so: only an answer moves on
    // from it (an arrow key choosing a line doesn't), or mail held for it
    // would go into the still-open prompt.
    const bool saidYes = m_promptReady && m_promptTakesY && bytes.toLower() == "y";
    if (m_state == Ready && !isAnswerKey(bytes) && !saidYes) return;
    if (m_promptReady) {
        // Answered a prompt from before the hooks (the folder-trust one):
        // back to idle until they report.
        m_promptReady = false;
        m_promptTakesY = false;
        m_promptTail.clear();
        m_suppressed = promptMarkers(m_recent, false);
        m_recent.clear();
        apply(Idle, false);
        return;
    }
    if (m_state == Ready || m_state == Done) {
        // The prompt that was answered is still in the recent text; ignore it
        // until something new arrives.
        m_suppressed = promptMarkers(m_recent, false);
        m_recent.clear();
        apply(Working, false);
        m_quiet.start();
    }
}

void AgentStateDetector::commandFinished() { reset(); }

void AgentStateDetector::processExited(bool worker) {
    if (worker) {
        m_promptReady = false;
        m_gatedPoll.stop();
        m_quiet.stop();
        apply(Done, m_explicit);
    } else {
        reset();
    }
}

void AgentStateDetector::approvalParked(bool parked) {
    // The turn may be over before its card is gone: Grok's hook for Ctrl+C can
    // report done before the gate it stops hangs up. No report would follow to
    // put a pane made busy here right again.
    if (!parked && (m_state == Done || m_state == Idle)) return;
    apply(parked ? Ready : Working, true);
}
