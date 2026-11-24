#include "hba/codec.h"

#include "aead_error.h"

// ZSTD_findDecompressedSize / ZSTD_decompressBound (static-linking-only API) size a blob's output
// before we allocate it. zstd is vendored and linked statically, so that API is available here.
#define ZSTD_STATIC_LINKING_ONLY
#include <zdict.h>
#include <zstd.h>

#include <algorithm>
#include <array>
#include <cerrno>
#include <climits>
#include <format>
#include <stdexcept>

// AES-256-GCM and random bytes, one backend per platform in this file. Windows: CNG (BCrypt), no
// third-party crypto dependency. Elsewhere: OpenSSL libcrypto (EVP) and getrandom(2). Both give the
// same bytes for the same key, nonce, plaintext and AAD (standard AES-256-GCM, 16-byte tag), and
// both check the tag of an empty plaintext. durable_file.cpp (the atomic save's file IO) and
// mounted_file.cpp (a mount's held volumes) are split by platform the same way.
#ifdef _WIN32
#include <windows.h>

#include <bcrypt.h>

#pragma comment(lib, "bcrypt.lib")
#else
#include <openssl/err.h>
#include <openssl/evp.h>
#include <sys/random.h>
#endif

namespace hb::hba
{

#ifdef _WIN32

namespace
{

[[nodiscard]] bool nt_success(NTSTATUS status) { return status >= 0; }

// What BCryptDecrypt returns when a GCM tag does not match (STATUS_AUTH_TAG_MISMATCH in
// ntstatus.h, which windows.h does not bring in): the one status that means "does not
// authenticate" rather than "the call itself failed".
constexpr NTSTATUS status_auth_tag_mismatch = static_cast<NTSTATUS>(0xC000A002L);

void check_nt(NTSTATUS status, const char* what)
{
	if (!nt_success(status))
	{
		throw std::runtime_error(
			std::format("hba crypto: {} failed (0x{:08X})", what, static_cast<std::uint32_t>(status)));
	}
}

// RAII for a CNG AES-GCM key bound to a 32-byte key. Isolated so encrypt/decrypt share it.
class gcm_key
{
public:
	explicit gcm_key(std::span<const std::uint8_t> key)
	{
		if (key.size() != aead_key_size)
		{
			throw std::runtime_error("hba crypto: key must be 32 bytes");
		}
		check_nt(BCryptOpenAlgorithmProvider(&m_alg, BCRYPT_AES_ALGORITHM, nullptr, 0),
		         "open AES provider");
		check_nt(BCryptSetProperty(m_alg, BCRYPT_CHAINING_MODE,
		                           reinterpret_cast<PUCHAR>(const_cast<wchar_t*>(BCRYPT_CHAIN_MODE_GCM)),
		                           sizeof(BCRYPT_CHAIN_MODE_GCM), 0),
		         "set GCM mode");
		check_nt(BCryptGenerateSymmetricKey(m_alg, &m_key, nullptr, 0,
		                                    reinterpret_cast<PUCHAR>(const_cast<std::uint8_t*>(key.data())),
		                                    static_cast<ULONG>(key.size()), 0),
		         "import key");
	}

	~gcm_key()
	{
		if (m_key != nullptr)
		{
			BCryptDestroyKey(m_key);
		}
		if (m_alg != nullptr)
		{
			BCryptCloseAlgorithmProvider(m_alg, 0);
		}
	}

	gcm_key(const gcm_key&) = delete;
	gcm_key& operator=(const gcm_key&) = delete;

	[[nodiscard]] BCRYPT_KEY_HANDLE handle() const { return m_key; }

private:
	BCRYPT_ALG_HANDLE m_alg = nullptr;
	BCRYPT_KEY_HANDLE m_key = nullptr;
};

void fill_auth_info(BCRYPT_AUTHENTICATED_CIPHER_MODE_INFO& info, std::span<const std::uint8_t> nonce,
                    std::span<const std::uint8_t> aad, std::uint8_t* tag, std::size_t tag_size)
{
	BCRYPT_INIT_AUTH_MODE_INFO(info);
	info.pbNonce = const_cast<PUCHAR>(nonce.data());
	info.cbNonce = static_cast<ULONG>(nonce.size());
	info.pbAuthData = aad.empty() ? nullptr : const_cast<PUCHAR>(aad.data());
	info.cbAuthData = static_cast<ULONG>(aad.size());
	info.pbTag = tag;
	info.cbTag = static_cast<ULONG>(tag_size);
}

} // namespace

#else // OpenSSL

namespace
{

// Throws the error for a failed libcrypto call, with its queued reason, and empties the queue so
// a later call does not report this failure as its own.
[[noreturn]] void throw_openssl(const char* what)
{
	const unsigned long code = ERR_get_error();
	ERR_clear_error();
	throw std::runtime_error(std::format("hba crypto: {} failed (OpenSSL 0x{:08X})", what, code));
}

void check_ossl(int result, const char* what)
{
	if (result != 1)
	{
		throw_openssl(what);
	}
}

// EVP_*Update takes an int length: anything larger goes through in pieces of this size.
constexpr std::size_t evp_chunk = 1u << 30;
static_assert(evp_chunk <= static_cast<std::size_t>(INT_MAX));

// RAII for an EVP cipher context set up for AES-256-GCM with a 32-byte key and a 12-byte nonce.
class gcm_context
{
public:
	gcm_context(bool encrypt, std::span<const std::uint8_t> key, std::span<const std::uint8_t> nonce)
		: m_encrypt(encrypt)
	{
		if (key.size() != aead_key_size)
		{
			throw std::runtime_error("hba crypto: key must be 32 bytes");
		}
		m_ctx = EVP_CIPHER_CTX_new();
		if (m_ctx == nullptr)
		{
			throw_openssl("create cipher context");
		}
		try // the destructor does not run for a constructor that throws
		{
			const auto init = encrypt ? EVP_EncryptInit_ex : EVP_DecryptInit_ex;
			check_ossl(init(m_ctx, EVP_aes_256_gcm(), nullptr, nullptr, nullptr), "set GCM mode");
			check_ossl(EVP_CIPHER_CTX_ctrl(m_ctx, EVP_CTRL_GCM_SET_IVLEN, static_cast<int>(nonce.size()), nullptr),
			           "set nonce length");
			check_ossl(init(m_ctx, nullptr, nullptr, key.data(), nonce.data()), "import key");
		}
		catch (...)
		{
			EVP_CIPHER_CTX_free(m_ctx);
			throw;
		}
	}

	~gcm_context() { EVP_CIPHER_CTX_free(m_ctx); }

	gcm_context(const gcm_context&) = delete;
	gcm_context& operator=(const gcm_context&) = delete;

	[[nodiscard]] EVP_CIPHER_CTX* get() const { return m_ctx; }

	// Feeds the AAD (out null) or the text (out the same length as in) through the cipher.
	void update(std::span<const std::uint8_t> in, std::uint8_t* out, const char* what) const
	{
		std::size_t done = 0;
		while (done < in.size())
		{
			const int want = static_cast<int>(std::min(in.size() - done, evp_chunk));
			int produced = 0;
			const int result = m_encrypt
				? EVP_EncryptUpdate(m_ctx, out == nullptr ? nullptr : out + done, &produced, in.data() + done, want)
				: EVP_DecryptUpdate(m_ctx, out == nullptr ? nullptr : out + done, &produced, in.data() + done, want);
			check_ossl(result, what);
			if (out != nullptr && produced != want)
			{
				throw std::runtime_error(std::format("hba crypto: {} produced {} of {} bytes", what, produced, want));
			}
			done += static_cast<std::size_t>(want);
		}
	}

private:
	EVP_CIPHER_CTX* m_ctx = nullptr;
	bool m_encrypt;
};

} // namespace

#endif

std::vector<std::uint8_t> zstd_compress(std::span<const std::uint8_t> raw, int level,
                                        std::span<const std::uint8_t> dictionary)
{
	const std::size_t bound = ZSTD_compressBound(raw.size());
	std::vector<std::uint8_t> out(bound);

	std::size_t written = 0;
	if (dictionary.empty())
	{
		written = ZSTD_compress(out.data(), out.size(), raw.data(), raw.size(), level);
	}
	else
	{
		ZSTD_CCtx* cctx = ZSTD_createCCtx();
		if (cctx == nullptr)
		{
			throw std::runtime_error("hba: ZSTD_createCCtx failed");
		}
		written = ZSTD_compress_usingDict(cctx, out.data(), out.size(), raw.data(), raw.size(),
		                                  dictionary.data(), dictionary.size(), level);
		ZSTD_freeCCtx(cctx);
	}
	if (ZSTD_isError(written) != 0)
	{
		throw std::runtime_error(std::format("hba: zstd compress: {}", ZSTD_getErrorName(written)));
	}
	out.resize(written);
	return out;
}

int zstd_min_level() { return ZSTD_minCLevel(); }

int zstd_max_level() { return ZSTD_maxCLevel(); }

namespace
{

[[noreturn]] void throw_decode_failed(const std::string& detail)
{
	throw std::runtime_error(std::string(zstd_decode_failed_prefix) + detail);
}

} // namespace

std::vector<std::uint8_t> zstd_decompress(std::span<const std::uint8_t> compressed,
                                          std::size_t raw_size,
                                          std::span<const std::uint8_t> dictionary)
{
	// raw_size comes from the index record, so it is checked before it sizes a buffer (spec sect.
	// 10, HBA-0031): the declared content size, when the frames carry one, must equal it, and is
	// rejected before decoding when it does not. A frame that declares none is accepted: it must not
	// promise less than raw_size (the bound), and it is decoded into exactly raw_size bytes, so a
	// frame producing more fails the decode (no room) and one producing fewer fails the length check
	// below. The declared size is summed over every frame in the blob (one, for both toolkit writers).
	const unsigned long long declared = ZSTD_findDecompressedSize(compressed.data(), compressed.size());
	if (declared == ZSTD_CONTENTSIZE_ERROR)
	{
		throw_decode_failed("not a valid zstd frame (corrupt entry)");
	}
	if (declared != ZSTD_CONTENTSIZE_UNKNOWN)
	{
		if (declared != raw_size)
		{
			throw_decode_failed(
				std::format("declared content size {} != raw_size {} (corrupt entry)", declared, raw_size));
		}
	}
	else
	{
		const unsigned long long bound = ZSTD_decompressBound(compressed.data(), compressed.size());
		if (bound == ZSTD_CONTENTSIZE_ERROR || raw_size > bound)
		{
			throw_decode_failed(
				std::format("raw_size {} exceeds what the frame (no declared size) can produce (corrupt entry)", raw_size));
		}
	}
	std::vector<std::uint8_t> out(raw_size);
	std::size_t written = 0;
	if (dictionary.empty())
	{
		written = ZSTD_decompress(out.data(), out.size(), compressed.data(), compressed.size());
	}
	else
	{
		ZSTD_DCtx* dctx = ZSTD_createDCtx();
		if (dctx == nullptr)
		{
			throw std::runtime_error("hba: ZSTD_createDCtx failed");
		}
		written = ZSTD_decompress_usingDict(dctx, out.data(), out.size(), compressed.data(),
		                                    compressed.size(), dictionary.data(), dictionary.size());
		ZSTD_freeDCtx(dctx);
	}
	if (ZSTD_isError(written) != 0)
	{
		throw_decode_failed(std::format("{} (corrupt entry; a frame larger than raw_size {} fails here)",
		                                ZSTD_getErrorName(written), raw_size));
	}
	if (written != raw_size)
	{
		throw_decode_failed(std::format("the frame produced {} bytes, raw_size is {} (corrupt entry)", written, raw_size));
	}
	return out;
}

std::vector<std::uint8_t> zstd_train_dictionary(const std::vector<std::vector<std::uint8_t>>& samples,
                                                std::size_t dictionary_capacity)
{
	std::vector<std::uint8_t> concatenated;
	std::vector<std::size_t> sizes;
	sizes.reserve(samples.size());
	for (const auto& sample : samples)
	{
		concatenated.insert(concatenated.end(), sample.begin(), sample.end());
		sizes.push_back(sample.size());
	}
	return zstd_train_dictionary(concatenated, sizes, dictionary_capacity);
}

std::vector<std::uint8_t> zstd_train_dictionary(std::span<const std::uint8_t> concatenated,
                                                std::span<const std::size_t> sample_sizes,
                                                std::size_t dictionary_capacity)
{
	if (concatenated.empty() || sample_sizes.size() < 4)
	{
		return {}; // zstd needs a handful of samples to train anything useful
	}

	std::vector<std::uint8_t> dictionary(dictionary_capacity);
	const std::size_t written = ZDICT_trainFromBuffer(dictionary.data(), dictionary.size(),
	                                                  concatenated.data(), sample_sizes.data(),
	                                                  static_cast<unsigned>(sample_sizes.size()));
	if (ZDICT_isError(written) != 0)
	{
		// Not fatal: too little / too uniform sample material simply yields no dictionary.
		return {};
	}
	dictionary.resize(written);
	return dictionary;
}

#ifdef _WIN32

void random_bytes(std::span<std::uint8_t> out)
{
	check_nt(BCryptGenRandom(nullptr, out.data(), static_cast<ULONG>(out.size()),
	                         BCRYPT_USE_SYSTEM_PREFERRED_RNG),
	         "random bytes");
}

std::vector<std::uint8_t> aead_encrypt(std::span<const std::uint8_t> key,
                                       std::span<const std::uint8_t> nonce,
                                       std::span<const std::uint8_t> plaintext,
                                       std::span<const std::uint8_t> aad)
{
	if (nonce.size() != aead_nonce_size)
	{
		throw std::runtime_error("hba crypto: nonce must be 12 bytes");
	}
	const gcm_key key_handle(key);

	std::vector<std::uint8_t> out(plaintext.size() + aead_tag_size);
	std::array<std::uint8_t, aead_tag_size> tag{};

	BCRYPT_AUTHENTICATED_CIPHER_MODE_INFO info;
	fill_auth_info(info, nonce, aad, tag.data(), tag.size());

	ULONG produced = 0;
	check_nt(BCryptEncrypt(key_handle.handle(), const_cast<PUCHAR>(plaintext.data()),
	                       static_cast<ULONG>(plaintext.size()), &info, nullptr, 0, out.data(),
	                       static_cast<ULONG>(plaintext.size()), &produced, 0),
	         "encrypt");
	std::copy(tag.begin(), tag.end(), out.begin() + static_cast<std::ptrdiff_t>(plaintext.size()));
	return out;
}

std::vector<std::uint8_t> aead_decrypt(std::span<const std::uint8_t> key,
                                       std::span<const std::uint8_t> nonce,
                                       std::span<const std::uint8_t> ciphertext_with_tag,
                                       std::span<const std::uint8_t> aad)
{
	if (nonce.size() != aead_nonce_size)
	{
		throw std::runtime_error("hba crypto: nonce must be 12 bytes");
	}
	if (ciphertext_with_tag.size() < aead_tag_size)
	{
		throw std::runtime_error("hba crypto: ciphertext too short for a tag");
	}
	const std::size_t cipher_size = ciphertext_with_tag.size() - aead_tag_size;
	const gcm_key key_handle(key);

	std::array<std::uint8_t, aead_tag_size> tag{};
	std::copy(ciphertext_with_tag.begin() + static_cast<std::ptrdiff_t>(cipher_size),
	          ciphertext_with_tag.end(), tag.begin());

	BCRYPT_AUTHENTICATED_CIPHER_MODE_INFO info;
	fill_auth_info(info, nonce, aad, tag.data(), tag.size());

	// An empty plaintext (a zero-length entry) still has a tag to check. Given null data pointers,
	// BCryptDecrypt returns success without checking it, so any key "authenticated" an empty
	// entry (HBA-0060); point both buffers at a dummy byte instead (lengths stay 0).
	std::vector<std::uint8_t> out(cipher_size);
	std::uint8_t empty_dummy = 0;
	PUCHAR input = const_cast<PUCHAR>(ciphertext_with_tag.data());
	PUCHAR output = out.data();
	if (cipher_size == 0)
	{
		input = &empty_dummy;
		output = &empty_dummy;
	}
	ULONG produced = 0;
	const NTSTATUS status =
		BCryptDecrypt(key_handle.handle(), input, static_cast<ULONG>(cipher_size), &info, nullptr, 0, output,
		              static_cast<ULONG>(cipher_size), &produced, 0);
	if (status == status_auth_tag_mismatch)
	{
		throw detail::aead_authentication_failed("hba crypto: decrypt/authentication failed (wrong key or tampered)");
	}
	check_nt(status, "decrypt");
	return out;
}

#else // OpenSSL

// getrandom(2): the kernel's CSPRNG, blocking only until it is seeded at boot. A large request can
// return short or be interrupted; both are retried.
void random_bytes(std::span<std::uint8_t> out)
{
	std::size_t done = 0;
	while (done < out.size())
	{
		const ssize_t got = ::getrandom(out.data() + done, out.size() - done, 0);
		if (got < 0)
		{
			if (errno == EINTR)
			{
				continue;
			}
			throw std::runtime_error(std::format("hba crypto: random bytes failed (errno {})", errno));
		}
		done += static_cast<std::size_t>(got);
	}
}

std::vector<std::uint8_t> aead_encrypt(std::span<const std::uint8_t> key,
                                       std::span<const std::uint8_t> nonce,
                                       std::span<const std::uint8_t> plaintext,
                                       std::span<const std::uint8_t> aad)
{
	if (nonce.size() != aead_nonce_size)
	{
		throw std::runtime_error("hba crypto: nonce must be 12 bytes");
	}
	const gcm_context context(true, key, nonce);

	std::vector<std::uint8_t> out(plaintext.size() + aead_tag_size);
	context.update(aad, nullptr, "encrypt");
	context.update(plaintext, out.data(), "encrypt");
	int produced = 0;
	check_ossl(EVP_EncryptFinal_ex(context.get(), out.data() + plaintext.size(), &produced), "encrypt");
	if (produced != 0)
	{
		throw std::runtime_error("hba crypto: encrypt produced trailing bytes");
	}
	check_ossl(EVP_CIPHER_CTX_ctrl(context.get(), EVP_CTRL_GCM_GET_TAG, static_cast<int>(aead_tag_size),
	                               out.data() + plaintext.size()),
	           "encrypt");
	return out;
}

std::vector<std::uint8_t> aead_decrypt(std::span<const std::uint8_t> key,
                                       std::span<const std::uint8_t> nonce,
                                       std::span<const std::uint8_t> ciphertext_with_tag,
                                       std::span<const std::uint8_t> aad)
{
	if (nonce.size() != aead_nonce_size)
	{
		throw std::runtime_error("hba crypto: nonce must be 12 bytes");
	}
	if (ciphertext_with_tag.size() < aead_tag_size)
	{
		throw std::runtime_error("hba crypto: ciphertext too short for a tag");
	}
	const std::size_t cipher_size = ciphertext_with_tag.size() - aead_tag_size;
	const gcm_context context(false, key, nonce);

	std::array<std::uint8_t, aead_tag_size> tag{};
	std::copy(ciphertext_with_tag.begin() + static_cast<std::ptrdiff_t>(cipher_size),
	          ciphertext_with_tag.end(), tag.begin());

	std::vector<std::uint8_t> out(cipher_size);
	context.update(aad, nullptr, "decrypt");
	context.update(ciphertext_with_tag.first(cipher_size), out.data(), "decrypt");
	check_ossl(EVP_CIPHER_CTX_ctrl(context.get(), EVP_CTRL_GCM_SET_TAG, static_cast<int>(tag.size()), tag.data()),
	           "decrypt");
	// The tag is checked here, by Final, and only here: it runs for an empty plaintext (a zero-length
	// entry) as for any other, so a wrong key never "authenticates" an empty entry (HBA-0060). Final
	// failing is the one result that means "does not authenticate"; every other failure above stays
	// a plain runtime_error. A dummy byte stands in for the output pointer: GCM writes nothing there.
	std::uint8_t final_dummy = 0;
	int produced = 0;
	if (EVP_DecryptFinal_ex(context.get(), &final_dummy, &produced) != 1)
	{
		ERR_clear_error();
		std::fill(out.begin(), out.end(), std::uint8_t{0}); // never hand back unauthenticated plaintext
		throw detail::aead_authentication_failed("hba crypto: decrypt/authentication failed (wrong key or tampered)");
	}
	return out;
}

#endif

} // namespace hb::hba
