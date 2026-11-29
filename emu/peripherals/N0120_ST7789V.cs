// ST7789V LCD controller on the STM32 FMC 16-bit 8080 bus, as wired on the NumWorks N0120:
//   command/register writes at bank base (RS=0), data at base + 0x20000 (RS=1).
// Keeps the controller's 240x320 RGB565 GRAM, honours CASET/RASET/RAMWR/RAMWRC/RAMRD
// and MADCTL (MV/MX/MY), answers the ID reads, and drives the TE output (PB1) at
// ~60 Hz once TEON (0x35) is received. SaveScreenshot(path) writes the screen as PNG.
using System;
using System.Collections.Generic;
using System.IO;
using System.IO.Compression;
using System.Linq;
using Antmicro.Renode.Core;
using Antmicro.Renode.Logging;
using Antmicro.Renode.Peripherals.Bus;
using Antmicro.Renode.Time;
using Antmicro.Renode.Peripherals.Timers;
using System.Collections.Concurrent;
using System.Net;
using System.Net.Sockets;
using System.Text;
using System.Threading;
using Antmicro.Migrant;
using Antmicro.Migrant.Hooks;

namespace Antmicro.Renode.Peripherals.Video
{
    public class N0120_ST7789V : IBytePeripheral, IWordPeripheral, IDoubleWordPeripheral, IKnownSize
    {
        public N0120_ST7789V(IMachine machine, long dataOffset = 0x20000, ulong teFrequencyHz = 60)
        {
            this.machine = machine;
            this.dataOffset = dataOffset;
            TE = new GPIO();
            gram = new ushort[PhysWidth * PhysHeight];
            // TE pulse generator: 60 Hz frame, high for 1/16 of the frame and low for 15/16 (120 Hz timer).
            teTimer = new LimitTimer(machine.ClockSource, teFrequencyHz * 16, this, "te", limit: 15,
                direction: Direction.Ascending, enabled: false, workMode: WorkMode.OneShot, eventEnabled: true);
            teTimer.LimitReached += OnTeTick;
            Reset();
        }

        public long Size => dataOffset * 2;
        public GPIO TE { get; }
        public bool LogRects { get; set; } = false;

        public int BacklightLevel
        {
            get => backlightLevel;
            set
            {
                int clamped = Math.Max(0, Math.Min(15, value));
                if(clamped != backlightLevel)
                {
                    backlightLevel = clamped;
                    Interlocked.Increment(ref pixelsWritten);
                }
            }
        }

        public void Reset()
        {
            Array.Clear(gram, 0, gram.Length);
            lock(statsLock)
            {
                commandStats.Clear();
                madctlStats.Clear();
            }
            rectLog?.Clear();
            Interlocked.Exchange(ref pixelsWritten, 0);
            backlightLevel = 15;
            SoftReset();
        }

        private void SoftReset()
        {
            madctl = 0;
            colmod = 0x66;
            sleeping = true;
            displayOn = false;
            inverted = false;
            SetTe(false);
            currentCommand = -1;
            parameters.Clear();
            xs = 0; xe = 239; ys = 0; ye = 319;
            wx = 0; wy = 0; rx = 0; ry = 0;
            readQueue.Clear();
        }

        // ---- bus interface -------------------------------------------------------------
        public void WriteWord(long offset, ushort value)
        {
            if(offset >= dataOffset) { WriteData(value); } else { WriteCommand(value & 0xFF); }
        }

        public ushort ReadWord(long offset)
        {
            if(offset < dataOffset)
            {
                return 0;
            }
            return readQueue.Count > 0 ? readQueue.Dequeue() : NextReadPixel();
        }

        public void WriteDoubleWord(long offset, uint value)
        {
            // The FMC splits a 32-bit access into two 16-bit bus cycles, low half first.
            WriteWord(offset, (ushort)value);
            WriteWord(offset + 2, (ushort)(value >> 16));
        }

        public uint ReadDoubleWord(long offset)
        {
            var lo = ReadWord(offset);
            var hi = ReadWord(offset + 2);
            return (uint)(lo | (hi << 16));
        }

        public void WriteByte(long offset, byte value) => WriteWord(offset & ~1L, value);
        public byte ReadByte(long offset) => (byte)ReadWord(offset & ~1L);

        // ---- front-end server (live viewer) ------------------------------------------------
        // Line protocol on 127.0.0.1:<port>:
        //   "F"            -> 'F' + uint32 version (pixels written so far) + 320*240*3 bytes RGB888
        //   "F <lastVer>"  -> 'U' + uint32 version if unchanged, else 'F' + uint32 version + 320*240*3 bytes
        //   "K <key> 1|0"  -> press / release a key (applied on the emulation thread, 200 Hz)
        //   "S"            -> one status line
        public Antmicro.Renode.Peripherals.Miscellaneous.N0120_Keyboard Keyboard { get; set; }

        public void StartFrontendServer(int port)
        {
            StopFrontendServer();
            var l = new TcpListener(IPAddress.Loopback, port);
            l.Start();
            listener = l;
            new Thread(() => AcceptLoop(l)) { IsBackground = true, Name = "n0120-frontend" }.Start();
            if(inputTimer == null)
            {
                inputTimer = new LimitTimer(machine.ClockSource, 200, this, "input", limit: 1,
                    direction: Direction.Ascending, enabled: false, workMode: WorkMode.Periodic, eventEnabled: true);
                inputTimer.LimitReached += DrainInput;
            }
            inputTimer.Enabled = true;
            this.Log(LogLevel.Info, "Front-end server listening on 127.0.0.1:{0}", port);
        }

        public void StopFrontendServer()
        {
            if(inputTimer != null)
            {
                inputTimer.Enabled = false;
            }
            try { listener?.Stop(); } catch(Exception) { }
            listener = null;
            List<TcpClient> toClose = null;
            lock(clientsLock)
            {
                if(activeClients != null && activeClients.Count > 0)
                {
                    toClose = new List<TcpClient>(activeClients);
                    activeClients.Clear();
                }
            }
            if(toClose != null)
            {
                foreach(var c in toClose)
                {
                    try { c.Close(); } catch(Exception) { }
                }
            }
        }

        private void AcceptLoop(TcpListener l)
        {
            while(listener == l)
            {
                TcpClient client;
                try { client = l.AcceptTcpClient(); } catch(Exception) { return; }
                new Thread(() => ServeClient(client)) { IsBackground = true, Name = "n0120-frontend-client" }.Start();
            }
        }

        private void ServeClient(TcpClient client)
        {
            lock(clientsLock)
            {
                ActiveClients.Add(client);
            }
            try
            {
                client.NoDelay = true;
                var header = new byte[5];
                using(var stream = client.GetStream())
                using(var reader = new StreamReader(stream, Encoding.ASCII))
                {
                    string line;
                    while((line = reader.ReadLine()) != null)
                    {
                        var parts = line.Trim().Split(new[] { ' ' }, StringSplitOptions.RemoveEmptyEntries);
                        if(parts.Length == 0) { continue; }
                        if(parts[0] == "F")
                        {
                            uint lastVer = 0;
                            bool conditional = parts.Length >= 2 && uint.TryParse(parts[1], out lastVer);
                            lock(frameLock)
                            {
                                var v = (uint)Interlocked.Read(ref pixelsWritten);
                                if(conditional && v == lastVer)
                                {
                                    header[0] = (byte)'U';
                                    header[1] = (byte)v; header[2] = (byte)(v >> 8); header[3] = (byte)(v >> 16); header[4] = (byte)(v >> 24);
                                    stream.Write(header, 0, 5);
                                }
                                else
                                {
                                    int w, h;
                                    var rgb = RenderLogical(out w, out h);
                                    header[0] = (byte)'F';
                                    header[1] = (byte)v; header[2] = (byte)(v >> 8); header[3] = (byte)(v >> 16); header[4] = (byte)(v >> 24);
                                    stream.Write(header, 0, 5);
                                    stream.Write(rgb, 0, rgb.Length);
                                }
                            }
                        }
                        else if(parts[0] == "K" && parts.Length >= 3)
                        {
                            Inputs.Enqueue(Tuple.Create(parts[1], parts[2] == "1"));
                        }
                        else if(parts[0] == "S")
                        {
                            var s = Encoding.ASCII.GetBytes(Status() + "\n");
                            stream.Write(s, 0, s.Length);
                        }
                    }
                }
            }
            catch(Exception) { }
            finally
            {
                lock(clientsLock)
                {
                    activeClients?.Remove(client);
                }
                client.Close();
            }
        }

        private void DrainInput()
        {
            Tuple<string, bool> e;
            while(Inputs.TryDequeue(out e))
            {
                try
                {
                    if(Keyboard == null) { continue; }
                    if(e.Item2) { Keyboard.Press(e.Item1); } else { Keyboard.Release(e.Item1); }
                }
                catch(Exception ex) { this.Log(LogLevel.Warning, "Front-end key '{0}': {1}", e.Item1, ex.Message); }
            }
        }

        [PostDeserialization]
        private void OnPostDeserialization()
        {
            if(inputTimer != null && listener == null)
            {
                inputTimer.Enabled = false;
            }
        }

        private ConcurrentQueue<Tuple<string, bool>> Inputs => inputs ?? (inputs = new ConcurrentQueue<Tuple<string, bool>>());
        private List<TcpClient> ActiveClients => activeClients ?? (activeClients = new List<TcpClient>());
        private List<string> RectLog => rectLog ?? (rectLog = new List<string>());

        [Transient] private TcpListener listener;
        [Transient] private ConcurrentQueue<Tuple<string, bool>> inputs;
        [Transient] private List<TcpClient> activeClients;
        [Transient] private byte[] frameBuf;
        [Transient] private List<string> rectLog;
        private LimitTimer inputTimer;

        // ---- monitor helpers -----------------------------------------------------------
        public void SaveScreenshot(string path)
        {
            var dir = Path.GetDirectoryName(Path.GetFullPath(path));
            if(!string.IsNullOrEmpty(dir)) { Directory.CreateDirectory(dir); }
            int w, h;
            byte[] png;
            lock(frameLock)
            {
                var rgb = RenderLogical(out w, out h);
                png = EncodePng(rgb, w, h);
            }
            File.WriteAllBytes(path, png);
            this.Log(LogLevel.Info, "Screenshot {0}x{1} saved to {2}", w, h, path);
        }

        public void DumpRects(string path) { File.WriteAllLines(path, RectLog); }

        public string Status()
        {
            string cmds, madctls;
            lock(statsLock)
            {
                cmds = string.Join(" ", commandStats.OrderBy(k => k.Key).Select(k => string.Format("{0:X2}x{1}", k.Key, k.Value)));
                madctls = string.Join(" ", madctlStats.OrderBy(k => k.Key).Select(k => string.Format("{0:X2}x{1}", k.Key, k.Value)));
            }
            return string.Format("on={0} sleep={1} inv={2} te={3} bl={4} madctl=0x{5:X2} colmod=0x{6:X2} window=({7}..{8},{9}..{10}) pixels={11} cmds=[{12}] madctl=[{13}]",
                displayOn, sleeping, inverted, teOn, backlightLevel, madctl, colmod, xs, xe, ys, ye, Interlocked.Read(ref pixelsWritten),
                cmds, madctls);
        }

        // ---- controller ----------------------------------------------------------------
        private void WriteCommand(int cmd)
        {
            FinishCommand();
            currentCommand = cmd;
            parameters.Clear();
            lock(statsLock)
            {
                commandStats[cmd] = commandStats.TryGetValue(cmd, out var n) ? n + 1 : 1;
            }
            readQueue.Clear();
            switch(cmd)
            {
                case 0x01: // SWRESET (preserves GRAM and stats)
                    SoftReset();
                    break;
                case 0x10: sleeping = true; break;           // SLPIN
                case 0x11: sleeping = false; break;          // SLPOUT
                case 0x20: inverted = false; break;          // INVOFF
                case 0x21: inverted = true; break;           // INVON
                case 0x28: displayOn = false; break;         // DISPOFF
                case 0x29: displayOn = true; break;          // DISPON
                case 0x34: SetTe(false); break;              // TEOFF
                case 0x35: SetTe(true); break;               // TEON (param: mode)
                case 0x2C: // RAMWR
                    wx = xs; wy = ys;
                    if(LogRects && RectLog.Count < MaxRectLogEntries)
                    {
                        RectLog.Add(string.Format("RAMWR madctl={0:X2} x={1}..{2} y={3}..{4}", madctl, xs, xe, ys, ye));
                    }
                    break;
                case 0x3C: break;                            // RAMWRC: continue
                case 0x2E: rx = xs; ry = ys; readQueue.Enqueue(0); break; // RAMRD: dummy first
                case 0x3E: readQueue.Enqueue(0); break;                   // RAMRDC: continue, dummy first
                case 0x04: // RDDID: dummy, ID1, ID2, ID3
                    readQueue.Enqueue(0); readQueue.Enqueue(0x85); readQueue.Enqueue(0x85); readQueue.Enqueue(0x52);
                    break;
                case 0xDA: readQueue.Enqueue(0); readQueue.Enqueue(0x85); break;
                case 0xDB: readQueue.Enqueue(0); readQueue.Enqueue(0x85); break;
                case 0xDC: readQueue.Enqueue(0); readQueue.Enqueue(0x52); break;
                case 0x09: // RDDST
                    readQueue.Enqueue(0); readQueue.Enqueue(0); readQueue.Enqueue(0); readQueue.Enqueue(0); readQueue.Enqueue(0);
                    break;
                case 0x0A: readQueue.Enqueue(0); readQueue.Enqueue((ushort)((sleeping ? 0 : 0x10) | (displayOn ? 0x04 : 0) | 0x80)); break;
                case 0x0B: readQueue.Enqueue(0); readQueue.Enqueue((ushort)madctl); break;
                case 0x0C: readQueue.Enqueue(0); readQueue.Enqueue((ushort)colmod); break;
            }
        }

        private void WriteData(ushort value)
        {
            switch(currentCommand)
            {
                case 0x2C:
                case 0x3C:
                    WritePixel(value);
                    return;
                default:
                    parameters.Add((byte)value);
                    break;
            }
            switch(currentCommand)
            {
                case 0x2A when parameters.Count == 4:
                    xs = (parameters[0] << 8) | parameters[1];
                    xe = (parameters[2] << 8) | parameters[3];
                    break;
                case 0x2B when parameters.Count == 4:
                    ys = (parameters[0] << 8) | parameters[1];
                    ye = (parameters[2] << 8) | parameters[3];
                    break;
                case 0x36 when parameters.Count == 1:
                    madctl = parameters[0];
                    lock(statsLock)
                    {
                        madctlStats[madctl] = madctlStats.TryGetValue(madctl, out var m) ? m + 1 : 1;
                    }
                    break;
                case 0x3A when parameters.Count == 1:
                    colmod = parameters[0];
                    if((colmod & 0x7) != 0x5)
                    {
                        this.Log(LogLevel.Warning, "COLMOD 0x{0:X2}: only 16 bpp (RGB565) pixel writes are modelled", colmod);
                    }
                    break;
            }
        }

        private void FinishCommand()
        {
            currentCommand = -1;
        }

        private void WritePixel(ushort value)
        {
            int p;
            if(TryPhys(wx, wy, out p))
            {
                gram[p] = value;
            }
            Interlocked.Increment(ref pixelsWritten);
            // Address counter: column first, then page (row), wrapping inside the window.
            if(++wx > xe)
            {
                wx = xs;
                if(++wy > ye) { wy = ys; }
            }
        }

        private ushort NextReadPixel()
        {
            int p;
            ushort v = TryPhys(rx, ry, out p) ? gram[p] : (ushort)0;
            if(++rx > xe)
            {
                rx = xs;
                if(++ry > ye) { ry = ys; }
            }
            return v;
        }

        // Map a logical (column, page) address under the current MADCTL to the GRAM index.
        private bool TryPhys(int col, int page, out int index)
        {
            bool mv = (madctl & 0x20) != 0, mx = (madctl & 0x40) != 0, my = (madctl & 0x80) != 0;
            index = 0;
            // MV exchanges the logical column/page axes; MX/MY then mirror the physical
            // GRAM column/row axes (verified against the N0120 firmware's drawing calls).
            int x = mv ? page : col;
            int y = mv ? col : page;
            if(mx) { x = PhysWidth - 1 - x; }
            if(my) { y = PhysHeight - 1 - y; }
            if(x < 0 || x >= PhysWidth || y < 0 || y >= PhysHeight)
            {
                return false;
            }
            index = y * PhysWidth + x;
            return true;
        }

        // The screen as the user sees it: the panel's 240x320 GRAM is mounted rotated,
        // so visible pixel (x, y) of the 320x240 landscape image is GRAM column y, row 319 - x.
        // The panel is an IPS type whose native polarity is inverted: the firmware sends
        // INVON (0x21) to get normal colours, so INVON shows GRAM as-is.
        private byte[] RenderLogical(out int w, out int h)
        {
            w = PhysHeight;
            h = PhysWidth;
            int len = w * h * 3;
            if(frameBuf == null || frameBuf.Length != len)
            {
                frameBuf = new byte[len];
            }
            var rgb = frameBuf;
            int bl = backlightLevel;
            if(!displayOn || sleeping || bl <= 0)
            {
                Array.Clear(rgb, 0, len);
                return rgb;
            }
            bool bgr = (madctl & 0x08) != 0;
            for(int y = 0; y < h; y++)
            {
                for(int x = 0; x < w; x++)
                {
                    int px = y, py = PhysHeight - 1 - x;
                    ushort v = gram[py * PhysWidth + px];
                    if(!inverted) { v = (ushort)~v; }
                    int r5 = (v >> 11) & 0x1F, g6 = (v >> 5) & 0x3F, b5 = v & 0x1F;
                    if(bgr) { int t = r5; r5 = b5; b5 = t; }
                    int r8 = (r5 << 3) | (r5 >> 2);
                    int g8 = (g6 << 2) | (g6 >> 4);
                    int b8 = (b5 << 3) | (b5 >> 2);
                    if(bl < 15)
                    {
                        r8 = r8 * bl / 15;
                        g8 = g8 * bl / 15;
                        b8 = b8 * bl / 15;
                    }
                    int o = (y * w + x) * 3;
                    rgb[o] = (byte)r8;
                    rgb[o + 1] = (byte)g8;
                    rgb[o + 2] = (byte)b8;
                }
            }
            return rgb;
        }

        private void SetTe(bool on)
        {
            teOn = on;
            teHigh = false;
            TE.Set(false);
            teTimer.Enabled = false;
            if(on)
            {
                teTimer.Value = 0;
                teTimer.Limit = 15;
                teTimer.Enabled = true;
            }
        }

        private void OnTeTick()
        {
            if(!teOn)
            {
                teTimer.Enabled = false;
                TE.Set(false);
                return;
            }
            // Alternate 1/16 frame high (vertical blanking) and 15/16 frame low at 60 Hz (120 Hz edge rate).
            teHigh = !teHigh;
            TE.Set(teHigh);
            teTimer.Enabled = false;
            teTimer.Value = 0;
            teTimer.Limit = teHigh ? 1UL : 15UL;
            teTimer.Enabled = true;
        }

        // ---- PNG encoder (RGB8, no filtering) -----------------------------------------
        private static byte[] EncodePng(byte[] rgb, int w, int h)
        {
            using(var ms = new MemoryStream())
            {
                ms.Write(new byte[] { 0x89, 0x50, 0x4E, 0x47, 0x0D, 0x0A, 0x1A, 0x0A }, 0, 8);
                var ihdr = new byte[13];
                WriteBE(ihdr, 0, (uint)w); WriteBE(ihdr, 4, (uint)h);
                ihdr[8] = 8; ihdr[9] = 2; ihdr[10] = 0; ihdr[11] = 0; ihdr[12] = 0;
                WriteChunk(ms, "IHDR", ihdr);
                var raw = new byte[(w * 3 + 1) * h];
                for(int y = 0; y < h; y++)
                {
                    raw[y * (w * 3 + 1)] = 0;
                    Buffer.BlockCopy(rgb, y * w * 3, raw, y * (w * 3 + 1) + 1, w * 3);
                }
                using(var z = new MemoryStream())
                {
                    using(var zs = new ZLibStream(z, CompressionLevel.Fastest, true)) { zs.Write(raw, 0, raw.Length); }
                    WriteChunk(ms, "IDAT", z.ToArray());
                }
                WriteChunk(ms, "IEND", new byte[0]);
                return ms.ToArray();
            }
        }

        private static void WriteChunk(Stream s, string type, byte[] data)
        {
            var len = new byte[4]; WriteBE(len, 0, (uint)data.Length); s.Write(len, 0, 4);
            var td = new byte[4 + data.Length];
            for(int i = 0; i < 4; i++) { td[i] = (byte)type[i]; }
            Buffer.BlockCopy(data, 0, td, 4, data.Length);
            s.Write(td, 0, td.Length);
            var crc = new byte[4]; WriteBE(crc, 0, Crc32(td)); s.Write(crc, 0, 4);
        }

        private static void WriteBE(byte[] b, int o, uint v)
        {
            b[o] = (byte)(v >> 24); b[o + 1] = (byte)(v >> 16); b[o + 2] = (byte)(v >> 8); b[o + 3] = (byte)v;
        }

        private static uint[] BuildCrcTable()
        {
            var table = new uint[256];
            for(uint n = 0; n < 256; n++)
            {
                uint c = n;
                for(int k = 0; k < 8; k++) { c = (c & 1) != 0 ? 0xEDB88320u ^ (c >> 1) : c >> 1; }
                table[n] = c;
            }
            return table;
        }

        private static uint Crc32(byte[] data)
        {
            uint crc = 0xFFFFFFFF;
            foreach(var b in data) { crc = crcTable[(crc ^ b) & 0xFF] ^ (crc >> 8); }
            return crc ^ 0xFFFFFFFF;
        }

        private static readonly uint[] crcTable = BuildCrcTable();

        private const int PhysWidth = 240;
        private const int PhysHeight = 320;
        private const int MaxRectLogEntries = 4096;

        private readonly IMachine machine;
        private readonly long dataOffset;
        private readonly ushort[] gram;
        private readonly LimitTimer teTimer;
        private readonly List<byte> parameters = new List<byte>();
        private readonly Queue<ushort> readQueue = new Queue<ushort>();
        private readonly Dictionary<int, int> commandStats = new Dictionary<int, int>();
        private readonly Dictionary<int, int> madctlStats = new Dictionary<int, int>();
        private readonly object statsLock = new object();
        private readonly object frameLock = new object();
        private readonly object clientsLock = new object();
        private int currentCommand;
        private int madctl, colmod;
        private int backlightLevel = 15;
        private bool sleeping, displayOn, inverted, teOn, teHigh;
        private int xs, xe, ys, ye, wx, wy, rx, ry;
        private long pixelsWritten;
    }
}






