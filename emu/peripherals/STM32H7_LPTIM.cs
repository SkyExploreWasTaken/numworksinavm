// STM32H7 low-power timer (LPTIM), written for the N0120 emulation.
//
// Why this exists: Renode's STM32L0_LpTimer fires a timer event every
// period whether or not the firmware enabled interrupts. The N0120
// bootloader runs LPTIM2 as a free-running PWM (ARR=9, no interrupts), which
// made Renode synchronise ~3 million times per emulated second and slowed the
// whole machine ~70x. This model only schedules events when an interrupt
// (ARRM/CMPM) is enabled. The counter value is still derived from virtual time.
using System;
using Antmicro.Renode.Core;
using Antmicro.Renode.Core.Structure.Registers;
using Antmicro.Renode.Logging;
using Antmicro.Renode.Peripherals.Bus;
using Antmicro.Renode.Time;

namespace Antmicro.Renode.Peripherals.Timers
{
    public class STM32H7_LPTIM : BasicDoubleWordPeripheral, IKnownSize
    {
        public STM32H7_LPTIM(IMachine machine, ulong frequency = 120000000) : base(machine)
        {
            baseFrequency = frequency;
            IRQ = new GPIO();
            timer = new LimitTimer(machine.ClockSource, frequency, this, "lptim", limit: 1,
                direction: Direction.Ascending, enabled: false, workMode: WorkMode.Periodic, eventEnabled: false);
            timer.LimitReached += OnPeriod;
            DefineRegisters();
            Reset();
        }

        public override void Reset()
        {
            base.Reset();
            timer.Reset();
            isr = 0;
            UpdateTimer();
            IRQ.Unset();
        }

        public GPIO IRQ { get; }
        public long Size => 0x400;

        private void DefineRegisters()
        {
            Registers.ISR.Define(this)
                .WithValueField(0, 7, FieldMode.Read, valueProviderCallback: _ => isr, name: "ISR")
                .WithReservedBits(7, 25);
            Registers.ICR.Define(this)
                .WithValueField(0, 7, FieldMode.Write, writeCallback: (_, v) => { isr &= ~(uint)v; UpdateIrq(); }, name: "ICR")
                .WithReservedBits(7, 25);
            Registers.IER.Define(this)
                .WithValueField(0, 7, out ier, writeCallback: (_, __) => { UpdateTimer(); UpdateIrq(); }, name: "IER")
                .WithReservedBits(7, 25);
            Registers.CFGR.Define(this)
                .WithValueField(0, 9, name: "CFGR_LOW")
                .WithValueField(9, 3, out presc, writeCallback: (_, __) => UpdateTimer(), name: "PRESC")
                .WithValueField(12, 20, name: "CFGR_HIGH");
            Registers.CR.Define(this)
                .WithFlag(0, out enable, writeCallback: (_, v) => { if(!v) { timer.Enabled = false; timer.Value = 0; } UpdateTimer(); }, name: "ENABLE")
                .WithFlag(1, FieldMode.Write, writeCallback: (_, v) => { if(v) { running = true; singleShot = true; UpdateTimer(); } }, name: "SNGSTRT")
                .WithFlag(2, FieldMode.Write, writeCallback: (_, v) => { if(v) { running = true; singleShot = false; UpdateTimer(); } }, name: "CNTSTRT")
                .WithFlag(3, FieldMode.Write, writeCallback: (_, v) => { if(v) timer.Value = 0; }, name: "COUNTRST")
                .WithFlag(4, name: "RSTARE")
                .WithReservedBits(5, 27);
            Registers.CMP.Define(this)
                .WithValueField(0, 16, out cmp, writeCallback: (_, __) => { isr |= CMPOK; UpdateIrq(); }, name: "CMP")
                .WithReservedBits(16, 16);
            Registers.ARR.Define(this, 0x1)
                .WithValueField(0, 16, out arr, writeCallback: (_, __) => { isr |= ARROK; UpdateTimer(); UpdateIrq(); }, name: "ARR")
                .WithReservedBits(16, 16);
            Registers.CNT.Define(this)
                .WithValueField(0, 16, FieldMode.Read, valueProviderCallback: _ => CurrentCount(), name: "CNT")
                .WithReservedBits(16, 16);
            Registers.CFGR2.Define(this)
                .WithValueField(0, 32, name: "CFGR2");
        }

        private ulong CurrentCount()
        {
            if(!(enable.Value && running))
            {
                return 0;
            }
            if(timer.Enabled)
            {
                return timer.Value & 0xFFFF;
            }
            // Free-running without listeners: derive the count from virtual time
            // instead of keeping a clock entry (which would force a sync every period).
            var elapsed = machine.ElapsedVirtualTime.TimeElapsed - startTime;
            var ticks = (ulong)(elapsed.TotalSeconds * (baseFrequency >> (int)presc.Value));
            return (ticks % (arr.Value + 1)) & 0xFFFF;
        }

        private void UpdateTimer()
        {
            var active = enable.Value && running;
            var needEvents = active && ((ier.Value & (ARRM | CMPM)) != 0 || singleShot);
            timer.Frequency = baseFrequency >> (int)presc.Value;
            timer.Limit = arr.Value + 1;
            timer.EventEnabled = needEvents;
            // Keep the LimitTimer (a clock entry) only while someone listens to it.
            timer.Enabled = needEvents;
            if(active && !wasActive)
            {
                startTime = machine.ElapsedVirtualTime.TimeElapsed;
            }
            wasActive = active;
            if(active)
            {
                // A free-running counter matches ARR/CMP within a few ns on real hardware.
                isr |= ARRM | CMPM;
            }
        }

        private void OnPeriod()
        {
            isr |= ARRM | CMPM;
            if(singleShot)
            {
                running = false;
                timer.Enabled = false;
            }
            UpdateIrq();
        }

        private void UpdateIrq()
        {
            IRQ.Set((isr & (uint)ier.Value) != 0);
        }

        private readonly ulong baseFrequency;
        private readonly LimitTimer timer;
        private IValueRegisterField ier, presc, cmp, arr;
        private IFlagRegisterField enable;
        private uint isr;
        private bool running, singleShot, wasActive;
        private TimeInterval startTime;

        private const uint CMPM = 1u << 0;
        private const uint ARRM = 1u << 1;
        private const uint CMPOK = 1u << 3;
        private const uint ARROK = 1u << 4;

        private enum Registers
        {
            ISR = 0x00,
            ICR = 0x04,
            IER = 0x08,
            CFGR = 0x0C,
            CR = 0x10,
            CMP = 0x14,
            ARR = 0x18,
            CNT = 0x1C,
            CFGR2 = 0x24,
        }
    }
}


