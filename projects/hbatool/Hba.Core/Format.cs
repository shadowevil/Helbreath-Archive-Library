namespace Hba.Core;

// Code-side mirror of docs/hba/spec.md for the C# implementation. This is an INDEPENDENT
// implementation of the same written spec as the C++ hb::hba library; the two are kept
// honest against each other with golden files. Every field crosses the boundary through
// explicit little-endian byte IO (see ByteIo.cs) - never a struct copy.

public enum EntryType : ushort
{
    Data = 0,
    Image = 1,
    Spritesheet = 2,
    Audio = 3,
    Whiteout = 4, // spec sect. 5 (HBA-0072): a deletion marker with no content, for a MountStack
}

public enum EncryptionAlgo : uint
{
    None = 0,
    Aes256Gcm = 1,
    ChaCha20Poly1305 = 2,
}

public enum KdfAlgo : uint
{
    None = 0,
    HkdfSha256 = 1,
    Argon2id = 2,
}

public enum AudioCodec : ushort
{
    WavPcm = 0,
    OggVorbis = 1,
}

public struct Frame
{
    public ushort X, Y, W, H;
    public short PivotX, PivotY;
}

public sealed class ImageMeta
{
    public ushort Width, Height, LogicalW, LogicalH;
}

public sealed class SpritesheetMeta
{
    public ushort SheetW, SheetH, LogicalW, LogicalH;
    public List<Frame> Frames = new();
}

public sealed class AudioMeta
{
    public uint SampleRate;
    public ushort Channels;
    public AudioCodec Codec;
    public uint FrameCount;
}

public static class Format
{
    public static readonly byte[] Magic = { (byte)'H', (byte)'B', (byte)'A', (byte)'1' };

    // version_minor a writer records for an archive without whiteouts; one with a whiteout records
    // VersionMinorWhiteout (spec sect. 5). A reader accepts both, and refuses anything above MaxVersionMinor.
    public const ushort VersionMinor = 0;
    public const ushort VersionMinorWhiteout = 1;
    public const ushort MaxVersionMinor = 1;

    public const int HeaderSize = 128;
    public const int EntryRecordSize = 80;
    public const int FooterSize = 32;
    public const int FrameRecordSize = 12;

    public const ulong DataAlignment = 16;
    public const ulong FirstDataOffset = 128;

    public const ushort HeaderFlagHasDictionary = 0x0001;
    public const ushort HeaderFlagAnyEncrypted = 0x0002;

    public const ushort EntryFlagZstd = 0x0001;
    public const ushort EntryFlagEncrypted = 0x0002;
    public const ushort EntryFlagDict = 0x0004;
    public const ushort EntryFlagDead = 0x0008;

    public const int ZstdLevel = 9; // writer default; the level is not part of the format (spec.md sect. 3)

    public const int AeadKeySize = 32;
    public const int AeadNonceSize = 12;
    public const int AeadTagSize = 16;

    // Renders an entry's on-disk flags as a fixed three-slot z/d/e string (zstd, dictionary,
    // encrypted); a '-' marks an unset flag. Shared by the CLI and workbench displays.
    public static string FlagLetters(ushort flags)
    {
        Span<char> c = stackalloc char[3];
        c[0] = (flags & EntryFlagZstd) != 0 ? 'z' : '-';
        c[1] = (flags & EntryFlagDict) != 0 ? 'd' : '-';
        c[2] = (flags & EntryFlagEncrypted) != 0 ? 'e' : '-';
        return new string(c);
    }
}
