#pragma once

#include <cstddef>
#include <cstdint>
#include <span>
#include <vector>

// Transform primitives used by the .hba pipeline: raw -> zstd (optional shared dictionary)
// -> optional AEAD. Kept behind this small surface so archive.cpp stays readable and the
// one Windows-only translation unit (CNG crypto) is isolated here.

namespace hb::hba
{

inline constexpr int default_zstd_level = 9; // writer default; the level is not part of the format (spec.md sect. 3)

// --- zstd ---------------------------------------------------------------------------

// Compresses raw with zstd. If dictionary is non-empty it is used as a zstd dictionary.
[[nodiscard]] std::vector<std::uint8_t> zstd_compress(std::span<const std::uint8_t> raw, int level,
                                                      std::span<const std::uint8_t> dictionary = {});

// Decompresses exactly raw_size bytes. dictionary must match the one used to compress.
[[nodiscard]] std::vector<std::uint8_t> zstd_decompress(std::span<const std::uint8_t> compressed,
                                                        std::size_t raw_size,
                                                        std::span<const std::uint8_t> dictionary = {});

// Trains a zstd dictionary from the sample payloads. Returns an empty vector if there is
// not enough sample material for zstd to train one (small corpora legitimately yield none).
[[nodiscard]] std::vector<std::uint8_t> zstd_train_dictionary(
	const std::vector<std::vector<std::uint8_t>>& samples, std::size_t dictionary_capacity);

// --- AEAD (AES-256-GCM via Windows CNG) ---------------------------------------------

inline constexpr std::size_t aead_key_size = 32;
inline constexpr std::size_t aead_nonce_size = 12;
inline constexpr std::size_t aead_tag_size = 16;

// Fills out with cryptographically strong random bytes.
void random_bytes(std::span<std::uint8_t> out);

// Encrypts plaintext; returns ciphertext with the 16-byte tag appended. key must be 32
// bytes, nonce 12 bytes. aad is authenticated but not encrypted.
[[nodiscard]] std::vector<std::uint8_t> aead_encrypt(std::span<const std::uint8_t> key,
                                                     std::span<const std::uint8_t> nonce,
                                                     std::span<const std::uint8_t> plaintext,
                                                     std::span<const std::uint8_t> aad);

// Decrypts ciphertext_with_tag (ciphertext || 16-byte tag). Throws std::runtime_error on a
// tag mismatch (wrong key or tampered data).
[[nodiscard]] std::vector<std::uint8_t> aead_decrypt(std::span<const std::uint8_t> key,
                                                     std::span<const std::uint8_t> nonce,
                                                     std::span<const std::uint8_t> ciphertext_with_tag,
                                                     std::span<const std::uint8_t> aad);

} // namespace hb::hba
