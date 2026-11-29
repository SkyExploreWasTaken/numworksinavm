# Runs inside Renode's monitor (IronPython 2.7). Dumps GPIO configuration, clock enables and
# timer state, to find which pins/peripherals the firmware uses (battery, backlight, LED...).
m = emulationManager.Instance.CurrentEmulation.Machines[0]
bus = m.SystemBus
def rd(a):
    try:
        return bus.ReadDoubleWord(a)
    except Exception:
        return None
def fmt(v):
    return "%08X" % v if v is not None else "ERR"
ports = "ABCDEFGHIJK"
for i, p in enumerate(ports):
    b = 0x58020000 + 0x400 * i
    vals = [rd(b + o) for o in (0, 4, 8, 0xC, 0x10, 0x14, 0x20, 0x24)]
    if any(v is None for v in vals):
        print "GPIO%s ERR" % p
        continue
    moder, otyper, ospeedr, pupdr, idr, odr, afrl, afrh = vals
    pins = []
    for n in range(16):
        mode = (moder >> (2 * n)) & 3
        if mode == 3:
            continue  # analog = reset state on H7
        af = ((afrl if n < 8 else afrh) >> (4 * (n % 8))) & 0xF
        kind = ["in", "out", "af%d" % af, "an"][mode]
        pull = ["", "pu", "pd", "?"][(pupdr >> (2 * n)) & 3]
        pins.append("P%s%d=%s%s%s%s" % (p, n, kind, "/od" if (otyper >> n) & 1 else "", ("/" + pull) if pull else "",
                                        ("/o%d" % ((odr >> n) & 1)) if mode == 1 else ("/i%d" % ((idr >> n) & 1)) if mode == 0 else ""))
    print "GPIO%s MODER=%08X %s" % (p, moder, " ".join(pins))
rcc = 0x58024400
for name, off in (("AHB1ENR", 0xD8), ("AHB2ENR", 0xDC), ("AHB3ENR", 0xD4), ("AHB4ENR", 0xE0), ("APB1LENR", 0xE8),
                  ("APB1HENR", 0xEC), ("APB2ENR", 0xF0), ("APB3ENR", 0xE4), ("APB4ENR", 0xF4)):
    print "RCC %s=%s" % (name, fmt(rd(rcc + off)))
TIMERS = (("TIM1", 0x40010000), ("TIM2", 0x40000000), ("TIM3", 0x40000400), ("TIM4", 0x40000800), ("TIM5", 0x40000C00),
          ("TIM6", 0x40001000), ("TIM7", 0x40001400), ("TIM8", 0x40010400), ("TIM12", 0x40001800), ("TIM13", 0x40001C00),
          ("TIM14", 0x40002000), ("TIM15", 0x40014000), ("TIM16", 0x40014400), ("TIM17", 0x40014800))
for name, b in TIMERS:
    cr1 = rd(b)
    ccer = rd(b + 0x20)
    if cr1 is None or ccer is None:
        print "%s ERR" % name
        continue
    if cr1 & 1 or ccer:
        regs = [rd(b + o) for o in (0x18, 0x1C, 0x28, 0x2C, 0x34, 0x38, 0x3C, 0x40)]
        if any(v is None for v in regs):
            print "%s ERR" % name
            continue
        ccmr1, ccmr2, psc, arr, ccr1, ccr2, ccr3, ccr4 = regs
        print "%s CR1=%08X CCMR1=%08X CCMR2=%08X CCER=%08X PSC=%d ARR=%d CCR1=%d CCR2=%d CCR3=%d CCR4=%d" % (
            name, cr1, ccmr1, ccmr2, ccer, psc, arr, ccr1, ccr2, ccr3, ccr4)
for name, b in (("ADC1", 0x40022000), ("ADC2", 0x40022100), ("ADC3", 0x58026000)):
    print "%s CR=%s CFGR=%s SQR1=%s SQR2=%s PCSEL=%s" % (
        name, fmt(rd(b + 8)), fmt(rd(b + 0xC)), fmt(rd(b + 0x30)), fmt(rd(b + 0x34)), fmt(rd(b + 0x1C)))
