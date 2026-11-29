/*
 * NumWorks N0120 (STM32H730) RCC, PWR, SYSCFG, VREFBUF, EXTI, LPTIM1-5,
 * TIM1, TIM3, FMC, RTC, RNG, and CRS emulation.
 *
 * SPDX-License-Identifier: MIT
 */

#include "qemu/osdep.h"
#include "qemu/log.h"
#include "qemu/module.h"
#include "qemu/timer.h"
#include "hw/core/clock.h"
#include "hw/core/cpu.h"
#include "hw/core/irq.h"
#include "hw/core/qdev-properties.h"
#include "exec/cpu-interrupt.h"
#include "system/address-spaces.h"
#include "target/arm/cpu.h"
#include "n0120.h"

#define N0120_REG_WORDS     0x100
#define N0120_MMIO_SIZE     0x400
#define N0120_NUM_LPTIM     5
#define N0120_EXTI_LINES    96
#define N0120_EXTI_BANKS    (N0120_EXTI_LINES / 32)
#define N0120_EXTI_IRQS     16

/* RCC register offsets */
#define RCC_CR              0x00
#define RCC_CFGR            0x10
#define RCC_D1CFGR          0x18
#define RCC_PLLCKSELR       0x28
#define RCC_PLL1DIVR        0x30

/* PWR register offsets */
#define PWR_CSR1            0x04
#define PWR_CR3             0x0C
#define PWR_D3CR            0x18

/* SYSCFG register offsets */
#define SYSCFG_CCCSR        0x20

/* VREFBUF register offsets */
#define VREFBUF_CSR         0x00

/* EXTI register offsets */
#define EXTI_RTSR1          0x00
#define EXTI_FTSR1          0x04
#define EXTI_SWIER1         0x08
#define EXTI_RTSR2          0x20
#define EXTI_FTSR2          0x24
#define EXTI_SWIER2         0x28
#define EXTI_RTSR3          0x40
#define EXTI_FTSR3          0x44
#define EXTI_SWIER3         0x48
#define EXTI_CPUIMR1        0x80
#define EXTI_CPUEMR1        0x84
#define EXTI_CPUPR1         0x88
#define EXTI_CPUIMR2        0x90
#define EXTI_CPUEMR2        0x94
#define EXTI_CPUPR2         0x98
#define EXTI_CPUIMR3        0xA0
#define EXTI_CPUEMR3        0xA4
#define EXTI_CPUPR3         0xA8

/* LPTIM register offsets and bits */
#define LPTIM_ISR           0x00
#define LPTIM_ICR           0x04
#define LPTIM_IER           0x08
#define LPTIM_CFGR          0x0C
#define LPTIM_CR            0x10
#define LPTIM_CMP           0x14
#define LPTIM_ARR           0x18
#define LPTIM_CNT           0x1C
#define LPTIM_CFGR2         0x24

#define LPTIM_CMPM          (1U << 0)
#define LPTIM_ARRM          (1U << 1)
#define LPTIM_CMPOK         (1U << 3)
#define LPTIM_ARROK         (1U << 4)
#define LPTIM_BASE_HZ       120000000ULL

/* RTC / RNG offsets */
#define RTC_ICSR            0x0C
#define RNG_SR              0x04
#define RNG_DR              0x08

typedef struct N0120Lptim {
    QEMUTimer *timer;
    uint32_t isr;
    uint32_t ier;
    uint32_t cfgr;
    uint32_t cr;
    uint32_t cmp;
    uint32_t arr;
    uint32_t cfgr2;
    bool running;
    bool single_shot;
    bool was_active;
    bool timer_active;
    int64_t start_ns;
    int64_t timer_start_ns;
    uint64_t timer_base_val;
    uint64_t count_offset;
    uint64_t evaluated_ticks;
} N0120Lptim;

struct N0120RccPwrState {
    SysBusDevice parent_obj;

    MemoryRegion rcc_mmio;
    MemoryRegion pwr_mmio;
    MemoryRegion syscfg_mmio;
    MemoryRegion vrefbuf_mmio;
    MemoryRegion exti_mmio;
    MemoryRegion lptim_mmio[N0120_NUM_LPTIM];
    MemoryRegion tim1_mmio;
    MemoryRegion tim3_mmio;
    MemoryRegion fmc_mmio;
    MemoryRegion rtc_mmio;
    MemoryRegion rng_mmio;
    MemoryRegion crs_mmio;
    MemoryRegion crc_mmio;

    Clock *sysclk;
    Clock *refclk;
    qemu_irq exti_irq[N0120_EXTI_IRQS];

    uint32_t rcc_regs[N0120_REG_WORDS];
    uint32_t pwr_regs[N0120_REG_WORDS];
    uint32_t syscfg_regs[N0120_REG_WORDS];
    uint32_t vrefbuf_regs[N0120_REG_WORDS];

    uint32_t exti_rtsr[N0120_EXTI_BANKS];
    uint32_t exti_ftsr[N0120_EXTI_BANKS];
    uint32_t exti_cpuimr[N0120_EXTI_BANKS];
    uint32_t exti_cpuemr[N0120_EXTI_BANKS];
    uint32_t exti_cpupr[N0120_EXTI_BANKS];
    uint32_t exti_regs[N0120_REG_WORDS];
    bool exti_line_level[N0120_EXTI_LINES];

    N0120Lptim lptim[N0120_NUM_LPTIM];

    uint32_t tim1_regs[N0120_REG_WORDS];
    uint32_t tim3_regs[N0120_REG_WORDS];
    uint32_t fmc_regs[N0120_REG_WORDS];
    uint32_t rtc_regs[N0120_REG_WORDS];
    uint32_t rng_regs[N0120_REG_WORDS];
    uint32_t crs_regs[N0120_REG_WORDS];
    uint32_t rng_state;

    uint32_t crc_dr;
    uint32_t crc_idr;
    uint32_t crc_cr;
    uint32_t crc_init;
    uint32_t crc_pol;
};

/* ---- RCC & Clocks ------------------------------------------------------- */

uint64_t n0120_rcc_cpu_hz(N0120RccPwrState *s)
{
    uint32_t cr = s->rcc_regs[RCC_CR >> 2];
    uint32_t cfgr = s->rcc_regs[RCC_CFGR >> 2];
    uint32_t d1cfgr = s->rcc_regs[RCC_D1CFGR >> 2];
    uint32_t pllcksel = s->rcc_regs[RCC_PLLCKSELR >> 2];
    uint32_t pll1divr = s->rcc_regs[RCC_PLL1DIVR >> 2];

    double hsi = 64e6 / (1U << ((cr >> 3) & 3U));
    double csi = 4e6;
    double hse = 8e6;
    double sys;

    switch ((cfgr >> 3) & 7U) {
    case 0:
        sys = hsi;
        break;
    case 1:
        sys = csi;
        break;
    case 2:
        sys = hse;
        break;
    default: {
        uint32_t pllsrc = pllcksel & 3U;
        double src = (pllsrc == 0) ? hsi :
                     (pllsrc == 1) ? csi :
                     (pllsrc == 2) ? hse : 0.0;
        uint32_t divm = (pllcksel >> 4) & 0x3FU;
        double n = (double)((pll1divr & 0x1FFU) + 1U);
        uint32_t divp = ((pll1divr >> 9) & 0x7FU) + 1U;
        sys = (divm == 0 || divp == 0) ? 0.0 : (src / divm * n / divp);
        break;
    }
    }

    static const int div_table[8] = { 2, 4, 8, 16, 64, 128, 256, 512 };
    uint32_t d1cpre = (d1cfgr >> 8) & 0xFU;
    double cpu = (d1cpre < 8) ? sys : (sys / div_table[d1cpre - 8]);
    int64_t hz = (int64_t)cpu;
    return (hz > 0) ? (uint64_t)hz : 64000000ULL;
}

static void n0120_rcc_update_clocks(N0120RccPwrState *s)
{
    uint64_t hz = n0120_rcc_cpu_hz(s);
    if (s->sysclk) {
        clock_update_hz(s->sysclk, (unsigned)hz);
    }
    if (s->refclk) {
        clock_update_hz(s->refclk, (unsigned)MAX(1ULL, hz / 8ULL));
    }
}

void n0120_rcc_set_clocks(N0120RccPwrState *s, Clock *sysclk, Clock *refclk)
{
    s->sysclk = sysclk;
    s->refclk = refclk;
    n0120_rcc_update_clocks(s);
}

static uint64_t n0120_rcc_read(void *opaque, hwaddr offset, unsigned size)
{
    N0120RccPwrState *s = opaque;
    uint32_t idx = (offset >> 2) & (N0120_REG_WORDS - 1);
    return s->rcc_regs[idx];
}

static void n0120_rcc_write(void *opaque, hwaddr offset, uint64_t value,
                            unsigned size)
{
    N0120RccPwrState *s = opaque;
    uint32_t val = (uint32_t)value;
    uint32_t idx = (offset >> 2) & (N0120_REG_WORDS - 1);

    switch (offset & ~3ULL) {
    case RCC_CR: {
        static const uint32_t pairs[][2] = {
            { 0, 2 },   /* HSION -> HSIRDY */
            { 7, 8 },   /* CSION -> CSIRDY */
            { 12, 13 }, /* HSI48ON -> HSI48RDY */
            { 16, 17 }, /* HSEON -> HSERDY */
            { 24, 25 }, /* PLL1ON -> PLL1RDY */
            { 26, 27 }, /* PLL2ON -> PLL2RDY */
            { 28, 29 }, /* PLL3ON -> PLL3RDY */
        };
        for (size_t i = 0; i < ARRAY_SIZE(pairs); i++) {
            uint32_t on_mask = 1U << pairs[i][0];
            uint32_t rdy_mask = 1U << pairs[i][1];
            if (val & on_mask) {
                val |= rdy_mask;
            } else {
                val &= ~rdy_mask;
            }
        }
        val |= (1U << 14) | (1U << 15); /* D1CKRDY | D2CKRDY */
        s->rcc_regs[idx] = val;
        n0120_rcc_update_clocks(s);
        break;
    }
    case RCC_CFGR:
        val = (val & ~(7U << 3)) | ((val & 7U) << 3);
        s->rcc_regs[idx] = val;
        n0120_rcc_update_clocks(s);
        break;
    case RCC_D1CFGR:
    case RCC_PLLCKSELR:
    case RCC_PLL1DIVR:
        s->rcc_regs[idx] = val;
        n0120_rcc_update_clocks(s);
        break;
    default:
        s->rcc_regs[idx] = val;
        break;
    }
}

static const MemoryRegionOps n0120_rcc_ops = {
    .read = n0120_rcc_read,
    .write = n0120_rcc_write,
    .endianness = DEVICE_LITTLE_ENDIAN,
    .valid = { .min_access_size = 1, .max_access_size = 8 },
    .impl = { .min_access_size = 1, .max_access_size = 4 },
};

/* ---- PWR ---------------------------------------------------------------- */

static uint64_t n0120_pwr_read(void *opaque, hwaddr offset, unsigned size)
{
    N0120RccPwrState *s = opaque;
    uint32_t idx = (offset >> 2) & (N0120_REG_WORDS - 1);
    uint32_t val = s->pwr_regs[idx];

    switch (offset & ~3ULL) {
    case PWR_CSR1:
        return val | (1U << 13); /* ACTVOSRDY */
    case PWR_CR3:
        if (val & (1U << 24)) {
            val |= (1U << 26); /* USB33RDY */
        }
        return val;
    case PWR_D3CR:
        return val | (1U << 13); /* VOSRDY */
    default:
        return val;
    }
}

static void n0120_pwr_write(void *opaque, hwaddr offset, uint64_t value,
                            unsigned size)
{
    N0120RccPwrState *s = opaque;
    uint32_t val = (uint32_t)value;
    uint32_t idx = (offset >> 2) & (N0120_REG_WORDS - 1);

    switch (offset & ~3ULL) {
    case PWR_CR3:
        if (val & (1U << 24)) {
            val |= (1U << 26);
        } else {
            val &= ~(1U << 26);
        }
        s->pwr_regs[idx] = val;
        break;
    case PWR_D3CR:
        s->pwr_regs[idx] = val | (1U << 13);
        break;
    default:
        s->pwr_regs[idx] = val;
        break;
    }
}

static const MemoryRegionOps n0120_pwr_ops = {
    .read = n0120_pwr_read,
    .write = n0120_pwr_write,
    .endianness = DEVICE_LITTLE_ENDIAN,
    .valid = { .min_access_size = 1, .max_access_size = 8 },
    .impl = { .min_access_size = 1, .max_access_size = 4 },
};

/* ---- SYSCFG ------------------------------------------------------------- */

static uint64_t n0120_syscfg_read(void *opaque, hwaddr offset, unsigned size)
{
    N0120RccPwrState *s = opaque;
    uint32_t idx = (offset >> 2) & (N0120_REG_WORDS - 1);
    uint32_t val = s->syscfg_regs[idx];

    if ((offset & ~3ULL) == SYSCFG_CCCSR) {
        return val | 0x100U;
    }
    return val;
}

static void n0120_syscfg_write(void *opaque, hwaddr offset, uint64_t value,
                               unsigned size)
{
    N0120RccPwrState *s = opaque;
    uint32_t idx = (offset >> 2) & (N0120_REG_WORDS - 1);
    s->syscfg_regs[idx] = (uint32_t)value;
}

static const MemoryRegionOps n0120_syscfg_ops = {
    .read = n0120_syscfg_read,
    .write = n0120_syscfg_write,
    .endianness = DEVICE_LITTLE_ENDIAN,
    .valid = { .min_access_size = 1, .max_access_size = 8 },
    .impl = { .min_access_size = 1, .max_access_size = 4 },
};

/* ---- VREFBUF ------------------------------------------------------------ */

static uint64_t n0120_vrefbuf_read(void *opaque, hwaddr offset, unsigned size)
{
    N0120RccPwrState *s = opaque;
    uint32_t idx = (offset >> 2) & (N0120_REG_WORDS - 1);

    if ((offset & ~3ULL) == VREFBUF_CSR) {
        return 0x0000000BU;
    }
    return s->vrefbuf_regs[idx];
}

static void n0120_vrefbuf_write(void *opaque, hwaddr offset, uint64_t value,
                                unsigned size)
{
    N0120RccPwrState *s = opaque;
    uint32_t idx = (offset >> 2) & (N0120_REG_WORDS - 1);
    s->vrefbuf_regs[idx] = (uint32_t)value;
}

static const MemoryRegionOps n0120_vrefbuf_ops = {
    .read = n0120_vrefbuf_read,
    .write = n0120_vrefbuf_write,
    .endianness = DEVICE_LITTLE_ENDIAN,
    .valid = { .min_access_size = 1, .max_access_size = 8 },
    .impl = { .min_access_size = 1, .max_access_size = 4 },
};

/* ---- EXTI --------------------------------------------------------------- */

void n0120_exti_notify_event(N0120RccPwrState *s, int line)
{
    if (!s || line < 0 || line >= N0120_EXTI_LINES) {
        return;
    }
    int bank = line / 32;
    uint32_t mask = 1U << (line % 32);
    if (!(s->exti_cpuemr[bank] & mask)) {
        return;
    }
    CPUState *cs = first_cpu;
    if (cs) {
        ARMCPU *cpu = ARM_CPU(cs);
        CPUARMState *env = &cpu->env;
        qatomic_cmpxchg(&env->halt_reason, HALT_WFE, NOT_HALTED);
        qatomic_set(&env->event_register, true);
        cpu_interrupt(cs, CPU_INTERRUPT_EXITTB);
    }
}

void n0120_exti_set_irq_line(N0120RccPwrState *s, int line, bool level)
{
    if (!s || line < 0 || line >= N0120_EXTI_LINES) {
        return;
    }
    bool prev = s->exti_line_level[line];
    s->exti_line_level[line] = level;
    if (prev == level) {
        return;
    }

    int bank = line / 32;
    uint32_t mask = 1U << (line % 32);
    bool rising = !prev && level;
    bool falling = prev && !level;
    bool triggered = (rising && (s->exti_rtsr[bank] & mask)) ||
                     (falling && (s->exti_ftsr[bank] & mask));
    if (!triggered) {
        return;
    }

    s->exti_cpupr[bank] |= mask;
    if ((s->exti_cpuimr[bank] & mask) && line < N0120_EXTI_IRQS) {
        qemu_irq_pulse(s->exti_irq[line]);
    }
    n0120_exti_notify_event(s, line);
}

static void n0120_exti_trigger_swier(N0120RccPwrState *s, int bank, uint32_t mask)
{
    if (mask == 0) {
        return;
    }
    s->exti_cpupr[bank] |= mask;
    for (int bit = 0; bit < 32; bit++) {
        uint32_t bit_mask = 1U << bit;
        if (!(mask & bit_mask)) {
            continue;
        }
        int line = bank * 32 + bit;
        if ((s->exti_cpuimr[bank] & bit_mask) && line < N0120_EXTI_IRQS) {
            qemu_irq_pulse(s->exti_irq[line]);
        }
        n0120_exti_notify_event(s, line);
    }
}

static uint64_t n0120_exti_read(void *opaque, hwaddr offset, unsigned size)
{
    N0120RccPwrState *s = opaque;
    switch (offset & ~3ULL) {
    case EXTI_RTSR1:   return s->exti_rtsr[0];
    case EXTI_FTSR1:   return s->exti_ftsr[0];
    case EXTI_RTSR2:   return s->exti_rtsr[1];
    case EXTI_FTSR2:   return s->exti_ftsr[1];
    case EXTI_RTSR3:   return s->exti_rtsr[2];
    case EXTI_FTSR3:   return s->exti_ftsr[2];
    case EXTI_CPUIMR1: return s->exti_cpuimr[0];
    case EXTI_CPUEMR1: return s->exti_cpuemr[0];
    case EXTI_CPUPR1:  return s->exti_cpupr[0];
    case EXTI_CPUIMR2: return s->exti_cpuimr[1];
    case EXTI_CPUEMR2: return s->exti_cpuemr[1];
    case EXTI_CPUPR2:  return s->exti_cpupr[1];
    case EXTI_CPUIMR3: return s->exti_cpuimr[2];
    case EXTI_CPUEMR3: return s->exti_cpuemr[2];
    case EXTI_CPUPR3:  return s->exti_cpupr[2];
    default:
        return s->exti_regs[(offset >> 2) & (N0120_REG_WORDS - 1)];
    }
}

static void n0120_exti_write(void *opaque, hwaddr offset, uint64_t value,
                             unsigned size)
{
    N0120RccPwrState *s = opaque;
    uint32_t val = (uint32_t)value;

    switch (offset & ~3ULL) {
    case EXTI_RTSR1:   s->exti_rtsr[0] = val; break;
    case EXTI_FTSR1:   s->exti_ftsr[0] = val; break;
    case EXTI_SWIER1:  n0120_exti_trigger_swier(s, 0, val); break;
    case EXTI_RTSR2:   s->exti_rtsr[1] = val; break;
    case EXTI_FTSR2:   s->exti_ftsr[1] = val; break;
    case EXTI_SWIER2:  n0120_exti_trigger_swier(s, 1, val); break;
    case EXTI_RTSR3:   s->exti_rtsr[2] = val; break;
    case EXTI_FTSR3:   s->exti_ftsr[2] = val; break;
    case EXTI_SWIER3:  n0120_exti_trigger_swier(s, 2, val); break;
    case EXTI_CPUIMR1: s->exti_cpuimr[0] = val; break;
    case EXTI_CPUEMR1: s->exti_cpuemr[0] = val; break;
    case EXTI_CPUPR1:  s->exti_cpupr[0] &= ~val; break;
    case EXTI_CPUIMR2: s->exti_cpuimr[1] = val; break;
    case EXTI_CPUEMR2: s->exti_cpuemr[1] = val; break;
    case EXTI_CPUPR2:  s->exti_cpupr[1] &= ~val; break;
    case EXTI_CPUIMR3: s->exti_cpuimr[2] = val; break;
    case EXTI_CPUEMR3: s->exti_cpuemr[2] = val; break;
    case EXTI_CPUPR3:  s->exti_cpupr[2] &= ~val; break;
    default:
        s->exti_regs[(offset >> 2) & (N0120_REG_WORDS - 1)] = val;
        break;
    }
}

static const MemoryRegionOps n0120_exti_ops = {
    .read = n0120_exti_read,
    .write = n0120_exti_write,
    .endianness = DEVICE_LITTLE_ENDIAN,
    .valid = { .min_access_size = 1, .max_access_size = 8 },
    .impl = { .min_access_size = 1, .max_access_size = 4 },
};

/* ---- LPTIM1-5 ----------------------------------------------------------- */

static uint64_t lptim_effective_freq(uint32_t cfgr)
{
    uint32_t presc = (cfgr >> 9) & 7U;
    uint64_t freq = LPTIM_BASE_HZ >> presc;
    return (freq > 0) ? freq : 1ULL;
}

static uint64_t lptim_lazy_total_ticks(N0120Lptim *t, uint64_t freq)
{
    int64_t now_ns = qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL);
    int64_t elapsed_ns = now_ns - t->start_ns;
    uint64_t delta = (elapsed_ns > 0)
        ? muldiv64((uint64_t)elapsed_ns, freq, NANOSECONDS_PER_SECOND)
        : 0;
    return t->count_offset + delta;
}

static uint64_t lptim_active_timer_val(N0120Lptim *t, uint64_t freq,
                                       uint64_t period)
{
    int64_t now_ns = qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL);
    int64_t elapsed_ns = now_ns - t->timer_start_ns;
    uint64_t delta = (elapsed_ns > 0)
        ? muldiv64((uint64_t)elapsed_ns, freq, NANOSECONDS_PER_SECOND)
        : 0;
    return (t->timer_base_val + delta) % period;
}

static void lptim_sync_lazy(N0120Lptim *t, uint64_t freq, uint64_t period)
{
    if (!((t->cr & 1U) && t->running && !t->timer_active)) {
        return;
    }
    if (period == 0) {
        period = 1;
    }
    uint64_t total_ticks = lptim_lazy_total_ticks(t, freq);
    if (total_ticks <= t->evaluated_ticks) {
        return;
    }
    uint64_t prev_period = t->evaluated_ticks / period;
    uint64_t curr_period = total_ticks / period;
    uint64_t prev_count = t->evaluated_ticks % period;
    uint64_t curr_count = total_ticks % period;
    uint64_t wraps = curr_period - prev_period;

    if (wraps > 0) {
        t->isr |= LPTIM_ARRM;
    }
    if (t->cmp < period) {
        if (wraps >= 2 ||
            (wraps == 1 && (t->cmp > prev_count || t->cmp <= curr_count)) ||
            (wraps == 0 && prev_count < t->cmp && t->cmp <= curr_count)) {
            t->isr |= LPTIM_CMPM;
        }
    }
    t->evaluated_ticks = total_ticks;
}

static void lptim_rebase_lazy(N0120Lptim *t, uint64_t freq, uint64_t period)
{
    if (!((t->cr & 1U) && t->running && !t->timer_active)) {
        return;
    }
    if (period == 0) {
        period = 1;
    }
    lptim_sync_lazy(t, freq, period);
    uint64_t cur = t->evaluated_ticks % period;
    t->count_offset = cur;
    t->evaluated_ticks = cur;
    t->start_ns = qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL);
}

static uint32_t lptim_current_count(N0120Lptim *t)
{
    if (!((t->cr & 1U) && t->running)) {
        return 0;
    }
    uint64_t freq = lptim_effective_freq(t->cfgr);
    uint64_t period = (uint64_t)t->arr + 1ULL;
    if (t->timer_active) {
        return (uint32_t)(lptim_active_timer_val(t, freq, period) & 0xFFFFU);
    }
    uint64_t ticks = lptim_lazy_total_ticks(t, freq);
    return (uint32_t)((ticks % period) & 0xFFFFU);
}

static void lptim_schedule_timer(N0120Lptim *t, uint64_t freq, uint64_t period)
{
    int64_t now_ns = qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL);
    uint64_t cur = t->timer_base_val % period;
    uint64_t rem = period - cur;
    if (rem == 0) {
        rem = period;
    }
    int64_t delay_ns = (int64_t)muldiv64(rem, NANOSECONDS_PER_SECOND, freq);
    if (delay_ns < 1) {
        delay_ns = 1;
    }
    t->timer_start_ns = now_ns;
    timer_mod_ns(t->timer, now_ns + delay_ns);
}

static void lptim_update_timer(N0120Lptim *t)
{
    bool active = ((t->cr & 1U) != 0) && t->running;
    uint64_t freq = lptim_effective_freq(t->cfgr);
    uint64_t period = (uint64_t)t->arr + 1ULL;
    bool need_events = active &&
                       (((t->ier & (LPTIM_ARRM | LPTIM_CMPM)) != 0) ||
                        t->single_shot);

    if (active && t->was_active && !t->timer_active && need_events) {
        lptim_sync_lazy(t, freq, period);
        t->timer_base_val = t->evaluated_ticks % period;
    } else if (active && t->was_active && t->timer_active && !need_events) {
        uint64_t cur = lptim_active_timer_val(t, freq, period);
        t->count_offset = cur;
        t->evaluated_ticks = cur;
        t->start_ns = qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL);
    }

    t->timer_active = need_events;
    if (active && !t->was_active) {
        t->start_ns = qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL);
        t->count_offset = 0;
        t->evaluated_ticks = 0;
        t->timer_base_val = 0;
    }

    if (need_events) {
        lptim_schedule_timer(t, freq, period);
    } else if (t->timer) {
        timer_del(t->timer);
    }
    t->was_active = active;
}

static void lptim_timer_cb(void *opaque)
{
    N0120Lptim *t = opaque;
    t->isr |= LPTIM_ARRM | LPTIM_CMPM;
    if (t->single_shot) {
        t->running = false;
        t->single_shot = false;
        t->was_active = false;
        t->timer_active = false;
        timer_del(t->timer);
    } else if (t->timer_active) {
        uint64_t freq = lptim_effective_freq(t->cfgr);
        uint64_t period = (uint64_t)t->arr + 1ULL;
        t->timer_base_val = 0;
        lptim_schedule_timer(t, freq, period);
    }
}

static void lptim_reset(N0120Lptim *t)
{
    if (t->timer) {
        timer_del(t->timer);
    }
    t->isr = 0;
    t->ier = 0;
    t->cfgr = 0;
    t->cr = 0;
    t->cmp = 0;
    t->arr = 1;
    t->cfgr2 = 0;
    t->running = false;
    t->single_shot = false;
    t->was_active = false;
    t->timer_active = false;
    t->start_ns = 0;
    t->timer_start_ns = 0;
    t->timer_base_val = 0;
    t->count_offset = 0;
    t->evaluated_ticks = 0;
}

static uint64_t n0120_lptim_read(void *opaque, hwaddr offset, unsigned size)
{
    N0120Lptim *t = opaque;
    switch (offset & ~3ULL) {
    case LPTIM_ISR:
        lptim_sync_lazy(t, lptim_effective_freq(t->cfgr), (uint64_t)t->arr + 1ULL);
        return t->isr & 0x7FU;
    case LPTIM_IER:
        return t->ier & 0x7FU;
    case LPTIM_CFGR:
        return t->cfgr;
    case LPTIM_CR:
        return t->cr;
    case LPTIM_CMP:
        return t->cmp & 0xFFFFU;
    case LPTIM_ARR:
        return t->arr & 0xFFFFU;
    case LPTIM_CNT:
        return lptim_current_count(t);
    case LPTIM_CFGR2:
        return t->cfgr2;
    default:
        return 0;
    }
}

static void n0120_lptim_write(void *opaque, hwaddr offset, uint64_t value,
                              unsigned size)
{
    N0120Lptim *t = opaque;
    uint32_t val = (uint32_t)value;

    switch (offset & ~3ULL) {
    case LPTIM_ICR:
        lptim_sync_lazy(t, lptim_effective_freq(t->cfgr), (uint64_t)t->arr + 1ULL);
        t->isr &= ~(val & 0x7FU);
        break;
    case LPTIM_IER:
        t->ier = val & 0x7FU;
        lptim_update_timer(t);
        break;
    case LPTIM_CFGR: {
        uint32_t old_presc = (t->cfgr >> 9) & 7U;
        uint32_t new_presc = (val >> 9) & 7U;
        if (old_presc != new_presc) {
            lptim_rebase_lazy(t, lptim_effective_freq(t->cfgr),
                              (uint64_t)t->arr + 1ULL);
        }
        t->cfgr = val;
        lptim_update_timer(t);
        break;
    }
    case LPTIM_CR:
        if (!(val & 1U)) {
            t->running = false;
            t->single_shot = false;
            t->was_active = false;
            t->timer_active = false;
            if (t->timer) {
                timer_del(t->timer);
            }
            t->timer_base_val = 0;
            t->count_offset = 0;
            t->evaluated_ticks = 0;
            t->start_ns = 0;
        }
        t->cr = val & 0x11U;
        if (val & (1U << 1)) {
            t->running = true;
            t->single_shot = true;
        }
        if (val & (1U << 2)) {
            t->running = true;
            t->single_shot = false;
        }
        if (val & (1U << 3)) {
            t->timer_base_val = 0;
            t->count_offset = 0;
            t->evaluated_ticks = 0;
            t->start_ns = qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL);
            t->timer_start_ns = t->start_ns;
        }
        lptim_update_timer(t);
        break;
    case LPTIM_CMP:
        t->cmp = val & 0xFFFFU;
        t->isr |= LPTIM_CMPOK;
        break;
    case LPTIM_ARR: {
        uint32_t old_arr = t->arr;
        uint32_t new_arr = val & 0xFFFFU;
        if (old_arr != new_arr) {
            lptim_rebase_lazy(t, lptim_effective_freq(t->cfgr),
                              (uint64_t)old_arr + 1ULL);
        }
        t->arr = new_arr;
        t->isr |= LPTIM_ARROK;
        lptim_update_timer(t);
        break;
    }
    case LPTIM_CFGR2:
        t->cfgr2 = val;
        break;
    default:
        break;
    }
}

static const MemoryRegionOps n0120_lptim_ops = {
    .read = n0120_lptim_read,
    .write = n0120_lptim_write,
    .endianness = DEVICE_LITTLE_ENDIAN,
    .valid = { .min_access_size = 1, .max_access_size = 8 },
    .impl = { .min_access_size = 1, .max_access_size = 4 },
};

/* ---- TIM1 / TIM3 / FMC / RTC / RNG / CRS -------------------------------- */

static int pwm_to_255(uint32_t ccr, int64_t period)
{
    int64_t on = period - (int64_t)ccr;
    if (on <= 0) {
        return 0;
    }
    if (on >= period) {
        return 255;
    }
    return (int)(on * 255 / period);
}

bool n0120_tim3_read_rgb(N0120RccPwrState *s, int *r, int *g, int *b)
{
    *r = 0;
    *g = 0;
    *b = 0;

    uint32_t cr1 = s->tim3_regs[0x00 >> 2];
    if ((cr1 & 1U) == 0) {
        return false;
    }

    uint32_t smcr = s->tim3_regs[0x08 >> 2];
    if ((smcr & 7U) != 0 || (smcr & (1U << 16)) != 0) {
        uint32_t tim1_cr1 = s->tim1_regs[0x00 >> 2];
        if (tim1_cr1 & 1U) {
            uint32_t tim1_cnt = s->tim1_regs[0x24 >> 2];
            uint32_t tim1_ccr1 = s->tim1_regs[0x34 >> 2];
            if (tim1_ccr1 > 0 && tim1_cnt >= tim1_ccr1) {
                return false;
            }
        }
    }

    uint32_t arr = s->tim3_regs[0x2C >> 2];
    int64_t period = (int64_t)arr + 1;
    *r = pwm_to_255(s->tim3_regs[0x34 >> 2], period);
    *g = pwm_to_255(s->tim3_regs[0x38 >> 2], period);
    *b = pwm_to_255(s->tim3_regs[0x3C >> 2], period);
    return true;
}

static uint64_t n0120_reg_array_read(void *opaque, hwaddr offset, unsigned size)
{
    uint32_t *regs = opaque;
    return regs[(offset >> 2) & (N0120_REG_WORDS - 1)];
}

static void n0120_reg_array_write(void *opaque, hwaddr offset, uint64_t value,
                                  unsigned size)
{
    uint32_t *regs = opaque;
    regs[(offset >> 2) & (N0120_REG_WORDS - 1)] = (uint32_t)value;
}

static const MemoryRegionOps n0120_reg_array_ops = {
    .read = n0120_reg_array_read,
    .write = n0120_reg_array_write,
    .endianness = DEVICE_LITTLE_ENDIAN,
    .valid = { .min_access_size = 1, .max_access_size = 8 },
    .impl = { .min_access_size = 1, .max_access_size = 4 },
};

static uint64_t n0120_rtc_read(void *opaque, hwaddr offset, unsigned size)
{
    N0120RccPwrState *s = opaque;
    uint32_t idx = (offset >> 2) & (N0120_REG_WORDS - 1);
    uint32_t val = s->rtc_regs[idx];

    if ((offset & ~3ULL) == RTC_ICSR) {
        return val | (1U << 4) | (1U << 5) | (1U << 6); /* INITS | RSF | INITF */
    }
    return val;
}

static void n0120_rtc_write(void *opaque, hwaddr offset, uint64_t value,
                            unsigned size)
{
    N0120RccPwrState *s = opaque;
    s->rtc_regs[(offset >> 2) & (N0120_REG_WORDS - 1)] = (uint32_t)value;
}

static const MemoryRegionOps n0120_rtc_ops = {
    .read = n0120_rtc_read,
    .write = n0120_rtc_write,
    .endianness = DEVICE_LITTLE_ENDIAN,
    .valid = { .min_access_size = 1, .max_access_size = 8 },
    .impl = { .min_access_size = 1, .max_access_size = 4 },
};

static uint64_t n0120_rng_read(void *opaque, hwaddr offset, unsigned size)
{
    N0120RccPwrState *s = opaque;

    switch (offset & ~3ULL) {
    case RNG_SR:
        return 1U; /* DRDY */
    case RNG_DR: {
        uint32_t x = s->rng_state ^
                     (uint32_t)qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL);
        if (x == 0) {
            x = 0x12345678U;
        }
        x ^= x << 13;
        x ^= x >> 17;
        x ^= x << 5;
        s->rng_state = x;
        return x;
    }
    default:
        return s->rng_regs[(offset >> 2) & (N0120_REG_WORDS - 1)];
    }
}

static void n0120_rng_write(void *opaque, hwaddr offset, uint64_t value,
                            unsigned size)
{
    N0120RccPwrState *s = opaque;
    s->rng_regs[(offset >> 2) & (N0120_REG_WORDS - 1)] = (uint32_t)value;
}

static const MemoryRegionOps n0120_rng_ops = {
    .read = n0120_rng_read,
    .write = n0120_rng_write,
    .endianness = DEVICE_LITTLE_ENDIAN,
    .valid = { .min_access_size = 1, .max_access_size = 8 },
    .impl = { .min_access_size = 1, .max_access_size = 4 },
};

static uint32_t crc_bitrev32(uint32_t x)
{
    x = ((x & 0x55555555U) << 1) | ((x >> 1) & 0x55555555U);
    x = ((x & 0x33333333U) << 2) | ((x >> 2) & 0x33333333U);
    x = ((x & 0x0F0F0F0FU) << 4) | ((x >> 4) & 0x0F0F0F0FU);
    return (x << 24) | ((x & 0xFF00U) << 8) | ((x >> 8) & 0xFF00U) | (x >> 24);
}

static uint8_t crc_bitrev8(uint8_t x)
{
    x = (uint8_t)(((x & 0x55U) << 1) | ((x >> 1) & 0x55U));
    x = (uint8_t)(((x & 0x33U) << 2) | ((x >> 2) & 0x33U));
    return (uint8_t)((x << 4) | (x >> 4));
}

static uint64_t n0120_crc_read(void *opaque, hwaddr offset, unsigned size)
{
    N0120RccPwrState *s = opaque;
    switch (offset & ~3ULL) {
    case 0x00:
        return (s->crc_cr & (1U << 7)) ? crc_bitrev32(s->crc_dr) : s->crc_dr;
    case 0x04:
        return s->crc_idr;
    case 0x08:
        return s->crc_cr;
    case 0x10:
        return s->crc_init;
    case 0x14:
        return s->crc_pol;
    default:
        return 0;
    }
}

static void n0120_crc_write(void *opaque, hwaddr offset, uint64_t value,
                            unsigned size)
{
    N0120RccPwrState *s = opaque;
    switch (offset & ~3ULL) {
    case 0x00: {
        uint32_t rev_in = (s->crc_cr >> 5) & 3U;
        uint32_t data = (uint32_t)value;
        uint32_t bits = size * 8U;
        if (size == 1) {
            if (rev_in != 0) {
                data = crc_bitrev8((uint8_t)data);
            }
            data <<= 24;
        } else if (size == 2) {
            if (rev_in == 1) {
                data = ((uint32_t)crc_bitrev8((uint8_t)(data >> 8)) << 8) |
                       crc_bitrev8((uint8_t)data);
            } else if (rev_in >= 2) {
                data = ((uint32_t)crc_bitrev8((uint8_t)data) << 8) |
                       crc_bitrev8((uint8_t)(data >> 8));
            }
            data <<= 16;
        } else {
            if (rev_in == 1) {
                data = ((uint32_t)crc_bitrev8((uint8_t)(data >> 24)) << 24) |
                       ((uint32_t)crc_bitrev8((uint8_t)(data >> 16)) << 16) |
                       ((uint32_t)crc_bitrev8((uint8_t)(data >> 8)) << 8) |
                       crc_bitrev8((uint8_t)data);
            } else if (rev_in == 2) {
                uint32_t lo = ((uint32_t)crc_bitrev8((uint8_t)data) << 8) |
                              crc_bitrev8((uint8_t)(data >> 8));
                uint32_t hi = ((uint32_t)crc_bitrev8((uint8_t)(data >> 16)) << 8) |
                              crc_bitrev8((uint8_t)(data >> 24));
                data = (hi << 16) | lo;
            } else if (rev_in == 3) {
                data = crc_bitrev32(data);
            }
        }
        uint32_t crc = s->crc_dr ^ data;
        for (uint32_t i = 0; i < bits; i++) {
            if (crc & 0x80000000U) {
                crc = (crc << 1) ^ s->crc_pol;
            } else {
                crc <<= 1;
            }
        }
        s->crc_dr = crc;
        break;
    }
    case 0x04:
        s->crc_idr = (uint32_t)value;
        break;
    case 0x08:
        if (value & 1U) {
            s->crc_dr = s->crc_init;
        }
        s->crc_cr = (uint32_t)value & 0xF8U;
        break;
    case 0x10:
        s->crc_init = (uint32_t)value;
        break;
    case 0x14:
        s->crc_pol = (uint32_t)value;
        break;
    default:
        break;
    }
}

static const MemoryRegionOps n0120_crc_ops = {
    .read = n0120_crc_read,
    .write = n0120_crc_write,
    .endianness = DEVICE_LITTLE_ENDIAN,
    .valid = { .min_access_size = 1, .max_access_size = 4 },
    .impl = { .min_access_size = 1, .max_access_size = 4 },
};

/* ---- Device Lifecycle --------------------------------------------------- */

static void n0120_rcc_pwr_reset(DeviceState *dev)
{
    N0120RccPwrState *s = OBJECT_CHECK(N0120RccPwrState, dev,
                                       TYPE_N0120_RCC_PWR);

    memset(s->rcc_regs, 0, sizeof(s->rcc_regs));
    s->rcc_regs[RCC_CR >> 2] = 0x00000025U;
    s->rcc_regs[RCC_CFGR >> 2] = 0x00000000U;
    s->rcc_regs[RCC_PLLCKSELR >> 2] = 0x02020200U;

    memset(s->pwr_regs, 0, sizeof(s->pwr_regs));
    s->pwr_regs[PWR_CSR1 >> 2] = (1U << 13);
    s->pwr_regs[PWR_CR3 >> 2] = 0x00000006U;
    s->pwr_regs[PWR_D3CR >> 2] = (1U << 13);

    memset(s->syscfg_regs, 0, sizeof(s->syscfg_regs));
    memset(s->vrefbuf_regs, 0, sizeof(s->vrefbuf_regs));

    memset(s->exti_rtsr, 0, sizeof(s->exti_rtsr));
    memset(s->exti_ftsr, 0, sizeof(s->exti_ftsr));
    memset(s->exti_cpuimr, 0, sizeof(s->exti_cpuimr));
    memset(s->exti_cpuemr, 0, sizeof(s->exti_cpuemr));
    memset(s->exti_cpupr, 0, sizeof(s->exti_cpupr));
    memset(s->exti_regs, 0, sizeof(s->exti_regs));
    memset(s->exti_line_level, 0, sizeof(s->exti_line_level));

    for (int i = 0; i < N0120_NUM_LPTIM; i++) {
        lptim_reset(&s->lptim[i]);
    }

    memset(s->tim1_regs, 0, sizeof(s->tim1_regs));
    memset(s->tim3_regs, 0, sizeof(s->tim3_regs));
    memset(s->fmc_regs, 0, sizeof(s->fmc_regs));
    memset(s->rtc_regs, 0, sizeof(s->rtc_regs));
    memset(s->rng_regs, 0, sizeof(s->rng_regs));
    memset(s->crs_regs, 0, sizeof(s->crs_regs));
    s->rng_state = 0x12345678U;
    s->crc_init = 0xFFFFFFFFU;
    s->crc_pol = 0x04C11DB7U;
    s->crc_dr = 0xFFFFFFFFU;
    s->crc_idr = 0;
    s->crc_cr = 0;

    n0120_rcc_update_clocks(s);
}

static void n0120_rcc_pwr_realize(DeviceState *dev, Error **errp)
{
    N0120RccPwrState *s = OBJECT_CHECK(N0120RccPwrState, dev,
                                       TYPE_N0120_RCC_PWR);
    MemoryRegion *sysmem = get_system_memory();

    memory_region_init_io(&s->rcc_mmio, OBJECT(dev), &n0120_rcc_ops, s,
                          "n0120-rcc", N0120_MMIO_SIZE);
    memory_region_add_subregion(sysmem, N0120_RCC_BASE, &s->rcc_mmio);

    memory_region_init_io(&s->pwr_mmio, OBJECT(dev), &n0120_pwr_ops, s,
                          "n0120-pwr", N0120_MMIO_SIZE);
    memory_region_add_subregion(sysmem, N0120_PWR_BASE, &s->pwr_mmio);

    memory_region_init_io(&s->syscfg_mmio, OBJECT(dev), &n0120_syscfg_ops, s,
                          "n0120-syscfg", N0120_MMIO_SIZE);
    memory_region_add_subregion(sysmem, N0120_SYSCFG_BASE, &s->syscfg_mmio);

    memory_region_init_io(&s->vrefbuf_mmio, OBJECT(dev), &n0120_vrefbuf_ops, s,
                          "n0120-vrefbuf", N0120_MMIO_SIZE);
    memory_region_add_subregion(sysmem, N0120_VREFBUF_BASE, &s->vrefbuf_mmio);

    memory_region_init_io(&s->exti_mmio, OBJECT(dev), &n0120_exti_ops, s,
                          "n0120-exti", N0120_MMIO_SIZE);
    memory_region_add_subregion(sysmem, N0120_EXTI_BASE, &s->exti_mmio);

    static const hwaddr lptim_bases[N0120_NUM_LPTIM] = {
        N0120_LPTIM1_BASE,
        N0120_LPTIM2_BASE,
        N0120_LPTIM3_BASE,
        N0120_LPTIM4_BASE,
        N0120_LPTIM5_BASE,
    };
    static const char *const lptim_names[N0120_NUM_LPTIM] = {
        "n0120-lptim1",
        "n0120-lptim2",
        "n0120-lptim3",
        "n0120-lptim4",
        "n0120-lptim5",
    };
    for (int i = 0; i < N0120_NUM_LPTIM; i++) {
        s->lptim[i].timer = timer_new_ns(QEMU_CLOCK_VIRTUAL, lptim_timer_cb,
                                         &s->lptim[i]);
        memory_region_init_io(&s->lptim_mmio[i], OBJECT(dev), &n0120_lptim_ops,
                              &s->lptim[i], lptim_names[i], N0120_MMIO_SIZE);
        memory_region_add_subregion(sysmem, lptim_bases[i], &s->lptim_mmio[i]);
    }

    memory_region_init_io(&s->tim1_mmio, OBJECT(dev), &n0120_reg_array_ops,
                          s->tim1_regs, "n0120-tim1", N0120_MMIO_SIZE);
    memory_region_add_subregion(sysmem, N0120_TIM1_BASE, &s->tim1_mmio);

    memory_region_init_io(&s->tim3_mmio, OBJECT(dev), &n0120_reg_array_ops,
                          s->tim3_regs, "n0120-tim3", N0120_MMIO_SIZE);
    memory_region_add_subregion(sysmem, N0120_TIM3_BASE, &s->tim3_mmio);

    memory_region_init_io(&s->fmc_mmio, OBJECT(dev), &n0120_reg_array_ops,
                          s->fmc_regs, "n0120-fmc", N0120_MMIO_SIZE);
    memory_region_add_subregion(sysmem, N0120_FMC_CTRL_BASE, &s->fmc_mmio);

    memory_region_init_io(&s->rtc_mmio, OBJECT(dev), &n0120_rtc_ops,
                          s, "n0120-rtc", N0120_MMIO_SIZE);
    memory_region_add_subregion(sysmem, N0120_RTC_BASE, &s->rtc_mmio);

    memory_region_init_io(&s->rng_mmio, OBJECT(dev), &n0120_rng_ops,
                          s, "n0120-rng", N0120_MMIO_SIZE);
    memory_region_add_subregion(sysmem, N0120_RNG_BASE, &s->rng_mmio);

    memory_region_init_io(&s->crs_mmio, OBJECT(dev), &n0120_reg_array_ops,
                          s->crs_regs, "n0120-crs", N0120_MMIO_SIZE);
    memory_region_add_subregion(sysmem, N0120_CRS_BASE, &s->crs_mmio);

    memory_region_init_io(&s->crc_mmio, OBJECT(dev), &n0120_crc_ops,
                          s, "n0120-crc", N0120_MMIO_SIZE);
    memory_region_add_subregion(sysmem, 0x58024C00U, &s->crc_mmio);
}

static void n0120_rcc_pwr_init(Object *obj)
{
    N0120RccPwrState *s = OBJECT_CHECK(N0120RccPwrState, obj,
                                       TYPE_N0120_RCC_PWR);
    SysBusDevice *sbd = SYS_BUS_DEVICE(obj);

    for (int i = 0; i < N0120_EXTI_IRQS; i++) {
        sysbus_init_irq(sbd, &s->exti_irq[i]);
    }
}

static void n0120_rcc_pwr_class_init(ObjectClass *klass, const void *data)
{
    DeviceClass *dc = DEVICE_CLASS(klass);
    dc->realize = n0120_rcc_pwr_realize;
    device_class_set_legacy_reset(dc, n0120_rcc_pwr_reset);
}

static const TypeInfo n0120_rcc_pwr_info = {
    .name = TYPE_N0120_RCC_PWR,
    .parent = TYPE_SYS_BUS_DEVICE,
    .instance_size = sizeof(N0120RccPwrState),
    .instance_init = n0120_rcc_pwr_init,
    .class_init = n0120_rcc_pwr_class_init,
};

static void n0120_rcc_pwr_register_types(void)
{
    type_register_static(&n0120_rcc_pwr_info);
}

type_init(n0120_rcc_pwr_register_types)
