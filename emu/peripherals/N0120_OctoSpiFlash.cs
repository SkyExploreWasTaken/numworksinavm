// STM32H7 OCTOSPI1 controller + the SPI NOR flash chip behind it (NumWorks N0120).
//
// The flash array is a MappedMemory (the 0x90000000 memory-mapped window), so the CPU can
// execute from it at full speed. All modifications go through the chip model (program
// can only clear bits, erase sets 0xFF, write-enable latch, WIP busy time), and every
// change is written through to a persistent backing file (emu/state/extflash.bin).
//
// Controller modes (CR.FMODE): 0 indirect write, 1 indirect read, 2 automatic status
// polling, 3 memory-mapped. Operation triggers follow RM0468:
//   - no address and no data: the command runs when IR is written;
//   - address phase: the command runs when AR is written;
//   - indirect write with data: it runs once DLR+1 bytes have been written to DR.
using System;
using System.Collections.Generic;
using System.IO;
using System.Linq;
using Antmicro.Renode.Core;
using Antmicro.Renode.Core.Structure.Registers;
using Antmicro.Renode.Logging;
using Antmicro.Renode.Peripherals.Bus;
using Antmicro.Renode.Peripherals.Memory;
using Antmicro.Renode.Time;
using Antmicro.Migrant;
using Antmicro.Migrant.Hooks;

namespace Antmicro.Renode.Peripherals.SPI
{
    public class N0120_OctoSpiFlash : IBytePeripheral, IWordPeripheral, IDoubleWordPeripheral, IKnownSize, IDisposable
    {
        public N0120_OctoSpiFlash(IMachine machine, MappedMemory memory, uint jedecId = 0x1F8917)
        {
            this.machine = machine;
            this.memory = memory;
            pollTimer = new Antmicro.Renode.Peripherals.Timers.LimitTimer(machine.ClockSource, 1000000, this, "poll", limit: 1,
                direction: Antmicro.Renode.Time.Direction.Ascending, enabled: false,
                workMode: Antmicro.Renode.Time.WorkMode.OneShot, eventEnabled: true);
            pollTimer.LimitReached += OnPollTimer;
            JedecId = jedecId;
            IRQ = new GPIO();
            Reset();
        }

        public long Size => 0x1000;
        public GPIO IRQ { get; }
        public uint JedecId { get; set; }
        public bool LogCommands { get; set; }

        // Typical datasheet timings (ms); WIP stays set this long after the command.
        public double PageProgramMs { get; set; } = 0.4;
        public double SectorErase4KMs { get; set; } = 45;
        public double BlockErase32KMs { get; set; } = 120;
        public double BlockErase64KMs { get; set; } = 150;
        public double ChipEraseMs { get; set; } = 3000;
        public double WriteStatusMs { get; set; } = 1;

        public void Reset()
        {
            regs.Clear();
            fifo.Clear();
            writeBuffer.Clear();
            sr = 0;
            irWritten = false;
            arWritten = false;
            polling = false;
            resetEnabled = false;
            volatileWel = false;
            pollTimer.Enabled = false;
            pollTimer.Value = 0;
            status1 = 0; status2 = 0x02; status3 = 0x60;
            busyUntil = TimeInterval.Empty;
            commandStats.Clear();
            IRQ.Unset();
        }

        public void Dispose()
        {
            backing?.Dispose();
            backing = null;
        }

        // ---- persistence ---------------------------------------------------------------------
        // If the file exists, it becomes the flash content; otherwise the current memory
        // content (loaded by boot.resc from the .dfu + device dump) seeds the file.
        public void AttachBackingFile(string path)
        {
            backingPath = Path.GetFullPath(path);
            Directory.CreateDirectory(Path.GetDirectoryName(backingPath));
            var size = (int)memory.Size;
            if(File.Exists(backingPath) && new FileInfo(backingPath).Length == size)
            {
                var data = File.ReadAllBytes(backingPath);
                memory.WriteBytes(0, data, 0, size);
                this.Log(LogLevel.Info, "External flash loaded from {0}", backingPath);
            }
            else
            {
                // No state file: a blank (erased) chip. Build a state from a firmware.dfu with
                // emu/make_state.py to get something that boots.
                var blank = new byte[size];
                for(var i = 0; i < size; i++) { blank[i] = 0xFF; }
                memory.WriteBytes(0, blank, 0, size);
                File.WriteAllBytes(backingPath, blank);
                this.Log(LogLevel.Warning, "No external flash image at {0}: created a blank (erased) one", backingPath);
            }
            backing?.Dispose();
            backing = new FileStream(backingPath, FileMode.Open, FileAccess.ReadWrite, FileShare.ReadWrite);
        }

        public string Status()
        {
            return string.Format("mode={0} SR=0x{1:X} status=[{2:X2} {3:X2} {4:X2}] busy={5} backing={6} cmds=[{7}]",
                FMode, SR, status1 | (IsBusy ? 1 : 0), status2, status3, IsBusy, backingPath ?? "none",
                string.Join(" ", commandStats.OrderBy(k => k.Key).Select(k => string.Format("{0:X2}x{1}", k.Key, k.Value))));
        }

        // ---- bus interface ------------------------------------------------------------------------
        public uint ReadDoubleWord(long offset)
        {
            if(offset == DR) { return PopData(4); }
            return ReadRegister(offset);
        }

        public void WriteDoubleWord(long offset, uint value)
        {
            if(offset == DR) { PushData(value, 4); return; }
            WriteRegister(offset, value);
        }

        public ushort ReadWord(long offset)
        {
            if(offset == DR) { return (ushort)PopData(2); }
            return (ushort)(ReadRegister(offset & ~3) >> (int)((offset & 2) * 8));
        }

        public void WriteWord(long offset, ushort value)
        {
            if(offset == DR) { PushData(value, 2); return; }
            var aligned = offset & ~3;
            var shift = (int)((offset & 2) * 8);
            var mask = 0xFFFFu << shift;
            var cur = ReadRegister(aligned);
            WriteRegister(aligned, (cur & ~mask) | (((uint)value << shift) & mask));
        }

        public byte ReadByte(long offset)
        {
            if(offset == DR) { return (byte)PopData(1); }
            return (byte)(ReadRegister(offset & ~3) >> (int)((offset & 3) * 8));
        }

        public void WriteByte(long offset, byte value)
        {
            if(offset == DR) { PushData(value, 1); return; }
            var aligned = offset & ~3;
            var shift = (int)((offset & 3) * 8);
            var mask = 0xFFu << shift;
            var cur = ReadRegister(aligned);
            WriteRegister(aligned, (cur & ~mask) | (((uint)value << shift) & mask));
        }

        // ---- controller ------------------------------------------------------------------------------
        private uint ReadRegister(long offset)
        {
            switch(offset)
            {
                case SR_:
                    return SR;
                case FCR:
                    return 0;
                default:
                    return regs.TryGetValue(offset, out var v) ? v : 0;
            }
        }

        private void WriteRegister(long offset, uint value)
        {
            switch(offset)
            {
                case CR:
                    if((value & 2) != 0) // ABORT
                    {
                        fifo.Clear(); writeBuffer.Clear();
                        irWritten = false; arWritten = false;
                        polling = false;
                        pollTimer.Enabled = false;
                        pollTimer.Value = 0;
                        value &= ~2u;
                    }
                    regs[CR] = value;
                    UpdateIrq();
                    return;
                case FCR:
                    sr &= ~(value & 0x1B);
                    UpdateIrq();
                    return;
                case SR_:
                    return;
            }
            regs[offset] = value;
            if(offset == DLR && FMode == 0)
            {
                UpdateIrq();
                return;
            }
            // Indirect write with data only arms the transfer here; it runs when DR is filled.
            if(offset == IR)
            {
                irWritten = true;
                if(FMode != 3 && (AdMode == 0 || arWritten)) { StartOperation(); }
            }
            else if(offset == AR)
            {
                arWritten = true;
                if(FMode != 3 && AdMode != 0 && irWritten) { StartOperation(); }
            }
            else if(offset == CCR)
            {
                if(FMode != 3 && irWritten && (AdMode == 0 || arWritten)) { StartOperation(); }
            }
        }

        private uint SR
        {
            get
            {
                if(polling) { EvaluatePolling(); }
                uint s = sr;
                bool busy = polling || (FMode == 1 && fifo.Count > 0) || (FMode == 0 && writeBuffer.Count > 0);
                if(busy) { s |= BUSY; }
                // FIFO threshold: read side has data, or write side has room.
                if(IsFtfSet) { s |= FTF; }
                s |= (uint)Math.Min(fifo.Count, 32) << 8;
                return s;
            }
        }

        private bool IsFtfSet => (FMode == 1 && fifo.Count > 0) || (FMode == 0 && (long)writeBuffer.Count < DataLength);
        private int FMode => (int)((Reg(CR) >> 28) & 3);
        private int IMode => (int)(Reg(CCR) & 7);
        private int AdMode => (int)((Reg(CCR) >> 8) & 7);
        private int AdSize => (int)((Reg(CCR) >> 12) & 3) + 1;
        private int DMode => (int)((Reg(CCR) >> 24) & 7);
        private long DataLength => (long)Reg(DLR) + 1L;
        private uint Reg(long o) => regs.TryGetValue(o, out var v) ? v : 0;

        private void StartOperation()
        {
            irWritten = false;
            arWritten = false;
            var cmd = (int)(Reg(IR) & 0xFF);
            var addr = Reg(AR);
            commandStats[cmd] = commandStats.TryGetValue(cmd, out var n) ? n + 1 : 1;
            if(LogCommands)
            {
                this.Log(LogLevel.Warning, "OSPI cmd 0x{0:X2} fmode={1} addr=0x{2:X} ad={3} dmode={4} len={5}", cmd, FMode, addr, AdMode, DMode, DataLength);
            }
            switch(FMode)
            {
                case 0: // indirect write
                    if(DMode == 0)
                    {
                        Execute(cmd, addr, null);
                        Complete();
                    }
                    else
                    {
                        writeBuffer.Clear();
                        writeCmd = cmd; writeAddr = addr;
                    }
                    break;
                case 1: // indirect read
                    fifo.Clear();
                    var readLen = DMode == 0 ? 0 : (int)Math.Min(DataLength, Math.Max(256L, memory.Size));
                    foreach(var b in Execute(cmd, addr, null, readLen)) { fifo.Enqueue(b); }
                    if(fifo.Count == 0) { Complete(); } else { UpdateIrq(); }
                    break;
                case 2: // automatic status polling
                    pollCmd = cmd; pollAddr = addr;
                    polling = true;
                    EvaluatePolling();
                    break;
            }
        }

        private void EvaluatePolling()
        {
            var bytes = Execute(pollCmd, pollAddr, null, (int)Math.Max(1L, Math.Min(4L, DataLength)));
            uint value = 0;
            for(int i = 0; i < bytes.Length; i++) { value |= (uint)bytes[i] << (8 * i); }
            uint mask = Reg(PSMKR), match = Reg(PSMAR);
            bool orMode = (Reg(CR) & (1u << 23)) != 0; // PMM
            bool hit = orMode ? (((~(value ^ match)) & mask) != 0) : ((value & mask) == (match & mask));
            if(hit)
            {
                sr |= SMF;
                regs[DR] = value;
                if((Reg(CR) & (1u << 22)) != 0) // APMS: stop on match
                {
                    polling = false;
                    sr |= TCF;
                }
                UpdateIrq();
            }
            else if(IsBusy)
            {
                // Re-check when the chip stops being busy (a LimitTimer, unlike a scheduled
                // lambda, survives Renode snapshots).
                var delay = busyUntil - machine.ElapsedVirtualTime.TimeElapsed;
                pollTimer.Enabled = false;
                pollTimer.Value = 0;
                pollTimer.Limit = Math.Max(1UL, (ulong)(delay.TotalSeconds * 1000000));
                pollTimer.Enabled = true;
            }
        }

        private void OnPollTimer()
        {
            pollTimer.Enabled = false;
            if(polling) { EvaluatePolling(); }
        }

        private void PushData(uint value, int width)
        {
            if(FMode != 0) { return; }
            for(int i = 0; i < width && writeBuffer.Count < DataLength; i++)
            {
                writeBuffer.Add((byte)(value >> (8 * i)));
            }
            if(writeBuffer.Count >= DataLength)
            {
                Execute(writeCmd, writeAddr, writeBuffer.ToArray());
                writeBuffer.Clear();
                Complete();
            }
        }

        private uint PopData(int width)
        {
            if(FMode == 2) { return Reg(DR); }
            uint v = 0;
            for(int i = 0; i < width && fifo.Count > 0; i++) { v |= (uint)fifo.Dequeue() << (8 * i); }
            if(fifo.Count == 0 && FMode == 1) { Complete(); }
            else if(FMode == 1) { UpdateIrq(); }
            return v;
        }

        private void Complete()
        {
            sr |= TCF;
            UpdateIrq();
        }

        private void UpdateIrq()
        {
            var cr = Reg(CR);
            bool irq = ((sr & TEF) != 0 && (cr & (1u << 16)) != 0)
                    || ((sr & TCF) != 0 && (cr & (1u << 17)) != 0)
                    || (IsFtfSet && (cr & (1u << 18)) != 0)
                    || ((sr & SMF) != 0 && (cr & (1u << 19)) != 0)
                    || ((sr & TOF) != 0 && (cr & (1u << 20)) != 0);
            IRQ.Set(irq);
        }

        // ---- flash chip ------------------------------------------------------------------------------
        private bool IsBusy => machine.ElapsedVirtualTime.TimeElapsed < busyUntil;

        // Scale applied to all busy times (1 = datasheet-typical). The firmware busy-polls the
        // chip while it is busy, and that polling is costly to emulate (~5x slower than real
        // time), so a DFU update spent most of its host time waiting for program/erase.
        // A smaller scale makes operations finish sooner in virtual time; behaviour is the same
        // (the firmware still polls until WIP clears). start.ps1 -RealFlashTiming sets 100.
        public int BusyTimePercent { get; set; } = 100; // integer: the monitor parses decimals with the host culture

        private void SetBusy(double ms)
        {
            busyUntil = machine.ElapsedVirtualTime.TimeElapsed + TimeInterval.FromMicroseconds((ulong)Math.Max(1, ms * 1000 * BusyTimePercent / 100.0));
        }

        private byte[] Execute(int cmd, uint addr, byte[] data, int readLength = 0)
        {
            var size = (uint)memory.Size;
            switch(cmd)
            {
                case 0x9F: // RDID
                    return Fill(new byte[] { (byte)(JedecId >> 16), (byte)(JedecId >> 8), (byte)JedecId }, readLength);
                case 0x05: // RDSR1
                    return Fill(new byte[] { (byte)((status1 & ~1) | (IsBusy ? 1 : 0)) }, readLength, repeat: true);
                case 0x35: return Fill(new byte[] { status2 }, readLength, repeat: true);
                case 0x15: return Fill(new byte[] { status3 }, readLength, repeat: true);
                case 0x06: status1 |= WEL; return new byte[0];
                case 0x04: status1 &= unchecked((byte)~WEL); volatileWel = false; return new byte[0];
                case 0x50: volatileWel = true; return new byte[0]; // volatile SR write enable
                case 0x66: resetEnabled = true; return new byte[0];
                case 0x99:
                    if(resetEnabled) { status1 = 0; volatileWel = false; busyUntil = TimeInterval.Empty; }
                    resetEnabled = false;
                    return new byte[0];
                case 0xAB: return Fill(new byte[] { 0x16 }, readLength, repeat: true); // release power-down / device ID
                case 0xB9: return new byte[0];
                case 0x01: // WRSR (SR1[, SR2])
                    if(RequireWel(allowVolatile: true) && data != null)
                    {
                        if(data.Length > 0) { status1 = (byte)(data[0] & 0xFC); }
                        if(data.Length > 1) { status2 = data[1]; }
                        SetBusy(WriteStatusMs);
                    }
                    return new byte[0];
                case 0x31: if(RequireWel(allowVolatile: true) && data?.Length > 0) { status2 = data[0]; SetBusy(WriteStatusMs); } return new byte[0];
                case 0x11: if(RequireWel(allowVolatile: true) && data?.Length > 0) { status3 = data[0]; SetBusy(WriteStatusMs); } return new byte[0];
                case 0x03: case 0x0B: case 0x3B: case 0x6B: case 0xBB: case 0xEB: case 0xE7: case 0x0C: case 0xEC:
                    if(readLength <= 0) { return new byte[0]; }
                    var outBytes = new byte[readLength];
                    for(int i = 0; i < readLength; i++)
                    {
                        outBytes[i] = memory.ReadByte((addr + (uint)i) % size);
                    }
                    return outBytes;
                case 0x02: case 0x32: case 0x12: case 0x34: // page program (single/quad)
                    if(RequireWel() && data != null)
                    {
                        var page = addr & ~0xFFu;
                        for(int i = 0; i < data.Length; i++)
                        {
                            var a = (page + ((addr + (uint)i) & 0xFF)) % size; // wraps inside the 256-byte page
                            var old = memory.ReadByte(a);
                            memory.WriteByte(a, (byte)(old & data[i]));
                        }
                        Persist(page, 256);
                        SetBusy(PageProgramMs);
                    }
                    return new byte[0];
                case 0x20: Erase(addr, 0x1000, SectorErase4KMs); return new byte[0];
                case 0x52: Erase(addr, 0x8000, BlockErase32KMs); return new byte[0];
                case 0xD8: case 0xDC: Erase(addr, 0x10000, BlockErase64KMs); return new byte[0];
                case 0x60: case 0xC7: Erase(0, size, ChipEraseMs); return new byte[0];
                case 0x75: case 0x7A: case 0x38: case 0xFF: return new byte[0];
                default:
                    this.Log(LogLevel.Warning, "Unmodelled flash command 0x{0:X2} (addr 0x{1:X})", cmd, addr);
                    return Fill(new byte[0], readLength);
            }
        }

        private bool RequireWel(bool allowVolatile = false)
        {
            if((status1 & WEL) == 0 && !(allowVolatile && volatileWel))
            {
                this.Log(LogLevel.Warning, "Flash write/erase ignored: write-enable latch not set");
                return false;
            }
            if(IsBusy)
            {
                this.Log(LogLevel.Warning, "Flash command ignored: device busy");
                return false;
            }
            status1 &= unchecked((byte)~WEL); // WEL auto-clears when the operation starts
            volatileWel = false;
            return true;
        }

        private void Erase(uint addr, uint length, double ms)
        {
            if(!RequireWel()) { return; }
            var size = (uint)memory.Size;
            if(size == 0 || length == 0) { return; }
            var actualLen = Math.Min(length, size);
            var start = (addr & ~(actualLen - 1)) % size;
            if(start + actualLen > size) { actualLen = size - start; }
            var ff = new byte[actualLen];
            Array.Fill<byte>(ff, 0xFF);
            memory.WriteBytes(start, ff, 0, (int)actualLen);
            Persist(start, actualLen);
            SetBusy(ms);
        }

        private void Persist(uint start, uint length)
        {
            if(backing == null || length == 0) { return; }
            var size = (ulong)memory.Size;
            if(size == 0) { return; }
            var wrappedStart = (uint)((ulong)start % size);
            var clampedLen = (int)Math.Min((ulong)length, size - wrappedStart);
            if(clampedLen <= 0) { return; }
            try
            {
                var bytes = memory.ReadBytes(wrappedStart, clampedLen);
                backing.Seek(wrappedStart, SeekOrigin.Begin);
                backing.Write(bytes, 0, bytes.Length);
                backing.Flush();
            }
            catch(Exception e)
            {
                this.Log(LogLevel.Error, "Could not write {0} at 0x{1:X}: {2}", backingPath ?? "<backing>", wrappedStart, e.Message);
            }
        }

        private static byte[] Fill(byte[] source, int length, bool repeat = false)
        {
            if(length <= 0) { return source; }
            var r = new byte[length];
            for(int i = 0; i < length; i++)
            {
                r[i] = source.Length == 0 ? (byte)0xFF : repeat ? source[i % source.Length] : (i < source.Length ? source[i] : (byte)0xFF);
            }
            return r;
        }

        private readonly IMachine machine;
        private readonly MappedMemory memory;
        private readonly Dictionary<long, uint> regs = new Dictionary<long, uint>();
        private readonly Queue<byte> fifo = new Queue<byte>();
        private readonly List<byte> writeBuffer = new List<byte>();
        private readonly Dictionary<int, int> commandStats = new Dictionary<int, int>();
        private string backingPath;
        [Transient]
        private FileStream backing;

        // After a snapshot load the FileStream (not serialisable) is reopened.
        [PostDeserialization]
        private void ReopenBacking()
        {
            try
            {
                if(backingPath != null && File.Exists(backingPath))
                {
                    backing = new FileStream(backingPath, FileMode.Open, FileAccess.ReadWrite, FileShare.ReadWrite);
                }
            }
            catch(Exception e)
            {
                this.Log(LogLevel.Error, "Could not reopen {0}: {1}", backingPath, e.Message);
            }
        }
        private uint sr;
        private bool irWritten, arWritten, polling, resetEnabled, volatileWel;
        private readonly Antmicro.Renode.Peripherals.Timers.LimitTimer pollTimer;
        private int writeCmd, pollCmd;
        private uint writeAddr, pollAddr;
        private byte status1, status2, status3;
        private TimeInterval busyUntil;

        private const byte WEL = 0x02;
        private const uint TEF = 1u << 0, TCF = 1u << 1, FTF = 1u << 2, SMF = 1u << 3, TOF = 1u << 4, BUSY = 1u << 5;
        private const long CR = 0x000, DCR1 = 0x008, SR_ = 0x020, FCR = 0x024, DLR = 0x040, AR = 0x048, DR = 0x050,
            PSMKR = 0x080, PSMAR = 0x088, CCR = 0x100, TCR = 0x108, IR = 0x110;
    }
}




