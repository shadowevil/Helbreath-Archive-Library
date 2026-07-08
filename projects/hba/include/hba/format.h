#pragma once

#include <array>
#include <cstdint>
#include <vector>

// On-disk constants and record shapes for the .hba archive format (magic HBA1).
// This header is the code-side mirror of docs/hba/spec.md - every constant here has a
// named counterpart in that document. Nothing is serialized by raw struct copy: the
// archive reader/writer moves each field through explicit little-endian byte IO
// (byte_io.h), so these types describe MEANING, not memory layout.

namespace hb::hba
{

inline constexpr std::array<std::uint8_t, 4> magic = {'H', 'B', 'A', '1'};

inline constexpr std::uint16_t format_version_minor = 0;

// Fixed-size regions (bytes). Frozen: growing a record means a version bump (spec sec 11).
inline constexpr std::size_t header_size = 128;
inline constexpr std::size_t entry_record_size = 80;
inline constexpr std::size_t footer_size = 32;
inline constexpr std::size_t frame_record_size = 12;

// Data blobs start on this boundary so a memory-mapped reader gets aligned payloads.
inline constexpr std::size_t data_alignment = 16;
inline constexpr std::size_t first_data_offset = header_size; // 128

// header.header_flags bits
inline constexpr std::uint16_t header_flag_has_dictionary = 0x0001;
inline constexpr std::uint16_t header_flag_any_encrypted = 0x0002;

// entry.entry_flags bits
inline constexpr std::uint16_t entry_flag_zstd = 0x0001;
inline constexpr std::uint16_t entry_flag_encrypted = 0x0002;
inline constexpr std::uint16_t entry_flag_dict = 0x0004;
inline constexpr std::uint16_t entry_flag_dead = 0x0008;

enum class entry_type : std::uint16_t
{
	data = 0,
	image = 1,
	spritesheet = 2,
	audio = 3,
};

enum class encryption_algo : std::uint32_t
{
	none = 0,
	aes_256_gcm = 1,
	chacha20_poly1305 = 2,
};

enum class kdf_algo : std::uint32_t
{
	none = 0,
	hkdf_sha256 = 1,
	argon2id = 2,
};

enum class audio_codec : std::uint16_t
{
	wav_pcm = 0,
	ogg_vorbis = 1,
};

// The 12-byte frame record (spec sec 5): atlas sample rect + pivot. This is the exact
// (x, y, w, h, pivot_x, pivot_y) model the whole project already speaks.
struct frame
{
	std::uint16_t x = 0;
	std::uint16_t y = 0;
	std::uint16_t w = 0;
	std::uint16_t h = 0;
	std::int16_t pivot_x = 0;
	std::int16_t pivot_y = 0;
};

// Type-specific meta records (spec sec 5), all uncompressed on disk.
struct image_meta
{
	std::uint16_t width = 0;
	std::uint16_t height = 0;
	std::uint16_t logical_w = 0; // on-screen footprint; == width unless HD-baked
	std::uint16_t logical_h = 0;
};

struct spritesheet_meta
{
	std::uint16_t sheet_w = 0;
	std::uint16_t sheet_h = 0;
	std::uint16_t logical_w = 0;
	std::uint16_t logical_h = 0;
	std::vector<frame> frames;
};

struct audio_meta
{
	std::uint32_t sample_rate = 0;
	std::uint16_t channels = 0;
	audio_codec codec = audio_codec::wav_pcm;
	std::uint32_t frame_count = 0; // sample frames; 0 if unknown without decode
};

} // namespace hb::hba
