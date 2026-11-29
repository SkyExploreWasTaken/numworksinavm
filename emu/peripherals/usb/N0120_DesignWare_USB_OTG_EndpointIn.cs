// Fork of Renode's DesignWare_USB_OTG (renode-infrastructure master, MIT licence, (c) Antmicro)
// for the N0120 emulation. Changes are marked "N0120:".
//
// Copyright (c) 2010-2026 Antmicro
//
// This file is licensed under the MIT License.
// Full license text is available in 'LICENSE'.
//
using System;
using System.Collections.Generic;

using Antmicro.Renode.Core.Structure.Registers;
using Antmicro.Renode.Core.USB;
using Antmicro.Renode.Logging;
using Antmicro.Renode.Utilities;
using Antmicro.Renode.Core;
using Antmicro.Renode.Time;

namespace Antmicro.Renode.Peripherals.USB;

public partial class N0120_DesignWare_USB_OTG
{
    private class EndpointIn : Endpoint, IUSBPipeRead
    {
        public EndpointIn(N0120_DesignWare_USB_OTG parent, uint idx, IFlagRegisterField fifoEmptyInterruptMaskFlag) : base(parent, (ulong)Registers.DeviceEpInRegisters + 0x20 * idx, true, (byte)idx)
        {
            this.fifoEmptyInterruptMaskFlag = fifoEmptyInterruptMaskFlag;
        }

        public bool MaskMatches(EndpointInterruptMask mask)
        {
            return (mask.TransferComplete && transferCompleteInterruptFlag.Value)
                || (mask.EndpointDisabled && endpointDisabledInterruptFlag.Value)
                || (mask.InNakEffective && inNakEffectiveFlag.Value)
                || (fifoEmptyInterruptMaskFlag.Value && txFifoEmptyInterruptFlag.Value);
        }

        public void Flush()
        {
            lock(fifoLock)
            {
                fifo.Clear();
                xfrcPending = false;
            }
        }

        // N0120: a new SETUP aborts the previous control transfer. Data or a status ZLP the
        // firmware queued for a transfer the host abandoned (e.g. Windows detaching in the
        // middle of a request) must not be taken as the answer to the new request: a 1-byte
        // leftover was decoded as a device descriptor and crashed Renode on re-attach.
        public void DiscardForNewSetup()
        {
            lock(fifoLock)
            {
                fifo.Clear();
                xfrcPending = false;
                endpointEnabledFlag.Value = false;
                transferSizeField.Value = 0;
                packetCountField.Value = 0;
                ClearStall();
            }
        }

        public void SubmitData(uint data)
        {
            bool hasPacket;
            int transferSize;
            lock(fifoLock)
            {
                var bytesToTake = Math.Min(FifoAvailableSpace, sizeof(uint));
                var bytes = BitHelper.GetBytesFromValue(data, sizeof(uint), reverse: true)[0..(int)bytesToTake];
                fifo.EnqueueRange(bytes);
                parent.DebugLog("In endpoint #{0} - got {1:X08} from device, taking {2}", endpointNumber, data, bytesToTake);

                transferSize = (int)transferSizeField.Value;
                hasPacket = fifo.Count >= transferSize;
                txFifoEmptyInterruptFlag.Value = !hasPacket;
            }
            if(hasPacket)
            {
                parent.DebugLog("In endpoint #{0} - got full packet from device, notifying host", endpointNumber);
                NotifyHost(transferSize);
            }
            parent.UpdateInterrupts();
        }

        public bool TryRead(out byte[] data)
        {
            data = null;
            lock(fifoLock)
            {
                if(!Active)
                {
                    parent.WarningLog("In endpoint #{0} - host tried to read when endpoint is inactive", endpointNumber);
                    return false;
                }
                if(!endpointEnabledFlag.Value || nakStatusFlag.Value)
                {
                    parent.DebugLog("In endpoint #{0} - host tried to read an empty endpoint", endpointNumber);
                    return false;
                }
                parent.DebugLog("In endpoint #{0} - host tried to read at {1}/{2} (max: {3})", endpointNumber, fifo.Count, transferSizeField.Value, maxPacketSize.Value);
                if(fifo.Count < (int)transferSizeField.Value)
                {
                    return false;
                }
                data = fifo.DequeueRange((int)transferSizeField.Value);
                // N0120: PKTCNT counts down as packets go out (Ion's writePacket refuses to queue
                // a new packet while it is non-zero).
                if(packetCountField.Value > 0)
                {
                    packetCountField.Value -= 1;
                }
                if(fifo.Count == 0)
                {
                    // N0120: the core counts XFRSIZ down as data goes out; firmware reads it back to
                    // know how much of the transfer was sent (it stopped after 2 packets otherwise).
                    transferSizeField.Value = 0;
                    packetCountField.Value = 0;
                    txFifoEmptyInterruptFlag.Value = true;
                    // N0120: if the previous completion has not been acknowledged yet (the firmware
                    // writes the next packet first, then clears XFRC), this completion is the
                    // later one: keep it pending until that W1C, as on hardware where the packet
                    // takes some time on the wire. Lets the host take packets synchronously.
                    if(transferCompleteInterruptFlag.Value)
                    {
                        xfrcPending = true;
                    }
                    else
                    {
                        transferCompleteInterruptFlag.Value = true;
                    }
                    endpointEnabledFlag.Value = false;
                }
            }
            parent.UpdateInterrupts();
            return true;
        }

        public event Action NewPacket;

        // N0120: tell the host a packet is ready only after the time it takes on the wire.
        // Notifying synchronously let the host read the packet (and set XFRC) inside the
        // firmware's FIFO write, before the firmware cleared the previous XFRC: the W1C then
        // swallowed the new completion and DFU uploads stopped after two packets.
        protected override void OnInterruptRegisterWritten()
        {
            var update = false;
            lock(fifoLock)
            {
                if(xfrcPending && !transferCompleteInterruptFlag.Value)
                {
                    xfrcPending = false;
                    transferCompleteInterruptFlag.Value = true;
                    update = true;
                }
            }
            if(update)
            {
                parent.UpdateInterrupts();
            }
        }

        private bool xfrcPending; // N0120

        private void NotifyHost(int transferSize)
        {
            if(!parent.UsbPacketPacing)
            {
                // N0120 (fast path): the host takes the packet now; a completion that overlaps
                // the previous unacknowledged one is deferred (see TryRead / xfrcPending).
                NewPacket?.Invoke();
                return;
            }
            var ts = EmulationManager.Instance.CurrentEmulation.MasterTimeSource;
            var bytes = 4 + Math.Max(0, transferSize);
            var when = new TimeStamp(ts.ElapsedVirtualTime + TimeInterval.FromSeconds(bytes * IUSBPipeRead.SecondsPerByte), ts.Domain);
            ts.ExecuteInSyncedState(_ => NewPacket?.Invoke(), when);
        }

        // N0120: the host may have polled while the endpoint was NAKed (e.g. EPENA written
        // before CNAK); clearing NAK must let it see the data already in the FIFO.
        protected override void OnNakCleared()
        {
            bool shouldNotify;
            int transferSize;
            lock(fifoLock)
            {
                transferSize = (int)transferSizeField.Value;
                shouldNotify = endpointEnabledFlag.Value && fifo.Count >= transferSize;
            }
            if(shouldNotify)
            {
                NotifyHost(transferSize);
            }
        }

        protected override void OnEndpointEnable()
        {
            bool shouldNotify;
            int transferSize;
            lock(fifoLock)
            {
                transferSize = (int)transferSizeField.Value;
                shouldNotify = fifo.Count > 0 || transferSize == 0;
                txFifoEmptyInterruptFlag.Value = fifo.Count < transferSize;
            }
            if(shouldNotify)
            {
                NotifyHost(transferSize);
            }
            parent.UpdateInterrupts();
        }

        protected override ulong FifoAvailableSpace
        {
            get
            {
                lock(fifoLock)
                {
                    return (ulong)Math.Max(0, (int)transferSizeField.Value - fifo.Count);
                }
            }
        }

        private readonly object fifoLock = new object();
        private readonly Queue<byte> fifo = new();

        private readonly IFlagRegisterField fifoEmptyInterruptMaskFlag;
    }
}


