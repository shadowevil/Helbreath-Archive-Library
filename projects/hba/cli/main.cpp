#include "hba/archive.h"
#include "hba/codec.h"
#include "hba/mount_stack.h"
#include "hba/profile.h"

#include "shared/util/claude_testing.h"

#ifdef DEF_CLAUDE_TESTING
#include "hba/src/durable_file.h" // the selftest replaces files the way a save does (swap_durable)
#endif

#include <nlohmann/json.hpp>

#include <algorithm>
#include <array>
#include <atomic>
#include <charconv>
#include <chrono>
#include <cstdint>
#include <cstdlib>
#include <filesystem>
#include <format>
#include <fstream>
#include <functional>
#include <iostream>
#include <map>
#include <optional>
#include <span>
#include <sstream>
#include <string>
#include <string_view>
#include <thread>
#include <unordered_set>
#include <vector>

// extract-all checks the output folder for links (reparse points) and writes through extended-
// length paths: Win32 calls on Windows; on POSIX a link is a symbolic link and paths need no
// extended form.
#ifdef _WIN32
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN // common.props defines both; kept for a build without it
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#endif

// hbacli - headless authoring / inspection tool for .hba archives. This is the terminal
// front-end to the hb::hba library: create archives, add/extract/move/remove entries, train
// the shared dictionary, encrypt, and dump structure with rich (human or --json) output. CLI
// primary data output goes through std::cout, the one sanctioned exception to the
// log-everything rule (coding standards).

namespace fs = std::filesystem;
using hb::hba::archive;
using hb::hba::entry;
using hb::hba::entry_type;
using key_span = std::span<const std::uint8_t>;

namespace
{

constexpr std::size_t default_dictionary_capacity = 112640; // 110 KiB, a common zstd default

constexpr std::string_view usage = R"(hbacli - .hba archive tool

Usage:
  hbacli create   <archive.hba> [--encrypt] [--keyfile <k>]
  hbacli genkey   <keyfile>                       Write a random 32-byte key
  hbacli add      <archive.hba> <path> <file> [--type data|image|spritesheet|audio] [save options]
  hbacli whiteout <archive.hba> <path> [save options]
  hbacli stack list <layer0.hba> <layer1.hba> ... [--json] [--keyfile <k>]
  hbacli stack find <path> <layer0.hba> <layer1.hba> ... [--keyfile <k>]
  hbacli list     <archive.hba> [--json] [--keyfile <k>]
  hbacli tree     <archive.hba> [--keyfile <k>]
  hbacli inspect  <archive.hba> <path> [--json] [--keyfile <k>]
  hbacli extract  <archive.hba> <path> <outfile> [--keyfile <k>]
  hbacli extract-all <archive.hba> <outdir> [--keyfile <k>]
  hbacli remove   <archive.hba> <path> [<path> ...] [save options]   Remove the entries in one save
  hbacli move     <archive.hba> <old-prefix> <new-prefix> [save options]
  hbacli train-dict <archive.hba> [--capacity <bytes>] [--keyfile <k>]
  hbacli compact  <archive.hba> [save options]
  hbacli stats    <archive.hba> [--json] [--keyfile <k>]
  hbacli verify   <archive.hba> [--json] [--keyfile <k>]
  hbacli split    <archive.hba> --part-size <bytes> [--json] [save options]   Re-save as a spanned set (0 = one file)
  hbacli finish-save <archive.hba> [--json] [--keyfile <k>]           Finish an interrupted save from its .tmp files

'whiteout' adds a deletion marker for <path> (replacing any entry there); 'stack' resolves paths over layers
given base first, top last: the top-most layer with the path serves it, a whiteout hides it ('stack find'
exits 1 when hidden or not found). 'extract' of a whiteout fails; 'extract-all' skips them.

Save options (add, whiteout, remove, move, compact, split): [--keyfile <k>] [--recompress] [--level N].
--recompress decodes and encodes every entry again instead of copying it as stored; --level N (in
zstd's range) is the zstd level of every entry the save encodes (default 9).

Any command takes --profile: it prints where its time went (read, decode, a save's check of the
entries it copies, encode, write, flush, re-read proof, swap) to stderr when it ends.

An encrypted archive requires the same --keyfile on every later command; a wrong key is refused.
A spanned set stays
spanned at its recorded part size through every command that saves it; 'split' changes that.
add, remove, move, compact and split copy every entry they do not change as it is stored, and
check each entry they copy: if one is corrupt the command fails, names every corrupt entry and
changes nothing. Removing or replacing the corrupt entries, all of them in one command, makes the
archive saveable again. train-dict recompresses every entry.
)";

// The line that ends an error about a set with '.tmp' files next to it (spec sect. 8, "Finishing
// an interrupted save"); the library ends its own incomplete-save error with the same line.
constexpr std::string_view pending_save_hint_marker = "hint: '.tmp' files next to this archive";

[[nodiscard]] std::string pending_save_hint(std::string_view archive_arg)
{
	return std::format("{} may finish an interrupted save; run: finish-save {}", pending_save_hint_marker, archive_arg);
}

// True when the primary or any of its sidecars has a ".tmp" sibling: P.tmp, then hbapK.tmp for
// K = 1.. until neither hbapK nor hbapK.tmp exists.
[[nodiscard]] bool has_tmp_sibling(const fs::path& primary)
{
	std::error_code ec;
	if (fs::exists(fs::path(primary) += ".tmp", ec))
	{
		return true;
	}
	for (int k = 1;; ++k)
	{
		const fs::path sidecar = fs::path(primary) += std::format("p{}", k);
		if (fs::exists(fs::path(sidecar) += ".tmp", ec))
		{
			return true;
		}
		if (!fs::exists(sidecar, ec))
		{
			return false;
		}
	}
}

[[nodiscard]] std::string_view type_name(entry_type type)
{
	switch (type)
	{
	case entry_type::data: return "data";
	case entry_type::image: return "image";
	case entry_type::spritesheet: return "spritesheet";
	case entry_type::audio: return "audio";
	case entry_type::whiteout: return "whiteout";
	default: return "unknown";
	}
}

[[nodiscard]] entry_type parse_type(std::string_view text)
{
	if (text == "data") return entry_type::data;
	if (text == "image") return entry_type::image;
	if (text == "spritesheet") return entry_type::spritesheet;
	if (text == "audio") return entry_type::audio;
	throw std::runtime_error(std::format("unknown --type: {}", text));
}

[[nodiscard]] std::string flag_letters(std::uint16_t flags)
{
	std::string out;
	out += (flags & hb::hba::entry_flag_zstd) ? 'z' : '-';
	out += (flags & hb::hba::entry_flag_dict) ? 'd' : '-';
	out += (flags & hb::hba::entry_flag_encrypted) ? 'e' : '-';
	return out;
}

[[nodiscard]] std::string to_hex(std::span<const std::uint8_t> bytes)
{
	static constexpr char digits[] = "0123456789abcdef";
	std::string out;
	out.reserve(bytes.size() * 2);
	for (const std::uint8_t byte : bytes)
	{
		out.push_back(digits[byte >> 4]);
		out.push_back(digits[byte & 0x0F]);
	}
	return out;
}

// A path as UTF-8 text for output and messages. path::string() throws on a name outside the
// console code page (a folder or archive named in another script); this never does.
[[nodiscard]] std::string path_text(const fs::path& path)
{
	const std::u8string utf8 = path.u8string();
	return std::string(utf8.begin(), utf8.end());
}

// A command-line argument (UTF-8, from wmain; on POSIX the argv bytes, UTF-8 by convention) as a
// path. fs::path(std::string) would read the bytes in the console code page instead on Windows.
[[nodiscard]] fs::path utf8_path(std::string_view utf8)
{
	return fs::path(std::u8string(utf8.begin(), utf8.end()));
}

// The extended-length ("\\?\") form of an absolute path, so a file deep below the output folder is
// not cut off at MAX_PATH (260 characters). The path is normalised first: that form takes it as is.
// POSIX has no such limit or form: the normalised path itself.
[[nodiscard]] fs::path extended_path(const fs::path& absolute)
{
#ifndef _WIN32
	return absolute.lexically_normal();
#else
	fs::path normal = absolute.lexically_normal();
	normal.make_preferred();
	const std::wstring& text = normal.native();
	if (text.starts_with(LR"(\\?\)"))
	{
		return normal;
	}
	if (text.starts_with(LR"(\\)"))
	{
		return fs::path(LR"(\\?\UNC\)" + text.substr(2)); // \\server\share\... -> \\?\UNC\server\share\...
	}
	return fs::path(LR"(\\?\)" + text);
#endif
}

// True when path exists and is a link: any reparse point on Windows (junction, symbolic link), a
// symbolic link on POSIX. Not followed either way.
[[nodiscard]] bool is_link(const fs::path& path)
{
#ifdef _WIN32
	const DWORD attributes = GetFileAttributesW(extended_path(path).c_str());
	return attributes != INVALID_FILE_ATTRIBUTES && (attributes & FILE_ATTRIBUTE_REPARSE_POINT) != 0;
#else
	std::error_code ec;
	return fs::symlink_status(path, ec).type() == fs::file_type::symlink;
#endif
}

[[nodiscard]] std::vector<std::uint8_t> read_file(const fs::path& path)
{
	std::ifstream in(path, std::ios::binary | std::ios::ate);
	if (!in)
	{
		throw std::runtime_error(std::format("cannot open {}", path_text(path)));
	}
	const std::streamoff length = in.tellg();
	std::vector<std::uint8_t> bytes(static_cast<std::size_t>(length));
	in.seekg(0);
	in.read(reinterpret_cast<char*>(bytes.data()), length);
	if (in.fail())
	{
		throw std::runtime_error(std::format("read failed: {}", path_text(path)));
	}
	return bytes;
}

void write_file(const fs::path& path, std::span<const std::uint8_t> bytes)
{
	if (path.has_parent_path())
	{
		fs::create_directories(path.parent_path());
	}
	std::ofstream out(path, std::ios::binary | std::ios::trunc);
	if (!out)
	{
		throw std::runtime_error(std::format("cannot write {}", path_text(path)));
	}
	out.write(reinterpret_cast<const char*>(bytes.data()), static_cast<std::streamsize>(bytes.size()));
	out.close();
	if (out.fail())
	{
		// Never leave a partial file behind.
		std::error_code ec;
		fs::remove(path, ec);
		throw std::runtime_error(std::format("write failed: {}", path_text(path)));
	}
}

[[nodiscard]] bool has_flag(std::span<const std::string_view> args, std::string_view flag)
{
	return std::ranges::find(args, flag) != args.end();
}

[[nodiscard]] std::optional<std::string_view> option_value(std::span<const std::string_view> args,
                                                           std::string_view name)
{
	for (std::size_t i = 0; i + 1 < args.size(); ++i)
	{
		if (args[i] == name)
		{
			return args[i + 1];
		}
	}
	return std::nullopt;
}

// Loads a 32-byte key from --keyfile, or returns an empty vector when none is given.
[[nodiscard]] std::vector<std::uint8_t> load_key(std::span<const std::string_view> args)
{
	const auto path = option_value(args, "--keyfile");
	if (!path)
	{
		return {};
	}
	std::vector<std::uint8_t> key = read_file(utf8_path(*path));
	if (key.size() != hb::hba::aead_key_size)
	{
		throw std::runtime_error(std::format("keyfile must be exactly {} bytes, got {}",
		                                     hb::hba::aead_key_size, key.size()));
	}
	return key;
}

// A byte count given on the command line: digits only, so 'abc', '-5' and '1e3' are refused with
// the wording both toolkit CLIs use (HBA-0043) instead of a library parse error or a wrapped value.
[[nodiscard]] std::uint64_t parse_byte_count(std::string_view option, std::string_view value)
{
	std::uint64_t out = 0;
	const char* const end = value.data() + value.size();
	const auto [stop, error] = std::from_chars(value.data(), end, out);
	if (value.empty() || error != std::errc{} || stop != end)
	{
		throw std::runtime_error(std::format("invalid {} '{}': expected a number of bytes", option, value));
	}
	return out;
}

// The options every saving command takes (HBA-0045): --recompress encodes every entry again
// instead of copying it as stored (spec sect. 8, the caller's explicit recompress), and --level N
// is the zstd level of every entry the save encodes, checked against zstd's real range (HBA-0024).
struct save_options
{
	bool recompress = false;
	std::optional<int> level;
};

[[nodiscard]] save_options parse_save_options(std::span<const std::string_view> args)
{
	save_options options;
	options.recompress = has_flag(args, "--recompress");
	if (has_flag(args, "--level"))
	{
		const std::string_view value = option_value(args, "--level").value_or(std::string_view{});
		int level = 0;
		const char* const end = value.data() + value.size();
		const auto [stop, error] = std::from_chars(value.data(), end, level);
		if (value.empty() || error != std::errc{} || stop != end || level < hb::hba::zstd_min_level() ||
		    level > hb::hba::zstd_max_level())
		{
			throw std::runtime_error(std::format("invalid --level '{}': expected a whole number from {} to {}", value,
			                                     hb::hba::zstd_min_level(), hb::hba::zstd_max_level()));
		}
		options.level = level;
	}
	return options;
}

void apply_save_options(archive& arc, const save_options& options)
{
	if (options.level)
	{
		arc.set_compression_level(*options.level);
	}
	if (options.recompress)
	{
		(void)arc.recompress_all();
	}
}

// The largest file of the set an archive reads, and whether it is larger than the cap the set was
// split at (a blob larger than the cap gets a volume of its own: the cap is a target; HBA-0044).
[[nodiscard]] std::uint64_t largest_volume(const archive& arc)
{
	std::uint64_t largest = 0;
	for (const archive::volume_info& volume : arc.volumes())
	{
		largest = std::max(largest, volume.size_bytes);
	}
	return largest;
}

void warn_if_over_cap(std::uint64_t largest, std::uint64_t cap)
{
	if (cap != 0 && largest > cap)
	{
		std::cerr << std::format("warning: the largest volume ({} bytes) exceeds the part size {}: a blob larger than "
		                         "the part size gets a volume of its own\n",
		                         largest, cap);
	}
}

nlohmann::ordered_json meta_json(const entry& item)
{
	nlohmann::ordered_json out;
	switch (item.type())
	{
	case entry_type::image:
	{
		const auto& meta = std::get<hb::hba::image_meta>(item.meta);
		out = {{"width", meta.width}, {"height", meta.height},
		       {"logical_w", meta.logical_w}, {"logical_h", meta.logical_h}};
		break;
	}
	case entry_type::spritesheet:
	{
		const auto& meta = std::get<hb::hba::spritesheet_meta>(item.meta);
		out["sheet_w"] = meta.sheet_w;
		out["sheet_h"] = meta.sheet_h;
		out["logical_w"] = meta.logical_w;
		out["logical_h"] = meta.logical_h;
		out["frame_count"] = meta.frames.size();
		out["frames"] = nlohmann::ordered_json::array();
		for (const auto& f : meta.frames)
		{
			out["frames"].push_back({{"x", f.x}, {"y", f.y}, {"w", f.w}, {"h", f.h},
			                         {"pivot_x", f.pivot_x}, {"pivot_y", f.pivot_y}});
		}
		break;
	}
	case entry_type::audio:
	{
		const auto& meta = std::get<hb::hba::audio_meta>(item.meta);
		out = {{"sample_rate", meta.sample_rate}, {"channels", meta.channels},
		       {"codec", static_cast<int>(meta.codec)}, {"frame_count", meta.frame_count}};
		break;
	}
	case entry_type::data:
	default:
		break;
	}
	return out;
}

// edit() for the mutating commands, with the key checked first (HBA-0054): a wrong key is refused
// as one, instead of by the save naming every entry it could not verify.
[[nodiscard]] archive edit_checked(const fs::path& archive_path, key_span key)
{
	archive arc = archive::edit(archive_path, key);
	arc.verify_key();
	return arc;
}

// open() for the commands that decode every entry. open() already fails on a wrong key, at the
// first entry it cannot decrypt; when it fails, the key is checked on a mount so a wrong key is
// named as one. Any other failure, and anything the check itself cannot tell, keeps open()'s error.
[[nodiscard]] archive open_checked(const fs::path& archive_path, key_span key)
{
	try
	{
		return archive::open(archive_path, key);
	}
	catch (const std::runtime_error&)
	{
		if (!key.empty())
		{
			try
			{
				archive::mount(archive_path, key).verify_key();
			}
			catch (const hb::hba::wrong_key_error&)
			{
				throw;
			}
			catch (const std::exception&)
			{
			}
		}
		throw;
	}
}

int cmd_genkey(const fs::path& keyfile)
{
	std::array<std::uint8_t, hb::hba::aead_key_size> key{};
	hb::hba::random_bytes(key);
	write_file(keyfile, key);
	std::cout << std::format("wrote {}-byte key to {}\n", key.size(), path_text(keyfile));
	return 0;
}

int cmd_create(const fs::path& archive_path, bool encrypt, key_span key)
{
	archive empty;
	if (encrypt)
	{
		if (key.empty())
		{
			throw std::runtime_error("--encrypt requires --keyfile (see 'genkey')");
		}
		empty.set_encryption(hb::hba::encryption_algo::aes_256_gcm);
	}
	empty.save(archive_path, key);
	std::cout << std::format("created {}{} (uuid {})\n", path_text(archive_path),
	                         encrypt ? " [encrypted]" : "", to_hex(empty.uuid()));
	return 0;
}

// add, remove, move, compact and split edit() the archive: only its directory is read, and the save
// copies the stored blob of every entry the command does not change (spec sect. 8, "Unchanged
// entries"), so the cost is the copy plus what changed, plus the save's check of every blob it
// copies: a corrupt entry makes the save throw, naming each one, with nothing written.
int cmd_add(const fs::path& archive_path, const std::string& entry_path, const fs::path& file,
            entry_type type, const save_options& options, key_span key)
{
	archive arc = edit_checked(archive_path, key);
	apply_save_options(arc, options);
	entry item;
	item.path = entry_path;
	item.raw = read_file(file);
	switch (type)
	{
	case entry_type::image: item.meta = hb::hba::image_meta{}; break;
	case entry_type::spritesheet: item.meta = hb::hba::spritesheet_meta{}; break;
	case entry_type::audio:
		item.meta = hb::hba::audio_meta{};
		item.compress = false; // ogg/wav payloads are already compressed
		break;
	case entry_type::data:
	default: item.meta = std::monostate{}; break;
	}
	const std::size_t size = item.raw.size();
	arc.put(std::move(item));
	arc.save(archive_path, key);
	std::cout << std::format("added {} ({}, {} bytes)\n", entry_path, type_name(type), size);
	return 0;
}

// A whiteout (spec sect. 5, HBA-0072) replaces whatever the archive holds at the path and hides it in
// any lower layer of a mount stack; the archive is saved in place, version_minor 1.
int cmd_whiteout(const fs::path& archive_path, std::string_view entry_path, const save_options& options, key_span key)
{
	archive arc = edit_checked(archive_path, key);
	apply_save_options(arc, options);
	arc.add_whiteout(entry_path);
	arc.save(archive_path, key);
	std::cout << std::format("added whiteout {}\n", entry_path);
	return 0;
}

// The layers of 'stack list' / 'stack find': every argument from first on that is not an option (or
// --keyfile's value), given bottom (base) first, top last (spec sect. 13). Each layer is named by its
// argument as given; every encrypted layer is opened with the one --keyfile.
[[nodiscard]] hb::hba::mount_stack open_stack(std::span<const std::string_view> args, std::size_t first, key_span key)
{
	hb::hba::mount_stack stack;
	for (std::size_t i = first; i < args.size(); ++i)
	{
		if (args[i] == "--keyfile")
		{
			++i;
			continue;
		}
		if (args[i].starts_with("--"))
		{
			continue;
		}
		(void)stack.push(utf8_path(args[i]), key, std::string(args[i])); // each goes on top of the last
	}
	if (stack.empty())
	{
		throw std::runtime_error("a stack needs at least one layer");
	}
	return stack;
}

int cmd_stack_list(std::span<const std::string_view> args, bool as_json, key_span key)
{
	const hb::hba::mount_stack stack = open_stack(args, 2, key);
	const std::vector<hb::hba::mount_stack::listing> rows = stack.list();
	if (as_json)
	{
		nlohmann::ordered_json paths = nlohmann::ordered_json::array();
		for (const auto& row : rows)
		{
			paths.push_back({{"path", row.path}, {"layer", row.layer->name}});
		}
		const nlohmann::ordered_json out = {{"paths", paths}};
		std::cout << out.dump(2) << '\n';
		return 0;
	}
	for (const auto& row : rows)
	{
		std::cout << std::format("{}\t{}\n", row.path, row.layer->name);
	}
	return 0;
}

int cmd_stack_find(std::span<const std::string_view> args, key_span key)
{
	const hb::hba::mount_stack stack = open_stack(args, 3, key);
	const hb::hba::mount_stack::find_result found = stack.find(args[2]);
	switch (found.kind)
	{
	case hb::hba::mount_stack::find_kind::served:
		std::cout << std::format("served by {}\n", found.layer->name);
		return 0;
	case hb::hba::mount_stack::find_kind::hidden_by_whiteout:
		std::cout << std::format("hidden by whiteout in {}\n", found.layer->name);
		return 1;
	case hb::hba::mount_stack::find_kind::not_found:
	default:
		std::cout << "not found\n";
		return 1;
	}
}

// list, tree, inspect and stats only report directory metadata, so they mount() the archive and
// never decode a payload: they are fast, and one corrupt entry does not stop them (verify and
// extract are the commands that check content). On an encrypted archive each first checks the key
// (verify_key: a few small trial decrypts), so a wrong key is refused instead of listed (HBA-0019).
int cmd_list(const fs::path& archive_path, bool as_json, key_span key)
{
	const archive arc = archive::mount(archive_path, key);
	arc.verify_key();
	if (as_json)
	{
		nlohmann::ordered_json out = nlohmann::ordered_json::array();
		for (const entry* item : arc.entries())
		{
			out.push_back({{"path", item->path},
			               {"type", type_name(item->type())},
			               {"raw", item->raw_size},
			               {"stored", item->stored_size},
			               {"flags", flag_letters(item->on_disk_flags)},
			               {"content_hash", to_hex(item->content_hash)}});
		}
		std::cout << out.dump(2) << '\n';
		return 0;
	}
	std::cout << std::format("{} entries\n", arc.size());
	std::cout << std::format("  {:<12} {:>10} {:>10} {:>6}  {}\n", "type", "raw", "stored", "flags", "path");
	for (const entry* item : arc.entries())
	{
		std::cout << std::format("  {:<12} {:>10} {:>10} {:>6}  {}\n", type_name(item->type()),
		                         item->raw_size, item->stored_size, flag_letters(item->on_disk_flags),
		                         item->path);
	}
	return 0;
}

int cmd_tree(const fs::path& archive_path, key_span key)
{
	const archive arc = archive::mount(archive_path, key);
	arc.verify_key();
	std::map<std::string, std::vector<std::string>> children;
	for (const entry* item : arc.entries())
	{
		std::string prefix;
		std::size_t start = 0;
		while (true)
		{
			const std::size_t slash = item->path.find('/', start);
			if (slash == std::string::npos)
			{
				children[prefix].push_back(item->path.substr(start));
				break;
			}
			const std::string segment = item->path.substr(start, slash - start);
			children[prefix].push_back(segment + "/");
			prefix = prefix.empty() ? segment : prefix + "/" + segment;
			start = slash + 1;
		}
	}
	std::cout << std::format("{}\n", path_text(archive_path.filename()));
	std::function<void(const std::string&, int)> print = [&](const std::string& folder, int depth) {
		std::vector<std::string> seen;
		for (const std::string& name : children[folder])
		{
			if (std::ranges::find(seen, name) != seen.end())
			{
				continue;
			}
			seen.push_back(name);
			std::cout << std::format("{}{}\n", std::string(static_cast<std::size_t>(depth) * 2, ' '), name);
			if (name.ends_with('/'))
			{
				const std::string leaf = name.substr(0, name.size() - 1);
				print(folder.empty() ? leaf : folder + "/" + leaf, depth + 1);
			}
		}
	};
	print(std::string{}, 1);
	return 0;
}

int cmd_inspect(const fs::path& archive_path, const std::string& entry_path, bool as_json, key_span key)
{
	const archive arc = archive::mount(archive_path, key);
	arc.verify_key();
	const entry* item = arc.find(entry_path);
	if (item == nullptr)
	{
		std::cerr << std::format("not found: {}\n", entry_path);
		return 1;
	}
	if (as_json)
	{
		nlohmann::ordered_json out = {{"path", item->path},
		                              {"type", type_name(item->type())},
		                              {"raw", item->raw_size},
		                              {"stored", item->stored_size},
		                              {"flags", flag_letters(item->on_disk_flags)},
		                              {"content_hash", to_hex(item->content_hash)},
		                              {"meta", meta_json(*item)}};
		std::cout << out.dump(2) << '\n';
		return 0;
	}
	std::cout << std::format("path:         {}\n", item->path);
	std::cout << std::format("type:         {}\n", type_name(item->type()));
	std::cout << std::format("raw size:     {} bytes\n", item->raw_size);
	std::cout << std::format("stored size:  {} bytes ({})\n", item->stored_size,
	                         flag_letters(item->on_disk_flags));
	std::cout << std::format("content_hash: {}\n", to_hex(item->content_hash));
	if (item->type() == entry_type::spritesheet)
	{
		const auto& meta = std::get<hb::hba::spritesheet_meta>(item->meta);
		std::cout << std::format("sheet:        {}x{}  ({} frames)\n", meta.sheet_w, meta.sheet_h,
		                         meta.frames.size());
		for (std::size_t i = 0; i < meta.frames.size(); ++i)
		{
			const auto& f = meta.frames[i];
			std::cout << std::format("  [{:3}] x={} y={} w={} h={} pivot=({},{})\n", i, f.x, f.y,
			                         f.w, f.h, f.pivot_x, f.pivot_y);
		}
	}
	return 0;
}

int cmd_extract(const fs::path& archive_path, const std::string& entry_path, const fs::path& out, key_span key)
{
	// Mount and decode only the requested entry. materialize() verifies content_hash and throws
	// on a mismatch before any output file is created.
	const archive arc = archive::mount(archive_path, key);
	arc.verify_key(); // a wrong key is named as one, not as a failed entry
	if (!arc.contains(entry_path))
	{
		std::cerr << std::format("not found: {}\n", entry_path);
		return 1;
	}
	// The output file is the one named on the command line, not joined from the entry path; an
	// invalid entry path is still refused (mount already rejects one; spec sect. 6, HBA-0065).
	if (const std::string reason = hb::hba::invalid_path_reason(entry_path); !reason.empty())
	{
		throw std::runtime_error(std::format("refused: invalid entry path '{}': {}", hb::hba::printable_path(entry_path),
		                                     reason));
	}
	const std::vector<std::uint8_t> raw = arc.materialize(entry_path);
	write_file(out, raw);
	std::cout << std::format("extracted {} -> {} ({} bytes)\n", entry_path, path_text(out), raw.size());
	return 0;
}

int cmd_extract_all(const fs::path& archive_path, const fs::path& out_dir, key_span key)
{
	// open() verifies every entry's content_hash before returning, so nothing is written unless
	// the whole archive decodes clean. open() also rejects an invalid entry path (spec sect. 6/10);
	// as defence in depth every output path is checked to stay inside the output folder once joined
	// and normalised, all of them before the first file is written (HBA-0065).
	// Spec sect. 6: extract does not follow a link (junction, symbolic link: any reparse point) below
	// the output folder, so each existing folder on the way down is checked here, in the pre-pass,
	// before anything is written. (A link created between this check and the write is not caught.)
	// Files are written through extended-length paths, so a long output path does not fail part-way.
	const archive arc = open_checked(archive_path, key);
	const fs::path root = fs::weakly_canonical(fs::absolute(out_dir)); // absolute: a relative folder that does not exist yet stays relative otherwise
	std::vector<std::pair<fs::path, const entry*>> outputs;
	std::unordered_set<fs::path::string_type> checked; // components already known not to be links
	for (const entry* item : arc.entries())
	{
		if (item->type() == entry_type::whiteout)
		{
			continue; // a deletion marker has no content to write (spec sect. 5)
		}
		const std::string reason = hb::hba::invalid_path_reason(item->path);
		const fs::path target = (root / utf8_path(item->path)).lexically_normal(); // entry paths are UTF-8
		const fs::path inside = target.lexically_relative(root);
		if (!reason.empty() || inside.empty() || inside.is_absolute() || *inside.begin() == ".." || *inside.begin() == ".")
		{
			throw std::runtime_error(std::format("refused: entry '{}' would be written outside {}{}{}; nothing was extracted",
			                                     hb::hba::printable_path(item->path), path_text(root),
			                                     reason.empty() ? "" : ": ", reason));
		}
		fs::path walked = root;
		for (const fs::path& component : inside)
		{
			walked /= component;
			if (!checked.insert(walked.native()).second)
			{
				continue;
			}
			if (is_link(walked))
			{
				throw std::runtime_error(std::format(
					"refused: entry '{}' would be written through a link below the output folder ({}); nothing was "
					"extracted",
					hb::hba::printable_path(item->path), path_text(walked)));
			}
		}
		outputs.emplace_back(target, item);
	}
	for (const auto& [target, item] : outputs)
	{
		write_file(extended_path(target), item->raw);
	}
	std::cout << std::format("extracted {} entries -> {}\n", outputs.size(), path_text(out_dir)); // files written
	return 0;
}

// Removes every path in one save, which is how an archive with several corrupt entries is made
// saveable again (the save refuses while one it copies is corrupt). A path that is not in the
// archive fails the command before anything is saved; one given twice counts once.
int cmd_remove(const fs::path& archive_path, std::span<const std::string> entry_paths, const save_options& options,
               key_span key)
{
	archive arc = edit_checked(archive_path, key);
	bool all_found = true;
	for (const std::string& entry_path : entry_paths)
	{
		if (!arc.contains(entry_path))
		{
			std::cerr << std::format("not found: {}\n", entry_path);
			all_found = false;
		}
	}
	if (!all_found)
	{
		return 1;
	}
	std::vector<std::string> removed;
	for (const std::string& entry_path : entry_paths)
	{
		if (arc.remove(entry_path))
		{
			removed.push_back(entry_path);
		}
	}
	apply_save_options(arc, options);
	arc.save(archive_path, key);
	for (const std::string& entry_path : removed)
	{
		std::cout << std::format("removed {}\n", entry_path);
	}
	return 0;
}

int cmd_move(const fs::path& archive_path, const std::string& old_prefix, const std::string& new_prefix,
             const save_options& options, key_span key)
{
	// An encrypted entry is bound to its path, so each moved one is decrypted and sealed again
	// under a fresh nonce by the save; nothing is decompressed.
	archive arc = edit_checked(archive_path, key);
	const std::size_t moved = arc.move(old_prefix, new_prefix);
	apply_save_options(arc, options);
	arc.save(archive_path, key);
	std::cout << std::format("moved {} entr{} : {} -> {}\n", moved, moved == 1 ? "y" : "ies",
	                         old_prefix, new_prefix);
	return 0;
}

int cmd_train_dict(const fs::path& archive_path, std::size_t capacity, key_span key)
{
	// The archive is edit()ed, not decoded whole (HBA-0047): training decodes a bounded sample of
	// the payloads, and the explicit recompress makes the save decode, verify and encode every entry
	// against the new dictionary one at a time, so a corrupt entry still refuses the save and
	// nothing changes. A save would by itself encode again only the entries compressed against the
	// old dictionary.
	archive arc = edit_checked(archive_path, key);
	const std::size_t size = arc.train_dictionary(capacity);
	(void)arc.recompress_all();
	arc.save(archive_path, key);
	if (size == 0)
	{
		std::cout << "no dictionary trained (corpus too small); archive left without one\n";
		return 0;
	}
	std::cout << std::format("trained a {}-byte dictionary and recompressed the archive\n", size);
	return 0;
}

int cmd_compact(const fs::path& archive_path, const save_options& options, key_span key)
{
	// save() always writes a clean, dead-space-free file, so compact == edit + save: every live
	// blob is copied as stored, in index order (a shared blob once).
	archive arc = edit_checked(archive_path, key);
	apply_save_options(arc, options);
	arc.save(archive_path, key);
	std::cout << std::format("compacted {} ({} entries)\n", path_text(archive_path), arc.size());
	return 0;
}

int cmd_stats(const fs::path& archive_path, bool as_json, key_span key)
{
	const archive arc = archive::mount(archive_path, key);
	arc.verify_key();
	std::uint64_t raw_total = 0;
	std::uint64_t stored_total = 0;
	std::size_t compressed = 0;
	std::size_t encrypted = 0;
	for (const entry* item : arc.entries())
	{
		raw_total += item->raw_size;
		stored_total += item->stored_size;
		if (item->on_disk_flags & hb::hba::entry_flag_zstd) ++compressed;
		if (item->on_disk_flags & hb::hba::entry_flag_encrypted) ++encrypted;
	}
	const double ratio = (raw_total > 0) ? static_cast<double>(stored_total) / static_cast<double>(raw_total) : 1.0;
	const bool is_encrypted = arc.encryption() != hb::hba::encryption_algo::none;
	const std::uint64_t largest = largest_volume(arc);
	warn_if_over_cap(largest, arc.part_size_bytes());
	if (as_json)
	{
		nlohmann::ordered_json out = {{"entries", arc.size()},
		                              {"raw_bytes", raw_total},
		                              {"stored_bytes", stored_total},
		                              {"ratio", ratio},
		                              {"compressed_entries", compressed},
		                              {"encrypted", is_encrypted},
		                              {"encrypted_entries", encrypted},
		                              {"dictionary_bytes", arc.dictionary().size()},
		                              {"largest_volume_bytes", largest}};
		std::cout << out.dump(2) << '\n';
		return 0;
	}
	std::cout << std::format("entries:      {}\n", arc.size());
	std::cout << std::format("raw bytes:    {}\n", raw_total);
	std::cout << std::format("stored bytes: {}\n", stored_total);
	std::cout << std::format("ratio:        {:.3f} ({} compressed)\n", ratio, compressed);
	std::cout << std::format("dictionary:   {} bytes\n", arc.dictionary().size());
	std::cout << std::format("encryption:   {}\n", is_encrypted ? "aes-256-gcm" : "none");
	std::cout << std::format("largest volume: {} bytes\n", largest);
	return 0;
}

int cmd_verify(const fs::path& archive_path, std::string_view archive_arg, bool as_json, key_span key)
{
	// mount() validates the footer trailer hash (and the dictionary's AEAD tag). Each entry is
	// then decoded on its own: materialize() checks the AEAD tag and content_hash and throws on
	// a failure, which is recorded against that entry so the scan reports every bad entry
	// instead of stopping at the first (spec sect. 4). open() would fail the whole archive. A wrong
	// key is refused first as one (verify_key), not reported as every entry failing (HBA-0019).
	const archive arc = archive::mount(archive_path, key);
	arc.verify_key();
	std::vector<std::string> bad;
	std::vector<std::string> reasons;
	for (const entry* item : arc.entries())
	{
		if (item->type() == entry_type::whiteout)
		{
			continue; // accepted: no blob to check (spec sect. 5)
		}
		try
		{
			(void)arc.materialize(item->path);
		}
		catch (const std::exception& error)
		{
			bad.push_back(item->path);
			reasons.emplace_back(error.what());
		}
	}
	if (as_json)
	{
		nlohmann::ordered_json failures = nlohmann::ordered_json::array();
		for (std::size_t i = 0; i < bad.size(); ++i)
		{
			failures.push_back({{"path", bad[i]}, {"error", reasons[i]}});
		}
		nlohmann::ordered_json out = {{"entries", arc.size()}, {"ok", bad.empty()}, {"mismatched", bad},
		                              {"failures", failures}};
		std::cout << out.dump(2) << '\n';
		if (!bad.empty() && has_tmp_sibling(archive_path))
		{
			std::cerr << pending_save_hint(archive_arg) << '\n'; // stdout stays pure JSON
		}
		return bad.empty() ? 0 : 1;
	}
	if (bad.empty())
	{
		std::cout << std::format("OK - {} entries, trailer + all content hashes valid\n", arc.size());
		return 0;
	}
	std::cout << std::format("FAIL - {} of {} entries failed verification:\n", bad.size(), arc.size());
	for (std::size_t i = 0; i < bad.size(); ++i)
	{
		std::cout << std::format("  {}: {}\n", bad[i], reasons[i]);
	}
	if (has_tmp_sibling(archive_path))
	{
		std::cout << pending_save_hint(archive_arg) << '\n';
	}
	return 1;
}

int cmd_split(const fs::path& archive_path, std::uint64_t part_size, bool as_json, const save_options& options,
              key_span key)
{
	// The archive is written in the new shape: a spanned set at part_size, or one file (sidecars
	// removed) for 0. Later commands keep that shape. The blobs are copied as stored. After the save
	// the archive reads the files it wrote, so their sizes are the set's volumes (HBA-0044).
	archive arc = edit_checked(archive_path, key);
	apply_save_options(arc, options);
	std::vector<fs::path> files{archive_path};
	if (part_size == 0)
	{
		arc.set_part_size_bytes(0);
		arc.save(archive_path, key);
	}
	else
	{
		files = arc.save_split(archive_path, part_size, key);
	}
	const std::uint64_t largest = largest_volume(arc);
	warn_if_over_cap(largest, part_size);
	if (as_json)
	{
		nlohmann::ordered_json names = nlohmann::ordered_json::array();
		for (const fs::path& file : files)
		{
			names.push_back(path_text(file.filename()));
		}
		nlohmann::ordered_json out = {{"part_size", part_size}, {"files", names}, {"largest_volume_bytes", largest}};
		std::cout << out.dump(2) << '\n';
		return 0;
	}
	std::cout << std::format("split {} at part size {}: {} file(s):", path_text(archive_path), part_size, files.size());
	for (const fs::path& file : files)
	{
		std::cout << ' ' << path_text(file.filename());
	}
	std::cout << '\n';
	std::cout << std::format("largest volume: {} bytes\n", largest);
	return 0;
}

int cmd_finish_save(const fs::path& archive_path, bool as_json, key_span key)
{
	// The explicit repair operation of spec sect. 8, "Finishing an interrupted save". A refusal
	// changes nothing and exits 1 with its reason code. A failed swap or final verify throws: main
	// prints the error (which names what was swapped) and no JSON, and a re-run completes the set.
	const hb::hba::finish_save_result result = hb::hba::finish_save(archive_path, key);
	const std::string_view code = hb::hba::refusal_code(result.refusal);
	if (as_json)
	{
		nlohmann::ordered_json swapped = nlohmann::ordered_json::array();
		for (const fs::path& file : result.swapped)
		{
			swapped.push_back(path_text(file.filename()));
		}
		nlohmann::ordered_json removed = nlohmann::ordered_json::array();
		for (const fs::path& file : result.removed)
		{
			removed.push_back(path_text(file.filename()));
		}
		nlohmann::ordered_json out = {{"ok", result.finished},
		                              {"finished", result.finished},
		                              {"swapped", swapped},
		                              {"removed", removed},
		                              {"reason", nullptr}};
		if (!result.finished)
		{
			out["reason"] = std::string(code);
		}
		std::cout << out.dump(2) << '\n';
		return result.finished ? 0 : 1;
	}
	if (result.finished)
	{
		std::cout << std::format("finished {}: {} file(s) swapped, {} removed\n", path_text(archive_path),
		                         result.swapped.size(), result.removed.size());
		for (const fs::path& file : result.swapped)
		{
			std::cout << std::format("  swapped {}\n", path_text(file.filename()));
		}
		for (const fs::path& file : result.removed)
		{
			std::cout << std::format("  removed {}\n", path_text(file.filename()));
		}
		return 0;
	}
	std::string_view why;
	switch (result.refusal)
	{
	case hb::hba::finish_save_refusal::no_tmp:
		why = "no file of the set has a '.tmp' next to it; there is no interrupted save to finish";
		break;
	case hb::hba::finish_save_refusal::current_set_verifies:
		why = "the archive opens and verifies as it is; its '.tmp' files are leftovers of a save that never "
		      "swapped, and the next save removes them";
		break;
	case hb::hba::finish_save_refusal::candidates_invalid:
		why = "the '.tmp' files and the files without one do not form a set that verifies";
		break;
	case hb::hba::finish_save_refusal::key_required:
		why = "the set is encrypted; pass its --keyfile";
		break;
	default:
		break;
	}
	std::cout << std::format("refused ({}): {}; nothing was changed\n", code, why);
	if (!result.detail.empty())
	{
		std::cout << std::format("  first error: {}\n", result.detail);
	}
	return 1;
}

#ifdef DEF_CLAUDE_TESTING
// Replaces a file's contents the way a writer does, by swapping a complete new file over the name
// (the library's own swap), never by writing in place: an archive object that saved or opened the
// file holds it without write sharing, and keeps reading the old bytes (spec, "Concurrency").
void overwrite_file(const fs::path& path, std::span<const std::uint8_t> bytes)
{
	const fs::path staged = fs::path(path) += ".swap";
	write_file(staged, bytes);
	hb::hba::detail::swap_durable(staged, path);
}

// Saves a copy of source, so the files written are not held afterwards: after a save the saver
// reads (and holds) the files it wrote (HBA-0046), which tests that write in place, or force the
// rename that cannot replace open files, must not meet.
std::vector<fs::path> save_split_copy(const archive& source, const fs::path& path, std::uint64_t cap, key_span key)
{
	archive writer = source;
	return writer.save_split(path, cap, key);
}

void save_copy(const archive& source, const fs::path& path, key_span key)
{
	archive writer = source;
	writer.save(path, key);
}

// Little-endian field access on a file's bytes, for the tests that hand-damage an archive.
[[nodiscard]] std::uint64_t get_le(const std::vector<std::uint8_t>& bytes, std::size_t at, std::size_t width)
{
	std::uint64_t value = 0;
	for (std::size_t i = width; i-- > 0;)
	{
		value = (value << 8) | bytes[at + i];
	}
	return value;
}

void put_le(std::vector<std::uint8_t>& bytes, std::size_t at, std::size_t width, std::uint64_t value)
{
	for (std::size_t i = 0; i < width; ++i)
	{
		bytes[at + i] = static_cast<std::uint8_t>((value >> (i * 8)) & 0xFF);
	}
}

// Recomputes the footer's trailer hash after a test changed a trailer byte (a record, the parts
// table), so only the check under test stands in the way.
void reseal_trailer(std::vector<std::uint8_t>& bytes)
{
	const std::size_t footer_at = bytes.size() - hb::hba::footer_size;
	const std::size_t trailer_at = static_cast<std::size_t>(get_le(bytes, footer_at, 8));
	const hb::hba::content_digest seal =
		hb::hba::hash_content(std::span<const std::uint8_t>(bytes.data() + trailer_at, footer_at - trailer_at));
	std::copy(seal.begin(), seal.end(), bytes.begin() + static_cast<std::ptrdiff_t>(footer_at + 8));
}

// Where index record `index` starts in a single file (or a primary): index_offset + index * 80.
[[nodiscard]] std::size_t record_at(const std::vector<std::uint8_t>& bytes, std::size_t index)
{
	return static_cast<std::size_t>(get_le(bytes, 96, 8)) + index * hb::hba::entry_record_size;
}

// Phase totals of one library call, for tests that count what a save did.
[[nodiscard]] std::map<std::string, hb::hba::phase_time> phases_of(const std::function<void()>& call)
{
	hb::hba::set_phase_timing(true);
	call();
	std::map<std::string, hb::hba::phase_time> out;
	for (const hb::hba::phase_time& phase : hb::hba::phase_times())
	{
		out[std::string(phase.name)] = phase;
	}
	hb::hba::set_phase_timing(false);
	return out;
}

[[nodiscard]] bool entries_equal(const entry& a, const entry& b)
{
	if (a.path != b.path || a.type() != b.type() || a.raw != b.raw || a.content_hash != b.content_hash)
	{
		return false;
	}
	if (a.type() == entry_type::image)
	{
		const auto& x = std::get<hb::hba::image_meta>(a.meta);
		const auto& y = std::get<hb::hba::image_meta>(b.meta);
		return x.width == y.width && x.height == y.height && x.logical_w == y.logical_w &&
		       x.logical_h == y.logical_h;
	}
	if (a.type() == entry_type::spritesheet)
	{
		const auto& x = std::get<hb::hba::spritesheet_meta>(a.meta);
		const auto& y = std::get<hb::hba::spritesheet_meta>(b.meta);
		if (x.sheet_w != y.sheet_w || x.sheet_h != y.sheet_h || x.frames.size() != y.frames.size())
		{
			return false;
		}
		for (std::size_t i = 0; i < x.frames.size(); ++i)
		{
			const auto& fx = x.frames[i];
			const auto& fy = y.frames[i];
			if (fx.x != fy.x || fx.y != fy.y || fx.w != fy.w || fx.h != fy.h ||
			    fx.pivot_x != fy.pivot_x || fx.pivot_y != fy.pivot_y)
			{
				return false;
			}
		}
		return true;
	}
	if (a.type() == entry_type::audio)
	{
		const auto& x = std::get<hb::hba::audio_meta>(a.meta);
		const auto& y = std::get<hb::hba::audio_meta>(b.meta);
		return x.sample_rate == y.sample_rate && x.channels == y.channels && x.codec == y.codec &&
		       x.frame_count == y.frame_count;
	}
	return true;
}

[[nodiscard]] archive build_sample_archive()
{
	archive source;
	entry data_entry;
	data_entry.path = "data/config.json";
	const std::string json = R"({"hello":"world","n":42})";
	data_entry.raw.assign(json.begin(), json.end());
	source.add(data_entry);

	entry image_entry;
	image_entry.path = "sprites/icon";
	image_entry.raw.assign(64 * 32 * 4, 0xAB);
	image_entry.meta = hb::hba::image_meta{64, 32, 64, 32};
	source.add(image_entry);

	entry sheet_entry;
	sheet_entry.path = "sprites/entities/boar";
	sheet_entry.raw.assign(128 * 128 * 4, 0x11);
	hb::hba::spritesheet_meta sheet_meta;
	sheet_meta.sheet_w = 128;
	sheet_meta.sheet_h = 128;
	sheet_meta.logical_w = 64;
	sheet_meta.logical_h = 64;
	sheet_meta.frames = {{0, 0, 32, 48, -16, -40}, {32, 0, 32, 48, -16, -40}, {64, 0, 30, 46, -15, -38}};
	sheet_entry.meta = std::move(sheet_meta);
	source.add(sheet_entry);

	entry audio_entry;
	audio_entry.path = "sound/music/town.ogg";
	audio_entry.raw = {'O', 'g', 'g', 'S', 0, 2, 3, 4, 5, 6, 7};
	audio_entry.meta = hb::hba::audio_meta{44100, 2, hb::hba::audio_codec::ogg_vorbis, 0};
	audio_entry.compress = false;
	source.add(audio_entry);
	return source;
}

[[nodiscard]] bool round_trip_matches(const archive& source, const fs::path& temp, key_span key)
{
	archive writer = source; // a save makes the saver read (and hold) the files it wrote; this copy goes out of scope
	writer.save(temp, key);
	const archive loaded = archive::open(temp, key);
	if (loaded.size() != source.size())
	{
		return false;
	}
	for (const entry* original : source.entries())
	{
		const entry* round = loaded.find(original->path);
		if (round == nullptr || !entries_equal(*original, *round))
		{
			std::cout << std::format("  MISMATCH: {}\n", original->path);
			return false;
		}
	}
	return true;
}

// Deterministic synthetic content, byte-identical to the C# splitwrite/splitread, so a spanned
// archive written by one implementation is read back and verified by the other. Stored raw
// (compress=false) so blob sizes are predictable and splitting is deterministic.
constexpr int split_blob_count = 250;

[[nodiscard]] entry split_blob(int i)
{
	entry e;
	e.path = std::format("data/blob/{:03}", i);
	const std::size_t len = 30000 + static_cast<std::size_t>(i * 997) % 50000;
	e.raw.resize(len);
	for (std::size_t j = 0; j < len; ++j)
	{
		e.raw[j] = static_cast<std::uint8_t>((i * 131 + static_cast<int>(j) * 17 + 7) & 0xFF);
	}
	e.meta = std::monostate{};
	e.compress = false;
	return e;
}

// Incompressible synthetic content (xorshift noise), for tests whose sizes must not depend on
// whether an entry is compressed (compress stays on, and zstd cannot shrink it).
[[nodiscard]] entry noise_blob(int i)
{
	entry e;
	e.path = std::format("data/noise/{:03}", i);
	e.raw.resize(40000 + static_cast<std::size_t>(i * 331) % 20000);
	std::uint64_t state = 0x9E3779B97F4A7C15ull * static_cast<std::uint64_t>(i + 1);
	for (std::uint8_t& byte : e.raw)
	{
		state ^= state << 13;
		state ^= state >> 7;
		state ^= state << 17;
		byte = static_cast<std::uint8_t>(state >> 32);
	}
	e.meta = std::monostate{};
	return e;
}

// One entry's stored blob as a single-file archive holds it, read straight from the file's bytes
// (header and index record offsets: spec sect. 2 and 4), so a test can compare what a save wrote
// with what was there before.
struct stored_blob
{
	std::uint16_t flags = 0;
	std::uint64_t stored_size = 0;
	std::vector<std::uint8_t> nonce;
	std::vector<std::uint8_t> bytes;

	[[nodiscard]] bool operator==(const stored_blob&) const = default;
};

[[nodiscard]] std::map<std::string, stored_blob> stored_blobs(const fs::path& path)
{
	const std::vector<std::uint8_t> bytes = read_file(path);
	const auto get = [&bytes](std::size_t at, std::size_t width)
	{
		std::uint64_t value = 0;
		for (std::size_t i = width; i-- > 0;)
		{
			value = (value << 8) | bytes[at + i];
		}
		return value;
	};
	const std::size_t paths_at = static_cast<std::size_t>(get(80, 8));
	const std::size_t index_at = static_cast<std::size_t>(get(96, 8));
	const std::size_t count = static_cast<std::size_t>(get(120, 4));
	std::map<std::string, stored_blob> out;
	for (std::size_t i = 0; i < count; ++i)
	{
		const std::size_t record = index_at + i * hb::hba::entry_record_size;
		const std::size_t data_at = static_cast<std::size_t>(get(record + 24, 8));
		const std::size_t path_at = paths_at + static_cast<std::size_t>(get(record + 48, 4));
		stored_blob blob;
		blob.stored_size = get(record + 32, 8);
		blob.flags = static_cast<std::uint16_t>(get(record + 56, 2));
		blob.nonce.assign(bytes.begin() + static_cast<std::ptrdiff_t>(record + 66),
		                  bytes.begin() + static_cast<std::ptrdiff_t>(record + 78));
		blob.bytes.assign(bytes.begin() + static_cast<std::ptrdiff_t>(data_at),
		                  bytes.begin() + static_cast<std::ptrdiff_t>(data_at + blob.stored_size));
		out[std::string(bytes.begin() + static_cast<std::ptrdiff_t>(path_at),
		                bytes.begin() + static_cast<std::ptrdiff_t>(path_at + get(record + 52, 2)))] = std::move(blob);
	}
	return out;
}

// Where one entry's stored blob lies in a single-file archive.
struct blob_span
{
	std::uint64_t offset = 0;
	std::uint64_t size = 0;
};

[[nodiscard]] blob_span stored_span(const fs::path& path, std::string_view entry_path)
{
	const std::vector<std::uint8_t> bytes = read_file(path);
	const auto get = [&bytes](std::size_t at, std::size_t width)
	{
		std::uint64_t value = 0;
		for (std::size_t i = width; i-- > 0;)
		{
			value = (value << 8) | bytes[at + i];
		}
		return value;
	};
	const std::size_t paths_at = static_cast<std::size_t>(get(80, 8));
	const std::size_t index_at = static_cast<std::size_t>(get(96, 8));
	const std::size_t count = static_cast<std::size_t>(get(120, 4));
	for (std::size_t i = 0; i < count; ++i)
	{
		const std::size_t record = index_at + i * hb::hba::entry_record_size;
		const std::size_t path_at = paths_at + static_cast<std::size_t>(get(record + 48, 4));
		const std::string_view name(reinterpret_cast<const char*>(bytes.data()) + path_at,
		                            static_cast<std::size_t>(get(record + 52, 2)));
		if (name == entry_path)
		{
			return {get(record + 24, 8), get(record + 32, 8)};
		}
	}
	throw std::runtime_error(std::format("selftest: no entry {}", entry_path));
}

int cmd_splitwrite(const fs::path& path, std::uint64_t part_max_bytes)
{
	archive arc;
	for (int i = 0; i < split_blob_count; ++i)
	{
		arc.add(split_blob(i));
	}
	const auto files = arc.save_split(path, part_max_bytes, {});
	std::cout << std::format("wrote {} file(s):", files.size());
	for (const auto& file : files)
	{
		std::cout << ' ' << path_text(file.filename());
	}
	std::cout << '\n';
	return 0;
}

int cmd_splitread(const fs::path& path)
{
	const archive arc = archive::open(path, {});
	int bad = 0;
	for (int i = 0; i < split_blob_count; ++i)
	{
		const entry expected = split_blob(i);
		const entry* got = arc.find(expected.path);
		if (got == nullptr || got->raw != expected.raw)
		{
			++bad;
		}
	}
	std::cout << std::format("splitread {}: {} entries, spanned={}, cap={} -> {}\n",
	                         path_text(path.filename()), arc.size(), arc.spanned(), arc.part_size_bytes(),
	                         bad == 0 ? "OK" : "FAIL");
	return bad == 0 ? 0 : 1;
}

// Every selftest file lives under one fresh folder (HBA-0020): created inside --scratch <dir> when
// given, else inside the current directory, never the system temp, and removed at the end. Only
// that new folder is removed, never the directory given.
[[nodiscard]] fs::path make_scratch_root(std::optional<std::string_view> parent)
{
	const fs::path base = parent ? utf8_path(*parent) : fs::current_path();
	std::array<std::uint8_t, 6> tag{};
	hb::hba::random_bytes(tag);
	const fs::path root = base / std::format("hba_selftest_{}", to_hex(tag));
	fs::create_directories(base);
	if (!fs::create_directory(root))
	{
		// Never adopt (and later remove) a folder this run did not create.
		throw std::runtime_error(std::format("selftest: scratch folder {} already exists", path_text(root)));
	}
	return root;
}

// Sets (or, given "", clears) an environment variable the library's Debug test hooks read.
void set_test_env(const char* name, const char* value)
{
#ifdef _WIN32
	_putenv_s(name, value);
#else
	if (*value == '\0')
	{
		unsetenv(name);
	}
	else
	{
		setenv(name, value, 1);
	}
#endif
}

// While one lives, a save's swap over path fails as when another process holds the file. On
// Windows it is that: a reader without FILE_SHARE_DELETE (std::ifstream), which blocks the
// replacing rename. rename(2) on POSIX replaces a file whatever holds it, so there the library's
// Debug hook HBA_TEST_REFUSE_SWAP (durable_file.cpp) refuses the swap instead.
class swap_blocker
{
public:
	explicit swap_blocker(const fs::path& path)
#ifdef _WIN32
		: m_reader(path, std::ios::binary)
	{
	}
#else
	{
		set_test_env("HBA_TEST_REFUSE_SWAP", path_text(fs::absolute(path).lexically_normal()).c_str());
	}
	~swap_blocker() { set_test_env("HBA_TEST_REFUSE_SWAP", ""); }
#endif
	swap_blocker(const swap_blocker&) = delete;
	swap_blocker& operator=(const swap_blocker&) = delete;

#ifdef _WIN32
private:
	std::ifstream m_reader;
#endif
};

int run_selftest(const fs::path& scratch);

int cmd_selftest(std::optional<std::string_view> scratch_parent)
{
	const fs::path scratch = make_scratch_root(scratch_parent);
	std::cout << std::format("  scratch: {}\n", path_text(scratch));
	int result = 1;
	try
	{
		result = run_selftest(scratch);
	}
	catch (const std::exception& error)
	{
		std::cout << std::format("  selftest threw: {}\nselftest FAIL\n", error.what());
	}
	std::error_code ec;
	fs::remove_all(scratch, ec);
	if (ec)
	{
		std::cout << std::format("  note: could not remove {}: {}\n", path_text(scratch), ec.message());
	}
	return result;
}

int run_selftest(const fs::path& scratch)
{
	const fs::path temp = scratch / "hba_selftest.hba";
	bool ok = true;

	// 1) plain round trip
	ok = ok && round_trip_matches(build_sample_archive(), temp, {});
	std::cout << std::format("  plain round trip: {}\n", ok ? "ok" : "FAIL");

	// 1b) file-backed lazy mount reads + decodes the same payloads as a full open (single file)
	{
		const archive mounted = archive::mount(temp, {});
		const archive full = archive::open(temp, {});
		bool mount_ok = mounted.mounted() && mounted.size() == full.size();
		for (const entry* item : full.entries())
		{
			if (mounted.materialize(item->path) != item->raw)
			{
				mount_ok = false;
				break;
			}
		}
		ok = ok && mount_ok;
		std::cout << std::format("  mount single-file: {}\n", mount_ok ? "ok" : "FAIL");
	}

	// 2) with a trained dictionary
	{
		archive dict_archive = build_sample_archive();
		for (int i = 0; i < 8; ++i) // give the trainer enough varied samples
		{
			entry e;
			e.path = std::format("sprites/pad/{}", i);
			e.raw.assign(2048, static_cast<std::uint8_t>(i * 17 + 3));
			dict_archive.add(std::move(e));
		}
		dict_archive.train_dictionary(default_dictionary_capacity);
		const bool dict_ok = round_trip_matches(dict_archive, temp, {});
		ok = ok && dict_ok;
		std::cout << std::format("  dictionary round trip: {} (dict {} bytes)\n",
		                         dict_ok ? "ok" : "FAIL", dict_archive.dictionary().size());
	}

	// 3) encrypted round trip + wrong-key rejection
	{
		std::array<std::uint8_t, hb::hba::aead_key_size> key{};
		hb::hba::random_bytes(key);
		archive enc = build_sample_archive();
		enc.set_encryption(hb::hba::encryption_algo::aes_256_gcm);
		const bool enc_ok = round_trip_matches(enc, temp, key);

		std::array<std::uint8_t, hb::hba::aead_key_size> wrong = key;
		wrong[0] ^= 0xFF;
		bool rejected = false;
		try
		{
			(void)archive::open(temp, wrong);
		}
		catch (const std::exception&)
		{
			rejected = true;
		}
		ok = ok && enc_ok && rejected;
		std::cout << std::format("  encrypted round trip: {}, wrong key rejected: {}\n",
		                         enc_ok ? "ok" : "FAIL", rejected ? "ok" : "FAIL");
	}

	// 4) mutation (move + remove) survives a reload
	{
		archive m = build_sample_archive();
		m.save(temp, {});
		archive mutated = archive::open(temp, {});
		mutated.move("sprites", "art");
		mutated.remove("data/config.json");
		mutated.save(temp, {});
		const archive after = archive::open(temp, {});
		const bool mut_ok = after.contains("art/icon") && after.contains("art/entities/boar") &&
		                    !after.contains("sprites/icon") && !after.contains("data/config.json");
		ok = ok && mut_ok;
		std::cout << std::format("  mutation round trip: {}\n", mut_ok ? "ok" : "FAIL");
	}

	// 5) spanned (split) round trip: force multiple parts, verify every entry survives across
	// volume boundaries, and confirm a missing sidecar is detected rather than mis-read.
	{
		archive spanned_source;
		for (int i = 0; i < split_blob_count; ++i)
		{
			spanned_source.add(split_blob(i));
		}
		const fs::path base = scratch / "hba_selftest_split.hba";
		const auto files = spanned_source.save_split(base, 4ull * 1024 * 1024, {});
		const archive loaded = archive::open(base, {});
		bool span_ok = loaded.spanned() && files.size() > 1 && loaded.size() == spanned_source.size();
		for (const entry* original : spanned_source.entries())
		{
			const entry* round = loaded.find(original->path);
			if (round == nullptr || round->raw != original->raw)
			{
				span_ok = false;
				break;
			}
		}
		// file-backed lazy mount across the spanned set: materialize reads each entry from the
		// right volume file on demand (near-zero resident memory).
		{
			const archive mounted = archive::mount(base, {});
			bool mount_ok = mounted.mounted() && mounted.spanned() && mounted.size() == spanned_source.size();
			for (const entry* original : spanned_source.entries())
			{
				if (mounted.materialize(original->path) != original->raw)
				{
					mount_ok = false;
					break;
				}
			}
			span_ok = span_ok && mount_ok;
			std::cout << std::format("  mount spanned + materialize: {}\n", mount_ok ? "ok" : "FAIL");
		}

		bool missing_detected = false;
		if (files.size() > 1)
		{
			std::error_code rm;
			fs::remove(files.back(), rm);
			try
			{
				(void)archive::open(base, {});
			}
			catch (const std::exception&)
			{
				missing_detected = true;
			}
		}
		for (const auto& file : files)
		{
			std::error_code rm;
			fs::remove(file, rm);
		}
		ok = ok && span_ok && missing_detected;
		std::cout << std::format("  spanned round trip: {} ({} parts), missing-part detected: {}\n",
		                         span_ok ? "ok" : "FAIL", files.size(), missing_detected ? "ok" : "FAIL");
	}

	// 6) read-side content_hash check (spec sect. 4): flip one stored byte of a clear, uncompressed
	// entry so every decode step still succeeds; open() and materialize() of that entry must throw,
	// while its neighbours still materialize.
	{
		archive source;
		entry victim = split_blob(1);
		entry neighbour = split_blob(2);
		const std::vector<std::uint8_t> victim_raw = victim.raw;
		const std::vector<std::uint8_t> neighbour_raw = neighbour.raw;
		source.add(std::move(victim));
		source.add(std::move(neighbour));
		source.save(temp, {});

		std::vector<std::uint8_t> bytes = read_file(temp);
		const auto marker = std::ranges::search(bytes, std::span<const std::uint8_t>(victim_raw.data(), 64));
		bool corrupt_ok = !marker.empty();
		if (corrupt_ok)
		{
			const auto at = static_cast<std::size_t>(marker.begin() - bytes.begin()) + 100;
			bytes[at] ^= 0x01;
			overwrite_file(temp, bytes);

			bool open_rejected = false;
			try
			{
				(void)archive::open(temp, {});
			}
			catch (const std::exception& error)
			{
				open_rejected = std::string_view(error.what()).find("content hash mismatch") != std::string_view::npos;
			}
			const archive mounted = archive::mount(temp, {});
			bool read_rejected = false;
			try
			{
				(void)mounted.materialize(split_blob(1).path);
			}
			catch (const std::exception& error)
			{
				read_rejected = std::string_view(error.what()).find("content hash mismatch") != std::string_view::npos;
			}
			const bool neighbour_ok = mounted.materialize(split_blob(2).path) == neighbour_raw;
			corrupt_ok = open_rejected && read_rejected && neighbour_ok;
		}
		ok = ok && corrupt_ok;
		std::cout << std::format("  corrupt entry rejected on open + materialize: {}\n", corrupt_ok ? "ok" : "FAIL");
	}

	// 7) header validation (spec sect. 10): damage one header field at a time; open() and mount()
	// must both reject it as inconsistent with the footer. The intact file must pass both.
	{
		build_sample_archive().save(temp, {});
		const std::vector<std::uint8_t> intact = read_file(temp);
		bool header_ok = true;
		try
		{
			(void)archive::open(temp, {});
			(void)archive::mount(temp, {});
		}
		catch (const std::exception&)
		{
			header_ok = false;
		}
		struct damage
		{
			const char* name;
			std::size_t offset;
			std::uint8_t mask;
		};
		const damage cases[] = {
			{"index_offset", 100, 0xFF},  // byte 100 lies inside index_offset (96..103)
			{"data_used", 40, 0x10},
			{"has_dictionary", 6, 0x01},
			{"hashtable_slots", 124, 0x03},
			{"index_size", 104, 0x50},
			{"data_offset", 32, 0x80},
			// Shifted by 16 but still inside the trailer: only the tiling rule catches these.
			{"index_offset +-16", 96, 0x10},
			{"hashtable_offset +-16", 112, 0x10},
			{"pathblob_offset +-16", 80, 0x10},
			{"meta_size +-8", 72, 0x08},
		};
		for (const damage& d : cases)
		{
			std::vector<std::uint8_t> bytes = intact;
			bytes[d.offset] ^= d.mask;
			overwrite_file(temp, bytes);
			const auto rejects = [&](auto&& load)
			{
				try
				{
					load();
				}
				catch (const std::exception& error)
				{
					return std::string_view(error.what()).find("header is inconsistent with the footer") !=
					       std::string_view::npos;
				}
				return false;
			};
			const bool open_rejected = rejects([&] { (void)archive::open(temp, {}); });
			const bool mount_rejected = rejects([&] { (void)archive::mount(temp, {}); });
			if (!open_rejected || !mount_rejected)
			{
				std::cout << std::format("  header damage {} not rejected (open {}, mount {})\n", d.name,
				                         open_rejected, mount_rejected);
				header_ok = false;
			}
		}
		ok = ok && header_ok;
		std::cout << std::format("  damaged header rejected on open + mount: {}\n", header_ok ? "ok" : "FAIL");
	}

	// 8) a mounted archive is read-only: every mutation and save throws, and nothing is written.
	// It still reports each entry's sizes and flags without decoding a payload.
	{
		archive source = build_sample_archive();
		source.save(temp, {});
		const fs::path copy = scratch / "hba_selftest_mounted_save.hba";
		std::error_code rm;
		fs::remove(copy, rm);
		archive mounted = archive::mount(temp, {});
		bool readonly_ok = true;
		const auto refuses = [&](const char* name, auto&& action)
		{
			try
			{
				action();
			}
			catch (const std::exception& error)
			{
				if (std::string_view(error.what()).find("mounted read-only") != std::string_view::npos)
				{
					return;
				}
			}
			std::cout << std::format("  mounted {} was not refused\n", name);
			readonly_ok = false;
		};
		refuses("save", [&] { mounted.save(copy, {}); });
		refuses("save_split", [&] { (void)mounted.save_split(copy, 1ull << 30, {}); });
		refuses("train_dictionary", [&] { (void)mounted.train_dictionary(default_dictionary_capacity); });
		refuses("set_dictionary", [&] { mounted.set_dictionary({}); });
		refuses("set_encryption", [&] { mounted.set_encryption(hb::hba::encryption_algo::aes_256_gcm); });
		refuses("recompress_all", [&] { (void)mounted.recompress_all(); });
		refuses("add", [&] { mounted.add(split_blob(1)); });
		refuses("put", [&] { mounted.put(split_blob(1)); });
		refuses("remove", [&] { (void)mounted.remove("data/config.json"); });
		refuses("move", [&] { (void)mounted.move("sprites", "art"); });
		readonly_ok = readonly_ok && !fs::exists(copy, rm) && mounted.size() == source.size();
		for (const entry* original : source.entries())
		{
			const entry* lazy = mounted.find(original->path);
			if (lazy == nullptr || !lazy->raw.empty() || lazy->raw_size != original->raw.size() ||
			    mounted.materialize(original->path) != original->raw)
			{
				readonly_ok = false;
			}
		}
		ok = ok && readonly_ok;
		std::cout << std::format("  mounted archive is read-only, sizes without decode: {}\n",
		                         readonly_ok ? "ok" : "FAIL");
	}

	// 9) sizes in an index record are checked before they size a buffer (spec sect. 10): give the
	// compressed sprites/icon record a huge stored_size, then a huge raw_size, and re-seal the
	// trailer hash so only those checks stand in the way. open() and materialize() must both
	// fail cleanly on that entry; its neighbour still materializes.
	{
		build_sample_archive().save(temp, {});
		const std::vector<std::uint8_t> intact = read_file(temp);
		const auto get_u64 = [](const std::vector<std::uint8_t>& b, std::size_t at)
		{
			std::uint64_t value = 0;
			for (int i = 7; i >= 0; --i)
			{
				value = (value << 8) | b[at + static_cast<std::size_t>(i)];
			}
			return value;
		};
		const auto put_u64 = [](std::vector<std::uint8_t>& b, std::size_t at, std::uint64_t value)
		{
			for (std::size_t i = 0; i < 8; ++i)
			{
				b[at + i] = static_cast<std::uint8_t>((value >> (i * 8)) & 0xFF);
			}
		};
		const std::size_t footer_at = intact.size() - hb::hba::footer_size;
		const std::size_t trailer_at = static_cast<std::size_t>(get_u64(intact, footer_at));
		const std::size_t icon_record = static_cast<std::size_t>(get_u64(intact, 96)) + 1 * hb::hba::entry_record_size;
		struct tamper
		{
			const char* name;
			std::size_t field; // offset inside the 80-byte record
			const char* expect;
		};
		const tamper cases[] = {{"stored_size", 32, "outside its data volume"},
		                        {"raw_size", 40, "declared content size"}};
		bool sizes_ok = true;
		for (const tamper& t : cases)
		{
			std::vector<std::uint8_t> bytes = intact;
			put_u64(bytes, icon_record + t.field, 1ull << 40);
			const hb::hba::content_digest seal = hb::hba::hash_content(
				std::span<const std::uint8_t>(bytes.data() + trailer_at, footer_at - trailer_at));
			std::copy(seal.begin(), seal.end(), bytes.begin() + static_cast<std::ptrdiff_t>(footer_at + 8));
			overwrite_file(temp, bytes);
			const auto fails_with = [&](auto&& load)
			{
				try
				{
					load();
				}
				catch (const std::exception& error)
				{
					return std::string_view(error.what()).find(t.expect) != std::string_view::npos;
				}
				return false;
			};
			const bool open_failed = fails_with([&] { (void)archive::open(temp, {}); });
			const archive mounted = archive::mount(temp, {});
			const bool read_failed = fails_with([&] { (void)mounted.materialize("sprites/icon"); });
			const bool neighbour_ok = !mounted.materialize("sprites/entities/boar").empty();
			if (!open_failed || !read_failed || !neighbour_ok)
			{
				std::cout << std::format("  huge {} not refused (open {}, materialize {}, neighbour {})\n", t.name,
				                         open_failed, read_failed, neighbour_ok);
				sizes_ok = false;
			}
		}
		ok = ok && sizes_ok;
		std::cout << std::format("  record sizes checked before allocating: {}\n", sizes_ok ? "ok" : "FAIL");
	}

	// 10) saves are atomic per file (spec sect. 8, "Saving"). A save that fails part-way (sidecar
	// 2's temp name is blocked by a directory) leaves every volume byte-identical and no .tmp
	// behind. A later save sweeps orphaned temps and stale sidecars. A reader holding the file
	// without FILE_SHARE_DELETE (std::ifstream) makes the swap fail, and the file is unchanged.
	// Such a failure before the first swap leaves no .tmp at all; one after it (a held sidecar)
	// keeps the remaining .tmp files, names them in the error, and renaming them by hand finishes
	// the new set.
	{
		const fs::path base = scratch / "hba_selftest_atomic.hba";
		const auto temp_of = [](fs::path file) { return file += ".tmp"; };
		const auto part_of = [&](int k) { return fs::path(base) += std::format("p{}", k); };
		archive source;
		for (int i = 0; i < split_blob_count; ++i)
		{
			source.add(split_blob(i));
		}
		const auto files = source.save_split(base, 4ull * 1024 * 1024, {});
		std::vector<std::vector<std::uint8_t>> before;
		for (const auto& file : files)
		{
			before.push_back(read_file(file));
		}

		bool atomic_ok = files.size() >= 3;
		std::error_code ec;
		const fs::path blocker = temp_of(part_of(2));
		fs::create_directory(blocker, ec);
		archive changed = source;
		changed.put(split_blob(split_blob_count)); // an extra entry: every volume would change
		bool failed = false;
		try
		{
			(void)changed.save_split(base, 4ull * 1024 * 1024, {});
		}
		catch (const std::exception&)
		{
			failed = true;
		}
		atomic_ok = atomic_ok && failed && fs::is_directory(blocker, ec); // not ours: left alone
		for (std::size_t i = 0; i < files.size() && atomic_ok; ++i)
		{
			const fs::path file_temp = temp_of(files[i]);
			atomic_ok = read_file(files[i]) == before[i] && (file_temp == blocker || !fs::exists(file_temp, ec));
		}
		fs::remove(blocker, ec);
		std::cout << std::format("  failed save leaves the old set intact, no .tmp: {}\n", atomic_ok ? "ok" : "FAIL");

		// Orphans a killed save would leave: the primary's and sidecar 1's temps, a temp past the
		// last sidecar, and a stale sidecar past that. The next save removes all four.
		const int next = static_cast<int>(files.size());
		const std::vector<fs::path> orphans{temp_of(base), temp_of(part_of(1)), temp_of(part_of(next)), part_of(next + 1)};
		for (const fs::path& orphan : orphans)
		{
			overwrite_file(orphan, std::vector<std::uint8_t>{'j', 'u', 'n', 'k'});
		}
		const auto saved = source.save_split(base, 4ull * 1024 * 1024, {});
		bool sweep_ok = saved.size() == files.size() && archive::open(base, {}).size() == source.size();
		for (const fs::path& orphan : orphans)
		{
			sweep_ok = sweep_ok && !fs::exists(orphan, ec);
		}
		std::cout << std::format("  next save sweeps orphaned .tmp and stale sidecars: {}\n", sweep_ok ? "ok" : "FAIL");

		// A reader without FILE_SHARE_DELETE blocks the swap: the save throws (after its retries),
		// the file keeps its old bytes, and its .tmp is gone. Once the reader closes, it succeeds.
		const std::vector<std::uint8_t> primary_before = read_file(base);
		bool held_ok = false;
		{
			const swap_blocker reader(base);
			try
			{
				(void)changed.save_split(base, 4ull * 1024 * 1024, {});
			}
			catch (const std::exception& error)
			{
				held_ok = std::string_view(error.what()).find("cannot replace") != std::string_view::npos;
			}
		}
		held_ok = held_ok && read_file(base) == primary_before;
		for (const auto& file : files)
		{
			held_ok = held_ok && !fs::exists(temp_of(file), ec); // failed before the first swap: no .tmp
		}
		const auto after = changed.save_split(base, 4ull * 1024 * 1024, {});
		held_ok = held_ok && archive::open(base, {}).size() == changed.size();
		std::cout << std::format("  reader holding the file: save refused, file unchanged: {}\n", held_ok ? "ok" : "FAIL");

		// A sidecar held open without FILE_SHARE_DELETE fails the save AFTER the primary's swap. The
		// remaining .tmp files are then the only copy of the new set: they must survive, the error
		// must name each file still waiting, and renaming each over its final name must give a set
		// that opens, verifies and is byte-identical to what a clean save writes.
		bool midway_ok = after.size() >= 3;
		{
			archive intended = changed;
			intended.put(split_blob(split_blob_count + 1));
			const fs::path reference = scratch / "hba_selftest_atomic_ref.hba";
			const auto reference_files = intended.save_split(reference, 4ull * 1024 * 1024, {});
			std::vector<std::vector<std::uint8_t>> expected;
			for (const auto& file : reference_files)
			{
				expected.push_back(read_file(file));
			}
			midway_ok = midway_ok && reference_files.size() == after.size();

			std::string message;
			bool threw = false;
			{
				const swap_blocker held_sidecar(part_of(1));
				try
				{
					(void)intended.save_split(base, 4ull * 1024 * 1024, {});
				}
				catch (const std::exception& error)
				{
					threw = true;
					message = error.what();
				}
			}
			midway_ok = midway_ok && threw;
			midway_ok = midway_ok && !fs::exists(temp_of(base), ec); // swapped: its .tmp is the file now
			midway_ok = midway_ok && read_file(base) == expected[0]; // the primary is already the new one
			for (std::size_t i = 1; i < after.size() && midway_ok; ++i)
			{
				const fs::path waiting = temp_of(after[i]);
				midway_ok = fs::exists(waiting, ec) && message.find(path_text(waiting)) != std::string::npos &&
				            message.find(path_text(after[i])) != std::string::npos;
			}
			bool mixed_refused = false;
			try
			{
				(void)archive::open(base, {});
			}
			catch (const std::exception&)
			{
				mixed_refused = true; // new primary over an old sidecar: a reader rejects it
			}
			midway_ok = midway_ok && mixed_refused;
			for (std::size_t i = 1; i < after.size(); ++i)
			{
				hb::hba::detail::swap_durable(temp_of(after[i]), after[i]); // finish the set by hand
			}
			for (std::size_t i = 0; i < after.size() && midway_ok; ++i)
			{
				midway_ok = read_file(after[i]) == expected[i] && !fs::exists(temp_of(after[i]), ec);
			}
			midway_ok = midway_ok && archive::open(base, {}).size() == intended.size();
			for (const auto& file : reference_files)
			{
				fs::remove(file, ec);
			}
		}
		std::cout << std::format("  failed after the first swap: .tmp kept and named, rename finishes the set: {}\n",
		                         midway_ok ? "ok" : "FAIL");

		for (const auto& file : after)
		{
			fs::remove(file, ec);
		}
		ok = ok && atomic_ok && sweep_ok && held_ok && midway_ok;
	}

	// 11) a mount is a snapshot (HBA-0026): it holds its volumes open with delete sharing, so a save
	// over the same path (here by this process; another process meets the same sharing rules)
	// replaces the files, and the mount keeps reading the set it opened, entry for entry. For a
	// spanned set the new save first drops sidecars (the sweep deletes held ones), then a third save
	// reuses those names. Writing into a mounted file in place is refused. A fresh mount sees the
	// newest save. materialize() on an open()ed archive returns the verified in-memory payload.
	{
		const fs::path base = scratch / "hba_selftest_snapshot.hba";
		const auto matches = [](const archive& reader, const archive& expected)
		{
			if (reader.size() != expected.size())
			{
				return false;
			}
			for (const entry* original : expected.entries())
			{
				if (reader.materialize(original->path) != original->raw)
				{
					return false;
				}
			}
			return true;
		};
		archive first;
		for (int i = 0; i < split_blob_count; ++i)
		{
			first.add(split_blob(i));
		}
		archive smaller; // every blob moves and the set shrinks to fewer sidecars
		for (int i = 1; i < split_blob_count / 2; ++i)
		{
			entry changed = split_blob(i);
			changed.raw.front() ^= 0xFF;
			smaller.add(std::move(changed));
		}
		archive larger = first; // back to the first set's sidecar count, and one more entry
		larger.put(split_blob(split_blob_count));

		const auto first_files = save_split_copy(first, base, 4ull * 1024 * 1024, {});
		bool snapshot_ok = first_files.size() >= 3;
		{
			const archive mounted = archive::mount(base, {});
			const archive copy = mounted; // shares the held files
			const auto smaller_files = save_split_copy(smaller, base, 4ull * 1024 * 1024, {});
			std::error_code ec;
			snapshot_ok = snapshot_ok && smaller_files.size() < first_files.size() &&
			              !fs::exists(first_files.back(), ec); // the held last sidecar was swept
			snapshot_ok = snapshot_ok && matches(mounted, first) && matches(archive::mount(base, {}), smaller);
			const auto larger_files = save_split_copy(larger, base, 4ull * 1024 * 1024, {});
			snapshot_ok = snapshot_ok && larger_files.size() >= first_files.size() && matches(copy, first) &&
			              matches(archive::mount(base, {}), larger);

			std::ofstream in_place(first_files.front(), std::ios::binary | std::ios::in | std::ios::out);
			const bool fresh_refused = !in_place.is_open();
			in_place.close();
			const archive held = archive::mount(base, {});
			std::ofstream held_in_place(first_files.front(), std::ios::binary | std::ios::in | std::ios::out);
#ifdef _WIN32
			snapshot_ok = snapshot_ok && !fresh_refused && !held_in_place.is_open();
#else
			// POSIX has no sharing modes: an in-place write into a held file cannot be refused (the
			// reads' size and content-hash checks catch it instead; see mounted_file.h).
			snapshot_ok = snapshot_ok && !fresh_refused;
#endif
		}
		std::ofstream released(first_files.front(), std::ios::binary | std::ios::in | std::ios::out);
		snapshot_ok = snapshot_ok && released.is_open(); // the last mount is gone: its handles closed
		released.close();

		const archive full = archive::open(base, {});
		snapshot_ok = snapshot_ok && matches(full, larger);
		for (int v = 0; v < 16; ++v)
		{
			std::error_code ec;
			fs::remove(v == 0 ? base : fs::path(base) += std::format("p{}", v), ec);
		}
		ok = ok && snapshot_ok;
#ifdef _WIN32
		std::cout << std::format("  mount is a snapshot across replacing saves, in-place writes refused: {}\n",
		                         snapshot_ok ? "ok" : "FAIL");
#else
		std::cout << std::format("  mount is a snapshot across replacing saves (in-place writes: no sharing modes on POSIX): {}\n",
		                         snapshot_ok ? "ok" : "FAIL");
#endif
	}

	// 12) a spanned set stays spanned through a re-save (spec sect. 8, "Re-saving a spanned set";
	// HBA-0027): open, mutate and save() keeps the recorded cap and every sidecar under it. A set
	// that shrinks under its cap is written as one file, but the archive object keeps the cap and
	// splits again once it outgrows it. set_part_size_bytes(0) writes one file and drops the sidecars.
	{
		const fs::path base = scratch / "hba_selftest_resave.hba";
		const auto part_of = [&](int k) { return fs::path(base) += std::format("p{}", k); };
		constexpr std::uint64_t cap = 4ull * 1024 * 1024;
		std::error_code ec;
		archive source;
		for (int i = 0; i < split_blob_count; ++i)
		{
			source.add(noise_blob(i));
		}
		const auto files = source.save_split(base, cap, {});
		archive loaded = archive::open(base, {});
		bool resave_ok = files.size() >= 3 && loaded.spanned() && loaded.part_size_bytes() == cap;
		(void)loaded.remove(noise_blob(0).path);
		loaded.put(noise_blob(split_blob_count));
		(void)loaded.move("data/noise", "data/moved");
		loaded.save(base, {});
		const archive again = archive::open(base, {});
		resave_ok = resave_ok && again.spanned() && again.part_size_bytes() == cap && again.size() == loaded.size() &&
		            again.contains("data/moved/001") && fs::exists(part_of(2), ec);
		for (int k = 1; fs::exists(part_of(k), ec); ++k)
		{
			resave_ok = resave_ok && fs::file_size(part_of(k), ec) <= cap;
		}

		archive shrunk = archive::open(base, {});
		for (int i = 20; i <= split_blob_count; ++i)
		{
			(void)shrunk.remove(std::format("data/moved/{:03}", i));
		}
		shrunk.save(base, {}); // fits under the cap: one file, as a first split would write
		resave_ok = resave_ok && !archive::open(base, {}).spanned() && !fs::exists(part_of(1), ec) &&
		            shrunk.part_size_bytes() == cap;
		for (int i = 20; i < split_blob_count; ++i)
		{
			shrunk.put(noise_blob(i));
		}
		shrunk.save(base, {}); // the same object splits again once the data outgrows the cap
		resave_ok = resave_ok && archive::open(base, {}).spanned() && fs::exists(part_of(1), ec);

		archive single = archive::open(base, {});
		single.set_part_size_bytes(0);
		single.save(base, {});
		const archive one = archive::open(base, {});
		resave_ok = resave_ok && !one.spanned() && one.part_size_bytes() == 0 && one.size() == single.size() &&
		            !fs::exists(part_of(1), ec);
		fs::remove(base, ec);
		ok = ok && resave_ok;
		std::cout << std::format("  spanned set stays spanned at its cap through a re-save: {}\n", resave_ok ? "ok" : "FAIL");
	}

	// 13) finish_save (spec sect. 8, "Finishing an interrupted save"; HBA-0028). A save of a spanned
	// set whose sidecar 1 is held open fails after swapping the primary: a mixed set that no reader
	// takes. finish_save refuses, changing no byte, when there is no .tmp, when the current set still
	// verifies (.tmp files of a save killed before its first swap), when a .tmp is corrupt, and when
	// an encrypted set comes without its key. Otherwise it swaps the .tmp files in, removes the old
	// set's extra sidecars and leaves exactly the new set; an interrupted run is simply run again.
	{
		const fs::path base = scratch / "hba_selftest_finish.hba";
		const fs::path reference = scratch / "hba_selftest_finish_ref.hba";
		constexpr std::uint64_t cap = 3ull * 1024 * 1024; // the new set needs 2+ sidecars, the old one more
		const auto temp_of = [](fs::path file) { return file += ".tmp"; };
		const auto part_of = [](const fs::path& primary, int k) { return fs::path(primary) += std::format("p{}", k); };
		const auto set_files = [&](const fs::path& primary)
		{
			std::vector<fs::path> out;
			for (int k = 0; k < 16; ++k)
			{
				const fs::path file = (k == 0) ? primary : part_of(primary, k);
				out.push_back(file);
				out.push_back(temp_of(file));
			}
			return out;
		};
		const auto clear = [&]
		{
			std::error_code ec;
			for (const fs::path& file : set_files(base))
			{
				fs::remove(file, ec);
			}
			for (const fs::path& file : set_files(reference))
			{
				fs::remove(file, ec);
			}
		};
		const auto snapshot = [&]
		{
			std::map<std::string, std::vector<std::uint8_t>> bytes;
			std::error_code ec;
			for (const fs::path& file : set_files(base))
			{
				if (fs::exists(file, ec))
				{
					bytes[path_text(file)] = read_file(file);
				}
			}
			return bytes;
		};

		archive old_set;
		for (int i = 0; i < split_blob_count; ++i)
		{
			old_set.add(split_blob(i));
		}
		archive new_set; // every blob changes, and the set needs fewer sidecars
		for (int i = 1; i < 150; ++i)
		{
			entry changed = split_blob(i);
			changed.raw.front() ^= 0xFF;
			new_set.add(std::move(changed));
		}
		std::array<std::uint8_t, hb::hba::aead_key_size> key{};
		hb::hba::random_bytes(key);

		// Leaves base as the new set's primary over the old set's sidecars, the new sidecars waiting
		// in .tmp files. True when the save failed that way and its error points at finish-save.
		const auto make_mixed = [&](archive from, archive to, key_span k) // copies: a saver holds what it wrote
		{
			(void)from.save_split(base, cap, k);
			const swap_blocker held(part_of(base, 1));
			try
			{
				(void)to.save_split(base, cap, k);
			}
			catch (const std::exception& error)
			{
				return std::string_view(error.what()).find("run: finish-save") != std::string_view::npos;
			}
			return false;
		};
		const auto holds_new_set = [&](const archive& expected, key_span k, std::size_t sidecars)
		{
			std::error_code ec;
			const archive got = archive::open(base, k);
			bool same = got.size() == expected.size() && fs::exists(part_of(base, static_cast<int>(sidecars)), ec) &&
			            !fs::exists(part_of(base, static_cast<int>(sidecars) + 1), ec);
			for (const entry* item : expected.entries())
			{
				same = same && got.find(item->path) != nullptr && got.find(item->path)->raw == item->raw;
			}
			for (const fs::path& file : set_files(base))
			{
				same = same && (file.extension() != ".tmp" || !fs::exists(file, ec));
			}
			return same;
		};

		clear();
		const std::size_t new_sidecars = new_set.save_split(reference, cap, {}).size() - 1;
		const std::size_t old_sidecars = old_set.save_split(base, cap, {}).size() - 1;
		bool finish_ok = new_sidecars >= 2 && old_sidecars > new_sidecars;

		// No .tmp at all.
		auto before = snapshot();
		finish_ok = finish_ok && hb::hba::finish_save(base).refusal == hb::hba::finish_save_refusal::no_tmp &&
		            snapshot() == before;

		// The new set complete in .tmp files next to an intact old set: a save killed before its
		// first swap. The old set still verifies, so it is kept.
		for (std::size_t k = 0; k <= new_sidecars; ++k)
		{
			const fs::path from = (k == 0) ? reference : part_of(reference, static_cast<int>(k));
			const fs::path to = temp_of((k == 0) ? base : part_of(base, static_cast<int>(k)));
			overwrite_file(to, read_file(from));
		}
		before = snapshot();
		finish_ok = finish_ok &&
		            hb::hba::finish_save(base).refusal == hb::hba::finish_save_refusal::current_set_verifies &&
		            snapshot() == before;
		std::cout << std::format("  finish_save refuses no-tmp and a set that verifies: {}\n", finish_ok ? "ok" : "FAIL");

		// A mixed set whose waiting sidecar 1 is corrupt: the candidates do not verify.
		clear();
		bool corrupt_ok = make_mixed(old_set, new_set, {});
		{
			std::vector<std::uint8_t> bytes = read_file(temp_of(part_of(base, 1)));
			bytes[bytes.size() / 2] ^= 0x01;
			overwrite_file(temp_of(part_of(base, 1)), bytes);
		}
		before = snapshot();
		const hb::hba::finish_save_result invalid = hb::hba::finish_save(base);
		corrupt_ok = corrupt_ok && invalid.refusal == hb::hba::finish_save_refusal::candidates_invalid &&
		             !invalid.detail.empty() && !invalid.finished && invalid.swapped.empty() && snapshot() == before;
		std::cout << std::format("  finish_save refuses a corrupt .tmp, nothing changed: {}\n", corrupt_ok ? "ok" : "FAIL");

		// A mixed set finished, after a finish-save that stopped after its first swap (done here by
		// hand): the re-run swaps the rest, removes the old set's extra sidecars, and a third run
		// finds nothing to do.
		clear();
		bool finished_ok = make_mixed(old_set, new_set, {});
		bool mixed_refused = false;
		try
		{
			(void)archive::open(base, {});
		}
		catch (const std::exception&)
		{
			mixed_refused = true;
		}
		std::error_code ec;
		fs::rename(temp_of(part_of(base, 1)), part_of(base, 1), ec);
		const hb::hba::finish_save_result finished = hb::hba::finish_save(base);
		finished_ok = finished_ok && mixed_refused && !ec && finished.finished &&
		              finished.swapped.size() == new_sidecars - 1 &&
		              finished.removed.size() == old_sidecars - new_sidecars &&
		              holds_new_set(new_set, {}, new_sidecars) &&
		              hb::hba::finish_save(base).refusal == hb::hba::finish_save_refusal::no_tmp;
		std::cout << std::format("  finish_save finishes a mixed set, re-run after an interruption: {}\n",
		                         finished_ok ? "ok" : "FAIL");

		// Encrypted: refused without the key, finished with it.
		clear();
		archive old_encrypted = old_set;
		old_encrypted.set_encryption(hb::hba::encryption_algo::aes_256_gcm);
		archive new_encrypted = new_set;
		new_encrypted.set_encryption(hb::hba::encryption_algo::aes_256_gcm);
		bool key_ok = make_mixed(old_encrypted, new_encrypted, key);
		before = snapshot();
		key_ok = key_ok && hb::hba::finish_save(base).refusal == hb::hba::finish_save_refusal::key_required &&
		         snapshot() == before;
		const hb::hba::finish_save_result with_key = hb::hba::finish_save(base, key);
		key_ok = key_ok && with_key.finished && with_key.swapped.size() == new_sidecars &&
		         holds_new_set(new_encrypted, key, new_sidecars);
		std::cout << std::format("  finish_save on an encrypted set: key required, then finished: {}\n",
		                         key_ok ? "ok" : "FAIL");

		clear();
		ok = ok && finish_ok && corrupt_ok && finished_ok && key_ok;
	}

	// 14) a zstd or decrypt failure names the entry (HBA-0035): damage the zstd frame of sprites/icon
	// (the second blob, at the 16-aligned offset after data/config.json) in a clear archive, and the
	// first blob of an encrypted one; materialize() and open() must both name the path.
	{
		struct damage
		{
			const char* name;
			bool encrypted;
			std::size_t offset;
			std::string_view path;
		};
		std::array<std::uint8_t, hb::hba::aead_key_size> key{};
		hb::hba::random_bytes(key);
		const damage cases[] = {{"zstd", false, 160, "sprites/icon"}, {"decrypt", true, 130, "data/config.json"}};
		bool named_ok = true;
		for (const damage& d : cases)
		{
			archive source = build_sample_archive();
			const key_span k = d.encrypted ? key_span(key) : key_span{};
			if (d.encrypted)
			{
				source.set_encryption(hb::hba::encryption_algo::aes_256_gcm);
			}
			source.save(temp, k);
			std::vector<std::uint8_t> bytes = read_file(temp);
			bytes[d.offset] ^= 0x5A;
			overwrite_file(temp, bytes);
			const auto names_it = [&](auto&& load)
			{
				try
				{
					load();
				}
				catch (const std::exception& error)
				{
					// zstd: the wording both toolkits share (HBA-0024); decrypt: "... for <path>".
					const std::string_view text = error.what();
					return d.encrypted ? text.ends_with(std::format(" for {}", d.path))
					                   : text.starts_with(std::format("entry '{}': zstd decode failed: ", d.path));
				}
				return false;
			};
			const archive mounted = archive::mount(temp, k);
			const bool read_named = names_it([&] { (void)mounted.materialize(d.path); });
			const bool open_named = names_it([&] { (void)archive::open(temp, k); });
			if (!read_named || !open_named)
			{
				std::cout << std::format("  {} failure does not name {} (materialize {}, open {})\n", d.name, d.path,
				                         read_named, open_named);
				named_ok = false;
			}
		}
		ok = ok && named_ok;
		std::cout << std::format("  zstd and decrypt failures name the entry: {}\n", named_ok ? "ok" : "FAIL");
	}

	// 15) a re-save copies the stored blob of every entry it does not have to encode again (spec
	// sect. 8, "Unchanged entries"; HBA-0036, HBA-0039): same flags, stored_size, nonce and bytes,
	// through edit() and through open(), so an entry stored raw on purpose stays raw. What must be
	// encoded again is: a moved encrypted entry (fresh nonce, compressed form kept), an entry whose
	// dictionary was removed, everything after recompress_all(), and every entry re-sealed when
	// encryption is turned on.
	{
		const fs::path base = scratch / "hba_selftest_copy.hba";
		std::error_code ec;
		constexpr std::uint16_t zstd = hb::hba::entry_flag_zstd;
		constexpr std::uint16_t dict = hb::hba::entry_flag_dict;
		constexpr std::uint16_t encrypted = hb::hba::entry_flag_encrypted;
		// Everything in `before` except the paths in `changed` is in `after`, blob for blob.
		const auto unchanged = [](const std::map<std::string, stored_blob>& before,
		                          const std::map<std::string, stored_blob>& after,
		                          std::initializer_list<std::string_view> changed)
		{
			for (const auto& [path, blob] : before)
			{
				if (std::ranges::find(changed, std::string_view(path)) != changed.end())
				{
					continue;
				}
				const auto it = after.find(path);
				if (it == after.end() || !(it->second == blob))
				{
					std::cout << std::format("  blob not copied as stored: {}\n", path);
					return false;
				}
			}
			return true;
		};
		const auto reads_back = [](const fs::path& file, const archive& expected, key_span k)
		{
			const archive got = archive::open(file, k);
			bool same = got.size() == expected.size();
			for (const entry* item : expected.entries())
			{
				const entry* round = got.find(item->path);
				same = same && round != nullptr && round->raw == expected.materialize(item->path);
			}
			return same;
		};

		// split_blob is compressible but stored raw on purpose; the samples are compressed.
		archive source = build_sample_archive();
		for (int i = 0; i < 6; ++i)
		{
			source.add(split_blob(i));
		}
		source.save(base, {});
		const auto first = stored_blobs(base);
		bool copy_ok = first.at("data/blob/001").flags == 0 && (first.at("sprites/icon").flags & zstd) != 0;

		for (const bool lazy : {true, false})
		{
			source.save(base, {});
			archive arc = lazy ? archive::edit(base, {}) : archive::open(base, {});
			copy_ok = copy_ok && arc.find("data/blob/001")->raw.empty() == lazy;
			(void)arc.remove("data/blob/000");
			arc.put(split_blob(2)); // same path, same content: still replaced, so encoded by its own flag
			arc.put(noise_blob(1));
			(void)arc.move("sprites/entities", "sprites/moved"); // clear archive: a move copies too
			arc.save(base, {});
			auto after = stored_blobs(base);
			copy_ok = copy_ok && after.count("data/blob/000") == 0 && after.count("data/noise/001") == 1 &&
			          after.count("sprites/moved/boar") == 1 && after.at("data/blob/001").flags == 0;
			after["sprites/entities/boar"] = after["sprites/moved/boar"];
			copy_ok = copy_ok && unchanged(first, after, {"data/blob/000"}) && reads_back(base, arc, {});
			arc.save(base, {}); // the same object again, from the files it still holds
			copy_ok = copy_ok && reads_back(base, arc, {});
		}
		std::cout << std::format("  re-save copies unchanged blobs, raw stays raw (edit and open): {}\n",
		                         copy_ok ? "ok" : "FAIL");

		// recompress_all: the explicit recompress compresses what was stored raw.
		source.save(base, {});
		archive recompressed = archive::edit(base, {});
		bool recompress_ok = recompressed.recompress_all() == source.size();
		recompressed.save(base, {});
		recompress_ok = recompress_ok && (stored_blobs(base).at("data/blob/001").flags & zstd) != 0 &&
		                stored_blobs(base).at("sound/music/town.ogg").flags == 0 && reads_back(base, source, {});

		// Dictionary removed: only the blobs compressed against it are encoded again.
		archive with_dict = source;
		for (int i = 0; i < 8; ++i)
		{
			entry e;
			e.path = std::format("sprites/pad/{}", i);
			e.raw.assign(2048, static_cast<std::uint8_t>(i * 17 + 3));
			with_dict.add(std::move(e));
		}
		bool dict_ok = with_dict.train_dictionary(default_dictionary_capacity) > 0;
		(void)with_dict.recompress_all(); // with_dict's entries are on disk since source's save (HBA-0046)
		with_dict.save(base, {});
		const auto dict_before = stored_blobs(base);
		archive without_dict = archive::edit(base, {});
		without_dict.set_dictionary({});
		without_dict.save(base, {});
		const auto dict_after = stored_blobs(base);
		for (const auto& [path, blob] : dict_before)
		{
			// (A tiny payload that only shrank with the dictionary is now stored raw.)
			const stored_blob& now = dict_after.at(path);
			dict_ok = dict_ok && (now.flags & dict) == 0 && ((blob.flags & dict) != 0 ? now.bytes != blob.bytes : now == blob);
		}
		dict_ok = dict_ok && (dict_before.at("sprites/icon").flags & dict) != 0 &&
		          (dict_after.at("sprites/icon").flags & zstd) != 0 && archive::open(base, {}).dictionary().empty() &&
		          reads_back(base, with_dict, {});
		std::cout << std::format("  recompress_all and a removed dictionary encode again, the rest is copied: {}\n",
		                         recompress_ok && dict_ok ? "ok" : "FAIL");

		// Encrypted: a move re-seals the moved entries under fresh nonces and copies the others. A
		// plain archive turned encrypted keeps each compressed form. A new key re-seals everything.
		std::array<std::uint8_t, hb::hba::aead_key_size> key{};
		hb::hba::random_bytes(key);
		std::array<std::uint8_t, hb::hba::aead_key_size> other_key{};
		hb::hba::random_bytes(other_key);
		archive secret = source;
		secret.set_encryption(hb::hba::encryption_algo::aes_256_gcm);
		secret.save(base, key);
		const auto sealed = stored_blobs(base);
		archive moved = archive::edit(base, key);
		bool seal_ok = moved.move("data/blob", "data/renamed") == 6;
		moved.save(base, key);
		const auto resealed = stored_blobs(base);
		seal_ok = seal_ok && unchanged(sealed, resealed,
		                               {"data/blob/000", "data/blob/001", "data/blob/002", "data/blob/003",
		                                "data/blob/004", "data/blob/005"});
		for (int i = 0; i < 6; ++i)
		{
			const stored_blob& was = sealed.at(std::format("data/blob/{:03}", i));
			const stored_blob& now = resealed.at(std::format("data/renamed/{:03}", i));
			seal_ok = seal_ok && now.flags == was.flags && now.stored_size == was.stored_size && now.nonce != was.nonce &&
			          now.bytes != was.bytes;
		}
		seal_ok = seal_ok && reads_back(base, moved, key);
		moved.save(base, other_key); // another key: every entry sealed again, same sizes
		const auto rekeyed = stored_blobs(base);
		for (const auto& [path, blob] : resealed)
		{
			seal_ok = seal_ok && rekeyed.at(path).flags == blob.flags && rekeyed.at(path).stored_size == blob.stored_size &&
			          rekeyed.at(path).nonce != blob.nonce;
		}
		seal_ok = seal_ok && reads_back(base, moved, other_key);

		source.save(base, {});
		archive turned_on = archive::edit(base, {});
		turned_on.set_encryption(hb::hba::encryption_algo::aes_256_gcm);
		turned_on.save(base, key);
		for (const auto& [path, blob] : stored_blobs(base))
		{
			seal_ok = seal_ok && blob.flags == (first.at(path).flags | encrypted) &&
			          blob.stored_size == first.at(path).stored_size + hb::hba::aead_tag_size;
		}
		seal_ok = seal_ok && reads_back(base, source, key);
		archive turned_off = archive::edit(base, key);
		turned_off.set_encryption(hb::hba::encryption_algo::none);
		turned_off.save(base, {});
		seal_ok = seal_ok && unchanged(first, stored_blobs(base), {}); // back to the very same blobs
		std::cout << std::format("  encrypted move, new key, encryption on and off re-seal without recompressing: {}\n",
		                         seal_ok ? "ok" : "FAIL");

		// A file system without a rename that replaces open files (forced by the test hook): the save
		// closes the archive's own handles on the files it replaces. An open()ed archive saves again
		// from memory; an edit()ed one says its files are gone.
		bool fallback_ok = true;
		{
			archive spanned_source;
			for (int i = 0; i < split_blob_count; ++i)
			{
				spanned_source.add(noise_blob(i));
			}
			const auto files = save_split_copy(spanned_source, base, 4ull * 1024 * 1024, {});
			set_test_env("HBA_TEST_NO_POSIX_RENAME", "1");
			try
			{
				archive lazy = archive::edit(base, {});
				(void)lazy.remove(noise_blob(0).path);
				lazy.save(base, {});
				fallback_ok = fallback_ok && files.size() >= 3 && reads_back(base, archive::open(base, {}), {}) &&
				              archive::open(base, {}).size() == spanned_source.size() - 1;
				// The save released its old handles and now reads the files it wrote (HBA-0046), so the
				// same edit()ed object saves again.
				lazy.save(base, {});
				fallback_ok = fallback_ok && reads_back(base, lazy, {});
				lazy = archive{}; // without a replacing rename, a file another object holds cannot be swapped
				{
					// A copy still on the released handles says so.
					archive stale = archive::edit(base, {});
					archive stale_copy = stale;
					(void)stale.remove(noise_blob(2).path);
					stale.save(base, {});
					bool refused = false;
					try
					{
						stale_copy.save(base, {});
					}
					catch (const std::exception& error)
					{
						refused = std::string_view(error.what()).find("no longer holds open") != std::string_view::npos;
					}
					fallback_ok = fallback_ok && refused;
				}
				archive full = archive::open(base, {});
				(void)full.remove(noise_blob(1).path);
				full.save(base, {});
				full.save(base, {});
				fallback_ok = fallback_ok && reads_back(base, full, {}) &&
				              archive::open(base, {}).size() == spanned_source.size() - 3;
			}
			catch (const std::exception& error)
			{
				std::cout << std::format("  fallback save failed: {}\n", error.what());
				fallback_ok = false;
			}
			set_test_env("HBA_TEST_NO_POSIX_RENAME", "");
			for (int v = 0; v < 16; ++v)
			{
				fs::remove(v == 0 ? base : fs::path(base) += std::format("p{}", v), ec);
			}
		}
		std::cout << std::format("  save over its own files without replace-while-open: {}\n", fallback_ok ? "ok" : "FAIL");

		ok = ok && copy_ok && recompress_ok && dict_ok && seal_ok && fallback_ok;
	}

	// 16) a save verifies every blob it copies and refuses on a corrupt one (spec sect. 8,
	// "Unchanged entries"; HBA-0036): add, remove of another entry, move, compact, split and an
	// explicit recompress all fail naming the corrupt entry, whether it is stored raw, compressed
	// or encrypted, with every file byte-identical afterwards and no .tmp left. Two corrupt entries
	// are both named, and removing or replacing both in one save makes the archive verify again.
	{
		const fs::path base = scratch / "hba_selftest_refuse.hba";
		std::error_code ec;
		const auto file_of = [&base](int v) { return v == 0 ? base : fs::path(base) += std::format("p{}", v); };
		const auto cleanup = [&]
		{
			for (int v = 0; v < 16; ++v)
			{
				fs::remove(file_of(v), ec);
				fs::remove(fs::path(file_of(v)) += ".tmp", ec);
			}
		};
		// The bytes of every file of the set, and of any .tmp next to one.
		const auto snapshot = [&]
		{
			std::map<std::string, std::vector<std::uint8_t>> files;
			for (int v = 0; v < 16; ++v)
			{
				for (const fs::path& file : {file_of(v), fs::path(file_of(v)) += ".tmp"})
				{
					if (fs::exists(file, ec))
					{
						files[path_text(file.filename())] = read_file(file);
					}
				}
			}
			return files;
		};
		const auto flip = [](const fs::path& file, std::size_t at)
		{
			std::vector<std::uint8_t> bytes = read_file(file);
			bytes[at] ^= 0x01;
			overwrite_file(file, bytes);
		};
		// Flips one byte in the middle of an entry's stored blob (single-file archive).
		const auto corrupt = [&](std::string_view entry_path)
		{
			const blob_span at = stored_span(base, entry_path);
			flip(base, static_cast<std::size_t>(at.offset + at.size / 2));
		};
		// The save in `mutate` is refused: its error names every path in `named` and none in
		// `not_named`, carries no finish-save hint, and leaves the set as it was, with no .tmp.
		const auto refused = [&](std::string_view what, key_span k, const std::function<void(archive&)>& mutate,
		                         std::initializer_list<std::string_view> named,
		                         std::initializer_list<std::string_view> not_named = {})
		{
			const auto before = snapshot();
			bool good = false;
			try
			{
				archive arc = archive::edit(base, k);
				mutate(arc);
			}
			catch (const std::runtime_error& error)
			{
				const std::string_view text = error.what();
				good = text.find("the save is refused") != std::string_view::npos &&
				       text.find("finish-save") == std::string_view::npos;
				for (const std::string_view path : named)
				{
					good = good && text.find(std::format("\n  {}: ", path)) != std::string_view::npos;
				}
				for (const std::string_view path : not_named)
				{
					good = good && text.find(std::format("\n  {}: ", path)) == std::string_view::npos;
				}
			}
			const auto after = snapshot();
			good = good && after == before &&
			       std::ranges::none_of(after, [](const auto& file) { return file.first.ends_with(".tmp"); });
			if (!good)
			{
				std::cout << std::format("  not refused cleanly: {}\n", what);
			}
			return good;
		};
		// The five mutating CLI commands as the library calls they make, plus the explicit recompress.
		const auto all_refused = [&](key_span k, std::initializer_list<std::string_view> named)
		{
			bool good = refused("add", k, [&](archive& arc) { arc.put(noise_blob(9)); arc.save(base, k); }, named);
			good = refused("remove", k, [&](archive& arc) { (void)arc.remove("data/blob/004"); arc.save(base, k); }, named) && good;
			good = refused("move", k, [&](archive& arc) { (void)arc.move("sound", "audio"); arc.save(base, k); }, named) && good;
			good = refused("move of the corrupt entries", k,
			               [&](archive& arc) { (void)arc.move("data", "moved"); (void)arc.move("sprites", "moved/sprites"); arc.save(base, k); },
			               named) && good; // named by the path they have on disk
			good = refused("compact", k, [&](archive& arc) { arc.save(base, k); }, named) && good;
			good = refused("split", k, [&](archive& arc) { (void)arc.save_split(base, 2ull * 1024 * 1024, k); }, named) && good;
			good = refused("split to one file", k, [&](archive& arc) { arc.set_part_size_bytes(0); arc.save(base, k); }, named) && good;
			good = refused("recompress", k, [&](archive& arc) { (void)arc.recompress_all(); arc.save(base, k); }, named) && good;
			return good;
		};

		// split_blob is stored raw; the samples' sprites are compressed.
		archive source = build_sample_archive();
		for (int i = 0; i < 6; ++i)
		{
			source.add(split_blob(i));
		}
		const std::vector<std::uint8_t> key(hb::hba::aead_key_size, 0x5C);
		constexpr std::string_view raw_victim = "data/blob/001";
		constexpr std::string_view zstd_victim = "sprites/icon";

		cleanup();
		source.save(base, {});
		bool shape_ok = stored_blobs(base).at(std::string(raw_victim)).flags == 0 &&
		                (stored_blobs(base).at(std::string(zstd_victim)).flags & hb::hba::entry_flag_zstd) != 0;
		corrupt(raw_victim);
		const bool raw_ok = all_refused({}, {raw_victim});

		source.save(base, {});
		corrupt(zstd_victim);
		const bool zstd_ok = all_refused({}, {zstd_victim});

		archive sealed = source;
		sealed.set_encryption(hb::hba::encryption_algo::aes_256_gcm);
		sealed.save(base, key);
		shape_ok = shape_ok && (stored_blobs(base).at(std::string(raw_victim)).flags & hb::hba::entry_flag_encrypted) != 0;
		corrupt(raw_victim);
		bool encrypted_ok = all_refused(key, {raw_victim});
		// Turning the encryption off re-seals every blob; the corrupt one is still named.
		encrypted_ok = refused("encryption off", key,
		                       [&](archive& arc) { arc.set_encryption(hb::hba::encryption_algo::none); arc.save(base, {}); },
		                       {raw_victim}) && encrypted_ok;
		std::cout << std::format("  a save refuses on a corrupt entry (raw, zstd, encrypted), nothing changed: {}\n",
		                         shape_ok && raw_ok && zstd_ok && encrypted_ok ? "ok" : "FAIL");

		// Two corrupt entries: both are named; removing only one still names the other; removing
		// both, or removing one and replacing the other, in one save gives an archive that verifies.
		bool both_ok = true;
		for (const bool encrypt : {false, true})
		{
			const key_span k = encrypt ? key_span(key) : key_span{};
			(encrypt ? sealed : source).save(base, k);
			corrupt(raw_victim);
			corrupt(zstd_victim);
			both_ok = all_refused(k, {raw_victim, zstd_victim}) && both_ok;
			// Turning encryption on (or off) re-seals every blob, and names both as well.
			both_ok = refused("encryption changed", k,
			                  [&](archive& arc)
			                  {
				                  arc.set_encryption(encrypt ? hb::hba::encryption_algo::none : hb::hba::encryption_algo::aes_256_gcm);
				                  arc.save(base, encrypt ? key_span{} : key_span(key));
			                  },
			                  {raw_victim, zstd_victim}) && both_ok;
			both_ok = refused("remove of one of two", k,
			                  [&](archive& arc) { (void)arc.remove(raw_victim); arc.save(base, k); }, {zstd_victim},
			                  {raw_victim}) && both_ok;
			const auto damaged = snapshot();
			try
			{
				{
					archive arc = archive::edit(base, k);
					both_ok = arc.remove(raw_victim) && arc.remove(zstd_victim) && both_ok;
					arc.save(base, k);
					const archive healed = archive::open(base, k); // open() verifies every entry
					both_ok = both_ok && healed.size() == source.size() - 2 && !healed.contains(raw_victim) &&
					          healed.find("data/blob/002")->raw == split_blob(2).raw;
				}
				overwrite_file(base, damaged.at(path_text(base.filename()))); // damaged again (nothing holds it now)
				archive replacing = archive::edit(base, k);
				(void)replacing.remove(zstd_victim);
				replacing.put(split_blob(1));
				replacing.save(base, k);
				const archive replaced = archive::open(base, k);
				both_ok = both_ok && replaced.size() == source.size() - 1 &&
				          replaced.find(raw_victim)->raw == split_blob(1).raw;
			}
			catch (const std::exception& error)
			{
				std::cout << std::format("  healing save failed: {}\n", error.what());
				both_ok = false;
			}
			both_ok = both_ok && !fs::exists(fs::path(base) += ".tmp", ec);
		}
		std::cout << std::format("  two corrupt entries are both named; removing or replacing both saves and verifies: {}\n",
		                         both_ok ? "ok" : "FAIL");

		// A spanned set with a corrupt blob in a sidecar: refused, every file of the set unchanged.
		cleanup();
		archive spanned_source;
		for (int i = 0; i < split_blob_count; ++i)
		{
			spanned_source.add(noise_blob(i));
		}
		const auto files = spanned_source.save_split(base, 4ull * 1024 * 1024, {});
		bool spanned_ok = files.size() >= 3;
		if (spanned_ok)
		{
			flip(files[1], 100); // inside the first blob of sidecar 1
			std::string victim;
			const archive mounted = archive::mount(base, {});
			for (const entry* item : mounted.entries())
			{
				try
				{
					(void)mounted.materialize(item->path);
				}
				catch (const std::exception&)
				{
					victim = item->path;
				}
			}
			spanned_ok = !victim.empty() &&
			             refused("remove from a spanned set", {},
			                     [&](archive& arc) { (void)arc.remove(noise_blob(0).path); arc.save(base, {}); }, {victim}) &&
			             refused("split of a spanned set", {},
			                     [&](archive& arc) { (void)arc.save_split(base, 8ull * 1024 * 1024, {}); }, {victim});
			archive arc = archive::edit(base, {});
			(void)arc.remove(victim);
			arc.save(base, {});
			spanned_ok = spanned_ok && archive::open(base, {}).size() == spanned_source.size() - 1;
		}
		std::cout << std::format("  a spanned set with a corrupt sidecar blob is refused, then saved without it: {}\n",
		                         spanned_ok ? "ok" : "FAIL");

		// The check runs once per save for an edit()ed archive and not at all for an open()ed one,
		// whose blobs open() already verified.
		const auto verify_runs = [&](bool lazy)
		{
			archive arc = lazy ? archive::edit(base, {}) : archive::open(base, {});
			hb::hba::set_phase_timing(true);
			arc.save(base, {});
			std::uint64_t runs = 0;
			for (const hb::hba::phase_time& phase : hb::hba::phase_times())
			{
				if (phase.name == "verify")
				{
					runs = phase.calls;
				}
			}
			hb::hba::set_phase_timing(false);
			return runs;
		};
		const bool once_ok = verify_runs(true) == 1 && verify_runs(false) == 0;
		std::cout << std::format("  an edit()ed save checks its copies once, an open()ed one not again: {}\n",
		                         once_ok ? "ok" : "FAIL");
		cleanup();

		ok = ok && shape_ok && raw_ok && zstd_ok && encrypted_ok && both_ok && spanned_ok && once_ok;
	}

	// 17) verify_key (HBA-0054): the right key passes on open, edit and mount; a wrong key with no
	// dictionary is accepted by mount and edit but refused by verify_key with wrong_key_error; a
	// wrong key with an encrypted dictionary is already refused at open; an unencrypted archive
	// returns at once; one tampered entry among several does not read as a wrong key, and still
	// fails its own read; in a spanned set the probes read the smallest blobs from a sidecar; a
	// zero-length entry authenticates only under the right key; and a probe that fails other than
	// by its tag is reported as that entry's read error.
	{
		const fs::path base = scratch / "hba_selftest_key.hba";
		std::error_code ec;
		const auto file_of = [&base](int v) { return v == 0 ? base : fs::path(base) += std::format("p{}", v); };
		const auto cleanup = [&]
		{
			for (int v = 0; v < 16; ++v)
			{
				fs::remove(file_of(v), ec);
			}
		};
		const auto flip = [](const fs::path& file, std::uint64_t at)
		{
			std::vector<std::uint8_t> bytes = read_file(file);
			bytes[static_cast<std::size_t>(at)] ^= 0x01;
			overwrite_file(file, bytes);
		};
		// 0 = returns, 1 = wrong_key_error naming the archive, 2 = any other error.
		const auto outcome = [&](const std::function<void()>& call)
		{
			try
			{
				call();
				return 0;
			}
			catch (const hb::hba::wrong_key_error& error)
			{
				const std::string_view text = error.what();
				return text.find("wrong key for") != std::string_view::npos &&
				               text.find(path_text(base.filename())) != std::string_view::npos
				           ? 1
				           : 2;
			}
			catch (const std::exception&)
			{
				return 2;
			}
		};
		const std::vector<std::uint8_t> key(hb::hba::aead_key_size, 0x3A);
		std::vector<std::uint8_t> wrong = key;
		wrong[31] ^= 0x80;
		const auto small_entry = [](int i)
		{
			entry e;
			e.path = std::format("zz/small/{}", i);
			e.raw.assign(64, static_cast<std::uint8_t>(0x40 + i));
			e.compress = false; // stored_size = 64 + 16 (tag): the smallest blobs, and predictable
			return e;
		};

		cleanup();
		archive sealed = build_sample_archive();
		for (int i = 0; i < 4; ++i)
		{
			sealed.add(split_blob(i));
		}
		sealed.set_encryption(hb::hba::encryption_algo::aes_256_gcm);
		sealed.save(base, key);

		// Right key: open, edit and mount all pass.
		const bool right_ok = outcome([&] { archive::open(base, key).verify_key(); }) == 0 &&
		                      outcome([&] { archive::edit(base, key).verify_key(); }) == 0 &&
		                      outcome([&] { archive::mount(base, key).verify_key(); }) == 0;
		std::cout << std::format("  verify_key passes the right key (open, edit, mount): {}\n", right_ok ? "ok" : "FAIL");

		// Wrong key, no dictionary: mount and edit accept it, verify_key refuses it; open() fails
		// at its first entry as before.
		const bool wrong_ok = outcome([&] { (void)archive::mount(base, wrong); }) == 0 &&
		                      outcome([&] { archive::mount(base, wrong).verify_key(); }) == 1 &&
		                      outcome([&] { archive::edit(base, wrong).verify_key(); }) == 1 &&
		                      outcome([&] { (void)archive::open(base, wrong); }) == 2;
		std::cout << std::format("  a wrong key with no dictionary throws wrong_key_error: {}\n", wrong_ok ? "ok" : "FAIL");

		// One tampered entry among several (the smallest one, so it is probed first), right key:
		// verify_key returns, the entry still fails its read, and the others read.
		std::string smallest;
		{
			const archive mounted = archive::mount(base, key);
			std::uint64_t least = ~0ull;
			for (const entry* item : mounted.entries())
			{
				if (item->stored_size < least)
				{
					least = item->stored_size;
					smallest = item->path;
				}
			}
		}
		const blob_span victim = stored_span(base, smallest);
		flip(base, victim.offset + victim.size / 2);
		bool tamper_ok = false;
		{
			const archive mounted = archive::mount(base, key);
			tamper_ok = outcome([&] { mounted.verify_key(); }) == 0 &&
			            outcome([&] { (void)mounted.materialize(smallest); }) == 2 &&
			            mounted.materialize("data/blob/002") == split_blob(2).raw;
		}
		std::cout << std::format("  one tampered entry ({}) is not a wrong key and still fails its read: {}\n", smallest,
		                         tamper_ok ? "ok" : "FAIL");

		// Encrypted dictionary: a wrong key is refused at open, edit and mount (the dictionary's
		// tag); with the right key verify_key returns without probing.
		archive dict_archive = sealed;
		for (int i = 0; i < 8; ++i)
		{
			entry e;
			e.path = std::format("sprites/pad/{}", i);
			e.raw.assign(2048, static_cast<std::uint8_t>(i * 17 + 3));
			dict_archive.add(std::move(e));
		}
		const bool trained = dict_archive.train_dictionary(default_dictionary_capacity) > 0;
		dict_archive.save(base, key);
		// The dictionary's failed tag is a wrong_key_error naming the archive (HBA-0061).
		const bool dict_ok = trained && outcome([&] { (void)archive::open(base, wrong); }) == 1 &&
		                     outcome([&] { (void)archive::edit(base, wrong); }) == 1 &&
		                     outcome([&] { (void)archive::mount(base, wrong); }) == 1 &&
		                     outcome([&] { archive::mount(base, key).verify_key(); }) == 0;
		std::cout << std::format("  a wrong key with an encrypted dictionary is refused at open: {}\n",
		                         dict_ok ? "ok" : "FAIL");

		// Unencrypted: returns at once, with no key or any key.
		build_sample_archive().save(base, {});
		const bool clear_ok = outcome([&] { archive::mount(base, {}).verify_key(); }) == 0 &&
		                      outcome([&] { archive::mount(base, wrong).verify_key(); }) == 0 &&
		                      outcome([&] { archive().verify_key(); }) == 0;
		std::cout << std::format("  an unencrypted archive returns at once: {}\n", clear_ok ? "ok" : "FAIL");

		// Spanned: the three smallest blobs are written last, so they sit at the end of the last
		// sidecar (80 bytes each, 16-aligned, no padding). A wrong key is refused, the right key
		// passes on mount and open; with two of the three tampered the third still passes, and with
		// all three tampered they read as a wrong key (AES-GCM cannot tell the two apart), which
		// shows the probes are exactly those three, read from the sidecar.
		cleanup();
		archive spanned_source;
		for (int i = 0; i < split_blob_count; ++i)
		{
			spanned_source.add(noise_blob(i));
		}
		for (int i = 0; i < 3; ++i)
		{
			spanned_source.add(small_entry(i));
		}
		spanned_source.set_encryption(hb::hba::encryption_algo::aes_256_gcm);
		const auto files = spanned_source.save_split(base, 4ull * 1024 * 1024, key);
		bool spanned_ok = files.size() >= 3;
		if (spanned_ok)
		{
			spanned_ok = outcome([&] { archive::mount(base, wrong).verify_key(); }) == 1 &&
			             outcome([&] { archive::edit(base, wrong).verify_key(); }) == 1 &&
			             outcome([&] { archive::mount(base, key).verify_key(); }) == 0 &&
			             outcome([&] { archive::open(base, key).verify_key(); }) == 0;
			const fs::path& last = files.back();
			const std::uint64_t end = fs::file_size(last);
			flip(last, end - 240 + 40); // zz/small/0
			flip(last, end - 160 + 40); // zz/small/1
			spanned_ok = spanned_ok && outcome([&] { archive::mount(base, key).verify_key(); }) == 0;
			flip(last, end - 80 + 40); // zz/small/2
			{
				const archive mounted = archive::mount(base, key);
				spanned_ok = spanned_ok && outcome([&] { mounted.verify_key(); }) == 1 &&
				             outcome([&] { (void)mounted.materialize("zz/small/2"); }) == 2 &&
				             mounted.materialize(noise_blob(0).path) == noise_blob(0).raw;
			}
		}
		std::cout << std::format("  a spanned encrypted set: wrong key refused, probes read the sidecar: {}\n",
		                         spanned_ok ? "ok" : "FAIL");

		// A zero-length encrypted entry is authenticated too: its blob is the tag alone, and CNG
		// skipped the tag check for it when handed a null buffer, so any key passed it.
		cleanup();
		archive empty_only;
		entry empty_entry;
		empty_entry.path = "data/empty.bin";
		empty_only.add(empty_entry);
		empty_only.add(small_entry(0));
		empty_only.set_encryption(hb::hba::encryption_algo::aes_256_gcm);
		empty_only.save(base, key);
		const bool empty_ok = outcome([&] { archive::mount(base, key).verify_key(); }) == 0 &&
		                      outcome([&] { archive::mount(base, wrong).verify_key(); }) == 1 &&
		                      outcome([&] { (void)archive::mount(base, wrong).materialize("data/empty.bin"); }) == 2 &&
		                      archive::open(base, key).find("data/empty.bin")->raw.empty();
		std::cout << std::format("  a zero-length encrypted entry does not authenticate under a wrong key: {}\n",
		                         empty_ok ? "ok" : "FAIL");

		// A probe that fails for a reason other than the tag (here a blob shorter than a tag: the
		// record's stored_size patched to 8, the trailer hash recomputed) is that entry's read
		// error, with the right key or a wrong one, never wrong_key_error.
		// Compressed, so a short stored_size passes the open-time record check (a blob without zstd
		// must be raw_size + tag long, spec sect. 10) and only the probe meets it.
		archive one_entry;
		entry squeezable = small_entry(0);
		squeezable.compress = true;
		one_entry.add(squeezable);
		one_entry.set_encryption(hb::hba::encryption_algo::aes_256_gcm);
		save_copy(one_entry, base, key);
		bool short_ok = false;
		{
			std::vector<std::uint8_t> bytes = read_file(base);
			const auto get = [&bytes](std::size_t at, std::size_t width)
			{
				std::uint64_t value = 0;
				for (std::size_t i = width; i-- > 0;)
				{
					value = (value << 8) | bytes[at + i];
				}
				return value;
			};
			const std::size_t record = static_cast<std::size_t>(get(96, 8)); // the only index record
			for (std::size_t i = 0; i < 8; ++i)
			{
				bytes[record + 32 + i] = static_cast<std::uint8_t>(i == 0 ? 8 : 0); // stored_size = 8
			}
			const std::size_t footer = bytes.size() - hb::hba::footer_size;
			const std::size_t trailer = static_cast<std::size_t>(get(footer, 8));
			const hb::hba::content_digest digest =
				hb::hba::hash_content(std::span<const std::uint8_t>(bytes.data() + trailer, footer - trailer));
			std::copy(digest.begin(), digest.end(), bytes.begin() + static_cast<std::ptrdiff_t>(footer + 8));
			overwrite_file(base, bytes);
			const auto read_error = [&](key_span k)
			{
				try
				{
					archive::mount(base, k).verify_key();
					return false;
				}
				catch (const hb::hba::wrong_key_error&)
				{
					return false;
				}
				catch (const std::exception& error)
				{
					return std::string_view(error.what()).find("key check could not read 'zz/small/0'") !=
					       std::string_view::npos;
				}
			};
			short_ok = read_error(key) && read_error(wrong);
		}
		std::cout << std::format("  a probe that fails other than by its tag is a read error, not a wrong key: {}\n",
		                         short_ok ? "ok" : "FAIL");
		cleanup();

		ok = ok && right_ok && wrong_ok && tamper_ok && dict_ok && clear_ok && spanned_ok && empty_ok && short_ok;
	}

	// 18) header and record validation at open (spec sect. 10; HBA-0018, HBA-0021). Header fields
	// (not under the trailer hash): an unsupported encryption_algo or kdf_algo, an undefined
	// header_flags bit. Records (trailer resealed so only the record check stands in the way): a path
	// slice past the path blob, a meta slice past the meta region or a non-zero meta_offset with
	// meta_size 0, an undefined entry flag, a non-zero reserved field, an encrypted record in a clear
	// archive, and an encrypted record whose header has any_entry_encrypted clear. open() and mount()
	// both refuse each with "corrupt archive: "; an empty encrypted archive (header bit1, no
	// encrypted record) is valid.
	{
		save_copy(build_sample_archive(), temp, {});
		const std::vector<std::uint8_t> intact = read_file(temp);
		const std::uint64_t meta_region = get_le(intact, 72, 8);
		const std::uint64_t path_blob = get_le(intact, 88, 8);
		struct damage
		{
			const char* name;
			std::function<void(std::vector<std::uint8_t>&)> apply;
			bool reseal;
			const char* expect;
		};
		const std::vector<damage> cases = {
			{"encryption_algo 2", [](auto& b) { put_le(b, 24, 4, 2); }, false, "corrupt archive: unsupported encryption_algo 2"},
			{"encryption_algo 7", [](auto& b) { put_le(b, 24, 4, 7); }, false, "corrupt archive: unsupported encryption_algo 7"},
			{"kdf_algo 1", [](auto& b) { put_le(b, 28, 4, 1); }, false, "corrupt archive: unsupported kdf_algo 1"},
			{"header_flags bit 2", [](auto& b) { b[6] |= 0x04; }, false, "corrupt archive: "},
			{"header_flags bit 15", [](auto& b) { b[7] |= 0x80; }, false, "corrupt archive: "},
			{"path slice past the path blob", [&](auto& b) { put_le(b, record_at(b, 3) + 48, 4, path_blob - 2); }, true,
			 "corrupt archive: "},
			{"meta_offset with meta_size 0", [&](auto& b) { put_le(b, record_at(b, 0) + 58, 4, 4); }, true,
			 "corrupt archive: "},
			{"meta slice past the meta region", [&](auto& b) { put_le(b, record_at(b, 1) + 62, 4, meta_region + 1); }, true,
			 "corrupt archive: "},
			{"entry_flags bit 4", [&](auto& b) { b[record_at(b, 0) + 56] |= 0x10; }, true, "corrupt archive: "},
			{"reserved", [&](auto& b) { b[record_at(b, 2) + 78] = 1; }, true, "corrupt archive: "},
			{"encrypted record, encryption_algo 0", [&](auto& b) { b[record_at(b, 0) + 56] |= 0x02; }, true,
			 "corrupt archive: "},
			// sound/music/town.ogg is stored raw: its stored_size must equal its raw_size.
			{"raw blob stored_size != raw_size",
			 [&](auto& b) { put_le(b, record_at(b, 3) + 32, 8, get_le(b, record_at(b, 3) + 40, 8) + 1); }, true,
			 "corrupt archive: "},
		};
		bool valid_ok = true;
		const auto refused_with = [&](const char* expect, auto&& load)
		{
			try
			{
				load();
			}
			catch (const std::exception& error)
			{
				return std::string_view(error.what()).starts_with(expect);
			}
			return false;
		};
		for (const damage& d : cases)
		{
			std::vector<std::uint8_t> bytes = intact;
			d.apply(bytes);
			if (d.reseal)
			{
				reseal_trailer(bytes);
			}
			overwrite_file(temp, bytes);
			const bool open_refused = refused_with(d.expect, [&] { (void)archive::open(temp, {}); });
			const bool mount_refused = refused_with(d.expect, [&] { (void)archive::mount(temp, {}); });
			if (!open_refused || !mount_refused)
			{
				std::cout << std::format("  {} not refused (open {}, mount {})\n", d.name, open_refused, mount_refused);
				valid_ok = false;
			}
		}

		// Encrypted: header bit1 cleared over encrypted records is refused; an empty encrypted
		// archive, which has bit1 and no encrypted record, opens.
		const std::vector<std::uint8_t> key(hb::hba::aead_key_size, 0x21);
		archive sealed = build_sample_archive();
		sealed.set_encryption(hb::hba::encryption_algo::aes_256_gcm);
		save_copy(sealed, temp, key);
		std::vector<std::uint8_t> bytes = read_file(temp);
		bytes[6] &= static_cast<std::uint8_t>(~0x02);
		overwrite_file(temp, bytes);
		valid_ok = refused_with("corrupt archive: ", [&] { (void)archive::mount(temp, key); }) && valid_ok;
		archive empty_sealed;
		empty_sealed.set_encryption(hb::hba::encryption_algo::aes_256_gcm);
		save_copy(empty_sealed, temp, key);
		valid_ok = valid_ok && (read_file(temp)[6] & 0x02) != 0 && archive::open(temp, key).empty();
		ok = ok && valid_ok;
		std::cout << std::format("  header and record validation at open (corrupt archive: ...): {}\n",
		                         valid_ok ? "ok" : "FAIL");
	}

	// 19) zstd frames (spec sect. 10; HBA-0031): a hand-made frame that declares no content size (a
	// raw block of 300 bytes) is accepted and decoded into exactly raw_size bytes; with raw_size 299
	// or 301 it is rejected, named as "entry '<path>': zstd decode failed: ". A frame that declares
	// a size other than raw_size is rejected before decoding (the codec, directly).
	{
		std::vector<std::uint8_t> payload(300);
		for (std::size_t i = 0; i < payload.size(); ++i)
		{
			payload[i] = static_cast<std::uint8_t>(i * 7 + 1);
		}
		std::vector<std::uint8_t> frame = {0x28, 0xB5, 0x2F, 0xFD, // magic
		                                   0x00,                   // descriptor: no content size, no checksum
		                                   0x38};                  // window: 2^17
		const std::uint32_t block = (300u << 3) | 1u;              // last block, raw, 300 bytes
		frame.push_back(static_cast<std::uint8_t>(block & 0xFF));
		frame.push_back(static_cast<std::uint8_t>((block >> 8) & 0xFF));
		frame.push_back(static_cast<std::uint8_t>((block >> 16) & 0xFF));
		frame.insert(frame.end(), payload.begin(), payload.end());

		bool frame_ok = hb::hba::zstd_decompress(frame, 300) == payload;
		const std::vector<std::uint8_t> declared = hb::hba::zstd_compress(payload, 3);
		try
		{
			(void)hb::hba::zstd_decompress(declared, 299);
			frame_ok = false;
		}
		catch (const std::exception& error)
		{
			frame_ok = frame_ok && std::string_view(error.what()).find("declared content size 300 != raw_size 299") !=
			                           std::string_view::npos;
		}

		// The same frame as an archive entry: stored raw (its bytes are the frame), then its record
		// patched to say zstd with raw_size and content_hash of the payload.
		archive holder;
		entry e;
		e.path = "data/frame";
		e.raw = frame;
		e.compress = false;
		holder.add(e);
		save_copy(holder, temp, {});
		const std::vector<std::uint8_t> intact = read_file(temp);
		const hb::hba::content_digest payload_hash = hb::hba::hash_content(payload);
		for (const std::uint64_t raw_size : {300ull, 299ull, 301ull})
		{
			std::vector<std::uint8_t> bytes = intact;
			const std::size_t record = record_at(bytes, 0);
			std::copy(payload_hash.begin(), payload_hash.end(), bytes.begin() + static_cast<std::ptrdiff_t>(record));
			put_le(bytes, record + 40, 8, raw_size);
			put_le(bytes, record + 56, 2, hb::hba::entry_flag_zstd);
			reseal_trailer(bytes);
			overwrite_file(temp, bytes);
			if (raw_size == 300)
			{
				frame_ok = frame_ok && archive::open(temp, {}).find("data/frame")->raw == payload;
				continue;
			}
			try
			{
				(void)archive::open(temp, {});
				frame_ok = false;
			}
			catch (const std::exception& error)
			{
				frame_ok = frame_ok && std::string_view(error.what()).starts_with("entry 'data/frame': zstd decode failed: ");
			}
		}
		ok = ok && frame_ok;
		std::cout << std::format("  zstd frame without a declared size: exact raw_size accepted, else rejected: {}\n",
		                         frame_ok ? "ok" : "FAIL");
	}

	// 20) a spanned set whose parts table records part_size_bytes 0 (spec sect. 8; HBA-0042) reads
	// normally, but save() refuses before writing, with every file unchanged, until the caller asks
	// for a single file or a cap; save_split is explicit.
	{
		const fs::path base = scratch / "hba_selftest_cap0.hba";
		const auto part_of = [&](int k) { return fs::path(base) += std::format("p{}", k); };
		archive source;
		for (int i = 0; i < split_blob_count; ++i)
		{
			source.add(split_blob(i));
		}
		const auto files = save_split_copy(source, base, 4ull * 1024 * 1024, {});
		std::vector<std::uint8_t> primary = read_file(base);
		const std::size_t footer_at = primary.size() - hb::hba::footer_size;
		const std::size_t parts_at = footer_at - static_cast<std::size_t>(get_le(primary, footer_at + 24, 4));
		put_le(primary, parts_at + 4, 4, 0);
		reseal_trailer(primary);
		overwrite_file(base, primary);
		const auto snapshot = [&]
		{
			std::vector<std::vector<std::uint8_t>> out;
			for (const fs::path& file : files)
			{
				out.push_back(read_file(file));
			}
			return out;
		};
		const auto before = snapshot();
		bool cap_ok = files.size() >= 3;
		{
			const archive loaded = archive::open(base, {});
			cap_ok = cap_ok && loaded.spanned() && loaded.part_size_bytes() == 0 && loaded.cap_unrecorded() &&
			         loaded.size() == source.size();
		}
		try
		{
			archive arc = archive::edit(base, {});
			(void)arc.remove(split_blob(0).path);
			arc.save(base, {});
			cap_ok = false;
		}
		catch (const std::exception& error)
		{
			cap_ok = cap_ok && std::string_view(error.what()).find("the set records no cap (part_size_bytes 0); give an "
			                                                       "explicit cap or ask for a single file") !=
			                       std::string_view::npos;
		}
		std::error_code ec;
		cap_ok = cap_ok && snapshot() == before && !fs::exists(fs::path(base) += ".tmp", ec);
		{
			archive capped = archive::edit(base, {});
			(void)capped.save_split(base, 4ull * 1024 * 1024, {}); // explicit cap: written, and recorded
		}
		cap_ok = cap_ok && archive::open(base, {}).part_size_bytes() == 4ull * 1024 * 1024;
		overwrite_file(base, primary); // the cap-0 primary again: same sidecars
		{
			archive single = archive::edit(base, {});
			single.set_part_size_bytes(0); // explicit single file
			single.save(base, {});
		}
		cap_ok = cap_ok && !archive::open(base, {}).spanned() && !fs::exists(part_of(1), ec);
		for (int v = 0; v < 16; ++v)
		{
			fs::remove(v == 0 ? base : part_of(v), ec);
		}
		ok = ok && cap_ok;
		std::cout << std::format("  a set recording cap 0 reads, and save() refuses until a shape is chosen: {}\n",
		                         cap_ok ? "ok" : "FAIL");
	}

	// 21) unchanged entries, the three cases of HBA-0046 (spec sect. 8): (1) a changed compress
	// choice encodes just that entry again, the rest is copied; (2) a re-seal (move, new key) of a
	// blob that fails authentication refuses the save naming the entry, nothing changed; (3) after a
	// successful save the instance reads from the files it wrote, also when created in memory, so its
	// second save copies (an encrypted blob keeps its nonce, nothing is compressed).
	{
		const fs::path base = scratch / "hba_selftest_unchanged.hba";
		std::error_code ec;
		archive source = build_sample_archive();
		source.add(split_blob(1));
		save_copy(source, base, {});
		const auto first = stored_blobs(base);
		bool choice_ok = (first.at("sprites/icon").flags & hb::hba::entry_flag_zstd) != 0;
		{
			archive arc = archive::edit(base, {});
			choice_ok = choice_ok && arc.set_compress("sprites/icon", false) && !arc.set_compress("no/such", false);
			arc.save(base, {});
			const auto after = stored_blobs(base);
			choice_ok = choice_ok && after.at("sprites/icon").flags == 0 &&
			            after.at("sprites/icon").stored_size == source.find("sprites/icon")->raw.size();
			for (const auto& [path, blob] : first)
			{
				choice_ok = choice_ok && (path == "sprites/icon" || after.at(path) == blob);
			}
			// The same object, which now reads the raw blob it wrote: the choice back on compresses it
			// again. (A fresh load starts every non-audio entry at compress = true, so there setting
			// true is no change and the raw blob is copied.)
			(void)arc.set_compress("sprites/icon", true);
			arc.save(base, {});
		}
		choice_ok = choice_ok && stored_blobs(base).at("sprites/icon") == first.at("sprites/icon") &&
		            archive::open(base, {}).find("sprites/icon")->raw == source.find("sprites/icon")->raw;
		std::cout << std::format("  a changed compress choice encodes that entry again, the rest is copied: {}\n",
		                         choice_ok ? "ok" : "FAIL");

		// (2) Re-seal of a corrupt encrypted blob: a move of it, and a save under another key.
		const std::vector<std::uint8_t> key(hb::hba::aead_key_size, 0x44);
		const std::vector<std::uint8_t> other(hb::hba::aead_key_size, 0x45);
		archive sealed = source;
		sealed.set_encryption(hb::hba::encryption_algo::aes_256_gcm);
		save_copy(sealed, base, key);
		{
			std::vector<std::uint8_t> bytes = read_file(base);
			const blob_span at = stored_span(base, "data/blob/001");
			bytes[static_cast<std::size_t>(at.offset + at.size / 2)] ^= 0x01;
			overwrite_file(base, bytes);
		}
		const std::vector<std::uint8_t> damaged = read_file(base);
		const auto reseal_refused = [&](const std::function<void(archive&)>& mutate)
		{
			try
			{
				archive arc = archive::edit(base, key);
				mutate(arc);
				return false;
			}
			catch (const std::exception& error)
			{
				return std::string_view(error.what()).find("\n  data/blob/001: ") != std::string_view::npos &&
				       read_file(base) == damaged && !fs::exists(fs::path(base) += ".tmp", ec);
			}
		};
		const bool reseal_ok = reseal_refused([&](archive& arc) { (void)arc.move("data/blob", "data/moved"); arc.save(base, key); }) &&
		                       reseal_refused([&](archive& arc) { arc.save(base, other); });
		std::cout << std::format("  a re-seal of a blob that fails authentication refuses the save: {}\n",
		                         reseal_ok ? "ok" : "FAIL");

		// (3) Created in memory, saved twice: the second save copies everything.
		archive fresh = build_sample_archive();
		fresh.set_encryption(hb::hba::encryption_algo::aes_256_gcm);
		const auto first_save = phases_of([&] { fresh.save(base, key); });
		const auto sealed_once = stored_blobs(base);
		const auto second_save = phases_of([&] { fresh.save(base, key); });
		bool adopt_ok = first_save.at("compress").calls > 0 && second_save.at("compress").calls == 0 &&
		                second_save.at("encrypt").calls == 0 && stored_blobs(base) == sealed_once &&
		                fresh.volumes().size() == 1 && fresh.find("sprites/icon")->raw == build_sample_archive().find("sprites/icon")->raw;
		// An open()ed archive saved elsewhere reads from the new file afterwards.
		const fs::path elsewhere = scratch / "hba_selftest_unchanged_copy.hba";
		{
			archive opened = archive::open(base, key);
			opened.save(elsewhere, key);
			adopt_ok = adopt_ok && fs::equivalent(opened.volumes().front().path, elsewhere) &&
			           stored_blobs(elsewhere) == sealed_once;
		}
		fs::remove(elsewhere, ec);
		fresh = archive{};
		fs::remove(base, ec);
		std::cout << std::format("  after a save the archive reads the files it wrote (in memory too): {}\n",
		                         adopt_ok ? "ok" : "FAIL");
		ok = ok && choice_ok && reseal_ok && adopt_ok;
	}

	// 22) standing ".tmp" files (spec sect. 8; HBA-0051). Saving over the archive's own set with a
	// ".tmp" next to a file it writes: the current set is verified first, and when it verifies the
	// save goes on and replaces the ".tmp". When it does not (here an entry this save removes is
	// corrupt), the save is refused listing the failure and the ".tmp", nothing changed. Saving
	// another archive to that path, or over a sidecar's ".tmp", is refused before anything is written.
	{
		const fs::path base = scratch / "hba_selftest_standing.hba";
		const fs::path base_tmp = fs::path(base) += ".tmp";
		std::error_code ec;
		const std::vector<std::uint8_t> junk{'j', 'u', 'n', 'k'};
		archive source = build_sample_archive();
		source.add(split_blob(1));
		save_copy(source, base, {});
		write_file(base_tmp, junk);
		bool standing_ok = true;
		{
			archive arc = archive::edit(base, {});
			(void)arc.remove("data/config.json");
			arc.save(base, {});
			standing_ok = !fs::exists(base_tmp, ec) && archive::open(base, {}).size() == source.size() - 1;
		}

		// Own set, current set does not verify.
		save_copy(source, base, {});
		{
			std::vector<std::uint8_t> bytes = read_file(base);
			const blob_span at = stored_span(base, "data/blob/001");
			bytes[static_cast<std::size_t>(at.offset + at.size / 2)] ^= 0x01;
			overwrite_file(base, bytes);
		}
		write_file(base_tmp, junk);
		const std::vector<std::uint8_t> damaged = read_file(base);
		const std::string listed = std::format("interrupted save files present: {}; run finish-save", path_text(base_tmp));
		try
		{
			archive arc = archive::edit(base, {});
			(void)arc.remove("data/blob/001"); // not copied, so only the current-set verify meets it
			arc.save(base, {});
			standing_ok = false;
		}
		catch (const std::exception& error)
		{
			const std::string_view text = error.what();
			const std::size_t failure = text.find("\n  data/blob/001: ");
			standing_ok = standing_ok && failure != std::string_view::npos && text.find(listed) > failure &&
			              text.find(listed) != std::string_view::npos;
		}
		standing_ok = standing_ok && read_file(base) == damaged && read_file(base_tmp) == junk;

		// Another set: refused at once, nothing written.
		fs::remove(base_tmp, ec);
		save_copy(source, base, {});
		write_file(base_tmp, junk);
		const std::vector<std::uint8_t> intact = read_file(base);
		const auto refused_other = [&](const std::function<void()>& call, const std::string& expect)
		{
			try
			{
				call();
				return false;
			}
			catch (const std::exception& error)
			{
				return std::string_view(error.what()).find(expect) != std::string_view::npos;
			}
		};
		archive other = build_sample_archive();
		standing_ok = standing_ok && refused_other([&] { other.save(base, {}); }, listed) &&
		              read_file(base) == intact && read_file(base_tmp) == junk;
		fs::remove(base_tmp, ec);

		// A sidecar's ".tmp": a spanned save of another archive is refused.
		archive spanned;
		for (int i = 0; i < split_blob_count; ++i)
		{
			spanned.add(split_blob(i));
		}
		const auto files = save_split_copy(spanned, base, 4ull * 1024 * 1024, {});
		const fs::path side_tmp = fs::path(files[1]) += ".tmp";
		write_file(side_tmp, junk);
		archive other_spanned = spanned;
		other_spanned.put(split_blob(split_blob_count));
		standing_ok = standing_ok && files.size() >= 3 &&
		              refused_other([&] { (void)other_spanned.save_split(base, 4ull * 1024 * 1024, {}); },
		                            std::format("interrupted save files present: {}; run finish-save", path_text(side_tmp))) &&
		              read_file(side_tmp) == junk;
		fs::remove(side_tmp, ec);

		// A sidecar ".tmp" past the new count (the sweep would remove it) counts too: another set is
		// refused; the own set, once it verifies, saves and the sweep removes it.
		const fs::path past_tmp = fs::path(base) += std::format("p{}.tmp", files.size());
		write_file(past_tmp, junk);
		standing_ok = standing_ok &&
		              refused_other([&] { (void)other_spanned.save_split(base, 4ull * 1024 * 1024, {}); },
		                            std::format("interrupted save files present: {}; run finish-save", path_text(past_tmp))) &&
		              read_file(past_tmp) == junk;
		{
			archive own = archive::edit(base, {});
			(void)own.save_split(base, 4ull * 1024 * 1024, {});
		}
		standing_ok = standing_ok && !fs::exists(past_tmp, ec);

		// The check runs first: with a corrupt entry the save would copy, the refusal still names the
		// ".tmp" (after the verify failure), not only the copy check's list.
		std::string past_listed;
		{
			std::vector<std::uint8_t> bytes = read_file(files[1]);
			bytes[100] ^= 0x01; // inside the first blob of sidecar 1
			overwrite_file(files[1], bytes);
			write_file(past_tmp, junk);
			past_listed = std::format("interrupted save files present: {}; run finish-save", path_text(past_tmp));
			try
			{
				archive own = archive::edit(base, {});
				(void)own.save_split(base, 4ull * 1024 * 1024, {});
				standing_ok = false;
			}
			catch (const std::exception& error)
			{
				const std::string_view text = error.what();
				standing_ok = standing_ok && text.find("the current set does not verify") != std::string_view::npos &&
				              text.find(past_listed) != std::string_view::npos && read_file(past_tmp) == junk;
			}
		}
		for (int v = 0; v < 16; ++v)
		{
			const fs::path file = v == 0 ? base : fs::path(base) += std::format("p{}", v);
			fs::remove(file, ec);
			fs::remove(fs::path(file) += ".tmp", ec);
		}
		ok = ok && standing_ok;
		std::cout << std::format("  standing .tmp: verified own set saves over them, otherwise refused: {}\n",
		                         standing_ok ? "ok" : "FAIL");
	}

	// 23) shared blobs (spec sect. 4; HBA-0052): two records hand-pointed at one stored blob both
	// read and verify; a re-save (edit and open, a compact and a move) keeps one copy that both
	// records point at, and the save's check decodes that blob once.
	{
		const fs::path base = scratch / "hba_selftest_shared.hba";
		std::error_code ec;
		archive source;
		entry one = split_blob(3);
		one.path = "shared/one";
		entry two = split_blob(3);
		two.path = "shared/two";
		source.add(one);
		source.add(two);
		source.add(split_blob(4));
		save_copy(source, base, {});
		std::vector<std::uint8_t> bytes = read_file(base);
		put_le(bytes, record_at(bytes, 1) + 24, 8, get_le(bytes, record_at(bytes, 0) + 24, 8));
		reseal_trailer(bytes);
		overwrite_file(base, bytes);
		const std::uint64_t dedup_size = bytes.size();
		const auto shares = [&](std::string_view a, std::string_view b)
		{
			return stored_span(base, a).offset == stored_span(base, b).offset;
		};
		bool shared_ok = shares("shared/one", "shared/two");
		{
			const archive opened = archive::open(base, {});
			shared_ok = shared_ok && opened.find("shared/two")->raw == split_blob(3).raw;
		}
		const std::uint64_t blob = split_blob(3).raw.size();
		for (const bool lazy : {true, false})
		{
			archive arc = lazy ? archive::edit(base, {}) : archive::open(base, {});
			const auto phases = phases_of([&] { arc.save(base, {}); });
			shared_ok = shared_ok && shares("shared/one", "shared/two") &&
			            fs::file_size(base) < dedup_size - blob + 64 && // the dead copy is gone, one copy kept
			            (!lazy || phases.at("verify").bytes == blob + split_blob(4).raw.size());
		}
		{
			archive arc = archive::edit(base, {});
			(void)arc.move("shared", "kept");
			arc.save(base, {});
		}
		shared_ok = shared_ok && shares("kept/one", "kept/two") && archive::open(base, {}).find("kept/two")->raw == split_blob(3).raw;
		fs::remove(base, ec);
		ok = ok && shared_ok;
		std::cout << std::format("  shared blobs stay shared through re-save, move and compact, checked once: {}\n",
		                         shared_ok ? "ok" : "FAIL");
	}

	// 24) open() of a spanned set while it is re-saved (HBA-0034): one thread alternates two saves of
	// different sizes (so sidecars come and go) while another opens the set; open() holds the
	// volumes and retries a set that changed under it, so every open must succeed and read exactly
	// one of the two sets.
	{
		const fs::path base = scratch / "hba_selftest_concurrent.hba";
		std::error_code ec;
		archive big;
		for (int i = 0; i < split_blob_count; ++i)
		{
			big.add(split_blob(i));
		}
		archive small;
		for (int i = 0; i < split_blob_count / 2; ++i)
		{
			entry changed = split_blob(i);
			changed.raw.front() ^= 0xFF;
			small.add(std::move(changed));
		}
		(void)big.save_split(base, 2ull * 1024 * 1024, {});
		std::atomic<bool> saving{true};
		std::atomic<int> save_failures{0};
		std::thread saver([&]
		{
			for (int round = 0; round < 12; ++round)
			{
				try
				{
					(void)(round % 2 == 0 ? small : big).save_split(base, 2ull * 1024 * 1024, {});
				}
				catch (const std::exception&)
				{
					++save_failures;
				}
			}
			saving = false;
		});
		int opens = 0;
		int bad = 0;
		std::string first_error;
		while (saving || opens < 3)
		{
			try
			{
				const archive got = archive::open(base, {});
				const bool is_big = got.size() == big.size() && got.find(split_blob(0).path)->raw == split_blob(0).raw;
				const bool is_small = got.size() == small.size() && got.find(split_blob(0).path)->raw != split_blob(0).raw;
				bad += (is_big || is_small) ? 0 : 1;
			}
			catch (const std::exception& error)
			{
				if (first_error.empty())
				{
					first_error = error.what();
				}
				++bad;
			}
			++opens;
		}
		saver.join();
		const bool concurrent_ok = bad == 0 && save_failures == 0 && opens >= 3;
		if (!concurrent_ok)
		{
			std::cout << std::format("  concurrent: {} of {} opens failed, {} saves failed: {}\n", bad, opens,
			                         save_failures.load(), first_error);
		}
		big = archive{};
		small = archive{};
		for (int v = 0; v < 16; ++v)
		{
			fs::remove(v == 0 ? base : fs::path(base) += std::format("p{}", v), ec);
		}
		ok = ok && concurrent_ok;
		std::cout << std::format("  open() of a spanned set during re-saves reads one whole set ({} opens): {}\n", opens,
		                         concurrent_ok ? "ok" : "FAIL");
	}

	// 25) the compression level (HBA-0024, HBA-0045): outside zstd's range it is refused; inside it,
	// a recompress at level 1 and at the maximum gives different blobs that both read back.
	{
		bool level_ok = false;
		archive arc = build_sample_archive();
		try
		{
			arc.set_compression_level(hb::hba::zstd_max_level() + 1);
		}
		catch (const std::invalid_argument&)
		{
			level_ok = true;
		}
		entry text;
		text.path = "data/text";
		for (int i = 0; i < 4000; ++i)
		{
			const std::string word = std::format("w{} ", (i * 37) % 501);
			text.raw.insert(text.raw.end(), word.begin(), word.end());
		}
		arc.add(text);
		arc.set_compression_level(1);
		arc.save(temp, {});
		const std::uint64_t fast = stored_blobs(temp).at("data/text").stored_size;
		arc.set_compression_level(hb::hba::zstd_max_level());
		(void)arc.recompress_all();
		arc.save(temp, {});
		const std::uint64_t best = stored_blobs(temp).at("data/text").stored_size;
		level_ok = level_ok && best < fast && archive::open(temp, {}).find("data/text")->raw == text.raw;
		ok = ok && level_ok;
		std::cout << std::format("  compression level range-checked and applied ({} -> {} bytes): {}\n", fast, best,
		                         level_ok ? "ok" : "FAIL");
	}

	// 26) the smallest workable part size (HBA-0062): min_part_size_bytes() is the header, the whole
	// trailer, the largest parts table, the footer and one aligned data slot. One byte less is
	// refused before anything is written, naming the minimum; the minimum itself saves a set that
	// reads back (and spans, since the primary has room for at most one small blob).
	{
		const fs::path base = scratch / "hba_selftest_minpart.hba";
		std::error_code ec;
		archive source;
		for (int i = 0; i < 6; ++i)
		{
			source.add(split_blob(i));
		}
		const std::uint64_t minimum = source.min_part_size_bytes();
		bool min_ok = minimum > hb::hba::header_size + hb::hba::footer_size && minimum < 64 * 1024;
		try
		{
			(void)save_split_copy(source, base, minimum - 1, {});
			min_ok = false;
		}
		catch (const std::exception& error)
		{
			min_ok = min_ok && std::string_view(error.what()).find(std::format(
			                       "part size {} is too small; the smallest workable cap is {} bytes", minimum - 1,
			                       minimum)) != std::string_view::npos &&
			         !fs::exists(base, ec) && !fs::exists(fs::path(base) += ".tmp", ec);
		}
		const auto files = save_split_copy(source, base, minimum, {});
		const archive loaded = archive::open(base, {});
		min_ok = min_ok && files.size() >= 6 && loaded.size() == source.size() &&
		         loaded.find("data/blob/005")->raw == split_blob(5).raw;
		// The directory grows past the recorded cap: save() refuses and points at split.
		try
		{
			archive grown = archive::edit(base, {});
			grown.put(split_blob(6));
			grown.save(base, {});
			min_ok = false;
		}
		catch (const std::exception& error)
		{
			min_ok = min_ok && std::string_view(error.what()).ends_with(
			                       "bytes; run split with a larger --part-size");
		}
		for (const fs::path& file : files)
		{
			fs::remove(file, ec);
		}
		ok = ok && min_ok;
		std::cout << std::format("  part size below the minimum ({} bytes) refused, the minimum works: {}\n", minimum,
		                         min_ok ? "ok" : "FAIL");
	}

	// 27) a standing sidecar ".tmp" past a gap in the numbering (review of HBA-0051): with p1, p2
	// and a planted p4.tmp (no p3), another archive's save is refused naming p4.tmp, and the own set's
	// split into more sidecars runs the current-set verify first (here it fails on an entry the save
	// removes), so p4.tmp is never overwritten unchecked.
	{
		const fs::path base = scratch / "hba_selftest_gap.hba";
		std::error_code ec;
		const auto part_of = [&](int k) { return fs::path(base) += std::format("p{}", k); };
		archive source;
		for (int i = 0; i < 8; ++i)
		{
			entry e = noise_blob(i);
			e.raw.resize(300000, 0x5A);
			e.compress = false;
			source.add(std::move(e));
		}
		const auto files = save_split_copy(source, base, 1000000, {});
		const fs::path gap_tmp = fs::path(part_of(4)) += ".tmp";
		const std::vector<std::uint8_t> junk{'j', 'u', 'n', 'k'};
		write_file(gap_tmp, junk);
		bool gap_ok = files.size() == 3 && !fs::exists(part_of(3), ec);
		const std::string listed = std::format("interrupted save files present: {}; run finish-save", path_text(gap_tmp));
		const auto refused = [&](const std::function<void()>& call)
		{
			try
			{
				call();
				return false;
			}
			catch (const std::exception& error)
			{
				return std::string_view(error.what()).find(listed) != std::string_view::npos;
			}
		};
		archive other = source;
		gap_ok = gap_ok && refused([&] { (void)other.save_split(base, 700000, {}); }) && read_file(gap_tmp) == junk;
		{
			// Damage the last entry (in p2) and remove it in the same save: only the verify meets it.
			std::vector<std::uint8_t> bytes = read_file(files[2]);
			bytes[bytes.size() - 1000] ^= 0x01;
			overwrite_file(files[2], bytes);
		}
		gap_ok = gap_ok && refused([&]
		{
			archive own = archive::edit(base, {});
			(void)own.remove(noise_blob(7).path);
			(void)own.save_split(base, 700000, {});
		}) && read_file(gap_tmp) == junk;
		for (int v = 0; v < 8; ++v)
		{
			fs::remove(v == 0 ? base : part_of(v), ec);
			fs::remove(fs::path(v == 0 ? base : part_of(v)) += ".tmp", ec);
		}
		ok = ok && gap_ok;
		std::cout << std::format("  a sidecar .tmp past a numbering gap is checked before the save: {}\n",
		                         gap_ok ? "ok" : "FAIL");
	}

	// 27b) the standing files are listed in sidecar-number order: ".tmp", p2.tmp, p10.tmp (not p10 first).
	{
		const fs::path base = scratch / "hba_selftest_order.hba";
		std::error_code ec;
		const auto tmp_of = [&](const char* suffix) { return fs::path(base) += suffix; };
		const std::vector<std::uint8_t> junk{'j', 'u', 'n', 'k'};
		const std::string names[] = {".tmp", "p2.tmp", "p10.tmp"};
		for (const std::string& name : names)
		{
			write_file(tmp_of(name.c_str()), junk);
		}
		const std::string listed = std::format("interrupted save files present: {}, {}, {}; run finish-save",
		                                       path_text(tmp_of(".tmp")), path_text(tmp_of("p2.tmp")),
		                                       path_text(tmp_of("p10.tmp")));
		bool order_ok = false;
		try
		{
			archive other;
			other.add(noise_blob(0));
			other.save(base, {});
		}
		catch (const std::exception& error)
		{
			order_ok = std::string_view(error.what()).find(listed) != std::string_view::npos;
		}
		for (const std::string& name : names)
		{
			fs::remove(tmp_of(name.c_str()), ec);
		}
		fs::remove(base, ec);
		ok = ok && order_ok;
		std::cout << std::format("  standing .tmp files are listed by sidecar number (p2 before p10): {}\n",
		                         order_ok ? "ok" : "FAIL");
	}

	// 28) a shared blob in a sidecar stays shared (review of HBA-0052): z/two is hand-pointed at the
	// first blob of the last sidecar (offset 0 in that file, like the first blob of every sidecar);
	// a re-save of the spanned set keeps both records on one copy.
	{
		const fs::path base = scratch / "hba_selftest_shared_spanned.hba";
		std::error_code ec;
		archive source;
		for (int i = 0; i < split_blob_count; ++i)
		{
			source.add(split_blob(i));
		}
		entry two = split_blob(0);
		two.path = "z/two";
		source.add(two);
		const auto files = save_split_copy(source, base, 4ull * 1024 * 1024, {});
		std::vector<std::uint8_t> primary = read_file(base);
		const std::size_t footer_at = primary.size() - hb::hba::footer_size;
		const std::uint64_t trailer_at = get_le(primary, footer_at, 8);
		const std::size_t parts_at = footer_at - static_cast<std::size_t>(get_le(primary, footer_at + 24, 4));
		const std::size_t sidecars = static_cast<std::size_t>(get_le(primary, parts_at + 2, 2));
		std::uint64_t last_start = trailer_at; // logical start of the last sidecar
		for (std::size_t k = 0; k + 1 < sidecars; ++k)
		{
			last_start += get_le(primary, parts_at + 8 + k * 8, 8);
		}
		const std::size_t count = static_cast<std::size_t>(get_le(primary, 120, 4));
		std::size_t first_of_last = count;
		for (std::size_t i = 0; i < count; ++i)
		{
			if (get_le(primary, record_at(primary, i) + 24, 8) == last_start)
			{
				first_of_last = i;
			}
		}
		bool spanned_shared_ok = sidecars >= 2 && first_of_last < count - 1;
		if (spanned_shared_ok)
		{
			// z/two (the last record) takes over that entry's blob: offset, sizes, flags and hash.
			const std::size_t from = record_at(primary, first_of_last);
			const std::size_t to = record_at(primary, count - 1);
			std::copy(primary.begin() + static_cast<std::ptrdiff_t>(from),
			          primary.begin() + static_cast<std::ptrdiff_t>(from + 16), primary.begin() + static_cast<std::ptrdiff_t>(to));
			for (const std::size_t field : {24u, 32u, 40u})
			{
				put_le(primary, to + field, 8, get_le(primary, from + field, 8));
			}
			put_le(primary, to + 56, 2, get_le(primary, from + 56, 2));
			reseal_trailer(primary);
			overwrite_file(base, primary);
			const std::vector<std::uint8_t> expected = archive::open(base, {}).find("z/two")->raw;
			{
				archive arc = archive::edit(base, {});
				arc.save(base, {});
			}
			const std::vector<std::uint8_t> after = read_file(base);
			std::uint64_t z_two = 0;
			std::uint64_t owner = 1;
			const std::string owner_path = std::format("data/blob/{:03}", first_of_last);
			for (std::size_t i = 0; i < count; ++i)
			{
				const std::size_t record = record_at(after, i);
				const std::size_t path_at = static_cast<std::size_t>(get_le(after, 80, 8) + get_le(after, record + 48, 4));
				const std::string name(after.begin() + static_cast<std::ptrdiff_t>(path_at),
				                       after.begin() + static_cast<std::ptrdiff_t>(path_at + get_le(after, record + 52, 2)));
				if (name == "z/two")
				{
					z_two = get_le(after, record + 24, 8);
				}
				if (name == owner_path)
				{
					owner = get_le(after, record + 24, 8);
				}
			}
			spanned_shared_ok = z_two == owner && archive::open(base, {}).find("z/two")->raw == expected;
		}
		for (int v = 0; v < 16; ++v)
		{
			fs::remove(v == 0 ? base : fs::path(base) += std::format("p{}", v), ec);
		}
		ok = ok && spanned_shared_ok;
		std::cout << std::format("  a shared blob in a sidecar stays shared through a re-save: {}\n",
		                         spanned_shared_ok ? "ok" : "FAIL");
	}

	// 29) volumes respect the cap including the alignment padding (review, spec sect. 11): ten raw
	// 1000-byte blobs at part size 3016 give no file larger than 3016 bytes.
	{
		const fs::path base = scratch / "hba_selftest_padding.hba";
		std::error_code ec;
		archive source;
		for (int i = 0; i < 10; ++i)
		{
			entry e = noise_blob(i);
			e.raw.resize(1000);
			e.compress = false;
			source.add(std::move(e));
		}
		const auto files = save_split_copy(source, base, 3016, {});
		bool padding_ok = files.size() >= 3 && archive::open(base, {}).size() == source.size();
		for (const fs::path& file : files)
		{
			padding_ok = padding_ok && fs::file_size(file) <= 3016;
		}
		for (const fs::path& file : files)
		{
			fs::remove(file, ec);
		}
		ok = ok && padding_ok;
		std::cout << std::format("  no volume exceeds the cap through alignment padding ({} files): {}\n", files.size(),
		                         padding_ok ? "ok" : "FAIL");
	}

	// 30) names outside the console code page (re-review of HBA-0051): a file named in another script
	// beside the archive, and an archive so named, save, split, re-save and read back normally; the
	// standing-.tmp scan compares wide names. A ".TMP" of a sidecar in other case still counts.
	{
		const fs::path folder = scratch / L"names";
		fs::create_directories(folder);
		std::error_code ec;
		write_file(folder / L"\u4E2D\u6587.txt", std::vector<std::uint8_t>{'x'});
		archive source;
		for (int i = 0; i < split_blob_count; ++i)
		{
			source.add(split_blob(i));
		}
		bool names_ok = true;
		for (const fs::path& base : {folder / L"plain.hba", folder / L"\u6863\u6848.hba"})
		{
			try
			{
				save_copy(source, base, {});
				const auto files = save_split_copy(source, base, 4ull * 1024 * 1024, {});
				{
					archive arc = archive::edit(base, {});
					(void)arc.remove(split_blob(0).path);
					arc.save(base, {});
				}
				names_ok = names_ok && files.size() >= 3 && archive::open(base, {}).size() == source.size() - 1;
				// A sidecar ".tmp" in other case is found by the wide, case-blind scan.
				fs::path upper = base;
				upper += L"p9.TMP";
				write_file(upper, std::vector<std::uint8_t>{'j'});
				archive other = source;
				try
				{
					(void)other.save_split(base, 4ull * 1024 * 1024, {});
					names_ok = false;
				}
				catch (const std::exception& error)
				{
					names_ok = names_ok && std::string_view(error.what()).find("interrupted save files present") !=
					                           std::string_view::npos;
				}
				fs::remove(upper, ec);
			}
			catch (const std::exception& error)
			{
				std::cout << std::format("  save of {} failed: {}\n", path_text(base.filename()), error.what());
				names_ok = false;
			}
			for (int v = 0; v < 16; ++v)
			{
				fs::path file = base;
				if (v > 0)
				{
					file += std::format(L"p{}", v);
				}
				fs::remove(file, ec);
			}
		}
		fs::remove(folder / L"\u4E2D\u6587.txt", ec);
		ok = ok && names_ok;
		std::cout << std::format("  a non-code-page file beside it and a non-code-page archive name save and split: {}\n",
		                         names_ok ? "ok" : "FAIL");
	}

	// 31) entry paths (spec sect. 6 and 10; HBA-0065). add and move refuse an invalid path. Five
	// escaping paths, hand-written into an archive's path blob (add refuses them) with the trailer
	// resealed: "../x", "..\x", "a/../../x", a non-ASCII "<e-acute>/../../x" and "C:/x"; open() and
	// mount() reject each as corrupt, and extract-all writes nothing anywhere. A deep valid path and
	// a non-ASCII one add, save, open and extract into the output folder.
	{
		const fs::path folder = scratch / "paths";
		const fs::path out = folder / "out";
		fs::create_directories(folder);
		const fs::path base = folder / "paths.hba";
		std::error_code ec;
		bool paths_ok = true;
		const auto refuses = [](const std::function<void()>& call, std::string_view expect)
		{
			try
			{
				call();
				return false;
			}
			catch (const std::exception& error)
			{
				return std::string_view(error.what()).find(expect) != std::string_view::npos;
			}
		};
		archive writer;
		for (const std::string_view bad : {"../x", "a\\b", "a//b", "/a", "a/", ".", "a/./b", "C:/x", "a\x01" "b", "\xC3"})
		{
			entry e;
			e.path = std::string(bad);
			paths_ok = refuses([&] { writer.add(e); }, "invalid entry path") && paths_ok;
			paths_ok = refuses([&] { writer.put(e); }, "invalid entry path") && paths_ok;
		}
		// Segments ending in '.' or ' ', and reserved device names (alone or before an extension).
		for (const std::string_view bad : {"a./x", "a /x", "CON", "a/aux.txt", "nul.bin", "com1", "x/LpT9.log", "Prn",
		                                   "COM\xC2\xB9", "lpt\xC2\xB3.txt", "a/Com\xC2\xB2", "CON .txt", "nul .x", "LPT3 .a", "x/com1  .log"})
		{
			entry e;
			e.path = std::string(bad);
			paths_ok = refuses([&] { writer.add(e); }, "invalid entry path") && paths_ok;
		}
		for (const std::string_view fine : {"a.b/x", "console/x", "com10", "auxiliary.txt", "x/.hidden", "lpt0",
		                                    "com\xC2\xB4", "lpt\xC2\xB9x", "CONx .txt", "a .b"})
		{
			paths_ok = paths_ok && hb::hba::invalid_path_reason(fine).empty();
		}
		{
			entry e;
			e.path = "ok/one";
			writer.add(e);
			paths_ok = refuses([&] { (void)writer.move("ok", ".."); }, "invalid entry path") && writer.contains("ok/one") &&
			           paths_ok;
		}

		// The five escapes, plus one name of each extended rule (a trailing dot, a device name).
		const std::vector<std::string> escapes = {"../x", "..\\x", "a/../../x", "\xC3\xA9/../../x", "C:/x", "a./x", "a/aux.txt"};
		for (const std::string& bad : escapes)
		{
			archive holder;
			entry e;
			e.path = std::string(bad.size(), 'q'); // a valid stand-in of the same length
			e.raw = {'e', 's', 'c'};
			holder.add(e);
			save_copy(holder, base, {});
			std::vector<std::uint8_t> bytes = read_file(base);
			const std::size_t path_at = static_cast<std::size_t>(get_le(bytes, 80, 8)); // the only path
			std::copy(bad.begin(), bad.end(), bytes.begin() + static_cast<std::ptrdiff_t>(path_at));
			reseal_trailer(bytes);
			overwrite_file(base, bytes);
			const bool open_refused = refuses([&] { (void)archive::open(base, {}); }, "corrupt archive: invalid entry path");
			const bool mount_refused = refuses([&] { (void)archive::mount(base, {}); }, "corrupt archive: invalid entry path");
			const bool extract_refused = refuses([&] { (void)cmd_extract_all(base, out, {}); }, "invalid entry path");
			if (!open_refused || !mount_refused || !extract_refused)
			{
				std::cout << std::format("  escape '{}' not refused (open {}, mount {}, extract-all {})\n",
				                         hb::hba::printable_path(bad), open_refused, mount_refused, extract_refused);
				paths_ok = false;
			}
		}
		paths_ok = paths_ok && !fs::exists(out, ec) && !fs::exists(folder / "x", ec) && !fs::exists(scratch / "x", ec);

		// Valid: deep, and non-ASCII (UTF-8), extracted under the output folder.
		archive good;
		entry deep;
		deep.path = "a/b/c/d/e/f/g/h/deep.bin";
		deep.raw = {1, 2, 3};
		good.add(deep);
		entry wide;
		wide.path = "\xE6\xA1\xA3/\xE6\xA1\x88.bin";
		wide.raw = {4, 5};
		good.add(wide);
		save_copy(good, base, {});
		paths_ok = paths_ok && archive::open(base, {}).find(wide.path)->raw == wide.raw && cmd_extract_all(base, out, {}) == 0 &&
		           read_file(out / "a/b/c/d/e/f/g/h/deep.bin") == deep.raw &&
		           read_file(out / utf8_path(wide.path)) == wide.raw;
		fs::remove(out / "a/b/c/d/e/f/g/h/deep.bin", ec);
		fs::remove(out / utf8_path(wide.path), ec);
		for (const char* dir : {"a/b/c/d/e/f/g/h", "a/b/c/d/e/f/g", "a/b/c/d/e/f", "a/b/c/d/e", "a/b/c/d", "a/b/c", "a/b", "a"})
		{
			fs::remove(out / dir, ec);
		}
		fs::remove(out / utf8_path("\xE6\xA1\xA3"), ec);

		// A relative output folder that does not exist yet (made absolute before the long form).
		const fs::path relative_out = fs::relative(folder / "rel_out");
		const fs::path rel_file = folder / "rel_out" / utf8_path(wide.path);
		paths_ok = paths_ok && relative_out.is_relative() && cmd_extract_all(base, relative_out, {}) == 0 &&
		           read_file(folder / "rel_out" / "a/b/c/d/e/f/g/h/deep.bin") == deep.raw && read_file(rel_file) == wide.raw;
		fs::remove(folder / "rel_out" / "a/b/c/d/e/f/g/h/deep.bin", ec);
		fs::remove(rel_file, ec);
		for (const char* dir : {"a/b/c/d/e/f/g/h", "a/b/c/d/e/f/g", "a/b/c/d/e/f", "a/b/c/d/e", "a/b/c/d", "a/b/c", "a/b", "a"})
		{
			fs::remove(folder / "rel_out" / dir, ec);
		}
		fs::remove(rel_file.parent_path(), ec);
		fs::remove(folder / "rel_out", ec);

		// A junction already inside the output folder (out\link -> elsewhere): extract-all does not
		// follow it, refuses in its pre-pass, and writes nothing on either side.
		const fs::path elsewhere = folder / "elsewhere";
		fs::create_directories(elsewhere);
		const fs::path link = out / "link";
#ifdef _WIN32
		const std::wstring mklink = std::format(LR"(mklink /J "{}" "{}" >nul)", link.native(), elsewhere.native());
		bool junction_ok = _wsystem(mklink.c_str()) == 0 && fs::exists(link, ec);
#else
		fs::create_directory_symlink(elsewhere, link, ec); // POSIX has no junction: a symbolic link
		bool junction_ok = !ec && fs::exists(link, ec);
#endif
		if (junction_ok)
		{
			archive through;
			entry escaped;
			escaped.path = "link/escaped.txt";
			escaped.raw = {'x'};
			through.add(escaped);
			entry first;
			first.path = "aaa/first.txt"; // sorted first: still not written, the check is a pre-pass
			first.raw = {'y'};
			through.add(first);
			save_copy(through, base, {});
			junction_ok = refuses([&] { (void)cmd_extract_all(base, out, {}); }, "through a link below the output folder") &&
			              !fs::exists(elsewhere / "escaped.txt", ec) && !fs::exists(out / "aaa", ec);
		}
		fs::remove(link, ec); // the junction itself, not its target
		fs::remove(elsewhere, ec);
		if (!junction_ok)
		{
			std::cout << "  junction escape not refused\n";
		}
		paths_ok = paths_ok && junction_ok;

		// An output path past MAX_PATH (260) is written through the extended-length form.
		std::string long_path;
		for (int i = 0; i < 6; ++i)
		{
			long_path += std::format("{}segment_{:02}_abcdefghijklmnopqrstuvwxyz0123456789", i == 0 ? "" : "/", i);
		}
		long_path += "/long.bin";
		archive deep_archive;
		entry long_entry;
		long_entry.path = long_path;
		long_entry.raw = {7, 7, 7};
		deep_archive.add(long_entry);
		save_copy(deep_archive, base, {});
		const fs::path long_target = fs::weakly_canonical(out) / utf8_path(long_path);
		bool long_ok = long_target.native().size() > 260;
		try
		{
			long_ok = long_ok && cmd_extract_all(base, out, {}) == 0 && read_file(extended_path(long_target)) == long_entry.raw;
		}
		catch (const std::exception& error)
		{
			std::cout << std::format("  long output path failed: {}\n", error.what());
			long_ok = false;
		}
		for (fs::path level = long_target; level != fs::weakly_canonical(out); level = level.parent_path())
		{
			fs::remove(extended_path(level), ec);
		}
		paths_ok = paths_ok && long_ok;

		fs::remove(out, ec);
		fs::remove(base, ec);
		ok = ok && paths_ok;
		std::cout << std::format("  invalid entry paths refused on add/move, at open and by extract-all: {}\n",
		                         paths_ok ? "ok" : "FAIL");
	}

	// 32) a save's temp is always a file it created (spec sect. 8; review of HBA-0071): a file
	// already standing at a temp name (another writer's temp) is neither written into, truncated nor
	// deleted by write_durable. Two writers saving the same path at once (unsupported: spec sect. 8,
	// "One writer at a time") may leave the set unreadable, but a set that opens is one of theirs.
	{
		const fs::path base = scratch / "hba_selftest_excl.hba";
		std::error_code ec;
		bool excl_ok = true;
		const fs::path taken = hb::hba::detail::temp_path_for(base);
		const std::vector<std::uint8_t> theirs{'o', 't', 'h', 'e', 'r', ' ', 'w', 'r', 'i', 't', 'e', 'r'};
		write_file(taken, theirs);
		const std::vector<std::uint8_t> mine(4096, 0x5A);
		const hb::hba::detail::file_segment segment{0, mine.size(), mine};
		try
		{
			hb::hba::detail::write_durable(taken, std::span(&segment, 1), mine.size());
			excl_ok = false;
		}
		catch (const std::exception&)
		{
		}
		excl_ok = excl_ok && fs::exists(taken, ec) && read_file(taken) == theirs;
		fs::remove(taken, ec);

		archive first;
		archive second;
		for (int i = 0; i < 6; ++i)
		{
			first.add(split_blob(i));
			entry changed = split_blob(i);
			changed.raw.front() ^= 0xFF;
			second.add(std::move(changed));
		}
		std::atomic<int> saved{0};
		const auto writer = [&](const archive& source)
		{
			for (int round = 0; round < 12; ++round)
			{
				try
				{
					save_copy(source, base, {});
					++saved;
				}
				catch (const std::exception&)
				{
					// refused (the other's temp stands) or lost a race: the final file is still whole
				}
			}
		};
		{
			std::thread a(writer, std::cref(first));
			std::thread b(writer, std::cref(second));
			a.join();
			b.join();
		}
		const auto same = [](const archive& got, const archive& expected)
		{
			bool equal = got.size() == expected.size();
			for (const entry* item : expected.entries())
			{
				equal = equal && got.find(item->path) != nullptr && got.find(item->path)->raw == item->raw;
			}
			return equal;
		};
		try
		{
			const archive final_set = archive::open(base, {});
			excl_ok = excl_ok && saved.load() > 0 && (same(final_set, first) || same(final_set, second));
		}
		catch (const std::exception&)
		{
			// Concurrent saves of one set are unsupported (spec sect. 8, "One writer at a time"): the
			// set may be left unreadable. A read error is allowed; wrong bytes are not.
			excl_ok = excl_ok && saved.load() > 0;
		}
		fs::remove(base, ec);
		fs::remove(taken, ec);
		ok = ok && excl_ok;
		std::cout << std::format("  a standing temp is never written or removed; concurrent saves leave one whole set: {}\n",
		                         excl_ok ? "ok" : "FAIL");
	}

	// 33) whiteouts and the mount stack (spec sect. 5, 10 and 13; HBA-0072). A whiteout is listed but
	// has no content, open() and verify accept it, extract-all skips it; version_minor is 1 exactly
	// while a whiteout is held. In a stack the top-most layer with a path decides: an entry serves
	// it, a whiteout hides it (over nothing, in the bottom layer, under a real entry above it), and
	// removing or inserting a layer keeps the order. A spanned layer reads like any other. open()
	// rejects type 5 and every malformed whiteout record. The CLI's whiteout and stack output.
	{
		const fs::path base = scratch / "hba_selftest_stack_base.hba";
		const fs::path patch = scratch / "hba_selftest_stack_patch.hba";
		const fs::path mod = scratch / "hba_selftest_stack_mod.hba";
		std::error_code ec;
		bool stack_ok = true;
		const auto fail = [&](std::string_view what)
		{
			std::cout << std::format("  stack: {}\n", what);
			stack_ok = false;
		};
		const auto bytes_of = [](std::string_view text) { return std::vector<std::uint8_t>(text.begin(), text.end()); };
		const auto data_entry = [&](std::string path, std::string_view text)
		{
			entry item;
			item.path = std::move(path);
			item.raw = bytes_of(text);
			return item;
		};
		const auto refused_with = [](const std::function<void()>& action, std::string_view text)
		{
			try
			{
				action();
			}
			catch (const std::exception& error)
			{
				return std::string_view(error.what()).find(text) != std::string_view::npos;
			}
			return false;
		};
		const auto version_of = [&](const fs::path& file) { return get_le(read_file(file), 4, 2); };

		// The base is spanned: a layer is one archive whatever its shape.
		archive base_set;
		for (int i = 0; i < 40; ++i)
		{
			base_set.add(split_blob(i));
		}
		base_set.add(data_entry("a/shadowed.txt", "base a"));
		base_set.add(data_entry("b/kept.txt", "base b"));
		base_set.add(data_entry("c/deleted.txt", "base c"));
		base_set.add_whiteout("d/bottom_whiteout.txt");
		const auto base_files = save_split_copy(base_set, base, 1ull << 20, {});
		if (base_files.size() < 2 || version_of(base) != 1)
		{
			fail("spanned base with a whiteout not written as expected");
		}

		archive patch_set;
		patch_set.add(data_entry("a/shadowed.txt", "patch a"));
		patch_set.add_whiteout("c/deleted.txt");
		patch_set.add_whiteout("e/over_nothing.txt");
		patch_set.add_whiteout("f/readded.txt");
		save_copy(patch_set, patch, {});

		archive mod_set;
		mod_set.add(data_entry("f/readded.txt", "mod f"));
		save_copy(mod_set, mod, {});
		archive no_whiteout;
		no_whiteout.add(data_entry("z.txt", "z"));
		save_copy(no_whiteout, mod, {});
		if (version_of(mod) != 0)
		{
			fail("an archive without a whiteout does not record version_minor 0");
		}
		save_copy(mod_set, mod, {});

		// A single archive: listed with its type, no content, open and verify accept it.
		try
		{
			const archive opened = archive::open(patch, {});
			const entry* marker = opened.find("c/deleted.txt");
			if (marker == nullptr || marker->type() != entry_type::whiteout || marker->raw_size != 0 ||
			    marker->stored_size != 0 || marker->on_disk_flags != 0 || marker->content_hash != hb::hba::hash_content({}))
			{
				fail("a whiteout does not read back as one");
			}
			if (!refused_with([&] { (void)opened.materialize("c/deleted.txt"); }, "'c/deleted.txt' is a whiteout") ||
			    !refused_with([&] { (void)archive::mount(patch, {}).materialize("c/deleted.txt"); },
			                  "'c/deleted.txt' is a whiteout"))
			{
				fail("reading a whiteout does not fail with its wording");
			}
			entry fake;
			fake.path = "x.txt";
			fake.meta = hb::hba::whiteout_meta{};
			archive scratch_set;
			if (!refused_with([&] { scratch_set.add(fake); }, "use add_whiteout") ||
			    !refused_with([&] { scratch_set.put(fake); }, "use add_whiteout") ||
			    !refused_with([&] { scratch_set.add_whiteout("../x"); }, "invalid entry path"))
			{
				fail("add/put of a whiteout-typed entry or an invalid whiteout path was not refused");
			}
		}
		catch (const std::exception& error)
		{
			fail(std::format("open of an archive with whiteouts failed: {}", error.what()));
		}

		// Re-add a real entry over a whiteout in one archive (and back): one path, one entry.
		{
			archive edited = archive::edit(patch, {});
			edited.put(data_entry("e/over_nothing.txt", "real now"));
			edited.add_whiteout("a/shadowed.txt");
			edited.add_whiteout("a/shadowed.txt");
			const fs::path copy = scratch / "hba_selftest_stack_edit.hba";
			edited.save(copy, {});
			const archive back = archive::open(copy, {});
			if (back.size() != patch_set.size() || back.find("e/over_nothing.txt")->type() != entry_type::data ||
			    back.materialize("e/over_nothing.txt") != bytes_of("real now") ||
			    back.find("a/shadowed.txt")->type() != entry_type::whiteout)
			{
				fail("a real entry over a whiteout (or a whiteout over an entry) did not replace it");
			}
			archive cleared = archive::edit(copy, {});
			for (const std::string path : {"a/shadowed.txt", "c/deleted.txt", "f/readded.txt"})
			{
				(void)cleared.remove(path);
			}
			cleared.save(copy, {});
			if (version_of(copy) != 0)
			{
				fail("removing every whiteout does not return the archive to version_minor 0");
			}
			fs::remove(copy, ec);
		}

		// The stack: base (spanned), patch, mod.
		try
		{
			hb::hba::mount_stack stack;
			const auto base_id = stack.push(base);
			const auto patch_id = stack.push(patch);
			const auto mod_id = stack.push(mod);
			using kind = hb::hba::mount_stack::find_kind;
			const auto served_by = [&](std::string_view path, hb::hba::mount_stack::layer_id id)
			{
				const auto found = stack.find(path);
				return found.kind == kind::served && found.layer->id == id;
			};
			const auto hidden_by = [&](std::string_view path, hb::hba::mount_stack::layer_id id)
			{
				const auto found = stack.find(path);
				return found.kind == kind::hidden_by_whiteout && found.layer->id == id;
			};
			if (!served_by("a/shadowed.txt", patch_id) || stack.read("a/shadowed.txt") != bytes_of("patch a") ||
			    !served_by("b/kept.txt", base_id) || stack.read("b/kept.txt") != bytes_of("base b") ||
			    stack.read("data/blob/039") != split_blob(39).raw)
			{
				fail("shadowing: the top-most layer with the path does not serve it");
			}
			if (!hidden_by("c/deleted.txt", patch_id) || !hidden_by("e/over_nothing.txt", patch_id) ||
			    !hidden_by("d/bottom_whiteout.txt", base_id) || stack.which_layer("c/deleted.txt") != nullptr ||
			    !refused_with([&] { (void)stack.read("c/deleted.txt"); }, "is hidden by a whiteout in") ||
			    !refused_with([&] { (void)stack.read("nope.txt"); }, "'nope.txt' not found") ||
			    stack.find("nope.txt").kind != kind::not_found)
			{
				fail("whiteouts: a hidden path is not reported hidden by its layer");
			}
			if (!served_by("f/readded.txt", mod_id) || stack.read("f/readded.txt") != bytes_of("mod f") ||
			    stack.find("c").kind != kind::not_found)
			{
				fail("a real entry above a whiteout does not serve the path (or a prefix matched)");
			}
			const auto rows = stack.list();
			std::vector<std::string> listed;
			for (const auto& row : rows)
			{
				listed.push_back(row.path);
			}
			const bool sorted = std::ranges::is_sorted(listed);
			const auto has = [&](std::string_view path) { return std::ranges::find(listed, path) != listed.end(); };
			if (rows.size() != 40 + 3 || !sorted || !has("a/shadowed.txt") || !has("f/readded.txt") ||
			    has("c/deleted.txt") || has("d/bottom_whiteout.txt") || has("e/over_nothing.txt"))
			{
				fail(std::format("list: {} rows, sorted {}", rows.size(), sorted));
			}

			// Removal keeps the order; an inserted layer goes where it is put.
			if (!stack.remove(patch_id) || stack.remove(patch_id) || stack.size() != 2 ||
			    !served_by("a/shadowed.txt", base_id) || !served_by("c/deleted.txt", base_id) ||
			    stack.layers()[0]->id != base_id || stack.layers()[1]->id != mod_id)
			{
				fail("removing a layer did not keep the others in order");
			}
			const auto again = stack.insert(0, patch); // now below the base: the base shadows it
			if (stack.layers()[0]->id != again || !served_by("a/shadowed.txt", base_id) ||
			    !served_by("c/deleted.txt", base_id) || !hidden_by("e/over_nothing.txt", again))
			{
				fail("an inserted layer does not take its index");
			}
			if (!refused_with([&] { (void)stack.insert(9, patch); }, "past its"))
			{
				fail("an insert past the top was not refused");
			}
		}
		catch (const std::exception& error)
		{
			fail(std::format("threw: {}", error.what()));
		}

		// Record validation at open (spec sect. 10): type 5, and a whiteout with any content field set
		// or on a version_minor 0 header. The trailer is resealed, so only the check under test refuses.
		{
			const std::vector<std::uint8_t> good = read_file(patch);
			const auto record_of = [&](const std::vector<std::uint8_t>& bytes, std::string_view path)
			{
				const std::size_t paths_at = static_cast<std::size_t>(get_le(bytes, 80, 8));
				const std::size_t count = static_cast<std::size_t>(get_le(bytes, 120, 4));
				for (std::size_t i = 0; i < count; ++i)
				{
					const std::size_t record = record_at(bytes, i);
					const std::size_t at = paths_at + static_cast<std::size_t>(get_le(bytes, record + 48, 4));
					if (std::string_view(reinterpret_cast<const char*>(bytes.data()) + at,
					                     static_cast<std::size_t>(get_le(bytes, record + 52, 2))) == path)
					{
						return record;
					}
				}
				return std::size_t{0};
			};
			const fs::path damaged = scratch / "hba_selftest_stack_damaged.hba";
			struct damage
			{
				const char* what;
				std::size_t field; // offset in the record; 0 with header_version
				std::size_t width;
				std::uint64_t value;
				const char* expect;
				bool header_version = false;
			};
			const std::array<damage, 8> cases{{
				{"type 5", 54, 2, 5, "corrupt archive: unsupported entry type 5"},
				{"data_offset", 24, 8, 128, "whiteout record data_offset is not 0"},
				{"stored_size", 32, 8, 1, "whiteout record stored_size is not 0"},
				{"raw_size", 40, 8, 1, "whiteout record raw_size is not 0"},
				{"entry_flags", 56, 2, 1, "whiteout record entry_flags is not 0"},
				{"nonce", 66, 1, 1, "whiteout record nonce is not all zero"},
				{"content_hash", 0, 1, 0xAA, "whiteout record content_hash is not the hash of empty input"},
				{"version_minor 0", 0, 0, 0, "whiteout record needs version_minor 1", true},
			}};
			for (const damage& d : cases)
			{
				std::vector<std::uint8_t> bytes = good;
				if (d.header_version)
				{
					put_le(bytes, 4, 2, 0); // the header is not under the trailer hash
				}
				else
				{
					put_le(bytes, record_of(bytes, "c/deleted.txt") + d.field, d.width, d.value);
					reseal_trailer(bytes);
				}
				overwrite_file(damaged, bytes);
				if (!refused_with([&] { (void)archive::open(damaged, {}); }, d.expect) ||
				    !refused_with([&] { (void)archive::mount(damaged, {}); }, d.expect))
				{
					fail(std::format("a damaged whiteout ({}) was not rejected with '{}'", d.what, d.expect));
				}
			}
			fs::remove(damaged, ec);
		}

		// The CLI: whiteout, stack list (text and JSON) and stack find, output and exit codes.
		{
			const auto run_captured = [](const std::function<int()>& command, int& code)
			{
				std::ostringstream captured;
				std::streambuf* const old = std::cout.rdbuf(captured.rdbuf());
				try
				{
					code = command();
				}
				catch (...)
				{
					std::cout.rdbuf(old);
					throw;
				}
				std::cout.rdbuf(old);
				return captured.str();
			};
			const std::string base_arg = path_text(base);
			const std::string patch_arg = path_text(patch);
			const std::string mod_arg = path_text(mod);
			int code = -1;
			const fs::path cli_copy = scratch / "hba_selftest_stack_cli.hba";
			save_copy(mod_set, cli_copy, {});
			std::string out = run_captured([&] { return cmd_whiteout(cli_copy, "g/new.txt", {}, {}); }, code);
			if (code != 0 || out != "added whiteout g/new.txt\n" ||
			    archive::open(cli_copy, {}).find("g/new.txt")->type() != entry_type::whiteout || version_of(cli_copy) != 1)
			{
				fail(std::format("whiteout command printed '{}' (exit {})", out, code));
			}
			fs::remove(cli_copy, ec);

			const std::vector<std::string_view> find_args{"stack", "find", "a/shadowed.txt", base_arg, patch_arg, mod_arg};
			out = run_captured([&] { return cmd_stack_find(find_args, {}); }, code);
			if (code != 0 || out != std::format("served by {}\n", patch_arg))
			{
				fail(std::format("stack find (served) printed '{}' (exit {})", out, code));
			}
			const std::vector<std::string_view> hidden_args{"stack", "find", "c/deleted.txt", base_arg, patch_arg, mod_arg};
			out = run_captured([&] { return cmd_stack_find(hidden_args, {}); }, code);
			if (code != 1 || out != std::format("hidden by whiteout in {}\n", patch_arg))
			{
				fail(std::format("stack find (hidden) printed '{}' (exit {})", out, code));
			}
			const std::vector<std::string_view> missing_args{"stack", "find", "nope.txt", base_arg, patch_arg};
			out = run_captured([&] { return cmd_stack_find(missing_args, {}); }, code);
			if (code != 1 || out != "not found\n")
			{
				fail(std::format("stack find (missing) printed '{}' (exit {})", out, code));
			}

			const std::vector<std::string_view> list_args{"stack", "list", patch_arg, mod_arg};
			out = run_captured([&] { return cmd_stack_list(list_args, false, {}); }, code);
			const std::string expected_list =
				std::format("a/shadowed.txt\t{}\nf/readded.txt\t{}\n", patch_arg, mod_arg);
			if (code != 0 || out != expected_list)
			{
				fail(std::format("stack list printed '{}' (exit {})", out, code));
			}
			out = run_captured([&] { return cmd_stack_list(list_args, true, {}); }, code);
			const nlohmann::ordered_json expected_json = {
				{"paths", {{{"path", "a/shadowed.txt"}, {"layer", patch_arg}}, {{"path", "f/readded.txt"}, {"layer", mod_arg}}}}};
			if (code != 0 || out != expected_json.dump(2) + "\n" || out.find("\"paths\": [") == std::string::npos)
			{
				fail(std::format("stack list --json printed '{}' (exit {})", out, code));
			}

			// extract-all skips whiteouts and counts the files it wrote; verify accepts them.
			const fs::path out_dir = scratch / "stack_out";
			out = run_captured([&] { return cmd_extract_all(patch, out_dir, {}); }, code);
			if (code != 0 || out.find("extracted 1 entries") == std::string::npos ||
			    !fs::exists(out_dir / "a" / "shadowed.txt", ec) || fs::exists(out_dir / "c", ec))
			{
				fail(std::format("extract-all of whiteouts printed '{}' (exit {})", out, code));
			}
			fs::remove(out_dir / "a" / "shadowed.txt", ec);
			fs::remove(out_dir / "a", ec);
			fs::remove(out_dir, ec);
			out = run_captured([&] { return cmd_verify(patch, patch_arg, false, {}); }, code);
			if (code != 0 || !out.starts_with("OK"))
			{
				fail(std::format("verify of whiteouts printed '{}' (exit {})", out, code));
			}
		}

		// finish_save over sets holding a whiteout (review of HBA-0072): a current set with a whiteout
		// verifies, so its stale .tmp candidates are refused (current-set-verifies) and nothing
		// changes; an interrupted save of a whiteout set (new primary over old sidecars, the new
		// sidecars waiting in .tmp files) is finished and verifies, whiteout included.
		{
			const fs::path set = scratch / "hba_selftest_stack_finish.hba";
			const fs::path ref = scratch / "hba_selftest_stack_finish_ref.hba";
			const auto part = [](const fs::path& primary, std::size_t k)
			{
				return k == 0 ? primary : fs::path(primary) += std::format("p{}", k);
			};
			archive old_set;
			archive new_set;
			for (int i = 0; i < 30; ++i)
			{
				old_set.add(split_blob(i));
				entry changed = split_blob(i);
				changed.raw.front() ^= 0xFF;
				new_set.add(std::move(changed));
			}
			old_set.add_whiteout("gone/old.txt");
			new_set.add_whiteout("gone/new.txt");
			const std::uint64_t cap = 400000;
			const std::size_t old_count = save_split_copy(old_set, set, cap, {}).size();
			const std::size_t new_count = save_split_copy(new_set, ref, cap, {}).size();
			if (old_count < 2 || old_count != new_count)
			{
				fail(std::format("finish_save setup: {} and {} files", old_count, new_count));
			}
			// Stale candidates beside a current set that verifies.
			std::vector<std::vector<std::uint8_t>> before;
			for (std::size_t k = 0; k < old_count; ++k)
			{
				before.push_back(read_file(part(set, k)));
				overwrite_file(hb::hba::detail::temp_path_for(part(set, k)), read_file(part(ref, k)));
			}
			const hb::hba::finish_save_result stale = hb::hba::finish_save(set);
			bool unchanged = stale.refusal == hb::hba::finish_save_refusal::current_set_verifies;
			for (std::size_t k = 0; k < old_count; ++k)
			{
				unchanged = unchanged && read_file(part(set, k)) == before[k];
			}
			if (!unchanged)
			{
				fail(std::format("finish_save over a verifying whiteout set: refusal '{}', files changed",
				                 hb::hba::refusal_code(stale.refusal)));
			}
			// The interrupted save: the new primary is in place, its sidecars wait in .tmp files.
			fs::remove(hb::hba::detail::temp_path_for(set), ec);
			overwrite_file(set, read_file(ref));
			try
			{
				const hb::hba::finish_save_result done = hb::hba::finish_save(set);
				const archive finished = archive::open(set, {});
				bool same_set = done.finished && finished.size() == new_set.size() &&
				                finished.find("gone/new.txt") != nullptr &&
				                finished.find("gone/new.txt")->type() == entry_type::whiteout;
				for (std::size_t k = 0; k < new_count; ++k)
				{
					same_set = same_set && read_file(part(set, k)) == read_file(part(ref, k)) &&
					           !fs::exists(hb::hba::detail::temp_path_for(part(set, k)), ec);
				}
				if (!same_set)
				{
					fail(std::format("finish_save of an interrupted whiteout set: finished {}, refusal '{}', {}",
					                 done.finished, hb::hba::refusal_code(done.refusal), done.detail));
				}
			}
			catch (const std::exception& error)
			{
				fail(std::format("finish_save of an interrupted whiteout set threw: {}", error.what()));
			}
			for (std::size_t k = 0; k < 16; ++k)
			{
				fs::remove(part(set, k), ec);
				fs::remove(part(ref, k), ec);
				fs::remove(hb::hba::detail::temp_path_for(part(set, k)), ec);
			}
		}

		for (int v = 0; v < 16; ++v)
		{
			fs::remove(v == 0 ? base : fs::path(base) += std::format("p{}", v), ec);
		}
		fs::remove(patch, ec);
		fs::remove(mod, ec);
		ok = ok && stack_ok;
		std::cout << std::format("  whiteouts and the mount stack (shadowing, removal, spanned layer, validation, CLI): {}\n",
		                         stack_ok ? "ok" : "FAIL");
	}

	std::error_code ec;
	fs::remove(temp, ec);
	std::cout << (ok ? "selftest PASS\n" : "selftest FAIL\n");
	return ok ? 0 : 1;
}
#endif

int run(std::span<const std::string_view> args);

// --profile: the library's phase totals for the command, then what they leave of its wall time
// (process start-up excluded). On stderr, so --json output on stdout stays pure.
void print_profile(std::chrono::steady_clock::duration wall)
{
	const double wall_ms = std::chrono::duration<double, std::milli>(wall).count();
	double accounted = 0;
	std::cerr << std::format("profile: {:<10} {:>10} {:>14} {:>7}\n", "phase", "ms", "bytes", "calls");
	for (const hb::hba::phase_time& phase : hb::hba::phase_times())
	{
		if (phase.calls == 0)
		{
			continue;
		}
		accounted += phase.milliseconds;
		std::cerr << std::format("profile: {:<10} {:>10.1f} {:>14} {:>7}\n", phase.name, phase.milliseconds,
		                         phase.bytes, phase.calls);
	}
	std::cerr << std::format("profile: {:<10} {:>10.1f}\n", "other", wall_ms - accounted);
	std::cerr << std::format("profile: {:<10} {:>10.1f}\n", "total", wall_ms);
}

} // namespace

// The wide entry point: Windows hands the arguments over as UTF-16, so an archive path outside the
// console code page arrives intact. Each argument is kept as UTF-8; utf8_path turns one back into a
// path. Output is unchanged (bytes to the console as before). POSIX hands over bytes, UTF-8 by
// convention, which are kept as they are.
#ifdef _WIN32
int wmain(int argc, wchar_t* argv[])
#else
int main(int argc, char* argv[])
#endif
{
	std::vector<std::string> storage;
	storage.reserve(argc > 1 ? static_cast<std::size_t>(argc - 1) : 0);
	for (int i = 1; i < argc; ++i)
	{
#ifdef _WIN32
		storage.push_back(path_text(fs::path(argv[i])));
#else
		storage.emplace_back(argv[i]);
#endif
	}
	const std::vector<std::string_view> args(storage.begin(), storage.end());
	if (args.empty())
	{
		std::cout << usage;
		return 1;
	}
	if (!has_flag(args, "--profile"))
	{
		return run(args);
	}
	hb::hba::set_phase_timing(true);
	const auto start = std::chrono::steady_clock::now();
	const int result = run(args);
	print_profile(std::chrono::steady_clock::now() - start);
	return result;
}

namespace
{

int run(std::span<const std::string_view> args)
{
	const std::string_view command = args[0];
	try
	{
#ifdef DEF_CLAUDE_TESTING
		if (command == "selftest")
		{
			return cmd_selftest(option_value(args, "--scratch"));
		}
		if (command == "splitwrite" && args.size() >= 2)
		{
			std::uint64_t part = 4ull * 1024 * 1024;
			if (const auto value = option_value(args, "--part-mb"))
			{
				part = parse_byte_count("--part-mb", *value) * 1024 * 1024;
			}
			return cmd_splitwrite(utf8_path(args[1]), part);
		}
		if (command == "splitread" && args.size() >= 2)
		{
			return cmd_splitread(utf8_path(args[1]));
		}
#endif
		const std::vector<std::uint8_t> key = load_key(args);
		const bool json = has_flag(args, "--json");

		if (command == "genkey" && args.size() >= 2)
		{
			return cmd_genkey(utf8_path(args[1]));
		}
		if (command == "create" && args.size() >= 2)
		{
			return cmd_create(utf8_path(args[1]), has_flag(args, "--encrypt"), key);
		}
		if (command == "add" && args.size() >= 4)
		{
			entry_type type = entry_type::data;
			if (const auto value = option_value(args, "--type"))
			{
				type = parse_type(*value);
			}
			return cmd_add(utf8_path(args[1]), std::string(args[2]), utf8_path(args[3]), type, parse_save_options(args), key);
		}
		if (command == "whiteout" && args.size() >= 3)
		{
			return cmd_whiteout(utf8_path(args[1]), args[2], parse_save_options(args), key);
		}
		if (command == "stack" && args.size() >= 2 && args[1] == "list")
		{
			return cmd_stack_list(args, json, key);
		}
		if (command == "stack" && args.size() >= 4 && args[1] == "find")
		{
			return cmd_stack_find(args, key);
		}
		if (command == "list" && args.size() >= 2)
		{
			return cmd_list(utf8_path(args[1]), json, key);
		}
		if (command == "tree" && args.size() >= 2)
		{
			return cmd_tree(utf8_path(args[1]), key);
		}
		if (command == "inspect" && args.size() >= 3)
		{
			return cmd_inspect(utf8_path(args[1]), std::string(args[2]), json, key);
		}
		if (command == "extract" && args.size() >= 4)
		{
			return cmd_extract(utf8_path(args[1]), std::string(args[2]), utf8_path(args[3]), key);
		}
		if (command == "extract-all" && args.size() >= 3)
		{
			return cmd_extract_all(utf8_path(args[1]), utf8_path(args[2]), key);
		}
		if (command == "remove" && args.size() >= 3)
		{
			// Every argument after the archive that is not an option (or --keyfile's or --level's value)
			// is a path.
			std::vector<std::string> entry_paths;
			for (std::size_t i = 2; i < args.size(); ++i)
			{
				if (args[i] == "--keyfile" || args[i] == "--level")
				{
					++i;
				}
				else if (!args[i].starts_with("--"))
				{
					entry_paths.emplace_back(args[i]);
				}
			}
			if (entry_paths.empty())
			{
				std::cout << usage;
				return 1;
			}
			return cmd_remove(utf8_path(args[1]), entry_paths, parse_save_options(args), key);
		}
		if (command == "move" && args.size() >= 4)
		{
			return cmd_move(utf8_path(args[1]), std::string(args[2]), std::string(args[3]), parse_save_options(args), key);
		}
		if (command == "train-dict" && args.size() >= 2)
		{
			std::size_t capacity = default_dictionary_capacity;
			if (const auto value = option_value(args, "--capacity"))
			{
				capacity = static_cast<std::size_t>(parse_byte_count("--capacity", *value));
			}
			return cmd_train_dict(utf8_path(args[1]), capacity, key);
		}
		if (command == "compact" && args.size() >= 2)
		{
			return cmd_compact(utf8_path(args[1]), parse_save_options(args), key);
		}
		if (command == "stats" && args.size() >= 2)
		{
			return cmd_stats(utf8_path(args[1]), json, key);
		}
		if (command == "verify" && args.size() >= 2)
		{
			return cmd_verify(utf8_path(args[1]), args[1], json, key);
		}
		if (command == "split" && args.size() >= 2)
		{
			const auto value = option_value(args, "--part-size");
			if (!value)
			{
				throw std::runtime_error("split needs --part-size <bytes> (0 = one file)");
			}
			const std::uint64_t part_size = parse_byte_count("--part-size", *value);
			if (part_size > 0xFFFFFFFFull)
			{
				// The parts table records the cap as a u32 (spec sect. 11); a larger cap could not be kept.
				throw std::runtime_error(std::format("--part-size {} is larger than the most a set can record, {}",
				                                     part_size, 0xFFFFFFFFull));
			}
			return cmd_split(utf8_path(args[1]), part_size, json, parse_save_options(args), key);
		}
		if (command == "finish-save" && args.size() >= 2)
		{
			return cmd_finish_save(utf8_path(args[1]), json, key);
		}

		std::cout << usage;
		return 1;
	}
	catch (const hb::hba::wrong_key_error&)
	{
		// The one wording both toolkit CLIs use (HBA-0019), naming the archive as it was given.
		std::cerr << std::format("error: wrong key for {}\n", args.size() >= 2 ? args[1] : std::string_view{});
		return 1;
	}
	catch (const std::exception& error)
	{
		std::cerr << std::format("error: {}\n", error.what());
		// A command that failed on a set with '.tmp' files next to it points at finish-save (spec
		// sect. 8). Not for commands that create a file or are finish-save itself, and not twice.
		static constexpr std::array<std::string_view, 6> no_hint{"genkey", "create", "finish-save", "splitwrite",
		                                                          "selftest", "stack"};
		const std::string_view text = error.what();
		if (args.size() >= 2 && std::ranges::find(no_hint, command) == no_hint.end() &&
		    text.find(pending_save_hint_marker) == std::string_view::npos &&
		    text.find("interrupted save files present") == std::string_view::npos && // says it already
		    has_tmp_sibling(utf8_path(args[1])))
		{
			std::cerr << pending_save_hint(args[1]) << '\n';
		}
		return 1;
	}
}

} // namespace
