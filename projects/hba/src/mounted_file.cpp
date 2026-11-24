#include "mounted_file.h"

#include "durable_file.h" // detail::path_text: error text that never throws on a name
#include "phase_timer.h"

#include <algorithm>
#include <cerrno>
#include <cstring>
#include <format>
#include <stdexcept>
#include <string_view>
#include <system_error>

// File IO for mounts, one backend per platform in this file: on Windows an overlapped read handle
// and positional reads; elsewhere a POSIX descriptor and pread(2). codec.cpp (AES-GCM) and
// durable_file.cpp (the atomic save) are split the same way.
#ifdef _WIN32
#include <windows.h>
#else
#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>
#endif

#ifdef _WIN32

namespace hb::hba::detail
{

namespace
{

constexpr std::size_t read_chunk = 1u << 30; // ReadFile takes a DWORD length

// Which file a handle holds: the volume serial and the file id. FileIdInfo gives the 128-bit id
// (unique on ReFS too); older or simpler file systems fall back to the 64-bit file index.
struct file_identity
{
	std::uint64_t volume = 0;
	std::array<std::uint8_t, 16> id{};
};

[[nodiscard]] bool identify(HANDLE handle, file_identity& out)
{
	FILE_ID_INFO info{};
	if (GetFileInformationByHandleEx(handle, FileIdInfo, &info, sizeof(info)))
	{
		out.volume = info.VolumeSerialNumber;
		static_assert(sizeof(info.FileId.Identifier) == 16);
		std::memcpy(out.id.data(), info.FileId.Identifier, out.id.size());
		return true;
	}
	BY_HANDLE_FILE_INFORMATION basic{};
	if (GetFileInformationByHandle(handle, &basic))
	{
		out.volume = basic.dwVolumeSerialNumber;
		const std::uint64_t index = (static_cast<std::uint64_t>(basic.nFileIndexHigh) << 32) | basic.nFileIndexLow;
		out.id.fill(0);
		std::memcpy(out.id.data(), &index, sizeof(index));
		return true;
	}
	return false;
}

// Owns a handle that is closed on scope exit (an event, or a short-lived file handle).
class scoped_handle
{
public:
	explicit scoped_handle(HANDLE handle) : m_handle(handle) {}
	~scoped_handle()
	{
		if (m_handle != nullptr && m_handle != INVALID_HANDLE_VALUE)
		{
			CloseHandle(m_handle);
		}
	}
	scoped_handle(const scoped_handle&) = delete;
	scoped_handle& operator=(const scoped_handle&) = delete;

	[[nodiscard]] HANDLE get() const { return m_handle; }

private:
	HANDLE m_handle;
};

[[noreturn]] void throw_read_failed(const std::filesystem::path& path, DWORD error)
{
	throw std::runtime_error(std::format("hba: read failed for {} (Win32 error {})", detail::path_text(path), error));
}

} // namespace

mounted_file::mounted_file(const std::filesystem::path& path) : m_path(path), m_handle(INVALID_HANDLE_VALUE)
{
	// Read and delete sharing, no write sharing: see the header. Overlapped, so positional reads
	// from several threads do not queue on the file object's lock the way a synchronous handle's do.
	const HANDLE handle = CreateFileW(path.c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_DELETE, nullptr,
	                                  OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL | FILE_FLAG_OVERLAPPED, nullptr);
	if (handle == INVALID_HANDLE_VALUE)
	{
		const DWORD error = GetLastError();
		throw std::runtime_error(std::format("hba: cannot open {} (Win32 error {}{})", detail::path_text(path), error,
		                                     error == ERROR_SHARING_VIOLATION
		                                         ? ", another process has it open for writing"
		                                         : ""));
	}
	m_handle = handle;
	LARGE_INTEGER size{};
	if (!GetFileSizeEx(handle, &size))
	{
		const DWORD error = GetLastError();
		CloseHandle(handle);
		throw std::runtime_error(std::format("hba: cannot size {} (Win32 error {})", detail::path_text(path), error));
	}
	m_size = static_cast<std::uint64_t>(size.QuadPart);
	file_identity identity;
	m_identified = identify(handle, identity);
	m_volume_serial = identity.volume;
	m_file_id = identity.id;
}

mounted_file::~mounted_file()
{
	release();
}

void mounted_file::release()
{
	const HANDLE handle = static_cast<HANDLE>(m_handle.exchange(INVALID_HANDLE_VALUE));
	if (handle != INVALID_HANDLE_VALUE)
	{
		CloseHandle(handle);
	}
}

bool mounted_file::released() const
{
	return static_cast<HANDLE>(m_handle.load()) == INVALID_HANDLE_VALUE;
}

void mounted_file::read_at(std::uint64_t offset, std::span<std::uint8_t> out) const
{
	if (out.empty())
	{
		return;
	}
	const HANDLE handle = static_cast<HANDLE>(m_handle.load());
	if (handle == INVALID_HANDLE_VALUE)
	{
		throw std::runtime_error(std::format(
			"hba: {} is no longer held open: a save replaced it on a file system that cannot replace an open "
			"file; open the archive again",
			detail::path_text(m_path)));
	}
	const phase_timer timer(phase::read, out.size());
	// Each call waits on its own event: calls on other threads may be in flight on the same handle.
	const scoped_handle done(CreateEventW(nullptr, TRUE, FALSE, nullptr));
	if (done.get() == nullptr)
	{
		throw_read_failed(m_path, GetLastError());
	}
	std::size_t total = 0;
	while (total < out.size())
	{
		const DWORD want = static_cast<DWORD>(std::min(out.size() - total, read_chunk));
		const std::uint64_t at = offset + total;
		OVERLAPPED request{};
		request.Offset = static_cast<DWORD>(at & 0xFFFFFFFFu);
		request.OffsetHigh = static_cast<DWORD>(at >> 32);
		request.hEvent = done.get();
		if (!ReadFile(handle, out.data() + total, want, nullptr, &request) && GetLastError() != ERROR_IO_PENDING)
		{
			throw_read_failed(m_path, GetLastError());
		}
		DWORD got = 0;
		if (!GetOverlappedResult(handle, &request, &got, TRUE))
		{
			throw_read_failed(m_path, GetLastError());
		}
		if (got != want)
		{
			throw std::runtime_error(std::format("hba: short read from {} ({} of {} bytes at offset {})",
			                                     detail::path_text(m_path), got, want, at));
		}
		total += got;
	}
}

bool mounted_file::still_at_path() const
{
	if (!m_identified)
	{
		return true; // no file id to compare: the callers' length checks still apply
	}
	// Attribute access only, which no sharing mode can refuse.
	const scoped_handle probe(CreateFileW(m_path.c_str(), FILE_READ_ATTRIBUTES,
	                                      FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr,
	                                      OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr));
	if (probe.get() == INVALID_HANDLE_VALUE)
	{
		return false; // deleted, or replaced and not there yet
	}
	file_identity identity;
	return identify(probe.get(), identity) && identity.volume == m_volume_serial && identity.id == m_file_id;
}

} // namespace hb::hba::detail

#else // POSIX

namespace hb::hba::detail
{

namespace
{

constexpr std::size_t read_chunk = 1u << 30; // pread moves at most about 2 GiB per call on Linux

[[nodiscard]] std::string errno_text(int error)
{
	return std::format("errno {}: {}", error, std::generic_category().message(error));
}

[[noreturn]] void throw_read_failed(const std::filesystem::path& path, int error)
{
	throw std::runtime_error(std::format("hba: read failed for {} ({})", detail::path_text(path), errno_text(error)));
}

// Which file a name or descriptor refers to: the device and the inode number.
void identify(const struct stat& info, std::uint64_t& volume, std::array<std::uint8_t, 16>& id)
{
	volume = static_cast<std::uint64_t>(info.st_dev);
	const std::uint64_t inode = static_cast<std::uint64_t>(info.st_ino);
	id.fill(0);
	std::memcpy(id.data(), &inode, sizeof(inode));
}

} // namespace

mounted_file::mounted_file(const std::filesystem::path& path) : m_path(path), m_handle(-1)
{
	const int fd = ::open(path.c_str(), O_RDONLY | O_CLOEXEC);
	if (fd < 0)
	{
		const int error = errno;
		throw std::runtime_error(std::format("hba: cannot open {} ({})", detail::path_text(path), errno_text(error)));
	}
	struct stat info{};
	if (::fstat(fd, &info) != 0)
	{
		const int error = errno;
		::close(fd);
		throw std::runtime_error(std::format("hba: cannot size {} ({})", detail::path_text(path), errno_text(error)));
	}
	// open(2) also opens a directory for reading, which CreateFileW refuses: only a regular file is
	// an archive volume.
	if (!S_ISREG(info.st_mode))
	{
		::close(fd);
		throw std::runtime_error(std::format("hba: cannot open {} (not a regular file)", detail::path_text(path)));
	}
	m_handle = fd;
	m_size = static_cast<std::uint64_t>(info.st_size);
	m_identified = true;
	identify(info, m_volume_serial, m_file_id);
}

mounted_file::~mounted_file()
{
	release();
}

void mounted_file::release()
{
	const int fd = m_handle.exchange(-1);
	if (fd >= 0)
	{
		::close(fd);
	}
}

bool mounted_file::released() const
{
	return m_handle.load() < 0;
}

void mounted_file::read_at(std::uint64_t offset, std::span<std::uint8_t> out) const
{
	if (out.empty())
	{
		return;
	}
	const int fd = m_handle.load();
	if (fd < 0)
	{
		throw std::runtime_error(std::format(
			"hba: {} is no longer held open: a save replaced it on a file system that cannot replace an open "
			"file; open the archive again",
			detail::path_text(m_path)));
	}
	const phase_timer timer(phase::read, out.size());
	// pread(2) takes its own offset and leaves the descriptor's alone, so reads on several threads
	// run in parallel. A short count is not an error (a regular file seldom gives one); only end of
	// file, a count of 0, is.
	std::size_t total = 0;
	while (total < out.size())
	{
		const std::size_t want = std::min(out.size() - total, read_chunk);
		const std::uint64_t at = offset + total;
		const ssize_t got = ::pread(fd, out.data() + total, want, static_cast<off_t>(at));
		if (got < 0)
		{
			if (errno == EINTR)
			{
				continue;
			}
			throw_read_failed(m_path, errno);
		}
		if (got == 0)
		{
			throw std::runtime_error(std::format("hba: short read from {} ({} of {} bytes at offset {})",
			                                     detail::path_text(m_path), total, out.size(), offset));
		}
		total += static_cast<std::size_t>(got);
	}
}

bool mounted_file::still_at_path() const
{
	struct stat info{};
	if (::stat(m_path.c_str(), &info) != 0)
	{
		return false; // deleted, or replaced and not there yet
	}
	std::uint64_t volume = 0;
	std::array<std::uint8_t, 16> id{};
	identify(info, volume, id);
	return volume == m_volume_serial && id == m_file_id;
}

} // namespace hb::hba::detail

#endif
