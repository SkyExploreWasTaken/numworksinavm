// NumWorks N0120 keyboard matrix.
//
// Wiring (reverse-engineered from the N0120 bootloader and kernel, see NOTES.md):
//   rows    0..8 = GPIOA pins 1,0,2,3,6,7,8,10,15 (open-drain outputs, driven low to scan)
//   columns 0..5 = GPIOC pins 1..6 (inputs with pull-up, EXTI lines 1..6 on both edges)
// Key index = row * 6 + column, matching Epsilon's ion/keys.inc (OnOff is row 1, column 2).
//
// The matrix has no diodes, so it is modelled as an electrical graph: a column reads
// low when it is connected, through any chain of pressed keys, to a row being driven
// low. Pressing three corners of a rectangle therefore ghosts the fourth, like the
// real hardware.
using System;
using System.Collections.Generic;
using System.Linq;
using Antmicro.Renode.Core;
using Antmicro.Renode.Core.Structure.Registers;
using Antmicro.Renode.Peripherals.Miscellaneous;

using Antmicro.Renode.Logging;
using Antmicro.Renode.Peripherals.Bus;
using Antmicro.Renode.Peripherals.GPIOPort;
using Antmicro.Renode.Time;

namespace Antmicro.Renode.Peripherals.Miscellaneous
{
    public class N0120_Keyboard : IGPIOReceiver, IDoubleWordPeripheral, IKnownSize
    {
        public N0120_Keyboard(IMachine machine, BaseGPIOPort rowPort, BaseGPIOPort columnPort,
            string rowPins = "1,0,2,3,6,7,8,10,15", string columnPins = "1,2,3,4,5,6", ulong rowPortAddress = 0x58020000)
        {
            this.machine = machine;
            this.rowPortAddress = rowPortAddress;
            tapTimer = new Antmicro.Renode.Peripherals.Timers.LimitTimer(machine.ClockSource, 1000, this, "tap", limit: 1,
                direction: Direction.Ascending, enabled: false, workMode: WorkMode.OneShot, eventEnabled: true);
            tapTimer.LimitReached += OnTapTimer;
            this.columnPort = columnPort;
            this.rowPins = rowPins.Split(',').Select(s => int.Parse(s.Trim())).ToArray();
            this.columnPins = columnPins.Split(',').Select(s => int.Parse(s.Trim())).ToArray();
            int nr = this.rowPins.Length, nc = this.columnPins.Length;
            rowLevel = new bool[nr];
            pushed = new bool?[nc];
            pressed = new bool[nr, nc];
            ufParent = new int[nr + nc];
            ufGrounded = new bool[nr + nc];
            colResult = new bool[nc];
            Reset();
        }

        public void Reset()
        {
            tapTimer.Enabled = false;
            tapKey = null;
            rowModer = 0xABFFFFFFu;
            rowOdr = 0;
            for(int r = 0; r < rowLevel.Length; r++)
            {
                rowLevel[r] = true;
            }
            Array.Clear(pushed, 0, pushed.Length);
            Array.Clear(pressed, 0, pressed.Length);
            Update(ColumnLevels());
        }

        // Renode only names bus-registered peripherals, so the keyboard sits on a 4-byte slot in a
        // reserved part of the address map. It behaves like unmapped space (reads 0, writes ignored),
        // which is what Renode already does for any unmapped address.
        public long Size => 4;
        public uint ReadDoubleWord(long offset) { return 0; }
        public void WriteDoubleWord(long offset, uint value) { }

        // Not used: rows are sampled from the GPIOA registers (see SampleRows).
        public void OnGPIO(int number, bool value) { }

        // Called from a read hook on GPIOC.IDR: returns the IDR value with the column bits
        // replaced by the matrix state for the rows as they are driven right now.
        // The N0120 kernel scans by switching one row at a time to output (ODR=0) while the
        // others are inputs, so a row counts as driven low only if MODER=01 and ODR=0.
        public uint MergeIdr(uint idr)
        {
            SampleRows();
            var levels = ColumnLevels();
            for(int c = 0; c < columnPins.Length; c++)
            {
                if(levels[c]) { idr |= 1u << columnPins[c]; } else { idr &= ~(1u << columnPins[c]); }
            }
            Update(levels);
            return idr;
        }

        // ADC3 view of the column lines. PC2 and PC3 are also ADC3 inputs INP0/INP1 (the
        // "_C" analog pads). On board revisions < 0x1A4 (blank pseudo-OTP) the N0120 kernel and
        // bootloader read keyboard columns 1 and 2 through ADC3 instead of GPIOC.IDR, with
        // "pressed" meaning a conversion result below 0x400. Returns a full-scale or zero sample.
        public uint AdcSample(int channel)
        {
            int pin = channel == 0 ? 2 : channel == 1 ? 3 : -1;
            int c = Array.IndexOf(columnPins, pin);
            if(c < 0) { return 0xFFFF; }
            try { SampleRows(); } catch(Exception) { }
            return ColumnLevels()[c] ? 0xFFFFu : 0u;
        }

        // Called from a before-write hook on GPIOA so that column levels (and EXTI edges)
        // change at the moment a row is driven, as on the real board.
        public void OnRowPortWrite(long offset, uint value)
        {
            switch(offset)
            {
                case 0x00: rowModer = value; break;
                case 0x14: rowOdr = value & 0xFFFF; break;
                case 0x18: rowOdr = (rowOdr & ~(value >> 16)) | (value & 0xFFFF); break; // RM0468: set bits win over reset bits
                case 0x1A: rowOdr &= ~(value & 0xFFFF); break; // 16-bit write to BSRR+2 (reset bits)
                default: return;
            }
            SampleRows(rowModer, rowOdr);
            Update(ColumnLevels());
        }

        private void SampleRows()
        {
            rowModer = machine.SystemBus.ReadDoubleWord(rowPortAddress + 0x00);
            rowOdr = machine.SystemBus.ReadDoubleWord(rowPortAddress + 0x14);
            SampleRows(rowModer, rowOdr);
        }

        private void SampleRows(uint moder, uint odr)
        {
            for(int r = 0; r < rowPins.Length; r++)
            {
                var pin = rowPins[r];
                var isOutput = ((moder >> (2 * pin)) & 3) == 1;
                rowLevel[r] = !(isOutput && ((odr >> pin) & 1) == 0);
            }
        }

        // ---- monitor API -------------------------------------------------------------------
        public void Press(string key) { Set(key, true); }
        public void Release(string key) { Set(key, false); }
        public void ReleaseAll() { Array.Clear(pressed, 0, pressed.Length); Update(); }

        // Press now, release after `milliseconds` of emulated time.
        public void Tap(string key, int milliseconds = 100)
        {
            if(tapKey != null) { Set(tapKey, false); }
            Set(key, true);
            tapKey = key;
            // A LimitTimer (not a scheduled lambda) so a pending tap survives snapshots.
            tapTimer.Enabled = false;
            tapTimer.Value = 0;
            tapTimer.Limit = (ulong)Math.Max(1, milliseconds);
            tapTimer.Enabled = true;
        }

        private void OnTapTimer()
        {
            tapTimer.Enabled = false;
            if(tapKey != null) { var k = tapKey; tapKey = null; Set(k, false); }
        }

        private string tapKey;
        private Antmicro.Renode.Peripherals.Timers.LimitTimer tapTimer;

        // CPU clock (sys_d1cpre_ck) computed from the RCC registers, used to drive SysTick.
        // Renode's STM32H7_RCC maps D1CPRE=0b1111 to /256 instead of /512 (RM0468), which made
        // the kernel's idle-mode SysTick run 2x fast. This lives here only because the keyboard
        // is the board-level object reachable from monitor hooks.
        public long CpuHz()
        {
            var bus = machine.SystemBus;
            const ulong rcc = 0x58024400;
            uint cr = bus.ReadDoubleWord(rcc + 0x00), cfgr = bus.ReadDoubleWord(rcc + 0x10);
            uint d1cfgr = bus.ReadDoubleWord(rcc + 0x18), pllcksel = bus.ReadDoubleWord(rcc + 0x28);
            uint pll1divr = bus.ReadDoubleWord(rcc + 0x30);
            double hsi = 64e6 / (1 << (int)((cr >> 3) & 3)), csi = 4e6, hse = HseHz;
            double sys;
            switch((cfgr >> 3) & 7)
            {
                case 0: sys = hsi; break;
                case 1: sys = csi; break;
                case 2: sys = hse; break;
                default:
                    uint pllsrc = pllcksel & 3;
                    double src = pllsrc == 0 ? hsi : pllsrc == 1 ? csi : pllsrc == 2 ? hse : 0;
                    uint divm = (pllcksel >> 4) & 0x3F;
                    double n = (pll1divr & 0x1FF) + 1;
                    uint divp = ((pll1divr >> 9) & 0x7F) + 1;
                    sys = (divm == 0 || divp == 0) ? 0 : src / divm * n / divp;
                    break;
            }
            uint d1cpre = (d1cfgr >> 8) & 0xF;
            int[] div = { 2, 4, 8, 16, 64, 128, 256, 512 };
            double cpu = d1cpre < 8 ? sys : sys / div[d1cpre - 8];
            long hz = (long)cpu;
            return hz > 0 ? hz : 64000000L;
        }

        // HSE crystal frequency (unknown for the N0120; only used if firmware selects HSE).
        public double HseHz { get; set; } = 8e6;
        public N0120_Board Board { get; set; }

        public string Keys() { return string.Join(" ", KeyNames.Keys); }

        public string Status()
        {
            int nc = columnPins.Length;
            int totalKeys = rowPins.Length * nc;
            var down = new List<string>();
            foreach(var kv in KeyNames)
            {
                if(kv.Value < totalKeys && pressed[kv.Value / nc, kv.Value % nc]) { down.Add(kv.Key); }
            }
            return string.Format("rows={0} cols={1} pressed=[{2}]",
                string.Join("", rowLevel.Select(b => b ? "1" : "0")),
                string.Join("", ColumnLevels().Select(b => b ? "1" : "0")),
                string.Join(" ", down));
        }

        // ---- model ---------------------------------------------------------------------------
        private void Set(string key, bool down)
        {
            int nc = columnPins.Length;
            int maxKeys = rowPins.Length * nc;
            int index;
            if(!KeyNames.TryGetValue(key, out index) || index >= maxKeys)
            {
                if(!int.TryParse(key, out index) || index < 0 || index >= maxKeys)
                {
                    throw new ArgumentException("Unknown key '" + key + "'. Known keys: " + Keys());
                }
            }
            pressed[index / nc, index % nc] = down;
            this.Log(LogLevel.Info, "Key {0} (row {1}, col {2}) {3}", key, index / nc, index % nc, down ? "pressed" : "released");
            Update();
            if(index == 1 * nc + 2)
            {
                Board?.NotifyExtiEvent(0);
            }
        }

        private int Find(int i)
        {
            while(ufParent[i] != i)
            {
                ufParent[i] = ufParent[ufParent[i]];
                i = ufParent[i];
            }
            return i;
        }

        private bool[] ColumnLevels()
        {
            int nr = rowPins.Length, nc = columnPins.Length;
            int n = nr + nc;
            for(int i = 0; i < n; i++)
            {
                ufParent[i] = i;
                ufGrounded[i] = false;
            }
            for(int r = 0; r < nr; r++)
            {
                for(int c = 0; c < nc; c++)
                {
                    if(pressed[r, c])
                    {
                        int ra = Find(r);
                        int rb = Find(nr + c);
                        if(ra != rb) { ufParent[ra] = rb; }
                    }
                }
            }
            for(int r = 0; r < nr; r++)
            {
                if(!rowLevel[r]) { ufGrounded[Find(r)] = true; }
            }
            for(int c = 0; c < nc; c++)
            {
                colResult[c] = !ufGrounded[Find(nr + c)]; // pull-up unless pulled low
            }
            return colResult;
        }

        private void Update()
        {
            try
            {
                SampleRows();
            }
            catch(Exception)
            {
                // GPIO ports not reachable yet (machine still being built): keep previous levels.
            }
            Update(ColumnLevels());
        }

        // Push column levels into GPIOC (this is what raises EXTI edges); only changed pins.
        private void Update(bool[] levels)
        {
            for(int c = 0; c < columnPins.Length; c++)
            {
                if(pushed[c].HasValue && pushed[c].Value == levels[c]) { continue; }
                pushed[c] = levels[c];
                columnPort.OnGPIO(columnPins[c], levels[c]);
            }
        }

        private static readonly Dictionary<string, int> KeyNames = new Dictionary<string, int>(StringComparer.OrdinalIgnoreCase)
        {
            {"Left", 0}, {"Up", 1}, {"Down", 2}, {"Right", 3}, {"OK", 4}, {"Back", 5},
            {"Home", 6}, {"OnOff", 8},
            {"Shift", 12}, {"Alpha", 13}, {"XNT", 14}, {"Var", 15}, {"Toolbox", 16}, {"Backspace", 17},
            {"Exp", 18}, {"Ln", 19}, {"Log", 20}, {"Imaginary", 21}, {"Comma", 22}, {"Power", 23},
            {"Sine", 24}, {"Cosine", 25}, {"Tangent", 26}, {"Pi", 27}, {"Sqrt", 28}, {"Square", 29},
            {"Seven", 30}, {"Eight", 31}, {"Nine", 32}, {"LeftParenthesis", 33}, {"RightParenthesis", 34},
            {"Four", 36}, {"Five", 37}, {"Six", 38}, {"Multiplication", 39}, {"Division", 40},
            {"One", 42}, {"Two", 43}, {"Three", 44}, {"Plus", 45}, {"Minus", 46},
            {"Zero", 48}, {"Dot", 49}, {"EE", 50}, {"Ans", 51}, {"EXE", 52},
        };

        private readonly IMachine machine;
        private readonly ulong rowPortAddress;
        private readonly BaseGPIOPort columnPort;
        private readonly int[] rowPins, columnPins;
        private readonly bool[] rowLevel;
        private readonly bool?[] pushed;
        private readonly bool[,] pressed;
        private readonly int[] ufParent;
        private readonly bool[] ufGrounded;
        private readonly bool[] colResult;
        private uint rowModer, rowOdr;
    }
}

// ADC3 (12-bit, no PCSEL) and ADC1 (16-bit, PCSEL, ISR.LDORDY) of the STM32H72x/H73x.
//
// On these parts ADC3 is a 12-bit ADC with an L4-style register map and no PCSEL
// register. Renode's STM32H7_ADC models the H743 ADC (it requires channel
// preselection), so conversions never completed and the firmware spun on EOC.
//
// Model: conversions complete instantly. ADSTART converts the regular sequence
// (SQR1..SQR4, length L+1); each DR read advances to the next rank (continuous-mode
// sequence restarts are paced by a short OneShot timer to avoid IRQ storms). Sample values
// come from, in order:
//   1. the keyboard (channels 0/1 = PC2/PC3, the analog view of keyboard columns 1 and 2),
//   2. values set from the monitor with SetChannelValue(channel, value),
//   3. DefaultValue.
namespace Antmicro.Renode.Peripherals.Analog
{
    public class STM32H73x_ADC3 : BasicDoubleWordPeripheral, IWordPeripheral, IKnownSize
    {
        public STM32H73x_ADC3(IMachine machine, int bitWidth = 12, bool hasPcsel = false, bool hasLdordy = false) : base(machine)
        {
            this.bitWidth = bitWidth;
            this.hasPcsel = hasPcsel;
            this.hasLdordy = hasLdordy;
            IRQ = new GPIO();
            DefaultValue = bitWidth == 16 ? 0xFFFFu : 0xFFFu;
            contTimer = new Antmicro.Renode.Peripherals.Timers.LimitTimer(machine.ClockSource, 1000000, this, "adcCont", limit: 10,
                direction: Direction.Ascending, enabled: false, workMode: WorkMode.OneShot, eventEnabled: true);
            contTimer.LimitReached += OnContTimer;
            DefineRegisters();
            Reset();
        }

        public GPIO IRQ { get; }
        public long Size => 0x400;

        // The firmware reads DR with 16-bit loads (ldrh).
        public ushort ReadWord(long offset) { return (ushort)(ReadDoubleWord(offset & ~3L) >> (int)((offset & 2) * 8)); }

        public void WriteWord(long offset, ushort value)
        {
            long aligned = offset & ~3L;
            int shift = (int)((offset & 2) * 8);
            if(aligned == (long)Registers.ISR)
            {
                WriteDoubleWord(aligned, (uint)value << shift);
                return;
            }
            uint cur = ReadDoubleWord(aligned);
            uint mask = 0xFFFFu << shift;
            WriteDoubleWord(aligned, (cur & ~mask) | ((uint)value << shift));
        }

        // Full-scale value returned for channels without a source.
        public uint DefaultValue { get; set; }
        public N0120_Keyboard Keyboard { get; set; }

        public void SetChannelValue(int channel, uint value) { channelValues[channel] = value; }
        public void ClearChannelValue(int channel) { channelValues.Remove(channel); }

        public override void Reset()
        {
            base.Reset();
            contTimer.Enabled = false;
            isr = 0;
            adEnabled = false;
            started = false;
            advregen = false;
            deeppwd = true;
            rank = 0;
            dr = 0;
            IRQ.Unset();
        }

        private void DefineRegisters()
        {
            Registers.ISR.Define(this)
                .WithValueField(0, 11, valueProviderCallback: _ => isr,
                    writeCallback: (_, v) => { isr &= ~(uint)v; UpdateIrq(); }, name: "ISR (rc_w1)")
                .WithReservedBits(11, 1)
                .WithFlag(12, FieldMode.Read, valueProviderCallback: _ => hasLdordy && advregen && !deeppwd, name: "LDORDY")
                .WithReservedBits(13, 19);
            Registers.IER.Define(this)
                .WithValueField(0, 11, out ier, writeCallback: (_, __) => UpdateIrq(), name: "IER")
                .WithReservedBits(11, 21);
            Registers.CR.Define(this, 0x20000000)
                .WithFlag(0, valueProviderCallback: _ => adEnabled, writeCallback: (_, v) => { if(v) { adEnabled = true; isr |= ADRDY; UpdateIrq(); } }, name: "ADEN")
                .WithFlag(1, valueProviderCallback: _ => false, writeCallback: (_, v) => { if(v) { adEnabled = false; started = false; contTimer.Enabled = false; } }, name: "ADDIS")
                .WithFlag(2, valueProviderCallback: _ => started, writeCallback: (_, v) => { if(v && adEnabled) { StartSequence(); } }, name: "ADSTART")
                .WithFlag(3, name: "JADSTART")
                .WithFlag(4, valueProviderCallback: _ => false, writeCallback: (_, v) => { if(v) { started = false; contTimer.Enabled = false; } }, name: "ADSTP")
                .WithFlag(5, name: "JADSTP")
                .WithValueField(6, 22, name: "CR_MID")
                .WithFlag(28, valueProviderCallback: _ => advregen, writeCallback: (_, v) => { advregen = v; }, name: "ADVREGEN")
                .WithFlag(29, valueProviderCallback: _ => deeppwd, writeCallback: (_, v) => { deeppwd = v; }, name: "DEEPPWD")
                .WithFlag(30, name: "ADCALDIF")
                .WithFlag(31, valueProviderCallback: _ => false, name: "ADCAL (completes instantly)");
            Registers.CFGR.Define(this, 0x80000000)
                .WithValueField(0, 2, name: "CFGR_LOW")
                .WithValueField(2, 3, out resolution, name: "RES")
                .WithValueField(5, 8, name: "CFGR_MID")
                .WithFlag(13, out continuous, name: "CONT")
                .WithValueField(14, 18, name: "CFGR_HIGH");
            if(hasPcsel)
            {
                Registers.PCSEL.Define(this)
                    .WithValueField(0, 20, name: "PCSEL")
                    .WithReservedBits(20, 12);
            }
            foreach(var r in new[] { Registers.CFGR2, Registers.SMPR1, Registers.SMPR2, Registers.TR1, Registers.TR2, Registers.TR3,
                                     Registers.JSQR, Registers.OFR1, Registers.OFR2, Registers.OFR3, Registers.OFR4,
                                     Registers.AWD2CR, Registers.AWD3CR, Registers.DIFSEL, Registers.CALFACT, Registers.CALFACT2,
                                     Registers.CCR })
            {
                r.Define(this).WithValueField(0, 32, name: r.ToString());
            }
            Registers.SQR1.Define(this).WithValueField(0, 32, out sqr[0], name: "SQR1");
            Registers.SQR2.Define(this).WithValueField(0, 32, out sqr[1], name: "SQR2");
            Registers.SQR3.Define(this).WithValueField(0, 32, out sqr[2], name: "SQR3");
            Registers.SQR4.Define(this).WithValueField(0, 32, out sqr[3], name: "SQR4");
            Registers.DR.Define(this)
                .WithValueField(0, 16, FieldMode.Read, valueProviderCallback: _ => ReadData(), name: "RDATA")
                .WithReservedBits(16, 16);
            Registers.JDR1.Define(this).WithValueField(0, 32, FieldMode.Read, valueProviderCallback: _ => 0, name: "JDR1");
            Registers.CSR.Define(this).WithValueField(0, 32, FieldMode.Read, valueProviderCallback: _ => ReadIsr(), name: "CSR");
        }

        private uint ReadIsr() => isr | ((hasLdordy && advregen && !deeppwd) ? LDORDY : 0u);

        private int SequenceLength => (int)(sqr[0].Value & 0xF) + 1;

        private int ChannelAtRank(int r)
        {
            // SQR1: SQ1..SQ4 at bits 6,12,18,24; SQR2: SQ5..SQ9; SQR3: SQ10..SQ14; SQR4: SQ15..SQ16.
            int reg, shift;
            if(r < 4) { reg = 0; shift = 6 * (r + 1); }
            else { reg = 1 + (r - 4) / 5; shift = 6 * ((r - 4) % 5); }
            return (int)((sqr[reg].Value >> shift) & 0x1F);
        }

        private void StartSequence()
        {
            contTimer.Enabled = false;
            started = true;
            rank = 0;
            Convert();
        }

        private void Convert()
        {
            var ch = ChannelAtRank(rank);
            dr = Sample(ch);
            isr |= EOSMP | EOC;
            if(rank == SequenceLength - 1)
            {
                isr |= EOS;
                if(!continuous.Value) { started = false; }
            }
            UpdateIrq();
        }

        private void OnContTimer()
        {
            contTimer.Enabled = false;
            if(adEnabled && started && continuous.Value)
            {
                Convert();
            }
        }

        private uint ReadData()
        {
            var value = dr;
            isr &= ~EOC;
            if(started || rank < SequenceLength - 1)
            {
                rank = (rank + 1) % SequenceLength;
                if(rank != 0)
                {
                    Convert();
                }
                else if(continuous.Value && started)
                {
                    // Defer continuous sequence restart so an EOC/EOS ISR returns before the next IRQ fires.
                    contTimer.Enabled = false;
                    contTimer.Value = 0;
                    contTimer.Enabled = true;
                }
            }
            UpdateIrq();
            return value;
        }

        // Number of conversions per channel since start (diagnostics: which inputs the firmware reads).
        public string Stats()
        {
            var parts = new List<string>();
            foreach(var kv in conversions) { parts.Add(string.Format("ch{0}x{1}", kv.Key, kv.Value)); }
            return string.Join(" ", parts);
        }

        private readonly SortedDictionary<int, int> conversions = new SortedDictionary<int, int>();

        private uint FullScale()
        {
            if(bitWidth == 12)
            {
                uint res12 = ((uint)resolution.Value >> 1) & 3u;
                return 0xFFFu >> (2 * (int)res12); // RES: 0=12, 1=10, 2=8, 3=6 bits
            }
            switch((uint)resolution.Value & 7u)
            {
                case 0: return 0xFFFFu; // 16-bit
                case 1:
                case 5:
                case 6: return 0x3FFFu; // 14-bit
                case 2: return 0xFFFu;  // 12-bit
                case 3: return 0x3FFu;  // 10-bit
                default: return 0xFFu;  // 8-bit
            }
        }

        private uint Sample(int channel)
        {
            int n;
            conversions.TryGetValue(channel, out n);
            conversions[channel] = n + 1;
            uint full = FullScale();
            if(Keyboard != null && (channel == 0 || channel == 1))
            {
                return Keyboard.AdcSample(channel) == 0 ? 0u : full;
            }
            uint v;
            if(channelValues.TryGetValue(channel, out v)) { return Math.Min(v, full); }
            return Math.Min(DefaultValue, full);
        }

        private void UpdateIrq()
        {
            IRQ.Set((isr & (uint)ier.Value) != 0);
        }

        private readonly int bitWidth;
        private readonly bool hasPcsel, hasLdordy;
        private readonly Antmicro.Renode.Peripherals.Timers.LimitTimer contTimer;
        private readonly Dictionary<int, uint> channelValues = new Dictionary<int, uint>();
        private readonly IValueRegisterField[] sqr = new IValueRegisterField[4];
        private IValueRegisterField ier, resolution;
        private IFlagRegisterField continuous;
        private uint isr, dr;
        private bool adEnabled, started, advregen, deeppwd;
        private int rank;

        private const uint ADRDY = 1u << 0;
        private const uint EOSMP = 1u << 1;
        private const uint EOC = 1u << 2;
        private const uint EOS = 1u << 3;
        private const uint LDORDY = 1u << 12;

        private enum Registers
        {
            ISR = 0x00, IER = 0x04, CR = 0x08, CFGR = 0x0C, CFGR2 = 0x10, SMPR1 = 0x14, SMPR2 = 0x18,
            PCSEL = 0x1C, TR1 = 0x20, TR2 = 0x24, TR3 = 0x28,
            SQR1 = 0x30, SQR2 = 0x34, SQR3 = 0x38, SQR4 = 0x3C, DR = 0x40,
            JSQR = 0x4C, OFR1 = 0x60, OFR2 = 0x64, OFR3 = 0x68, OFR4 = 0x6C, JDR1 = 0x80,
            AWD2CR = 0xA0, AWD3CR = 0xA4, DIFSEL = 0xB0, CALFACT = 0xB4, CALFACT2 = 0xC8,
            CSR = 0x300, CCR = 0x308,
        }
    }

    // 16-bit ADC1 of the STM32H72x/H73x (PCSEL + ISR.LDORDY).
    public class STM32H7_ADC1 : STM32H73x_ADC3
    {
        public STM32H7_ADC1(IMachine machine) : base(machine, bitWidth: 16, hasPcsel: true, hasLdordy: true)
        {
        }
    }
}





