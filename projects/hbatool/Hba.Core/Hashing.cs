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
    public static byte[] HashContent(ReadOnlySpan<byte> data)
    {
        UInt128 digest = XxHash128.HashToUInt128(data);
        ulong low = (ulong)digest;
        ulong high = (ulong)(digest >> 64);
        var outBytes = new byte[16];
        BinaryPrimitives.WriteUInt64LittleEndian(outBytes.AsSpan(0, 8), low);
        BinaryPrimitives.WriteUInt64LittleEndian(outBytes.AsSpan(8, 8), high);
        return outBytes;
    }

    public static ulong HashName(ReadOnlySpan<byte> data) => XxHash3.HashToUInt64(data);

    public static ulong HashName(string path) => HashName(Encoding.UTF8.GetBytes(path));
}
