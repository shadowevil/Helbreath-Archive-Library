## Hba.Core reads stay safe under concurrent unloads, and a header peek tells whether an archive is encrypted

### .NET

**Fixed**
- `Entry.Raw` could return null when `Unload` / `UnloadAll` ran on another thread mid-read. It now decodes into a local and publishes with `Interlocked.CompareExchange(ref _raw, decoded, null) ?? decoded`. Stress test (10 s, 3 readers, 2 unloaders): 34,051-36,988 nulls before, 0 after, Debug and Release (measured) (HBA-0056).
- `Entry.RawSize` could throw `NullReferenceException` under a concurrent `Unload`. It now reads the field once.

**Added**
- `Archive.PeekHeader(path)` and `HeaderInfo` (`IsArchive`, `Encrypted`, `HasDictionary`, `AnyEntryEncrypted`, `VersionMinor`): reads only the 128-byte header, with no key and no trailer; a non-HBA or short file gives `IsArchive = false`, and I/O errors throw (HBA-0055).
- `hbacs peek <archive> [--json]`.
- The `Entry` concurrency contract, as XML docs on `Raw`: reads are safe against each other, against unloads and against a save's rebind; the setter racing `Unload` or a save is not.

**Changed**
- `FinishSave.IsEncrypted` uses `PeekHeader`, so there is one header parser; behaviour unchanged.

### Project

**Changed**
- `docs/hba/toolkit.md`: `hbacs peek`, `PeekHeader`, and the `Entry` concurrency summary.
- Filed HBA-0053 to HBA-0059. HBA-0054 is decided: an API-only wrong-key check in both libraries, with no format change; the key-check value stays parked.

Summary: .NET fixes a null read under concurrent unloads and adds a key-free header peek, both requested by hba-workbench; toolkit.md follows. (2026-10-31)
