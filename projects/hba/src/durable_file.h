#pragma once

#include <cstdint>
#include <filesystem>
#include <span>

// Crash-safe file output for archive saves (spec sect. 8, "Saving"). Internal to the library:
// not part of the public include/hba/ API. archive::save_split writes every volume with
// write_durable, then swaps each into place with swap_durable.

namespace hb::hba::detail
{

// The sibling a save writes before its swap: "<file>.tmp". The C# writer uses the same name, so
// either toolkit overwrites or sweeps what the other left behind.
[[nodiscard]] std::filesystem::path temp_path_for(const std::filesystem::path& final_path);

// Creates (or truncates) path, writes bytes, flushes them to the device, then re-reads the file
// through a fresh handle and compares it with bytes: the re-read proof, so a short or altered
// write fails here, before any swap, and never reaches the final name. Throws
// std::runtime_error on any failure, after deleting the file it created.
void write_durable(const std::filesystem::path& path, std::span<const std::uint8_t> bytes);

// Puts tmp in place of final_path with one atomic rename that replaces final_path when it
// exists. Until the rename final_path holds its complete old contents, after it the complete new
// ones. Throws std::runtime_error on failure; final_path is then untouched and tmp still exists.
// A transient sharing conflict (another process briefly holding a file) is retried for up to
// about a second before failing.
void swap_durable(const std::filesystem::path& tmp, const std::filesystem::path& final_path);

// Test hook between two swaps of one set (a save's, or finish_save's). Debug builds only: when the
// environment variable HBA_TEST_SWAP_PAUSE_MS holds a positive number, it sleeps that long, so a
// kill test can stop the process at a known point between swaps. Release builds do nothing.
void test_pause_between_swaps();

// Deletes path if it is a file (never a directory), ignoring errors: temp files and stale
// sidecars are inert if one survives. Returns true when a file was deleted.
bool remove_file_quietly(const std::filesystem::path& path);

} // namespace hb::hba::detail
