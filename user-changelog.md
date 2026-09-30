## zstd level 9 is the writer default, and the level is no longer part of the format

**Changed**
- Archives are saved at zstd level 9 by default instead of 19, so saves are 11-15x faster and archives about 8-10% larger.
- The compression level is now documented as the writer's choice: an archive written at any level reads back in both libraries and both CLIs.

Summary: Saving archives is much faster at a small cost in size, and existing archives read as before. (2026-09-30)
