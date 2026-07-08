using System.Buffers.Binary;
using System.Text;

namespace Hba.Core;

// Explicit little-endian byte IO, the C# counterpart of hba/byte_io.h. The .hba format is a
// written spec, not a serialized struct, so both languages move each field through helpers
// like these and therefore agree byte-for-byte.

public sealed class ByteWriter
{
    private readonly List<byte> _buffer = new();

    public int Length => _buffer.Count;

    public void PutU8(byte value) => _buffer.Add(value);

    public void PutU16(ushort value)
    {
        Span<byte> tmp = stackalloc byte[2];
        BinaryPrimitives.WriteUInt16LittleEndian(tmp, value);
        _buffer.AddRange((ReadOnlySpan<byte>)tmp);
    }

    public void PutI16(short value) => PutU16(unchecked((ushort)value));

    public void PutU32(uint value)
    {
        Span<byte> tmp = stackalloc byte[4];
        BinaryPrimitives.WriteUInt32LittleEndian(tmp, value);
        _buffer.AddRange((ReadOnlySpan<byte>)tmp);
    }

    public void PutU64(ulong value)
    {
        Span<byte> tmp = stackalloc byte[8];
        BinaryPrimitives.WriteUInt64LittleEndian(tmp, value);
        _buffer.AddRange((ReadOnlySpan<byte>)tmp);
    }

    public void PutBytes(ReadOnlySpan<byte> bytes) => _buffer.AddRange(bytes);

    public void PutText(string text) => _buffer.AddRange((ReadOnlySpan<byte>)Encoding.UTF8.GetBytes(text));

    // Appends zero bytes until the length reaches target (target must be >= Length).
    public void PadUntil(ulong target)
    {
        if (target < (ulong)_buffer.Count)
        {
            throw new InvalidOperationException("ByteWriter.PadUntil target is behind the cursor");
        }
        while ((ulong)_buffer.Count < target)
        {
            _buffer.Add(0);
        }
    }

    public ReadOnlySpan<byte> AsSpan(int start, int length) =>
        System.Runtime.InteropServices.CollectionsMarshal.AsSpan(_buffer).Slice(start, length);

    public byte[] ToArray() => _buffer.ToArray();
}

public ref struct ByteReader
{
    private readonly ReadOnlySpan<byte> _bytes;
    private int _pos;

    public ByteReader(ReadOnlySpan<byte> bytes)
    {
        _bytes = bytes;
        _pos = 0;
    }

    public int Position => _pos;
    public int Remaining => _bytes.Length - _pos;

    public void Seek(int position)
    {
        if (position < 0 || position > _bytes.Length)
        {
            throw new InvalidDataException("ByteReader.Seek past end of buffer");
        }
        _pos = position;
    }

    public void Skip(int count) => Seek(_pos + count);

    private ReadOnlySpan<byte> Take(int count)
    {
        if (count > Remaining)
        {
            throw new InvalidDataException("ByteReader: read past end of buffer (truncated archive)");
        }
        var slice = _bytes.Slice(_pos, count);
        _pos += count;
        return slice;
    }

    public byte U8() => Take(1)[0];
    public ushort U16() => BinaryPrimitives.ReadUInt16LittleEndian(Take(2));
    public short I16() => unchecked((short)U16());
    public uint U32() => BinaryPrimitives.ReadUInt32LittleEndian(Take(4));
    public ulong U64() => BinaryPrimitives.ReadUInt64LittleEndian(Take(8));
    public ReadOnlySpan<byte> Bytes(int count) => Take(count);
    public string Text(int count) => Encoding.UTF8.GetString(Take(count));
}
