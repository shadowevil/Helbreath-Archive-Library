#include "hba/archive.h"

#include "hba/byte_io.h"
#include "hba/codec.h"

#include "aead_error.h"
#include "durable_file.h"
#include "mounted_file.h"
#include "phase_timer.h"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <exception>
#include <filesystem>
#include <format>
#include <functional>
#include <iterator>
#include <limits>
#include <memory>
#include <mutex>
#include <optional>
#include <random>
#include <stdexcept>
#include <string>
#include <string_view>
#include <system_error>
#include <thread>
#include <unordered_set>
#include <utility>

namespace hb::hba
{

namespace
{

constexpr std::uint32_t empty_slot = 0xFFFFFFFFu;

// mount() retries a set that changed under it this many times, this far apart (about 0.2 s in all).
constexpr int mount_attempts = 5;
constexpr std::chrono::milliseconds mount_retry_delay{50};

// A save checks the blobs it copies on up to this many threads (spec sect. 8, "Unchanged entries").
// Each thread holds one entry's stored and decoded bytes at a time, so this also bounds the memory.
constexpr unsigned verify_threads_max = 4;

// Thrown inside mount_once when the files it opened may not be one set: a volume's name no longer
// holds the file it opened, or a sidecar is missing or of the wrong length. mount() retries these;
// the last one reaches the caller as the std::runtime_error it is.
class set_changed : public std::runtime_error
{
public:
	using std::runtime_error::runtime_error;
};

[[nodiscard]] std::uint64_t align_up(std::uint64_t value, std::uint64_t alignment)
{
	return (value + alignment - 1) / alignment * alignment;
}

// Room for the parts table (spec sect. 11): its 8-byte head plus 8 bytes per sidecar. A save opens a
// sidecar only for an entry that does not fit the volume before it, so there are at most entry_count
// sidecars, and never more than the u16 sidecar_count records (HBA-0062; Hba.Core sizes it the same).
[[nodiscard]] std::uint64_t parts_table_reserve(std::size_t entry_count)
{
	return 8 + 8 * static_cast<std::uint64_t>(std::min<std::size_t>(entry_count, 0xFFFF));
}

// The smallest cap a spanned save accepts: the primary holds the header, the whole trailer, the
// largest parts table, the footer and at least one aligned data slot.
[[nodiscard]] std::uint64_t min_part_size(std::uint64_t trailer_len, std::size_t entry_count)
{
	return header_size + trailer_len + footer_size + parts_table_reserve(entry_count) + data_alignment;
}

[[nodiscard]] std::uint32_t next_pow2_slots(std::size_t entry_count)
{
	// capacity for a <= 0.70 load factor: ceil(entry_count / 0.7) == ceil(count * 10 / 7)
	const std::uint64_t capacity = (static_cast<std::uint64_t>(entry_count) * 10 + 6) / 7;
	std::uint64_t slots = 1;
	while (slots < capacity)
	{
		slots <<= 1;
	}
	return static_cast<std::uint32_t>(slots);
}

// AEAD additional-authenticated-data for an entry: its path bytes then its content hash.
// Both are on-disk plaintext (in the record), so they are known at decrypt time, and they
// bind a ciphertext to the exact entry it belongs to.
[[nodiscard]] std::vector<std::uint8_t> build_entry_aad(std::string_view path,
                                                        const content_digest& hash)
{
	std::vector<std::uint8_t> aad;
	aad.reserve(path.size() + hash.size());
	aad.insert(aad.end(), path.begin(), path.end());
	aad.insert(aad.end(), hash.begin(), hash.end());
	return aad;
}

// Reverses one entry's on-disk pipeline (decrypt, then decompress) and checks the result
// against the record's content_hash (spec sect. 4, "Read-side check"). Throws on a mismatch, so
// unverified bytes never leave the library. The AEAD tag does not replace this check. Shared by
// every read path so they cannot drift. stored_path is the path the blob was stored under (its
// AAD); path names the entry in errors. They differ only for an entry moved since it was read.
[[nodiscard]] std::vector<std::uint8_t> decode_entry(std::vector<std::uint8_t> stage,
                                                     std::string_view path,
                                                     std::string_view stored_path,
                                                     std::uint16_t flags,
                                                     std::span<const std::uint8_t> nonce,
                                                     const content_digest& content_hash,
                                                     std::uint64_t raw_size,
                                                     std::span<const std::uint8_t> dictionary,
                                                     std::span<const std::uint8_t> key)
{
	// The codec and crypto errors do not know which entry they decode; name it (HBA-0016, HBA-0035).
	try
	{
		if ((flags & entry_flag_encrypted) != 0)
		{
			const std::vector<std::uint8_t> aad = build_entry_aad(stored_path, content_hash);
			const detail::phase_timer timer(detail::phase::decrypt, stage.size());
			stage = aead_decrypt(key, nonce, stage, aad);
		}
		if ((flags & entry_flag_zstd) != 0)
		{
			const std::span<const std::uint8_t> dict =
				((flags & entry_flag_dict) != 0) ? dictionary : std::span<const std::uint8_t>{};
			const detail::phase_timer timer(detail::phase::decompress, raw_size);
			stage = zstd_decompress(stage, static_cast<std::size_t>(raw_size), dict);
		}
	}
	catch (const std::runtime_error& error)
	{
		// A zstd failure has the one wording both toolkits use (HBA-0024): the entry, then the detail.
		const std::string_view text = error.what();
		if (text.starts_with(zstd_decode_failed_prefix))
		{
			throw std::runtime_error(std::format("entry '{}': zstd decode failed: {}", path,
			                                     text.substr(zstd_decode_failed_prefix.size())));
		}
		throw std::runtime_error(std::format("{} for {}", text, path));
	}
	const detail::phase_timer timer(detail::phase::hash, stage.size());
	if (hash_content(stage) != content_hash)
	{
		throw std::runtime_error(std::format("hba: content hash mismatch for {} (corrupt entry)", path));
	}
	return stage;
}

constexpr std::string_view dictionary_aad_text = "hba:dictionary:v1";

[[nodiscard]] std::span<const std::uint8_t> dict_aad_span()
{
	return std::span<const std::uint8_t>(
		reinterpret_cast<const std::uint8_t*>(dictionary_aad_text.data()), dictionary_aad_text.size());
}

[[nodiscard]] std::array<std::uint8_t, 16> generate_uuid()
{
	std::random_device seed_source;
	std::mt19937_64 generator(
		(static_cast<std::uint64_t>(seed_source()) << 32) ^ seed_source());
	std::array<std::uint8_t, 16> out{};
	for (std::size_t i = 0; i < out.size(); i += 8)
	{
		const std::uint64_t chunk = generator();
		for (std::size_t b = 0; b < 8; ++b)
		{
			out[i + b] = static_cast<std::uint8_t>((chunk >> (b * 8)) & 0xFF);
		}
	}
	return out;
}

void serialize_meta(byte_writer& writer, const entry& item)
{
	switch (item.type())
	{
	case entry_type::data:
	case entry_type::whiteout:
		break; // no meta record (spec sect. 5)
	case entry_type::image:
	{
		const auto& meta = std::get<image_meta>(item.meta);
		writer.put_u16(meta.width);
		writer.put_u16(meta.height);
		writer.put_u16(meta.logical_w);
		writer.put_u16(meta.logical_h);
		break;
	}
	case entry_type::spritesheet:
	{
		const auto& meta = std::get<spritesheet_meta>(item.meta);
		writer.put_u16(meta.sheet_w);
		writer.put_u16(meta.sheet_h);
		writer.put_u16(meta.logical_w);
		writer.put_u16(meta.logical_h);
		writer.put_u32(static_cast<std::uint32_t>(meta.frames.size()));
		for (const frame& f : meta.frames)
		{
			writer.put_u16(f.x);
			writer.put_u16(f.y);
			writer.put_u16(f.w);
			writer.put_u16(f.h);
			writer.put_i16(f.pivot_x);
			writer.put_i16(f.pivot_y);
		}
		break;
	}
	case entry_type::audio:
	{
		const auto& meta = std::get<audio_meta>(item.meta);
		writer.put_u32(meta.sample_rate);
		writer.put_u16(meta.channels);
		writer.put_u16(static_cast<std::uint16_t>(meta.codec));
		writer.put_u32(meta.frame_count);
		break;
	}
	default:
		throw std::runtime_error("serialize_meta: unknown entry type");
	}
}

[[nodiscard]] entry_meta parse_meta(byte_reader& reader, entry_type type)
{
	switch (type)
	{
	case entry_type::data:
		return std::monostate{};
	case entry_type::whiteout:
		return whiteout_meta{};
	case entry_type::image:
	{
		image_meta meta;
		meta.width = reader.get_u16();
		meta.height = reader.get_u16();
		meta.logical_w = reader.get_u16();
		meta.logical_h = reader.get_u16();
		return meta;
	}
	case entry_type::spritesheet:
	{
		spritesheet_meta meta;
		meta.sheet_w = reader.get_u16();
		meta.sheet_h = reader.get_u16();
		meta.logical_w = reader.get_u16();
		meta.logical_h = reader.get_u16();
		const std::uint32_t frame_count = reader.get_u32();
		meta.frames.reserve(frame_count);
		for (std::uint32_t i = 0; i < frame_count; ++i)
		{
			frame f;
			f.x = reader.get_u16();
			f.y = reader.get_u16();
			f.w = reader.get_u16();
			f.h = reader.get_u16();
			f.pivot_x = reader.get_i16();
			f.pivot_y = reader.get_i16();
			meta.frames.push_back(f);
		}
		return meta;
	}
	case entry_type::audio:
	{
		audio_meta meta;
		meta.sample_rate = reader.get_u32();
		meta.channels = reader.get_u16();
		meta.codec = static_cast<audio_codec>(reader.get_u16());
		meta.frame_count = reader.get_u32();
		return meta;
	}
	default:
		throw std::runtime_error("parse_meta: unknown entry type on disk");
	}
}

// A single on-disk index record, straight off the wire (absolute offsets).
struct raw_record
{
	content_digest content_hash{};
	std::uint64_t data_offset = 0;
	std::uint64_t stored_size = 0;
	std::uint64_t raw_size = 0;
	std::uint32_t path_offset = 0;
	std::uint16_t path_length = 0;
	std::uint16_t type = 0;
	std::uint16_t entry_flags = 0;
	std::uint32_t meta_offset = 0;
	std::uint32_t meta_size = 0;
	std::array<std::uint8_t, aead_nonce_size> nonce{};
	std::uint16_t reserved = 0;
};

// One entry's blob as a save writes it, plus the facts the index needs: either a copy of its
// stored blob (source is set and nothing is held in memory), or bytes prepared here.
struct prepared_entry
{
	std::vector<std::uint8_t> blob;                // the bytes, unless the stored blob is copied
	const detail::mounted_file* source = nullptr;  // copy: the file that holds the stored blob ...
	std::uint64_t source_offset = 0;               // ... and where in it
	std::uint64_t source_logical = 0;              // ... and its logical data_offset in the source set
	std::uint64_t stored_size = 0;                 // the blob's on-disk size, either way
	std::uint16_t flags = 0;
	std::array<std::uint8_t, aead_nonce_size> nonce{};
	std::uint64_t raw_size = 0;
	content_digest hash{};
};

// The last step of the pipeline: stage (the raw or compressed payload) becomes p's blob, encrypted
// under a fresh nonce and the entry's path when the archive is encrypted.
void seal_blob(prepared_entry& p, std::vector<std::uint8_t> stage, std::string_view path, bool encrypting,
               std::span<const std::uint8_t> key)
{
	if (encrypting)
	{
		random_bytes(p.nonce);
		const std::vector<std::uint8_t> aad = build_entry_aad(path, p.hash);
		const detail::phase_timer timer(detail::phase::encrypt, stage.size());
		stage = aead_encrypt(key, p.nonce, stage, aad);
		p.flags |= entry_flag_encrypted;
	}
	p.blob = std::move(stage);
	p.stored_size = p.blob.size();
}

// Runs one payload through the whole transform pipeline (compress -> optional encrypt): the one
// place a save encodes, for a new or replaced entry and for one it must encode again.
[[nodiscard]] prepared_entry encode_payload(std::span<const std::uint8_t> raw, const content_digest& hash,
                                            bool compress, int level, std::string_view path,
                                            const std::vector<std::uint8_t>& dictionary, bool encrypting,
                                            std::span<const std::uint8_t> key)
{
	prepared_entry p;
	p.raw_size = raw.size();
	p.hash = hash;

	std::vector<std::uint8_t> stage;
	if (compress && !raw.empty())
	{
		const std::span<const std::uint8_t> dict =
			dictionary.empty() ? std::span<const std::uint8_t>{}
			                   : std::span<const std::uint8_t>(dictionary);
		const detail::phase_timer timer(detail::phase::compress, raw.size());
		std::vector<std::uint8_t> compressed = zstd_compress(raw, level, dict);
		if (compressed.size() < raw.size()) // keep it only if it actually shrank
		{
			stage = std::move(compressed);
			p.flags |= entry_flag_zstd;
			if (!dictionary.empty())
			{
				p.flags |= entry_flag_dict;
			}
		}
	}
	if ((p.flags & entry_flag_zstd) == 0)
	{
		stage.assign(raw.begin(), raw.end());
	}
	seal_blob(p, std::move(stage), path, encrypting, key);
	return p;
}

// Builds the on-disk dictionary section (empty when there is no dictionary; encrypted as
// nonce||ciphertext||tag when the archive is encrypted).
[[nodiscard]] std::vector<std::uint8_t> build_dict_section(const std::vector<std::uint8_t>& dictionary,
                                                           bool encrypting,
                                                           std::span<const std::uint8_t> key)
{
	std::vector<std::uint8_t> section;
	if (dictionary.empty())
	{
		return section;
	}
	if (encrypting)
	{
		std::array<std::uint8_t, aead_nonce_size> dnonce{};
		random_bytes(dnonce);
		const std::vector<std::uint8_t> ciphertext = aead_encrypt(key, dnonce, dictionary, dict_aad_span());
		section.insert(section.end(), dnonce.begin(), dnonce.end());
		section.insert(section.end(), ciphertext.begin(), ciphertext.end());
	}
	else
	{
		section = dictionary;
	}
	return section;
}

// Sidecar data-file name for a spanned archive: <base> + "pN" (minimaps.hba -> minimaps.hbapN).
[[nodiscard]] std::filesystem::path sidecar_path(const std::filesystem::path& base, int index)
{
	std::filesystem::path result = base;
	result += ("p" + std::to_string(index));
	return result;
}

// The last line of an error about a set that ".tmp" files may finish (spec sect. 8, "Finishing an
// interrupted save"); the toolkit CLIs print the same line.
[[nodiscard]] std::string pending_save_hint(const std::filesystem::path& path)
{
	return std::format("hint: '.tmp' files next to this archive may finish an interrupted save; run: finish-save {}",
	                   detail::path_text(path));
}

// Reading a whiteout's content (spec sect. 5, HBA-0072): the one wording both toolkits use.
[[noreturn]] void throw_whiteout_read(std::string_view path)
{
	throw std::runtime_error(std::format("'{}' is a whiteout", path));
}

// A mount()ed archive is read-only by contract: the game client reads through it and nothing may
// change it or save it. edit() is the same lazy view made writable.
void throw_if_mounted(bool mounted, std::string_view operation)
{
	if (mounted)
	{
		throw std::runtime_error(
			std::format("hba: archive is mounted read-only; open() or edit() it to modify ({})", operation));
	}
}

// The 128-byte header as read from disk (spec sect. 2).
struct header_fields
{
	std::uint16_t version_minor = 0;
	std::uint16_t header_flags = 0;
	std::array<std::uint8_t, 16> uuid{};
	encryption_algo encryption = encryption_algo::none;
	std::uint64_t data_offset = 0;
	std::uint64_t data_used = 0;
	std::uint64_t dict_offset = 0;
	std::uint64_t dict_size = 0;
	std::uint64_t meta_offset = 0;
	std::uint64_t meta_size = 0;
	std::uint64_t pathblob_offset = 0;
	std::uint64_t pathblob_size = 0;
	std::uint64_t index_offset = 0;
	std::uint64_t index_size = 0;
	std::uint64_t hashtable_offset = 0;
	std::uint32_t entry_count = 0;
	std::uint32_t hashtable_slots = 0;
};

// The 32-byte footer (spec sect. 10).
struct footer_fields
{
	std::uint64_t trailer_offset = 0;
	content_digest trailer_hash{};
	std::uint32_t parts_len = 0; // 0 = single file; else spanned parts-table length
};

// Parses the header; checks magic and version. Shared by open() and mount().
[[nodiscard]] header_fields parse_header(std::span<const std::uint8_t> head)
{
	byte_reader reader(head);
	for (const std::uint8_t expected : magic)
	{
		if (reader.get_u8() != expected)
		{
			throw std::runtime_error("hba: bad magic (not an HBA1 archive)");
		}
	}
	const std::uint16_t version = reader.get_u16();
	if (version > format_version_minor_max)
	{
		throw std::runtime_error(std::format("hba: archive minor version {} is newer than supported {}",
		                                     version, format_version_minor_max));
	}
	header_fields h;
	h.version_minor = version;
	h.header_flags = reader.get_u16();
	for (std::uint8_t& byte : h.uuid)
	{
		byte = reader.get_u8();
	}
	// Spec sect. 10 (HBA-0021): the algorithms this reader implements, and no undefined flag bit.
	// chacha20-poly1305 (2) is reserved and rejected as unsupported like any other value.
	const std::uint32_t encryption = reader.get_u32();
	if (encryption != static_cast<std::uint32_t>(encryption_algo::none) &&
	    encryption != static_cast<std::uint32_t>(encryption_algo::aes_256_gcm))
	{
		throw std::runtime_error(std::format("corrupt archive: unsupported encryption_algo {}", encryption));
	}
	const std::uint32_t kdf = reader.get_u32();
	if (kdf != static_cast<std::uint32_t>(kdf_algo::none))
	{
		throw std::runtime_error(std::format("corrupt archive: unsupported kdf_algo {}", kdf));
	}
	constexpr std::uint16_t defined_header_flags = header_flag_has_dictionary | header_flag_any_encrypted;
	if ((h.header_flags & ~defined_header_flags) != 0)
	{
		throw std::runtime_error(
			std::format("corrupt archive: header_flags 0x{:04X} sets an undefined bit (2-15)", h.header_flags));
	}
	h.encryption = static_cast<encryption_algo>(encryption);
	h.data_offset = reader.get_u64();
	h.data_used = reader.get_u64();
	h.dict_offset = reader.get_u64();
	h.dict_size = reader.get_u64();
	h.meta_offset = reader.get_u64();
	h.meta_size = reader.get_u64();
	h.pathblob_offset = reader.get_u64();
	h.pathblob_size = reader.get_u64();
	h.index_offset = reader.get_u64();
	h.index_size = reader.get_u64();
	h.hashtable_offset = reader.get_u64();
	h.entry_count = reader.get_u32();
	h.hashtable_slots = reader.get_u32();
	return h;
}

// Parses the footer; checks its magic. Shared by open() and mount().
[[nodiscard]] footer_fields parse_footer(std::span<const std::uint8_t> foot)
{
	byte_reader reader(foot);
	footer_fields f;
	f.trailer_offset = reader.get_u64();
	const auto hash_bytes = reader.get_bytes(f.trailer_hash.size());
	std::copy(hash_bytes.begin(), hash_bytes.end(), f.trailer_hash.begin());
	f.parts_len = reader.get_u32();
	for (const std::uint8_t expected : magic)
	{
		if (reader.get_u8() != expected)
		{
			throw std::runtime_error("hba: bad footer magic (truncated or corrupt)");
		}
	}
	return f;
}

[[noreturn]] void throw_header_inconsistent(const std::string& check)
{
	throw std::runtime_error(
		std::format("corrupt archive: header is inconsistent with the footer: {}", check));
}

// Spec sect. 10, "Header validation": the header is not covered by trailer_hash, so before any
// trailer section is read it is checked against the footer. file_size is the size of the file
// holding the header (the primary, for a spanned set). The spanned rule c0 + sum(sidecar_len)
// = data_used needs the parts table and is checked where that table is read.
void validate_header(const header_fields& h, const footer_fields& f, std::uint64_t file_size)
{
	// Trailer range = [trailer_offset, EOF - 32 - parts_len). file_size >= header + footer.
	const std::uint64_t before_footer = file_size - footer_size;
	if (f.parts_len > before_footer || f.trailer_offset > before_footer - f.parts_len)
	{
		throw_header_inconsistent(std::format("trailer range [{}, EOF - 32 - parts_len {}) is empty or past EOF {}",
		                                      f.trailer_offset, f.parts_len, file_size));
	}
	const std::uint64_t trailer_begin = f.trailer_offset;
	const std::uint64_t trailer_end = before_footer - f.parts_len;

	if (h.data_offset < header_size)
	{
		throw_header_inconsistent(std::format("data_offset {} is below {}", h.data_offset, header_size));
	}
	if (f.parts_len == 0)
	{
		if (h.data_used > std::numeric_limits<std::uint64_t>::max() - h.data_offset ||
		    h.data_offset + h.data_used != trailer_begin)
		{
			throw_header_inconsistent(std::format("data_offset {} + data_used {} != trailer_offset {}",
			                                      h.data_offset, h.data_used, trailer_begin));
		}
	}
	else if (trailer_begin < h.data_offset || trailer_begin - h.data_offset > h.data_used)
	{
		// Spanned: c0 = trailer_offset - data_offset must exist and fit inside data_used.
		throw_header_inconsistent(std::format("spanned primary data (data_offset {}, trailer_offset {}) "
		                                      "does not fit data_used {}",
		                                      h.data_offset, trailer_begin, h.data_used));
	}

	if (h.index_size != static_cast<std::uint64_t>(h.entry_count) * entry_record_size)
	{
		throw_header_inconsistent(std::format("index_size {} != entry_count {} * {}", h.index_size,
		                                      h.entry_count, entry_record_size));
	}
	if (h.hashtable_slots == 0 || (h.hashtable_slots & (h.hashtable_slots - 1)) != 0 ||
	    h.hashtable_slots <= h.entry_count)
	{
		throw_header_inconsistent(std::format("hashtable_slots {} is not a power of two greater than entry_count {}",
		                                      h.hashtable_slots, h.entry_count));
	}

	const bool flag_dict = (h.header_flags & header_flag_has_dictionary) != 0;
	if (flag_dict != (h.dict_size > 0))
	{
		throw_header_inconsistent(std::format("has_dictionary flag is {} but dict_size is {}",
		                                      flag_dict ? 1 : 0, h.dict_size));
	}
	if (h.dict_size == 0 && h.dict_offset != 0)
	{
		throw_header_inconsistent(std::format("dict_offset {} is non-zero with dict_size 0", h.dict_offset));
	}

	struct section
	{
		std::string_view name;
		std::uint64_t offset = 0;
		std::uint64_t size = 0;
	};
	std::vector<section> sections;
	if (h.dict_size > 0) // a size-0 dictionary has offset 0 (checked above), not a trailer offset
	{
		sections.push_back({"dictionary", h.dict_offset, h.dict_size});
	}
	sections.push_back({"meta", h.meta_offset, h.meta_size});
	sections.push_back({"path blob", h.pathblob_offset, h.pathblob_size});
	sections.push_back({"index", h.index_offset, h.index_size});
	sections.push_back({"hash table", h.hashtable_offset, static_cast<std::uint64_t>(h.hashtable_slots) * 4});

	// Each section lies wholly inside the trailer range (a size-0 one may sit at its end).
	for (const section& s : sections)
	{
		if (s.offset < trailer_begin || s.offset > trailer_end || s.size > trailer_end - s.offset)
		{
			throw_header_inconsistent(std::format("{} section [{}, {} + {}) lies outside the trailer range [{}, {})",
			                                      s.name, s.offset, s.offset, s.size, trailer_begin, trailer_end));
		}
	}

	// The non-empty sections, in offset order, tile the trailer range exactly: no gap, no
	// overlap. Their order is not load-bearing; any single damaged offset or size breaks this.
	std::erase_if(sections, [](const section& s) { return s.size == 0; });
	std::ranges::sort(sections, [](const section& a, const section& b) { return a.offset < b.offset; });
	std::uint64_t cursor = trailer_begin;
	for (const section& s : sections)
	{
		if (s.offset != cursor)
		{
			throw_header_inconsistent(std::format("sections do not tile the trailer range: {} starts at {}, expected {}",
			                                      s.name, s.offset, cursor));
		}
		cursor = s.offset + s.size; // no overflow: inside the trailer range (checked above)
	}
	if (cursor != trailer_end)
	{
		throw_header_inconsistent(std::format("sections do not tile the trailer range: they end at {}, the range ends at {}",
		                                      cursor, trailer_end));
	}
}

// Spec sect. 10: before reading an entry, its blob [data_offset, data_offset + stored_size) must
// lie inside the volume that holds it, so no buffer is sized from an unchecked stored_size.
void require_blob_in_volume(std::string_view path, std::uint64_t data_offset, std::uint64_t stored_size,
                            std::uint64_t volume_start, std::uint64_t volume_len)
{
	const std::uint64_t in_volume = data_offset - volume_start;
	if (data_offset < volume_start || in_volume > volume_len || stored_size > volume_len - in_volume)
	{
		throw std::runtime_error(std::format("hba: entry {} data [{}, {} + {}) lies outside its data volume (corrupt archive)",
		                                     path, data_offset, data_offset, stored_size));
	}
}

// Spec sect. 10 / 11, the spanned half of header validation: c0 + sum(sidecar_len) = data_used,
// checked as soon as the parts table is read and before any sidecar is touched.
void validate_spanned_length(const header_fields& h, std::uint64_t c0, std::span<const std::uint64_t> sidecar_lengths)
{
	std::uint64_t total = c0;
	for (const std::uint64_t length : sidecar_lengths)
	{
		if (length > std::numeric_limits<std::uint64_t>::max() - total)
		{
			throw_header_inconsistent("c0 + sum(sidecar_len) overflows");
		}
		total += length;
	}
	if (total != h.data_used)
	{
		throw_header_inconsistent(std::format("c0 {} + sum(sidecar_len) = {} != data_used {}", c0, total, h.data_used));
	}
}

// Reads entry_count index records (spec sect. 4) starting at the reader's position.
[[nodiscard]] std::vector<raw_record> read_records(byte_reader& reader, std::uint32_t entry_count)
{
	std::vector<raw_record> records(entry_count);
	for (raw_record& record : records)
	{
		const auto digest_bytes = reader.get_bytes(16);
		std::copy(digest_bytes.begin(), digest_bytes.end(), record.content_hash.begin());
		reader.skip(8); // name_hash (recomputed from the path; the hash table is rebuilt in memory)
		record.data_offset = reader.get_u64();
		record.stored_size = reader.get_u64();
		record.raw_size = reader.get_u64();
		record.path_offset = reader.get_u32();
		record.path_length = reader.get_u16();
		record.type = reader.get_u16();
		record.entry_flags = reader.get_u16();
		record.meta_offset = reader.get_u32();
		record.meta_size = reader.get_u32();
		const auto nonce_bytes = reader.get_bytes(aead_nonce_size);
		std::copy(nonce_bytes.begin(), nonce_bytes.end(), record.nonce.begin());
		record.reserved = reader.get_u16();
	}
	return records;
}

// Spec sect. 10, "Record validation" (HBA-0018, HBA-0021), once the index is read: each record's
// path slice lies inside the path blob and its meta slice inside the meta region (offset 0 when
// empty), no undefined entry flag or reserved bit is set, and an encrypted record needs both
// encryption_algo != 0 and header_flags bit1, and a blob without the zstd flag has stored_size ==
// raw_size (+16, the tag, when encrypted). header_flags bit1 with no encrypted record is valid
// (an empty encrypted archive). The trailer hash covers the records, so this only stops a buggy or
// hostile writer: no record reads a neighbouring section's bytes.
void validate_records(const header_fields& h, std::span<const raw_record> records)
{
	constexpr std::uint16_t defined_entry_flags = entry_flag_zstd | entry_flag_encrypted | entry_flag_dict | entry_flag_dead;
	const bool header_encrypted = (h.header_flags & header_flag_any_encrypted) != 0;
	for (std::size_t i = 0; i < records.size(); ++i)
	{
		const raw_record& r = records[i];
		if (static_cast<std::uint64_t>(r.path_offset) + r.path_length > h.pathblob_size)
		{
			throw std::runtime_error(std::format(
				"corrupt archive: record {} path slice [{}, {} + {}) lies outside the path blob ({} bytes)", i,
				r.path_offset, r.path_offset, r.path_length, h.pathblob_size));
		}
		if (r.meta_size == 0 ? r.meta_offset != 0
		                     : static_cast<std::uint64_t>(r.meta_offset) + r.meta_size > h.meta_size)
		{
			throw std::runtime_error(std::format(
				"corrupt archive: record {} meta slice [{}, {} + {}) lies outside the meta region ({} bytes)", i,
				r.meta_offset, r.meta_offset, r.meta_size, h.meta_size));
		}
		// Types 0-4 (HBA-0072). A whiteout has no content: every content field is zero, its hash is
		// that of empty input (spec sect. 5), and it needs a version_minor 1 header.
		if (r.type > static_cast<std::uint16_t>(entry_type::whiteout))
		{
			throw std::runtime_error(std::format("corrupt archive: unsupported entry type {}", r.type));
		}
		if (r.type == static_cast<std::uint16_t>(entry_type::whiteout))
		{
			// The wording and the order of the checks are the ones Hba.Core uses.
			static const content_digest empty_hash = hash_content({});
			const char* bad = nullptr;
			if (h.version_minor < format_version_minor_whiteout)
			{
				bad = "needs version_minor 1 or higher";
			}
			else if (r.data_offset != 0)
			{
				bad = "data_offset is not 0";
			}
			else if (r.stored_size != 0)
			{
				bad = "stored_size is not 0";
			}
			else if (r.raw_size != 0)
			{
				bad = "raw_size is not 0";
			}
			else if (r.entry_flags != 0)
			{
				bad = "entry_flags is not 0";
			}
			else if (r.meta_offset != 0 || r.meta_size != 0)
			{
				bad = "meta_offset and meta_size are not 0";
			}
			else if (std::ranges::any_of(r.nonce, [](std::uint8_t byte) { return byte != 0; }))
			{
				bad = "nonce is not all zero";
			}
			else if (r.content_hash != empty_hash)
			{
				bad = "content_hash is not the hash of empty input";
			}
			if (bad != nullptr)
			{
				throw std::runtime_error(std::format("corrupt archive: entry {}: whiteout record {}", i, bad));
			}
		}
		if ((r.entry_flags & ~defined_entry_flags) != 0 || r.reserved != 0)
		{
			throw std::runtime_error(std::format("corrupt archive: record {} sets undefined bits (entry_flags 0x{:04X}, "
			                                     "reserved 0x{:04X})",
			                                     i, r.entry_flags, r.reserved));
		}
		if ((r.entry_flags & entry_flag_zstd) == 0)
		{
			// A blob stored without zstd is the payload itself, plus the tag when encrypted.
			const std::uint64_t tag = (r.entry_flags & entry_flag_encrypted) != 0 ? aead_tag_size : 0;
			if (r.raw_size > std::numeric_limits<std::uint64_t>::max() - tag || r.stored_size != r.raw_size + tag)
			{
				throw std::runtime_error(std::format(
					"corrupt archive: record {} is stored without zstd but stored_size {} != raw_size {} + {}", i,
					r.stored_size, r.raw_size, tag));
			}
		}
		if ((r.entry_flags & entry_flag_encrypted) != 0 && (h.encryption == encryption_algo::none || !header_encrypted))
		{
			throw std::runtime_error(std::format(
				"corrupt archive: record {} is encrypted but the header says otherwise (encryption_algo {}, "
				"any_entry_encrypted {})",
				i, static_cast<std::uint32_t>(h.encryption), header_encrypted ? 1 : 0));
		}
	}
}

} // namespace

std::string invalid_path_reason(std::string_view path)
{
	if (path.empty())
	{
		return "it is empty";
	}
	// Valid UTF-8: no stray continuation byte, no truncated sequence, no overlong form, no surrogate,
	// nothing past U+10FFFF.
	for (std::size_t i = 0; i < path.size();)
	{
		const auto lead = static_cast<unsigned char>(path[i]);
		std::size_t length = 0;
		std::uint32_t code = 0;
		if (lead < 0x80)
		{
			length = 1;
			code = lead;
		}
		else if ((lead & 0xE0) == 0xC0)
		{
			length = 2;
			code = lead & 0x1F;
		}
		else if ((lead & 0xF0) == 0xE0)
		{
			length = 3;
			code = lead & 0x0F;
		}
		else if ((lead & 0xF8) == 0xF0)
		{
			length = 4;
			code = lead & 0x07;
		}
		else
		{
			return std::format("byte {} is not valid UTF-8", i);
		}
		if (i + length > path.size())
		{
			return std::format("byte {} starts a truncated UTF-8 sequence", i);
		}
		for (std::size_t k = 1; k < length; ++k)
		{
			const auto next = static_cast<unsigned char>(path[i + k]);
			if ((next & 0xC0) != 0x80)
			{
				return std::format("byte {} is not valid UTF-8", i + k);
			}
			code = (code << 6) | (next & 0x3F);
		}
		constexpr std::uint32_t smallest[] = {0, 0, 0x80, 0x800, 0x10000};
		if (code < smallest[length] || code > 0x10FFFF || (code >= 0xD800 && code <= 0xDFFF))
		{
			return std::format("byte {} starts an invalid UTF-8 sequence", i);
		}
		if (code < 0x20 || code == 0x7F)
		{
			return std::format("it holds a control character (byte {})", i);
		}
		if (code == '\\' || code == ':')
		{
			return std::format("it holds '{}' (byte {})", static_cast<char>(code), i);
		}
		i += length;
	}
	for (std::size_t start = 0;;)
	{
		const std::size_t slash = path.find('/', start);
		const std::string_view segment = path.substr(start, slash == std::string_view::npos ? path.npos : slash - start);
		if (segment.empty())
		{
			return "it has an empty segment (a leading, trailing or doubled '/')";
		}
		if (segment == "." || segment == "..")
		{
			return std::format("it has a '{}' segment", segment);
		}
		if (segment.back() == '.' || segment.back() == ' ')
		{
			return std::format("segment '{}' ends in '{}'", printable_path(segment), segment.back());
		}
		// A reserved device name (CON, PRN, AUX, NUL, COM1-9, LPT1-9), alone or before an extension
		// ("aux.txt"), any case; trailing spaces before the first '.' are ignored ("con .txt").
		std::string_view stem = segment.substr(0, segment.find('.'));
		while (!stem.empty() && stem.back() == ' ')
		{
			stem.remove_suffix(1);
		}
		const auto same_upper = [](std::string_view text, std::string_view name)
		{
			return std::ranges::equal(text, name, [](char a, char b) { return (a >= 'a' && a <= 'z' ? a - 32 : a) == b; });
		};
		bool reserved = false;
		if (stem.size() == 3)
		{
			reserved = same_upper(stem, "CON") || same_upper(stem, "PRN") || same_upper(stem, "AUX") || same_upper(stem, "NUL");
		}
		else if (stem.size() == 4 && stem[3] >= '1' && stem[3] <= '9')
		{
			reserved = same_upper(stem.substr(0, 3), "COM") || same_upper(stem.substr(0, 3), "LPT");
		}
		else if (stem.size() == 5 && stem[3] == '\xC2' && (stem[4] == '\xB9' || stem[4] == '\xB2' || stem[4] == '\xB3'))
		{
			// COM and LPT before a superscript 1, 2 or 3 (U+00B9, U+00B2, U+00B3, as UTF-8).
			reserved = same_upper(stem.substr(0, 3), "COM") || same_upper(stem.substr(0, 3), "LPT");
		}
		if (reserved)
		{
			return std::format("segment '{}' is a reserved device name", printable_path(segment));
		}
		if (slash == std::string_view::npos)
		{
			return {};
		}
		start = slash + 1;
	}
}

std::string printable_path(std::string_view path)
{
	std::string out;
	out.reserve(path.size());
	for (const char c : path)
	{
		const auto byte = static_cast<unsigned char>(c);
		if (byte >= 0x20 && byte < 0x7F)
		{
			out.push_back(c);
		}
		else
		{
			out += std::format("\\x{:02X}", byte);
		}
	}
	return out;
}

namespace
{

// add, put and move: an invalid path is refused before the archive changes (spec sect. 6).
void require_valid_path(std::string_view path)
{
	const std::string reason = invalid_path_reason(path);
	if (!reason.empty())
	{
		throw std::runtime_error(std::format("hba: invalid entry path '{}': {}", printable_path(path), reason));
	}
}

} // namespace

archive::archive() : m_uuid(generate_uuid()) {}

void archive::set_encryption(encryption_algo algo)
{
	throw_if_mounted(m_mounted, "set_encryption");
	m_encryption = algo;
}

void archive::set_dictionary(std::vector<std::uint8_t> dictionary)
{
	throw_if_mounted(m_mounted, "set_dictionary");
	// Blobs already stored with the dict flag still need the dictionary they were compressed
	// against, to be decoded when a save encodes them again (spec sect. 8, "Unchanged entries").
	if (!m_dictionary_replaced)
	{
		m_stored_dictionary = std::move(m_dictionary);
		m_dictionary_replaced = true;
	}
	m_dictionary = std::move(dictionary);
}

std::size_t archive::train_dictionary(std::size_t capacity_bytes)
{
	throw_if_mounted(m_mounted, "train_dictionary");
	// HBA-0047: the samples are bounded by dictionary_sample_budget and gathered straight into one
	// buffer, so neither every payload nor a second copy of the samples is ever held. When all the
	// compressible payloads fit they are all used (the dictionary is what it always was); otherwise
	// whole payloads are taken evenly through the entry order: an entry is taken while the bytes
	// taken so far trail its share of the budget, and never past the budget.
	std::uint64_t corpus = 0;
	for (std::size_t i = 0; i < m_entries.size(); ++i)
	{
		if (m_entries[i].compress && m_entries[i].raw_size != 0)
		{
			corpus += m_entries[i].raw_size;
		}
	}
	const std::uint64_t budget = std::min(corpus, dictionary_sample_budget);
	std::vector<std::uint8_t> concatenated;
	concatenated.reserve(static_cast<std::size_t>(budget));
	std::vector<std::size_t> sizes;
	std::uint64_t seen = 0;
	for (std::size_t i = 0; i < m_entries.size(); ++i)
	{
		const entry& item = m_entries[i];
		if (!item.compress || item.raw_size == 0)
		{
			continue;
		}
		seen += item.raw_size;
		const std::uint64_t taken = concatenated.size();
		const bool due = corpus <= dictionary_sample_budget ||
		                 static_cast<double>(taken) < static_cast<double>(budget) * static_cast<double>(seen) /
		                                                  static_cast<double>(corpus);
		if (!due || taken + item.raw_size > budget)
		{
			continue;
		}
		if (m_records[i].has_raw)
		{
			concatenated.insert(concatenated.end(), item.raw.begin(), item.raw.end());
		}
		else
		{
			const std::vector<std::uint8_t> raw = decode_stored(i);
			concatenated.insert(concatenated.end(), raw.begin(), raw.end());
		}
		sizes.push_back(static_cast<std::size_t>(item.raw_size));
	}
	set_dictionary(zstd_train_dictionary(concatenated, sizes, static_cast<std::size_t>(capacity_bytes)));
	return m_dictionary.size();
}

void archive::set_compression_level(int level)
{
	if (level < zstd_min_level() || level > zstd_max_level())
	{
		throw std::invalid_argument(std::format("hba: compression level {} is outside zstd's range {} to {}", level,
		                                        zstd_min_level(), zstd_max_level()));
	}
	m_compression_level = level;
}

std::uint64_t archive::min_part_size_bytes() const
{
	// The trailer a save would write now, sized as save_split sizes it.
	const bool encrypting = (m_encryption != encryption_algo::none);
	std::uint64_t trailer = m_dictionary.empty() ? 0 : m_dictionary.size() + (encrypting ? aead_nonce_size + aead_tag_size : 0);
	byte_writer meta_writer;
	for (const entry& item : m_entries)
	{
		if (item.type() != entry_type::data)
		{
			serialize_meta(meta_writer, item);
		}
		trailer += item.path.size();
	}
	const std::size_t count = m_entries.size();
	trailer += meta_writer.size() + static_cast<std::uint64_t>(count) * entry_record_size +
	           static_cast<std::uint64_t>(next_pow2_slots(count)) * 4;
	return min_part_size(trailer, count);
}

std::vector<archive::volume_info> archive::volumes() const
{
	std::vector<volume_info> out;
	out.reserve(m_volumes.size());
	for (const volume_ref& volume : m_volumes)
	{
		out.push_back({volume.file->path(), volume.file->size()});
	}
	return out;
}

std::size_t archive::recompress_all()
{
	throw_if_mounted(m_mounted, "recompress_all");
	std::size_t marked = 0;
	for (lazy_record& record : m_records)
	{
		if (record.on_disk)
		{
			record.reencode = true;
			++marked;
		}
	}
	return marked;
}

void archive::rebuild_index()
{
	m_index.clear();
	m_index.reserve(m_entries.size());
	for (std::size_t i = 0; i < m_entries.size(); ++i)
	{
		m_index[m_entries[i].path] = i;
	}
}

const entry* archive::find(std::string_view path) const
{
	const auto it = m_index.find(std::string(path));
	if (it == m_index.end())
	{
		return nullptr;
	}
	return &m_entries[it->second];
}

std::vector<const entry*> archive::entries() const
{
	std::vector<const entry*> out;
	out.reserve(m_entries.size());
	for (const entry& item : m_entries)
	{
		out.push_back(&item);
	}
	std::ranges::sort(out, [](const entry* a, const entry* b) { return a->path < b->path; });
	return out;
}

void archive::add(entry item)
{
	throw_if_mounted(m_mounted, "add");
	require_valid_path(item.path); // spec sect. 6 (HBA-0065)
	if (item.type() == entry_type::whiteout)
	{
		throw std::invalid_argument("hba: a whiteout has no content; use add_whiteout");
	}
	if (contains(item.path))
	{
		throw std::runtime_error(std::format("hba: entry already exists: {}", item.path));
	}
	item.content_hash = hash_content(item.raw);
	item.raw_size = item.raw.size();
	m_index[item.path] = m_entries.size();
	m_entries.push_back(std::move(item));
	m_records.push_back(in_memory_record());
}

void archive::put(entry item)
{
	throw_if_mounted(m_mounted, "put");
	require_valid_path(item.path); // spec sect. 6 (HBA-0065)
	if (item.type() == entry_type::whiteout)
	{
		throw std::invalid_argument("hba: a whiteout has no content; use add_whiteout");
	}
	item.content_hash = hash_content(item.raw);
	item.raw_size = item.raw.size();
	const auto it = m_index.find(item.path);
	if (it != m_index.end())
	{
		// Replaced content: the stored blob (if any) is dropped, and the save encodes the new payload.
		m_entries[it->second] = std::move(item);
		m_records[it->second] = in_memory_record();
		return;
	}
	m_index[item.path] = m_entries.size();
	m_entries.push_back(std::move(item));
	m_records.push_back(in_memory_record());
}

void archive::add_whiteout(std::string_view path)
{
	throw_if_mounted(m_mounted, "add_whiteout");
	entry marker;
	marker.path = std::string(path);
	require_valid_path(marker.path); // spec sect. 6 (HBA-0065)
	marker.meta = whiteout_meta{};
	marker.compress = false;
	marker.content_hash = hash_content({}); // spec sect. 5: the hash of empty input
	lazy_record record = in_memory_record();
	record.content_hash = marker.content_hash;
	record.stored_compress = false;
	const auto it = m_index.find(marker.path);
	if (it != m_index.end())
	{
		m_entries[it->second] = std::move(marker); // one path, one entry: the whiteout replaces it
		m_records[it->second] = record;
		return;
	}
	m_index[marker.path] = m_entries.size();
	m_entries.push_back(std::move(marker));
	m_records.push_back(record);
}

bool archive::set_compress(std::string_view path, bool compress)
{
	throw_if_mounted(m_mounted, "set_compress");
	const auto it = m_index.find(std::string(path));
	if (it == m_index.end())
	{
		return false;
	}
	m_entries[it->second].compress = compress;
	return true;
}

bool archive::remove(std::string_view path)
{
	throw_if_mounted(m_mounted, "remove");
	const auto it = m_index.find(std::string(path));
	if (it == m_index.end())
	{
		return false;
	}
	m_entries.erase(m_entries.begin() + static_cast<std::ptrdiff_t>(it->second));
	m_records.erase(m_records.begin() + static_cast<std::ptrdiff_t>(it->second));
	rebuild_index();
	return true;
}

std::size_t archive::move(std::string_view old_prefix, std::string_view new_prefix)
{
	throw_if_mounted(m_mounted, "move");
	const std::string old_str(old_prefix);
	const std::string new_str(new_prefix);
	const std::string old_dir = old_str + '/';

	// Compute the target path for every affected entry, guarding against collisions.
	std::vector<std::pair<std::size_t, std::string>> moves;
	std::unordered_set<std::string> targets;
	for (std::size_t i = 0; i < m_entries.size(); ++i)
	{
		const std::string& path = m_entries[i].path;
		std::string next;
		if (path == old_str)
		{
			next = new_str;
		}
		else if (path.starts_with(old_dir))
		{
			next = new_str + path.substr(old_str.size());
		}
		else
		{
			continue;
		}
		require_valid_path(next); // spec sect. 6 (HBA-0065): checked before anything moves
		if (!targets.insert(next).second)
		{
			throw std::runtime_error(std::format("hba: move collides on {}", next));
		}
		moves.emplace_back(i, std::move(next));
	}

	// A target may already be occupied by an entry that is NOT being moved.
	for (const auto& [index, target] : moves)
	{
		const auto existing = m_index.find(target);
		if (existing != m_index.end() && !targets.contains(m_entries[existing->second].path))
		{
			throw std::runtime_error(std::format("hba: move target already exists: {}", target));
		}
	}

	for (auto& [index, target] : moves)
	{
		// A stored blob keeps the path it was stored under: an encrypted one is bound to it by its
		// AAD, so the save must decrypt it under that path before sealing it under the new one.
		lazy_record& record = m_records[index];
		if (record.on_disk && record.stored_path.empty())
		{
			record.stored_path = m_entries[index].path;
		}
		m_entries[index].path = std::move(target);
		if (record.stored_path == m_entries[index].path)
		{
			record.stored_path.clear(); // moved back to where its blob was stored
		}
	}
	rebuild_index();
	return moves.size();
}

std::vector<std::filesystem::path> archive::save_split(const std::filesystem::path& path,
                                                       std::uint64_t part_max_bytes,
                                                       std::span<const std::uint8_t> key)
{
	return save_set(path, part_max_bytes, key, false);
}

std::vector<std::filesystem::path> archive::save_set(const std::filesystem::path& path, std::uint64_t part_max_bytes,
                                                     std::span<const std::uint8_t> key, bool recorded_cap)
{
	throw_if_mounted(m_mounted, "save_split");
	const std::size_t count = m_entries.size();
	const bool encrypting = (m_encryption != encryption_algo::none);
	if (encrypting && key.size() != aead_key_size)
	{
		throw std::runtime_error("hba: a 32-byte key is required to save an encrypted archive");
	}

	// Spec sect. 8, standing ".tmp" files (HBA-0051): decided first, before any entry is copied or
	// encoded, over every file this save may write or remove: the primary and every sidecar of the
	// name. The directory is scanned for "<name>p<digits>.tmp", so a ".tmp" past a gap in the
	// sidecar numbers is found too, whatever the new set's sidecar count turns out to be.
	const std::vector<std::filesystem::path> stale_temps = check_standing_temps(path, standing_temp_targets(path));

	// Trailer sections (their sizes do not depend on where data physically lands).
	const std::vector<std::uint8_t> dict_section = build_dict_section(m_dictionary, encrypting, key);
	const std::uint64_t dict_stored = dict_section.size();

	std::optional<detail::phase_timer> assemble_timer(std::in_place, detail::phase::assemble);
	byte_writer meta_writer;
	std::vector<std::uint32_t> meta_offsets(count, 0);
	std::vector<std::uint32_t> meta_sizes(count, 0);
	for (std::size_t i = 0; i < count; ++i)
	{
		if (m_entries[i].type() == entry_type::data || m_entries[i].type() == entry_type::whiteout)
		{
			continue; // no meta record: meta_offset stays 0
		}
		meta_offsets[i] = static_cast<std::uint32_t>(meta_writer.size());
		serialize_meta(meta_writer, m_entries[i]);
		meta_sizes[i] = static_cast<std::uint32_t>(meta_writer.size()) - meta_offsets[i];
	}

	byte_writer path_writer;
	std::vector<std::uint32_t> path_offsets(count);
	std::vector<std::uint16_t> path_lengths(count);
	for (std::size_t i = 0; i < count; ++i)
	{
		path_offsets[i] = static_cast<std::uint32_t>(path_writer.size());
		path_writer.put_text(m_entries[i].path);
		path_lengths[i] = static_cast<std::uint16_t>(m_entries[i].path.size());
	}

	const std::uint64_t index_size = static_cast<std::uint64_t>(count) * entry_record_size;
	const std::uint32_t slots = next_pow2_slots(count);
	const std::uint64_t hashtable_size = static_cast<std::uint64_t>(slots) * 4;
	const std::int64_t trailer_len = static_cast<std::int64_t>(
		dict_stored + meta_writer.size() + path_writer.size() + index_size + hashtable_size);

	assemble_timer.reset();

	// The primary's data budget is the cap minus its fixed overhead, which includes room for the
	// largest parts table this save can write (parts_table_reserve), so the volume count need not be
	// known before the first blob is placed. A cap below the minimum is refused before anything is
	// copied, encoded or written (HBA-0062).
	const std::uint64_t parts_reserve = parts_table_reserve(count);
	const std::uint64_t minimum = min_part_size(static_cast<std::uint64_t>(trailer_len), count);
	if (part_max_bytes < minimum)
	{
		// A save() at the set's recorded cap meets this when the directory has grown past it.
		throw std::runtime_error(std::format("hba: part size {} is too small; the smallest workable cap is {} bytes{}",
		                                     part_max_bytes, minimum,
		                                     recorded_cap ? "; run split with a larger --part-size" : ""));
	}
	constexpr auto int64_max = static_cast<std::uint64_t>(std::numeric_limits<std::int64_t>::max());
	const std::int64_t primary_data_cap = static_cast<std::int64_t>(std::min(part_max_bytes, int64_max) - header_size -
	                                                                static_cast<std::uint64_t>(trailer_len) - footer_size -
	                                                                parts_reserve);

	// Pass 0: each entry's blob. An entry read from disk whose content and transform have not
	// changed is copied as it is stored (spec sect. 8, "Unchanged entries"): nothing is read here,
	// the bytes are streamed from the held source file when the volume is written. Everything else
	// is prepared in memory: a new or replaced payload is encoded; an entry to recompress, or one
	// compressed against a dictionary that has since changed, is decoded (and so verified) and
	// encoded again; an encrypted entry whose path or key changed, or any entry when encryption is
	// turned on or off, is re-sealed (decrypt, encrypt) with its compressed form kept.
	//
	// No stored blob reaches the new files unverified (spec sect. 8: a corrupt entry is not carried
	// along; the save refuses). An entry decoded here is verified by that decode, one that open()
	// decoded was verified then, and the rest are checked after this pass. A failing entry does not
	// stop the pass: every one is collected, so the refusal names them all.
	const bool dictionary_changed = m_dictionary_replaced && m_dictionary != m_stored_dictionary;
	const bool key_changed = encrypting && !std::ranges::equal(key, m_key);
	std::vector<prepared_entry> prep(count);
	std::vector<std::size_t> unverified;                       // copied blobs nothing has decoded yet
	std::vector<std::pair<std::size_t, std::string>> failures; // entry index, cause
	for (std::size_t i = 0; i < count; ++i)
	{
		const entry& item = m_entries[i];
		const lazy_record& record = m_records[i];
		prepared_entry& p = prep[i];
		if (item.type() == entry_type::whiteout)
		{
			// Spec sect. 5: no blob; every content field zero, the hash that of empty input. Placed
			// nowhere (data_offset 0, pass 1), never compressed, encrypted or shared.
			p.hash = hash_content({});
			continue;
		}
		if (!record.on_disk)
		{
			content_digest hash{};
			{
				const detail::phase_timer timer(detail::phase::hash, item.raw.size());
				hash = hash_content(item.raw);
			}
			p = encode_payload(item.raw, hash, item.compress, m_compression_level, item.path, m_dictionary, encrypting, key);
			continue;
		}

		const stored_location at = locate(i);
		if (at.file->released())
		{
			// An earlier save had to close this file (see save() in archive.h). The payload is still
			// here for an open()ed archive; an edit()ed one has nothing left to write.
			if (!record.has_raw)
			{
				throw std::runtime_error(std::format(
					"hba: cannot save {}: its payload is in {}, which this archive no longer holds open; "
					"open the archive again",
					item.path, detail::path_text(at.file->path())));
			}
			p = encode_payload(item.raw, record.content_hash, item.compress, m_compression_level, item.path, m_dictionary, encrypting, key);
			continue;
		}

		const bool was_encrypted = (record.flags & entry_flag_encrypted) != 0;
		const bool dictionary_stale = (record.flags & entry_flag_dict) != 0 && dictionary_changed;
		const bool compress_changed = item.compress != record.stored_compress; // HBA-0046
		if (record.reencode || dictionary_stale || compress_changed)
		{
			// An explicit recompress, and a changed compress choice, follow the entry's choice; an
			// entry forced here only by its dictionary was compressed, and stays compressed.
			const bool compress = (record.reencode || compress_changed) ? item.compress : true;
			if (record.has_raw)
			{
				p = encode_payload(item.raw, record.content_hash, compress, m_compression_level, item.path, m_dictionary, encrypting, key);
			}
			else
			{
				std::vector<std::uint8_t> raw;
				try
				{
					raw = decode_stored(i, true);
				}
				catch (const std::runtime_error& error)
				{
					failures.emplace_back(i, error.what());
					continue;
				}
				p = encode_payload(raw, record.content_hash, compress, m_compression_level, item.path, m_dictionary, encrypting, key);
			}
			continue;
		}

		p.flags = record.flags;
		p.nonce = record.nonce;
		p.raw_size = record.raw_size;
		p.hash = record.content_hash;
		const bool path_changed = !record.stored_path.empty();
		if (was_encrypted == encrypting && (!encrypting || (!key_changed && !path_changed)))
		{
			p.source = at.file;
			p.source_offset = at.offset;
			p.source_logical = record.data_offset;
			p.stored_size = record.stored_size;
			if (!record.has_raw) // open() decoded and verified this blob, and the held file cannot change
			{
				unverified.push_back(i);
			}
			continue;
		}

		// Re-seal: the stored blob minus its old encryption, plus the new one. The compressed form is
		// kept (the new blob is never built from decompressed bytes), so a blob stored raw stays raw.
		std::vector<std::uint8_t> stage = read_stored(i);
		try
		{
			const std::string& stored_path = path_on_disk(i);
			if (was_encrypted)
			{
				const std::vector<std::uint8_t> aad = build_entry_aad(stored_path, record.content_hash);
				try
				{
					const detail::phase_timer timer(detail::phase::decrypt, stage.size());
					stage = aead_decrypt(m_key, record.nonce, stage, aad);
				}
				catch (const std::runtime_error& error)
				{
					throw std::runtime_error(std::format("{} for {}", error.what(), stored_path));
				}
			}
			if (!record.has_raw)
			{
				// The rest of the read pipeline, on a copy that is then dropped: this blob is carried
				// into the new files too, so it is verified like a copied one.
				(void)decode_entry(stage, stored_path, stored_path,
				                   static_cast<std::uint16_t>(record.flags & ~entry_flag_encrypted), {},
				                   record.content_hash, record.raw_size, stored_dictionary(), {});
			}
		}
		catch (const std::runtime_error& error)
		{
			failures.emplace_back(i, error.what());
			continue;
		}
		p.flags = static_cast<std::uint16_t>(record.flags & ~entry_flag_encrypted);
		p.nonce = {};
		seal_blob(p, std::move(stage), item.path, encrypting, key);
	}

	// The check of the copied blobs (spec sect. 8, "Unchanged entries"). It runs here, before any
	// ".tmp" exists, so a refused save has written nothing and every final file is as it was. The
	// price is one more read of the copied bytes, from files this archive holds without write
	// sharing: the bytes checked are the bytes copied. Entries are named by the path they have on
	// disk, which is the one a later remove of them needs.
	std::ranges::move(failing_blobs(unverified), std::back_inserter(failures));
	if (!failures.empty())
	{
		std::ranges::sort(failures, [this](const auto& a, const auto& b)
		{
			return path_on_disk(a.first) < path_on_disk(b.first);
		});
		std::string lines;
		for (const auto& [index, cause] : failures)
		{
			lines += std::format("\n  {}: {}", path_on_disk(index), cause);
		}
		throw std::runtime_error(std::format(
			"hba: the save is refused: {} of {} entries failed verification, and nothing was changed:{}\n"
			"remove or replace {} to make the archive saveable",
			failures.size(), count, lines, failures.size() == 1 ? "it" : "them (all in one save)"));
	}

	// Pass 1: logical data layout (contiguous across all volumes, each blob 16-byte aligned).
	// Shared blobs stay shared (spec sect. 4, HBA-0052): an entry copied from the very stored blob an
	// earlier copied entry uses (same logical data_offset in the source set, so the same volume and
	// offset, and the same size, flags, raw size and content hash; never an encrypted one, which is
	// re-sealed or bound to its path) points at that entry's one copy. Keyed on the logical offset,
	// not the offset inside a volume file: every sidecar starts at its own offset 0.
	std::vector<std::uint64_t> data_offsets(count);
	std::vector<bool> twin(count, false); // shares an earlier entry's blob: no bytes of its own
	std::uint64_t cursor = first_data_offset;
	{
		std::unordered_map<std::uint64_t, std::size_t> first_copy; // source logical offset -> first entry copying it
		for (std::size_t i = 0; i < count; ++i)
		{
			const prepared_entry& p = prep[i];
			if (m_entries[i].type() == entry_type::whiteout)
			{
				twin[i] = true; // no bytes of its own, and placed nowhere: data_offset 0 (spec sect. 5)
				data_offsets[i] = 0;
				continue;
			}
			if (p.source != nullptr && (p.flags & entry_flag_encrypted) == 0 && p.stored_size != 0)
			{
				const auto [it, inserted] = first_copy.try_emplace(p.source_logical, i);
				const prepared_entry& q = prep[it->second];
				if (!inserted && q.source == p.source && q.stored_size == p.stored_size && q.flags == p.flags &&
				    q.raw_size == p.raw_size && q.hash == p.hash)
				{
					twin[i] = true;
					data_offsets[i] = data_offsets[it->second]; // placed already: it comes first
					continue;
				}
			}
			data_offsets[i] = cursor;
			cursor = align_up(cursor + p.stored_size, data_alignment);
		}
	}
	const std::uint64_t data_end = cursor;
	const std::uint64_t data_used = data_end - first_data_offset;
	assemble_timer.emplace(detail::phase::assemble);

	// Assign blobs to volumes; a blob never straddles a boundary. ends[v] = logical end.
	std::vector<std::uint64_t> ends;
	std::uint64_t vol_start_logical = first_data_offset;
	int current_vol = 0;
	for (std::size_t i = 0; i < count; ++i)
	{
		if (twin[i])
		{
			continue; // its blob was placed with the entry it shares
		}
		const bool first_in_vol = (data_offsets[i] == vol_start_logical);
		const std::int64_t pos_in_vol =
			static_cast<std::int64_t>(data_offsets[i]) - static_cast<std::int64_t>(vol_start_logical);
		// The volume would end at the blob's aligned end (the next blob, or the next volume, starts on
		// the 16-byte boundary), so the padding counts against the cap: only a single blob larger than
		// the cap makes a volume exceed it (spec sect. 11).
		const std::int64_t blob_end = static_cast<std::int64_t>(
			align_up(static_cast<std::uint64_t>(pos_in_vol) + prep[i].stored_size, data_alignment));
		const std::int64_t cap =
			(current_vol == 0) ? primary_data_cap : static_cast<std::int64_t>(part_max_bytes);
		if (!first_in_vol && blob_end > cap)
		{
			ends.push_back(data_offsets[i]);
			vol_start_logical = data_offsets[i];
			++current_vol;
		}
	}
	ends.push_back(data_end);
	const std::size_t volume_count = ends.size();
	const std::size_t sidecar_count = volume_count - 1;
	if (sidecar_count > 0xFFFF)
	{
		// The parts table records sidecar_count as a u16 (spec sect. 11): refused before any write.
		throw std::runtime_error(std::format(
			"hba: part size {} would need {} sidecars; a set records at most 65535; use a larger part size",
			part_max_bytes, sidecar_count));
	}

	const std::uint64_t c0 = ends[0] - first_data_offset; // primary (volume 0) data length
	const std::uint64_t primary_data_end = first_data_offset + c0;

	// Parts table (only when actually spanned).
	byte_writer parts_writer;
	if (sidecar_count > 0)
	{
		parts_writer.put_u16(1); // parts table version
		parts_writer.put_u16(static_cast<std::uint16_t>(sidecar_count));
		parts_writer.put_u32(static_cast<std::uint32_t>(std::min<std::uint64_t>(part_max_bytes, 0xFFFFFFFFull)));
		std::uint64_t prev_end = ends[0];
		for (std::size_t v = 1; v < volume_count; ++v)
		{
			parts_writer.put_u64(ends[v] - prev_end);
			prev_end = ends[v];
		}
	}
	const std::uint64_t parts_len = parts_writer.size();

	// Trailer absolute offsets within the PRIMARY file (right after volume-0 data).
	const std::uint64_t dict_abs = primary_data_end;
	const std::uint64_t meta_abs = dict_abs + dict_stored;
	const std::uint64_t path_abs = meta_abs + meta_writer.size();
	const std::uint64_t index_abs = path_abs + path_writer.size();
	const std::uint64_t hashtable_abs = index_abs + index_size;
	const std::uint64_t parts_abs = hashtable_abs + hashtable_size;
	const std::uint64_t footer_abs = parts_abs + parts_len;

	// Index records (data offsets are LOGICAL, spanning volumes).
	byte_writer index_writer;
	for (std::size_t i = 0; i < count; ++i)
	{
		const entry& item = m_entries[i];
		index_writer.put_bytes(prep[i].hash);
		index_writer.put_u64(hash_name(item.path));
		index_writer.put_u64(data_offsets[i]);
		index_writer.put_u64(prep[i].stored_size);
		index_writer.put_u64(prep[i].raw_size);
		index_writer.put_u32(path_offsets[i]);
		index_writer.put_u16(path_lengths[i]);
		index_writer.put_u16(static_cast<std::uint16_t>(item.type()));
		index_writer.put_u16(prep[i].flags);
		index_writer.put_u32(meta_offsets[i]);
		index_writer.put_u32(meta_sizes[i]);
		index_writer.put_bytes(prep[i].nonce);
		index_writer.put_u16(0); // reserved
	}

	std::vector<std::uint32_t> table(slots, empty_slot);
	for (std::size_t i = 0; i < count; ++i)
	{
		std::uint32_t slot = static_cast<std::uint32_t>(hash_name(m_entries[i].path)) & (slots - 1);
		while (table[slot] != empty_slot)
		{
			slot = (slot + 1) & (slots - 1);
		}
		table[slot] = static_cast<std::uint32_t>(i);
	}
	byte_writer hashtable_writer;
	for (const std::uint32_t slot_value : table)
	{
		hashtable_writer.put_u32(slot_value);
	}

	// The PRIMARY file is header + volume-0 data + trailer + parts table + footer. The header and
	// everything after the data are built in memory; the data in between is written blob by blob.
	byte_writer head;
	head.put_bytes(magic);
	// Spec sect. 5: 1 when the archive holds a whiteout, else 0, so an archive without one stays
	// readable by version 0 readers.
	const bool any_whiteout =
		std::ranges::any_of(m_entries, [](const entry& item) { return item.type() == entry_type::whiteout; });
	head.put_u16(any_whiteout ? format_version_minor_whiteout : format_version_minor);
	std::uint16_t header_flags = 0;
	if (dict_stored != 0)
	{
		header_flags |= header_flag_has_dictionary;
	}
	if (encrypting)
	{
		header_flags |= header_flag_any_encrypted;
	}
	head.put_u16(header_flags);
	head.put_bytes(m_uuid);
	head.put_u32(static_cast<std::uint32_t>(m_encryption));
	head.put_u32(static_cast<std::uint32_t>(kdf_algo::none));
	head.put_u64(first_data_offset);
	head.put_u64(data_used); // total LOGICAL data across all volumes
	head.put_u64(dict_stored != 0 ? dict_abs : 0);
	head.put_u64(dict_stored);
	head.put_u64(meta_abs);
	head.put_u64(meta_writer.size());
	head.put_u64(path_abs);
	head.put_u64(path_writer.size());
	head.put_u64(index_abs);
	head.put_u64(index_size);
	head.put_u64(hashtable_abs);
	head.put_u32(static_cast<std::uint32_t>(count));
	head.put_u32(slots);
	if (head.size() != header_size)
	{
		throw std::runtime_error("hba: internal header size mismatch");
	}

	// The trailer starts where volume-0 data ends (dict_abs == meta_abs without a dictionary).
	const std::uint64_t trailer_offset = primary_data_end;
	byte_writer tail;
	tail.put_bytes(dict_section);
	tail.put_bytes(meta_writer.data());
	tail.put_bytes(path_writer.data());
	tail.put_bytes(index_writer.data());
	tail.put_bytes(hashtable_writer.data());
	tail.put_bytes(parts_writer.data());
	if (trailer_offset + tail.size() != footer_abs)
	{
		throw std::runtime_error("hba: internal trailer layout mismatch");
	}
	const content_digest trailer_hash = hash_content(tail.data());
	tail.put_u64(trailer_offset);
	tail.put_bytes(trailer_hash);
	tail.put_u32(static_cast<std::uint32_t>(parts_len)); // footer reserved := parts-table length
	tail.put_bytes(magic);
	assemble_timer.reset();

	// The blobs of the volume [volume_start, volume_end) as file segments; base is the logical
	// offset that sits at the file's offset 0.
	const auto add_blob_segments = [&](std::vector<detail::file_segment>& segments, std::uint64_t volume_start,
	                                   std::uint64_t volume_end, std::uint64_t base)
	{
		for (std::size_t i = 0; i < count; ++i)
		{
			if (twin[i] || data_offsets[i] < volume_start || data_offsets[i] >= volume_end || prep[i].stored_size == 0)
			{
				continue;
			}
			detail::file_segment segment;
			segment.offset = data_offsets[i] - base;
			segment.size = prep[i].stored_size;
			if (prep[i].source != nullptr)
			{
				segment.source = prep[i].source;
				segment.source_offset = prep[i].source_offset;
			}
			else
			{
				segment.bytes = prep[i].blob;
			}
			segments.push_back(segment);
		}
	};

	// Where the file system cannot replace an open file, the swap first closes this archive's own
	// handles on the file it replaces (they are no longer needed: every volume is written and
	// proven by then). See save() in archive.h for what that leaves of the archive object.
	const auto release_held = [this](const std::filesystem::path& target)
	{
		for (const volume_ref& volume : m_volumes)
		{
			std::error_code ec;
			if (!volume.file->released() && std::filesystem::equivalent(volume.file->path(), target, ec))
			{
				volume.file->release();
			}
		}
	};

	// Two-phase save (spec sect. 8, "Saving"): every volume is first written in full to a sibling
	// "<file>.tmp", flushed to the device and re-read against the bytes it was given: those in
	// memory, and for a copied blob a second read of its source (detail::write_durable). Only when
	// all of them are proven is each swapped over its final
	// name by one atomic rename (detail::swap_durable). An existing file is never written in
	// place, so each final path holds either its complete old contents or its complete new ones.
	//
	// Scope of that guarantee, precisely:
	// - It covers process death (crash, kill). It is not a power-loss guarantee: the contents are
	//   flushed to the device, but the directory entry the rename changes is not, so a power cut
	//   can still lose the last swap.
	// - It is per file. A spanned set is swapped one volume at a time (primary first), so a kill
	//   between two swaps can leave old and new volumes mixed. That is detected, never misread:
	//   open() and mount() check every sidecar's length against the primary's parts table (spec
	//   sect. 11), and every read checks each entry's content hash (spec sect. 4).
	// - A failure BEFORE the first swap (a write or its re-read proof, or the first swap itself)
	//   deletes the .tmp files this save created and leaves every final path as it was. A failure
	//   AFTER a swap has happened must not delete the remaining .tmp files: they are complete and
	//   flushed, and with the earlier volumes already replaced they are the only copy of the new
	//   set, so deleting them would destroy both sets. They are kept, and the error names each
	//   final file still waiting for its .tmp (renaming each over its final name completes the new
	//   set). A kill leaves its .tmp files behind too; they are inert (readers ignore them), and
	//   the next successful save of the set overwrites or sweeps them.

	std::vector<std::filesystem::path> written{path};
	std::vector<std::filesystem::path> temps{detail::temp_path_for(path)}; // parallel to written
	std::size_t swapped = 0; // files already swapped into place
	// Only the temps this save created (spec sect. 8): write_durable deletes its own file when it
	// fails after creating it, and a create that fails (the name is taken, by a concurrent writer's
	// temp for one) made nothing, so its name is never removed here.
	std::size_t created = 0;
	const auto discard_temps = [&temps, &created]
	{
		for (std::size_t i = 0; i < created; ++i)
		{
			detail::remove_file_quietly(temps[i]);
		}
	};
	// A standing temp the check above proved stale is removed just before this save creates its
	// own at that name; any other name that is taken fails the create.
	const auto clear_stale = [&stale_temps](const std::filesystem::path& temp)
	{
		if (std::ranges::find(stale_temps, temp) != stale_temps.end())
		{
			detail::remove_file_quietly(temp);
		}
	};
	try
	{
		{
			std::vector<detail::file_segment> segments;
			segments.push_back({0, head.size(), head.data()});
			add_blob_segments(segments, first_data_offset, primary_data_end, 0);
			segments.push_back({trailer_offset, tail.size(), tail.data()});
			clear_stale(temps.back());
			detail::write_durable(temps.back(), segments, trailer_offset + tail.size());
			++created;
		}

		// Sidecar data files: <path>p1, <path>p2, ...
		std::uint64_t sidecar_start = ends[0];
		for (std::size_t v = 1; v < volume_count; ++v)
		{
			std::vector<detail::file_segment> segments;
			add_blob_segments(segments, sidecar_start, ends[v], sidecar_start);
			const std::filesystem::path sidecar_file = sidecar_path(path, static_cast<int>(v));
			written.push_back(sidecar_file);
			temps.push_back(detail::temp_path_for(sidecar_file));
			clear_stale(temps.back());
			detail::write_durable(temps.back(), segments, ends[v] - sidecar_start);
			++created;
			sidecar_start = ends[v];
		}

		for (; swapped < written.size(); ++swapped)
		{
			if (swapped > 0)
			{
				detail::test_pause_between_swaps();
			}
			const std::filesystem::path& target = written[swapped];
			detail::swap_durable(temps[swapped], target, [&] { release_held(target); });
		}
	}
	catch (const std::exception& error)
	{
		if (swapped == 0)
		{
			discard_temps();
			throw;
		}
		// The set is mixed and the remaining .tmp files are its new volumes: keep them, say where.
		std::string waiting;
		for (std::size_t i = swapped; i < written.size(); ++i)
		{
			waiting += std::format("\n  {} is waiting for {}", detail::path_text(written[i]), detail::path_text(temps[i]));
		}
		throw std::runtime_error(std::format(
			"{}\nhba: the save is incomplete: {} of {} files were replaced, so the set is mixed. The complete "
			"new files were kept; rename each .tmp over its final name to finish the new set:{}\n{}",
			error.what(), swapped, written.size(), waiting, pending_save_hint(path)));
	}
	catch (...)
	{
		if (swapped == 0)
		{
			discard_temps();
		}
		throw;
	}

	// Sweep away sidecars left by a previous, larger split of this archive, plus the .tmp volumes
	// an earlier save orphaned when it was killed between writing and swapping them (the cleanup
	// above runs on a failure, never on a kill). Stops at the first index with neither.
	for (int v = static_cast<int>(volume_count);; ++v)
	{
		const std::filesystem::path stale = sidecar_path(path, v);
		const std::filesystem::path stale_temp = detail::temp_path_for(stale);
		std::error_code ec;
		if (!std::filesystem::exists(stale, ec) && !std::filesystem::exists(stale_temp, ec))
		{
			break;
		}
		detail::remove_file_quietly(stale);
		detail::remove_file_quietly(stale_temp);
	}

	adopt_written(path, encrypting ? key : std::span<const std::uint8_t>{});
	return written;
}

std::vector<std::filesystem::path> archive::standing_temp_targets(const std::filesystem::path& path)
{
	std::vector<std::filesystem::path> targets{path};
	std::vector<std::filesystem::path> sidecars = detail::sidecars_with_temps(path); // throws if unlistable
	// By sidecar number (p2 before p10; leading zeros tie on text), the order the message lists them in.
	const std::size_t digits_at = path.filename().native().size() + 1; // past "<name>p"
	// Native names (wide on Windows, bytes on POSIX). The digits are read out of the full path, which
	// outlives the views: filename() would be a temporary.
	using native_view = std::basic_string_view<std::filesystem::path::value_type>;
	const auto digits_of = [&](const std::filesystem::path& sidecar)
	{
		const native_view full = sidecar.native();
		const native_view digits = full.substr(full.size() - (sidecar.filename().native().size() - digits_at));
		const std::size_t nonzero = digits.find_first_not_of(std::filesystem::path::value_type('0'));
		return nonzero == native_view::npos ? native_view() : digits.substr(nonzero);
	};
	std::ranges::sort(sidecars, [&](const std::filesystem::path& a, const std::filesystem::path& b)
	{
		const native_view da = digits_of(a);
		const native_view db = digits_of(b);
		if (da.size() != db.size())
		{
			return da.size() < db.size();
		}
		return da != db ? da < db : a.native() < b.native();
	});
	targets.insert(targets.end(), std::make_move_iterator(sidecars.begin()), std::make_move_iterator(sidecars.end()));
	return targets;
}

std::vector<std::filesystem::path> archive::check_standing_temps(const std::filesystem::path& path,
                                                                std::span<const std::filesystem::path> targets) const
{
	std::vector<std::filesystem::path> standing;
	for (const std::filesystem::path& target : targets)
	{
		std::error_code ec;
		const std::filesystem::path temp = detail::temp_path_for(target);
		if (std::filesystem::exists(temp, ec))
		{
			standing.push_back(temp);
		}
	}
	if (standing.empty())
	{
		return standing;
	}
	std::string listed;
	for (const std::filesystem::path& temp : standing)
	{
		listed += (listed.empty() ? "" : ", ") + detail::path_text(temp);
	}
	const std::string refusal = std::format("interrupted save files present: {}; run finish-save", listed);

	// They may be an interrupted save's material (finish_save). Only when this save writes over the
	// set the archive was read from, and that set passes a full verify as it stands on disk, are they
	// provably stale (roll-forward would refuse them: step 2b), so the save may overwrite them.
	std::error_code ec;
	const bool own_set = !m_volumes.empty() && std::filesystem::equivalent(m_volumes.front().file->path(), path, ec);
	if (!own_set)
	{
		throw std::runtime_error("hba: " + refusal);
	}
	std::string failures;
	try
	{
		const archive current = mount_retrying(path, m_key);
		std::vector<std::size_t> all(current.m_entries.size());
		for (std::size_t i = 0; i < all.size(); ++i)
		{
			all[i] = i;
		}
		for (const auto& [index, cause] : current.failing_blobs(all))
		{
			failures += std::format("\n  {}: {}", current.m_entries[index].path, cause);
		}
	}
	catch (const std::runtime_error& error)
	{
		failures = std::format("\n  {}", error.what());
	}
	if (!failures.empty())
	{
		throw std::runtime_error(std::format("hba: the save is refused: the current set does not verify:{}\n{}",
		                                     failures, refusal));
	}
	// Provably stale. The save removes each just before it creates that temp anew (write_durable
	// never writes into a file that already stands at a temp name); the rest go in the sweep.
	return standing;
}

void archive::adopt_written(const std::filesystem::path& path, std::span<const std::uint8_t> key)
{
	// The directory of the files just written (proven byte for byte by the save), held as open()
	// holds them. Entry i of the files is entry i here: the save writes the index in this order.
	archive written;
	try
	{
		written = mount_retrying(path, key);
	}
	catch (const std::exception& error)
	{
		throw std::runtime_error(std::format("hba: saved {}, but re-reading it failed: {}; open it again",
		                                     detail::path_text(path), error.what()));
	}
	if (written.m_entries.size() != m_entries.size())
	{
		throw std::runtime_error(
			std::format("hba: saved {}, but it changed before it could be re-read; open it again", detail::path_text(path)));
	}
	for (std::size_t i = 0; i < m_entries.size(); ++i)
	{
		if (written.m_entries[i].path != m_entries[i].path)
		{
			throw std::runtime_error(
				std::format("hba: saved {}, but it changed before it could be re-read; open it again", detail::path_text(path)));
		}
	}
	for (std::size_t i = 0; i < m_entries.size(); ++i)
	{
		entry& item = written.m_entries[i];
		lazy_record& record = written.m_records[i];
		item.compress = m_entries[i].compress;
		record.stored_compress = item.compress;
		if (m_records[i].has_raw)
		{
			item.raw = std::move(m_entries[i].raw);
			record.has_raw = true;
		}
	}
	m_entries = std::move(written.m_entries);
	m_records = std::move(written.m_records);
	m_volumes = std::move(written.m_volumes);
	m_key.assign(key.begin(), key.end());
	m_dictionary = std::move(written.m_dictionary);
	m_dictionary_replaced = false;
	m_stored_dictionary.clear();
	m_spanned = written.m_spanned;
	m_cap_unrecorded = false;
	rebuild_index();
}

void archive::save(const std::filesystem::path& path, std::span<const std::uint8_t> key)
{
	throw_if_mounted(m_mounted, "save");
	if (m_cap_unrecorded)
	{
		// Spec sect. 8, "Re-saving a spanned set" (HBA-0042): never silently turned into one file.
		throw std::runtime_error(
			"hba: the set records no cap (part_size_bytes 0); give an explicit cap or ask for a single file");
	}
	// Spec sect. 8, "Re-saving a spanned set": an archive opened from a spanned set carries its cap
	// in m_part_size_bytes and is written as a spanned set again. A single file is just a spanned
	// save with an unreachable cap: no sidecars, byte-identical to a standalone writer. One
	// implementation of the on-disk layout, so the two cannot drift. A set that now fits under its
	// cap is written as one file, as a first split is (spec sect. 8); this object keeps the cap, so
	// its later saves split again once the data outgrows it.
	constexpr auto unreachable = static_cast<std::uint64_t>(std::numeric_limits<std::int64_t>::max());
	const std::uint64_t cap = (m_part_size_bytes != 0) ? std::min(m_part_size_bytes, unreachable) : unreachable;
	(void)save_set(path, cap, key, m_part_size_bytes != 0);
}

archive archive::open(const std::filesystem::path& path, std::span<const std::uint8_t> key)
{
	// The directory is read as a mount reads it (one snapshot of the set, files held open), then
	// every payload is decoded into memory. decode_stored reverses the on-disk pipeline and checks
	// content_hash (spec sect. 4), so one bad entry fails the whole open. The stored blobs are not
	// kept in memory: a save copies them from the held files.
	archive result = mount_retrying(path, key);
	result.m_mounted = false;
	for (std::size_t i = 0; i < result.m_entries.size(); ++i)
	{
		if (result.m_entries[i].type() == entry_type::whiteout)
		{
			continue; // no blob (HBA-0072)
		}
		result.m_entries[i].raw = result.decode_stored(i);
		result.m_records[i].has_raw = true;
	}
	return result;
}

archive archive::edit(const std::filesystem::path& path, std::span<const std::uint8_t> key)
{
	archive result = mount_retrying(path, key);
	result.m_mounted = false;
	return result;
}

archive archive::mount(const std::filesystem::path& path, std::span<const std::uint8_t> key)
{
	return mount_retrying(path, key);
}

archive archive::mount_retrying(const std::filesystem::path& path, std::span<const std::uint8_t> key)
{
	// A save of a spanned set swaps its files one at a time (spec sect. 8, "Saving"), so a save
	// that lands while this is opening the primary and then each sidecar can hand it old and new
	// volumes. mount_once reports that as set_changed: a volume whose name no longer holds the file
	// it opened, or a sidecar missing or of the wrong length. A save in progress settles within
	// milliseconds, so those are retried; what persists is a genuinely incomplete set and fails with
	// its own message. A read never proceeds on a mixed set.
	const auto sidecar_of = [&path](int k) { return sidecar_path(path, k); };
	for (int attempt = 1;; ++attempt)
	{
		try
		{
			return mount_once(path, sidecar_of, key);
		}
		catch (const set_changed&)
		{
			if (attempt >= mount_attempts)
			{
				throw;
			}
			std::this_thread::sleep_for(mount_retry_delay);
		}
	}
}

archive archive::mount_once(const std::filesystem::path& path,
                            const std::function<std::filesystem::path(int)>& sidecar_of,
                            std::span<const std::uint8_t> key)
{
	// Every volume is opened once and held for the archive's lifetime, so it reads one snapshot
	// even after the files are replaced by name (detail::mounted_file, HBA-0026).
	auto primary = std::make_shared<detail::mounted_file>(path);
	const std::uint64_t file_size = primary->size();
	if (file_size < header_size + footer_size)
	{
		throw std::runtime_error("hba: file too small to be an archive");
	}

	// Reads a byte range from the primary (structure only; never the bulk data).
	auto read_at = [&](std::uint64_t offset, std::size_t size) -> std::vector<std::uint8_t>
	{
		std::vector<std::uint8_t> buffer(size);
		primary->read_at(offset, buffer);
		return buffer;
	};

	// Header.
	const header_fields h = parse_header(read_at(0, header_size));

	archive result;
	result.m_uuid = h.uuid;
	result.m_encryption = h.encryption;
	const std::uint64_t dict_offset = h.dict_offset;
	const std::uint64_t dict_size = h.dict_size;
	const std::uint64_t meta_abs = h.meta_offset;
	const std::uint64_t path_abs = h.pathblob_offset;
	const std::uint32_t entry_count = h.entry_count;

	const bool encrypted = (result.m_encryption != encryption_algo::none);
	if (encrypted && key.size() != aead_key_size)
	{
		throw std::runtime_error("hba: this archive is encrypted; a 32-byte key is required to open it");
	}

	// Footer, then the header checked against it (spec sect. 10) before any trailer byte is read.
	const footer_fields f = parse_footer(read_at(file_size - footer_size, footer_size));
	validate_header(h, f, file_size);
	const std::uint64_t trailer_offset = f.trailer_offset;
	const std::uint32_t parts_len = f.parts_len;
	const std::uint64_t trailer_end = file_size - footer_size;

	// Trailer region (dict + meta + paths + index + hashtable + parts) - small; the bulk data
	// before trailer_offset is never read at mount time.
	const std::vector<std::uint8_t> trailer =
		read_at(trailer_offset, static_cast<std::size_t>(trailer_end - trailer_offset));
	if (hash_content(trailer) != f.trailer_hash)
	{
		throw std::runtime_error("hba: trailer hash mismatch (corrupt archive)");
	}

	// The trailer is addressed by absolute file offset; rebase into the `trailer` buffer.
	auto trailer_reader_at = [&](std::uint64_t abs) -> byte_reader
	{
		byte_reader reader(trailer);
		reader.seek(static_cast<std::size_t>(abs - trailer_offset));
		return reader;
	};

	// Dictionary.
	if (dict_offset != 0 && dict_size != 0)
	{
		const std::size_t rel = static_cast<std::size_t>(dict_offset - trailer_offset);
		const std::span<const std::uint8_t> dict_bytes(trailer.data() + rel, static_cast<std::size_t>(dict_size));
		if (encrypted)
		{
			if (dict_bytes.size() < aead_nonce_size + aead_tag_size)
			{
				throw std::runtime_error("hba: dictionary section too small to be encrypted");
			}
			// The dictionary's tag is the first thing the key meets: a failure is a wrong key, worded
			// as every other wrong key is (HBA-0061; AES-GCM cannot tell it from a changed section,
			// which the trailer hash has already ruled out).
			try
			{
				result.m_dictionary = aead_decrypt(key, dict_bytes.subspan(0, aead_nonce_size),
				                                   dict_bytes.subspan(aead_nonce_size), dict_aad_span());
			}
			catch (const detail::aead_authentication_failed&)
			{
				throw wrong_key_error(std::format(
					"hba: wrong key for {}: its dictionary does not authenticate under the key given", detail::path_text(path)));
			}
		}
		else
		{
			result.m_dictionary.assign(dict_bytes.begin(), dict_bytes.end());
		}
	}

	// Index records.
	byte_reader index_reader = trailer_reader_at(h.index_offset);
	const std::vector<raw_record> records = read_records(index_reader, entry_count);
	validate_records(h, records);

	// Volume map: volume 0 is the primary's data region [data_offset, trailer_offset).
	result.m_volumes.push_back({primary, h.data_offset, trailer_offset - h.data_offset, h.data_offset});
	if (parts_len != 0)
	{
		const std::uint64_t parts_abs = trailer_end - parts_len;
		byte_reader parts_reader = trailer_reader_at(parts_abs);
		const std::uint16_t parts_version = parts_reader.get_u16();
		if (parts_version != 1)
		{
			throw std::runtime_error(std::format("hba: unsupported spanned parts table version {}", parts_version));
		}
		const std::uint16_t sidecar_count = parts_reader.get_u16();
		result.m_spanned = true;
		result.m_part_size_bytes = parts_reader.get_u32();
		result.m_cap_unrecorded = (result.m_part_size_bytes == 0); // reads normally; save() refuses (HBA-0042)
		std::vector<std::uint64_t> sidecar_lengths(sidecar_count);
		for (std::uint16_t k = 0; k < sidecar_count; ++k)
		{
			sidecar_lengths[k] = parts_reader.get_u64();
		}
		validate_spanned_length(h, trailer_offset - h.data_offset, sidecar_lengths);

		std::uint64_t logical = trailer_offset; // == data_offset + primary data length
		for (std::uint16_t k = 0; k < sidecar_count; ++k)
		{
			const std::uint64_t sidecar_len = sidecar_lengths[k];
			const std::filesystem::path sidecar = sidecar_of(k + 1);
			std::error_code ec;
			if (!std::filesystem::exists(sidecar, ec))
			{
				throw set_changed(std::format(
					"hba: archive is split but data part '{}' is missing - all .hbapN parts must sit alongside the .hba",
					detail::path_text(sidecar.filename())));
			}
			auto sidecar_file = std::make_shared<detail::mounted_file>(sidecar);
			if (sidecar_file->size() != sidecar_len)
			{
				throw set_changed(std::format(
					"hba: data part '{}' is the wrong size (expected {}, found {}) - the archive is corrupt or incomplete",
					detail::path_text(sidecar.filename()), sidecar_len, sidecar_file->size()));
			}
			result.m_volumes.push_back({std::move(sidecar_file), logical, sidecar_len, 0});
			logical += sidecar_len;
		}

		// Every volume is open. Each name must still hold the file opened under it, else a save
		// swapped part of the set in between and these handles may mix two sets (see mount()).
		for (const volume_ref& volume : result.m_volumes)
		{
			if (!volume.file->still_at_path())
			{
				throw set_changed(std::format(
					"hba: {} was replaced while the set was being mounted (a save of it is in progress or was "
					"interrupted); mount it again",
					detail::path_text(volume.file->path())));
			}
		}
	}

	// Build lightweight entries (path + meta only) and stash the lazy records.
	result.m_entries.reserve(entry_count);
	result.m_records.reserve(entry_count);
	for (const raw_record& record : records)
	{
		entry item;
		item.path = trailer_reader_at(path_abs + record.path_offset).get_text(record.path_length);
		if (const std::string reason = invalid_path_reason(item.path); !reason.empty())
		{
			// Spec sect. 10 record validation, a valid path (sect. 6; HBA-0065).
			throw std::runtime_error(std::format("corrupt archive: invalid entry path '{}': {}", printable_path(item.path),
			                                     reason));
		}
		const auto type = static_cast<entry_type>(record.type);
		if (record.meta_size > 0 && type != entry_type::data)
		{
			byte_reader meta_reader = trailer_reader_at(meta_abs + record.meta_offset);
			item.meta = parse_meta(meta_reader, type);
		}
		else
		{
			switch (type)
			{
			case entry_type::data: item.meta = std::monostate{}; break;
			case entry_type::image: item.meta = image_meta{}; break;
			case entry_type::spritesheet: item.meta = spritesheet_meta{}; break;
			case entry_type::audio: item.meta = audio_meta{}; break;
			case entry_type::whiteout: item.meta = whiteout_meta{}; break;
			default: throw std::runtime_error("hba: unknown entry type on disk");
			}
		}
		item.content_hash = record.content_hash;
		if (type == entry_type::whiteout)
		{
			// No blob (validated above): nothing on disk to read, copy or verify, and nothing to decode.
			item.compress = false;
			lazy_record marker = in_memory_record();
			marker.content_hash = record.content_hash;
			marker.stored_compress = false;
			result.m_records.push_back(marker);
			result.m_entries.push_back(std::move(item));
			continue;
		}
		item.compress = (type != entry_type::audio);
		item.stored_size = record.stored_size;
		item.on_disk_flags = record.entry_flags;
		item.raw_size = record.raw_size;
		// item.raw stays empty - materialize() reads and decodes it on demand.

		lazy_record lazy;
		lazy.on_disk = true;
		lazy.data_offset = record.data_offset;
		lazy.stored_size = record.stored_size;
		lazy.raw_size = record.raw_size;
		lazy.flags = record.entry_flags;
		lazy.nonce = record.nonce;
		lazy.content_hash = record.content_hash;
		lazy.stored_compress = item.compress;

		result.m_records.push_back(lazy);
		result.m_entries.push_back(std::move(item));
	}

	result.m_mounted = true;
	result.m_key.assign(key.begin(), key.end());
	result.rebuild_index();
	return result;
}

std::vector<std::uint8_t> archive::materialize(std::string_view path) const
{
	const auto it = m_index.find(std::string(path));
	if (it == m_index.end())
	{
		return {};
	}
	if (m_entries[it->second].type() == entry_type::whiteout)
	{
		throw_whiteout_read(m_entries[it->second].path);
	}
	const lazy_record& record = m_records[it->second];
	if (record.has_raw || !record.on_disk)
	{
		return m_entries[it->second].raw; // verified by open(), or added in memory: nothing to read
	}
	return decode_stored(it->second);
}

archive::lazy_record archive::in_memory_record()
{
	lazy_record record;
	record.has_raw = true;
	return record;
}

archive::stored_location archive::locate(std::size_t index) const
{
	const lazy_record& record = m_records[index];

	// Resolve the volume holding this logical offset (highest volume start <= the offset).
	const volume_ref* volume = &m_volumes.front();
	for (std::size_t v = m_volumes.size(); v-- > 0;)
	{
		if (record.data_offset >= m_volumes[v].logical_start)
		{
			volume = &m_volumes[v];
			break;
		}
	}
	require_blob_in_volume(m_entries[index].path, record.data_offset, record.stored_size, volume->logical_start,
	                       volume->byte_len);
	return {volume->file.get(), volume->phys_base + (record.data_offset - volume->logical_start)};
}

std::vector<std::uint8_t> archive::read_stored(std::size_t index) const
{
	// Read through the handle the archive holds, not by name: the bytes come from the file its
	// index describes, even when the name has since been given to a newer save.
	const stored_location at = locate(index);
	std::vector<std::uint8_t> stage(static_cast<std::size_t>(m_records[index].stored_size));
	at.file->read_at(at.offset, stage);
	return stage;
}

std::vector<std::uint8_t> archive::decode_stored(std::size_t index, bool name_as_stored) const
{
	if (m_entries[index].type() == entry_type::whiteout)
	{
		throw_whiteout_read(m_entries[index].path); // no blob; callers skip whiteouts, this is the guard
	}
	const lazy_record& record = m_records[index];
	const std::string& stored_path = path_on_disk(index);
	return decode_entry(read_stored(index), name_as_stored ? stored_path : m_entries[index].path, stored_path,
	                    record.flags, record.nonce, record.content_hash, record.raw_size, stored_dictionary(),
	                    m_key);
}

void archive::verify_key() const
{
	if (m_volumes.empty())
	{
		return; // a new archive: nothing was read with a key
	}

	// The primary's header as this archive read it (the held handle is the same snapshot): the
	// archive's encryption on disk, not set_encryption()'s, and whether the read decrypted a
	// dictionary. That dictionary's AEAD tag passed then, under m_key, so the key is proven.
	std::vector<std::uint8_t> head(header_size);
	m_volumes.front().file->read_at(0, head);
	const header_fields h = parse_header(head);
	if (h.encryption == encryption_algo::none || (h.dict_offset != 0 && h.dict_size != 0))
	{
		return;
	}

	// Up to 3 of the smallest encrypted blobs on disk, by stored_size, ties broken by the entry's
	// current path (byte order). An entry added or replaced since the read has no blob to probe.
	constexpr std::size_t probe_count = 3;
	std::vector<std::size_t> candidates;
	for (std::size_t i = 0; i < m_records.size(); ++i)
	{
		if (m_records[i].on_disk && (m_records[i].flags & entry_flag_encrypted) != 0)
		{
			candidates.push_back(i);
		}
	}
	if (candidates.empty())
	{
		return;
	}
	const std::size_t probes = std::min(probe_count, candidates.size());
	std::partial_sort(candidates.begin(), candidates.begin() + static_cast<std::ptrdiff_t>(probes), candidates.end(),
	                  [this](std::size_t a, std::size_t b)
	                  {
		                  if (m_records[a].stored_size != m_records[b].stored_size)
		                  {
			                  return m_records[a].stored_size < m_records[b].stored_size;
		                  }
		                  return m_entries[a].path < m_entries[b].path;
	                  });

	// Authenticate only: decrypt each blob under its AAD (the path it was stored under) and drop
	// the plaintext. One that authenticates proves the key. Only a failed tag check counts against
	// the key: when none authenticates and a probe failed for another reason (a blob outside its
	// volume, a short read, a blob shorter than a tag, a crypto provider error), the first such
	// error is thrown as that entry's read error, never reported as a wrong key.
	std::optional<std::string> read_error;
	for (std::size_t p = 0; p < probes; ++p)
	{
		const std::size_t index = candidates[p];
		const lazy_record& record = m_records[index];
		try
		{
			const std::vector<std::uint8_t> stage = read_stored(index);
			const std::vector<std::uint8_t> aad = build_entry_aad(path_on_disk(index), record.content_hash);
			const detail::phase_timer timer(detail::phase::decrypt, stage.size());
			(void)aead_decrypt(m_key, record.nonce, stage, aad);
			return; // one entry authenticates: the key is the archive's
		}
		catch (const detail::aead_authentication_failed&)
		{
		}
		catch (const std::runtime_error& error)
		{
			if (!read_error)
			{
				read_error = std::format("hba: key check could not read '{}': {}", m_entries[index].path, error.what());
			}
		}
	}
	if (read_error)
	{
		throw std::runtime_error(*read_error);
	}
	throw wrong_key_error(std::format(
		"hba: wrong key for {}: none of its {} smallest encrypted entries authenticates under the key given",
		detail::path_text(m_volumes.front().file->path()), probes));
}

std::vector<std::pair<std::size_t, std::string>> archive::failing_blobs(std::span<const std::size_t> indices) const
{
	// Two entries may share one stored blob (same offset, sizes, flags and content hash; never an
	// encrypted one, whose AAD binds its path). It is checked once, under the first of them.
	std::vector<std::size_t> unique;                        // entry indices to decode
	std::vector<std::pair<std::size_t, std::size_t>> twins; // entry index, its blob's slot in unique
	std::unordered_map<std::uint64_t, std::size_t> slot_of; // data_offset -> slot in unique
	std::uint64_t raw_bytes = 0;
	for (const std::size_t index : indices)
	{
		if (m_entries[index].type() == entry_type::whiteout)
		{
			continue; // no blob to check (spec sect. 5)
		}
		const lazy_record& record = m_records[index];
		if ((record.flags & entry_flag_encrypted) == 0 && record.stored_size != 0)
		{
			const auto [it, inserted] = slot_of.try_emplace(record.data_offset, unique.size());
			if (!inserted)
			{
				const lazy_record& first = m_records[unique[it->second]];
				if (first.stored_size == record.stored_size && first.raw_size == record.raw_size &&
				    first.flags == record.flags && first.content_hash == record.content_hash)
				{
					twins.emplace_back(index, it->second);
					continue;
				}
			}
		}
		unique.push_back(index);
		raw_bytes += record.raw_size;
	}
	std::vector<std::pair<std::size_t, std::string>> failures;
	if (unique.empty())
	{
		return failures;
	}

	// Each worker takes the next entry, reads its blob, runs it through the read pipeline
	// (decode_stored: decrypt, decompress, content hash) and drops the decoded bytes, so a worker
	// holds one entry at a time. A failed check is recorded against its entry and the pass goes on;
	// anything else (out of memory) stops the pass and is thrown from here.
	const detail::phase_timer timer(detail::phase::verify, raw_bytes);
	const auto check = [this](std::size_t index) -> std::string
	{
		try
		{
			(void)decode_stored(index, true);
			return {};
		}
		catch (const std::runtime_error& error)
		{
			const std::string cause = error.what();
			return cause.empty() ? std::string("hba: unreadable entry") : cause;
		}
	};
	std::vector<std::string> causes(unique.size()); // by slot; empty = verified
	std::atomic<std::size_t> next{0};
	std::mutex fault_mutex;
	std::exception_ptr fault;
	const auto work = [&]
	{
		const detail::phase_timing_pause pause;
		try
		{
			for (std::size_t slot = next.fetch_add(1); slot < unique.size(); slot = next.fetch_add(1))
			{
				causes[slot] = check(unique[slot]);
			}
		}
		catch (...)
		{
			next.store(unique.size());
			const std::lock_guard lock(fault_mutex);
			if (!fault)
			{
				fault = std::current_exception();
			}
		}
	};
	{
		const unsigned hardware = std::max(1u, std::thread::hardware_concurrency());
		const std::size_t workers = std::min<std::size_t>(std::min(hardware, verify_threads_max), unique.size());
		std::vector<std::jthread> threads; // joined at the end of this block
		threads.reserve(workers);
		for (std::size_t w = 1; w < workers; ++w)
		{
			try
			{
				threads.emplace_back(work);
			}
			catch (const std::system_error&)
			{
				break; // no more threads to be had: those running, and this one, do the work
			}
		}
		work();
	}
	if (fault)
	{
		std::rethrow_exception(fault);
	}

	std::vector<bool> twin_failed(twins.size(), false);
	for (std::size_t slot = 0; slot < unique.size(); ++slot)
	{
		if (causes[slot].empty())
		{
			continue;
		}
		for (std::size_t t = 0; t < twins.size(); ++t)
		{
			twin_failed[t] = twin_failed[t] || twins[t].second == slot;
		}
		failures.emplace_back(unique[slot], std::move(causes[slot]));
	}
	// An entry sharing a blob that failed fails too; decoding it again words the cause for its path.
	const detail::phase_timing_pause pause;
	for (std::size_t t = 0; t < twins.size(); ++t)
	{
		if (twin_failed[t])
		{
			std::string cause = check(twins[t].first);
			if (!cause.empty())
			{
				failures.emplace_back(twins[t].first, std::move(cause));
			}
		}
	}
	return failures;
}

namespace
{

// What finish_save needs to know about a primary before verifying anything (spec sect. 8,
// "Finishing an interrupted save", step 1): whether it is encrypted, and the sidecar count N its
// parts table names (0 for a single file). Read from the header, footer and parts table only; the
// full verify of step 2c follows. nullopt when the file is missing or too damaged to say.
struct set_shape
{
	bool encrypted = false;
	std::uint16_t sidecar_count = 0;
};

[[nodiscard]] std::optional<set_shape> read_set_shape(const std::filesystem::path& path)
{
	std::error_code ec;
	if (!std::filesystem::is_regular_file(path, ec))
	{
		return std::nullopt;
	}
	try
	{
		const detail::mounted_file file(path);
		if (file.size() < header_size + footer_size)
		{
			return std::nullopt;
		}
		std::vector<std::uint8_t> head(header_size);
		file.read_at(0, head);
		std::vector<std::uint8_t> foot(footer_size);
		file.read_at(file.size() - footer_size, foot);
		const header_fields h = parse_header(head);
		const footer_fields f = parse_footer(foot);
		set_shape shape;
		shape.encrypted = (h.encryption != encryption_algo::none);
		if (f.parts_len != 0)
		{
			if (f.parts_len < 8 || f.parts_len > file.size() - header_size - footer_size)
			{
				return std::nullopt;
			}
			std::vector<std::uint8_t> parts(8);
			file.read_at(file.size() - footer_size - f.parts_len, parts);
			byte_reader reader(parts);
			if (reader.get_u16() != 1)
			{
				return std::nullopt;
			}
			shape.sidecar_count = reader.get_u16();
		}
		return shape;
	}
	catch (const std::exception&)
	{
		return std::nullopt;
	}
}

// A full verify of a mounted set: every entry decoded and checked against its content hash
// (mounting already checked the header, the trailer hash and each sidecar's length). Returns the
// first failure, or empty when every entry verifies.
[[nodiscard]] std::string first_entry_failure(const archive& mounted)
{
	for (const entry* item : mounted.entries())
	{
		if (item->type() == entry_type::whiteout)
		{
			continue; // verifies by its record alone (spec sect. 5; checked at mount): no blob to read
		}
		try
		{
			(void)mounted.materialize(item->path);
		}
		catch (const std::exception& error)
		{
			return error.what();
		}
	}
	return {};
}

} // namespace

std::string_view refusal_code(finish_save_refusal refusal)
{
	switch (refusal)
	{
	case finish_save_refusal::no_tmp: return "no-tmp";
	case finish_save_refusal::current_set_verifies: return "current-set-verifies";
	case finish_save_refusal::candidates_invalid: return "candidates-invalid";
	case finish_save_refusal::key_required: return "key-required";
	case finish_save_refusal::none:
	default: return "";
	}
}

finish_save_result finish_save(const std::filesystem::path& path, std::span<const std::uint8_t> key)
{
	// Spec sect. 8, "Finishing an interrupted save". A save of a spanned set swaps its volumes one at
	// a time, and a kill or a failed swap between two of them leaves a mixed set that no reader
	// accepts. Every ".tmp" is complete and flushed before a save's first swap, so when the
	// candidates (each file's ".tmp" if present, else the file) form a set that verifies, swapping
	// them in finishes the save the kill interrupted. Nothing is renamed until all of step 2 holds.
	finish_save_result result;
	const auto refuse = [&result](finish_save_refusal refusal, std::string detail = {})
	{
		result.refusal = refusal;
		result.detail = std::move(detail);
		return result;
	};
	const auto exists = [](const std::filesystem::path& file)
	{
		std::error_code ec;
		return std::filesystem::exists(file, ec);
	};
	const auto candidate_of = [&exists](const std::filesystem::path& file)
	{
		const std::filesystem::path temp = detail::temp_path_for(file);
		return exists(temp) ? temp : file;
	};

	// Step 1: the candidate primary defines the set. When it cannot be read, the set's extent is
	// probed instead (sidecars until neither the file nor its .tmp exists), for step 2a only; step 2c
	// then fails on that primary.
	const std::filesystem::path candidate_primary = candidate_of(path);
	const std::optional<set_shape> shape = read_set_shape(candidate_primary);
	std::vector<std::filesystem::path> files{path}; // final names: the primary, then hbap1 .. hbapN
	if (shape)
	{
		for (int k = 1; k <= shape->sidecar_count; ++k)
		{
			files.push_back(sidecar_path(path, k));
		}
	}
	else
	{
		for (int k = 1;; ++k)
		{
			const std::filesystem::path sidecar = sidecar_path(path, k);
			if (!exists(sidecar) && !exists(detail::temp_path_for(sidecar)))
			{
				break;
			}
			files.push_back(sidecar);
		}
	}

	// 2a: at least one candidate is a ".tmp".
	if (std::ranges::none_of(files, [&](const std::filesystem::path& file) { return exists(detail::temp_path_for(file)); }))
	{
		return refuse(finish_save_refusal::no_tmp);
	}

	// An encrypted set is verified with its key, so without one neither 2b nor 2c can be decided.
	const std::optional<set_shape> current_shape = read_set_shape(path);
	const bool encrypted = (shape && shape->encrypted) || (current_shape && current_shape->encrypted);
	if (encrypted && key.size() != aead_key_size)
	{
		return refuse(finish_save_refusal::key_required);
	}

	const auto final_sidecar = [&path](int k) { return sidecar_path(path, k); };
	const auto verify_set = [&key](const std::filesystem::path& primary,
	                               const std::function<std::filesystem::path(int)>& sidecar_of) -> std::string
	{
		try
		{
			const archive mounted = archive::mount_once(primary, sidecar_of, key);
			return first_entry_failure(mounted);
		}
		catch (const std::exception& error)
		{
			return error.what();
		}
	};

	// 2b: a current set that still verifies is never replaced; its ".tmp" files are leftovers of a
	// save killed before its first swap.
	if (verify_set(path, final_sidecar).empty())
	{
		return refuse(finish_save_refusal::current_set_verifies);
	}

	// 2c: the candidate set passes a full verify. mount_once checks the header against the footer,
	// the trailer hash and each candidate sidecar's length against the parts table (spec sect. 10,
	// 11); first_entry_failure checks every entry's content hash (spec sect. 4).
	const std::string candidate_failure =
		verify_set(candidate_primary, [&](int k) { return candidate_of(sidecar_path(path, k)); });
	if (!candidate_failure.empty())
	{
		return refuse(finish_save_refusal::candidates_invalid, candidate_failure);
	}

	// Step 3: swap each ".tmp" over its final name, primary first as a save does. A swap leaves the
	// candidate set as it was (the file that was "F.tmp" is now F), so after a failure or a kill
	// here, running finish_save again picks up where this one stopped.
	for (const std::filesystem::path& file : files)
	{
		const std::filesystem::path temp = detail::temp_path_for(file);
		if (!exists(temp))
		{
			continue;
		}
		if (!result.swapped.empty())
		{
			detail::test_pause_between_swaps();
		}
		try
		{
			detail::swap_durable(temp, file);
		}
		catch (const std::exception& error)
		{
			std::string done;
			for (const std::filesystem::path& swapped : result.swapped)
			{
				done += std::format("\n  swapped {}", detail::path_text(swapped));
			}
			throw std::runtime_error(std::format(
				"{}\nhba: finish-save stopped after swapping {} file(s){}{}\nthe remaining .tmp files are kept; run "
				"finish-save {} again to complete the set",
				error.what(), result.swapped.size(), result.swapped.empty() ? "" : ":", done, detail::path_text(path)));
		}
		result.swapped.push_back(file);
	}

	// Step 4: sidecars past the candidate count, and their ".tmp", as a save's sweep removes them.
	for (int k = static_cast<int>(files.size());; ++k)
	{
		const std::filesystem::path stale = sidecar_path(path, k);
		const std::filesystem::path stale_temp = detail::temp_path_for(stale);
		if (!exists(stale) && !exists(stale_temp))
		{
			break;
		}
		for (const std::filesystem::path& file : {stale, stale_temp})
		{
			if (detail::remove_file_quietly(file))
			{
				result.removed.push_back(file);
			}
		}
	}

	// The finished set, from its final names.
	const std::string final_failure = verify_set(path, final_sidecar);
	if (!final_failure.empty())
	{
		throw std::runtime_error(std::format("hba: finish-save swapped {} file(s), but the finished set does not "
		                                     "verify: {}",
		                                     result.swapped.size(), final_failure));
	}
	result.finished = true;
	return result;
}

} // namespace hb::hba
