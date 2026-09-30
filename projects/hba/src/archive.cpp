#include "hba/archive.h"

#include "hba/byte_io.h"
#include "hba/codec.h"

#include <algorithm>
#include <filesystem>
#include <format>
#include <fstream>
#include <limits>
#include <random>
#include <stdexcept>
#include <string>
#include <string_view>
#include <system_error>
#include <unordered_set>
#include <utility>

namespace hb::hba
{

namespace
{

constexpr std::uint32_t empty_slot = 0xFFFFFFFFu;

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

void write_file(const std::filesystem::path& path, const std::vector<std::uint8_t>& bytes)
{
	std::ofstream out(path, std::ios::binary | std::ios::trunc);
	if (!out)
	{
		throw std::runtime_error(std::format("hba: cannot write {}", path.string()));
	}
	out.write(reinterpret_cast<const char*>(bytes.data()), static_cast<std::streamsize>(bytes.size()));
	if (out.fail())
	{
		throw std::runtime_error(std::format("hba: write failed for {}", path.string()));
	}
}

} // namespace

archive::archive() : m_uuid(generate_uuid()) {}

std::size_t archive::train_dictionary(std::size_t capacity_bytes)
{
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
	if (item.path.empty())
	{
		throw std::runtime_error("hba: entry path is empty");
	}
	if (contains(item.path))
	{
		throw std::runtime_error(std::format("hba: entry already exists: {}", item.path));
	}
	item.content_hash = hash_content(item.raw);
	m_index[item.path] = m_entries.size();
	m_entries.push_back(std::move(item));
}

void archive::put(entry item)
{
	if (item.path.empty())
	{
		throw std::runtime_error("hba: entry path is empty");
	}
	item.content_hash = hash_content(item.raw);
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

	write_file(path, file.data());
	std::vector<std::filesystem::path> written{path};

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
		write_file(sidecar_file, sidecar.data());
		written.push_back(sidecar_file);
		sidecar_start = ends[v];
	}

	// Sweep away any sidecars left by a previous, larger split of this archive.
	for (int v = static_cast<int>(volume_count);; ++v)
	{
		const std::filesystem::path stale = sidecar_path(path, v);
		std::error_code ec;
		if (!std::filesystem::exists(stale, ec))
		{
			break;
		}
		std::filesystem::remove(stale, ec);
	}

	return written;
}

void archive::save(const std::filesystem::path& path, std::span<const std::uint8_t> key) const
{
	// A single file is just a spanned save with an unreachable cap: no sidecars, byte-identical
	// to a standalone writer. One implementation of the on-disk layout, so the two cannot drift.
	save_split(path, static_cast<std::uint64_t>(std::numeric_limits<std::int64_t>::max()), key);
}

archive archive::open(const std::filesystem::path& path, std::span<const std::uint8_t> key)
{
	const std::vector<std::uint8_t> bytes = read_whole_file(path);
	if (bytes.size() < header_size + footer_size)
	{
		throw std::runtime_error("hba: file too small to be an archive");
	}

	byte_reader reader(bytes);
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
		throw std::runtime_error(
			std::format("hba: archive minor version {} is newer than supported {}", version,
			            format_version_minor));
	}
	reader.skip(2); // header_flags (informational; regions carry the authority)

	archive result;
	for (std::size_t i = 0; i < result.m_uuid.size(); ++i)
	{
		result.m_uuid[i] = reader.get_u8();
	}
	result.m_encryption = static_cast<encryption_algo>(reader.get_u32());
	reader.skip(4); // kdf_algo
	reader.skip(8); // data_offset (regions are absolute; not needed to re-derive)
	const std::uint64_t data_used = reader.get_u64();
	const std::uint64_t dict_offset = reader.get_u64();
	const std::uint64_t dict_size = reader.get_u64();
	const std::uint64_t meta_abs = reader.get_u64();
	reader.skip(8); // meta_size
	const std::uint64_t path_abs = reader.get_u64();
	reader.skip(8); // pathblob_size
	const std::uint64_t index_abs = reader.get_u64();
	reader.skip(8); // index_size
	reader.skip(8); // hashtable_offset (rebuilt in memory)
	const std::uint32_t entry_count = reader.get_u32();
	reader.skip(4); // hashtable_slots

	const bool encrypted = (result.m_encryption != encryption_algo::none);
	if (encrypted && key.size() != aead_key_size)
	{
		throw std::runtime_error("hba: this archive is encrypted; a 32-byte key is required to open it");
	}

	// Validate the trailer against the footer hash before trusting any offsets.
	byte_reader footer(bytes);
	footer.seek(bytes.size() - footer_size);
	const std::uint64_t trailer_offset = footer.get_u64();
	const auto stored_trailer_hash = footer.get_bytes(16);
	const std::uint32_t parts_len = footer.get_u32(); // 0 = single file; else spanned parts-table size
	for (const std::uint8_t expected : magic)
	{
		if (footer.get_u8() != expected)
		{
			throw std::runtime_error("hba: bad footer magic (truncated or corrupt)");
		}
	}
	const std::uint64_t expected_trailer = (dict_offset != 0) ? dict_offset : meta_abs;
	if (trailer_offset != expected_trailer || trailer_offset > bytes.size() - footer_size)
	{
		throw std::runtime_error("hba: footer trailer offset is inconsistent");
	}
	const content_digest actual_trailer_hash = hash_content(std::span<const std::uint8_t>(
		bytes.data() + trailer_offset,
		static_cast<std::size_t>((bytes.size() - footer_size) - trailer_offset)));
	if (!std::equal(actual_trailer_hash.begin(), actual_trailer_hash.end(),
	                stored_trailer_hash.begin()))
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
	std::vector<raw_record> records(entry_count);
	reader.seek(index_abs);
	for (std::uint32_t i = 0; i < entry_count; ++i)
	{
		raw_record& record = records[i];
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

	// Build the volume map: where each LOGICAL data offset physically lives. A single-file
	// archive is one volume (the primary). A spanned archive (footer parts_len != 0) keeps its
	// first data volume in the primary and the rest in sidecar files that MUST all be present.
	std::vector<std::vector<std::uint8_t>> sidecar_buffers;
	std::vector<const std::vector<std::uint8_t>*> vol_source;
	std::vector<std::uint64_t> vol_start;
	std::vector<std::uint64_t> vol_base;
	vol_source.push_back(&bytes);
	vol_start.push_back(first_data_offset);
	vol_base.push_back(first_data_offset);
	if (parts_len != 0)
	{
		const std::size_t parts_abs = (bytes.size() - footer_size) - parts_len;
		if (parts_abs < trailer_offset)
		{
			throw std::runtime_error("hba: spanned parts table is out of range (corrupt archive)");
		}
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

		const std::uint64_t trailer_start = (dict_offset != 0) ? dict_offset : meta_abs;
		const std::uint64_t c0 = trailer_start - first_data_offset; // primary (volume 0) data length
		std::uint64_t logical = first_data_offset + c0;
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
			logical += sidecar_lengths[k];
		}
		if (logical != first_data_offset + data_used)
		{
			throw std::runtime_error(
				"hba: spanned data length does not match the header (corrupt or incomplete archive)");
		}
	}

	// Maps a logical data offset to (source buffer, physical offset within it). Highest volume
	// whose start is <= the offset wins; single-file collapses to the primary at offset == lo.
	const auto resolve = [&](std::uint64_t logical_offset)
		-> std::pair<const std::vector<std::uint8_t>*, std::size_t>
	{
		for (std::size_t v = vol_start.size(); v-- > 0;)
		{
			if (logical_offset >= vol_start[v])
			{
				return {vol_source[v],
				        static_cast<std::size_t>(vol_base[v] + (logical_offset - vol_start[v]))};
			}
		}
		return {&bytes, static_cast<std::size_t>(logical_offset)};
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

		const auto [data_source, data_physical_offset] = resolve(record.data_offset);
		byte_reader data_reader(*data_source);
		data_reader.seek(data_physical_offset);
		const auto payload = data_reader.get_bytes(static_cast<std::size_t>(record.stored_size));

		// Reverse the on-disk pipeline (decrypt, then decompress) and verify content_hash.
		item.raw = decode_entry(std::vector<std::uint8_t>(payload.begin(), payload.end()), item.path,
		                        record.entry_flags, record.nonce, record.content_hash, record.raw_size,
		                        result.m_dictionary, key);
		item.content_hash = record.content_hash;
		item.compress = (type != entry_type::audio);
		item.stored_size = record.stored_size;
		item.on_disk_flags = record.entry_flags;

		result.m_entries.push_back(std::move(item));
	}

	result.rebuild_index();
	return result;
}

archive archive::mount(const std::filesystem::path& path, std::span<const std::uint8_t> key)
{
	std::ifstream in(path, std::ios::binary | std::ios::ate);
	if (!in)
	{
		throw std::runtime_error(std::format("hba: cannot open {}", path.string()));
	}
	const std::streamoff end_pos = in.tellg();
	if (end_pos < 0)
	{
		throw std::runtime_error(std::format("hba: cannot size {}", path.string()));
	}
	const std::uint64_t file_size = static_cast<std::uint64_t>(end_pos);
	if (file_size < header_size + footer_size)
	{
		throw std::runtime_error("hba: file too small to be an archive");
	}

	// Reads a byte range from the open primary file (structure only; never the bulk data).
	auto read_at = [&](std::uint64_t offset, std::size_t size) -> std::vector<std::uint8_t>
	{
		std::vector<std::uint8_t> buffer(size);
		in.seekg(static_cast<std::streamoff>(offset));
		in.read(reinterpret_cast<char*>(buffer.data()), static_cast<std::streamsize>(size));
		if (in.fail())
		{
			throw std::runtime_error(std::format("hba: read failed for {}", path.string()));
		}
		return buffer;
	};

	// Header.
	const std::vector<std::uint8_t> head = read_at(0, header_size);
	byte_reader hr(head);
	for (const std::uint8_t expected : magic)
	{
		if (hr.get_u8() != expected)
		{
			throw std::runtime_error("hba: bad magic (not an HBA1 archive)");
		}
	}
	const std::uint16_t version = hr.get_u16();
	if (version > format_version_minor)
	{
		throw std::runtime_error(
			std::format("hba: archive minor version {} is newer than supported {}", version, format_version_minor));
	}
	hr.skip(2); // header_flags

	archive result;
	for (std::size_t i = 0; i < result.m_uuid.size(); ++i)
	{
		result.m_uuid[i] = hr.get_u8();
	}
	result.m_encryption = static_cast<encryption_algo>(hr.get_u32());
	hr.skip(4); // kdf
	hr.skip(8); // data_offset
	const std::uint64_t data_used = hr.get_u64();
	const std::uint64_t dict_offset = hr.get_u64();
	const std::uint64_t dict_size = hr.get_u64();
	const std::uint64_t meta_abs = hr.get_u64();
	hr.skip(8); // meta_size
	const std::uint64_t path_abs = hr.get_u64();
	hr.skip(8); // pathblob_size
	const std::uint64_t index_abs = hr.get_u64();
	hr.skip(8); // index_size
	hr.skip(8); // hashtable_offset
	const std::uint32_t entry_count = hr.get_u32();
	hr.skip(4); // slots

	const bool encrypted = (result.m_encryption != encryption_algo::none);
	if (encrypted && key.size() != aead_key_size)
	{
		throw std::runtime_error("hba: this archive is encrypted; a 32-byte key is required to open it");
	}

	// Footer.
	const std::vector<std::uint8_t> foot = read_at(file_size - footer_size, footer_size);
	byte_reader fr(foot);
	const std::uint64_t trailer_offset = fr.get_u64();
	const auto stored_trailer_hash = fr.get_bytes(16);
	const std::uint32_t parts_len = fr.get_u32();
	for (const std::uint8_t expected : magic)
	{
		if (fr.get_u8() != expected)
		{
			throw std::runtime_error("hba: bad footer magic (truncated or corrupt)");
		}
	}
	const std::uint64_t expected_trailer = (dict_offset != 0) ? dict_offset : meta_abs;
	const std::uint64_t trailer_end = file_size - footer_size;
	if (trailer_offset != expected_trailer || trailer_offset > trailer_end)
	{
		throw std::runtime_error("hba: footer trailer offset is inconsistent");
	}

	// Trailer region (dict + meta + paths + index + hashtable + parts) - small; the bulk data
	// before trailer_offset is never read at mount time.
	const std::vector<std::uint8_t> trailer =
		read_at(trailer_offset, static_cast<std::size_t>(trailer_end - trailer_offset));
	const content_digest actual_trailer_hash = hash_content(trailer);
	if (!std::equal(actual_trailer_hash.begin(), actual_trailer_hash.end(), stored_trailer_hash.begin()))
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
	std::vector<raw_record> records(entry_count);
	byte_reader index_reader = trailer_reader_at(index_abs);
	for (std::uint32_t i = 0; i < entry_count; ++i)
	{
		raw_record& record = records[i];
		const auto digest_bytes = index_reader.get_bytes(16);
		std::copy(digest_bytes.begin(), digest_bytes.end(), record.content_hash.begin());
		index_reader.skip(8); // name_hash
		record.data_offset = index_reader.get_u64();
		record.stored_size = index_reader.get_u64();
		record.raw_size = index_reader.get_u64();
		record.path_offset = index_reader.get_u32();
		record.path_length = index_reader.get_u16();
		record.type = index_reader.get_u16();
		record.entry_flags = index_reader.get_u16();
		record.meta_offset = index_reader.get_u32();
		record.meta_size = index_reader.get_u32();
		const auto nonce_bytes = index_reader.get_bytes(aead_nonce_size);
		std::copy(nonce_bytes.begin(), nonce_bytes.end(), record.nonce.begin());
		index_reader.skip(2); // reserved
	}

	// Volume map: volume 0 is the primary's data region [first_data_offset, trailer_offset).
	result.m_volumes.push_back({path, first_data_offset, trailer_offset - first_data_offset, first_data_offset});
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
		std::uint64_t logical = trailer_offset; // == first_data_offset + primary data length
		for (std::uint16_t k = 0; k < sidecar_count; ++k)
		{
			const std::uint64_t sidecar_len = parts_reader.get_u64();
			const std::filesystem::path sidecar = sidecar_path(path, k + 1);
			std::error_code ec;
			if (!std::filesystem::exists(sidecar, ec))
			{
				throw std::runtime_error(std::format(
					"hba: archive is split but data part '{}' is missing - all .hbapN parts must sit alongside the .hba",
					sidecar.filename().string()));
			}
			const std::uint64_t actual = static_cast<std::uint64_t>(std::filesystem::file_size(sidecar, ec));
			if (ec || actual != sidecar_len)
			{
				throw std::runtime_error(std::format(
					"hba: data part '{}' is the wrong size (expected {}, found {}) - the archive is corrupt or incomplete",
					sidecar.filename().string(), sidecar_len, actual));
			}
			result.m_volumes.push_back({sidecar, logical, sidecar_len, 0});
			logical += sidecar_len;
		}
		if (logical != first_data_offset + data_used)
		{
			throw std::runtime_error(
				"hba: spanned data length does not match the header (corrupt or incomplete archive)");
		}
	}

	// Build lightweight entries (path + meta only) and stash the lazy records.
	result.m_entries.reserve(entry_count);
	result.m_records.reserve(entry_count);
	for (const raw_record& record : records)
	{
		entry item;
		item.path = std::string(
			reinterpret_cast<const char*>(trailer.data() + (path_abs - trailer_offset) + record.path_offset),
			record.path_length);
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
	const std::uint64_t physical = volume->phys_base + (record.data_offset - volume->logical_start);

	std::ifstream in(volume->file, std::ios::binary);
	if (!in)
	{
		throw std::runtime_error(std::format("hba: cannot open {}", volume->file.string()));
	}
	std::vector<std::uint8_t> stage(static_cast<std::size_t>(record.stored_size));
	in.seekg(static_cast<std::streamoff>(physical));
	in.read(reinterpret_cast<char*>(stage.data()), static_cast<std::streamsize>(record.stored_size));
	if (in.fail())
	{
		throw std::runtime_error(std::format("hba: read failed for {}", volume->file.string()));
	}

	return decode_entry(std::move(stage), path, record.flags, record.nonce, record.content_hash,
	                    record.raw_size, m_dictionary, m_key);
}

} // namespace hb::hba
