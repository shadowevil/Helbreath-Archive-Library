#pragma once

#include <chrono>
#include <cstddef>
#include <cstdint>

// Internal half of include/hba/profile.h: a scope timer the library's read and save paths wrap
// around each phase. When timing is off (the default) a phase_timer does nothing but one atomic load.

namespace hb::hba::detail
{

enum class phase : std::size_t
{
	read,       // bytes read from an archive file
	decrypt,
	decompress,
	hash,       // content hash (the read-side check, and a new payload's hash on save)
	verify,     // a save's check of the blobs it copies: its wall time, the phases inside it not counted
	compress,
	encrypt,
	assemble,   // building trailer sections and output buffers in memory
	write,      // WriteFile into the ".tmp"
	flush,      // FlushFileBuffers
	reread,     // the re-read proof
	swap,       // the replacing rename
	count,
};

// False while timing is off, and on a thread that holds a phase_timing_pause.
[[nodiscard]] bool phase_timing_enabled();
void add_phase_time(phase which, std::chrono::steady_clock::duration elapsed, std::uint64_t bytes);

class phase_timer
{
public:
	explicit phase_timer(phase which, std::uint64_t bytes = 0)
		: m_which(which), m_bytes(bytes), m_enabled(phase_timing_enabled())
	{
		if (m_enabled)
		{
			m_start = std::chrono::steady_clock::now();
		}
	}
	~phase_timer()
	{
		if (m_enabled)
		{
			add_phase_time(m_which, std::chrono::steady_clock::now() - m_start, m_bytes);
		}
	}
	phase_timer(const phase_timer&) = delete;
	phase_timer& operator=(const phase_timer&) = delete;

	// For a phase whose size is only known once it has run.
	void set_bytes(std::uint64_t bytes) { m_bytes = bytes; }

private:
	phase m_which;
	std::uint64_t m_bytes;
	bool m_enabled;
	std::chrono::steady_clock::time_point m_start{};
};

// While one lives, the phase timers started on its thread record nothing. A save's verify pass runs
// on several threads and is reported as one phase, its wall time, so the reads and decodes inside it
// are not added a second time.
class phase_timing_pause
{
public:
	phase_timing_pause();
	~phase_timing_pause();
	phase_timing_pause(const phase_timing_pause&) = delete;
	phase_timing_pause& operator=(const phase_timing_pause&) = delete;
};

} // namespace hb::hba::detail
