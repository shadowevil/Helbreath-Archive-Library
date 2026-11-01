using System.Buffers.Binary;
using System.IO.Hashing;
using System.Text;

namespace Hba.Core;

// xxHash3 wrappers matching hba/hash.h:
//   name_hash    = XXH3-64  of the path bytes
//   content_hash = XXH3-128 canonicalized as [low64 little-endian][high64 little-endian]
// The custom 16-byte canonical (NOT xxHash's own big-endian XXH128_canonical) is what the
// C++ side writes, so this must reproduce those exact bytes. Cross-check verifies it.
public static class Hashing
{
    public static byte[] HashContent(ReadOnlySpan<byte> data) => Canonical(XxHash128.HashToUInt128(data));

    // The 16-byte canonical form of an XXH3-128 digest (above), for a hash computed incrementally.
    internal static byte[] Canonical(UInt128 digest)
    {
        ulong low = (ulong)digest;
        ulong high = (ulong)(digest >> 64);
        var outBytes = new byte[16];
        BinaryPrimitives.WriteUInt64LittleEndian(outBytes.AsSpan(0, 8), low);
        BinaryPrimitives.WriteUInt64LittleEndian(outBytes.AsSpan(8, 8), high);
        return outBytes;
    }

    // True when data's content_hash equals expected, without allocating the digest (every read path
    // checks one per entry).
    internal static bool ContentHashMatches(ReadOnlySpan<byte> data, ReadOnlySpan<byte> expected)
    {
        UInt128 digest = XxHash128.HashToUInt128(data);
        return expected.Length == 16 &&
            BinaryPrimitives.ReadUInt64LittleEndian(expected) == (ulong)digest &&
            BinaryPrimitives.ReadUInt64LittleEndian(expected.Slice(8)) == (ulong)(digest >> 64);
    }

    public static ulong HashName(ReadOnlySpan<byte> data) => XxHash3.HashToUInt64(data);

    public static ulong HashName(string path) => HashName(Encoding.UTF8.GetBytes(path));
}
