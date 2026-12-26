#pragma once

// One direction of a connection passed between two non-blocking sockets, for
// EgressProxy and cortland-sandbox-net. Reads only once what it read before has
// gone out, so a slow reader slows the sender and nothing piles up. The end of
// one side's data is passed on alone: the other direction carries on.

#include <cerrno>
#include <cstddef>
#include <memory>
#include <sys/socket.h>

class Relay {
public:
    static constexpr size_t kSize = 64 * 1024;

    // Moves what it can without blocking. True if anything moved.
    bool pump(int from, int to) {
        bool moved = false;
        // Not for ever: one busy connection mustn't hold up the rest.
        for (int round = 0; round < 8 && !m_done; ++round) {
            if (m_begin == m_end && !m_ended) {
                if (!m_buffer) m_buffer = std::make_unique<char[]>(kSize);
                const ssize_t n = ::recv(from, m_buffer.get(), kSize, 0);
                if (n < 0 && errno == EINTR) continue;
                if (n < 0 && (errno == EAGAIN || errno == EWOULDBLOCK)) break;
                m_begin = 0;
                m_end = n > 0 ? size_t(n) : 0;
                m_ended = n <= 0;  // the end, or a broken connection
                m_read += m_end;
            }
            while (m_begin < m_end) {
                const ssize_t n = ::send(to, m_buffer.get() + m_begin, m_end - m_begin, MSG_NOSIGNAL);
                if (n < 0 && errno == EINTR) continue;
                if (n < 0 && (errno == EAGAIN || errno == EWOULDBLOCK)) return moved;
                if (n < 0) {  // nobody takes it any more
                    m_begin = m_end = 0;
                    m_ended = true;
                    break;
                }
                m_begin += size_t(n);
                moved = true;
            }
            if (m_ended) {
                ::shutdown(to, SHUT_WR);
                m_done = true;
                moved = true;
            }
        }
        return moved;
    }

    // To be sent before anything read; at most kSize, and only at the start.
    void preload(const char* data, size_t size) {
        if (!m_buffer) m_buffer = std::make_unique<char[]>(kSize);
        for (m_end = 0; m_end < size && m_end < kSize; ++m_end) m_buffer[m_end] = data[m_end];
    }

    bool wantsRead() const { return !m_ended && m_begin == m_end; }
    bool wantsWrite() const { return m_begin < m_end; }
    bool done() const { return m_done; }
    // Bytes read so far, what was preloaded aside.
    size_t bytesRead() const { return m_read; }

private:
    std::unique_ptr<char[]> m_buffer;
    size_t m_begin = 0, m_end = 0;
    size_t m_read = 0;
    bool m_ended = false;  // nothing more to read
    bool m_done = false;   // and all of it passed on
};
