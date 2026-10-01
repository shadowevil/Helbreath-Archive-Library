#pragma once

#include "hba/format.h"
#include "hba/hash.h"

#include <array>
#include <cstdint>
#include <filesystem>
#include <functional>
#include <memory>
#include <span>
#include <string>
#include <string_view>
#include <unordered_map>
#include <variant>
#include <vector>

// In-memory model of a .hba archive (docs/hba/spec.md) plus load/save/mutation. The whole
// format is implemented: header, data region, meta region, path blob, index, hash table and
// footer; per-entry zstd compression (optionally against a shared, trained dictionary);
// per-entry AES-256-GCM authenticated encryption; and spanned sets (a primary .hba plus
// .hbapN data sidecars). Two ways in: open() decodes and verifies every payload into memory
// and is the one to modify and save; mount() reads only the directory and decodes single
// entries on demand (materialize), and is read-only. Every read checks the header against
// the footer (spec sect. 10) and each entry's content_hash (spec sect. 4). save() always
// writes a clean file with no dead space (it is effectively a compact); there is no in-place
// append.

namespace hb::hba
{

namespace detail
{
class mounted_file; // a volume held open by a mount (src/mounted_file.h)
}

// Exactly one alternative is populated; its index maps 1:1 onto entry_type
// (monostate = data, image_meta = image, spritesheet_meta = spritesheet, audio_meta = audio).
using entry_meta = std::variant<std::monostate, image_meta, spritesheet_meta, audio_meta>;

struct entry
{
	std::string path;                 // virtual path, '/'-separated, no leading slash
	std::vector<std::uint8_t> raw;    // uncompressed, pre-encryption payload
	entry_meta meta;                  // type-specific side data (see spec sec 5)
	content_digest content_hash{};    // XXH3-128 of raw; filled on add/save
	bool compress = true;             // apply zstd on save (set false for already-compressed data)

	// Populated when the entry is loaded from disk (0 / unset for an in-memory entry that
	// has not been saved yet) - lets tools report per-entry on-disk size and flags.
	std::uint64_t stored_size = 0;
	std::uint16_t on_disk_flags = 0;

	// Decoded (pre-transform) payload length in bytes. Set on add/put and on load, so it is
	// valid on a mount()ed archive too, where .raw stays empty until materialize().
	std::uint64_t raw_size = 0;

	[[nodiscard]] entry_type type() const
	{
		return static_cast<entry_type>(meta.index());
	}
};

// Why finish_save() left a set alone (spec sect. 8, "Finishing an interrupted save", step 2).
enum class finish_save_refusal
{
	none,                 // not refused: the set was finished
	no_tmp,               // 2a: no file of the set has a ".tmp" candidate
	current_set_verifies, // 2b: the final files alone open and verify; their ".tmp" are leftovers
	candidates_invalid,   // 2c: the candidate set does not pass a full verify
	key_required,         // the set is encrypted and no 32-byte key was given
};

// The reason code the toolkit CLIs print: "no-tmp", "current-set-verifies", "candidates-invalid",
// "key-required" ("" for none).
[[nodiscard]] std::string_view refusal_code(finish_save_refusal refusal);

struct finish_save_result
{
	bool finished = false;                        // the set was rolled forward and verifies
	finish_save_refusal refusal = finish_save_refusal::none;
	std::string detail;                           // candidates_invalid: the first verify error
	std::vector<std::filesystem::path> swapped;   // final paths given their ".tmp", in swap order
	std::vector<std::filesystem::path> removed;   // sidecars (and their ".tmp") past the new count
};

// Finishes a spanned save that was interrupted between its per-file swaps (spec sect. 8,
// "Finishing an interrupted save"): the explicit repair operation, and the only code in the
// library that renames a ".tmp" into place (open, mount and save never do). path is the primary.
// Each file's candidate is "<file>.tmp" when present, else the file; the candidate primary's parts
// table defines the set. It changes nothing and returns a refusal unless at least one candidate is
// a ".tmp", the final files alone fail to open or verify, and the candidate set passes a full
// verify (header, trailer hash, sidecar lengths, every content hash). Then it swaps each ".tmp"
// over its final name with the save's replacing rename, removes sidecars past the candidate count,
// and verifies the finished set. key (32 bytes) is required for an encrypted set. Throws
// std::runtime_error when a swap or the final verify fails; the error names the files already
// swapped, and running finish_save again completes the set (a swap does not change the candidates).
[[nodiscard]] finish_save_result finish_save(const std::filesystem::path& path,
                                             std::span<const std::uint8_t> key = {});

class archive
{
public:
	// A fresh, empty archive with a newly generated random uuid.
	archive();

	// Loads an existing .hba file. Throws std::runtime_error on a bad magic, a header that is
	// inconsistent with the footer (spec sect. 10), a failed trailer hash, any truncation, or
	// any entry whose decoded bytes do not match its content_hash (spec sect. 4 read-side check;
	// one bad entry fails the whole open). key (32 bytes) is required to open an encrypted
	// archive and ignored otherwise.
	[[nodiscard]] static archive open(const std::filesystem::path& path,
	                                  std::span<const std::uint8_t> key = {});

	// Writes a clean archive (no dead space) in the shape part_size_bytes() names: one .hba file
	// when it is 0, else a spanned set with that cap, as save_split(path, part_size_bytes()). An
	// archive opened from a spanned set therefore saves as a spanned set at the cap it was split at
	// (spec sect. 8, "Re-saving a spanned set"), so no mutation turns it into one file as a side
	// effect; set_part_size_bytes(0) asks for one file. key (32 bytes) is required when encryption
	// is set (see set_encryption) and ignored otherwise. Throws on IO failure, and on a mounted()
	// archive (read-only: its payloads are not in memory). Atomic per file; see save_split.
	void save(const std::filesystem::path& path, std::span<const std::uint8_t> key = {}) const;

	// Writes the archive across as many files as needed so no single file exceeds
	// part_max_bytes. Everything but the bulk data stays in the primary <path> (.hba): header,
	// the whole directory/trailer, a small parts table, and the footer, followed by the first
	// data volume; overflow data spills into sidecar files <path> + "p1", "p2", ... All parts
	// are required to reopen the archive. When the whole archive fits, this writes a single
	// ordinary .hba (byte-identical to save) and deletes any stale sidecars. Returns the files
	// written (primary first). Throws on a mounted() archive. See spec section 11.
	// save and save_split never write an existing file in place (spec sect. 8, "Saving"): each
	// file is written to a sibling <file>.tmp, flushed and re-read, then renamed over its final
	// name, so a crash or kill leaves each file complete-old or complete-new (per file: a spanned
	// set can end up mixed, which reads detect, never misread). The rename fails, leaving the
	// file untouched, while another process holds it open without FILE_SHARE_DELETE. A failure
	// before the first swap deletes the .tmp files and changes nothing. A failure after a swap
	// keeps the remaining .tmp files (they are the complete new volumes) and the exception message
	// names each final file still waiting for its .tmp; finish_save() (or renaming each over its
	// final name) finishes the new set. save_split does not change part_size_bytes().
	std::vector<std::filesystem::path> save_split(const std::filesystem::path& path,
	                                              std::uint64_t part_max_bytes,
	                                              std::span<const std::uint8_t> key = {}) const;

	// True when this archive was opened from a spanned set (primary .hba + .hbapN sidecars).
	[[nodiscard]] bool spanned() const { return m_spanned; }

	// The cap save() splits at: 0 = one file. Set from the parts table when the archive is opened
	// or mounted from a spanned set (the cap it was split at), 0 for a single file or a new archive.
	[[nodiscard]] std::uint64_t part_size_bytes() const { return m_part_size_bytes; }

	// Chooses the shape of later save() calls: 0 writes one file (sidecars removed), any other
	// value a spanned set with that cap. The parts table records at most 0xFFFFFFFF.
	void set_part_size_bytes(std::uint64_t part_size_bytes) { m_part_size_bytes = part_size_bytes; }

	// --- read-only, file-backed access (for the game client) -----------------------------
	// Opens an archive for LAZY, low-memory reading: reads ONLY the directory/trailer from the
	// file (not the bulk data), so mounting a 450 MB split archive costs kilobytes of RAM.
	// Entry payloads are read + decoded from disk on demand via materialize(); each entry's
	// path and meta are populated but its .raw stays empty. Spanned sets are handled (the
	// sidecar files are located and size-checked, but their bytes are read only on materialize).
	// Entry metadata (path, meta, content_hash, raw_size, stored_size, on_disk_flags) is
	// available without decoding any payload. Throws on a bad magic / a header inconsistent
	// with the footer (spec sect. 10) / failed trailer hash / a missing or wrong-size sidecar.
	// A mounted archive is read-only: save, save_split, train_dictionary, set_dictionary,
	// set_encryption, add, put, remove and move throw std::runtime_error.
	//
	// A mount is a snapshot. It opens each file of the set once (the primary plus one handle per
	// sidecar) and holds them until the last copy of the archive is destroyed; copies share the
	// handles. The files are held with read and delete sharing but not write sharing, so:
	// - a save of the same path, by another process or by this one, still replaces the files (the
	//   toolkit writers' POSIX rename), and this mount keeps reading the files it opened, never
	//   the new ones. Mount again to see the new contents. On a file system without POSIX rename
	//   the save is refused instead, and the files stay as they are;
	// - deleting the files by name succeeds, and the mount keeps reading them;
	// - opening the files for writing in place (a copy over them, an editor) fails with a
	//   sharing violation while they are mounted, and mount() fails if a file is already held
	//   open for writing.
	// A save that swaps the set's files while mount() is opening them is detected (each volume
	// must still be the file its name holds once all are open) and mount() retries for about 0.2 s
	// before failing with an error that says so.
	[[nodiscard]] static archive mount(const std::filesystem::path& path,
	                                   std::span<const std::uint8_t> key = {});

	// Reads and decodes a single entry's payload on demand, from the files the mount holds.
	// Returns empty if the path is absent. Throws std::runtime_error if the decoded bytes do not
	// match the entry's content_hash (spec sect. 4 read-side check); unverified bytes are never
	// returned. Safe to call from several threads at once on one archive; their reads run in
	// parallel. On a fully open()ed archive it returns a copy of the entry's .raw, which open()
	// already verified.
	[[nodiscard]] std::vector<std::uint8_t> materialize(std::string_view path) const;

	// True when opened via mount() (lazy, file-backed) rather than open() (fully in memory).
	[[nodiscard]] bool mounted() const { return m_mounted; }

	// Turns on per-entry authenticated encryption for subsequent saves. The key is never
	// stored in the archive; it is supplied to save()/open().
	void set_encryption(encryption_algo algo);

	// Replaces the shared zstd dictionary (empty clears it).
	void set_dictionary(std::vector<std::uint8_t> dictionary);

	// Trains a shared zstd dictionary from the current compressible payloads and adopts it.
	// Returns the resulting dictionary size in bytes (0 if the corpus was too small to train).
	std::size_t train_dictionary(std::size_t capacity_bytes);

	[[nodiscard]] const std::vector<std::uint8_t>& dictionary() const { return m_dictionary; }

	// Adds a new entry; throws if the path already exists. content_hash is computed here.
	void add(entry item);

	// Adds or replaces the entry at item.path.
	void put(entry item);

	// Removes the entry at exactly path. Returns false if it was not present.
	bool remove(std::string_view path);

	// Renames every entry whose path == old_prefix or begins with old_prefix + '/'
	// (a virtual folder move). Returns the number of entries repathed.
	std::size_t move(std::string_view old_prefix, std::string_view new_prefix);

	[[nodiscard]] const entry* find(std::string_view path) const;
	[[nodiscard]] bool contains(std::string_view path) const { return find(path) != nullptr; }
	[[nodiscard]] std::size_t size() const { return m_entries.size(); }
	[[nodiscard]] bool empty() const { return m_entries.empty(); }

	// Entry pointers in ascending path order (stable for listing / tree building).
	[[nodiscard]] std::vector<const entry*> entries() const;

	[[nodiscard]] encryption_algo encryption() const { return m_encryption; }
	[[nodiscard]] const std::array<std::uint8_t, 16>& uuid() const { return m_uuid; }

private:
	friend finish_save_result finish_save(const std::filesystem::path& path, std::span<const std::uint8_t> key);

	void rebuild_index();

	// One attempt at mount(); mount() retries it when a save swaps the set's files meanwhile.
	// sidecar_of(k) names the file that holds sidecar k (1-based): <path>pK for a mount, the
	// ".tmp" candidates for finish_save().
	[[nodiscard]] static archive mount_once(const std::filesystem::path& path,
	                                        const std::function<std::filesystem::path(int)>& sidecar_of,
	                                        std::span<const std::uint8_t> key);

	// One physical volume of a (possibly spanned) archive, for logical->file resolution.
	struct volume_ref
	{
		std::shared_ptr<const detail::mounted_file> file; // the primary .hba or a .hbapN sidecar, held open
		std::uint64_t logical_start = 0; // where this volume begins in the logical data stream
		std::uint64_t byte_len = 0;      // volume byte length
		std::uint64_t phys_base = 0;     // physical offset of logical_start within `file`
	};

	// The on-disk facts needed to read + decode one entry lazily (parallel to m_entries).
	struct lazy_record
	{
		std::uint64_t data_offset = 0;   // LOGICAL offset into the data stream
		std::uint64_t stored_size = 0;   // on-disk (post-transform) byte length
		std::uint64_t raw_size = 0;      // decoded byte length
		std::uint16_t flags = 0;         // entry_flag_zstd / dict / encrypted
		std::array<std::uint8_t, 12> nonce{}; // aead_nonce_size
		content_digest content_hash{};
	};

	std::vector<entry> m_entries;
	std::unordered_map<std::string, std::size_t> m_index; // path -> position in m_entries
	std::vector<std::uint8_t> m_dictionary;               // shared zstd dictionary (empty = none)
	encryption_algo m_encryption = encryption_algo::none;
	std::array<std::uint8_t, 16> m_uuid{};
	bool m_spanned = false;                               // opened from a primary + .hbapN set
	std::uint64_t m_part_size_bytes = 0;                  // split cap echoed from a spanned open

	// Populated only for a mount()ed (lazy, file-backed) archive.
	bool m_mounted = false;
	std::vector<std::uint8_t> m_key;                      // retained for on-demand AEAD decrypt
	std::vector<volume_ref> m_volumes;                    // logical->file volume map
	std::vector<lazy_record> m_records;                   // per-entry on-disk facts
};

} // namespace hb::hba
