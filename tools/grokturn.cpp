#include "grokturn.h"

#include <QDeadlineTimer>
#include <QFile>
#include <QFileInfo>
#include <QThread>
#include <sys/stat.h>

namespace grokturn {
namespace {

constexpr int kPollMs = 25;
// How long a signals.json that changed since the hook ran, but isn't newer than
// the transcript, is given to change again: Grok may have added to the
// transcript after writing both.
constexpr int kSettleMs = 500;
constexpr qint64 kChunk = 1 << 16;

qint64 modifiedNs(const struct stat& st) { return qint64(st.st_mtim.tv_sec) * 1'000'000'000 + st.st_mtim.tv_nsec; }

// Reads a transcript as it grows, each line once.
class Tail {
public:
    explicit Tail(const QString& path) : m_path(path) {}

    // Reads what was added. False if that wasn't all of it.
    bool read(const QDeadlineTimer& deadline) {
        QFile file(m_path);
        struct stat st {};
        if (!file.open(QIODevice::ReadOnly) || fstat(file.handle(), &st) != 0) return false;
        if (st.st_ino != m_inode || st.st_size < m_read) {  // another file now
            m_inode = st.st_ino;
            m_read = 0;
            m_partial.clear();
            m_usage = telemetry::TranscriptAggregator(telemetry::Agent::Grok);
        }
        if (!file.seek(m_read)) return false;
        for (;;) {
            const QByteArray chunk = file.read(kChunk);
            if (chunk.isEmpty()) break;
            m_read += chunk.size();
            qsizetype start = 0;
            for (qsizetype end; (end = chunk.indexOf('\n', start)) >= 0; start = end + 1) {
                m_partial.append(QByteArrayView(chunk).sliced(start, end - start));
                m_usage.addLine(m_partial);
                m_partial.clear();
            }
            m_partial.append(QByteArrayView(chunk).sliced(start));
            if (deadline.hasExpired() && !file.atEnd()) return false;
        }
        if (fstat(file.handle(), &st) == 0) m_modifiedNs = ::grokturn::modifiedNs(st);
        return true;
    }
    bool saw(const QString& promptId) const { return m_usage.sawGrokTurn(promptId); }
    qint64 modifiedNs() const { return m_modifiedNs; }
    telemetry::TranscriptUsage usage(const QJsonObject& signalsObject) const {
        telemetry::TranscriptAggregator all = m_usage;
        all.addLine(m_partial);  // a last line without its newline, if it's whole
        all.setGrokSignals(signalsObject);
        return all.result();
    }

private:
    QString m_path;
    ino_t m_inode = 0;
    qint64 m_read = 0;
    qint64 m_modifiedNs = 0;
    QByteArray m_partial;
    telemetry::TranscriptAggregator m_usage{telemetry::Agent::Grok};
};

} // namespace

SignalsFile signalsFile(const QString& transcriptPath) {
    struct stat st {};
    if (::stat(QFile::encodeName(QFileInfo(transcriptPath).path() + QStringLiteral("/signals.json")).constData(), &st) != 0)
        return {};
    return {qint64(st.st_ino), qint64(st.st_size), modifiedNs(st)};
}

std::optional<telemetry::TranscriptUsage> await(const QString& transcriptPath, const QString& promptId,
                                                const SignalsFile& before, int timeoutMs) {
    const QDeadlineTimer deadline(timeoutMs);
    Tail tail(transcriptPath);
    bool whole = false;
    std::optional<qint64> turnNs;  // the transcript's time once the turn was in it
    QDeadlineTimer settled;
    QJsonObject signalsObject;
    for (;;) {
        whole = tail.read(deadline);
        if (!turnNs && tail.saw(promptId)) {
            turnNs = tail.modifiedNs();
            settled.setRemainingTime(kSettleMs);
        }
        const SignalsFile now = signalsFile(transcriptPath);
        // Empty while Grok is halfway through writing it.
        if (const QJsonObject read = telemetry::grokSignals(transcriptPath); !read.isEmpty()) {
            signalsObject = read;
            if (turnNs && now != before && (now.modifiedNs >= *turnNs || settled.hasExpired())) break;
        }
        if (deadline.hasExpired()) break;
        QThread::msleep(kPollMs);
    }
    if (!whole) return std::nullopt;
    return tail.usage(signalsObject);
}

} // namespace grokturn
