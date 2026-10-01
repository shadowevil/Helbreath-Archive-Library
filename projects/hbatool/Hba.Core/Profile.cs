using System.Diagnostics;

namespace Hba.Core;

// Diagnostic phase timing for a save (HBA-0036): where its wall time went. Off by default, and then
// it costs one read of a bool per phase. The totals are process-wide. hbacs prints them with --profile.
public static class Profile
{
    internal enum Phase { Read, Verify, Encode, Write, Flush, Reread, Swap }

    private static readonly string[] Names = { "read", "verify", "encode", "write", "flush", "reread", "swap" };
    private static readonly long[] Ticks = new long[Names.Length];
    private static readonly long[] Bytes = new long[Names.Length];
    private static readonly long[] Calls = new long[Names.Length];
    private static volatile bool _enabled;

    // Turns the timers on or off. Turning them on clears the totals.
    public static bool Enabled
    {
        get => _enabled;
        set
        {
            if (value)
            {
                Array.Clear(Ticks);
                Array.Clear(Bytes);
                Array.Clear(Calls);
            }
            _enabled = value;
        }
    }

    // The totals since the timers were turned on, one row per phase, in pipeline order (phases that
    // never ran included, with zeros): "read" (stored blobs read from the source files), "verify"
    // (the check of each copied blob: decrypt, decompress, content hash), "encode" (compress and
    // encrypt of changed entries, their source read and decode included), "write", "flush" (to the
    // device), "reread" (the re-read proof) and "swap".
    public static IReadOnlyList<(string Name, double Milliseconds, long Bytes, long Calls)> PhaseTimes()
    {
        var rows = new (string, double, long, long)[Names.Length];
        for (int i = 0; i < Names.Length; i++)
        {
            rows[i] = (Names[i], Interlocked.Read(ref Ticks[i]) * 1000.0 / Stopwatch.Frequency,
                Interlocked.Read(ref Bytes[i]), Interlocked.Read(ref Calls[i]));
        }
        return rows;
    }

    internal static long Start() => _enabled ? Stopwatch.GetTimestamp() : 0;

    internal static void Stop(Phase phase, long start, long bytes)
    {
        if (!_enabled) return;
        Interlocked.Add(ref Ticks[(int)phase], Stopwatch.GetTimestamp() - start);
        Interlocked.Add(ref Bytes[(int)phase], bytes);
        Interlocked.Increment(ref Calls[(int)phase]);
    }
}
