// Minimal packer against the hb::hba write API (docs/hba/toolkit.md sect. 8).
// Builds an archive with one spritesheet, one image, one data and one audio entry, then
// saves it as a single file and as a spanned set. Compiled by the toolkit's checks.

#include <hba/archive.h>
#include <hba/codec.h>

#include <algorithm>
#include <cstdint>
#include <cstdio>
#include <exception>
#include <filesystem>
#include <string>
#include <utility>
#include <vector>

namespace
{

hb::hba::entry make_spritesheet()
{
	hb::hba::spritesheet_meta meta;
	meta.sheet_w = 64;
	meta.sheet_h = 32;
	meta.logical_w = 64;
	meta.logical_h = 32;
	// One frame per sprite cell: atlas rect plus the pivot (draw dest = anchor + pivot).
	meta.frames.push_back({0, 0, 32, 32, -16, -28});
	meta.frames.push_back({32, 0, 32, 32, -16, -28});

	hb::hba::entry item;
	item.path = "sprites/hero/walk";
	item.raw.assign(std::size_t{64} * 32 * 4, 0); // raw RGBA8, sheet_w * sheet_h * 4 bytes
	item.meta = std::move(meta);
	return item;
}

hb::hba::entry make_image()
{
	hb::hba::entry item;
	item.path = "ui/logo";
	item.raw.assign(std::size_t{16} * 16 * 4, 255); // raw RGBA8, width * height * 4 bytes
	item.meta = hb::hba::image_meta{16, 16, 16, 16};
	return item;
}

hb::hba::entry make_data(std::string path, std::string text)
{
	hb::hba::entry item;
	item.path = std::move(path);
	item.raw.assign(text.begin(), text.end()); // json, fonts, any bytes; meta stays monostate
	return item;
}

hb::hba::entry make_audio(std::vector<std::uint8_t> ogg_file)
{
	hb::hba::entry item;
	item.path = "sound/step";
	item.raw = std::move(ogg_file); // the original encoded file, stored as-is
	item.meta = hb::hba::audio_meta{44100, 2, hb::hba::audio_codec::ogg_vorbis, 0};
	item.compress = false; // already entropy-coded
	return item;
}

} // namespace

int main(int argc, char** argv)
{
	try
	{
		const std::filesystem::path out = argc > 1 ? argv[1] : "pack_example.hba";

		hb::hba::archive pack; // new, empty, random uuid
		pack.set_compression_level(hb::hba::default_zstd_level);
		pack.add(make_spritesheet());
		pack.add(make_image());
		pack.add(make_data("data/items.json", "{\"items\":[]}"));
		pack.add(make_audio({'O', 'g', 'g', 'S'}));
		pack.put(make_data("data/items.json", "{\"items\":[1]}")); // put replaces

		pack.save(out); // one file, atomic

		// The same content as a spanned set: primary + .hbapN sidecars, none above the cap
		// unless a single blob is larger than it.
		const std::filesystem::path spanned = out.string() + ".spanned.hba";
		const std::uint64_t cap = std::max<std::uint64_t>(pack.min_part_size_bytes(), 4096);
		const auto files = pack.save_split(spanned, cap);

		const auto check = hb::hba::archive::open(out); // full decode + content-hash check
		std::printf("saved %zu entries; spanned set has %zu file(s)\n", check.size(), files.size());
		return 0;
	}
	catch (const std::exception& error)
	{
		std::fprintf(stderr, "error: %s\n", error.what());
		return 1;
	}
}
