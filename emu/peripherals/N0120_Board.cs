// Board-level glue for the N0120 emulation:
//   - USB cable (VBUS sense on PA9),
//   - charger status (PC10, active low),
//   - battery voltage (ADC1 channel 9 on PB0),
//   - backlight pulse dimming (PD3 -> LCD brightness),
//   - RGB LED readout (TIM3 PWM).
//
// Like the keyboard, it sits on a 4-byte reserved slot only because Renode names
// bus-registered peripherals; it reads as unmapped space.
using System;
using Antmicro.Renode.Core;
using Antmicro.Renode.Logging;
using Antmicro.Renode.Peripherals.Analog;
using Antmicro.Renode.Peripherals.Bus;
using Antmicro.Renode.Peripherals.CPU;
using Antmicro.Renode.Peripherals.GPIOPort;
using Antmicro.Renode.Peripherals.Timers;
using Antmicro.Renode.Peripherals.Video;
using Antmicro.Renode.Time;

namespace Antmicro.Renode.Peripherals.Miscellaneous
{
    public class N0120_Board : IDoubleWordPeripheral, IKnownSize
    {
        public N0120_Board(
            IMachine machine,
            BaseGPIOPort vbusPort,
            int vbusPin = 9,
            BaseGPIOPort chargePort = null,
            int chargePin = 10,
            STM32H73x_ADC3 adc1 = null,
            N0120_ST7789V lcd = null)
        {
            this.machine = machine;
            this.vbusPort = vbusPort;
            this.vbusPin = vbusPin;
            this.chargePort = chargePort;
            this.chargePin = chargePin;
            this.adc1 = adc1;
            this.lcd = lcd;
            backlightOffTimer = new LimitTimer(machine.ClockSource, 1000000, this, "backlightOff", limit: 5000,
                direction: Direction.Ascending, enabled: false, workMode: WorkMode.OneShot, eventEnabled: true);
            backlightOffTimer.LimitReached += OnBacklightLongLow;
            Reset();
        }

        public long Size => 4;
        public uint ReadDoubleWord(long offset) { return 0; }
        public void WriteDoubleWord(long offset, uint value) { }

        public void Reset()
        {
            backlightOffTimer.Enabled = false;
            portDModer = 0xFFFFFFFFu;
            portDOdr = 0;
            pd3PrevOutput = false;
            pd3PrevHigh = false;
            pd3SeenHigh = false;
            pd3LowUs = 0;
            extiEmr1 = 0;
            extiEmr2 = 0;
            extiEmr3 = 0;
            SetBacklightLevel(15);
            vbusPort?.OnGPIO(vbusPin, UsbPlugged);
            UpdateChargePin();
            adc1?.SetChannelValue(BatteryAdcChannel, BatteryAdcRaw());
        }

        // ---- USB cable & charger status (PC10, active low) ---------------------------------
        // The kernel polls PA9 (OTG VBUS sense) about 10 times a second; plugging shows
        // "THE CALCULATOR IS CONNECTED" and makes it leave soft-disconnect.
        public bool UsbPlugged { get; private set; }
        public bool IsCharging => chargingOverride ?? UsbPlugged;

        public void PlugUsb()
        {
            UsbPlugged = true;
            vbusPort?.OnGPIO(vbusPin, true);
            UpdateChargePin();
            NotifyExtiEvent(9);
        }

        public void UnplugUsb()
        {
            UsbPlugged = false;
            vbusPort?.OnGPIO(vbusPin, false);
            UpdateChargePin();
            NotifyExtiEvent(9);
        }

        public void SetCharging(bool charging)
        {
            chargingOverride = charging;
            UpdateChargePin();
            NotifyExtiEvent(10);
        }

        public void ClearChargingOverride()
        {
            chargingOverride = null;
            UpdateChargePin();
            NotifyExtiEvent(10);
        }

        public uint MergePortCIdr(uint idr)
        {
            uint bit = 1u << chargePin;
            return IsCharging ? (idr & ~bit) : (idr | bit);
        }

        private void UpdateChargePin()
        {
            chargePort?.OnGPIO(chargePin, !IsCharging);
        }

        // ---- battery voltage (ADC1 ch9 / PB0) ----------------------------------------------
        public int BatteryMillivolts
        {
            get => batteryMillivolts;
            set
            {
                batteryMillivolts = Math.Max(2500, Math.Min(4500, value));
                adc1?.SetChannelValue(BatteryAdcChannel, BatteryAdcRaw());
            }
        }

        public uint BatteryAdcRaw()
        {
            long raw = (long)batteryMillivolts * 65535L / 5000L;
            if(raw < 0) { return 0; }
            if(raw > 65535) { return 65535; }
            return (uint)raw;
        }

        // ---- backlight (PD3 pulse dimming) -------------------------------------------------
        public int BacklightLevel
        {
            get => backlightLevel;
            set => SetBacklightLevel(value);
        }

        public void PulseBacklight(int count = 1)
        {
            if(count <= 0) { return; }
            SetBacklightLevel((backlightLevel - (count % 16) + 16) % 16);
        }

        public void OnPortDWrite(long offset, uint value)
        {
            switch(offset)
            {
                case 0x00: portDModer = value; break;
                case 0x14: portDOdr = value & 0xFFFF; break;
                case 0x18: portDOdr = (portDOdr & ~(value >> 16)) | (value & 0xFFFF); break;
                case 0x1A: portDOdr &= ~(value & 0xFFFF); break;
                default: return;
            }
            if(lcd == null) { return; }

            bool isOutput = ((portDModer >> 6) & 3) == 1; // PD3
            bool high = ((portDOdr >> 3) & 1) != 0;
            if(!isOutput)
            {
                pd3PrevOutput = false;
                pd3PrevHigh = false;
                backlightOffTimer.Enabled = false;
                if(pd3SeenHigh) { SetBacklightLevel(0); }
                return;
            }
            if(!pd3PrevOutput)
            {
                pd3PrevOutput = true;
                pd3PrevHigh = high;
                if(high)
                {
                    if(pd3SeenHigh && backlightLevel == 0)
                    {
                        SetBacklightLevel(15);
                    }
                    pd3SeenHigh = true;
                }
                return;
            }
            if(high == pd3PrevHigh) { return; }
            pd3PrevHigh = high;

            ulong nowUs = (ulong)machine.ElapsedVirtualTime.TimeElapsed.TotalMicroseconds;
            if(high)
            {
                backlightOffTimer.Enabled = false;
                if(!pd3SeenHigh)
                {
                    pd3SeenHigh = true;
                    return;
                }
                ulong dtUs = nowUs >= pd3LowUs ? nowUs - pd3LowUs : 0;
                if(dtUs >= 2000)
                {
                    // Waking from long-low shutdown restores full brightness (level 15).
                    SetBacklightLevel(15);
                }
                else
                {
                    PulseBacklight(1);
                }
            }
            else if(pd3SeenHigh)
            {
                pd3LowUs = nowUs;
                backlightOffTimer.Enabled = false;
                backlightOffTimer.Value = 0;
                backlightOffTimer.Enabled = true;
            }
        }

        private void OnBacklightLongLow()
        {
            backlightOffTimer.Enabled = false;
            if(lcd != null && pd3SeenHigh && pd3PrevOutput && !pd3PrevHigh)
            {
                SetBacklightLevel(0);
            }
        }

        private void SetBacklightLevel(int level)
        {
            backlightLevel = Math.Max(0, Math.Min(15, level));
            if(lcd != null)
            {
                lcd.BacklightLevel = backlightLevel;
            }
        }

        // ---- RGB LED (TIM3 PWM mode 2, optional TIM1 TRGO blink gate) ------------------------
        public string LedRgb()
        {
            return TryReadLedRgb(out int r, out int g, out int b)
                ? string.Format("({0}, {1}, {2})", r, g, b)
                : "off";
        }

        public string HardwareStatus()
        {
            string led = TryReadLedRgb(out int r, out int g, out int b)
                ? string.Format("{0},{1},{2}", r, g, b)
                : "off";
            return string.Format("led={0} bat={1} chg={2} usb={3} bl={4}",
                led,
                BatteryMillivolts,
                IsCharging ? 1 : 0,
                UsbPlugged ? 1 : 0,
                BacklightLevel);
        }

        private bool TryReadLedRgb(out int r, out int g, out int b)
        {
            r = 0;
            g = 0;
            b = 0;
            var bus = machine.SystemBus;
            uint cr1 = bus.ReadDoubleWord(Tim3Base + 0x00);
            if((cr1 & 1u) == 0) { return false; }

            uint smcr = bus.ReadDoubleWord(Tim3Base + 0x08);
            if((smcr & 7u) != 0 || (smcr & (1u << 16)) != 0)
            {
                uint tim1Cr1 = bus.ReadDoubleWord(Tim1Base + 0x00);
                if((tim1Cr1 & 1u) != 0)
                {
                    uint tim1Cnt = bus.ReadDoubleWord(Tim1Base + 0x24);
                    uint tim1Ccr1 = bus.ReadDoubleWord(Tim1Base + 0x34);
                    if(tim1Ccr1 > 0 && tim1Cnt >= tim1Ccr1)
                    {
                        return false;
                    }
                }
            }

            uint arr = bus.ReadDoubleWord(Tim3Base + 0x2C);
            long period = (long)arr + 1;
            r = PwmTo255(bus.ReadDoubleWord(Tim3Base + 0x34), period);
            g = PwmTo255(bus.ReadDoubleWord(Tim3Base + 0x38), period);
            b = PwmTo255(bus.ReadDoubleWord(Tim3Base + 0x3C), period);
            return true;
        }

        private static int PwmTo255(uint ccr, long period)
        {
            long on = period - (long)ccr;
            if(on <= 0) { return 0; }
            if(on >= period) { return 255; }
            return (int)(on * 255 / period);
        }

        // ---- 96-bit unique device ID (0x1FF1E800) ----------------------------------------------
        // The firmware derives the USB serial number from it. Kept per state in a 12-byte file
        // so a calculator keeps its serial across runs; a new state gets a random ID (Renode's
        // own default is random on every run). To use a specific ID, write the 12 bytes
        // (little-endian words UID0, UID1, UID2) to that file before starting.
        public string UniqueId { get; private set; }

        public void AttachUniqueIdFile(string path)
        {
            var full = System.IO.Path.GetFullPath(path);
            byte[] uid = null;
            if(System.IO.File.Exists(full))
            {
                uid = System.IO.File.ReadAllBytes(full);
            }
            if(uid == null || uid.Length != 12)
            {
                uid = Guid.NewGuid().ToByteArray();
                Array.Resize(ref uid, 12);
                System.IO.File.WriteAllBytes(full, uid);
                this.Log(LogLevel.Info, "New random unique ID written to {0}", full);
            }
            for(var i = 0; i < 3; i++)
            {
                machine.SystemBus.WriteDoubleWord(UniqueIdAddress + 4 * (ulong)i, BitConverter.ToUInt32(uid, 4 * i));
            }
            UniqueId = BitConverter.ToString(uid).Replace("-", "");
        }

        // ---- EXTI CPUEMR1..3 (WFE wake-up events) -------------------------------------------
        // Renode's STM32H7_EXTI ignores EventMask1/2/3 (0x84/0x94/0xA4) and never signals
        // CortexM.SetEventFlag(). Epsilon arms EXTI_CPUEMR1 bits 0 (OnOff), 9 (VBUS), 10 (charge)
        // before entering STOP/WFE, so we shadow those masks and pulse the CPU event flag.
        public uint OnExtiRead(long offset, uint value)
        {
            switch(offset)
            {
                case 0x84: return extiEmr1;
                case 0x94: return extiEmr2;
                case 0xA4: return extiEmr3;
                default: return value;
            }
        }

        public void OnExtiWrite(long offset, uint value)
        {
            switch(offset)
            {
                case 0x84: extiEmr1 = value; break;
                case 0x94: extiEmr2 = value; break;
                case 0xA4: extiEmr3 = value; break;
            }
        }

        public void NotifyExtiEvent(int line)
        {
            bool enabled = false;
            if(line >= 0 && line < 32) { enabled = (extiEmr1 & (1u << line)) != 0; }
            else if(line >= 32 && line < 64) { enabled = (extiEmr2 & (1u << (line - 32))) != 0; }
            else if(line >= 64 && line < 96) { enabled = (extiEmr3 & (1u << (line - 64))) != 0; }
            if(!enabled) { return; }
            foreach(var cpu in machine.SystemBus.GetCPUs())
            {
                if(cpu is CortexM cm)
                {
                    cm.SetEventFlag();
                }
            }
        }

        private const ulong UniqueIdAddress = 0x1FF1E800;
        private const ulong Tim3Base = 0x40000400;
        private const ulong Tim1Base = 0x40010000;
        private const int BatteryAdcChannel = 9;

        private readonly IMachine machine;
        private readonly BaseGPIOPort vbusPort, chargePort;
        private readonly int vbusPin, chargePin;
        private readonly STM32H73x_ADC3 adc1;
        private readonly N0120_ST7789V lcd;
        private readonly LimitTimer backlightOffTimer;
        private bool? chargingOverride;
        private int batteryMillivolts = 4000;
        private int backlightLevel = 15;
        private uint portDModer, portDOdr;
        private uint extiEmr1, extiEmr2, extiEmr3;
        private bool pd3PrevOutput, pd3PrevHigh, pd3SeenHigh;
        private ulong pd3LowUs;
    }
}

