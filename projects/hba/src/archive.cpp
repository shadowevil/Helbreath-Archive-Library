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
		throw std::runtime_error(std::format("{} for {}", error.what(), path));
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
		break;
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
};

// One entry's blob as a save writes it, plus the facts the index needs: either a copy of its
// stored blob (source is set and nothing is held in memory), or bytes prepared here.
struct prepared_entry
{
	std::vector<std::uint8_t> blob;                // the bytes, unless the stored blob is copied
	const detail::mounted_file* source = nullptr;  // copy: the file that holds the stored blob ...
	std::uint64_t source_offset = 0;               // ... and where in it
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
                                            bool compress, std::string_view path,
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
		std::vector<std::uint8_t> compressed = zstd_compress(raw, default_zstd_level, dict);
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
	                   path.string());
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
	if (version > format_version_minor)
	{
		throw std::runtime_error(std::format("hba: archive minor version {} is newer than supported {}",
		                                     version, format_version_minor));
	}
	header_fields h;
	h.header_flags = reader.get_u16();
	for (std::uint8_t& byte : h.uuid)
	{
		byte = reader.get_u8();
	}
	h.encryption = static_cast<encryption_algo>(reader.get_u32());
	reader.skip(4); // kdf_algo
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
		std::format("hba: header is inconsistent with the footer: {} (corrupt archive)", check));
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
		reader.skip(2); // reserved
	}
	return records;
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
	std::vector<std::vector<std::uint8_t>> samples;
	samples.reserve(m_entries.size());
	for (std::size_t i = 0; i < m_entries.size(); ++i)
	{
		const entry& item = m_entries[i];
		if (item.compress && item.raw_size != 0)
		{
			samples.push_back(m_records[i].has_raw ? item.raw : decode_stored(i));
		}
	}
	set_dictionary(zstd_train_dictionary(samples, capacity_bytes));
	return m_dictionary.size();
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
	if (item.path.empty())
	{
		throw std::runtime_error("hba: entry path is empty");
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
	if (item.path.empty())
	{
		throw std::runtime_error("hba: entry path is empty");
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
                                                       std::span<const std::uint8_t> key) const
{
	throw_if_mounted(m_mounted, "save_split");
	const std::size_t count = m_entries.size();
	const bool encrypting = (m_encryption != encryption_algo::none);
	if (encrypting && key.size() != aead_key_size)
	{
		throw std::runtime_error("hba: a 32-byte key is required to save an encrypted archive");
	}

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
		if (!record.on_disk)
		{
			content_digest hash{};
			{
				const detail::phase_timer timer(detail::phase::hash, item.raw.size());
				hash = hash_content(item.raw);
			}
			p = encode_payload(item.raw, hash, item.compress, item.path, m_dictionary, encrypting, key);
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
					item.path, at.file->path().string()));
			}
			p = encode_payload(item.raw, record.content_hash, item.compress, item.path, m_dictionary, encrypting, key);
			continue;
		}

		const bool was_encrypted = (record.flags & entry_flag_encrypted) != 0;
		const bool dictionary_stale = (record.flags & entry_flag_dict) != 0 && dictionary_changed;
		if (record.reencode || dictionary_stale)
		{
			// An explicit recompress follows the entry's compress choice; an entry forced here by its
			// dictionary was compressed, and stays compressed.
			const bool compress = record.reencode ? item.compress : true;
			if (record.has_raw)
			{
				p = encode_payload(item.raw, record.content_hash, compress, item.path, m_dictionary, encrypting, key);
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
				p = encode_payload(raw, record.content_hash, compress, item.path, m_dictionary, encrypting, key);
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
	std::vector<std::uint64_t> data_offsets(count);
	std::uint64_t cursor = first_data_offset;
	for (std::size_t i = 0; i < count; ++i)
	{
		data_offsets[i] = cursor;
		cursor = align_up(cursor + prep[i].stored_size, data_alignment);
	}
	const std::uint64_t data_end = cursor;
	const std::uint64_t data_used = data_end - first_data_offset;

	// Trailer sections (their sizes do not depend on where data physically lands).
	const std::vector<std::uint8_t> dict_section = build_dict_section(m_dictionary, encrypting, key);
	const std::uint64_t dict_stored = dict_section.size();

	std::optional<detail::phase_timer> assemble_timer(std::in_place, detail::phase::assemble);
	byte_writer meta_writer;
	std::vector<std::uint32_t> meta_offsets(count, 0);
	std::vector<std::uint32_t> meta_sizes(count, 0);
	for (std::size_t i = 0; i < count; ++i)
	{
		if (m_entries[i].type() == entry_type::data)
		{
			continue;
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

	// The primary's data budget is the cap minus its fixed overhead. A generous parts-table
	// reserve avoids a chicken-and-egg between the volume count and the parts-table size.
	constexpr std::int64_t parts_reserve = 1 << 20;
	const std::int64_t primary_data_cap = static_cast<std::int64_t>(part_max_bytes)
		- static_cast<std::int64_t>(header_size) - trailer_len
		- static_cast<std::int64_t>(footer_size) - parts_reserve;
	if (primary_data_cap < static_cast<std::int64_t>(data_alignment))
	{
		throw std::runtime_error(
			std::format("hba: part size {} is too small to hold the archive directory", part_max_bytes));
	}

	// Assign blobs to volumes; a blob never straddles a boundary. ends[v] = logical end.
	std::vector<std::uint64_t> ends;
	std::uint64_t vol_start_logical = first_data_offset;
	int current_vol = 0;
	for (std::size_t i = 0; i < count; ++i)
	{
		const bool first_in_vol = (data_offsets[i] == vol_start_logical);
		const std::int64_t pos_in_vol =
			static_cast<std::int64_t>(data_offsets[i]) - static_cast<std::int64_t>(vol_start_logical);
		const std::int64_t blob_end = pos_in_vol + static_cast<std::int64_t>(prep[i].stored_size);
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
	head.put_u16(format_version_minor);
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
			if (data_offsets[i] < volume_start || data_offsets[i] >= volume_end || prep[i].stored_size == 0)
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
	const auto discard_temps = [&temps]
	{
		for (const std::filesystem::path& temp : temps)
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
			detail::write_durable(temps.back(), segments, trailer_offset + tail.size());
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
			detail::write_durable(temps.back(), segments, ends[v] - sidecar_start);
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
			waiting += std::format("\n  {} is waiting for {}", written[i].string(), temps[i].string());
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

	return written;
}

void archive::save(const std::filesystem::path& path, std::span<const std::uint8_t> key) const
{
	throw_if_mounted(m_mounted, "save");
	// Spec sect. 8, "Re-saving a spanned set": an archive opened from a spanned set carries its cap
	// in m_part_size_bytes and is written as a spanned set again. A single file is just a spanned
	// save with an unreachable cap: no sidecars, byte-identical to a standalone writer. One
	// implementation of the on-disk layout, so the two cannot drift. A set that now fits under its
	// cap is written as one file, as a first split is (spec sect. 8); this object keeps the cap, so
	// its later saves split again once the data outgrows it.
	constexpr auto unreachable = static_cast<std::uint64_t>(std::numeric_limits<std::int64_t>::max());
	const std::uint64_t cap = (m_part_size_bytes != 0) ? std::min(m_part_size_bytes, unreachable) : unreachable;
	save_split(path, cap, key);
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
			result.m_dictionary = aead_decrypt(key, dict_bytes.subspan(0, aead_nonce_size),
			                                   dict_bytes.subspan(aead_nonce_size), dict_aad_span());
		}
		else
		{
			result.m_dictionary.assign(dict_bytes.begin(), dict_bytes.end());
		}
	}

	// Index records.
	byte_reader index_reader = trailer_reader_at(h.index_offset);
	const std::vector<raw_record> records = read_records(index_reader, entry_count);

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
					sidecar.filename().string()));
			}
			auto sidecar_file = std::make_shared<detail::mounted_file>(sidecar);
			if (sidecar_file->size() != sidecar_len)
			{
				throw set_changed(std::format(
					"hba: data part '{}' is the wrong size (expected {}, found {}) - the archive is corrupt or incomplete",
					sidecar.filename().string(), sidecar_len, sidecar_file->size()));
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
					volume.file->path().string()));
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
			default: throw std::runtime_error("hba: unknown entry type on disk");
			}
		}
		item.content_hash = record.content_hash;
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
		m_volumes.front().file->path().string(), probes));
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
				done += std::format("\n  swapped {}", swapped.string());
			}
			throw std::runtime_error(std::format(
				"{}\nhba: finish-save stopped after swapping {} file(s){}{}\nthe remaining .tmp files are kept; run "
				"finish-save {} again to complete the set",
				error.what(), result.swapped.size(), result.swapped.empty() ? "" : ":", done, path.string()));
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
