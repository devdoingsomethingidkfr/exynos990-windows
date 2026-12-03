using System.Buffers.Binary;
using System.IO;
using System.IO.Ports;
using System.Management;
using System.Text;
using K4os.Compression.LZ4.Streams;

namespace S20Installer.Core;

/// <summary>One partition entry of the phone's PIT (Samsung partition information table).</summary>
public sealed record PitEntry(int BinaryType, int DeviceType, int Identifier, string PartitionName, string FlashFilename);

/// <summary>
/// Samsung Download mode ("Odin" protocol), spoken over the COM port that Samsung's USB driver
/// gives a phone in Download mode, the way Odin itself does. Packet layout from Heimdall
/// (MIT, Benjamin Dobell): 1024-byte control packets [type][request][data...], 8-byte
/// responses [type][value], little endian.
/// </summary>
public sealed class OdinDevice : IDisposable
{
    const int ControlSize = 1024;
    const int Session = 0x64, PitFile = 0x65, FileTransfer = 0x66, EndSession = 0x67;
    const int PitChunk = 500;

    readonly SerialPort _port;
    readonly Log _log;
    int _packetSize = 131072;
    int _sequenceMax = 800;

    OdinDevice(string portName, Log log)
    {
        _log = log;
        _port = new SerialPort(portName, 115200) { ReadTimeout = 30000, WriteTimeout = 30000, DtrEnable = true, RtsEnable = true };
        _port.Open();
    }

    public void Dispose() { try { _port.Close(); } catch { } _port.Dispose(); }

    /// <summary>The COM port of a Samsung phone in Download mode (VID 04E8, PID 685D), or null.</summary>
    public static string? FindPort()
    {
        try
        {
            using var q = new ManagementObjectSearcher("SELECT Name, DeviceID FROM Win32_PnPEntity WHERE Name LIKE '%(COM%'");
            foreach (ManagementObject o in q.Get())
            {
                var id = (o["DeviceID"] as string ?? "").ToUpperInvariant();
                var name = o["Name"] as string ?? "";
                if (id.Contains("VID_04E8&PID_685D") || name.Contains("SAMSUNG Mobile USB Modem", StringComparison.OrdinalIgnoreCase) && id.Contains("685D"))
                {
                    var i = name.LastIndexOf("(COM", StringComparison.Ordinal);
                    if (i >= 0) return name.Substring(i + 1).TrimEnd(')');
                }
            }
        }
        catch { /* WMI unavailable */ }
        return null;
    }

    public static async Task<OdinDevice> ConnectAsync(Log log, CancellationToken ct)
    {
        string? port = null;
        for (int i = 0; i < 90 && port == null; i++)
        {
            port = FindPort();
            if (port == null) await Task.Delay(2000, ct);
        }
        if (port == null) throw new InvalidOperationException(
            "No phone in Download mode found. Is Samsung's USB driver installed, and is the phone on the blue 'Downloading...' screen?");
        log.Info($"Phone in Download mode on {port}.");
        var d = new OdinDevice(port, log);
        d.Handshake();
        return d;
    }

    // ---------------------------------------------------------------- transport

    void Write(byte[] b, int len) { _port.BaseStream.Write(b, 0, len); _port.BaseStream.Flush(); }

    byte[] ReadExact(int n, int timeoutMs = 30000)
    {
        _port.ReadTimeout = timeoutMs;
        var b = new byte[n];
        int got = 0;
        while (got < n)
        {
            int r = _port.BaseStream.Read(b, got, n - got);
            if (r <= 0) throw new IOException("The phone stopped answering.");
            got += r;
        }
        return b;
    }

    static byte[] Control(int type, int request, params int[] data)
    {
        var b = new byte[ControlSize];
        BinaryPrimitives.WriteInt32LittleEndian(b.AsSpan(0), type);
        BinaryPrimitives.WriteInt32LittleEndian(b.AsSpan(4), request);
        for (int i = 0; i < data.Length; i++) BinaryPrimitives.WriteInt32LittleEndian(b.AsSpan(8 + 4 * i), data[i]);
        return b;
    }

    /// <summary>Send a control packet, read the 8-byte answer, check its type, return its value.</summary>
    int Request(int type, int request, int timeoutMs, params int[] data)
    {
        Write(Control(type, request, data), ControlSize);
        var r = ReadExact(8, timeoutMs);
        int rtype = BinaryPrimitives.ReadInt32LittleEndian(r);
        int value = BinaryPrimitives.ReadInt32LittleEndian(r.AsSpan(4));
        if (rtype != type) throw new IOException($"Download mode answered packet 0x{type:X2}/{request} with 0x{rtype:X2} ({value}).");
        return value;
    }

    // ---------------------------------------------------------------- protocol

    void Handshake()
    {
        _port.DiscardInBuffer();
        Write(Encoding.ASCII.GetBytes("ODIN"), 4);
        var r = Encoding.ASCII.GetString(ReadExact(4, 5000));
        if (r != "LOKE") throw new IOException($"Unexpected Download mode handshake answer '{r}'.");
        int flag = Request(Session, 0, 30000);           // begin session
        if (flag != 0)
        {
            // The bootloader can take bigger file parts: 1 MiB, 30 per sequence (as Heimdall).
            int ok = Request(Session, 5, 30000, 1048576);
            if (ok != 0) throw new IOException($"The phone refused the 1 MiB part size ({ok}).");
            _packetSize = 1048576;
            _sequenceMax = 30;
        }
        _log.Info($"Download mode session open (parts of {_packetSize >> 10} KiB).");
    }

    public List<PitEntry> ReadPit()
    {
        int size = Request(PitFile, 1, 30000);
        if (size <= 0 || size > 1 << 20) throw new IOException($"Bad PIT size {size}.");
        var pit = new byte[size];
        int off = 0, part = 0;
        while (off < size)
        {
            Write(Control(PitFile, 2, part++), ControlSize);
            int n = Math.Min(PitChunk, size - off);
            ReadExact(n).CopyTo(pit, off);
            off += n;
        }
        Request(PitFile, 3, 30000);
        return ParsePit(pit);
    }

    public static List<PitEntry> ParsePit(byte[] pit)
    {
        if (BinaryPrimitives.ReadUInt32LittleEndian(pit) != 0x12349876) throw new IOException("Not a PIT (bad magic).");
        int count = BinaryPrimitives.ReadInt32LittleEndian(pit.AsSpan(4));
        var list = new List<PitEntry>();
        for (int i = 0; i < count; i++)
        {
            int o = 28 + i * 132;
            if (o + 132 > pit.Length) break;
            string Str(int at) => Encoding.ASCII.GetString(pit, o + at, 32).TrimEnd('\0', ' ');
            list.Add(new PitEntry(
                BinaryPrimitives.ReadInt32LittleEndian(pit.AsSpan(o)),
                BinaryPrimitives.ReadInt32LittleEndian(pit.AsSpan(o + 4)),
                BinaryPrimitives.ReadInt32LittleEndian(pit.AsSpan(o + 8)),
                Str(36), Str(68)));
        }
        return list;
    }

    public void SendTotalBytes(long total) => Check(Request(Session, 2, 30000, (int)Math.Min(total, int.MaxValue)), "total size");

    static void Check(int v, string what) { if (v != 0) throw new IOException($"The phone refused the {what} ({v})."); }

    /// <summary>Flash one file to a PIT partition (Heimdall's SendFile, phone destination).</summary>
    public void Flash(Stream file, long length, PitEntry entry, IProgress<double>? progress)
    {
        Request(FileTransfer, 0, 30000);                  // flash
        long seqBytes = (long)_sequenceMax * _packetSize;
        long sent = 0;
        var buf = new byte[_packetSize];
        while (sent < length)
        {
            long remaining = length - sent;
            long thisSeq = Math.Min(seqBytes, remaining);
            int parts = (int)((thisSeq + _packetSize - 1) / _packetSize);
            bool last = sent + thisSeq >= length;
            Request(FileTransfer, 2, 30000, parts * _packetSize);     // sequence of N parts
            for (int p = 0; p < parts; p++)
            {
                Array.Clear(buf);
                int want = (int)Math.Min(_packetSize, thisSeq - (long)p * _packetSize), got = 0;
                while (got < want)
                {
                    int r = file.Read(buf, got, want - got);
                    if (r <= 0) throw new EndOfStreamException("File ended early.");
                    got += r;
                }
                Write(buf, _packetSize);
                var resp = ReadExact(8, 60000);
                int idx = BinaryPrimitives.ReadInt32LittleEndian(resp.AsSpan(4));
                if (idx != p) throw new IOException($"Phone acknowledged part {idx}, expected {p}.");
                progress?.Report((double)(sent + (long)(p + 1) * _packetSize) / length);
            }
            // End of sequence: destination phone(0), real byte count, 0, device type, partition id, last?
            Request(FileTransfer, 3, 120000, 0, (int)thisSeq, 0, entry.DeviceType, entry.Identifier, last ? 1 : 0);
            sent += thisSeq;
        }
        progress?.Report(1.0);
    }

    public void End(bool reboot)
    {
        Request(EndSession, 0, 30000);
        if (reboot) Request(EndSession, 1, 30000);
    }
}

/// <summary>Reads the partition images out of an Odin .tar / .tar.md5 (lz4 images decompressed).</summary>
public static class OdinTar
{
    public sealed record Item(string Name, string Path);

    public static List<Item> Extract(string tar, string outDir, Log log)
    {
        Directory.CreateDirectory(outDir);
        var items = new List<Item>();
        using var f = File.OpenRead(tar);
        var hdr = new byte[512];
        while (true)
        {
            if (f.Read(hdr, 0, 512) < 512) break;
            if (hdr.All(b => b == 0)) break;
            var name = Encoding.ASCII.GetString(hdr, 0, 100).TrimEnd('\0').Trim();
            var sizeStr = Encoding.ASCII.GetString(hdr, 124, 12).TrimEnd('\0', ' ');
            long size = sizeStr.Length == 0 ? 0 : Convert.ToInt64(sizeStr, 8);
            char kind = (char)hdr[156];
            long padded = (size + 511) / 512 * 512;
            if ((kind == '0' || kind == '\0') && size > 0)
            {
                var baseName = System.IO.Path.GetFileName(name);
                var plainName = baseName.EndsWith(".lz4", StringComparison.OrdinalIgnoreCase) ? baseName[..^4] : baseName;
                var dest = System.IO.Path.Combine(outDir, plainName);
                var slice = new SubStream(f, size);
                using (var outF = File.Create(dest))
                {
                    if (baseName.EndsWith(".lz4", StringComparison.OrdinalIgnoreCase))
                    {
                        using var dec = LZ4Stream.Decode(slice, leaveOpen: true);
                        dec.CopyTo(outF);
                    }
                    else slice.CopyTo(outF);
                    slice.CopyTo(Stream.Null);      // whatever the decoder left (lz4 trailer)
                }
                items.Add(new Item(plainName, dest));
                log.Info($"  {baseName}: {new FileInfo(dest).Length >> 20} MiB");
                // SubStream consumed exactly 'size' bytes; skip the padding.
                f.Seek(padded - size, SeekOrigin.Current);
            }
            else f.Seek(padded, SeekOrigin.Current);
        }
        return items;
    }

    /// <summary>A read-only window of N bytes of another stream.</summary>
    sealed class SubStream : Stream
    {
        readonly Stream _s; long _left;
        public SubStream(Stream s, long length) { _s = s; _left = length; }
        public override int Read(byte[] buffer, int offset, int count)
        {
            if (_left <= 0) return 0;
            int n = _s.Read(buffer, offset, (int)Math.Min(count, _left));
            _left -= n;
            return n;
        }
        public override void Flush() { }
        public override bool CanRead => true;
        public override bool CanSeek => false;
        public override bool CanWrite => false;
        public override long Length => throw new NotSupportedException();
        public override long Position { get => throw new NotSupportedException(); set => throw new NotSupportedException(); }
        public override long Seek(long o, SeekOrigin so) => throw new NotSupportedException();
        public override void SetLength(long v) => throw new NotSupportedException();
        public override void Write(byte[] b, int o, int c) => throw new NotSupportedException();
    }
}
