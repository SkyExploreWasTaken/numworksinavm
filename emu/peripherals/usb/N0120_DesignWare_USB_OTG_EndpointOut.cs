// Fork of Renode's DesignWare_USB_OTG (renode-infrastructure master, MIT licence, (c) Antmicro)
// for the N0120 emulation. Changes are marked "N0120:".
//
// Copyright (c) 2010-2026 Antmicro
//
// This file is licensed under the MIT License.
// Full license text is available in 'LICENSE'.
//
using Antmicro.Renode.Core.USB;
using Antmicro.Renode.Logging;
using Antmicro.Renode.Utilities;
using Antmicro.Renode.Utilities.Packets;

namespace Antmicro.Renode.Peripherals.USB;

public partial class N0120_DesignWare_USB_OTG
{
    private class EndpointOut : Endpoint, IUSBPipeWrite
    {
        public EndpointOut(N0120_DesignWare_USB_OTG parent, uint idx) : base(parent, (ulong)Registers.DeviceEpOutRegisters + 0x20 * idx, false, (byte)idx)
        {
            // Intentionally left empty
        }

        public bool MaskMatches(EndpointInterruptMask mask)
        {
            return (mask.TransferComplete && transferCompleteInterruptFlag.Value)
                || (mask.EndpointDisabled && endpointDisabledInterruptFlag.Value)
                || (mask.SetupPhaseDone && setupPhaseDoneInterruptFlag.Value);
        }

        public void SetInterruptsForPacket(RxPacket packet)
        {
            if(packet.Data.Length > 0)
            {
                transferCompleteInterruptFlag.Value = true;
            }
            if(packet.IsSetup)
            {
                setupPhaseDoneInterruptFlag.Value = true;
                setupPacketReceivedInterruptFlag.Value = true;
            }
        }

        // N0120: the host (USB/IP thread) and the firmware (CPU thread, CNAK/EPENA) both reach
        // the held-packet queue; without a lock packets were duplicated/reordered under load.
        public void Write(byte[] data)
        {
            lock(pendingOut)
            {
                WriteLocked(data);
            }
        }

        private void WriteLocked(byte[] data)
        {
            if(!Active || nakStatusFlag.Value || pendingOut.Count > 0)
            {
                // N0120: a real device NAKs and the host retries; keep the packet until the
                // firmware clears NAK / enables the endpoint instead of dropping it.
                if(pendingOut.Count >= MaxPendingOutPackets)
                {
                    parent.Log(LogLevel.Warning, "Out endpoint #{0} - pending packet queue full ({1}), dropping newest packet", endpointNumber, MaxPendingOutPackets);
                    return;
                }
                parent.DebugLog("Out endpoint #{0} - host wrote while NAK/inactive, holding the packet", endpointNumber);
                pendingOut.Enqueue(data);
                return;
            }
            Deliver(data);
        }

        private void Deliver(byte[] data)
        {
            if(data.Length > EffectiveMaxPacketSize) // N0120: was maxPacketSize.Value (wrong for EP0)
            {
                parent.WarningLog("Out endpoint #{0} - host didn't respect max packet size, ignoring packet", endpointNumber);
                return;
            }
            parent.DebugLog("Out endpoint #{0} - writing out packet from host - {1}", endpointNumber, data.ToLazyHexString());
            parent.rxFifoPackets.Enqueue(new RxPacket
            {
                IsSetup = false,
                Endpoint = endpointNumber,
                Data = data
            });
            parent.UpdateInterrupts();
        }

        protected override void OnNakCleared() { FlushPending(); }
        protected override void OnEndpointEnable() { FlushPending(); }

        private void FlushPending()
        {
            lock(pendingOut)
            {
                while(pendingOut.Count > 0 && Active && !nakStatusFlag.Value)
                {
                    Deliver(pendingOut.Dequeue());
                }
            }
        }

        public void ClearPending()
        {
            lock(pendingOut)
            {
                pendingOut.Clear();
            }
        }

        private const int MaxPendingOutPackets = 256;
        private readonly System.Collections.Generic.Queue<byte[]> pendingOut = new System.Collections.Generic.Queue<byte[]>(); // N0120

        public void SetupPacketWrite(SetupPacket packet)
        {
            // N0120: a SETUP always starts a new control transfer; status-stage ZLPs still held
            // from the previous one must not be delivered as this transfer's data stage.
            ClearPending();
            ClearStall();
            if(!Active)
            {
                parent.WarningLog("Out endpoint #{0} - host tried to write setup when endpoint is inactive", endpointNumber);
                return;
            }
            parent.DebugLog("Out endpoint #{0} - writing setup packet from host - {1}", endpointNumber, packet);
            if(parent.LogSetupPackets) { parent.InfoLog("SETUP ep{0}: {1}", endpointNumber, packet); } // N0120: timestamps of host requests (DFU traffic)
            parent.rxFifoPackets.Enqueue(new RxPacket
            {
                IsSetup = true,
                Endpoint = endpointNumber,
                Data = Packet.Encode(packet)
            });
            parent.UpdateInterrupts();
        }
    }
}




