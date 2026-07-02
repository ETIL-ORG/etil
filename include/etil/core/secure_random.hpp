// Copyright (c) 2026 Mark Deazley. All rights reserved.
// SPDX-License-Identifier: BSD-3-Clause
#pragma once

#include <cstddef>
#include <cstdint>
#include <string>

namespace etil::core {

/// Fill @p out with @p len cryptographically secure random bytes.
///
/// Backed by the OS CSPRNG (getrandom(2), falling back to /dev/urandom).
/// This is the single source of unpredictable bytes for security-sensitive
/// values (session IDs, HMAC keys, request IDs). Never expand a small seed
/// through a non-cryptographic PRNG such as std::mt19937 for these — the
/// whole point is that the output must not be predictable from observed
/// samples. Aborts the process if the OS entropy source cannot be read,
/// since silently continuing with weak randomness is worse than failing.
void secure_random_bytes(void* out, size_t len);

/// Return @p len secure random bytes as lowercase hex (2*len chars).
std::string secure_random_hex(size_t len);

/// Generate a random (version-4, variant-1) UUID string in canonical
/// 8-4-4-4-12 hyphenated form using CSPRNG bytes.
std::string secure_uuid_v4();

} // namespace etil::core
