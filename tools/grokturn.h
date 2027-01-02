#pragma once

#include "telemetrycore.h"

#include <QString>
#include <optional>

// Grok's usage for the turn a Stop hook ends. Grok adds the turn to its
// transcript (updates.jsonl), and then writes signals.json beside it, only
// after its Stop hooks have returned, so it has to be waited for
// (docs/protocol.md §7.6).
namespace grokturn {

// Which signals.json is there: another once Grok writes it again.
struct SignalsFile {
    qint64 inode = 0, size = -1, modifiedNs = 0;
    bool operator==(const SignalsFile&) const = default;
};
SignalsFile signalsFile(const QString& transcriptPath);

// Waits until the turn that answered `promptId` is in the transcript and
// signals.json was written after it, for `timeoutMs` at most, and returns the
// session's usage as it then is, whether or not they came. `before` is the
// signals.json that was there as the hook ran. Unset when the transcript
// couldn't be read to its end.
std::optional<telemetry::TranscriptUsage> await(const QString& transcriptPath, const QString& promptId,
                                                const SignalsFile& before, int timeoutMs);

} // namespace grokturn
