#include "durable_file.h"

#include "mounted_file.h"
#include "phase_timer.h"

#include "shared/util/claude_testing.h"

#include <algorithm>
#include <array>
#include <cerrno>
#include <chrono>
#include <cstddef>
#include <cstdlib>
#include <cstring>
#include <iterator>
#include <format>
#include <stdexcept>
#include <string>
#include <string_view>
#include <system_error>
#include <thread>
#include <vector>

// File IO for the atomic save, one backend per platform in this file. Windows: CreateFileW /
// WriteFile / FlushFileBuffers for the durable write, and a replacing rename for the swap. POSIX:
// open / write / fsync, then rename(2) and an fsync of the folder. The layout check, the writer and
// the re-read proof above the platform layer are shared. mounted_file.cpp and codec.cpp (AES-GCM)
// are split the same way.
#ifdef _WIN32
#include <windows.h>
#else
#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>
#endif

namespace hb::hba::detail
{

namespace
{

constexpr std::size_t write_chunk = 16u << 20; // WriteFile takes a DWORD length
constexpr std::size_t copy_chunk = 4u << 20;   // buffer for a segment copied from a source file
constexpr std::size_t proof_chunk = 1u << 20;  // re-read buffer
constexpr int swap_attempts = 20;
constexpr std::chrono::milliseconds swap_retry_delay{50};

// ---- Platform layer: an owned file handle, and the calls the writer and the proof make on it.

#ifdef _WIN32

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

// No sharing while it is written: nothing else may read a half-written temp. CREATE_NEW: the temp
// is always a new file this save made, never one that already stands at the name (another
// writer's temp, which it closed before its re-read proof and swap), so no two writers share one
// temp. A standing temp the save may replace has been removed before (archive::check_standing_temps).
[[nodiscard]] HANDLE create_for_write(const std::filesystem::path& path)
{
	const HANDLE handle = CreateFileW(path.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_NEW, FILE_ATTRIBUTE_NORMAL,
	                                  nullptr);
	if (handle == INVALID_HANDLE_VALUE)
	{
		throw_win32("create", path, GetLastError());
	}
	return handle;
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

void flush_to_device(HANDLE out, const std::filesystem::path& path)
{
	if (!FlushFileBuffers(out))
	{
		throw_win32("flush to device", path, GetLastError());
	}
}

[[nodiscard]] HANDLE open_for_proof(const std::filesystem::path& path)
{
	const HANDLE handle = CreateFileW(path.c_str(), GENERIC_READ, FILE_SHARE_READ, nullptr, OPEN_EXISTING,
	                                  FILE_FLAG_SEQUENTIAL_SCAN, nullptr);
	if (handle == INVALID_HANDLE_VALUE)
	{
		throw_win32("re-open for the re-read proof", path, GetLastError());
	}
	return handle;
}

[[nodiscard]] std::uint64_t size_for_proof(HANDLE in, const std::filesystem::path& path)
{
	LARGE_INTEGER size{};
	if (!GetFileSizeEx(in, &size))
	{
		throw_win32("size for the re-read proof", path, GetLastError());
	}
	return static_cast<std::uint64_t>(size.QuadPart);
}

// Reads up to want (at most proof_chunk) bytes; returns how many it got.
[[nodiscard]] std::size_t read_for_proof(HANDLE in, const std::filesystem::path& path, std::uint8_t* into,
                                         std::size_t want)
{
	DWORD got = 0;
	if (!ReadFile(in, into, static_cast<DWORD>(want), &got, nullptr))
	{
		throw_win32("re-read", path, GetLastError());
	}
	return got;
}

#else // POSIX

// Owns a POSIX file descriptor.
class file_handle
{
public:
	explicit file_handle(int fd) : m_fd(fd) {}
	~file_handle() { close(); }
	file_handle(const file_handle&) = delete;
	file_handle& operator=(const file_handle&) = delete;

	[[nodiscard]] bool valid() const { return m_fd >= 0; }
	[[nodiscard]] int get() const { return m_fd; }
	void close()
	{
		if (valid())
		{
			::close(m_fd);
			m_fd = -1;
		}
	}

private:
	int m_fd;
};

[[nodiscard]] std::string errno_text(int error)
{
	return std::format("errno {}: {}", error, std::generic_category().message(error));
}

[[noreturn]] void throw_errno(std::string_view what, const std::filesystem::path& path, int error)
{
	throw std::runtime_error(std::format("hba: {} failed for {} ({})", what, detail::path_text(path), errno_text(error)));
}

// O_EXCL: the temp is always a new file this save made, never one that already stands at the name
// (another writer's temp, a planted hard link or symbolic link: O_EXCL never follows a link), so
// no two writers share one temp and a save never truncates a file it did not create. A standing
// temp the save may replace has been removed before (archive::check_standing_temps).
[[nodiscard]] int create_for_write(const std::filesystem::path& path)
{
	const int fd = ::open(path.c_str(), O_WRONLY | O_CREAT | O_EXCL | O_CLOEXEC | O_NOFOLLOW, 0666);
	if (fd < 0)
	{
		throw_errno("create", path, errno);
	}
	return fd;
}

// write(2) may take fewer bytes than asked and be interrupted; both are retried. Only an error fails.
void write_all(int out, const std::filesystem::path& path, std::span<const std::uint8_t> bytes)
{
	const phase_timer timer(phase::write, bytes.size());
	std::size_t done = 0;
	while (done < bytes.size())
	{
		const std::size_t want = std::min(bytes.size() - done, write_chunk);
		const ssize_t wrote = ::write(out, bytes.data() + done, want);
		if (wrote < 0)
		{
			if (errno == EINTR)
			{
				continue;
			}
			throw_errno("write", path, errno);
		}
		if (wrote == 0)
		{
			throw std::runtime_error(std::format("hba: short write to {} ({} of {} bytes)", detail::path_text(path), done,
			                                     bytes.size()));
		}
		done += static_cast<std::size_t>(wrote);
	}
}

void flush_to_device(int out, const std::filesystem::path& path)
{
	if (::fsync(out) != 0)
	{
		throw_errno("flush to device", path, errno);
	}
}

[[nodiscard]] int open_for_proof(const std::filesystem::path& path)
{
	const int fd = ::open(path.c_str(), O_RDONLY | O_CLOEXEC | O_NOFOLLOW);
	if (fd < 0)
	{
		throw_errno("re-open for the re-read proof", path, errno);
	}
	return fd;
}

[[nodiscard]] std::uint64_t size_for_proof(int in, const std::filesystem::path& path)
{
	struct stat info{};
	if (::fstat(in, &info) != 0)
	{
		throw_errno("size for the re-read proof", path, errno);
	}
	return static_cast<std::uint64_t>(info.st_size);
}

// Reads want bytes unless the file ends first; returns how many it got.
[[nodiscard]] std::size_t read_for_proof(int in, const std::filesystem::path& path, std::uint8_t* into,
                                         std::size_t want)
{
	std::size_t got = 0;
	while (got < want)
	{
		const ssize_t now = ::read(in, into + got, want - got);
		if (now < 0)
		{
			if (errno == EINTR)
			{
				continue;
			}
			throw_errno("re-read", path, errno);
		}
		if (now == 0)
		{
			break;
		}
		got += static_cast<std::size_t>(now);
	}
	return got;
}

#endif

// ---- Shared: the writer and the re-read proof.

template <typename native_handle>
void write_zeros(native_handle out, const std::filesystem::path& path, std::uint64_t count)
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
	file_handle in(open_for_proof(path));
	const std::uint64_t on_disk = size_for_proof(in.get(), path);
	if (on_disk != file_size)
	{
		throw std::runtime_error(std::format("hba: re-read proof failed for {}: {} bytes on disk, {} written",
		                                     detail::path_text(path), on_disk, file_size));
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
			const std::size_t want = static_cast<std::size_t>(std::min<std::uint64_t>(count - done, proof_chunk));
			std::size_t got = 0;
			{
				const phase_timer timer(phase::reread, want);
				got = read_for_proof(in.get(), path, buffer.data(), want);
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

// ---- Platform: the swap and the test hooks.

#ifdef _WIN32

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

#else // POSIX

// A Debug-build environment variable's value; empty when unset (and always empty in Release).
[[nodiscard]] std::string test_env([[maybe_unused]] const char* name)
{
#ifdef DEF_CLAUDE_TESTING
	const char* value = std::getenv(name);
	return value == nullptr ? std::string() : std::string(value);
#else
	return {};
#endif
}

// Debug-only test hook, as on Windows: HBA_TEST_NO_POSIX_RENAME=1 makes the swap behave as on a file
// system that cannot replace an open file, so before_fallback runs first. rename(2) itself is the
// same either way: POSIX has no other replacing rename to fall back to.
[[nodiscard]] bool test_no_posix_rename()
{
	return test_env("HBA_TEST_NO_POSIX_RENAME") == "1";
}

// Debug-only test hook, POSIX only: HBA_TEST_REFUSE_SWAP=<absolute final path> fails the swap onto
// that path with EBUSY. On Windows the selftest makes a swap fail by holding the file open without
// FILE_SHARE_DELETE; rename(2) replaces a file whatever holds it, so this stands in for that.
[[nodiscard]] bool test_refuse_swap(const std::filesystem::path& final_path)
{
	const std::string refused = test_env("HBA_TEST_REFUSE_SWAP");
	return !refused.empty() && refused == detail::path_text(std::filesystem::absolute(final_path).lexically_normal());
}

// A file that something else holds for a moment can show up as one of these on a network or
// Windows-backed file system (WSL DrvFs over a Windows sharing conflict); it is worth waiting out.
[[nodiscard]] bool is_transient(int error)
{
	return error == EBUSY || error == EACCES || error == ETXTBSY;
}

// The rename is only durable once the folder that holds the name is flushed too. This runs after
// the rename has happened, so it can only make the swap more durable, never undo it: it is best
// effort, and a file system that cannot flush a folder (EINVAL and the like) is not an error. The
// spec's guarantee is against process death; power loss is outside it either way.
void flush_folder(const std::filesystem::path& final_path)
{
	const std::filesystem::path folder =
		final_path.has_parent_path() ? final_path.parent_path() : std::filesystem::path(".");
	const int fd = ::open(folder.c_str(), O_RDONLY | O_DIRECTORY | O_CLOEXEC);
	if (fd >= 0)
	{
		(void)::fsync(fd);
		::close(fd);
	}
}

#endif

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
	file_handle out(create_for_write(path)); // throws before the file is ours when it cannot be created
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
			flush_to_device(out.get(), path);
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

#ifdef _WIN32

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

#else // POSIX

// rename(2) is one atomic step that replaces final_path whether or not anything holds it open;
// a reader holding the old file keeps reading the old bytes (the Windows POSIX-semantics rename
// does the same). There is no weaker fallback to take, so before_fallback runs only under the
// Debug hook that stands in for a file system without a replacing rename.
void swap_durable(const std::filesystem::path& tmp, const std::filesystem::path& final_path,
                  const std::function<void()>& before_fallback)
{
	const phase_timer timer(phase::swap);
	int error = 0;
	for (int attempt = 1;; ++attempt)
	{
		if (test_refuse_swap(final_path))
		{
			error = EBUSY;
			break; // what a held file does on Windows, after its retries
		}
		if (test_no_posix_rename() && before_fallback)
		{
			before_fallback();
		}
		if (::rename(tmp.c_str(), final_path.c_str()) == 0)
		{
			flush_folder(final_path);
			return;
		}
		error = errno;
		if (!is_transient(error) || attempt >= swap_attempts)
		{
			break;
		}
		std::this_thread::sleep_for(swap_retry_delay);
	}
	throw std::runtime_error(std::format("hba: cannot replace {} ({}); it is unchanged", detail::path_text(final_path),
	                                     errno_text(error)));
}

void test_pause_between_swaps()
{
	const std::string value = test_env("HBA_TEST_SWAP_PAUSE_MS");
	if (value.empty())
	{
		return;
	}
	const unsigned long milliseconds = std::strtoul(value.c_str(), nullptr, 10);
	if (milliseconds > 0)
	{
		std::this_thread::sleep_for(std::chrono::milliseconds(milliseconds));
	}
}

// unlink(2) never removes a folder, as DeleteFileW never does.
bool remove_file_quietly(const std::filesystem::path& path)
{
	return ::unlink(path.c_str()) == 0;
}

#endif

std::string path_text(const std::filesystem::path& path)
{
	const std::u8string utf8 = path.u8string();
	return std::string(utf8.begin(), utf8.end());
}

std::vector<std::filesystem::path> sidecars_with_temps(const std::filesystem::path& primary)
{
	// Native names throughout (wide on Windows): a narrow conversion throws on any name outside the
	// code page (a file named in another script beside the archive, or the archive's own name).
	// Matched without case, as the Windows file system matches the names a save writes and its
	// sweep removes. POSIX names are bytes, and the match ignores ASCII case only: on a case-blind
	// file system (WSL DrvFs, macOS) that is the match the file system makes; on a case-sensitive
	// one it can only find more standing temps, never fewer, so a save refuses rather than check less.
	using native_char = std::filesystem::path::value_type;
	using native_view = std::basic_string_view<native_char>;
	const std::filesystem::path::string_type prefix =
		primary.filename().native() + std::filesystem::path::string_type(1, native_char('p'));
	const std::filesystem::path::string_type suffix_text = std::filesystem::path(".tmp").native();
	const native_view suffix = suffix_text;
#ifdef _WIN32
	const auto same = [](std::wstring_view a, std::wstring_view b)
	{
		return a.size() == b.size() &&
		       CompareStringOrdinal(a.data(), static_cast<int>(a.size()), b.data(), static_cast<int>(b.size()), TRUE) ==
		           CSTR_EQUAL;
	};
#else
	const auto same = [](std::string_view a, std::string_view b)
	{
		const auto lower = [](char c) { return c >= 'A' && c <= 'Z' ? static_cast<char>(c - 'A' + 'a') : c; };
		return std::ranges::equal(a, b, [&](char x, char y) { return lower(x) == lower(y); });
	};
#endif
	const std::filesystem::path folder = primary.has_parent_path() ? primary.parent_path() : std::filesystem::path(".");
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
		const std::filesystem::path::string_type name = it->path().filename().native();
		if (name.size() <= prefix.size() + suffix.size() ||
		    !same(native_view(name).substr(0, prefix.size()), prefix) ||
		    !same(native_view(name).substr(name.size() - suffix.size()), suffix))
		{
			continue;
		}
		const native_view digits = native_view(name).substr(prefix.size(), name.size() - prefix.size() - suffix.size());
		if (std::ranges::all_of(digits, [](native_char c) { return c >= native_char('0') && c <= native_char('9'); }))
		{
			std::filesystem::path sidecar = primary;
			sidecar += std::filesystem::path::string_type(1, native_char('p'));
			sidecar += std::filesystem::path::string_type(digits);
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
