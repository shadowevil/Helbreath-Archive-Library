#include "hba/profile.h"

#include "phase_timer.h"

#include <array>
#include <atomic>

namespace hb::hba
{

namespace
{

constexpr std::size_t phase_count = static_cast<std::size_t>(detail::phase::count);

constexpr std::array<std::string_view, phase_count> phase_names = {
	"read", "decrypt", "decompress", "hash", "verify", "compress", "encrypt", "assemble", "write", "flush", "reread", "swap"};

struct phase_total
{
	std::atomic<std::uint64_t> nanoseconds{0};
	std::atomic<std::uint64_t> bytes{0};
	std::atomic<std::uint64_t> calls{0};
};

std::atomic<bool> timing_enabled{false};
std::array<phase_total, phase_count> totals;
thread_local int timing_paused = 0; // phase_timing_pause objects alive on this thread

} // namespace

namespace detail
{

bool phase_timing_enabled()
{
	return timing_enabled.load(std::memory_order_relaxed) && timing_paused == 0;
}

phase_timing_pause::phase_timing_pause()
{
	++timing_paused;
}

phase_timing_pause::~phase_timing_pause()
{
	--timing_paused;
}

void add_phase_time(phase which, std::chrono::steady_clock::duration elapsed, std::uint64_t bytes)
{
	phase_total& total = totals[static_cast<std::size_t>(which)];
	total.nanoseconds.fetch_add(
		static_cast<std::uint64_t>(std::chrono::duration_cast<std::chrono::nanoseconds>(elapsed).count()),
		std::memory_order_relaxed);
	total.bytes.fetch_add(bytes, std::memory_order_relaxed);
	total.calls.fetch_add(1, std::memory_order_relaxed);
}

} // namespace detail

void set_phase_timing(bool enabled)
{
	if (enabled)
	{
		for (phase_total& total : totals)
		{
			total.nanoseconds.store(0, std::memory_order_relaxed);
			total.bytes.store(0, std::memory_order_relaxed);
			total.calls.store(0, std::memory_order_relaxed);
		}
	}
	timing_enabled.store(enabled, std::memory_order_relaxed);
}

std::vector<phase_time> phase_times()
{
	std::vector<phase_time> out(phase_count);
	for (std::size_t i = 0; i < phase_count; ++i)
	{
		out[i].name = phase_names[i];
		out[i].milliseconds = static_cast<double>(totals[i].nanoseconds.load(std::memory_order_relaxed)) / 1.0e6;
		out[i].bytes = totals[i].bytes.load(std::memory_order_relaxed);
		out[i].calls = totals[i].calls.load(std::memory_order_relaxed);
	}
	return out;
}

} // namespace hb::hba
