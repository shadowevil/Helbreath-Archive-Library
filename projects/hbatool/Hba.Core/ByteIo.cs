using System.Buffers.Binary;
using System.Text;

namespace Hba.Core;

// Explicit little-endian byte IO, the C# counterpart of hba/byte_io.h. The .hba format is a
// written spec, not a serialized struct, so both languages move each field through helpers
// like these and therefore agree byte-for-byte.

// Appends into one growable array. A writer given its final size as capacity never reallocates, and
// a save writes the bytes out through AsSpan without copying them again (HBA-0064).
public sealed class ByteWriter
{
    private byte[] _buffer;
    private int _length;

    public ByteWriter() : this(0)
    {
    }

    public ByteWriter(int capacity)
    {
        ArgumentOutOfRangeException.ThrowIfNegative(capacity);
        _buffer = capacity == 0 ? Array.Empty<byte>() : new byte[capacity];
    }

    public int Length => _length;

    // Reserves count bytes at the end and returns them for the caller to fill.
    private Span<byte> Grow(int count)
    {
        int need = _length + count;
        if (need > _buffer.Length)
        {
            int size = Math.Max(need, Math.Max(256, (int)Math.Min(Array.MaxLength, 2L * _buffer.Length)));
            Array.Resize(ref _buffer, size);
        }
        var span = _buffer.AsSpan(_length, count);
        _length = need;
        return span;
    }

    public void PutU8(byte value) => Grow(1)[0] = value;

    public void PutU16(ushort value) => BinaryPrimitives.WriteUInt16LittleEndian(Grow(2), value);

    public void PutI16(short value) => PutU16(unchecked((ushort)value));

    public void PutU32(uint value) => BinaryPrimitives.WriteUInt32LittleEndian(Grow(4), value);

    public void PutU64(ulong value) => BinaryPrimitives.WriteUInt64LittleEndian(Grow(8), value);

    public void PutBytes(ReadOnlySpan<byte> bytes) => bytes.CopyTo(Grow(bytes.Length));

    // Appends the UTF-8 bytes of text, encoded in place (no intermediate array).
    public void PutText(string text) => Encoding.UTF8.GetBytes(text, Grow(Encoding.UTF8.GetByteCount(text)));

    // Appends zero bytes until the length reaches target (target must be >= Length).
    public void PadUntil(ulong target)
    {
        if (target < (ulong)_length)
        {
            throw new InvalidOperationException("ByteWriter.PadUntil target is behind the cursor");
        }
        Grow(checked((int)(target - (ulong)_length))).Clear();
    }

    public ReadOnlySpan<byte> AsSpan(int start, int length) => _buffer.AsSpan(0, _length).Slice(start, length);

    // Everything written so far.
    public ReadOnlySpan<byte> AsSpan() => _buffer.AsSpan(0, _length);

    public byte[] ToArray() => _buffer.AsSpan(0, _length).ToArray();

    // Empties the writer and keeps its buffer for reuse.
    public void Clear() => _length = 0;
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
