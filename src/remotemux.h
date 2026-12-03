#pragma once

#include <QByteArray>
#include <QString>
#include <QtEndian>

#include <cstdint>
#include <cstring>

namespace cortlandd {

// Multiplexed stdio framing between RemoteTransport (local Cortland window)
// and `cortlandd --bridge` (remote host over SSH or a future relay).
//
// Wire layout:
//   +-------------------+------------------+------------+----------------------+
//   | length (uint32 BE)| channel (uint32) | op (uint8) | payload (length - 5) |
//   +-------------------+------------------+------------+----------------------+
//
// `Open` carries NO path: the bridge only ever connects to its own
// cortlandd.sock, and `Data` bytes are opaque to the bridge.
enum class MuxOp : uint8_t {
    Open = 0x01,     // C -> S: open a channel to the bridge's cortlandd.sock (empty payload)
    OpenAck = 0x02,  // S -> C: uint8 ok (1/0) + optional UTF-8 error
    Data = 0x03,     // C <-> S: opaque raw bytes for `channel`
    Close = 0x04,    // C <-> S: close `channel`
    Ping = 0x05,     // C <-> S (channel 0): 8-byte timestamp/nonce
    Pong = 0x06,     // C <-> S (channel 0): echoes Ping payload
    Notice = 0x07,   // S -> C (channel 0): UTF-8 warning (e.g. systemd linger off)
};

inline constexpr uint32_t kMaxMuxPayload = 16u * 1024u * 1024u;
inline constexpr qsizetype kMuxChunkSize = 32 * 1024;  // 32 KiB round-robin slice

struct MuxPacket {
    uint32_t channel = 0;
    MuxOp op = MuxOp::Close;
    QByteArray payload;
};

enum class MuxDecodeResult {
    NeedMore,
    Ok,
    Invalid,
};

inline QByteArray encodeMux(uint32_t channel, MuxOp op, const char* data, qsizetype len) {
    const uint32_t bodyLen = uint32_t(5 + len);
    QByteArray out;
    out.resize(9 + len);
    uchar* p = reinterpret_cast<uchar*>(out.data());
    qToBigEndian<uint32_t>(bodyLen, p);
    qToBigEndian<uint32_t>(channel, p + 4);
    p[8] = uint8_t(op);
    if (len > 0 && data) std::memcpy(out.data() + 9, data, size_t(len));
    return out;
}

inline QByteArray encodeMux(uint32_t channel, MuxOp op, const QByteArray& payload = {}) {
    return encodeMux(channel, op, payload.constData(), payload.size());
}

inline QByteArray encodeMuxOpenAck(uint32_t channel, bool ok, const QString& error = {}) {
    const QByteArray errBytes = ok ? QByteArray() : error.toUtf8();
    QByteArray payload;
    payload.resize(1 + errBytes.size());
    payload[0] = ok ? 1 : 0;
    if (!errBytes.isEmpty()) std::memcpy(payload.data() + 1, errBytes.constData(), size_t(errBytes.size()));
    return encodeMux(channel, MuxOp::OpenAck, payload);
}

inline bool decodeMuxOpenAck(const QByteArray& payload, bool& ok, QString& error) {
    if (payload.isEmpty()) return false;
    ok = payload[0] != 0;
    error = (!ok && payload.size() > 1) ? QString::fromUtf8(payload.constData() + 1, payload.size() - 1) : QString();
    return true;
}

inline MuxDecodeResult decodeMux(QByteArray& buffer, MuxPacket& out) {
    if (buffer.size() < 4) return MuxDecodeResult::NeedMore;
    const uint32_t bodyLen = qFromBigEndian<uint32_t>(reinterpret_cast<const uchar*>(buffer.constData()));
    if (bodyLen < 5 || bodyLen > kMaxMuxPayload + 5u) return MuxDecodeResult::Invalid;
    const qsizetype totalLen = 4 + qsizetype(bodyLen);
    if (buffer.size() < totalLen) return MuxDecodeResult::NeedMore;
    const uchar* p = reinterpret_cast<const uchar*>(buffer.constData());
    out.channel = qFromBigEndian<uint32_t>(p + 4);
    out.op = static_cast<MuxOp>(p[8]);
    out.payload = buffer.mid(9, qsizetype(bodyLen) - 5);
    buffer.remove(0, totalLen);
    return MuxDecodeResult::Ok;
}

// Filters which environment variables from a `cortlandd --bridge` SSH session
// are safe to forward into a persistent `systemd-run --user` `cortlandd` unit.
// Skips Cortland internals, shell-instance vars, and SSH/login session-scoped
// variables that go stale once the initial SSH session disconnects.
inline bool shouldForwardSystemdEnvVar(const QString& key) {
    if (key.isEmpty()) return false;
    if (key.startsWith(QLatin1String("CORTLAND_"))) return false;
    if (key.startsWith(QLatin1String("SSH_"))) return false;
    if (key.startsWith(QLatin1String("XDG_SESSION_"))) return false;
    if (key == QLatin1String("MOTD_SHOWN") || key == QLatin1String("TERM") || key == QLatin1String("PWD") ||
        key == QLatin1String("OLDPWD") || key == QLatin1String("SHLVL") || key == QLatin1String("_")) {
        return false;
    }
    return true;
}

enum class BridgeStartMethod {
    Setsid,
    SystemdRun,
};

struct BridgeStartDecision {
    BridgeStartMethod method = BridgeStartMethod::Setsid;
    QString warning;
};

// Pure policy for how `cortlandd --bridge` auto-starts `cortlandd`:
// - Linger=yes: use transient `systemd-run --user` (user@.service survives logout).
// - Linger=no:  use tmux-style detached `setsid` (stays out of user@.service so
//               systemd doesn't stop it ~10s after the last SSH login ends).
// - Warning banner is emitted ONLY when Linger=no AND KillUserProcesses=yes.
inline BridgeStartDecision chooseBridgeStartStrategy(bool linger, bool killUserProcesses,
                                                     const QString& hostName = {}) {
    BridgeStartDecision d;
    if (linger) {
        d.method = BridgeStartMethod::SystemdRun;
        return d;
    }
    d.method = BridgeStartMethod::Setsid;
    if (killUserProcesses) {
        const QString host = hostName.trimmed().isEmpty() ? QStringLiteral("this host") : hostName.trimmed();
        d.warning = QStringLiteral(
                        "This host stops your processes when you log out, so sessions here end when you disconnect. "
                        "To keep them running, run this on %1: loginctl enable-linger")
                        .arg(host);
    }
    return d;
}

}  // namespace cortlandd
