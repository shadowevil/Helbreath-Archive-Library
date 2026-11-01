namespace Hba.Core;

// Why FinishSave left a set as it was (spec sect. 8, "Finishing an interrupted save", step 2).
public enum FinishSaveRefusal
{
    NoTmp,              // (a) no candidate of the set is a ".tmp": there is no interrupted save to finish
    CurrentSetVerifies, // (b) the final files alone open and verify, so they are kept
    CandidatesInvalid,  // (c) the candidate set does not open or does not verify
    KeyRequired,        // the set is encrypted and no 32-byte key was given
}

// What FinishSave did. Finished: the candidate set was swapped into place and verifies from its final
// names. Otherwise Reason says which check refused, Detail says why, and nothing on disk was changed.
public sealed class FinishSaveResult
{
    public bool Finished { get; init; }
    public IReadOnlyList<string> Swapped { get; init; } = Array.Empty<string>(); // final paths, in swap order
    public IReadOnlyList<string> Removed { get; init; } = Array.Empty<string>(); // paths removed in step 4
    public FinishSaveRefusal? Reason { get; init; }
    public string? Detail { get; init; }
}

public sealed partial class Archive
{
    // Every ".tmp" standing next to the set whose primary is path: "path.tmp", then each
    // "<name>p<digits>.tmp" in its folder, found by listing the folder, so a ".tmp" past a gap in the
    // sidecar numbers (p1, p2, then p4.tmp) is found too (spec sect. 8: every file a save may write or
    // remove). Names match without case on Windows, as the file system does; each is returned as
    // path + "p" + digits + ".tmp", spelled as path is, not as on disk. These may be the kept new
    // volumes of an interrupted save, so a save refuses over them (CheckStandingTempFiles) and a tool
    // that fails to open or verify the set points at FinishSave when this is not empty. Nothing is
    // opened or read. A folder that cannot be listed throws IOException.
    public static IReadOnlyList<string> FindSaveTempFiles(string path)
    {
        var found = new List<string>();
        if (File.Exists(path + ".tmp")) found.Add(path + ".tmp");
        string full = Path.GetFullPath(path);
        string folder = Path.GetDirectoryName(full) ?? ".";
        if (!Directory.Exists(folder)) return found; // nothing can stand in a folder that is not there
        string prefix = Path.GetFileName(full) + "p";
        const string suffix = ".tmp";
        var comparison = OperatingSystem.IsWindows() ? StringComparison.OrdinalIgnoreCase : StringComparison.Ordinal;
        var sidecars = new List<(string Digits, string File)>();
        try
        {
            // The pattern only narrows the listing (on Windows it can also match short 8.3 names); each
            // name is matched exactly below.
            foreach (string file in Directory.EnumerateFiles(folder, "*" + suffix))
            {
                string name = Path.GetFileName(file);
                if (name.Length <= prefix.Length + suffix.Length ||
                    !name.StartsWith(prefix, comparison) || !name.EndsWith(suffix, comparison))
                {
                    continue;
                }
                string digits = name.Substring(prefix.Length, name.Length - prefix.Length - suffix.Length);
                if (digits.AsSpan().ContainsAnyExceptInRange('0', '9')) continue;
                sidecars.Add((digits, path + "p" + digits + suffix)); // named from the primary's spelling
            }
        }
        catch (Exception ex) when (ex is IOException or UnauthorizedAccessException)
        {
            throw new IOException($"cannot list {folder} to check for interrupted save files ({ex.Message}); nothing was written", ex);
        }
        // In sidecar order: by number (a shorter digit string first, then digit by digit).
        sidecars.Sort((a, b) => a.Digits.Length != b.Digits.Length
            ? a.Digits.Length.CompareTo(b.Digits.Length)
            : string.CompareOrdinal(a.Digits, b.Digits));
        foreach (var (_, file) in sidecars) found.Add(file);
        return found;
    }

    // Finishes a spanned (or single-file) save that was interrupted between its per-file swaps, from the
    // ".tmp" files the save kept (spec sect. 8, "Finishing an interrupted save"). This is the explicit
    // repair operation; Open and Save never rename a ".tmp" into place.
    //
    // The candidate for each file F of the set is F.tmp when it exists, else F; the candidate primary
    // defines the set (its parts table gives the sidecar count N). It proceeds only when (a) some
    // candidate is a ".tmp", (b) the final files alone fail to open or verify, and (c) the candidate set
    // opens (header, trailer hash, sidecar lengths measured on the candidates) and every entry verifies.
    // A refusal changes nothing and is returned, not thrown. Then each ".tmp" candidate is swapped over
    // its final name with the save's own replacing rename, sidecars beyond N (and their ".tmp") are
    // removed, and the set is verified again from its final names.
    //
    // A swap that fails, or a final verify that fails, throws: the message names the files already
    // swapped. The candidate set is the same before and after any swap, so calling FinishSave again
    // completes it.
    public static FinishSaveResult FinishSave(string path, ReadOnlySpan<byte> key = default)
    {
        static FinishSaveResult Refuse(FinishSaveRefusal reason, string detail) =>
            new() { Reason = reason, Detail = detail };

        byte[] keyBytes = key.ToArray();
        string primaryTmp = path + ".tmp";
        bool primaryIsTmp = File.Exists(primaryTmp);
        string candidatePrimary = primaryIsTmp ? primaryTmp : path;
        string Candidate(int k)
        {
            string sidecar = SidecarPath(path, k);
            return File.Exists(sidecar + ".tmp") ? sidecar + ".tmp" : sidecar;
        }

        // (a), first on names alone: no ".tmp" anywhere next to the set means none among the candidates.
        if (FindSaveTempFiles(path).Count == 0)
        {
            return Refuse(FinishSaveRefusal.NoTmp,
                $"no '.tmp' file stands next to {path} or its data parts, so there is no interrupted save to finish");
        }

        // Without the key neither set can be verified, and a current set that fails to open only for
        // want of it must not count as broken for (b).
        if (key.Length != Format.AeadKeySize && (IsEncrypted(candidatePrimary) || IsEncrypted(path)))
        {
            return Refuse(FinishSaveRefusal.KeyRequired,
                $"{path} is encrypted; its 32-byte key is needed to verify the set before anything is replaced");
        }

        // The candidate set: opened now for its sidecar count N and checked in (c) below.
        Archive? candidates = null;
        string? candidateError = null;
        try
        {
            candidates = Open(candidatePrimary, key, Candidate);
        }
        catch (Exception ex) // any failure to open is a failed check, whatever threw it
        {
            candidateError = $"{Path.GetFileName(candidatePrimary)}: {ex.Message}";
        }

        try
        {
            // The ".tmp" candidates, primary first, then sidecars 1..N. The set is unknown when the
            // candidate primary cannot be read; then the ".tmp" files found above stand for (a) and
            // (c) refuses.
            var swaps = new List<(string Final, string Tmp)>();
            int sidecarCount = candidates?._source?.VolumeCount - 1 ?? 0;
            if (primaryIsTmp) swaps.Add((path, primaryTmp));
            for (int k = 1; k <= sidecarCount; k++)
            {
                string sidecar = SidecarPath(path, k);
                if (File.Exists(sidecar + ".tmp")) swaps.Add((sidecar, sidecar + ".tmp"));
            }
            if (candidates != null && swaps.Count == 0)
            {
                return Refuse(FinishSaveRefusal.NoTmp,
                    $"no file of the set {path} (its primary and {sidecarCount} data part(s)) has a '.tmp'; the '.tmp' files beyond them belong to no set");
            }

            // (b) the final files alone.
            string? currentError = CheckSet(path, keyBytes);
            if (currentError == null)
            {
                return Refuse(FinishSaveRefusal.CurrentSetVerifies,
                    $"the set on disk ({path}) opens and verifies, so it is kept; its '.tmp' files are left over from a save stopped " +
                    "before its first swap, and the next save removes them");
            }

            // (c) the candidate set.
            if (candidates == null)
            {
                return Refuse(FinishSaveRefusal.CandidatesInvalid, $"the '.tmp' files do not form a complete set: {candidateError}");
            }
            var failures = candidates.Verify();
            if (failures.Count > 0)
            {
                return Refuse(FinishSaveRefusal.CandidatesInvalid,
                    $"the '.tmp' files do not form a verifying set: {failures.Count} entr{(failures.Count == 1 ? "y fails" : "ies fail")}, " +
                    $"first '{failures[0].Path}': {failures[0].Error}");
            }

            // Every check passed. The candidates' handles share delete, so they would not block the
            // renames, but nothing more is read through them.
            candidates.Dispose();
            candidates = null;

            var swapped = new List<string>();
            foreach (var (final, tmp) in swaps)
            {
                try
                {
                    DurableFile.Swap(tmp, final);
                }
                catch (Exception ex) when (ex is IOException or UnauthorizedAccessException)
                {
                    throw new IOException(
                        $"finish-save of {path} could not replace {Path.GetFileName(final)} ({ex.Message}). " +
                        $"Already swapped: {(swapped.Count == 0 ? "none" : string.Join(", ", swapped.Select(Path.GetFileName)))}. " +
                        "The remaining '.tmp' files are kept; running finish-save again completes the set.", ex);
                }
                swapped.Add(final);
            }

            // Step 4: sidecars beyond the candidate set, and their ".tmp", as a save's own sweep does.
            var removed = new List<string>();
            for (int k = sidecarCount + 1; ; k++)
            {
                bool any = false;
                foreach (string stale in new[] { SidecarPath(path, k), SidecarPath(path, k) + ".tmp" })
                {
                    if (!File.Exists(stale)) continue;
                    any = true;
                    try
                    {
                        File.Delete(stale);
                    }
                    catch (Exception ex) when (ex is IOException or UnauthorizedAccessException)
                    {
                        throw new IOException(
                            $"finish-save of {path} swapped {string.Join(", ", swapped.Select(Path.GetFileName))} but could not remove the " +
                            $"stale {Path.GetFileName(stale)} ({ex.Message}); every '.tmp' is in place (readers ignore a data part beyond the parts table), and the next save removes it", ex);
                    }
                    removed.Add(stale);
                }
                if (!any) break;
            }

            string? finalError = CheckSet(path, keyBytes);
            if (finalError != null)
            {
                throw new InvalidDataException(
                    $"finish-save of {path} swapped {string.Join(", ", swapped.Select(Path.GetFileName))} but the set does not verify " +
                    $"from its final names ({finalError}); running finish-save again completes it once the files are settled");
            }
            return new FinishSaveResult { Finished = true, Swapped = swapped, Removed = removed };
        }
        finally
        {
            candidates?.Dispose();
        }
    }

    // Opens a set and verifies every entry: null when it is whole, else the first error.
    private static string? CheckSet(string path, byte[] key)
    {
        try
        {
            using var arc = Open(path, key);
            var failures = arc.Verify();
            return failures.Count == 0 ? null : $"'{failures[0].Path}': {failures[0].Error}";
        }
        catch (Exception ex) // any failure to open is a failed check, whatever threw it
        {
            return ex.Message;
        }
    }

    // True when path starts with an HBA1 header whose encryption_algo is set; false when it does not
    // or cannot be read (the full open that follows reports why).
    private static bool IsEncrypted(string path)
    {
        try
        {
            return PeekHeader(path).Encrypted;
        }
        catch (Exception ex) when (ex is IOException or UnauthorizedAccessException)
        {
            return false;
        }
    }

    /// <summary>
    /// Reads only the 128-byte header at the start of <paramref name="path"/> (the primary file of a
    /// spanned set works too) and reports what it says, without a key and without reading the footer
    /// or trailer. A file that is not an HBA1 archive, or is shorter than a header, gives
    /// <see cref="HeaderInfo.IsArchive"/> = false rather than an exception. A file that cannot be
    /// read (missing, access denied, ...) throws IOException or UnauthorizedAccessException, so a
    /// caller can tell "not an archive" from "cannot read it". On a spanned set only the primary file is
    /// an archive: a sidecar volume file (.hbapN) gives IsArchive = false.
    /// This is a hint for UI flow (for example asking for a key file before opening). The header is
    /// not covered by trailer_hash, so nothing here is verified: <see cref="Open"/> stays authoritative.
    /// </summary>
    public static HeaderInfo PeekHeader(string path)
    {
        using var handle = VolumeSet.OpenRead(path);
        var head = new byte[Format.HeaderSize];
        if (RandomAccess.Read(handle, head, 0) != head.Length) return default;
        var r = new ByteReader(head);
        foreach (byte expected in Format.Magic)
        {
            if (r.U8() != expected) return default;
        }
        ushort versionMinor = r.U16();
        ushort flags = r.U16();
        r.Skip(16); // uuid
        var algo = (EncryptionAlgo)r.U32();
        return new HeaderInfo(true, algo != EncryptionAlgo.None,
            (flags & Format.HeaderFlagHasDictionary) != 0,
            (flags & Format.HeaderFlagAnyEncrypted) != 0, versionMinor);
    }
}

/// <summary>What <see cref="Archive.PeekHeader"/> read from an archive's header.</summary>
/// <param name="IsArchive">The file starts with a complete HBA1 header. When false, every other field is false or 0.</param>
/// <param name="Encrypted">encryption_algo is not none.</param>
/// <param name="HasDictionary">header_flags bit0.</param>
/// <param name="AnyEntryEncrypted">header_flags bit1.</param>
/// <param name="VersionMinor">version_minor.</param>
public readonly record struct HeaderInfo(bool IsArchive, bool Encrypted, bool HasDictionary,
    bool AnyEntryEncrypted, ushort VersionMinor);
