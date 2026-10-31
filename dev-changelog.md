## Ticket system 1.3.0

### Project

**Changed**
- Ticket system 1.2.2 -> 1.3.0 from Ticket Master: numbered tag store (`tags.json` format 2, 14 tags, per-tag ticket counts unchanged), tickets hold tag ids, new `tools/tickets/author.py`, viewer API `tag_format` 2. 61 tickets converted (176 tag values) (HBA-0057).
- Rules doc and `tickets` skill take the 1.3.0 text (skill reviewed, PASS); hooks take the 8 changed 1.3.0 files (reviewed, PASS; self-test 382 assertions, 0 failures).
- `.gitignore`: `.claude/tickets/tags.json.lock`.

Summary: The ticket board moves to 1.3.0 with numbered tags; nothing changes for the libraries. (2026-10-31)

## Wrong-key check in both libraries, zero-length AEAD fix, Hba.Core concurrent-unload fix and header peek

### Native

**Fixed**
- Security: AES-256-GCM decrypt of a zero-length encrypted entry accepted any key; BCrypt was given a null buffer and skipped the tag check. It now passes a dummy buffer so the tag is always verified (HBA-0060). The C# path was reviewed and never had the fault.

**Added**
- `hb::hba::archive::verify_key() const` and `hb::hba::wrong_key_error : std::runtime_error`: trial-decrypts up to 3 of the smallest encrypted entries (stored_size, ties by path), AEAD only; throws if every probe fails the tag, returns if one passes, a non-tag failure stays an ordinary read error; returns at once for unencrypted archives, no encrypted entries, or an encrypted dictionary. Encryption state is read from the header as opened, not from settable state (HBA-0054).
- hbacli refuses a wrong key with `error: wrong key for <archive>`, exit 1, on `list`, `tree`, `inspect`, `stats`, `verify`, `extract`, `extract-all`, `train-dict` and the saving commands; a saving command leaves the file unchanged (HBA-0019). Selftest case 17 covers it.
- Private `src/aead_error.h` to tell a tag failure from other decrypt errors.

**Changed**
- No public layout or format change: `verify_key` and `wrong_key_error` are additive; consumers re-link only.

### .NET

**Added**
- `Archive.VerifyKey()` and `WrongKeyException : IOException` (with `ArchivePath`), same contract as native. Which entries are encrypted is decided from each entry's on-disk blob record, so setting `Encryption` before the call cannot skip the check. Cost 0.020-0.024 ms per call, median of 5, warm (measured); no entry is materialised; 0 errors in a 2 s run of 4 `VerifyKey` threads against 4 reader/unloader threads (measured) (HBA-0054).
- `hbacs` `list`, `tree`, `inspect`, `stats` and `verify` refuse a wrong key with the same message and exit 1 (HBA-0019).

**Changed**
- `Codec` keeps `AuthenticationTagMismatchException` as the `InnerException` of a decrypt failure, so a tag failure is told apart from other errors.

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
- `docs/hba/toolkit.md`: the wrong-key check and its two limits (three damaged smallest entries read as a wrong key; an archive with no encrypted entries cannot prove a key).
- xcheck Debug: 6244 checks, 6244 passed (measured).

Summary: Both libraries gain an opt-in wrong-key check and both CLIs refuse a wrong key up front; native fixes a zero-length AEAD entry that accepted any key; .NET fixes a null read under concurrent unloads and adds a key-free header peek, requested by hba-workbench. (2026-10-31)
