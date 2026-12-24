#pragma once

#include "proof.h"

#include <QHash>
#include <QJsonObject>
#include <QMap>
#include <QObject>
#include <QSet>
#include <QUrl>
#include <QString>
#include <QVariantList>
#include <QVariantMap>

#include <functional>

// The proof card (README, "Proof"): the screen a "Proof ready" inbox row, or
// a plain proof line, opens in the main area. Top to bottom: the summary,
// a verdict line from the checks, the risky change alarm and how each part
// was judged, what the person asked for (when the request had a checklist),
// each part the agent listed with its source, what Cortland ran and the
// judgment, then Merge it and Send it back. The pure parts are in `proofcard`, for tests; ProofCard is
// what the QML shows.
namespace proofcard {

// What the checks say: `state` as the inbox has it ("running", "passed",
// "failed", "fixing", "approval", "error", "stopped"; empty when none ran),
// with how many of `total` commands passed or failed when that's known.
struct Checks {
    QString state;
    int passed = 0;
    int failed = 0;
    int total = 0;
};

// What the risky change alarm found: how many warnings, and whether one
// needs the person (RiskCenter::summary's `counts`).
struct Risk {
    int count = 0;
    bool counts = false;
};

// How the parts were judged (proof::evidence), counted.
struct Tally {
    int total = 0;
    int verified = 0;
    int observed = 0;
    int reported = 0;
    int unverified = 0;
    int failed = 0;
    int blocked = 0;
    int pending = 0;
};
Tally tally(const proof::Proof& p);

// What the person asked for against the parts: `known` when the request
// had a checklist (proof::requirementsIn), with how many items and how many
// no part covers. Unknown, Cortland can't tell what may have been left out.
struct Coverage {
    bool known = false;
    int asked = 0;
    int missing = 0;
};
Coverage coverage(const proof::Proof& p);

struct Verdict {
    QString text;  // "Works. All 3 checks passed, no risky changes found, both parts verified."
    QString tone;  // "good", "warn", "bad" or "neutral"
};
// "Works." only when the checks passed, nothing risky was found, every part
// is verified (an expected result Cortland checked held), and the request's
// checklist is covered; with no checklist it's "Works as far as shown.". A
// failed part or check is "Doesn't work."; anything still running "Not
// checked yet."; anything else — a note, a command or screenshots nothing
// was checked against, a part that couldn't run, one asked for and left out
// — "Needs a look.". That coverage is unknown isn't in the text: the card
// says it once, under "What was asked".
Verdict verdict(const Checks& checks, const Risk& risk, const Tally& tally, const Coverage& coverage, bool proofSent);

// Each part the agent listed, with where its proof comes from, what Cortland
// ran, and the judgment: [{asked, kind, proof (the agent's words, "No proof"
// when it has none and nothing ran), claim (the agent's words, possibly
// empty), source ("agent" or "cortland"), evidence (proof::evidenceName),
// evidenceText, proved (verified), run, assertions [{what, state, counts,
// why, folds (it passed, and the command's output is shown right below: the
// card folds it)}], covers [indices into the request's checklist]}].
// A screenshot part Cortland ran also has {ranState, status, steps (as
// text), shots [{label, source (a file URL), failure}], error, failedStep,
// output (errors on the page)}.
// A command part Cortland ran also has {ranState, status ("exit 0", "timed
// out after 60 s", …), exitCode, output, outputLines, cut}.
QVariantList checklist(const proof::Proof& p);
// The request's checklist (proof::Proof::asked): [{asked, state ("verified":
// a verified part covers it; "weak": only parts that aren't verified;
// "missing": none), parts [indices]}].
QVariantList askedList(const proof::Proof& p);
// Parts that aren't verified.
int unproven(const proof::Proof& p);

// What the person said about one part, before Send it back. Its note is kept
// when the mark is taken off, so marking it again brings it back, but only a
// marked part is ever sent.
struct PartMark {
    enum class Mark { None, Fine, NotFine };
    Mark mark = Mark::None;
    QString note;
    bool operator==(const PartMark&) const = default;
};
// By the part's index in Proof::parts.
using PartMarks = QMap<int, PartMark>;
int marked(const PartMarks& marks, PartMark::Mark mark);

// The person's feedback alone, as a worker's task records it: the parts marked
// not fine with their notes, those marked fine, then the general note. Each is
// named by its number on the card and what it was asked for. With no marks
// it's just the note.
QString feedbackText(const QString& note, const proof::Proof& p, const PartMarks& marks);
// What Send it back gives the agent: that feedback, then each part that isn't
// verified with what it lacks, then what was asked for and left out.
QString sendBackText(const QString& note, const proof::Proof& p, const PartMarks& marks = {});

// How Merge it finishes the work, from the row and its checkout:
//   Worktree - a linked worktree with a branch: the Changes panel's Merge
//              dialog for it; a task's worker is then accepted (task_accept).
//   Accept   - a task's worker in the main checkout: task_accept.
//   None     - a plain pane in the main checkout: nothing to merge, so the
//              card has no Merge it.
// The queue's workers and reviewers never get a card (taskboard::isQueueTask):
// the queue panel accepts and sends back its items.
enum class MergeWay { None, Accept, Worktree };
QString mergeWayName(MergeWay way);
MergeWay mergeWay(bool worker, bool linkedWorktree, const QString& branch);

}  // namespace proofcard

class ProofCard : public QObject {
    Q_OBJECT
    Q_PROPERTY(QString paneId READ paneId NOTIFY changed)
    Q_PROPERTY(bool shown READ shown NOTIFY changed)
    // The row is gone or its proof was dropped (a new turn began): what's
    // shown is the last proof, and the actions are off, but for Run again.
    Q_PROPERTY(bool stale READ stale NOTIFY changed)
    // Kept proof (keptproof.h): the agent's pane has closed and this is the
    // proof it left, until dismissed (`keptId`). Send it back and Try it
    // are off (Run again isn't); Merge it merges a worktree's branch, accepting nothing.
    Q_PROPERTY(bool closed READ closed NOTIFY changed)
    Q_PROPERTY(QString keptId READ keptId NOTIFY changed)
    Q_PROPERTY(QString title READ title NOTIFY changed)
    Q_PROPERTY(QString agent READ agent NOTIFY changed)
    Q_PROPERTY(QString summary READ summary NOTIFY changed)
    Q_PROPERTY(QString verdict READ verdict NOTIFY changed)
    Q_PROPERTY(QString tone READ tone NOTIFY changed)
    Q_PROPERTY(QString why READ why NOTIFY changed)
    Q_PROPERTY(QString checksText READ checksText NOTIFY changed)
    Q_PROPERTY(QString risk READ risk NOTIFY changed)
    // Why there are no screenshots, when interface files changed and the
    // project has no [proof] serve and url (proof::missingSite), and how to
    // have them; empty otherwise.
    Q_PROPERTY(QString noSiteText READ noSiteText NOTIFY changed)
    Q_PROPERTY(QString noSiteHint READ noSiteHint NOTIFY changed)
    Q_PROPERTY(QVariantList parts READ parts NOTIFY changed)
    // What the proof was made from (prooffiles.h): [{label, path, exists}].
    Q_PROPERTY(QVariantList files READ files NOTIFY changed)
    Q_PROPERTY(int unproven READ unproven NOTIFY changed)
    // The request's checklist, when it had one (proofcard::askedList), and
    // where it came from: "request", "part", or "" (coverage unknown).
    Q_PROPERTY(QVariantList asked READ asked NOTIFY changed)
    Q_PROPERTY(QString askedFrom READ askedFrom NOTIFY changed)
    Q_PROPERTY(bool proofSent READ proofSent NOTIFY changed)
    Q_PROPERTY(QString mergeWay READ mergeWayName NOTIFY changed)
    // False when there's nothing to merge or accept (MergeWay::None): Merge it
    // is hidden, and mergeHint is empty.
    Q_PROPERTY(bool canMerge READ canMerge NOTIFY changed)
    Q_PROPERTY(QString mergeLabel READ mergeLabel NOTIFY changed)
    Q_PROPERTY(QString mergeHint READ mergeHint NOTIFY changed)
    Q_PROPERTY(bool canSendBack READ canSendBack NOTIFY changed)
    // The shown card's Send it back note, as typed so far. Kept by pane while
    // Cortland runs, so closing the card doesn't lose it; gone once it's sent.
    Q_PROPERTY(QString draft READ draft WRITE setDraft NOTIFY draftChanged)
    // The shown card's marks, one per part: [{mark ("", "fine" or "notFine"),
    // note}]. Kept and cleared with the draft; dropped, unlike the note, when
    // another proof comes for the pane, whose parts they aren't about.
    Q_PROPERTY(QVariantList marks READ marks NOTIFY marksChanged)
    Q_PROPERTY(int partsFine READ partsFine NOTIFY marksChanged)
    Q_PROPERTY(int partsNotFine READ partsNotFine NOTIFY marksChanged)
    // Off for a proof that's out of date, or whose pane has closed.
    Q_PROPERTY(bool canMark READ canMark NOTIFY changed)
    // Goes up when another proof, or another pane's, is shown: not for news
    // about the same one (its checks, its results), so the card can keep its
    // parts, and a note being typed on one, through those.
    Q_PROPERTY(int proofSerial READ proofSerial NOTIFY changed)
    Q_PROPERTY(bool busy READ busy NOTIFY changed)
    // What the last action did: `messageKind` "ok" or "error".
    Q_PROPERTY(QString message READ message NOTIFY changed)
    Q_PROPERTY(QString messageKind READ messageKind NOTIFY changed)
    // Try it: the site started in the agent's checkout and opened in the
    // person's browser. `tryState` "", "starting" or "running".
    Q_PROPERTY(bool canTry READ canTry NOTIFY changed)
    Q_PROPERTY(bool trySet READ trySet NOTIFY changed)
    Q_PROPERTY(QString tryState READ tryState NOTIFY changed)
    Q_PROPERTY(QString tryHint READ tryHint NOTIFY changed)
    // Run again: what Cortland ran for the proof, once more, in the checkout
    // as it is now. `againSet`: it has a part Cortland runs or screenshots.
    Q_PROPERTY(bool againSet READ againSet NOTIFY changed)
    Q_PROPERTY(bool canRunAgain READ canRunAgain NOTIFY changed)
    Q_PROPERTY(bool runningAgain READ runningAgain NOTIFY changed)

public:
    using Reply = std::function<void(bool ok, const QJsonObject& result, const QString& error)>;
    struct Environment {
        // The pane's inbox row (Automation::agentInbox), or empty.
        std::function<QVariantMap(const QString& paneId)> row;
        // Its checks, beyond what the row says (a pane's, from VerifyModel).
        std::function<proofcard::Checks(const QString& paneId, const QVariantMap& row)> checks;
        // The checkout `directory` is in: linked worktree, and its branch.
        std::function<void(const QString& directory, bool* linkedWorktree, QString* branch)> head;
        // Pastes text to the agent, as review comments and check failures
        // are sent (Automation::sendToAgent); false when it isn't here.
        std::function<bool(const QString& paneId, const QString& text)> sendToAgent;
        // One control-socket request, as the person (Automation::socketPath).
        std::function<void(const QJsonObject& request, Reply reply)> request;
        // The same, sent before Cortland quits, without waiting for a reply.
        std::function<void(const QJsonObject& request)> requestNow;
        // Opens a URL in the person's browser.
        std::function<void(const QUrl& url)> openUrl;
        // The proof's files (prooffiles::list), for a proof whose files are here.
        std::function<QVariantList(const QString& paneId, const proof::Proof& proof)> files;
    };

    explicit ProofCard(QObject* parent = nullptr) : QObject(parent) {}
    void setEnvironment(Environment env) { m_env = std::move(env); }

    QString paneId() const { return m_paneId; }
    bool shown() const { return !m_paneId.isEmpty(); }
    bool stale() const { return m_stale; }
    bool closed() const { return !m_keptId.isEmpty(); }
    QString keptId() const { return m_keptId; }
    QString title() const { return m_title; }
    QString agent() const { return m_agent; }
    QString summary() const { return m_proof.summary; }
    QString verdict() const { return m_verdict.text; }
    QString tone() const { return m_verdict.tone; }
    QString why() const { return m_why; }
    QString checksText() const { return m_checksText; }
    QString risk() const { return m_risk; }
    QString noSiteText() const;
    QString noSiteHint() const;
    QVariantList parts() const { return proofcard::checklist(m_proof); }
    QVariantList files() const { return shown() && m_env.files ? m_env.files(sender(), m_proof) : QVariantList(); }
    int unproven() const { return proofcard::unproven(m_proof); }
    QVariantList asked() const { return proofcard::askedList(m_proof); }
    QString askedFrom() const { return m_proof.askedFrom; }
    bool proofSent() const { return !m_proof.summary.isEmpty(); }
    QString mergeWayName() const { return proofcard::mergeWayName(m_way); }
    proofcard::MergeWay mergeWayValue() const { return m_way; }
    bool canMerge() const { return m_way != proofcard::MergeWay::None; }
    QString mergeLabel() const;
    QString mergeHint() const;
    bool canSendBack() const { return !m_stale && !m_busy && !closed(); }
    QString draft() const { return m_drafts.value(m_paneId); }
    void setDraft(const QString& note);
    QVariantList marks() const;
    int partsFine() const { return marked(shownMarks(), proofcard::PartMark::Mark::Fine); }
    int partsNotFine() const { return marked(shownMarks(), proofcard::PartMark::Mark::NotFine); }
    bool canMark() const { return shown() && !m_stale && !closed(); }
    int proofSerial() const { return m_proofSerial; }
    // `mark` as `marks` has it; "" takes it off.
    Q_INVOKABLE void markPart(int part, const QString& mark);
    Q_INVOKABLE void setPartNote(int part, const QString& note);
    // Cancel: the unsent note and marks go.
    Q_INVOKABLE void discardDraft();
    bool busy() const { return m_busy; }
    QString message() const { return m_message; }
    QString messageKind() const { return m_messageKind; }
    QString worktreePath() const { return m_root; }
    QString worktreeBranch() const { return m_branch; }
    bool canTry() const;
    // The agent's checkout had a site when the proof came (proof::Proof::site).
    bool trySet() const { return !m_proof.site.isEmpty(); }
    QString tryState() const { return m_tryState; }
    QString tryHint() const;
    bool againSet() const;
    bool canRunAgain() const;
    bool runningAgain() const { return m_again.contains(sender()); }

    // Opens the card for a row's proof.
    Q_INVOKABLE void show(const QString& paneId);
    Q_INVOKABLE void close();
    // The inbox changed: the row is read again.
    Q_INVOKABLE void refresh();
    // Merge it: see proofcard::MergeWay. For a
    // worktree it emits mergeWorktree and waits for worktreeMerged.
    Q_INVOKABLE void merge();
    // The Changes panel's merge of `path` landed (WorktreeModel::mergeSucceeded).
    Q_INVOKABLE void worktreeMerged(const QString& path);
    // Send it back with `note` and the marks; false when there's neither a
    // note nor a part marked not fine. sentBack once the agent has it, which
    // is later for a headless worker.
    Q_INVOKABLE bool sendBack(const QString& note);
    // Try it: asks whoever runs the agent (task_proof_try) to start its site,
    // then opens it; again while it runs, opens it again. Closing the card,
    // or showing another, stops it.
    Q_INVOKABLE void tryIt();
    Q_INVOKABLE void stopTry();
    // Run again: asks whoever runs proofs (task_proof_again). It goes on when
    // the card closes; the row has the new results when it's next opened.
    Q_INVOKABLE void runAgain();
    // Opens one of files(), in the program the person opens such files with.
    // One that has gone since isn't opened, and stops being a link.
    Q_INVOKABLE void openFile(const QString& path);
    // Cortland is quitting: stops the site without waiting for an answer.
    void stopTryNow();

signals:
    void changed();
    // Apart from `changed`, which every key typed would otherwise send.
    void draftChanged();
    void marksChanged();
    // Open the Changes panel's Merge dialog for this worktree.
    void mergeWorktree(const QString& path, const QString& branch);
    // The shown card's note and marks reached its agent.
    void sentBack();

private:
    void load(const QVariantMap& row);
    void judge();
    // The pane the shown proof came from: a kept proof's row has its own id.
    QString sender() const { return m_closedPane.isEmpty() ? m_paneId : m_closedPane; }
    void accept(const QString& note);
    void say(const QString& text, const QString& kind);
    void noteSent(const QString& paneId, const QString& note, const proofcard::PartMarks& marks);
    proofcard::PartMarks shownMarks() const { return m_marks.value(m_paneId).parts; }
    void setMark(int part, const proofcard::PartMark& mark);

    Environment m_env;
    QString m_paneId;
    bool m_stale = false;
    QHash<QString, QString> m_drafts;  // unsent notes, by pane id
    // Unsent marks, by pane id, with the proof they're about.
    struct Marks {
        proof::Proof proof;
        proofcard::PartMarks parts;
    };
    QHash<QString, Marks> m_marks;
    int m_proofSerial = 0;
    QString m_title;
    QString m_agent;
    proof::Proof m_proof;
    proofcard::Checks m_checks;
    proofcard::Risk m_riskFound;
    proofcard::Verdict m_verdict;
    QString m_why;
    QString m_checksText;
    QString m_risk;
    bool m_noSite = false;
    QString m_root;
    QString m_branch;
    QString m_worker;      // the task's worker id, empty for a plain pane
    QString m_keptId;      // a kept proof's id, empty for an open pane's
    QString m_closedPane;  // the pane a kept proof came from
    QSet<QString> m_again;  // panes whose proof is being run again
    proofcard::MergeWay m_way = proofcard::MergeWay::None;
    bool m_busy = false;
    bool m_awaitingMerge = false;
    QString m_message;
    QString m_messageKind;
    QString m_tryState;
    QString m_tryPane;
    QString m_tryUrl;
};

// One request on Cortland's control socket, off the GUI thread's way: the
// reply goes to `reply` (ok, result, error), after `timeoutMs` at the latest
// (0: however long it takes). Used by ProofCard in the app.
void controlRequest(const QString& socketPath, const QJsonObject& request, QObject* context,
                    const ProofCard::Reply& reply, int timeoutMs = 15000);
// One request sent at once, blocking briefly, without waiting for the reply
// (for when Cortland is quitting).
void controlRequestNow(const QString& socketPath, const QJsonObject& request);
