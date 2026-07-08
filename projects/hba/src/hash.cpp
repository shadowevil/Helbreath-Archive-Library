#include "hba/hash.h"

// hash.cpp is the single translation unit that pulls in xxHash. XXH_INLINE_ALL emits the
// whole implementation with internal linkage here (and enables the struct visibility the
// one-shot API needs), so no separate implementation TU is required. Vendored third-party
// code builds at a relaxed warning level via the .vcxproj per-file setting, never via
// in-source pragmas (coding standards).
#define XXH_INLINE_ALL
#include <xxhash.h>

namespace hb::hba
{

std::uint64_t hash_name(std::span<const std::uint8_t> bytes)
{
	return XXH3_64bits(bytes.data(), bytes.size());
}

std::uint64_t hash_name(std::string_view path)
{
	return XXH3_64bits(path.data(), path.size());
}

content_digest hash_content(std::span<const std::uint8_t> bytes)
{
	const XXH128_hash_t digest = XXH3_128bits(bytes.data(), bytes.size());

	// Canonical form: low64 little-endian, then high64 little-endian (spec sec 4).
	content_digest out{};
	for (int i = 0; i < 8; ++i)
	{
		out[static_cast<std::size_t>(i)] = static_cast<std::uint8_t>((digest.low64 >> (i * 8)) & 0xFF);
		out[static_cast<std::size_t>(i + 8)] = static_cast<std::uint8_t>((digest.high64 >> (i * 8)) & 0xFF);
	}
	return out;
}

} // namespace hb::hba
