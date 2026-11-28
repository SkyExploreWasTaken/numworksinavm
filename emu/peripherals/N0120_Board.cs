// Board-level glue for the N0120 emulation: the USB cable (VBUS sense on PA9).
//
// Like the keyboard, it sits on a 4-byte reserved slot only because Renode names
// bus-registered peripherals; it reads as unmapped space.
using System;
using Antmicro.Renode.Core;
using Antmicro.Renode.Logging;
using Antmicro.Renode.Peripherals.Bus;
using Antmicro.Renode.Peripherals.GPIOPort;

namespace Antmicro.Renode.Peripherals.Miscellaneous
{
    public class N0120_Board : IDoubleWordPeripheral, IKnownSize
    {
        public N0120_Board(IMachine machine, BaseGPIOPort vbusPort, int vbusPin = 9)
        {
            this.machine = machine;
            this.vbusPort = vbusPort;
            this.vbusPin = vbusPin;
        }

        public long Size => 4;
        public uint ReadDoubleWord(long offset) { return 0; }
        public void WriteDoubleWord(long offset, uint value) { }
        public void Reset() { }

        // ---- USB cable -----------------------------------------------------------------------
        // The kernel polls PA9 (OTG VBUS sense) about 10 times a second; plugging shows
        // "THE CALCULATOR IS CONNECTED" and makes it leave soft-disconnect.
        public bool UsbPlugged { get; private set; }

        public void PlugUsb() { UsbPlugged = true; vbusPort.OnGPIO(vbusPin, true); }
        public void UnplugUsb() { UsbPlugged = false; vbusPort.OnGPIO(vbusPin, false); }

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

        private const ulong UniqueIdAddress = 0x1FF1E800;

        private readonly IMachine machine;
        private readonly BaseGPIOPort vbusPort;
        private readonly int vbusPin;
    }
}

