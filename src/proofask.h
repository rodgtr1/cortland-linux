#pragma once

#include <QString>

// The person asking for proof, told from the text alone. In its own file so
// that cortland-agent-status, which every hook runs, links this and not the
// rest of proof.cpp. The functions are in namespace proof, with the rest.
namespace proof {

// Whether the request (or a worker's part) asks for proof: "show me it
// works", "prove it", "with proof", ... (not a bare "show me").
bool asksForProof(const QString& text);

// Whether Cortland wrote a prompt rather than the person: a worker's brief
// (taskboard::brief) or an agent's mail (agentmail::wrap). Both can hold
// words that ask for proof.
bool fromCortland(const QString& prompt);

// What a hook tells an agent whose person asked for proof: to send a proof
// card, and where it says how.
QString cardNote();

}  // namespace proof
