#pragma once

#include <array>
#include <atomic>
#include <cstdint>
#include <filesystem>
#include <span>

// One volume file of an archive read from disk (the primary .hba or a .hbapN sidecar), held open
// for as long as an archive object refers to it, so the archive reads one snapshot (HBA-0026) and a
// save can copy stored blobs out of it (HBA-0036). Internal to the library: not part of the public
// include/hba/ API.
//
// The handle shares read and delete, never write. So the file can still be replaced or deleted by
// name, by another process or by this one: a save swaps its new file in with a POSIX-semantics
// rename (durable_file.cpp), and this handle keeps reading the old file's bytes until it closes.
// Nothing can write into the file in place while it is held; such an open fails with a sharing
// violation. The one save it blocks is the MoveFileExW fallback, used on file systems without
// POSIX rename: that save fails cleanly, and the file is unchanged.
//
// On POSIX the handle is a plain O_RDONLY descriptor. rename(2) replaces a file whatever holds it
// open and this descriptor keeps reading the old file, as on Windows; but POSIX has no sharing
// modes, so nothing stops another program writing into the file in place while it is held. Such a
// write is caught by the size and content-hash checks every read makes, never misread.

namespace hb::hba::detail
{

class mounted_file
{
public:
	// Opens path for reading. Throws std::runtime_error when it cannot: missing, or held open for
	// writing by another process.
	explicit mounted_file(const std::filesystem::path& path);
	~mounted_file();
	mounted_file(const mounted_file&) = delete;
	mounted_file& operator=(const mounted_file&) = delete;

	[[nodiscard]] const std::filesystem::path& path() const { return m_path; }

	// Size in bytes, taken at open. It cannot change while the file is held (no write sharing).
	[[nodiscard]] std::uint64_t size() const { return m_size; }

	// Reads exactly out.size() bytes starting at offset. Positional, so it is safe from several
	// threads at once, and their reads run in parallel. Throws std::runtime_error on failure, on
	// a short read, or once the file has been released.
	void read_at(std::uint64_t offset, std::span<std::uint8_t> out) const;

	// Closes the handle early; every later read_at throws. Only a save does this, to its own
	// archive's files, and only where the file system cannot replace a file that is held open
	// (see archive::save_split). A mount()ed archive never saves, so its files are never released.
	void release();
	[[nodiscard]] bool released() const;

	// True while path() still names the file this handle holds; false once that name has been
	// replaced or deleted. mount() uses it to catch a save that swapped files while it opened them.
	[[nodiscard]] bool still_at_path() const;

private:
	std::filesystem::path m_path;
#ifdef _WIN32
	std::atomic<void*> m_handle;            // Win32 HANDLE, opened overlapped; invalid once released
#else
	std::atomic<int> m_handle;              // POSIX file descriptor; -1 once released
#endif
	std::uint64_t m_size = 0;
	bool m_identified = false;              // false when the file system gave no file id
	std::uint64_t m_volume_serial = 0;      // with m_file_id: which file the handle holds (POSIX: st_dev)
	std::array<std::uint8_t, 16> m_file_id{}; // POSIX: st_ino in the first 8 bytes
};

} // namespace hb::hba::detail
