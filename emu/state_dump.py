# Runs inside Renode's monitor (IronPython 2.7). Prints CPU state and top of stack.
m = emulationManager.Instance.CurrentEmulation.Machines[0]
cpu = m["sysbus.cpu"]
bus = m.SystemBus
def reg(n):
    return int(cpu.GetRegister(n).RawValue)
print "STATE PC=0x%08X SP=0x%08X LR=0x%08X" % (reg(15), reg(13), reg(14))
print "STATE " + " ".join("R%d=0x%08X" % (i, reg(i)) for i in range(13))
sp = reg(13)
print "STACK " + " ".join("0x%08X" % bus.ReadDoubleWord(sp + 4 * i) for i in range(24))
WATCH = [0x2403FCA0, 0x2403FCA4]
print "WATCH " + " ".join("[0x%08X]=0x%08X" % (a, bus.ReadDoubleWord(a)) for a in WATCH)
print "TIME %s" % m.ElapsedVirtualTime.TimeElapsed
