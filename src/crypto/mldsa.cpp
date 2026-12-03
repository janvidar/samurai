/*
 * Copyright (C) 2026 Jan Vidar Krey, janvidar@extatic.org
 * See the file "COPYING" for licensing details.
 */

#include <samurai/crypto/mldsa.h>

#include <openssl/opensslv.h>

#if defined(OPENSSL_VERSION_NUMBER) && !defined(LIBRESSL_VERSION_NUMBER) && OPENSSL_VERSION_NUMBER >= 0x30500000L
#define SAMURAI_HAVE_ML_DSA 1
#endif

#ifdef SAMURAI_HAVE_ML_DSA

#include <openssl/core_names.h>
#include <openssl/evp.h>
#include <openssl/params.h>

#include <memory>

namespace {

constexpr const char* ALGORITHM = "ML-DSA-87";

struct KeyFree { void operator()(EVP_PKEY* key) const { EVP_PKEY_free(key); } };
struct ContextFree { void operator()(EVP_PKEY_CTX* ctx) const { EVP_PKEY_CTX_free(ctx); } };
struct SignatureFree { void operator()(EVP_SIGNATURE* sig) const { EVP_SIGNATURE_free(sig); } };

using Key = std::unique_ptr<EVP_PKEY, KeyFree>;
using Context = std::unique_ptr<EVP_PKEY_CTX, ContextFree>;
using Algorithm = std::unique_ptr<EVP_SIGNATURE, SignatureFree>;

Key fromSeed(const Samurai::Crypto::MlDsa87Seed& seed)
{
	Context ctx(EVP_PKEY_CTX_new_from_name(nullptr, ALGORITHM, nullptr));
	if (!ctx || EVP_PKEY_fromdata_init(ctx.get()) != 1) return nullptr;

	OSSL_PARAM params[] = {
		OSSL_PARAM_construct_octet_string(OSSL_PKEY_PARAM_ML_DSA_SEED,
			const_cast<uint8_t*>(seed.data()), seed.size()),
		OSSL_PARAM_construct_end(),
	};
	EVP_PKEY* key = nullptr;
	if (EVP_PKEY_fromdata(ctx.get(), &key, EVP_PKEY_KEYPAIR, params) != 1) return nullptr;
	return Key(key);
}

}

bool Samurai::Crypto::mlDsa87Available()
{
	return Algorithm(EVP_SIGNATURE_fetch(nullptr, ALGORITHM, nullptr)) != nullptr;
}

bool Samurai::Crypto::mlDsa87Verify(const MlDsa87PublicKey& key, std::span<const uint8_t> message,
                                    const MlDsa87Signature& signature, std::span<const uint8_t> context)
{
	if (context.size() > 255) return false;

	Key pkey(EVP_PKEY_new_raw_public_key_ex(nullptr, ALGORITHM, nullptr, key.data(), key.size()));
	Algorithm algorithm(EVP_SIGNATURE_fetch(nullptr, ALGORITHM, nullptr));
	if (!pkey || !algorithm) return false;
	Context ctx(EVP_PKEY_CTX_new_from_pkey(nullptr, pkey.get(), nullptr));
	if (!ctx) return false;

	/* An empty context is no context: OpenSSL takes a null pointer for that, not an empty string. */
	OSSL_PARAM params[] = {
		OSSL_PARAM_construct_octet_string(OSSL_SIGNATURE_PARAM_CONTEXT_STRING,
			const_cast<uint8_t*>(context.data()), context.size()),
		OSSL_PARAM_construct_end(),
	};
	if (EVP_PKEY_verify_message_init(ctx.get(), algorithm.get(), context.empty() ? nullptr : params) != 1)
		return false;
	return EVP_PKEY_verify(ctx.get(), signature.data(), signature.size(), message.data(), message.size()) == 1;
}

std::optional<Samurai::Crypto::MlDsa87Signature> Samurai::Crypto::mlDsa87Sign(
	const MlDsa87Seed& seed, std::string_view message)
{
	Key pkey = fromSeed(seed);
	Algorithm algorithm(EVP_SIGNATURE_fetch(nullptr, ALGORITHM, nullptr));
	if (!pkey || !algorithm) return std::nullopt;
	Context ctx(EVP_PKEY_CTX_new_from_pkey(nullptr, pkey.get(), nullptr));
	if (!ctx || EVP_PKEY_sign_message_init(ctx.get(), algorithm.get(), nullptr) != 1) return std::nullopt;

	MlDsa87Signature out {};
	size_t length = out.size();
	if (EVP_PKEY_sign(ctx.get(), out.data(), &length,
	                  reinterpret_cast<const unsigned char*>(message.data()), message.size()) != 1
	    || length != out.size())
		return std::nullopt;
	return out;
}

std::optional<Samurai::Crypto::MlDsa87PublicKey> Samurai::Crypto::mlDsa87PublicKey(const MlDsa87Seed& seed)
{
	Key pkey = fromSeed(seed);
	if (!pkey) return std::nullopt;

	MlDsa87PublicKey out {};
	size_t length = out.size();
	if (EVP_PKEY_get_raw_public_key(pkey.get(), out.data(), &length) != 1 || length != out.size())
		return std::nullopt;
	return out;
}

#else

bool Samurai::Crypto::mlDsa87Available() { return false; }

bool Samurai::Crypto::mlDsa87Verify(const MlDsa87PublicKey&, std::span<const uint8_t>,
                                    const MlDsa87Signature&, std::span<const uint8_t>)
{
	return false;
}

std::optional<Samurai::Crypto::MlDsa87Signature> Samurai::Crypto::mlDsa87Sign(const MlDsa87Seed&, std::string_view)
{
	return std::nullopt;
}

std::optional<Samurai::Crypto::MlDsa87PublicKey> Samurai::Crypto::mlDsa87PublicKey(const MlDsa87Seed&)
{
	return std::nullopt;
}

#endif

bool Samurai::Crypto::mlDsa87Verify(const MlDsa87PublicKey& key, std::string_view message,
                                    const MlDsa87Signature& signature)
{
	return mlDsa87Verify(key, std::span<const uint8_t>(
		reinterpret_cast<const uint8_t*>(message.data()), message.size()), signature);
}
