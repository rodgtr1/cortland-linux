#pragma once

#include <QString>

// The person asking for proof, told from the text alone. In its own file so
// that cortland-agent-status, which every hook runs, links this and not the
// rest of proof.cpp. The functions are in namespace proof, with the rest.
namespace proof {

// Whether the request (or a worker's part) asks for proof: "show me it
// works", "prove it", "with proof", ... (not a bare "show me").
bool asksForProof(const QString& text);

// How a proof sent back from its card begins (proofcard::sendBackText). Never
// translated: ownWords knows the prompt by it.
QString sentBackStart();

// The person's own words in a prompt. Left out are the complete blocks others'
// words come in: Cortland's envelopes (agentmail::wrap), and Claude Code's
// <agent-message>, <task-notification> and <system-reminder>. Empty when whose
// words are whose can't be told (a block's start or end is missing), and for a
// prompt Cortland typed that quotes other text: a worker's brief, a proof sent
// back, failed checks, or a pull request's failed CI or reviews.
QString ownWords(const QString& prompt);

// Whether the person asks for proof in a prompt, in their own words.
bool personAsksForProof(const QString& prompt);

// What a hook tells an agent whose person asked for proof: to send a proof
// card, and where it says how.
QString cardNote();

// How the JSON gets to `cortland-ctl proof` without a file in the checkout: said
// everywhere Cortland tells an agent how to send proof.
QString inputNote();

}  // namespace proof
