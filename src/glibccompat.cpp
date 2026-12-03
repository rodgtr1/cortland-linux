// Compatibility shims for building cortlandd against glibc < 2.36 (e.g. Ubuntu
// 22.04 / glibc 2.35). Compiles to an empty translation unit on glibc >= 2.36.

#include <features.h>

#if defined(__GLIBC__) && !__GLIBC_PREREQ(2, 36)

#include <cerrno>
#include <cstddef>
#include <cstdlib>
#include <sys/random.h>

extern "C" void arc4random_buf(void* buf, size_t nbytes) {
    unsigned char* p = static_cast<unsigned char*>(buf);
    size_t remaining = nbytes;
    while (remaining > 0) {
        const ssize_t got = ::getrandom(p, remaining, 0);
        if (got > 0) {
            p += size_t(got);
            remaining -= size_t(got);
            continue;
        }
        if (got < 0 && errno == EINTR) continue;
        // arc4random_buf() is specified to never fail.
        std::abort();
    }
}

#endif
