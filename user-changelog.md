## Stricter, safer archives: damaged or unsafe archives are refused at open, saves protect interrupted work, extract cannot escape its folder, and both CLIs match command for command

**Fixed**
- Opening an archive now rejects damaged or unsupported headers and index records with a `corrupt archive:` message instead of failing later on a read.
- Entry paths that could climb out of a folder, name a drive or a Windows device (`CON`, `aux.txt`, `CON .txt`), or carry control characters are refused when added or moved, and archives holding one are rejected at open.
- `extract-all` can no longer write outside its output folder, including through a link or junction placed inside it.
- A save refuses to overwrite leftover files from an interrupted save unless the archive it replaces checks out completely, and tells you to run `finish-save`.
- Re-saving a split set that records no part size is refused instead of quietly writing one large file.
- Entries that share the same bytes stay shared after a re-save or compact, so archives no longer grow.
- A wrong key is refused up front on every command of both CLIs, also for archives with an encrypted dictionary.
- Opening a split set while another program re-saves it no longer fails at random in Hba.Core; it waits briefly and retries.
- zstd frames written without a declared size are read, and zstd errors name the entry.

**Added**
- `hbacs` gains `move`, `compact` and `extract-all`, and both CLIs accept `--recompress` and `--level N` on saving commands.
- `split` and `stats` report the largest volume, also in their JSON output.
- Both libraries can tell you the smallest workable part size for a split, and a too-small part size is refused with that number.

**Changed**
- Hba.Core saves use about a quarter of the memory per entry and run about 28% faster on very large archives.
- `train-dict` uses far less memory (456 to 144 MB on the largest game archive) and runs faster.
- Compression levels outside zstd's range are refused, and a changed compression choice re-encodes only the entries it affects.
- Programs that link the C++ library must rebuild: saving is no longer a const operation and the archive class layout changed.

Summary: Archives are now checked much more strictly when opened and saved, extracting is safe against hostile paths, and the C# tools catch up with the C++ ones, with lower memory use and no slower opens. (2026-10-31)
