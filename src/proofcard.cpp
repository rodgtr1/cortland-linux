#include "proofcard.h"

#include <QCoreApplication>
#include <QJsonDocument>
#include <QLocalSocket>
#include <QLocale>
#include <QPointer>
#include <QTimer>
#include <QUrl>

#include <algorithm>
#include <memory>
#include <utility>

namespace proofcard {

namespace {
QString tr(const char* text) { return QCoreApplication::translate("ProofCard", text); }
QString capitalized(QString s) {
    if (!s.isEmpty()) s[0] = s[0].toUpper();
    return s;
}
}  // namespace

Tally tally(const proof::Proof& p) {
    Tally t;
    for (const proof::Part& part : p.parts) {
        ++t.total;
        switch (proof::evidence(part)) {
        case proof::Evidence::Verified: ++t.verified; break;
        case proof::Evidence::Observed: ++t.observed; break;
        case proof::Evidence::Reported: ++t.reported; break;
        case proof::Evidence::Unverified: ++t.unverified; break;
        case proof::Evidence::Failed: ++t.failed; break;
        case proof::Evidence::Blocked: ++t.blocked; break;
        case proof::Evidence::Pending: ++t.pending; break;
        }
    }
    return t;
}

Coverage coverage(const proof::Proof& p) {
    Coverage c;
    if (p.asked.isEmpty()) return c;
    c.known = true;
    c.asked = int(p.asked.size());
    for (const QList<int>& by : proof::coverage(p.asked, p.parts))
        if (by.isEmpty()) ++c.missing;
    return c;
}

Verdict verdict(const Checks& c, const Risk& risk, const Tally& t, const Coverage& cover, bool proofSent) {
    QStringList clauses;
    const QString& s = c.state;
    const bool checksFailed = s == QLatin1String("failed") || s == QLatin1String("fixing");
    if (s == QLatin1String("passed")) {
        clauses << (c.total > 1    ? tr("all %1 checks passed").arg(c.total)
                    : c.total == 1 ? tr("the check passed")
                                   : tr("checks passed"));
    } else if (checksFailed) {
        clauses << (c.total > 0 && c.failed > 0 ? tr("%1 of %2 checks failed").arg(c.failed).arg(c.total)
                                                : tr("checks failed"));
    } else if (s == QLatin1String("running")) {
        clauses << tr("checks are still running");
    } else if (s == QLatin1String("approval")) {
        clauses << tr("checks wait for your approval");
    } else if (s == QLatin1String("error")) {
        clauses << tr("checks can't run");
    } else if (s == QLatin1String("stopped")) {
        clauses << tr("checks stopped");
    } else {
        clauses << tr("no checks ran");
    }
    clauses << (risk.count == 0   ? tr("no risky changes found")
                : risk.count == 1 ? tr("1 risky change found")
                                  : tr("%1 risky changes found").arg(risk.count));
    // How the parts were judged: the verified ones, then each kind of short.
    if (!proofSent) {
        clauses << tr("no proof sent");
    } else if (t.total > 0) {
        if (t.verified == t.total) clauses << (t.total == 1 ? tr("the part verified") : t.total == 2 ? tr("both parts verified") : tr("all %1 parts verified").arg(t.total));
        else if (t.total == 1) clauses << tr("the part isn't verified");
        else clauses << tr("%1 of %2 parts verified").arg(t.verified).arg(t.total);
        auto add = [&](int n, const char* one, const char* many) {
            if (n == 1) clauses << tr(one);
            else if (n > 1) clauses << tr(many).arg(n);
        };
        add(t.failed, "1 failed", "%1 failed");
        add(t.blocked, "1 couldn't run", "%1 couldn't run");
        add(t.pending, "1 still running", "%1 still running");
        add(t.observed, "1 seen but not checked", "%1 seen but not checked");
        add(t.reported, "1 only the agent's word", "%1 only the agent's word");
        add(t.unverified, "1 with no proof", "%1 with no proof");
    } else {
        clauses << tr("no parts listed");
    }
    if (cover.known && cover.missing == 1 && cover.asked == 1) clauses << tr("the one thing asked for has no part");
    else if (cover.known && cover.missing == 1) clauses << tr("1 of %1 things asked for has no part").arg(cover.asked);
    else if (cover.known && cover.missing > 1) clauses << tr("%1 of %2 things asked for have no part").arg(cover.missing).arg(cover.asked);
    // With no checklist, the card's "What was asked" says coverage is unknown.

    Verdict v;
    QString lead;
    const bool allVerified = proofSent && t.total > 0 && t.verified == t.total;
    if (checksFailed || s == QLatin1String("error") || t.failed > 0) {
        lead = tr("Doesn't work.");
        v.tone = QStringLiteral("bad");
    } else if (s == QLatin1String("running") || s == QLatin1String("approval") || t.pending > 0) {
        lead = tr("Not checked yet.");
        v.tone = QStringLiteral("warn");
    } else if (risk.count > 0 || !allVerified || cover.missing > 0) {
        lead = tr("Needs a look.");
        v.tone = risk.counts ? QStringLiteral("bad") : QStringLiteral("warn");
    } else if (s == QLatin1String("passed") && cover.known) {
        lead = tr("Works.");
        v.tone = QStringLiteral("good");
    } else if (s == QLatin1String("passed")) {
        // Everything shown holds, but nothing says it's everything asked.
        lead = tr("Works as far as shown.");
        v.tone = QStringLiteral("neutral");
    } else {
        lead = tr("Looks done.");
        v.tone = QStringLiteral("neutral");
    }
    v.text = lead + QLatin1Char(' ') + capitalized(clauses.join(QStringLiteral(", "))) + QLatin1Char('.');
    return v;
}

QVariantList checklist(const proof::Proof& p) {
    QVariantList out;
    QList<QList<int>> coverBy;  // per part: the checklist items it covers
    for (qsizetype i = 0; i < p.parts.size(); ++i) coverBy << QList<int>();
    const QList<QList<int>> cover = proof::coverage(p.asked, p.parts);
    for (qsizetype r = 0; r < cover.size(); ++r)
        for (int i : cover[r]) coverBy[i] << int(r);
    for (qsizetype i = 0; i < p.parts.size(); ++i) {
        const proof::Part& part = p.parts[i];
        const QString text = part.proof.trimmed();
        const proof::Evidence e = proof::evidence(part);
        const bool cortland = proof::runs(part) || proof::shoots(part);
        const bool outputShown = proof::runs(part) && !part.ran.output.isEmpty();
        QVariantList assertions;
        for (const proof::Assertion& a : proof::assertions(part))
            assertions << QVariantMap{{QStringLiteral("what"), a.what},
                                      {QStringLiteral("state"), a.state},
                                      {QStringLiteral("counts"), a.counts},
                                      {QStringLiteral("why"), a.why},
                                      {QStringLiteral("folds"), outputShown && a.counts && a.state == QLatin1String("held")}};
        QVariantList covers;
        for (int r : coverBy[i]) covers << r;
        QVariantMap m{{QStringLiteral("asked"), part.asked.trimmed()},
                      {QStringLiteral("kind"), part.kind.isEmpty() ? QStringLiteral("note") : part.kind},
                      {QStringLiteral("proved"), e == proof::Evidence::Verified},
                      {QStringLiteral("evidence"), proof::evidenceName(e)},
                      {QStringLiteral("evidenceText"), proof::evidenceText(e)},
                      {QStringLiteral("source"), cortland ? QStringLiteral("cortland") : QStringLiteral("agent")},
                      {QStringLiteral("claim"), text},
                      {QStringLiteral("assertions"), assertions},
                      {QStringLiteral("covers"), covers}};
        if (proof::shoots(part)) {
            // The steps Cortland ran in a browser, and the screenshots.
            m[QStringLiteral("proof")] = text;
            m[QStringLiteral("run")] = QString();
            m[QStringLiteral("ranState")] = part.ran.state;
            m[QStringLiteral("status")] = proof::ranText(part);
            QStringList steps;
            for (const proof::Step& step : part.steps) steps << proof::stepText(step);
            m[QStringLiteral("steps")] = steps;
            QVariantList shots;
            for (const proof::Shot& shot : part.ran.shots)
                shots << QVariantMap{{QStringLiteral("label"), shot.label},
                                     {QStringLiteral("source"), QUrl::fromLocalFile(shot.path).toString()},
                                     {QStringLiteral("failure"), shot.failure}};
            m[QStringLiteral("shots")] = shots;
            const QString& st = part.ran.state;
            m[QStringLiteral("error")] = st == QLatin1String("failed") || st == QLatin1String("error") ||
                                                 st == QLatin1String("skipped")
                                             ? part.ran.note
                                             : QString();
            m[QStringLiteral("failedStep")] = part.ran.failedStep;
            m[QStringLiteral("output")] = part.ran.output;
            m[QStringLiteral("outputLines")] =
                part.ran.output.isEmpty() ? 0 : int(part.ran.output.count(QLatin1Char('\n'))) + 1;
        } else if (proof::runs(part)) {
            // What Cortland ran, and what came of it; the agent's own words,
            // if any, above it.
            m[QStringLiteral("proof")] = text;
            m[QStringLiteral("run")] = part.run;
            m[QStringLiteral("ranState")] = part.ran.state;
            m[QStringLiteral("status")] = proof::ranText(part);
            m[QStringLiteral("exitCode")] = part.ran.exitCode;
            m[QStringLiteral("output")] = part.ran.output;
            m[QStringLiteral("outputLines")] =
                part.ran.output.isEmpty() ? 0 : int(part.ran.output.count(QLatin1Char('\n'))) + 1;
            m[QStringLiteral("cut")] = part.ran.cut;
        } else {
            m[QStringLiteral("proof")] = text.isEmpty() ? tr("No proof") : text;
            m[QStringLiteral("run")] = QString();
        }
        out << m;
    }
    return out;
}

QVariantList askedList(const proof::Proof& p) {
    QVariantList out;
    const QList<QList<int>> cover = proof::coverage(p.asked, p.parts);
    for (qsizetype r = 0; r < p.asked.size(); ++r) {
        QString state = QStringLiteral("missing");
        QVariantList parts;
        for (int i : cover[r]) {
            parts << i;
            if (proof::proved(p.parts[i])) state = QStringLiteral("verified");
            else if (state == QLatin1String("missing")) state = QStringLiteral("weak");
        }
        out << QVariantMap{{QStringLiteral("asked"), p.asked[r]}, {QStringLiteral("state"), state},
                           {QStringLiteral("parts"), parts}};
    }
    return out;
}

int unproven(const proof::Proof& p) {
    return int(std::count_if(p.parts.cbegin(), p.parts.cend(),
                             [](const proof::Part& part) { return !proof::proved(part); }));
}

int marked(const PartMarks& marks, PartMark::Mark mark) {
    return int(std::count_if(marks.cbegin(), marks.cend(), [mark](const PartMark& m) { return m.mark == mark; }));
}

QString feedbackText(const QString& note, const proof::Proof& p, const PartMarks& marks) {
    auto parts = [&](PartMark::Mark mark) {
        QStringList out;
        for (auto it = marks.cbegin(); it != marks.cend(); ++it) {
            if (it->mark != mark || it.key() < 0 || it.key() >= p.parts.size()) continue;
            const QString name = QStringLiteral("- %1. ").arg(it.key() + 1) + p.parts[it.key()].asked.simplified();
            const QString said = it->note.simplified();
            // On its own line: `asked` can have any punctuation.
            out << (said.isEmpty() ? name : name + QStringLiteral("\n  ") + tr("Note:") + QLatin1Char(' ') + said);
        }
        return out;
    };
    QStringList blocks;
    if (const QStringList wrong = parts(PartMark::Mark::NotFine); !wrong.isEmpty())
        blocks << tr("Parts that are not fine:") + QLatin1Char('\n') + wrong.join(QLatin1Char('\n'));
    if (const QStringList fine = parts(PartMark::Mark::Fine); !fine.isEmpty())
        blocks << tr("Parts that are fine:") + QLatin1Char('\n') + fine.join(QLatin1Char('\n'));
    if (const QString general = note.trimmed(); !general.isEmpty() || blocks.isEmpty()) blocks << general;
    return blocks.join(QStringLiteral("\n\n"));
}

QString sendBackText(const QString& note, const proof::Proof& p, const PartMarks& marks) {
    QStringList lines{proof::sentBackStart(), feedbackText(note, p, marks)};
    QStringList missing;
    for (const proof::Part& part : p.parts) {
        const proof::Evidence e = proof::evidence(part);
        if (e == proof::Evidence::Verified) continue;
        const QString what = proof::evidenceText(e);
        if (proof::shoots(part))
            missing << QStringLiteral("- %1 (screenshots: %2; %3)").arg(part.asked.simplified(), proof::ranText(part), what);
        else if (proof::runs(part))
            missing << QStringLiteral("- %1 ($ %2: %3; %4)").arg(part.asked.simplified(), part.run.simplified(),
                                                                proof::ranText(part), what);
        else if (e == proof::Evidence::Unverified) missing << QStringLiteral("- ") + part.asked.simplified();
        else missing << QStringLiteral("- %1 (%2)").arg(part.asked.simplified(), what);
    }
    if (!missing.isEmpty()) lines << QString() << tr("Not verified yet:") << missing;
    QStringList left;
    const QList<QList<int>> cover = proof::coverage(p.asked, p.parts);
    for (qsizetype r = 0; r < cover.size(); ++r)
        if (cover[r].isEmpty()) left << QStringLiteral("- ") + p.asked[r].simplified();
    if (!left.isEmpty()) lines << QString() << tr("Asked for, and no part shows it:") << left;
    lines << QString()
          << tr("Fix it, then send proof again with cortland-ctl proof: give each command an \"expect\" and each "
                "screenshot part an \"expect\" step, so Cortland can check them.")
          << proof::inputNote();
    return lines.join(QLatin1Char('\n'));
}

QString mergeWayName(MergeWay way) {
    switch (way) {
    case MergeWay::Accept: return QStringLiteral("accept");
    case MergeWay::Worktree: return QStringLiteral("worktree");
    case MergeWay::None: break;
    }
    return QStringLiteral("none");
}

MergeWay mergeWay(bool worker, bool linkedWorktree, const QString& branch) {
    if (linkedWorktree && !branch.isEmpty()) return MergeWay::Worktree;
    return worker ? MergeWay::Accept : MergeWay::None;
}

}  // namespace proofcard

// --- the card ------------------------------------------------------------------------

using namespace proofcard;

void ProofCard::show(const QString& paneId) {
    if (paneId.isEmpty()) return;
    if (paneId != m_paneId) {
        ++m_proofSerial;
        stopTry();
        m_message.clear();
        m_messageKind.clear();
        m_awaitingMerge = false;
        m_busy = false;
    }
    m_paneId = paneId;
    m_stale = false;
    m_closedPane.clear();
    const QVariantMap row = m_env.row ? m_env.row(paneId) : QVariantMap();
    load(row);
    emit marksChanged();
    if (runningAgain() && m_message.isEmpty()) m_message = tr("Running this proof again…");
    emit changed();
    emit draftChanged();
}

void ProofCard::close() {
    if (m_paneId.isEmpty()) return;
    stopTry();
    m_paneId.clear();
    m_awaitingMerge = false;
    m_busy = false;
    m_message.clear();
    m_messageKind.clear();
    emit marksChanged();
    emit changed();
    emit draftChanged();
}

void ProofCard::refresh() {
    if (m_paneId.isEmpty()) return;
    const QVariantMap row = m_env.row ? m_env.row(m_paneId) : QVariantMap();
    if (row.value(QStringLiteral("proofLevel")).toString().isEmpty()) {
        // The proof went (a new turn began, it was sent back, or the row
        // closed): keep what was shown, and say so. Its site stops, so the
        // agent's next proof can start its own at the same url.
        if (!m_stale) {
            m_stale = true;
            stopTry();
            emit changed();
        }
        return;
    }
    m_stale = false;
    load(row);
    emit changed();
}

void ProofCard::load(const QVariantMap& row) {
    if (row.value(QStringLiteral("proofLevel")).toString().isEmpty()) {
        m_stale = true;
        return;
    }
    const proof::Proof before = std::exchange(
        m_proof, proof::stored(QJsonObject::fromVariantMap(row.value(QStringLiteral("proof")).toMap())));
    if (!proof::sameProof(before, m_proof)) ++m_proofSerial;
    if (const auto it = m_marks.constFind(m_paneId); it != m_marks.cend() && !proof::sameProof(it->proof, m_proof)) {
        m_marks.erase(it);
        emit marksChanged();
    }
    // What the person asked for comes with the row, from the task, whatever
    // the agent sent (Automation::addProof).
    m_proof.asked = row.value(QStringLiteral("proofAsked")).toStringList();
    m_proof.askedFrom = m_proof.asked.isEmpty() ? QString() : row.value(QStringLiteral("proofAskedFrom")).toString();
    m_title = row.value(QStringLiteral("proofTitle")).toString();
    if (m_title.isEmpty()) m_title = proof::cardTitle(!m_proof.summary.isEmpty());
    m_agent = row.value(QStringLiteral("title")).toString();
    m_why = row.value(QStringLiteral("proofWhy")).toString();
    m_root = row.value(QStringLiteral("proofRoot")).toString();
    m_worker = row.value(QStringLiteral("worker")).toString();
    m_keptId = row.value(QStringLiteral("kept")).toBool() ? row.value(QStringLiteral("keptId")).toString() : QString();
    m_closedPane = m_keptId.isEmpty() ? QString() : row.value(QStringLiteral("closedPane")).toString();

    m_noSite = row.value(QStringLiteral("proofNoSite")).toBool();

    Checks checks = m_env.checks ? m_env.checks(m_paneId, row) : Checks{};
    if (checks.state.isEmpty()) checks.state = row.value(QStringLiteral("checks")).toString();
    m_checksText = row.value(QStringLiteral("checksText")).toString();
    Risk risk;
    if (!row.value(QStringLiteral("risk")).toString().isEmpty()) {
        risk.count = std::max(1, row.value(QStringLiteral("riskCount")).toInt());
        risk.counts = row.value(QStringLiteral("riskCounts")).toBool();
    }
    m_risk = row.value(QStringLiteral("risk")).toString();
    m_checks = checks;
    m_riskFound = risk;
    judge();

    bool linked = false;
    m_branch.clear();
    if (m_env.head && !m_root.isEmpty()) m_env.head(m_root, &linked, &m_branch);
    m_way = proofcard::mergeWay(!m_worker.isEmpty(), linked, m_branch);
    // Its pane is gone: nothing left to accept, only a branch to merge.
    if (closed() && m_way == MergeWay::Accept) m_way = MergeWay::None;
}

void ProofCard::judge() {
    m_verdict = proofcard::verdict(m_checks, m_riskFound, proofcard::tally(m_proof), proofcard::coverage(m_proof),
                                   !m_proof.summary.isEmpty());
}

QString ProofCard::noSiteText() const {
    return m_noSite ? tr("No screenshots: Cortland doesn't know how to start this site") : QString();
}

QString ProofCard::noSiteHint() const {
    return m_noSite ? tr("To have them, add [proof] with serve (the command that starts it) and url (where it "
                         "answers) to .cortland/verify.toml.")
                    : QString();
}

QString ProofCard::mergeLabel() const { return tr("Merge it"); }

QString ProofCard::mergeHint() const {
    switch (m_way) {
    case MergeWay::Worktree:
        return m_worker.isEmpty() || closed() ? tr("Merges '%1' into the main checkout's branch.").arg(m_branch)
                                  : tr("Merges '%1' into the main checkout's branch, then accepts %2.")
                                        .arg(m_branch, m_worker);
    case MergeWay::Accept: return tr("Accepts %1's work; it's in the main checkout, so there's nothing to merge.").arg(m_worker);
    case MergeWay::None: break;
    }
    return {};
}

bool ProofCard::canTry() const {
    return !m_stale && !closed() && !m_paneId.isEmpty() && trySet() && m_tryState != QLatin1String("starting") &&
           !runningAgain();
}

QString ProofCard::tryHint() const {
    if (!trySet()) return tr("To try the site, set [proof] serve and url in .cortland/verify.toml.");
    if (m_tryState == QLatin1String("running"))
        return tr("The site runs at %1 until you close this card.").arg(m_tryUrl);
    return tr("Try it starts the site in the agent's checkout and opens %1 in your browser; it stops when you "
              "close this card.")
        .arg(m_proof.site);
}

void ProofCard::tryIt() {
    if (!canTry() || !m_env.request) return;
    // Already up: open it again.
    if (m_tryState == QLatin1String("running") && m_tryPane == m_paneId) {
        if (m_env.openUrl) m_env.openUrl(QUrl(m_tryUrl));
        return;
    }
    m_tryState = QStringLiteral("starting");
    m_tryPane = m_paneId;
    m_message.clear();
    emit changed();
    const QString pane = m_paneId;
    QPointer<ProofCard> self(this);
    m_env.request({{"action", "task_proof_try"}, {"pane_id", pane}},
                  [self, pane](bool ok, const QJsonObject& result, const QString& error) {
                      if (!self || self->m_tryPane != pane || self->m_tryState != QLatin1String("starting")) return;
                      if (!ok) {
                          self->m_tryState.clear();
                          self->m_tryPane.clear();
                          self->say(tr("Couldn't start the site: %1").arg(error), QStringLiteral("error"));
                          return;
                      }
                      self->m_tryState = QStringLiteral("running");
                      self->m_tryUrl = result.value(QStringLiteral("url")).toString();
                      if (self->m_env.openUrl) self->m_env.openUrl(QUrl(self->m_tryUrl));
                      self->say(tr("Opened %1. The site stops when you close this card.").arg(self->m_tryUrl),
                                QStringLiteral("ok"));
                  });
}

void ProofCard::stopTry() {
    if (m_tryState.isEmpty() || m_tryPane.isEmpty()) return;
    const QJsonObject r{{"action", "task_proof_try"}, {"pane_id", m_tryPane}, {"stop", true}};
    m_tryState.clear();
    m_tryPane.clear();
    m_tryUrl.clear();
    if (m_env.request) m_env.request(r, [](bool, const QJsonObject&, const QString&) {});
    emit changed();
}

bool ProofCard::againSet() const {
    return std::any_of(m_proof.parts.cbegin(), m_proof.parts.cend(),
                       [](const proof::Part& part) { return proof::runs(part) || proof::shoots(part); });
}

bool ProofCard::canRunAgain() const {
    return !m_paneId.isEmpty() && againSet() && !m_root.isEmpty() && !m_busy && !runningAgain() && m_tryState.isEmpty();
}

void ProofCard::runAgain() {
    if (!canRunAgain() || !m_env.request) return;
    const QString pane = sender();
    // Not the last results: they're replaced, and can be long.
    proof::Proof sent = m_proof;
    for (proof::Part& part : sent.parts) part.ran = {};
    m_again.insert(pane);
    say(tr("Running this proof again…"), QString());
    QPointer<ProofCard> self(this);
    m_env.request({{"action", "task_proof_again"}, {"pane_id", pane}, {"root", m_root}, {"proof", proof::toJson(sent)}},
                  [self, pane](bool ok, const QJsonObject& result, const QString& error) {
                      if (!self) return;
                      self->m_again.remove(pane);
                      if (self->m_paneId.isEmpty() || self->sender() != pane) return;
                      if (!ok) return self->say(tr("Couldn't run it again: %1").arg(error), QStringLiteral("error"));
                      // The row gets them too, unless the proof has gone from it.
                      const proof::Proof again = proof::stored(result.value(QStringLiteral("proof")).toObject());
                      if (!proof::takeResults(&self->m_proof, again))
                          return self->say(QString(), QString());  // another proof is shown by now
                      self->judge();
                      self->say(tr("Run again at %1, in the checkout as it is now.")
                                    .arg(QLocale().toString(QTime::currentTime(), QLocale::ShortFormat)),
                                QStringLiteral("ok"));
                  });
}

void ProofCard::openFile(const QString& path) {
    for (const QVariant& v : files()) {
        const QVariantMap f = v.toMap();
        if (f.value(QStringLiteral("path")).toString() != path || !f.value(QStringLiteral("exists")).toBool()) continue;
        if (m_env.openUrl) m_env.openUrl(QUrl::fromLocalFile(path));
        return;
    }
    emit changed();
}

void ProofCard::stopTryNow() {
    if (m_tryState.isEmpty() || m_tryPane.isEmpty()) return;
    const QJsonObject r{{"action", "task_proof_try"}, {"pane_id", m_tryPane}, {"stop", true}};
    m_tryState.clear();
    m_tryPane.clear();
    m_tryUrl.clear();
    if (m_env.requestNow) m_env.requestNow(r);
}

void ProofCard::say(const QString& text, const QString& kind) {
    m_message = text;
    m_messageKind = kind;
    emit changed();
}

void ProofCard::merge() {
    if (m_paneId.isEmpty() || m_stale || m_busy) return;
    switch (m_way) {
    case MergeWay::None: return;
    case MergeWay::Worktree:
        m_awaitingMerge = true;
        emit mergeWorktree(m_root, m_branch);
        return;
    case MergeWay::Accept: accept(QString()); return;
    }
}

void ProofCard::worktreeMerged(const QString& path) {
    if (!m_awaitingMerge || path != m_root) return;
    m_awaitingMerge = false;
    if (m_worker.isEmpty() || closed()) say(tr("Merged '%1'.").arg(m_branch), QStringLiteral("ok"));
    else accept(tr("Merged '%1' from the proof card.").arg(m_branch));
}

void ProofCard::accept(const QString& note) {
    if (!m_env.request) return;
    const QJsonObject r{{"action", "task_accept"}, {"pane_id", m_paneId}, {"text", note}};
    m_busy = true;
    emit changed();
    const QString pane = m_paneId, worker = m_worker, branch = m_branch;
    const bool merged = !note.isEmpty();
    QPointer<ProofCard> self(this);
    m_env.request(r, [self, pane, worker, branch, merged](bool ok, const QJsonObject&, const QString& error) {
        if (!self || self->m_paneId != pane) return;
        self->m_busy = false;
        if (!ok) self->say(tr("Couldn't accept it: %1").arg(error), QStringLiteral("error"));
        else if (merged) self->say(tr("Merged '%1' and accepted %2.").arg(branch, worker), QStringLiteral("ok"));
        else self->say(tr("Accepted %1.").arg(worker), QStringLiteral("ok"));
    });
}

void ProofCard::setDraft(const QString& note) {
    if (m_paneId.isEmpty() || note == draft()) return;
    if (note.isEmpty()) m_drafts.remove(m_paneId);
    else m_drafts.insert(m_paneId, note);
    emit draftChanged();
}

QVariantList ProofCard::marks() const {
    const PartMarks marks = shownMarks();
    QVariantList out;
    for (int i = 0; i < m_proof.parts.size(); ++i) {
        const PartMark m = marks.value(i);
        out << QVariantMap{{QStringLiteral("mark"), m.mark == PartMark::Mark::Fine      ? QStringLiteral("fine")
                                                    : m.mark == PartMark::Mark::NotFine ? QStringLiteral("notFine")
                                                                                        : QString()},
                           {QStringLiteral("note"), m.note}};
    }
    return out;
}

void ProofCard::setMark(int part, const PartMark& mark) {
    if (!canMark() || part < 0 || part >= m_proof.parts.size() || mark == shownMarks().value(part)) return;
    Marks& kept = m_marks[m_paneId];
    kept.proof = m_proof;
    for (proof::Part& p : kept.proof.parts) p.ran = {};  // can be long, and doesn't tell proofs apart
    if (mark == PartMark{}) kept.parts.remove(part);
    else kept.parts.insert(part, mark);
    if (kept.parts.isEmpty()) m_marks.remove(m_paneId);
    emit marksChanged();
}

void ProofCard::markPart(int part, const QString& mark) {
    PartMark m = shownMarks().value(part);
    m.mark = mark == QLatin1String("fine")      ? PartMark::Mark::Fine
             : mark == QLatin1String("notFine") ? PartMark::Mark::NotFine
                                                : PartMark::Mark::None;
    setMark(part, m);
}

void ProofCard::setPartNote(int part, const QString& note) {
    PartMark m = shownMarks().value(part);
    m.note = note;
    setMark(part, m);
}

void ProofCard::discardDraft() {
    if (m_paneId.isEmpty()) return;
    m_marks.remove(m_paneId);
    emit marksChanged();
    setDraft(QString());
}

void ProofCard::noteSent(const QString& paneId, const QString& note, const PartMarks& marks) {
    // A note or marks edited while they were on their way are new: kept.
    if (m_drafts.value(paneId) == note) m_drafts.remove(paneId);
    if (m_marks.value(paneId).parts == marks) m_marks.remove(paneId);
    if (paneId != m_paneId) return;
    emit marksChanged();
    emit draftChanged();
    if (draft().isEmpty() && !m_marks.contains(paneId)) emit sentBack();
}

bool ProofCard::sendBack(const QString& note) {
    if (m_paneId.isEmpty() || m_stale || closed() || m_busy) return false;
    const PartMarks marks = shownMarks();
    // Only parts marked fine leaves the agent nothing to do.
    if (note.trimmed().isEmpty() && marked(marks, PartMark::Mark::NotFine) == 0) return false;
    const QString text = sendBackText(note, m_proof, marks);
    const QString feedback = feedbackText(note, m_proof, marks);
    // As review comments and check failures go: pasted to the agent's pane.
    if (m_env.sendToAgent && m_env.sendToAgent(m_paneId, text)) {
        noteSent(m_paneId, note, marks);
        say(tr("Sent back to %1.").arg(m_agent.isEmpty() ? tr("the agent") : m_agent), QStringLiteral("ok"));
        // A task's worker: its task records it as feedback (task_send_back),
        // so it's working again and the proof shown here, now out of date,
        // is set aside for the lead and this card alike.
        if (!m_worker.isEmpty() && m_env.request) {
            QPointer<ProofCard> self(this);
            const QString pane = m_paneId;
            m_env.request({{"action", "task_send_back"}, {"pane_id", m_paneId}, {"text", feedback}},
                          [self, pane](bool ok, const QJsonObject&, const QString& error) {
                              if (!self || self->m_paneId != pane) return;
                              if (!ok) self->say(tr("Sent back, but its task didn't record it: %1").arg(error),
                                                 QStringLiteral("error"));
                              self->refresh();
                          });
        }
        return true;
    }
    // No pane here (a headless worker): cortlandd delivers it.
    if (!m_env.request) {
        say(tr("Couldn't send it back: the agent isn't running here."), QStringLiteral("error"));
        return false;
    }
    m_busy = true;
    emit changed();
    const QString pane = m_paneId, agent = m_agent;
    QPointer<ProofCard> self(this);
    m_env.request({{"action", "pane_message"}, {"pane_id", m_paneId}, {"text", text}},
                  [self, pane, agent, note, marks](bool ok, const QJsonObject&, const QString& error) {
                      if (!self) return;
                      // Sent, whichever card shows by now.
                      if (ok) self->noteSent(pane, note, marks);
                      if (self->m_paneId != pane) return;
                      self->m_busy = false;
                      if (ok) self->say(tr("Sent back to %1.").arg(agent.isEmpty() ? tr("the agent") : agent),
                                        QStringLiteral("ok"));
                      else self->say(tr("Couldn't send it back: %1").arg(error), QStringLiteral("error"));
                      self->refresh();
                  });
    return true;
}

// --- the control socket --------------------------------------------------------------

void controlRequestNow(const QString& socketPath, const QJsonObject& request) {
    QLocalSocket sock;
    sock.connectToServer(socketPath);
    if (!sock.waitForConnected(500)) return;
    sock.write(QJsonDocument(request).toJson(QJsonDocument::Compact) + '\n');
    sock.waitForBytesWritten(500);
    sock.disconnectFromServer();
}

void controlRequest(const QString& socketPath, const QJsonObject& request, QObject* context,
                    const ProofCard::Reply& reply, int timeoutMs) {
    auto* sock = new QLocalSocket(context);
    auto* timeout = new QTimer(sock);
    auto buffer = std::make_shared<QByteArray>();
    auto over = std::make_shared<bool>(false);
    auto finish = [sock, over, reply](bool ok, const QJsonObject& result, const QString& error) {
        if (*over) return;
        *over = true;
        reply(ok, result, error);
        sock->deleteLater();
    };
    auto parse = [buffer, finish](bool closed) {
        const qsizetype nl = buffer->indexOf('\n');
        if (nl < 0 && !closed) return;
        const QByteArray line = nl < 0 ? *buffer : buffer->left(nl);
        const QJsonObject o = QJsonDocument::fromJson(line.trimmed()).object();
        if (o.isEmpty()) return finish(false, {}, QCoreApplication::translate("ProofCard", "Cortland didn't answer"));
        if (o.value(QStringLiteral("ok")).toBool()) return finish(true, o.value(QStringLiteral("result")).toObject(), {});
        finish(false, {}, o.value(QStringLiteral("error")).toString());
    };
    QObject::connect(sock, &QLocalSocket::connected, sock, [sock, request] {
        sock->write(QJsonDocument(request).toJson(QJsonDocument::Compact) + '\n');
    });
    QObject::connect(sock, &QLocalSocket::readyRead, sock, [sock, buffer, parse] {
        buffer->append(sock->readAll());
        parse(false);
    });
    QObject::connect(sock, &QLocalSocket::disconnected, sock, [parse] { parse(true); });
    QObject::connect(sock, &QLocalSocket::errorOccurred, sock, [sock, parse, finish](QLocalSocket::LocalSocketError e) {
        if (e == QLocalSocket::PeerClosedError) return parse(true);
        finish(false, {}, QCoreApplication::translate("ProofCard", "Couldn't reach Cortland: %1").arg(sock->errorString()));
    });
    timeout->setSingleShot(true);
    QObject::connect(timeout, &QTimer::timeout, sock, [finish] {
        finish(false, {}, QCoreApplication::translate("ProofCard", "Cortland didn't answer in time"));
    });
    if (timeoutMs > 0) timeout->start(timeoutMs);
    sock->connectToServer(socketPath);
}
