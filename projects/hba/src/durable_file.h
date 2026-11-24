#pragma once

#include <cstdint>
#include <filesystem>
#include <functional>
#include <span>
#include <string>
#include <vector>

// Crash-safe file output for archive saves (spec sect. 8, "Saving"). Internal to the library:
// not part of the public include/hba/ API. archive::save_split writes every volume with
// write_durable, then swaps each into place with swap_durable.

namespace hb::hba::detail
{

class mounted_file;

// One run of an output file's bytes: held in memory, or copied from a file an archive holds open
// (a stored blob that a save copies without decoding it, spec sect. 8 "Unchanged entries").
struct file_segment
{
	std::uint64_t offset = 0;              // where the run starts in the output file
	std::uint64_t size = 0;                // its length
	std::span<const std::uint8_t> bytes;   // the run itself, when source is null (size == bytes.size())
	const mounted_file* source = nullptr;  // else: copy size bytes from this file ...
	std::uint64_t source_offset = 0;       // ... starting here
};

// The sibling a save writes before its swap: "<file>.tmp". The C# writer uses the same name, so
// either toolkit overwrites or sweeps what the other left behind.
[[nodiscard]] std::filesystem::path temp_path_for(const std::filesystem::path& final_path);

// Creates (or truncates) path and writes a file of file_size bytes: the segments, in ascending
// offset order and not overlapping, with zero bytes wherever no segment lies. A copied segment is
// streamed from its source in chunks, so the file is never held in memory. The bytes are flushed
// to the device, then the file is re-read through a fresh handle and compared byte for byte with
// what was meant to be written (memory segments against their bytes, copied segments against a
// second read of their source, gaps against zero): the re-read proof, so a short or altered write
// fails here, before any swap, and never reaches the final name. Throws std::runtime_error on any
// failure, after deleting the file it created.
void write_durable(const std::filesystem::path& path, std::span<const file_segment> segments,
                   std::uint64_t file_size);

// Puts tmp in place of final_path with one atomic rename that replaces final_path when it
// exists. Until the rename final_path holds its complete old contents, after it the complete new
// ones. Throws std::runtime_error on failure; final_path is then untouched and tmp still exists.
// A transient sharing conflict (another process briefly holding a file) is retried for up to
// about a second before failing. Where the file system has no rename that replaces an open file,
// before_fallback (when given) runs before the plain replacing rename is tried: the caller's
// chance to close its own handles on final_path, which would otherwise block that rename.
// On POSIX the swap is rename(2), which replaces an open file too, followed by a best-effort
// fsync of the folder (after the rename, so its failure is not a failed swap).
void swap_durable(const std::filesystem::path& tmp, const std::filesystem::path& final_path,
                  const std::function<void()>& before_fallback = {});

// Test hook between two swaps of one set (a save's, or finish_save's). Debug builds only: when the
// environment variable HBA_TEST_SWAP_PAUSE_MS holds a positive number, it sleeps that long, so a
// kill test can stop the process at a known point between swaps. Release builds do nothing.
// A second Debug-only hook lives in swap_durable: HBA_TEST_NO_POSIX_RENAME=1 makes it skip the
// rename that replaces open files, as a file system without one would. A third, POSIX only:
// HBA_TEST_REFUSE_SWAP=<absolute final path> fails the swap onto that path, standing in for the
// Windows selftest's reader that holds a file without FILE_SHARE_DELETE.
void test_pause_between_swaps();

// Deletes path if it is a file (never a directory), ignoring errors: temp files and stale
// sidecars are inert if one survives. Returns true when a file was deleted.
bool remove_file_quietly(const std::filesystem::path& path);

// A path as UTF-8 text for a message. Never throws, unlike path::string(), which fails on a name
// outside the code page.
[[nodiscard]] std::string path_text(const std::filesystem::path& path);

// The sidecars of primary ("<name>pK", K digits) that have a "<name>pK.tmp" in primary's folder,
// found by listing the folder (gaps in K included), names compared wide and without case. Throws
// std::runtime_error when the folder cannot be listed, so a save refuses rather than check less.
[[nodiscard]] std::vector<std::filesystem::path> sidecars_with_temps(const std::filesystem::path& primary);

} // namespace hb::hba::detail
