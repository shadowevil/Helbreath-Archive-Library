#include "hba/archive.h"

#include "hba/byte_io.h"
#include "hba/codec.h"

#include "durable_file.h"
#include "mounted_file.h"

#include <algorithm>
#include <chrono>
#include <filesystem>
#include <format>
#include <fstream>
#include <functional>
#include <limits>
#include <memory>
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
// open() and materialize() so the two read paths cannot drift.
[[nodiscard]] std::vector<std::uint8_t> decode_entry(std::vector<std::uint8_t> stage,
                                                     std::string_view path,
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
			const std::vector<std::uint8_t> aad = build_entry_aad(path, content_hash);
			stage = aead_decrypt(key, nonce, stage, aad);
		}
		if ((flags & entry_flag_zstd) != 0)
		{
			const std::span<const std::uint8_t> dict =
				((flags & entry_flag_dict) != 0) ? dictionary : std::span<const std::uint8_t>{};
			stage = zstd_decompress(stage, static_cast<std::size_t>(raw_size), dict);
		}
	}
	catch (const std::runtime_error& error)
	{
		throw std::runtime_error(std::format("{} for {}", error.what(), path));
	}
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

[[nodiscard]] std::vector<std::uint8_t> read_whole_file(const std::filesystem::path& path)
{
	std::ifstream in(path, std::ios::binary | std::ios::ate);
	if (!in)
	{
		throw std::runtime_error(std::format("hba: cannot open {}", path.string()));
	}
	const std::streamoff length = in.tellg();
	if (length < 0)
	{
		throw std::runtime_error(std::format("hba: cannot size {}", path.string()));
	}
	std::vector<std::uint8_t> bytes(static_cast<std::size_t>(length));
	in.seekg(0);
	in.read(reinterpret_cast<char*>(bytes.data()), length);
	if (in.fail())
	{
		throw std::runtime_error(std::format("hba: read failed for {}", path.string()));
	}
	return bytes;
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

// One entry's on-disk blob plus the facts the index needs, after the transform pipeline.
struct prepared_entry
{
	std::vector<std::uint8_t> blob;
	std::uint16_t flags = 0;
	std::array<std::uint8_t, aead_nonce_size> nonce{};
	std::uint64_t raw_size = 0;
	content_digest hash{};
};

// Runs every payload through the transform pipeline (compress -> optional encrypt). Shared by
// save and save_split so the two writers cannot drift.
[[nodiscard]] std::vector<prepared_entry> transform_entries(const std::vector<entry>& entries,
                                                            const std::vector<std::uint8_t>& dictionary,
                                                            bool encrypting,
                                                            std::span<const std::uint8_t> key)
{
	std::vector<prepared_entry> prep(entries.size());
	for (std::size_t i = 0; i < entries.size(); ++i)
	{
		const entry& item = entries[i];
		prepared_entry& p = prep[i];
		p.raw_size = item.raw.size();
		p.hash = hash_content(item.raw);

		std::vector<std::uint8_t> stage(item.raw.begin(), item.raw.end());
		if (item.compress && !item.raw.empty())
		{
			const std::span<const std::uint8_t> dict =
				dictionary.empty() ? std::span<const std::uint8_t>{}
				                   : std::span<const std::uint8_t>(dictionary);
			std::vector<std::uint8_t> compressed = zstd_compress(item.raw, default_zstd_level, dict);
			if (compressed.size() < item.raw.size()) // keep it only if it actually shrank
			{
				stage = std::move(compressed);
				p.flags |= entry_flag_zstd;
				if (!dictionary.empty())
				{
					p.flags |= entry_flag_dict;
				}
			}
		}
		if (encrypting)
		{
			random_bytes(p.nonce);
			const std::vector<std::uint8_t> aad = build_entry_aad(item.path, p.hash);
			stage = aead_encrypt(key, p.nonce, stage, aad);
			p.flags |= entry_flag_encrypted;
		}
		p.blob = std::move(stage);
	}
	return prep;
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

// A mount()ed archive holds no payloads and keeps per-entry disk records parallel to its
// entries, so any mutation or save would write empty payloads or desync those records.
void throw_if_mounted(bool mounted, std::string_view operation)
{
	if (mounted)
	{
		throw std::runtime_error(
			std::format("hba: archive is mounted read-only; open() it to modify ({})", operation));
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
	m_dictionary = std::move(dictionary);
}

std::size_t archive::train_dictionary(std::size_t capacity_bytes)
{
	throw_if_mounted(m_mounted, "train_dictionary");
	std::vector<std::vector<std::uint8_t>> samples;
	samples.reserve(m_entries.size());
	for (const entry& item : m_entries)
	{
		if (item.compress && !item.raw.empty())
		{
			samples.push_back(item.raw);
		}
	}
	m_dictionary = zstd_train_dictionary(samples, capacity_bytes);
	return m_dictionary.size();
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
		m_entries[it->second] = std::move(item);
		return;
	}
	m_index[item.path] = m_entries.size();
	m_entries.push_back(std::move(item));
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
		m_entries[index].path = std::move(target);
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

	// Pass 0: transform each payload (compress -> optional encrypt).
	const std::vector<prepared_entry> prep = transform_entries(m_entries, m_dictionary, encrypting, key);

	// Pass 1: logical data layout (contiguous across all volumes, each blob 16-byte aligned).
	std::vector<std::uint64_t> data_offsets(count);
	std::uint64_t cursor = first_data_offset;
	for (std::size_t i = 0; i < count; ++i)
	{
		data_offsets[i] = cursor;
		cursor = align_up(cursor + prep[i].blob.size(), data_alignment);
	}
	const std::uint64_t data_end = cursor;
	const std::uint64_t data_used = data_end - first_data_offset;

	// Trailer sections (their sizes do not depend on where data physically lands).
	const std::vector<std::uint8_t> dict_section = build_dict_section(m_dictionary, encrypting, key);
	const std::uint64_t dict_stored = dict_section.size();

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
		const std::int64_t blob_end = pos_in_vol + static_cast<std::int64_t>(prep[i].blob.size());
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
		index_writer.put_u64(prep[i].blob.size());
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

	// Assemble the PRIMARY file: header + volume-0 data + trailer + parts table + footer.
	byte_writer file;
	file.put_bytes(magic);
	file.put_u16(format_version_minor);
	std::uint16_t header_flags = 0;
	if (dict_stored != 0)
	{
		header_flags |= header_flag_has_dictionary;
	}
	if (encrypting)
	{
		header_flags |= header_flag_any_encrypted;
	}
	file.put_u16(header_flags);
	file.put_bytes(m_uuid);
	file.put_u32(static_cast<std::uint32_t>(m_encryption));
	file.put_u32(static_cast<std::uint32_t>(kdf_algo::none));
	file.put_u64(first_data_offset);
	file.put_u64(data_used); // total LOGICAL data across all volumes
	file.put_u64(dict_stored != 0 ? dict_abs : 0);
	file.put_u64(dict_stored);
	file.put_u64(meta_abs);
	file.put_u64(meta_writer.size());
	file.put_u64(path_abs);
	file.put_u64(path_writer.size());
	file.put_u64(index_abs);
	file.put_u64(index_size);
	file.put_u64(hashtable_abs);
	file.put_u32(static_cast<std::uint32_t>(count));
	file.put_u32(slots);
	if (file.size() != header_size)
	{
		throw std::runtime_error("hba: internal header size mismatch");
	}

	for (std::size_t i = 0; i < count; ++i)
	{
		if (data_offsets[i] >= primary_data_end)
		{
			break; // the rest live in sidecars
		}
		file.pad_until(data_offsets[i]);
		file.put_bytes(prep[i].blob);
	}
	file.pad_until(primary_data_end);

	file.put_bytes(dict_section);
	file.put_bytes(meta_writer.data());
	file.put_bytes(path_writer.data());
	file.put_bytes(index_writer.data());
	file.put_bytes(hashtable_writer.data());
	file.put_bytes(parts_writer.data());
	if (file.size() != footer_abs)
	{
		throw std::runtime_error("hba: internal trailer layout mismatch");
	}

	const std::uint64_t trailer_offset = (dict_stored != 0) ? dict_abs : meta_abs;
	const content_digest trailer_hash = hash_content(
		std::span<const std::uint8_t>(file.data().data() + trailer_offset,
		                              static_cast<std::size_t>(footer_abs - trailer_offset)));
	file.put_u64(trailer_offset);
	file.put_bytes(trailer_hash);
	file.put_u32(static_cast<std::uint32_t>(parts_len)); // footer reserved := parts-table length
	file.put_bytes(magic);

	// Two-phase save (spec sect. 8, "Saving"): every volume is first written in full to a sibling
	// "<file>.tmp", flushed to the device and re-read against the bytes in memory
	// (detail::write_durable). Only when all of them are proven is each swapped over its final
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
		detail::write_durable(temps.back(), file.data());

		// Sidecar data files: <path>p1, <path>p2, ...
		std::uint64_t sidecar_start = ends[0];
		for (std::size_t v = 1; v < volume_count; ++v)
		{
			byte_writer sidecar;
			for (std::size_t i = 0; i < count; ++i)
			{
				if (data_offsets[i] < sidecar_start || data_offsets[i] >= ends[v])
				{
					continue;
				}
				sidecar.pad_until(data_offsets[i] - sidecar_start);
				sidecar.put_bytes(prep[i].blob);
			}
			sidecar.pad_until(ends[v] - sidecar_start);
			const std::filesystem::path sidecar_file = sidecar_path(path, static_cast<int>(v));
			written.push_back(sidecar_file);
			temps.push_back(detail::temp_path_for(sidecar_file));
			detail::write_durable(temps.back(), sidecar.data());
			sidecar_start = ends[v];
		}

		for (; swapped < written.size(); ++swapped)
		{
			if (swapped > 0)
			{
				detail::test_pause_between_swaps();
			}
			detail::swap_durable(temps[swapped], written[swapped]);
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
	const std::vector<std::uint8_t> bytes = read_whole_file(path);
	if (bytes.size() < header_size + footer_size)
	{
		throw std::runtime_error("hba: file too small to be an archive");
	}

	const std::span<const std::uint8_t> all(bytes);
	const header_fields h = parse_header(all.first(header_size));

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

	// Check the header against the footer (spec sect. 10), then the trailer against the footer
	// hash, before trusting any offsets.
	const footer_fields f = parse_footer(all.last(footer_size));
	validate_header(h, f, bytes.size());
	const std::uint64_t trailer_offset = f.trailer_offset;
	const std::uint32_t parts_len = f.parts_len;
	const content_digest actual_trailer_hash = hash_content(std::span<const std::uint8_t>(
		bytes.data() + trailer_offset,
		static_cast<std::size_t>((bytes.size() - footer_size) - trailer_offset)));
	if (actual_trailer_hash != f.trailer_hash)
	{
		throw std::runtime_error("hba: trailer hash mismatch (corrupt archive)");
	}

	// Decode the shared dictionary (first trailer section) if present.
	if (dict_offset != 0 && dict_size != 0)
	{
		const std::span<const std::uint8_t> dict_bytes(bytes.data() + dict_offset,
		                                               static_cast<std::size_t>(dict_size));
		if (encrypted)
		{
			if (dict_bytes.size() < aead_nonce_size + aead_tag_size)
			{
				throw std::runtime_error("hba: dictionary section too small to be encrypted");
			}
			const std::span<const std::uint8_t> dnonce = dict_bytes.subspan(0, aead_nonce_size);
			const std::span<const std::uint8_t> ciphertext = dict_bytes.subspan(aead_nonce_size);
			result.m_dictionary = aead_decrypt(key, dnonce, ciphertext, dict_aad_span());
		}
		else
		{
			result.m_dictionary.assign(dict_bytes.begin(), dict_bytes.end());
		}
	}

	// Read the index records.
	byte_reader reader(bytes);
	reader.seek(h.index_offset);
	const std::vector<raw_record> records = read_records(reader, entry_count);

	// Build the volume map: where each LOGICAL data offset physically lives. A single-file
	// archive is one volume (the primary). A spanned archive (footer parts_len != 0) keeps its
	// first data volume in the primary and the rest in sidecar files that MUST all be present.
	std::vector<std::vector<std::uint8_t>> sidecar_buffers;
	std::vector<const std::vector<std::uint8_t>*> vol_source;
	std::vector<std::uint64_t> vol_start;
	std::vector<std::uint64_t> vol_base;
	std::vector<std::uint64_t> vol_len;
	vol_source.push_back(&bytes);
	vol_start.push_back(h.data_offset);
	vol_base.push_back(h.data_offset);
	vol_len.push_back(trailer_offset - h.data_offset); // volume 0 ends where the trailer starts
	if (parts_len != 0)
	{
		const std::size_t parts_abs = (bytes.size() - footer_size) - parts_len; // >= trailer_offset (validated)
		byte_reader parts_reader(bytes);
		parts_reader.seek(parts_abs);
		const std::uint16_t parts_version = parts_reader.get_u16();
		if (parts_version != 1)
		{
			throw std::runtime_error(
				std::format("hba: unsupported spanned parts table version {}", parts_version));
		}
		const std::uint16_t sidecar_count = parts_reader.get_u16();
		result.m_spanned = true;
		result.m_part_size_bytes = parts_reader.get_u32();
		std::vector<std::uint64_t> sidecar_lengths(sidecar_count);
		for (std::uint16_t k = 0; k < sidecar_count; ++k)
		{
			sidecar_lengths[k] = parts_reader.get_u64();
		}
		const std::uint64_t c0 = trailer_offset - h.data_offset; // primary (volume 0) data length
		validate_spanned_length(h, c0, sidecar_lengths);

		std::uint64_t logical = trailer_offset; // == data_offset + c0
		sidecar_buffers.reserve(sidecar_count); // stable addresses for vol_source pointers
		for (std::uint16_t k = 0; k < sidecar_count; ++k)
		{
			const std::filesystem::path sidecar = sidecar_path(path, k + 1);
			std::error_code ec;
			if (!std::filesystem::exists(sidecar, ec))
			{
				throw std::runtime_error(std::format(
					"hba: archive is split but data part '{}' is missing - all .hbapN parts must sit alongside the .hba",
					sidecar.filename().string()));
			}
			std::vector<std::uint8_t> sidecar_bytes = read_whole_file(sidecar);
			if (sidecar_bytes.size() != sidecar_lengths[k])
			{
				throw std::runtime_error(std::format(
					"hba: data part '{}' is the wrong size (expected {}, found {}) - the archive is corrupt or incomplete",
					sidecar.filename().string(), sidecar_lengths[k], sidecar_bytes.size()));
			}
			sidecar_buffers.push_back(std::move(sidecar_bytes));
			vol_source.push_back(&sidecar_buffers.back());
			vol_start.push_back(logical);
			vol_base.push_back(0);
			vol_len.push_back(sidecar_lengths[k]);
			logical += sidecar_lengths[k];
		}
	}

	// Maps a logical data offset to the volume holding it: the highest volume whose start is <=
	// the offset (volume 0 when below every start, which the extent check then rejects).
	const auto volume_of = [&](std::uint64_t logical_offset) -> std::size_t
	{
		for (std::size_t v = vol_start.size(); v-- > 0;)
		{
			if (logical_offset >= vol_start[v])
			{
				return v;
			}
		}
		return 0;
	};

	// Reconstruct entries.
	result.m_entries.reserve(entry_count);
	for (const raw_record& record : records)
	{
		entry item;
		byte_reader path_reader(bytes);
		path_reader.seek(path_abs + record.path_offset);
		item.path = path_reader.get_text(record.path_length);

		const auto type = static_cast<entry_type>(record.type);
		if (record.meta_size > 0 && type != entry_type::data)
		{
			byte_reader meta_reader(bytes);
			meta_reader.seek(meta_abs + record.meta_offset);
			item.meta = parse_meta(meta_reader, type);
		}
		else
		{
			// Ensure the variant alternative matches the on-disk type even with empty meta.
			switch (type)
			{
			case entry_type::data:
				item.meta = std::monostate{};
				break;
			case entry_type::image:
				item.meta = image_meta{};
				break;
			case entry_type::spritesheet:
				item.meta = spritesheet_meta{};
				break;
			case entry_type::audio:
				item.meta = audio_meta{};
				break;
			default:
				throw std::runtime_error("hba: unknown entry type on disk");
			}
		}

		const std::size_t v = volume_of(record.data_offset);
		require_blob_in_volume(item.path, record.data_offset, record.stored_size, vol_start[v], vol_len[v]);
		byte_reader data_reader(*vol_source[v]);
		data_reader.seek(static_cast<std::size_t>(vol_base[v] + (record.data_offset - vol_start[v])));
		const auto payload = data_reader.get_bytes(static_cast<std::size_t>(record.stored_size));

		// Reverse the on-disk pipeline (decrypt, then decompress) and verify content_hash.
		item.raw = decode_entry(std::vector<std::uint8_t>(payload.begin(), payload.end()), item.path,
		                        record.entry_flags, record.nonce, record.content_hash, record.raw_size,
		                        result.m_dictionary, key);
		item.content_hash = record.content_hash;
		item.compress = (type != entry_type::audio);
		item.stored_size = record.stored_size;
		item.on_disk_flags = record.entry_flags;
		item.raw_size = record.raw_size;

		result.m_entries.push_back(std::move(item));
	}

	result.rebuild_index();
	return result;
}

archive archive::mount(const std::filesystem::path& path, std::span<const std::uint8_t> key)
{
	// A save of a spanned set swaps its files one at a time (spec sect. 8, "Saving"), so a save
	// that lands while this mount is opening the primary and then each sidecar can hand it old and
	// new volumes. mount_once reports that as set_changed: a volume whose name no longer holds the
	// file it opened, or a sidecar missing or of the wrong length. A save in progress settles within
	// milliseconds, so those are retried; what persists is a genuinely incomplete set and fails with
	// its own message. A mount never proceeds on a mixed set.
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
	// Every volume is opened once and held for the mount's lifetime, so the mount reads one
	// snapshot even after the files are replaced by name (detail::mounted_file, HBA-0026).
	auto primary = std::make_shared<const detail::mounted_file>(path);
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
			auto sidecar_file = std::make_shared<const detail::mounted_file>(sidecar);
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
	if (!m_mounted)
	{
		return m_entries[it->second].raw; // open() verified it; there are no disk records to read
	}
	const lazy_record& record = m_records[it->second];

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
	require_blob_in_volume(path, record.data_offset, record.stored_size, volume->logical_start, volume->byte_len);
	const std::uint64_t physical = volume->phys_base + (record.data_offset - volume->logical_start);

	// Read through the handle the mount holds, not by name: the bytes come from the file this
	// mount's index describes, even when the name has since been given to a newer save.
	std::vector<std::uint8_t> stage(static_cast<std::size_t>(record.stored_size));
	volume->file->read_at(physical, stage);

	return decode_entry(std::move(stage), path, record.flags, record.nonce, record.content_hash,
	                    record.raw_size, m_dictionary, m_key);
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
