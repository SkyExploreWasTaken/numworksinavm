// Fork of Renode's DesignWare_USB_OTG (renode-infrastructure master, MIT licence, (c) Antmicro)
// for the N0120 emulation. Changes are marked "N0120:".
//
// Copyright (c) 2010-2026 Antmicro
//
// This file is licensed under the MIT License.
// Full license text is available in 'LICENSE'.
//
using System;

using Antmicro.Renode.Core.Structure.Registers;
using Antmicro.Renode.Core.USB;

namespace Antmicro.Renode.Peripherals.USB;

public partial class N0120_DesignWare_USB_OTG
{
    private class Endpoint
    {
        public Endpoint(N0120_DesignWare_USB_OTG parent, ulong offset, bool isIn, byte endpointNumber)
        {
            this.parent = parent;
            this.endpointNumber = endpointNumber;
            DefineRegisters(offset, isIn, endpointNumber == 0);
        }

        public IEnumRegisterField<EndpointTransferType> EndpointTransferTypeField { get; private set; }

        public bool Active => endpointActiveFlag.Value;

        // N0120: expose STALL state and event so control transfers abort cleanly instead of hanging.
        public bool IsStalled => stallFlag.Value;

        public void ClearStall() => stallFlag.Value = false;

        public event Action Stalled;

        // N0120: for EP0, MPSIZ is a 2-bit code (0 = 64, 1 = 32, 2 = 16, 3 = 8 bytes), not a byte count.
        public int EffectiveMaxPacketSize => endpointNumber == 0 ? 64 >> (int)(maxPacketSize.Value & 3) : (int)maxPacketSize.Value;

        protected void DefineRegisters(ulong offset, bool isIn, bool isEp0)
        {
            var alwaysTrue = (bool _) => true;
            var reg = ((Registers)((ulong)Registers.Control + offset)).Define(parent)
                .WithValueField(0, 11, out maxPacketSize, name: "Max packet size (MPSIZ)")
                .WithReservedBits(11, 4)
                .WithFlag(15, out endpointActiveFlag, valueProviderCallback: isEp0 ? alwaysTrue : null, name: "USB Endpoint enabled (USBAEP)")
                .WithTaggedFlag("Endpoint data PID (EONUM/DPID)", 16)
                .WithFlag(17, out nakStatusFlag, mode: FieldMode.Read, name: "NAK status (NAKSTS)")
                .WithEnumField<DoubleWordRegister, EndpointTransferType>(18, 2, out var endpointTransferTypeField, name: "Endpoint transfer type (EPTYP)")
                .If(isIn)
                    .Then(reg => reg.WithReservedBits(20, 1))
                    .Else(reg => reg.WithTaggedFlag("Snoop mode (SNPM)", 20))
                .WithFlag(21, out stallFlag, changeCallback: (_, value) =>
                {
                    if(value)
                    {
                        Stalled?.Invoke();
                    }
                }, name: "STALL handshake (STALL)") // N0120: was tagged
                .If(isIn)
                    .Then(reg => reg.WithTag("Tx FIFO number (TXFNUM)", 22, 4))
                    .Else(reg => reg.WithReservedBits(22, 4))
                // The TRM doesn't say what happens when both fields are set at once
                .WithFlag(26, mode: FieldMode.Write, writeCallback: (_, value) =>
                {
                    if(value)
                    {
                        nakStatusFlag.Value = false;
                        OnNakCleared(); // N0120: deliver OUT data the host sent while NAKed
                    }
                }, name: "Clear NAK (CNAK)")
                .WithFlag(27, mode: FieldMode.Write, writeCallback: (_, value) =>
                {
                    if(value)
                    {
                        nakStatusFlag.Value = true;
                        if(isIn)
                        {
                            inNakEffectiveFlag.Value = true; // N0120: SNAK takes effect immediately
                            parent.UpdateInterrupts();
                        }
                    }
                }, name: "Set NAK (SNAK)")
                .WithTaggedFlag("Set DATA0 PID/Set even frame (SD0PID/SEVNFRM)", 28)
                .WithTaggedFlag("Set odd frame (SODDFRM)", 29)
                .WithTaggedFlag("Endpoint disable (EPDIS)", 30)
                .WithFlag(31, out endpointEnabledFlag, mode: FieldMode.Read | FieldMode.Set, valueProviderCallback: !isIn && isEp0 ? alwaysTrue : null, changeCallback: (_, value) =>
                {
                    if(value)
                    {
                        OnEndpointEnable();
                    }
                }, name: "Endpoint enable (EPENA)");
            // Some `valueProviderCallback`s provide non-0 values, run them so that fields have correct values
            reg.Read();

            ((Registers)((ulong)Registers.Interrupt + offset)).Define(parent)
                .WithFlag(0, out transferCompleteInterruptFlag, mode: FieldMode.Read | FieldMode.WriteOneToClear, name: "Transfer complete (XFRC)")
                .WithFlag(1, out endpointDisabledInterruptFlag, mode: FieldMode.Read | FieldMode.WriteOneToClear, name: "Endpoint disabled (EPD)")
                .WithTaggedFlag("AHB error (AHBERR)", 2)
                .If(isIn)
                    .Then(reg => reg
                        .WithTaggedFlag("Timeout condition (TOC)", 3)
                        .WithTaggedFlag("IN token received when Tx Fifo empty (ITTXFE)", 4)
                        .WithTaggedFlag("IN token received with EP mismatch (INEPNM)", 5)
                        .WithFlag(6, out inNakEffectiveFlag, mode: FieldMode.Read | FieldMode.WriteOneToClear, name: "IN endpoint NAK effective (INEPNE)") // N0120: was tagged
                        .WithFlag(7, out txFifoEmptyInterruptFlag, mode: FieldMode.Read, name: "TX Fifo empty (TXFE)"))
                    .Else(reg => reg
                        .WithFlag(3, out setupPhaseDoneInterruptFlag, mode: FieldMode.Read | FieldMode.WriteOneToClear, name: "Setup phase done (STUP)")
                        .WithTaggedFlag("Out token received when endpoint disabled (OTEPDIS)", 4)
                        .WithTaggedFlag("Status phase received for control write (STSPHSRX)", 5)
                        .WithTaggedFlag("Back-to-back SETUP packets received (B2BSTUP)", 6)
                        .WithReservedBits(7, 1))
                .WithTaggedFlag("Buffer not available (BNA)", 9)
                .WithReservedBits(10, 1)
                .If(isIn)
                    .Then(reg => reg
                        .WithTaggedFlag("Packet dropped status (PKTDRPSTS)", 11)
                        .WithReservedBits(12, 1))
                    .Else(reg => reg
                        .WithReservedBits(11, 1)
                        .WithTaggedFlag("Babble error (BERR)", 12))
                .WithTaggedFlag("Negative acknowledge (NAK)", 13)
                .If(isIn)
                    .Then(reg => reg.WithReservedBits(14, 2))
                    .Else(reg => reg
                        .WithTaggedFlag("Not yet (NYET)", 14)
                        .WithFlag(15, out setupPacketReceivedInterruptFlag, mode: FieldMode.Read | FieldMode.WriteOneToClear, name: "Setup packet received (STPKTRX)"))
                .WithReservedBits(16, 16)
                .WithWriteCallback((_, __) => OnInterruptRegisterWritten()) // N0120
                .WithChangeCallback((_, __) => parent.UpdateInterrupts());
            ((Registers)((ulong)Registers.TransferSize + offset)).Define(parent)
                .WithValueField(0, 19, out transferSizeField, name: "Transfer size (XFRSIZ)")
                .WithValueField(19, 10, out packetCountField, name: "Packet count (PKTCNT)") // N0120: was a tag; Ion waits for it to reach 0
                .WithTag("Received data PID/SETUP packet count/Multi count (RXDPID/STUPCNT/MCNT)", 29, 2)
                .WithReservedBits(31, 1);
            ((Registers)((ulong)Registers.DmaAddress + offset)).Define(parent)
                .WithTag("DMA address (DMAADDR)", 0, 32);
            if(isIn)
            {
                ((Registers)((ulong)Registers.FifoStatus + offset)).Define(parent)
                    .WithValueField(0, 16, mode: FieldMode.Read, valueProviderCallback: _ => (FifoAvailableSpace + 3) / 4, name: "Tx FIFO space available (INEPTFSAV)");
            }
            EndpointTransferTypeField = endpointTransferTypeField;
        }

        // N0120: called after the firmware wrote this endpoint's interrupt register (W1C).
        protected virtual void OnInterruptRegisterWritten()
        {
            // Intentionally left empty
        }

        // N0120: called when firmware writes CNAK.
        protected virtual void OnNakCleared()
        {
            // Intentionally left empty
        }

        protected virtual void OnEndpointEnable()
        {
            // Intentionally left empty
        }

        protected virtual ulong FifoAvailableSpace => 0;

        protected IValueRegisterField maxPacketSize;
        protected IValueRegisterField transferSizeField;
        protected IValueRegisterField packetCountField; // N0120

        // This endpoint is active from a USB logic standpoint (ie. the revelant interface has been activated)
        protected IFlagRegisterField endpointActiveFlag;
        // This endpoint is waiting for relevant IN/OUT requests to send/receive data
        protected IFlagRegisterField endpointEnabledFlag;
        protected IFlagRegisterField nakStatusFlag;
        protected IFlagRegisterField stallFlag; // N0120
        protected IFlagRegisterField inNakEffectiveFlag; // N0120
        protected IFlagRegisterField transferCompleteInterruptFlag;
        protected IFlagRegisterField endpointDisabledInterruptFlag;
        protected IFlagRegisterField setupPhaseDoneInterruptFlag;
        protected IFlagRegisterField txFifoEmptyInterruptFlag;
        protected IFlagRegisterField setupPacketReceivedInterruptFlag;

        protected readonly byte endpointNumber;
        protected readonly N0120_DesignWare_USB_OTG parent;

        private enum Registers
        {
            Control = 0x0,
            Interrupt = 0x8,
            TransferSize = 0x10,
            DmaAddress = 0x14,
            FifoStatus = 0x18, // only for IN endpoints
        }
    }
}



