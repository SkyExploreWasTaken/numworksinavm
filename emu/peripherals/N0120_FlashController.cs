// STM32H72x/H73x embedded flash controller (FLASH at 0x52002000, RM0468 chapter 4) for the
// NumWorks N0120 emulation. Replaces Renode's STM32H7_FlashController.
//
// The flash array stays a MappedMemory (flashBank1, 0x08000000) so the CPU executes from it
// at full speed. This model keeps a "committed" copy of the array (what the flash cells
// really hold) and owns every change to it:
//   - FLASH_KEYR / FLASH_OPTKEYR unlock sequences (a wrong key locks the register until reset);
//   - programming: with CR.PG set, CPU stores are captured by a CPU memory-access hook
//     (installed only while PG=1, it is expensive) into the 256-bit (32-byte) write buffer.
//     A full flash word, or CR.FW, queues it; QW/BSY stay set for the program time, then the
//     word is programmed (bits can only be cleared), EOP is set and the change is written to
//     the backing file. Errors: PGSERR (store without PG, PG cleared with a non-empty buffer),
//     WRPERR (sector write-protected in WPSN_CUR), INCERR (store into another flash word while
//     the buffer is not empty), STRBERR (same byte written twice). An erroneous store is discarded.
//   - sector erase (SER + SNB + START) and bank erase (BER + START), with busy time;
//   - option bytes: OPTSR/PRAR/SCAR/WPSN/BOOT/OPTSR2 _PRG registers are copied to _CUR on
//     OPTSTART (OPT_BUSY while it runs) and persisted, because they live in flash on the
//     real chip (the N0120 bootloader sets RDP and sector write protection). An RDP
//     regression from level 1 to level 0 mass-erases the bank, as on hardware.
// Raw CPU stores into the window land in the MappedMemory before the model sees them; they
// are undone (restored from the committed copy) on the next hook call, register access or
// operation completion, so the array never shows unprogrammed data for long.
// Known gap: a store into flash while PG=0 is not seen (no hook then) and is not undone;
// `flashController Verify` reports such differences.
//
// Snapshot safety: no scheduled lambdas (busy time uses a LimitTimer); files are opened and
// closed per write (no handles in the saved state); the memory hook is re-installed after load.
using System;
using System.Collections.Generic;
using System.IO;
using System.Linq;
using Antmicro.Migrant;
using Antmicro.Migrant.Hooks;
using Antmicro.Renode.Core;
using Antmicro.Renode.Logging;
using Antmicro.Renode.Logging.Profiling;
using Antmicro.Renode.Peripherals.Bus;
using Antmicro.Renode.Peripherals.CPU;
using Antmicro.Renode.Peripherals.Memory;
using Antmicro.Renode.Peripherals.Timers;
using Antmicro.Renode.Time;

namespace Antmicro.Renode.Peripherals.MTD
{
    [AllowedTranslations(AllowedTranslation.ByteToDoubleWord | AllowedTranslation.WordToDoubleWord)]
    public class N0120_FlashController : IDoubleWordPeripheral, IKnownSize
    {
        public N0120_FlashController(IMachine machine, MappedMemory flash, ulong flashBase = 0x08000000, int sectorSize = 0x20000)
        {
            this.machine = machine;
            this.flash = flash;
            this.flashBase = flashBase;
            this.sectorSize = sectorSize;
            committed = flash.ReadBytes(0, (int)flash.Size);
            timer = new LimitTimer(machine.ClockSource, 1000000, this, "flashBusy", limit: 1,
                direction: Direction.Ascending, enabled: false, workMode: WorkMode.OneShot, eventEnabled: true);
            timer.LimitReached += OnOperationDone;
            IRQ = new GPIO();
            ResetOptionBytes();
            Reset();
        }

        public long Size => 0x1000;
        public GPIO IRQ { get; }

        // Busy times (approximate datasheet typicals; configurable from the monitor).
        public double ProgramMicroseconds { get; set; } = 20;
        public double SectorEraseMilliseconds { get; set; } = 500;
        public double BankEraseMilliseconds { get; set; } = 2000;
        public double OptionChangeMilliseconds { get; set; } = 5;
        public bool LogOperations { get; set; } = true;
        // Scale for the busy times above (1 = datasheet-typical); see N0120_OctoSpiFlash.BusyTimePercent.
        public int BusyTimePercent { get; set; } = 100;

        public void Reset()
        {
            // Volatile controller state only: the array and the option bytes are flash content.
            locked = true; keyStage = 0; keyFault = false;
            optLocked = true; optKeyStage = 0; optKeyFault = false;
            cr = 0x30; // PSIZE = 3 (LOCK is the 'locked' field)
            sr = 0;
            acr = 0x37;
            optcrBits = 0;
            optBusy = false;
            ClearBuffer();
            queue.Clear();
            current = null;
            timer.Enabled = false;
            SetHook(false);
            RestoreDirty();
            UpdateInterrupts();
        }

        // ---- persistence -------------------------------------------------------------------
        // If the file exists it becomes the flash content (a shorter file, e.g. a 512 KB image,
        // only replaces the start); otherwise the current content (loaded by boot.resc) seeds it.
        // Option bytes are kept next to it in <name>.opt.
        public void AttachBackingFile(string path)
        {
            backingPath = Path.GetFullPath(path);
            optionsPath = Path.ChangeExtension(backingPath, ".opt");
            Directory.CreateDirectory(Path.GetDirectoryName(backingPath));
            // Start from an erased bank; the file (if any) replaces its start.
            for(var i = 0; i < committed.Length; i++) { committed[i] = 0xFF; }
            if(File.Exists(backingPath))
            {
                var data = File.ReadAllBytes(backingPath);
                var n = Math.Min(data.Length, committed.Length);
                Array.Copy(data, committed, n);
                this.Log(LogLevel.Info, "Internal flash loaded from {0} ({1} bytes)", backingPath, n);
            }
            else
            {
                this.Log(LogLevel.Warning, "No internal flash image at {0}: blank (erased) flash, nothing will boot. Build a state with emu/make_state.py", backingPath);
            }
            File.WriteAllBytes(backingPath, committed);
            flash.WriteBytes(0, committed, 0, committed.Length);
            if(File.Exists(optionsPath) && LoadOptions(File.ReadAllBytes(optionsPath)))
            {
                this.Log(LogLevel.Info, "Option bytes loaded from {0}: {1}", optionsPath, OptionSummary());
            }
            else
            {
                SaveOptions();
                this.Log(LogLevel.Info, "Option bytes file created at {0}: {1}", optionsPath, OptionSummary());
            }
            ApplyBootAddress();
            EnsureHookSynced();
        }

        // Boot address (RM0468 4.4.7, BOOT pin low): the core fetches its initial SP/PC from
        // BOOT_ADD0 << 16, latched from FLASH_BOOT_CURR at every reset (power-on, NRST,
        // SYSRESETREQ, watchdog). Renode's Cortex-M applies InitVectorTableOffset on each
        // reset, so keep it equal to the option bytes. Before this, a software reset left VTOR
        // at 0 (empty ITCM) and the CPU locked up: black screen after the website update.
        public uint BootAddress => (bootCur & 0xFFFF) << 16;

        public void ApplyBootAddress()
        {
            foreach(var cpu in machine.GetSystemBus(this).GetCPUs().OfType<CortexM>())
            {
                cpu.InitVectorTableOffset = BootAddress;
            }
        }

        public string Status()
        {
            return string.Format("locked={0} optLocked={1} CR=0x{2:X8} SR=0x{3:X8} {4} queued={5} busy={6} buffer={7} programs={8} erases={9} backing={10}",
                locked, optLocked, ReadCr(), ReadSr(), OptionSummary(), queue.Count, current != null,
                bufferWord < 0 ? "empty" : string.Format("0x{0:X8} mask 0x{1:X8}", flashBase + (ulong)bufferWord, bufferMask),
                programCount, eraseCount, backingPath ?? "none");
        }

        // Compares the MappedMemory with the committed flash content (catches stores made with PG=0).
        public string Verify(bool fix = false)
        {
            EnsureHookSynced();
            RestoreDirty();
            var mem = flash.ReadBytes(0, committed.Length);
            var diffs = new List<int>();
            for(var i = 0; i < mem.Length; i++)
            {
                if(mem[i] != committed[i]) { diffs.Add(i); }
            }
            if(fix && diffs.Count > 0) { flash.WriteBytes(0, committed, 0, committed.Length); }
            return diffs.Count == 0 ? "flash array consistent"
                : string.Format("{0} byte(s) differ, first at 0x{1:X8}{2}", diffs.Count, flashBase + (ulong)diffs[0], fix ? " (restored)" : "");
        }

        // ---- bus interface -----------------------------------------------------------------
        public uint ReadDoubleWord(long offset)
        {
            EnsureHookSynced();
            RestoreDirty();
            switch((Reg)offset)
            {
            case Reg.ACR: return acr;
            case Reg.KEYR: case Reg.OPTKEYR: return 0;
            case Reg.CR: return ReadCr();
            case Reg.SR: return ReadSr();
            case Reg.CCR: return 0;
            case Reg.OPTCR: return (optLocked ? 1u : 0u) | optcrBits;
            case Reg.OPTSR_CUR: return (optsrCur & ~1u & ~OptChangeErr) | (optBusy ? 1u : 0u) | (optChangeError ? OptChangeErr : 0);
            case Reg.OPTSR_PRG: return optsrPrg;
            case Reg.OPTCCR: return 0;
            case Reg.PRAR_CUR: return prarCur;
            case Reg.PRAR_PRG: return prarPrg;
            case Reg.SCAR_CUR: return scarCur;
            case Reg.SCAR_PRG: return scarPrg;
            case Reg.WPSN_CUR: return wpsnCur;
            case Reg.WPSN_PRG: return wpsnPrg;
            case Reg.BOOT_CUR: return bootCur;
            case Reg.BOOT_PRG: return bootPrg;
            case Reg.OPTSR2_CUR: return optsr2Cur;
            case Reg.OPTSR2_PRG: return optsr2Prg;
            default:
                this.Log(LogLevel.Debug, "Read from unmodelled register 0x{0:X3}", offset);
                return 0;
            }
        }

        public void WriteDoubleWord(long offset, uint value)
        {
            EnsureHookSynced();
            RestoreDirty();
            switch((Reg)offset)
            {
            case Reg.ACR: acr = value & 0x3F; break;
            case Reg.KEYR: ConsumeKey(value); break;
            case Reg.OPTKEYR: ConsumeOptionKey(value); break;
            case Reg.CR: WriteCr(value); break;
            case Reg.CCR:
                sr &= ~(value & SrErrorAndEopMask);
                UpdateInterrupts();
                break;
            case Reg.OPTCR: WriteOptcr(value); break;
            case Reg.OPTCCR:
                if((value & OptChangeErr) != 0) { optChangeError = false; UpdateInterrupts(); }
                break;
            case Reg.OPTSR_PRG: if(CheckOptUnlocked(offset)) { optsrPrg = value; } break;
            case Reg.PRAR_PRG: if(CheckOptUnlocked(offset)) { prarPrg = value; } break;
            case Reg.SCAR_PRG: if(CheckOptUnlocked(offset)) { scarPrg = value; } break;
            case Reg.WPSN_PRG: if(CheckOptUnlocked(offset)) { wpsnPrg = value & 0xFF; } break;
            case Reg.BOOT_PRG: if(CheckOptUnlocked(offset)) { bootPrg = value; } break;
            case Reg.OPTSR2_PRG: if(CheckOptUnlocked(offset)) { optsr2Prg = value; } break;
            default:
                this.Log(LogLevel.Debug, "Write 0x{0:X8} to read-only/unmodelled register 0x{1:X3}", value, offset);
                break;
            }
        }

        // ---- control register --------------------------------------------------------------
        private uint ReadCr() => (cr & ~1u) | (locked ? 1u : 0u);

        private uint ReadSr()
        {
            var v = sr & SrErrorAndEopMask;
            if(current != null) { v |= SR_BSY; }
            if(current != null || queue.Count > 0) { v |= SR_QW; }
            if(bufferWord >= 0) { v |= SR_WBNE; }
            return v;
        }

        private void WriteCr(uint value)
        {
            if(locked)
            {
                if((value & 1) == 0) { this.Log(LogLevel.Warning, "FLASH_CR written (0x{0:X8}) while locked, ignored", value); }
                return;
            }
            var oldPg = (cr & CR_PG) != 0;
            cr = value & CrWritableMask; // FW and START are not stored
            var pg = (cr & CR_PG) != 0;
            if(oldPg && !pg)
            {
                if(bufferWord >= 0)
                {
                    this.Log(LogLevel.Warning, "PG cleared with a partially filled write buffer: PGSERR");
                    ClearBuffer();
                    SetError(SR_PGSERR);
                }
            }
            if((value & CR_FW) != 0) { ForceWrite(); }
            if((value & CR_START) != 0) { StartErase(); }
            if((value & 1) != 0)
            {
                locked = true;
                keyStage = 0;
            }
            EnsureHookSynced();
            UpdateInterrupts();
        }

        private void ConsumeKey(uint value)
        {
            if(keyFault) { return; }
            if(!locked) { this.Log(LogLevel.Warning, "FLASH_KEYR written while unlocked, ignored"); return; }
            if(keyStage == 0 && value == Key1) { keyStage = 1; return; }
            if(keyStage == 1 && value == Key2) { keyStage = 0; locked = false; EnsureHookSynced(); return; }
            keyFault = true;
            this.Log(LogLevel.Warning, "Wrong FLASH_KEYR sequence (0x{0:X8}): FLASH_CR locked until reset", value);
        }

        private void ConsumeOptionKey(uint value)
        {
            if(optKeyFault) { return; }
            if(!optLocked) { return; }
            if(optKeyStage == 0 && value == OptKey1) { optKeyStage = 1; return; }
            if(optKeyStage == 1 && value == OptKey2) { optKeyStage = 0; optLocked = false; return; }
            optKeyFault = true;
            this.Log(LogLevel.Warning, "Wrong FLASH_OPTKEYR sequence (0x{0:X8}): FLASH_OPTCR locked until reset", value);
        }

        private bool CheckOptUnlocked(long offset)
        {
            if(!optLocked) { return true; }
            this.Log(LogLevel.Warning, "Option register 0x{0:X3} written while OPTLOCK=1, ignored", offset);
            return false;
        }

        private void WriteOptcr(uint value)
        {
            if(optLocked)
            {
                if((value & 1) == 0) { this.Log(LogLevel.Warning, "FLASH_OPTCR written (0x{0:X8}) while OPTLOCK=1, ignored", value); }
                return;
            }
            optcrBits = value & (OPTCR_PG_OTP | OPTCR_OPTCHANGEERRIE);
            if((value & OPTCR_MER) != 0) { Enqueue(new Operation { Kind = OpKind.BankErase }); }
            if((value & OPTCR_OPTSTART) != 0) { StartOptionChange(); }
            if((value & 1) != 0) { optLocked = true; optKeyStage = 0; }
            UpdateInterrupts();
        }

        // ---- programming -------------------------------------------------------------------
        private void EnsureHookSynced()
        {
            SetHook(!locked && (cr & CR_PG) != 0);
        }

        private void SetHook(bool enable)
        {
            if(hookInstalled == enable) { return; }
            try
            {
                foreach(var cpu in machine.GetSystemBus(this).GetCPUs().OfType<ICPUWithMemoryAccessHooks>())
                {
                    cpu.SetHookAtMemoryAccess(enable ? (MemoryAccessHook)OnMemoryAccess : null);
                }
                hookInstalled = enable;
            }
            catch(Exception e)
            {
                if(!enable)
                {
                    hookInstalled = false;
                }
                this.Log(LogLevel.Warning, "Could not {0} programming hook: {1}", enable ? "install" : "remove", e.Message);
            }
        }

        private void OnMemoryAccess(ulong pc, MemoryOperation operation, ulong virtualAddress, ulong physicalAddress, uint width, ulong value)
        {
            if(operation != MemoryOperation.MemoryWrite) { return; }
            if(physicalAddress < flashBase || physicalAddress >= flashBase + (ulong)committed.Length) { return; }
            RestoreDirty(); // earlier stores have landed by now
            var offset = (long)(physicalAddress - flashBase);
            for(var i = 0; i < (int)width; i++)
            {
                if(offset + i >= committed.Length) { break; }
                var w = (offset + i) & ~(long)(WordSize - 1);
                if(w >= 0 && w < committed.Length && !dirty.Contains(w)) { dirty.Add(w); }
            }
            if((cr & CR_PG) == 0 || locked)
            {
                SetError(SR_PGSERR);
                return;
            }
            if((sr & (SR_PGSERR | SR_WRPERR | SR_STRBERR | SR_INCERR)) != 0)
            {
                // Programming is blocked while a programming error is pending.
                SetError(SR_PGSERR);
                return;
            }
            if(IsWriteProtected(offset))
            {
                this.Log(LogLevel.Warning, "Store to write-protected sector {0} at 0x{1:X8} (PC 0x{2:X8}): WRPERR", offset / sectorSize, physicalAddress, pc);
                ClearBuffer();
                SetError(SR_WRPERR);
                return;
            }
            var word = offset & ~(long)(WordSize - 1);
            if(word < 0 || word + WordSize > committed.Length)
            {
                this.Log(LogLevel.Warning, "Store at 0x{0:X8} outside full flash word bounds: INCERR", physicalAddress);
                ClearBuffer();
                SetError(SR_INCERR);
                return;
            }
            if(bufferWord >= 0 && bufferWord != word)
            {
                this.Log(LogLevel.Warning, "Store at 0x{0:X8} outside the buffered flash word 0x{1:X8}: INCERR", physicalAddress, flashBase + (ulong)bufferWord);
                ClearBuffer();
                SetError(SR_INCERR);
                return;
            }
            bufferWord = word;
            for(var i = 0; i < (int)width; i++)
            {
                if(offset + i >= committed.Length)
                {
                    this.Log(LogLevel.Warning, "Store at 0x{0:X8} exceeds flash bounds: INCERR", physicalAddress);
                    ClearBuffer();
                    SetError(SR_INCERR);
                    return;
                }
                var idx = (int)(offset - word) + i;
                if(idx >= WordSize)
                {
                    this.Log(LogLevel.Warning, "Store at 0x{0:X8} crosses a flash word boundary: INCERR", physicalAddress);
                    ClearBuffer();
                    SetError(SR_INCERR);
                    return;
                }
                if((bufferMask & (1u << idx)) != 0)
                {
                    this.Log(LogLevel.Warning, "Byte 0x{0:X8} written twice in the write buffer: STRBERR", flashBase + (ulong)(word + idx));
                    ClearBuffer();
                    SetError(SR_STRBERR);
                    return;
                }
                bufferData[idx] = (byte)(value >> (8 * i));
                bufferMask |= 1u << idx;
            }
            if(bufferMask == 0xFFFFFFFF) { QueueBuffer(); }
        }

        private void ForceWrite()
        {
            if(bufferWord >= 0) { QueueBuffer(); }
        }

        private void QueueBuffer()
        {
            var data = new byte[WordSize];
            for(var i = 0; i < WordSize; i++)
            {
                data[i] = (bufferMask & (1u << i)) != 0 ? bufferData[i] : (byte)0xFF;
            }
            Enqueue(new Operation { Kind = OpKind.Program, Offset = bufferWord, Data = data });
            ClearBuffer();
        }

        private void ClearBuffer()
        {
            bufferWord = -1;
            bufferMask = 0;
        }

        private void StartErase()
        {
            if((cr & CR_BER) != 0)
            {
                Enqueue(new Operation { Kind = OpKind.BankErase });
            }
            else if((cr & CR_SER) != 0)
            {
                var sector = (int)((cr >> 8) & 0x7);
                var sectorOffset = (long)sector * sectorSize;
                if(sectorOffset < 0 || sectorOffset >= committed.Length)
                {
                    this.Log(LogLevel.Warning, "Sector erase SNB={0} (offset 0x{1:X}) out of flash bounds (0x{2:X}): PGSERR", sector, sectorOffset, committed.Length);
                    SetError(SR_PGSERR);
                    return;
                }
                Enqueue(new Operation { Kind = OpKind.SectorErase, Offset = sectorOffset });
            }
            else
            {
                this.Log(LogLevel.Warning, "START set with neither SER nor BER: PGSERR");
                SetError(SR_PGSERR);
            }
        }

        private void StartOptionChange()
        {
            if(optBusy) { return; }
            optBusy = true;
            Enqueue(new Operation { Kind = OpKind.Options });
        }

        private void Enqueue(Operation op)
        {
            queue.Add(op);
            if(current == null) { StartNext(); }
        }

        private void StartNext()
        {
            if(queue.Count == 0) { current = null; return; }
            current = queue[0];
            queue.RemoveAt(0);
            double us;
            switch(current.Kind)
            {
            case OpKind.Program: us = ProgramMicroseconds; break;
            case OpKind.SectorErase: us = SectorEraseMilliseconds * 1000; break;
            case OpKind.BankErase: us = BankEraseMilliseconds * 1000; break;
            default: us = OptionChangeMilliseconds * 1000; break;
            }
            timer.Enabled = false;
            timer.Value = 0;
            timer.Limit = (ulong)Math.Max(1, Math.Round(us * BusyTimePercent / 100.0));
            timer.Enabled = true;
        }

        private void OnOperationDone()
        {
            timer.Enabled = false;
            RestoreDirty();
            var op = current;
            current = null;
            if(op != null) { Execute(op); }
            StartNext();
            UpdateInterrupts();
        }

        private void Execute(Operation op)
        {
            switch(op.Kind)
            {
            case OpKind.Program:
            {
                if(op.Offset < 0 || op.Offset + WordSize > committed.Length || op.Data == null || op.Data.Length < WordSize)
                {
                    this.Log(LogLevel.Warning, "Program offset 0x{0:X8} out of bounds (flash size 0x{1:X}): PGSERR", op.Offset, committed.Length);
                    sr |= SR_PGSERR;
                    break;
                }
                var virgin = true;
                for(var i = 0; i < WordSize; i++)
                {
                    if(committed[op.Offset + i] != 0xFF) { virgin = false; }
                    committed[op.Offset + i] &= op.Data[i];
                }
                if(!virgin)
                {
                    this.Log(LogLevel.Warning, "Flash word 0x{0:X8} programmed while not erased (ECC would be invalid on hardware)", flashBase + (ulong)op.Offset);
                }
                Commit(op.Offset, WordSize);
                programCount++;
                if(LogOperations)
                {
                    this.Log(LogLevel.Info, "Programmed flash word 0x{0:X8}: {1}", flashBase + (ulong)op.Offset,
                        BitConverter.ToString(committed, (int)op.Offset, WordSize).Replace("-", " "));
                }
                sr |= SR_EOP;
                break;
            }
            case OpKind.SectorErase:
                if(op.Offset < 0 || op.Offset >= committed.Length)
                {
                    this.Log(LogLevel.Warning, "Sector erase offset 0x{0:X8} out of bounds (flash size 0x{1:X}): PGSERR", op.Offset, committed.Length);
                    sr |= SR_PGSERR;
                    break;
                }
                if(IsWriteProtected(op.Offset))
                {
                    this.Log(LogLevel.Warning, "Erase of write-protected sector {0}: WRPERR", op.Offset / sectorSize);
                    sr |= SR_WRPERR;
                    break;
                }
                var eraseLen = (int)Math.Min(sectorSize, committed.Length - op.Offset);
                Erase(op.Offset, eraseLen);
                if(LogOperations) { this.Log(LogLevel.Info, "Erased sector {0} (0x{1:X8})", op.Offset / sectorSize, flashBase + (ulong)op.Offset); }
                sr |= SR_EOP;
                break;
            case OpKind.BankErase:
                if((wpsnCur & SectorMask) != SectorMask)
                {
                    this.Log(LogLevel.Warning, "Bank erase with write-protected sectors (WPSN 0x{0:X2}): WRPERR", wpsnCur);
                    sr |= SR_WRPERR;
                    break;
                }
                Erase(0, committed.Length);
                if(LogOperations) { this.Log(LogLevel.Info, "Bank erased"); }
                sr |= SR_EOP;
                break;
            case OpKind.Options:
                ApplyOptionBytes();
                optBusy = false;
                break;
            }
        }

        private void ApplyOptionBytes()
        {
            var oldRdp = (optsrCur >> 8) & 0xFF;
            var newRdp = (optsrPrg >> 8) & 0xFF;
            if(oldRdp == RdpLevel2 && newRdp != RdpLevel2)
            {
                this.Log(LogLevel.Warning, "RDP level 2 is permanent: option change rejected (OPTCHANGEERR)");
                optChangeError = true;
                return;
            }
            if(oldRdp != RdpLevel0 && oldRdp != RdpLevel2 && newRdp == RdpLevel0)
            {
                this.Log(LogLevel.Warning, "RDP regression from level 1 to level 0: mass erase of the user flash");
                Erase(0, committed.Length);
            }
            optsrCur = optsrPrg & ~(1u | OptChangeErr);
            prarCur = prarPrg; scarCur = scarPrg; wpsnCur = wpsnPrg; bootCur = bootPrg; optsr2Cur = optsr2Prg;
            SaveOptions();
            ApplyBootAddress(); // takes effect at the next reset, as on the chip
            if(LogOperations) { this.Log(LogLevel.Info, "Option bytes programmed: {0}", OptionSummary()); }
        }

        private void Erase(long offset, int length)
        {
            if(offset < 0 || offset >= committed.Length || length <= 0) { return; }
            var clamped = (int)Math.Min(length, committed.Length - offset);
            for(var i = 0; i < clamped; i++) { committed[offset + i] = 0xFF; }
            Commit(offset, clamped);
            eraseCount++;
        }

        // Writes committed[offset..] to the array and to the backing file.
        private void Commit(long offset, int length)
        {
            if(offset < 0 || offset >= committed.Length || length <= 0) { return; }
            var clamped = (int)Math.Min(length, committed.Length - offset);
            flash.WriteBytes(offset, committed, (int)offset, clamped);
            if(backingPath == null) { return; }
            try
            {
                using(var f = new FileStream(backingPath, FileMode.OpenOrCreate, FileAccess.Write, FileShare.ReadWrite))
                {
                    f.Seek(offset, SeekOrigin.Begin);
                    f.Write(committed, (int)offset, clamped);
                }
            }
            catch(Exception e)
            {
                this.Log(LogLevel.Error, "Could not write {0}: {1}", backingPath, e.Message);
            }
        }

        private void RestoreDirty()
        {
            if(dirty.Count == 0) { return; }
            foreach(var w in dirty)
            {
                if(w < 0 || w >= committed.Length) { continue; }
                var len = (int)Math.Min(WordSize, committed.Length - w);
                if(len > 0)
                {
                    flash.WriteBytes(w, committed, (int)w, len);
                }
            }
            dirty.Clear();
        }

        private bool IsWriteProtected(long offset)
        {
            var sector = (int)(offset / sectorSize);
            return sector < 8 && (wpsnCur & (1u << sector)) == 0;
        }

        private void SetError(uint flag)
        {
            sr |= flag;
            UpdateInterrupts();
        }

        private void UpdateInterrupts()
        {
            // Interrupt enables are CR bits 16..28, at the same positions as the SR flags.
            var pending = (sr & SrErrorAndEopMask & cr) != 0 || (optChangeError && (optcrBits & OPTCR_OPTCHANGEERRIE) != 0);
            IRQ.Set(pending);
        }

        // ---- option bytes ------------------------------------------------------------------
        private void ResetOptionBytes()
        {
            // Factory state: RDP level 0 (0xAA), no write protection, IWDG/reset options set.
            optsrCur = optsrPrg = 0x0006AAF0;
            prarCur = prarPrg = 0x000000FF;  // PROT_AREA_START > END: no PCROP area
            scarCur = scarPrg = 0x000000FF;  // no secure area
            wpsnCur = wpsnPrg = 0xFF;        // no sector protected
            bootCur = bootPrg = 0x1FF00800;  // BOOT_ADD0 = 0x0800 (0x08000000), BOOT_ADD1 = 0x1FF0 (system memory)
            optsr2Cur = optsr2Prg = 0;
        }

        private string OptionSummary()
        {
            var rdp = (optsrCur >> 8) & 0xFF;
            return string.Format("RDP=0x{0:X2}(level {1}) WPSN=0x{2:X2} OPTSR=0x{3:X8} BOOT=0x{4:X8}",
                rdp, rdp == RdpLevel0 ? 0 : rdp == RdpLevel2 ? 2 : 1, wpsnCur, optsrCur, bootCur);
        }

        private void SaveOptions()
        {
            if(optionsPath == null) { return; }
            var vals = new uint[] { OptMagic, optsrCur, prarCur, scarCur, wpsnCur, bootCur, optsr2Cur };
            var bytes = new byte[vals.Length * 4];
            for(var i = 0; i < vals.Length; i++) { BitConverter.GetBytes(vals[i]).CopyTo(bytes, i * 4); }
            try { File.WriteAllBytes(optionsPath, bytes); }
            catch(Exception e) { this.Log(LogLevel.Error, "Could not write {0}: {1}", optionsPath, e.Message); }
        }

        private bool LoadOptions(byte[] b)
        {
            if(b.Length < 28 || BitConverter.ToUInt32(b, 0) != OptMagic) { return false; }
            optsrCur = optsrPrg = BitConverter.ToUInt32(b, 4);
            prarCur = prarPrg = BitConverter.ToUInt32(b, 8);
            scarCur = scarPrg = BitConverter.ToUInt32(b, 12);
            wpsnCur = wpsnPrg = BitConverter.ToUInt32(b, 16);
            bootCur = bootPrg = BitConverter.ToUInt32(b, 20);
            optsr2Cur = optsr2Prg = BitConverter.ToUInt32(b, 24);
            return true;
        }

        [PostDeserialization]
        private void AfterLoad()
        {
            // Never touch machine.SystemBus inside [PostDeserialization]: during Migrant
            // snapshot restoration, SystemBus and CPU objects may not be fully deserialized
            // or registered yet, which causes a crash. Leave hookInstalled = false here and
            // lazily sync the hook via EnsureHookSynced() on the next register access,
            // AttachBackingFile, or Verify.
            hookInstalled = false;
        }

        private class Operation
        {
            public OpKind Kind;
            public long Offset;
            public byte[] Data;
        }

        private enum OpKind { Program, SectorErase, BankErase, Options }

        private enum Reg
        {
            ACR = 0x00, KEYR = 0x04, OPTKEYR = 0x08, CR = 0x0C, SR = 0x10, CCR = 0x14, OPTCR = 0x18,
            OPTSR_CUR = 0x1C, OPTSR_PRG = 0x20, OPTCCR = 0x24, PRAR_CUR = 0x28, PRAR_PRG = 0x2C,
            SCAR_CUR = 0x30, SCAR_PRG = 0x34, WPSN_CUR = 0x38, WPSN_PRG = 0x3C, BOOT_CUR = 0x40, BOOT_PRG = 0x44,
            OPTSR2_CUR = 0x70, OPTSR2_PRG = 0x74,
        }

        private const uint Key1 = 0x45670123, Key2 = 0xCDEF89AB;
        private const uint OptKey1 = 0x08192A3B, OptKey2 = 0x4C5D6E7F;
        private const uint CR_PG = 1u << 1, CR_SER = 1u << 2, CR_BER = 1u << 3, CR_FW = 1u << 6, CR_START = 1u << 7;
        // PG SER BER PSIZE SNB CRC_EN and the interrupt enables (16..28).
        private const uint CrWritableMask = 0x1FFF873E;
        private const uint SR_BSY = 1u << 0, SR_WBNE = 1u << 1, SR_QW = 1u << 2;
        private const uint SR_EOP = 1u << 16, SR_WRPERR = 1u << 17, SR_PGSERR = 1u << 18, SR_STRBERR = 1u << 19, SR_INCERR = 1u << 21;
        private const uint SrErrorAndEopMask = 0x1FEF0000;
        private const uint OPTCR_OPTSTART = 1u << 1, OPTCR_MER = 1u << 4, OPTCR_PG_OTP = 1u << 5, OPTCR_OPTCHANGEERRIE = 1u << 30;
        private const uint OptChangeErr = 1u << 30;
        private const uint RdpLevel0 = 0xAA, RdpLevel2 = 0xCC;
        private const uint SectorMask = 0xFF;
        private const uint OptMagic = 0x424F304E; // "N0OB"
        private const int WordSize = 32;

        private readonly IMachine machine;
        private readonly MappedMemory flash;
        private readonly ulong flashBase;
        private readonly int sectorSize;
        private byte[] committed;
        private readonly LimitTimer timer;
        private readonly List<Operation> queue = new List<Operation>(); // List/arrays only: snapshot-friendly
        private readonly List<long> dirty = new List<long>();
        private readonly byte[] bufferData = new byte[WordSize];
        private Operation current;
        private long bufferWord = -1;
        private uint bufferMask;
        [Transient]
        private bool hookInstalled;
        private bool locked, keyFault, optLocked, optKeyFault, optBusy, optChangeError;
        private int keyStage, optKeyStage;
        private uint cr, sr, acr, optcrBits;
        private uint optsrCur, optsrPrg, prarCur, prarPrg, scarCur, scarPrg, wpsnCur, wpsnPrg, bootCur, bootPrg, optsr2Cur, optsr2Prg;
        private int programCount, eraseCount;
        private string backingPath, optionsPath;
    }
}
