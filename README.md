# HBA archive toolkit

The `.hba` (Helbreath Archive, version 1) asset container format and its reference
tooling. HBA1 is a path-addressed, memory-map-friendly archive: a single directory of
uncompressed side-data pointing at a region of individually compressed (zstd, optional
shared dictionary) and optionally encrypted (AES-256-GCM) data blobs. It replaces the
legacy `.pak`/`.epak` pipeline. Content is hashed with XXH3-64 (names) and XXH3-128
(integrity).

The on-disk byte layout is the single source of truth in **`docs/hba/spec.md`**
(HTML mirror in `docs/hba/spec.html`). Toolkit architecture is `docs/hba/toolkit.md`;
the client asset conversion flow is `docs/hba/conversion.md`.

## What is here

Two independent implementations of the same spec, cross-validated by `tools/xcheck/xcheck.py`
(both CLIs over a fixed matrix, plus golden archives from each side):

- **C++ library `hb::hba`** (`projects/hba/`) - runtime-grade read / write / mount /
  compact, plus zstd and AEAD. This is what the game links.
- **C++ CLI `hbacli`** (`projects/hba/cli/`) - headless authoring / inspection and the
  cross-test harness. Links `hb::hba`.
- **C# library `Hba.Core`** (`projects/hbatool/Hba.Core/`) - independent implementation
  of the same bytes.
- **C# CLI `hbacs`** (`projects/hbatool/Hba.Cli/`) - headless authoring / inspection and
  the C# side of the cross-validation harness; also converts a client asset tree into the
  shipping `.hba` set (`hbacs convert-client`).

The Avalonia GUI (Hba.Workbench) lives in a separate repository (hba-workshop) and builds
`Hba.Core` from this repo's source through a local junction.

## Layout

    hba_full.slnx                  the solution: zstd + hb::hba + hbacli and the C# Core + Cli
    projects/hba/                  C++ static library hb::hba (+ cli/ for hbacli)
    projects/hbatool/Hba.Core/     C# library
    projects/hbatool/Hba.Cli/      C# CLI (hbacs)
    projects/props/common.props    shared MSBuild settings (C++)
    external/zstd/                 vendored zstd 1.5.6 (BSD)
    external/xxhash/               vendored xxHash single header (BSD-2)
    external/nlohmann_json/        vendored nlohmann/json (MIT), used by hbacli
    docs/hba/                      format spec + toolkit + conversion docs
    tools/                         ticket CLI + viewer, backup script (team workflow)
    CLAUDE.md, .claude/            team workflow for Claude Code sessions

## Build

Prerequisites: Visual Studio 2022/2026 with the C++ v143+ toolset (for the C++ side) and
the .NET 8 SDK (for the C# side).

C++ (from the repo root; `$(SolutionDir)` resolves the vendored `external/` and
`projects/props/`):

    MSBuild hba_full.slnx /p:Configuration=Debug /p:Platform=x64 /m

This builds the C# projects too. Outputs land in `build/bin/x64/debug/` (`hba.lib`,
`zstd.lib`, `hbacli.exe`). zstd is built optimized in Debug as well, since unoptimized
zstd decodes about 17x slower. Check an archive:

    build\bin\x64\debug\hbacli.exe verify <archive.hba>

C# only:

    dotnet build projects/hbatool/Hba.Core/Hba.Core.csproj -c Debug
    dotnet build projects/hbatool/Hba.Cli/Hba.Cli.csproj  -c Debug

`hba_full.slnx` opens the C++ and C# projects together in one IDE solution.

## License

See `LICENSE` (first-party HBA code, MIT placeholder - TODO finalize) and the bundled
third-party notices for zstd, xxHash, and nlohmann/json referenced there.
