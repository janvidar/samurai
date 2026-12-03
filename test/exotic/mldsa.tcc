/*
 * Copyright (C) 2026 Jan Vidar Krey, janvidar@extatic.org
 * See the file "COPYING" for licensing details.
 */

#include <samurai/crypto/mldsa.h>

#include "mldsa87_vectors.h"

#include <string>
#include <string_view>
#include <vector>
#include <stdint.h>

namespace {

std::vector<uint8_t> mldsa_bytes(std::string_view text)
{
	std::vector<uint8_t> out;
	for (size_t n = 0; 2 * n + 1 < text.size(); n++)
		out.push_back((uint8_t) std::stoi(std::string(text.substr(2 * n, 2)), nullptr, 16));
	return out;
}

template<typename Array>
Array mldsa_array(std::string_view text)
{
	Array out {};
	const std::vector<uint8_t> bytes = mldsa_bytes(text);
	if (bytes.size() == out.size()) std::copy(bytes.begin(), bytes.end(), out.begin());
	return out;
}

using Samurai::Crypto::MlDsa87PublicKey;
using Samurai::Crypto::MlDsa87Signature;
using Samurai::Crypto::MlDsa87Seed;

const auto MLDSA_SEED      = mldsa_array<MlDsa87Seed>(MLDSA_KEYGEN_SEED);
const auto MLDSA_SEED_KEY  = mldsa_array<MlDsa87PublicKey>(MLDSA_KEYGEN_KEY);
const auto MLDSA_KEY       = mldsa_array<MlDsa87PublicKey>(MLDSA_VALID_KEY);
const auto MLDSA_MESSAGE   = mldsa_bytes(MLDSA_VALID_MESSAGE);
const auto MLDSA_CONTEXT   = mldsa_bytes(MLDSA_VALID_CONTEXT);
const auto MLDSA_SIGNATURE = mldsa_array<MlDsa87Signature>(MLDSA_VALID_SIGNATURE);

const std::string MLDSA_FEED = "quickdc-update 1\nchannel test\n";

}

#define MLDSA_NEEDED() \
	do { if (!Samurai::Crypto::mlDsa87Available()) EXO_SKIP("the TLS library has no ML-DSA"); } while (0)

EXO_TEST(mldsa_without_it_nothing_verifies_and_nothing_is_signed,
{
	if (Samurai::Crypto::mlDsa87Available()) EXO_SKIP("the TLS library has ML-DSA");
	return !Samurai::Crypto::mlDsa87Verify(MLDSA_KEY, MLDSA_MESSAGE, MLDSA_SIGNATURE, MLDSA_CONTEXT)
		&& !Samurai::Crypto::mlDsa87Sign(MLDSA_SEED, MLDSA_FEED)
		&& !Samurai::Crypto::mlDsa87PublicKey(MLDSA_SEED);
});

EXO_TEST(mldsa_the_vectors_are_whole,
{
	/* A short hex string would leave a zeroed array, and a test that passes for nothing. */
	return mldsa_bytes(MLDSA_KEYGEN_KEY).size() == MLDSA_SEED_KEY.size()
		&& mldsa_bytes(MLDSA_VALID_KEY).size() == MLDSA_KEY.size()
		&& mldsa_bytes(MLDSA_VALID_SIGNATURE).size() == MLDSA_SIGNATURE.size()
		&& mldsa_bytes(MLDSA_CHANGED_SIGNATURE).size() == MLDSA_SIGNATURE.size()
		&& MLDSA_MESSAGE.size() == 7096 && MLDSA_CONTEXT.size() == 116;
});

EXO_TEST(mldsa_a_seed_makes_its_published_key,
{
	MLDSA_NEEDED();
	return Samurai::Crypto::mlDsa87PublicKey(MLDSA_SEED) == MLDSA_SEED_KEY;
});

EXO_TEST(mldsa_the_published_signature_verifies,
{
	MLDSA_NEEDED();
	return Samurai::Crypto::mlDsa87Verify(MLDSA_KEY, MLDSA_MESSAGE, MLDSA_SIGNATURE, MLDSA_CONTEXT);
});

EXO_TEST(mldsa_the_published_signature_of_a_changed_message_does_not_verify,
{
	MLDSA_NEEDED();
	return !Samurai::Crypto::mlDsa87Verify(mldsa_array<MlDsa87PublicKey>(MLDSA_CHANGED_KEY),
		mldsa_bytes(MLDSA_CHANGED_MESSAGE), mldsa_array<MlDsa87Signature>(MLDSA_CHANGED_SIGNATURE),
		mldsa_bytes(MLDSA_CHANGED_CONTEXT));
});

EXO_TEST(mldsa_without_its_context_the_signature_does_not_verify,
{
	MLDSA_NEEDED();
	return !Samurai::Crypto::mlDsa87Verify(MLDSA_KEY, MLDSA_MESSAGE, MLDSA_SIGNATURE);
});

EXO_TEST(mldsa_another_message_does_not_verify,
{
	MLDSA_NEEDED();
	std::vector<uint8_t> changed = MLDSA_MESSAGE;
	changed.back() ^= 0x01;
	return !Samurai::Crypto::mlDsa87Verify(MLDSA_KEY, changed, MLDSA_SIGNATURE, MLDSA_CONTEXT);
});

EXO_TEST(mldsa_another_key_does_not_verify,
{
	MLDSA_NEEDED();
	return !Samurai::Crypto::mlDsa87Verify(MLDSA_SEED_KEY, MLDSA_MESSAGE, MLDSA_SIGNATURE, MLDSA_CONTEXT);
});

EXO_TEST(mldsa_a_changed_signature_does_not_verify,
{
	MLDSA_NEEDED();
	/* Every seventh byte and the last: each bit flipped is a forgery to refuse. */
	std::vector<size_t> positions;
	for (size_t n = 0; n < MLDSA_SIGNATURE.size(); n += 7) positions.push_back(n);
	positions.push_back(MLDSA_SIGNATURE.size() - 1);
	for (const size_t n : positions)
	{
		auto changed = MLDSA_SIGNATURE;
		changed[n] ^= 0x01;
		if (Samurai::Crypto::mlDsa87Verify(MLDSA_KEY, MLDSA_MESSAGE, changed, MLDSA_CONTEXT)) return false;
	}
	return true;
});

EXO_TEST(mldsa_a_context_longer_than_the_standard_allows_does_not_verify,
{
	MLDSA_NEEDED();
	const std::vector<uint8_t> context(256, 0x61);
	return !Samurai::Crypto::mlDsa87Verify(MLDSA_KEY, MLDSA_MESSAGE, MLDSA_SIGNATURE, context);
});

EXO_TEST(mldsa_what_it_signs_it_verifies,
{
	MLDSA_NEEDED();
	const auto signature = Samurai::Crypto::mlDsa87Sign(MLDSA_SEED, MLDSA_FEED);
	return signature && Samurai::Crypto::mlDsa87Verify(MLDSA_SEED_KEY, MLDSA_FEED, *signature);
});

EXO_TEST(mldsa_no_two_signatures_are_alike_and_both_verify,
{
	MLDSA_NEEDED();
	const auto first = Samurai::Crypto::mlDsa87Sign(MLDSA_SEED, MLDSA_FEED);
	const auto second = Samurai::Crypto::mlDsa87Sign(MLDSA_SEED, MLDSA_FEED);
	return first && second && *first != *second
		&& Samurai::Crypto::mlDsa87Verify(MLDSA_SEED_KEY, MLDSA_FEED, *first)
		&& Samurai::Crypto::mlDsa87Verify(MLDSA_SEED_KEY, MLDSA_FEED, *second);
});

EXO_TEST(mldsa_what_it_signs_does_not_verify_for_another_message,
{
	MLDSA_NEEDED();
	const auto signature = Samurai::Crypto::mlDsa87Sign(MLDSA_SEED, MLDSA_FEED);
	return signature && !Samurai::Crypto::mlDsa87Verify(MLDSA_SEED_KEY, MLDSA_FEED + "x", *signature);
});
