/*
 * Copyright (C) 2026 Jan Vidar Krey, janvidar@extatic.org
 * See the file "COPYING" for licensing details.
 */

#ifndef HAVE_SAMURAI_MLDSA_H
#define HAVE_SAMURAI_MLDSA_H

#include <array>
#include <cstdint>
#include <optional>
#include <span>
#include <string_view>

namespace Samurai {
namespace Crypto {

/** ML-DSA-87 (FIPS 204), pure, as a public key, a signature and the private seed hold it. */
using MlDsa87PublicKey = std::array<uint8_t, 2592>;
using MlDsa87Signature = std::array<uint8_t, 4627>;
using MlDsa87Seed      = std::array<uint8_t, 32>;

/**
 * Whether the TLS library has ML-DSA: OpenSSL 3.5 or newer, at build time and at
 * run time. Without it nothing verifies and nothing is signed.
 */
bool mlDsa87Available();

/** Whether 'signature' is 'key''s over exactly 'message', with 'context' (FIPS 204 ctx, at most 255 bytes). */
bool mlDsa87Verify(const MlDsa87PublicKey& key, std::span<const uint8_t> message,
                   const MlDsa87Signature& signature, std::span<const uint8_t> context = {});

bool mlDsa87Verify(const MlDsa87PublicKey& key, std::string_view message,
                   const MlDsa87Signature& signature);

/**
 * A signature by the key 'seed' makes, hedged with fresh randomness, so no two are
 * alike. For a tool that signs and for tests; empty if the TLS library refused.
 */
std::optional<MlDsa87Signature> mlDsa87Sign(const MlDsa87Seed& seed, std::string_view message);

/** The public key 'seed' makes; empty if the TLS library refused. */
std::optional<MlDsa87PublicKey> mlDsa87PublicKey(const MlDsa87Seed& seed);

}
}

#endif // HAVE_SAMURAI_MLDSA_H
