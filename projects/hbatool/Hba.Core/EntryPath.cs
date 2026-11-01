using System.Buffers;
using System.Text;

namespace Hba.Core;

// What a valid entry path is (spec sect. 6, HBA-0065): non-empty, valid UTF-8, and split on '/' every
// segment is non-empty, not "." or "..", free of '\', ':' and control characters (U+0000-U+001F,
// U+007F), does not end in '.' or ' ', and is not a reserved device name. Such a path is never
// absolute, never names a drive, root or device, and never climbs out of a folder. Writers refuse an invalid path on add, move and save; Open rejects an archive holding one.
internal static class EntryPath
{
    // Bytes no segment may hold. Every one is ASCII, so it can never be part of a multi-byte UTF-8
    // sequence, and the search runs on the encoded bytes.
    private static readonly SearchValues<byte> Forbidden = SearchValues.Create(
        "\0\u0001\u0002\u0003\u0004\u0005\u0006\u0007\b\t\n\u000b\f\r\u000e\u000f\u0010\u0011\u0012\u0013\u0014\u0015\u0016\u0017\u0018\u0019\u001a\u001b\u001c\u001d\u001e\u001f\u007f\\:"u8);

    private static readonly UTF8Encoding Strict = new(encoderShouldEmitUTF8Identifier: false, throwOnInvalidBytes: true);

    // Why utf8 is not a valid entry path, or null when it is. Open runs this on every record's stored
    // bytes, so it allocates nothing and leaves the per-byte work to the vectorized span searches (which
    // are optimized even in a Debug build): one for a forbidden byte, one UTF-8 check, one '/' search
    // per segment. A path with several problems reports a forbidden byte first, then invalid UTF-8, then
    // the first bad segment.
    public static string? Problem(ReadOnlySpan<byte> utf8)
    {
        if (utf8.IsEmpty) return "the path is empty";
        int bad = utf8.IndexOfAny(Forbidden);
        if (bad >= 0)
        {
            return utf8[bad] switch
            {
                (byte)'\\' => "it contains '\\' (the separator is '/')",
                (byte)':' => "it contains ':'",
                _ => "it contains a control character",
            };
        }
        if (!System.Text.Unicode.Utf8.IsValid(utf8)) return "it is not valid UTF-8";
        while (true)
        {
            int slash = utf8.IndexOf((byte)'/');
            if (slash < 0) return SegmentProblem(utf8);
            if (SegmentProblem(utf8.Slice(0, slash)) is { } problem) return problem;
            utf8 = utf8.Slice(slash + 1);
        }
    }

    // Segments: none empty (no leading, trailing or doubled '/'), none "." or "..", none ending in '.'
    // or ' ', none a device name.
    private static string? SegmentProblem(ReadOnlySpan<byte> segment)
    {
        if (segment.IsEmpty) return "it has an empty segment (a leading, trailing or doubled '/')";
        byte last = segment[^1];
        if (last == (byte)'.' || last == (byte)' ')
        {
            return segment[0] == (byte)'.' && (segment.Length == 1 || (segment.Length == 2 && segment[1] == (byte)'.'))
                ? "it has a '.' or '..' segment"
                : "a segment ends in '.' or ' '";
        }
        // Every device name starts with C, P, A, N or L (any case) and is at least 3 bytes long.
        if (segment.Length >= 3 && (segment[0] | 0x20) is 'c' or 'p' or 'a' or 'n' or 'l' && IsDeviceName(segment))
        {
            return "a segment is a reserved device name";
        }
        return null;
    }

    // CON, PRN, AUX, NUL, COM1-9, LPT1-9 and COM/LPT with a superscript 1-3, any case, alone or before a '.' extension ("aux.txt",
    // "CON .txt"):
    // names Windows opens as devices whatever the folder. "console", "com10" and "a.b" are ordinary.
    private static bool IsDeviceName(ReadOnlySpan<byte> segment)
    {
        int dot = segment.IndexOf((byte)'.');
        // The part before the first '.', with trailing spaces removed: Windows opens "CON .txt" and
        // "nul .x" as the device too.
        var stem = (dot < 0 ? segment : segment.Slice(0, dot)).TrimEnd((byte)' ');
        if (stem.Length == 3)
        {
            return Ascii.EqualsIgnoreCase(stem, "CON"u8) || Ascii.EqualsIgnoreCase(stem, "PRN"u8) ||
                Ascii.EqualsIgnoreCase(stem, "AUX"u8) || Ascii.EqualsIgnoreCase(stem, "NUL"u8);
        }
        // COM/LPT then a digit 1-9, or a superscript 1, 2 or 3 (U+00B9, U+00B2, U+00B3: C2 B9 / C2 B2 /
        // C2 B3 in UTF-8), which Windows also opens as the port.
        bool digit = stem.Length == 4 && stem[3] >= (byte)'1' && stem[3] <= (byte)'9';
        bool superscript = stem.Length == 5 && stem[3] == 0xC2 && (stem[4] == 0xB9 || stem[4] == 0xB2 || stem[4] == 0xB3);
        return (digit || superscript) &&
            (Ascii.EqualsIgnoreCase(stem.Slice(0, 3), "COM"u8) || Ascii.EqualsIgnoreCase(stem.Slice(0, 3), "LPT"u8));
    }

    // The same for a path held as a string, as a writer gets it. A string that cannot be encoded as
    // UTF-8 (an unpaired surrogate) is invalid.
    public static string? Problem(string path)
    {
        byte[] utf8;
        try
        {
            utf8 = Strict.GetBytes(path);
        }
        catch (EncoderFallbackException)
        {
            return "it is not valid UTF-8 (an unpaired surrogate)";
        }
        return Problem(utf8);
    }

    // Throws ArgumentException when path is not a valid entry path (Archive.Add, Archive.Move).
    public static void Require(string path)
    {
        if (Problem(path) is { } problem) throw new ArgumentException($"invalid entry path '{Printable(path)}': {problem}");
    }

    // The path with control characters shown as '?', so an error line stays one readable line.
    public static string Printable(string path)
    {
        if (!path.AsSpan().ContainsAnyInRange('\0', '\u001f') && !path.Contains('\u007f')) return path;
        var text = new StringBuilder(path.Length);
        foreach (char c in path) text.Append(c < 0x20 || c == 0x7f ? '?' : c);
        return text.ToString();
    }
}
