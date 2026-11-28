import time
m = emulationManager.Instance.CurrentEmulation.Machines[0]
cpu = m["sysbus.cpu"]
print "PERF host=%.3f instr=%d pc=0x%08X vt=%s" % (time.time(), cpu.ExecutedInstructions, int(cpu.PC.RawValue), m.ElapsedVirtualTime.TimeElapsed)
