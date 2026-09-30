"""Bake the ticket viewer's app icons: a Visual Studio blue square with "HBA" in a pixel font.

    python tools/tickets/make_icons.py

Writes tools/tickets/icons/{icon-192,icon-512,apple-touch-icon}.png (stdlib only, no downloads)
and reports what the bake cost (time and bytes), as every derived bake must.
"""

import os
import struct
import sys
import time
import zlib

icons_dir = os.path.join(os.path.dirname(os.path.abspath(__file__)), "icons")
# name -> edge in pixels: the two manifest sizes plus the 180 px iOS home-screen icon.
icon_sizes = {"icon-192.png": 192, "icon-512.png": 512, "apple-touch-icon.png": 180}
background = (0x00, 0x7a, 0xcc)
foreground = (0xff, 0xff, 0xff)
# 5 x 7 glyphs; "#" is ink.
glyphs = {
	"H": ["#...#", "#...#", "#...#", "#####", "#...#", "#...#", "#...#"],
	"B": ["####.", "#...#", "#...#", "####.", "#...#", "#...#", "####."],
	"A": [".###.", "#...#", "#...#", "#####", "#...#", "#...#", "#...#"],
}
text = "HBA"
glyph_width = 5
glyph_height = 7
glyph_gap = 1
# The text spans this share of the edge, inside the maskable-icon safe zone (the central 80%).
text_width_share = 0.56
png_signature = b"\x89PNG\r\n\x1a\n"
compression_level = 9


def ink_mask(size):
	columns = len(text) * glyph_width + (len(text) - 1) * glyph_gap
	cell = max(1, int(size * text_width_share / columns))
	left = (size - columns * cell) // 2
	top = (size - glyph_height * cell) // 2
	mask = set()
	for index, letter in enumerate(text):
		origin = left + index * (glyph_width + glyph_gap) * cell
		for row, line in enumerate(glyphs[letter]):
			for column, mark in enumerate(line):
				if mark == "#":
					for y in range(top + row * cell, top + (row + 1) * cell):
						for x in range(origin + column * cell, origin + (column + 1) * cell):
							mask.add((x, y))
	return mask


def chunk(kind, data):
	body = kind + data
	return struct.pack(">I", len(data)) + body + struct.pack(">I", zlib.crc32(body) & 0xffffffff)


def png_bytes(size):
	mask = ink_mask(size)
	rows = bytearray()
	for y in range(size):
		rows.append(0)
		for x in range(size):
			rows.extend(foreground if (x, y) in mask else background)
	header = struct.pack(">IIBBBBB", size, size, 8, 2, 0, 0, 0)
	return (png_signature + chunk(b"IHDR", header) + chunk(b"IDAT", zlib.compress(bytes(rows), compression_level))
		+ chunk(b"IEND", b""))


def main():
	os.makedirs(icons_dir, exist_ok=True)
	total_bytes = 0
	started = time.perf_counter()
	for name, size in icon_sizes.items():
		data = png_bytes(size)
		with open(os.path.join(icons_dir, name), "wb") as handle:
			handle.write(data)
		total_bytes += len(data)
		print("wrote icons/{} ({}x{}, {} bytes)".format(name, size, size, len(data)))
	elapsed_ms = (time.perf_counter() - started) * 1000.0
	print("bake cost: {:.0f} ms, {} bytes for {} icons".format(elapsed_ms, total_bytes, len(icon_sizes)))
	return 0


if __name__ == "__main__":
	sys.exit(main())
