#include "durable_file.h"

#include "mounted_file.h"
#include "phase_timer.h"

#include "shared/util/claude_testing.h"

#include <algorithm>
#include <array>
#include <chrono>
#include <cstddef>
#include <cstdlib>
#include <cstring>
#include <iterator>
#include <format>
#include <stdexcept>
#include <string>
#include <string_view>
#include <thread>
#include <vector>

// Win32 file IO for the atomic save: CreateFileW / WriteFile / FlushFileBuffers for the durable
// write, and a replacing rename for the swap. With codec.cpp and mounted_file.cpp, one of the
// Windows-only translation units in the library.
#include <windows.h>

namespace hb::hba::detail
{

namespace
{

constexpr std::size_t write_chunk = 16u << 20; // WriteFile takes a DWORD length
constexpr std::size_t copy_chunk = 4u << 20;   // buffer for a segment copied from a source file
constexpr std::size_t proof_chunk = 1u << 20;  // re-read buffer
constexpr int swap_attempts = 20;
constexpr std::chrono::milliseconds swap_retry_delay{50};

// Owns a Win32 file handle.
class file_handle
{
public:
	explicit file_handle(HANDLE handle) : m_handle(handle) {}
	~file_handle() { close(); }
	file_handle(const file_handle&) = delete;
	file_handle& operator=(const file_handle&) = delete;

	[[nodiscard]] bool valid() const { return m_handle != INVALID_HANDLE_VALUE; }
	[[nodiscard]] HANDLE get() const { return m_handle; }
	void close()
	{
		if (valid())
		{
			CloseHandle(m_handle);
			m_handle = INVALID_HANDLE_VALUE;
		}
	}

private:
	HANDLE m_handle;
};

[[noreturn]] void throw_win32(std::string_view what, const std::filesystem::path& path, DWORD error)
{
	throw std::runtime_error(std::format("hba: {} failed for {} (Win32 error {})", what, detail::path_text(path), error));
}

void write_all(HANDLE out, const std::filesystem::path& path, std::span<const std::uint8_t> bytes)
{
	const phase_timer timer(phase::write, bytes.size());
	std::size_t done = 0;
	while (done < bytes.size())
	{
		const DWORD want = static_cast<DWORD>(std::min(bytes.size() - done, write_chunk));
		DWORD wrote = 0;
		if (!WriteFile(out, bytes.data() + done, want, &wrote, nullptr))
		{
			throw_win32("write", path, GetLastError());
		}
		if (wrote != want)
		{
			throw std::runtime_error(std::format("hba: short write to {} ({} of {} bytes)", detail::path_text(path), wrote, want));
		}
		done += wrote;
	}
}

void write_zeros(HANDLE out, const std::filesystem::path& path, std::uint64_t count)
{
	static constexpr std::array<std::uint8_t, 4096> zeros{};
	while (count > 0)
	{
		const std::size_t want = static_cast<std::size_t>(std::min<std::uint64_t>(count, zeros.size()));
		write_all(out, path, std::span<const std::uint8_t>(zeros.data(), want));
		count -= want;
	}
}

// The segments must be in ascending order, not overlap and end inside the file: the layout the
// writer and the proof both walk.
void check_layout(const std::filesystem::path& path, std::span<const file_segment> segments, std::uint64_t file_size)
{
	std::uint64_t cursor = 0;
	for (const file_segment& segment : segments)
	{
		if (segment.offset < cursor || segment.size > file_size || segment.offset > file_size - segment.size ||
		    (segment.source == nullptr && segment.bytes.size() != segment.size))
		{
			throw std::runtime_error(std::format("hba: internal output layout mismatch for {}", detail::path_text(path)));
		}
		cursor = segment.offset + segment.size;
	}
}

// The re-read proof: the file at path holds exactly the planned bytes. Read through a new handle
// after the flush, so it checks what the file system accepted, not the writer's buffers. A copied
// segment is compared with a second read of its source.
void prove_contents(const std::filesystem::path& path, std::span<const file_segment> segments,
                    std::uint64_t file_size)
{
	file_handle in(CreateFileW(path.c_str(), GENERIC_READ, FILE_SHARE_READ, nullptr, OPEN_EXISTING,
	                           FILE_FLAG_SEQUENTIAL_SCAN, nullptr));
	if (!in.valid())
	{
		throw_win32("re-open for the re-read proof", path, GetLastError());
	}
	LARGE_INTEGER size{};
	if (!GetFileSizeEx(in.get(), &size))
	{
		throw_win32("size for the re-read proof", path, GetLastError());
	}
	if (static_cast<std::uint64_t>(size.QuadPart) != file_size)
	{
		throw std::runtime_error(std::format("hba: re-read proof failed for {}: {} bytes on disk, {} written",
		                                     detail::path_text(path), size.QuadPart, file_size));
	}

	std::vector<std::uint8_t> buffer(proof_chunk);
	std::vector<std::uint8_t> expected; // a copied segment's bytes, read from its source again
	std::uint64_t position = 0;
	// Reads the next count bytes of the file in chunks and hands each to matches(chunk, done), where
	// done is how many of the count came before it. (The second read of a copied segment's source
	// is timed as a read, the rest as the re-read.)
	const auto compare_run = [&](std::uint64_t count, auto&& matches)
	{
		std::uint64_t done = 0;
		while (done < count)
		{
			const DWORD want = static_cast<DWORD>(std::min<std::uint64_t>(count - done, proof_chunk));
			DWORD got = 0;
			{
				const phase_timer timer(phase::reread, want);
				if (!ReadFile(in.get(), buffer.data(), want, &got, nullptr))
				{
					throw_win32("re-read", path, GetLastError());
				}
			}
			if (got != want || !matches(std::span<const std::uint8_t>(buffer.data(), want), done))
			{
				throw std::runtime_error(std::format(
					"hba: re-read proof failed for {}: the bytes on disk differ from those written near offset {}",
					detail::path_text(path), position + done));
			}
			done += want;
		}
		position += count;
	};
	const auto is_zero = [](std::span<const std::uint8_t> chunk, std::uint64_t)
	{
		return std::ranges::all_of(chunk, [](std::uint8_t byte) { return byte == 0; });
	};
	const auto same = [](std::span<const std::uint8_t> chunk, const std::uint8_t* wanted)
	{
		const phase_timer timer(phase::reread);
		return std::memcmp(chunk.data(), wanted, chunk.size()) == 0;
	};
	for (const file_segment& segment : segments)
	{
		compare_run(segment.offset - position, is_zero);
		if (segment.source == nullptr)
		{
			compare_run(segment.size, [&](std::span<const std::uint8_t> chunk, std::uint64_t done)
			{
				return same(chunk, segment.bytes.data() + done);
			});
		}
		else
		{
			compare_run(segment.size, [&](std::span<const std::uint8_t> chunk, std::uint64_t done)
			{
				expected.resize(chunk.size());
				segment.source->read_at(segment.source_offset + done, expected);
				return same(chunk, expected.data());
			});
		}
	}
	compare_run(file_size - position, is_zero);
}

// Another process holding a file for a moment (a reader mid-read, a virus scanner on a fresh
// .tmp) shows up as one of these; it is worth waiting out.
[[nodiscard]] bool is_transient(DWORD error)
{
	return error == ERROR_SHARING_VIOLATION || error == ERROR_ACCESS_DENIED || error == ERROR_LOCK_VIOLATION;
}

// Debug-only test hook: HBA_TEST_NO_POSIX_RENAME=1 skips the FileRenameInfoEx rename, so a test on
// NTFS takes the path a file system without it takes.
[[nodiscard]] bool test_no_posix_rename()
{
#ifdef DEF_CLAUDE_TESTING
	wchar_t value[8]{};
	const DWORD length = GetEnvironmentVariableW(L"HBA_TEST_NO_POSIX_RENAME", value, static_cast<DWORD>(std::size(value)));
	return length == 1 && value[0] == L'1';
#else
	return false;
#endif
}

// One rename attempt; returns ERROR_SUCCESS or the Win32 error.
//
// Why this call: SetFileInformationByHandle(FileRenameInfoEx) with REPLACE_IF_EXISTS |
// POSIX_SEMANTICS is a single file-system rename, so a kill can only land before it (old file)
// or after it (new file), and it also succeeds when readers hold the target open with
// FILE_SHARE_DELETE, including a mapped view; those readers keep seeing the old bytes.
// MoveFileExW(MOVEFILE_REPLACE_EXISTING) is atomic too, but fails whenever the target is open at
// all. ReplaceFileW (what C# File.Replace calls) can fail with ERROR_UNABLE_TO_MOVE_REPLACEMENT
// after moving the target away, leaving the final name empty. Measured on Windows 11 NTFS,
// 2026-09-30 (HBA-0017). MoveFileExW remains the fallback for file systems or Windows versions
// without FileRenameInfoEx.
[[nodiscard]] DWORD rename_once(const std::filesystem::path& tmp, const std::filesystem::path& final_path,
                                std::vector<std::byte>& info_buffer, const std::function<void()>& before_fallback)
{
	if (!test_no_posix_rename())
	{
		file_handle source(CreateFileW(tmp.c_str(), DELETE, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
		                               nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr));
		if (!source.valid())
		{
			return GetLastError();
		}
		if (SetFileInformationByHandle(source.get(), FileRenameInfoEx, info_buffer.data(),
		                               static_cast<DWORD>(info_buffer.size())))
		{
			return ERROR_SUCCESS;
		}
		const DWORD error = GetLastError();
		if (error != ERROR_INVALID_PARAMETER && error != ERROR_NOT_SUPPORTED && error != ERROR_INVALID_FUNCTION)
		{
			return error;
		}
	}
	// MoveFileExW cannot replace a file that anything holds open, the saving archive's own source
	// handles included: let the caller close those first.
	if (before_fallback)
	{
		before_fallback();
	}
	if (MoveFileExW(tmp.c_str(), final_path.c_str(), MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH))
	{
		return ERROR_SUCCESS;
	}
	return GetLastError();
}

} // namespace

std::filesystem::path temp_path_for(const std::filesystem::path& final_path)
{
	std::filesystem::path result = final_path;
	result += ".tmp";
	return result;
}

void write_durable(const std::filesystem::path& path, std::span<const file_segment> segments,
                   std::uint64_t file_size)
{
	check_layout(path, segments, file_size);
	// No sharing while it is written: nothing else may read a half-written temp.
	file_handle out(CreateFileW(path.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL,
	                            nullptr));
	if (!out.valid())
	{
		throw_win32("create", path, GetLastError());
	}
	try // from here the file is ours: any failure deletes it
	{
		std::vector<std::uint8_t> buffer; // a copied segment passes through here, a chunk at a time
		std::uint64_t position = 0;
		for (const file_segment& segment : segments)
		{
			write_zeros(out.get(), path, segment.offset - position);
			if (segment.source == nullptr)
			{
				write_all(out.get(), path, segment.bytes);
			}
			else
			{
				std::uint64_t done = 0;
				while (done < segment.size)
				{
					buffer.resize(static_cast<std::size_t>(std::min<std::uint64_t>(segment.size - done, copy_chunk)));
					segment.source->read_at(segment.source_offset + done, buffer);
					write_all(out.get(), path, buffer);
					done += buffer.size();
				}
			}
			position = segment.offset + segment.size;
		}
		write_zeros(out.get(), path, file_size - position);
		{
			const phase_timer timer(phase::flush, file_size);
			if (!FlushFileBuffers(out.get()))
			{
				throw_win32("flush to device", path, GetLastError());
			}
		}
		out.close();
		prove_contents(path, segments, file_size);
	}
	catch (...)
	{
		out.close();
		remove_file_quietly(path);
		throw;
	}
}

void swap_durable(const std::filesystem::path& tmp, const std::filesystem::path& final_path,
                  const std::function<void()>& before_fallback)
{
	const phase_timer timer(phase::swap);
	// FILE_RENAME_INFO ends in the variable-length target name; it is given as a full path.
	const std::wstring target = std::filesystem::absolute(final_path).native();
	const std::size_t name_bytes = target.size() * sizeof(wchar_t);
	std::vector<std::byte> info_buffer(offsetof(FILE_RENAME_INFO, FileName) + name_bytes + sizeof(wchar_t));
	auto* info = reinterpret_cast<FILE_RENAME_INFO*>(info_buffer.data());
	info->Flags = FILE_RENAME_FLAG_REPLACE_IF_EXISTS | FILE_RENAME_FLAG_POSIX_SEMANTICS;
	info->RootDirectory = nullptr;
	info->FileNameLength = static_cast<DWORD>(name_bytes);
	std::memcpy(info->FileName, target.c_str(), name_bytes + sizeof(wchar_t));

	DWORD error = ERROR_SUCCESS;
	for (int attempt = 1;; ++attempt)
	{
		error = rename_once(tmp, final_path, info_buffer, before_fallback);
		if (error == ERROR_SUCCESS)
		{
			return;
		}
		if (!is_transient(error) || attempt >= swap_attempts)
		{
			break;
		}
		std::this_thread::sleep_for(swap_retry_delay);
	}
	throw std::runtime_error(std::format(
		"hba: cannot replace {} (Win32 error {}{}); it is unchanged", detail::path_text(final_path), error,
		error == ERROR_SHARING_VIOLATION ? ", another process has it open without FILE_SHARE_DELETE" : ""));
}

void test_pause_between_swaps()
{
#ifdef DEF_CLAUDE_TESTING
	wchar_t value[32]{};
	const DWORD length = GetEnvironmentVariableW(L"HBA_TEST_SWAP_PAUSE_MS", value, static_cast<DWORD>(std::size(value)));
	if (length == 0 || length >= std::size(value))
	{
		return;
	}
	const unsigned long milliseconds = std::wcstoul(value, nullptr, 10);
	if (milliseconds > 0)
	{
		std::this_thread::sleep_for(std::chrono::milliseconds(milliseconds));
	}
#endif
}

bool remove_file_quietly(const std::filesystem::path& path)
{
	return DeleteFileW(path.c_str()) != FALSE;
}

std::string path_text(const std::filesystem::path& path)
{
	const std::u8string utf8 = path.u8string();
	return std::string(utf8.begin(), utf8.end());
}

std::vector<std::filesystem::path> sidecars_with_temps(const std::filesystem::path& primary)
{
	// Wide names throughout: a narrow conversion throws on any name outside the code page (a file
	// named in another script beside the archive, or the archive's own name). Matched without case,
	// as the file system matches the names a save writes and its sweep removes.
	const std::wstring prefix = primary.filename().wstring() + L"p";
	constexpr std::wstring_view suffix = L".tmp";
	const auto same = [](std::wstring_view a, std::wstring_view b)
	{
		return a.size() == b.size() &&
		       CompareStringOrdinal(a.data(), static_cast<int>(a.size()), b.data(), static_cast<int>(b.size()), TRUE) ==
		           CSTR_EQUAL;
	};
	const std::filesystem::path folder = primary.has_parent_path() ? primary.parent_path() : std::filesystem::path(L".");
	const auto refuse = [&](const std::error_code& ec)
	{
		throw std::runtime_error(std::format(
			"hba: cannot list {} to check for interrupted save files ({}); nothing was written",
			path_text(folder), ec.message()));
	};
	std::vector<std::filesystem::path> sidecars;
	std::error_code ec;
	std::filesystem::directory_iterator it(folder, ec);
	if (ec)
	{
		refuse(ec);
	}
	for (const std::filesystem::directory_iterator end; it != end; it.increment(ec))
	{
		const std::wstring name = it->path().filename().wstring();
		if (name.size() <= prefix.size() + suffix.size() ||
		    !same(std::wstring_view(name).substr(0, prefix.size()), prefix) ||
		    !same(std::wstring_view(name).substr(name.size() - suffix.size()), suffix))
		{
			continue;
		}
		const std::wstring_view digits =
			std::wstring_view(name).substr(prefix.size(), name.size() - prefix.size() - suffix.size());
		if (std::ranges::all_of(digits, [](wchar_t c) { return c >= L'0' && c <= L'9'; }))
		{
			std::filesystem::path sidecar = primary;
			sidecar += L"p";
			sidecar += std::wstring(digits);
			sidecars.push_back(std::move(sidecar));
		}
	}
	if (ec)
	{
		refuse(ec);
	}
	return sidecars;
}

} // namespace hb::hba::detail
