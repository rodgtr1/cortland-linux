#pragma once

#include "proof.h"
#include "verify.h"

#include <QHash>
#include <QJsonArray>
#include <QList>
#include <QObject>
#include <QString>
#include <QStringList>

#include <functional>
#include <memory>
#include <optional>

// Run again, on the proof card (protocol.md, `task_proof_again`): a proof's
// commands and screenshots run once more in its checkout as it is now, as they
// first ran. The card may be out of date, or its pane closed. Whoever runs
// proofs uses it: cortlandd, or a window with none.
//
// The proof and its checkout come from the window, so both are checked. A
// sandboxed agent's proof runs in that agent's sandbox or not at all: who
// sent each proof is kept here as it arrives (remember), and one whose sender
// isn't known any more is refused.
class ProofAgain : public QObject {
    Q_OBJECT
public:
    // The pane that sent a proof, as it was then.
    struct Sender {
        QString paneId;
        qint64 atMs = 0;  // the proof's `at`
        QString root;     // the checkout it ran in
        bool sandboxed = false;
        QString sandboxRoot;
        QStringList sandboxArgs;  // verify::sandboxMounts
    };
    using Done = std::function<void(bool ok, const proof::Proof& proof, const QString& error)>;
    struct Environment {
        // The pane's stored proof (its task's, or its own), or empty.
        std::function<QJsonObject(const QString& paneId)> stored;
        // The checkouts the pane is known by besides the one its proof first
        // ran in: where it is now, or was as it closed.
        std::function<QStringList(const QString& paneId)> roots;
        // Whether the open pane has been the same session since `atMs`, so
        // its sandbox is the one a proof from then was sent from.
        std::function<bool(const QString& paneId, qint64 atMs)> sameSession;
        // Everything ran: the pane's stored proof and kept ones get the
        // results, when they're still this proof.
        std::function<void(const QString& paneId, const proof::Proof& proof)> store;
    };

    ProofAgain(VerifyModel* verify, Environment env, QObject* parent = nullptr);

    // A proof from `paneId` arrived: what still runs again for its last one
    // stops, and its sender is kept.
    void sent(const QString& paneId, const proof::Proof& p, const QString& root);
    // Runs `proof` (as the window sent it, proof::toJson) in `root`. `done`
    // comes once everything has run, or with why it can't.
    void run(const QString& paneId, const QString& root, const QJsonObject& proof, Done done);
    // Stops every run; `why` answers whoever waits.
    void stopAll(const QString& why);
    bool busy() const { return !m_runs.isEmpty(); }

    // The senders, to move them to the next cortlandd (--takeover).
    QJsonArray save() const;
    void restore(const QJsonArray& saved);

    // Refused from an agent's pane, or a sandboxed one.
    static QString notFromAgentsText();

private:
    struct Run {
        proof::Proof proof;
        QString files;  // its folder (prooffiles.h)
        int left = 0;  // of its commands and its screenshots
        Done done;
    };
    std::optional<Sender> senderOf(const QString& paneId, qint64 atMs, const QString& root);
    void remember(const QString& paneId, qint64 atMs, const QString& root);
    void ran(const QString& paneId, const std::weak_ptr<Run>& run, const QList<proof::Ran>& results, bool shots);
    void stop(const QString& paneId, const QString& why);

    VerifyModel* m_verify;
    Environment m_env;
    QHash<QString, std::shared_ptr<Run>> m_runs;  // by pane
    QList<Sender> m_senders;                      // newest first, at most kMaxSenders
};
