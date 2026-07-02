// Copyright (c) 2026 Mark Deazley. All rights reserved.
// SPDX-License-Identifier: BSD-3-Clause

#include "etil/core/secure_random.hpp"

#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <mutex>

#if defined(__linux__)
#include <sys/random.h>  // getrandom
#include <errno.h>
#endif

namespace etil::core {

namespace {

// Fallback: read from /dev/urandom. Used only if getrandom is unavailable
// or returns ENOSYS on an old kernel.
bool read_dev_urandom(unsigned char* p, size_t n) {
    FILE* f = std::fopen("/dev/urandom", "rb");
    if (!f) return false;
    size_t got = std::fread(p, 1, n, f);
    std::fclose(f);
    return got == n;
}

} // namespace

void secure_random_bytes(void* out, size_t len) {
    auto* p = static_cast<unsigned char*>(out);
    size_t off = 0;

#if defined(__linux__)
    while (off < len) {
        ssize_t r = getrandom(p + off, len - off, 0);
        if (r < 0) {
            if (errno == EINTR) continue;
            break;  // ENOSYS or other — fall through to /dev/urandom
        }
        off += static_cast<size_t>(r);
    }
    if (off == len) return;
#endif

    if (!read_dev_urandom(p + off, len - off)) {
        // A security-sensitive caller cannot proceed without real entropy.
        std::fprintf(stderr,
                     "FATAL: secure_random_bytes: no CSPRNG source available\n");
        std::abort();
    }
}

std::string secure_random_hex(size_t len) {
    static const char hex[] = "0123456789abcdef";
    std::string bytes(len, '\0');
    secure_random_bytes(bytes.data(), len);
    std::string out(len * 2, '0');
    for (size_t i = 0; i < len; ++i) {
        unsigned char b = static_cast<unsigned char>(bytes[i]);
        out[2 * i] = hex[b >> 4];
        out[2 * i + 1] = hex[b & 0x0F];
    }
    return out;
}

std::string secure_uuid_v4() {
    unsigned char b[16];
    secure_random_bytes(b, sizeof(b));
    // Set version (4) and variant (10xx) bits per RFC 4122.
    b[6] = static_cast<unsigned char>((b[6] & 0x0F) | 0x40);
    b[8] = static_cast<unsigned char>((b[8] & 0x3F) | 0x80);

    static const char hex[] = "0123456789abcdef";
    std::string uuid(36, '-');
    int bi = 0;
    for (int i = 0; i < 36; ++i) {
        if (i == 8 || i == 13 || i == 18 || i == 23) continue;  // dashes
        unsigned char v = static_cast<unsigned char>(b[bi / 2]);
        uuid[i] = (bi % 2 == 0) ? hex[v >> 4] : hex[v & 0x0F];
        ++bi;
    }
    return uuid;
}

} // namespace etil::core
