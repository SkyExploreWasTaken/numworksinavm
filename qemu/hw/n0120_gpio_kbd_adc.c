/*
 * NumWorks N0120 (STM32H730) GPIOA-GPIOK, 9x6 diode-less keyboard matrix,
 * PD3 backlight pulse dimming, USB/charger/battery board glue, and ADC1/ADC3.
 *
 * MMIO regions (SysBus):
 *   0: GPIOA..GPIOK (0x58020000, size 0x2C00 = 11 * 0x400)
 *   1: ADC3         (0x58026000, size 0x400, 12-bit, ch0/1 = PC2/PC3 kbd cols)
 *   2: ADC1         (0x40022000, size 0x400, 16-bit, PCSEL + LDORDY, ch9 = PB0 bat)
 *
 * IRQs (SysBus):
 *   0: ADC1 (NVIC 18)
 *   1: ADC3
 *
 * SPDX-License-Identifier: MIT
 */

#include "qemu/osdep.h"
#include "qapi/error.h"
#include "hw/core/irq.h"
#include "hw/core/qdev-properties.h"
#include "hw/core/sysbus.h"
#include "qemu/module.h"
#include "qemu/timer.h"
#include "n0120.h"

DECLARE_INSTANCE_CHECKER(N0120GpioKbdAdcState, N0120_GPIO_KBD_ADC,
                         TYPE_N0120_GPIO_KBD_ADC)

#define KBD_ROWS        9
#define KBD_COLS        6
#define KBD_NODES       (KBD_ROWS + KBD_COLS)
#define KBD_MAX_KEYS    (KBD_ROWS * KBD_COLS)

/* GPIO register offsets */
#define GPIO_MODER      0x00
#define GPIO_OTYPER     0x04
#define GPIO_OSPEEDR    0x08
#define GPIO_PUPDR      0x0C
#define GPIO_IDR        0x10
#define GPIO_ODR        0x14
#define GPIO_BSRR       0x18
#define GPIO_LCKR       0x1C
#define GPIO_AFRL       0x20
#define GPIO_AFRH       0x24

/* ADC register offsets */
#define ADC_ISR         0x00
#define ADC_IER         0x04
#define ADC_CR          0x08
#define ADC_CFGR        0x0C
#define ADC_CFGR2       0x10
#define ADC_SMPR1       0x14
#define ADC_SMPR2       0x18
#define ADC_PCSEL       0x1C
#define ADC_TR1         0x20
#define ADC_TR2         0x24
#define ADC_TR3         0x28
#define ADC_SQR1        0x30
#define ADC_SQR2        0x34
#define ADC_SQR3        0x38
#define ADC_SQR4        0x3C
#define ADC_DR          0x40
#define ADC_JSQR        0x4C
#define ADC_OFR1        0x60
#define ADC_OFR2        0x64
#define ADC_OFR3        0x68
#define ADC_OFR4        0x6C
#define ADC_JDR1        0x80
#define ADC_AWD2CR      0xA0
#define ADC_AWD3CR      0xA4
#define ADC_DIFSEL      0xB0
#define ADC_CALFACT     0xB4
#define ADC_CALFACT2    0xC8
#define ADC_CSR         0x300
#define ADC_CCR         0x308

#define ADC_ISR_ADRDY   (1U << 0)
#define ADC_ISR_EOSMP   (1U << 1)
#define ADC_ISR_EOC     (1U << 2)
#define ADC_ISR_EOS     (1U << 3)
#define ADC_ISR_LDORDY  (1U << 12)

typedef struct N0120GpioPort {
    uint32_t moder;
    uint32_t otyper;
    uint32_t ospeedr;
    uint32_t pupdr;
    uint32_t odr;
    uint32_t lckr;
    uint32_t afrl;
    uint32_t afrh;
} N0120GpioPort;

typedef struct N0120AdcState {
    N0120GpioKbdAdcState *parent;
    int bit_width;
    bool has_pcsel;
    bool has_ldordy;
    qemu_irq irq;
    QEMUTimer *cont_timer;

    uint32_t isr;
    uint32_t ier;
    uint32_t cfgr;
    uint32_t cfgr2;
    uint32_t smpr1;
    uint32_t smpr2;
    uint32_t pcsel;
    uint32_t tr[3];
    uint32_t sqr[4];
    uint32_t dr;
    uint32_t jsqr;
    uint32_t ofr[4];
    uint32_t awd2cr;
    uint32_t awd3cr;
    uint32_t difsel;
    uint32_t calfact;
    uint32_t calfact2;
    uint32_t ccr;

    bool ad_enabled;
    bool started;
    bool advregen;
    bool deeppwd;
    int rank;
} N0120AdcState;

struct N0120GpioKbdAdcState {
    SysBusDevice parent_obj;

    MemoryRegion gpio_iomem;
    MemoryRegion adc3_iomem;
    MemoryRegion adc1_iomem;
    qemu_irq adc1_irq;
    qemu_irq adc3_irq;

    N0120RccPwrState *rcc;
    N0120LcdState *lcd;

    N0120GpioPort ports[N0120_GPIO_PORTS];
    bool pb1_te;

    /* 9x6 keyboard matrix */
    bool pressed[KBD_ROWS][KBD_COLS];
    bool row_level[KBD_ROWS];
    bool col_pushed_valid[KBD_COLS];
    bool col_pushed[KBD_COLS];

    /* USB / charger / battery */
    bool usb_plugged;
    int battery_mv;

    /* PD3 backlight pulse dimming */
    QEMUTimer *bl_off_timer;
    bool pd3_prev_output;
    bool pd3_prev_high;
    bool pd3_seen_high;
    uint64_t pd3_low_us;

    /* ADCs */
    N0120AdcState adc3;
    N0120AdcState adc1;
};

static const int kbd_row_pins[KBD_ROWS] = { 1, 0, 2, 3, 6, 7, 8, 10, 15 };
static const int kbd_col_pins[KBD_COLS] = { 1, 2, 3, 4, 5, 6 };

typedef struct KbdKeyEntry {
    const char *name;
    int index;
} KbdKeyEntry;

static const KbdKeyEntry kbd_key_table[] = {
    { "Left", 0 }, { "Up", 1 }, { "Down", 2 },
    { "Right", 3 }, { "OK", 4 }, { "Back", 5 },
    { "Home", 6 }, { "OnOff", 8 },
    { "Shift", 12 }, { "Alpha", 13 }, { "XNT", 14 },
    { "Var", 15 }, { "Toolbox", 16 }, { "Backspace", 17 },
    { "Exp", 18 }, { "Ln", 19 }, { "Log", 20 },
    { "Imaginary", 21 }, { "Comma", 22 }, { "Power", 23 },
    { "Sine", 24 }, { "Cosine", 25 }, { "Tangent", 26 },
    { "Pi", 27 }, { "Sqrt", 28 }, { "Square", 29 },
    { "Seven", 30 }, { "Eight", 31 }, { "Nine", 32 },
    { "LeftParenthesis", 33 }, { "RightParenthesis", 34 },
    { "Four", 36 }, { "Five", 37 }, { "Six", 38 },
    { "Multiplication", 39 }, { "Division", 40 },
    { "One", 42 }, { "Two", 43 }, { "Three", 44 },
    { "Plus", 45 }, { "Minus", 46 },
    { "Zero", 48 }, { "Dot", 49 }, { "EE", 50 },
    { "Ans", 51 }, { "EXE", 52 },
};

/* ---- 9x6 diode-less keyboard matrix (zero-allocation union-find) ---- */

static inline int uf_find(int *parent, int i)
{
    while (parent[i] != i) {
        parent[i] = parent[parent[i]];
        i = parent[i];
    }
    return i;
}

static void kbd_sample_rows(N0120GpioKbdAdcState *s)
{
    uint32_t moder = s->ports[0].moder;
    uint32_t odr = s->ports[0].odr;

    for (int r = 0; r < KBD_ROWS; r++) {
        int pin = kbd_row_pins[r];
        bool is_output = ((moder >> (2 * pin)) & 3U) == 1U;
        s->row_level[r] = !(is_output && ((odr >> pin) & 1U) == 0);
    }
}

static void kbd_column_levels(const N0120GpioKbdAdcState *s, bool levels[KBD_COLS])
{
    int uf_parent[KBD_NODES];
    bool uf_grounded[KBD_NODES];

    for (int i = 0; i < KBD_NODES; i++) {
        uf_parent[i] = i;
        uf_grounded[i] = false;
    }
    for (int r = 0; r < KBD_ROWS; r++) {
        for (int c = 0; c < KBD_COLS; c++) {
            if (s->pressed[r][c]) {
                int ra = uf_find(uf_parent, r);
                int rb = uf_find(uf_parent, KBD_ROWS + c);
                if (ra != rb) {
                    uf_parent[ra] = rb;
                }
            }
        }
    }
    for (int r = 0; r < KBD_ROWS; r++) {
        if (!s->row_level[r]) {
            uf_grounded[uf_find(uf_parent, r)] = true;
        }
    }
    for (int c = 0; c < KBD_COLS; c++) {
        levels[c] = !uf_grounded[uf_find(uf_parent, KBD_ROWS + c)];
    }
}

static void kbd_push_exti(N0120GpioKbdAdcState *s, const bool levels[KBD_COLS])
{
    for (int c = 0; c < KBD_COLS; c++) {
        if (s->col_pushed_valid[c] && s->col_pushed[c] == levels[c]) {
            continue;
        }
        s->col_pushed_valid[c] = true;
        s->col_pushed[c] = levels[c];
        if (s->rcc) {
            n0120_exti_set_irq_line(s->rcc, kbd_col_pins[c], levels[c]);
        }
    }
}

static void kbd_update(N0120GpioKbdAdcState *s)
{
    bool levels[KBD_COLS];
    kbd_sample_rows(s);
    kbd_column_levels(s, levels);
    kbd_push_exti(s, levels);
}

static int kbd_lookup_key(const char *name)
{
    if (!name || !*name) {
        return -1;
    }
    for (size_t i = 0; i < ARRAY_SIZE(kbd_key_table); i++) {
        if (g_ascii_strcasecmp(name, kbd_key_table[i].name) == 0) {
            return kbd_key_table[i].index;
        }
    }
    char *end = NULL;
    long idx = strtol(name, &end, 10);
    if (end != name && *end == '\0' && idx >= 0 && idx < KBD_MAX_KEYS) {
        return (int)idx;
    }
    return -1;
}

void n0120_kbd_set_key(N0120GpioKbdAdcState *s, const char *name, bool down)
{
    if (!s) {
        return;
    }
    int index = kbd_lookup_key(name);
    if (index < 0) {
        return;
    }
    s->pressed[index / KBD_COLS][index % KBD_COLS] = down;
    kbd_update(s);
    if (index == 1 * KBD_COLS + 2 && s->rcc) { /* OnOff -> EXTI0 */
        n0120_exti_notify_event(s->rcc, 0);
    }
}

void n0120_kbd_release_all(N0120GpioKbdAdcState *s)
{
    if (!s) {
        return;
    }
    memset(s->pressed, 0, sizeof(s->pressed));
    kbd_update(s);
}

/* ---- PD3 Backlight pulse dimming ---- */

static void pd3_set_backlight(N0120GpioKbdAdcState *s, int level)
{
    if (s->lcd) {
        n0120_lcd_set_backlight(s->lcd, level);
    }
}

static void n0120_bl_off_cb(void *opaque)
{
    N0120GpioKbdAdcState *s = opaque;
    if (s->lcd && s->pd3_seen_high && s->pd3_prev_output && !s->pd3_prev_high) {
        pd3_set_backlight(s, 0);
    }
}

static void pd3_backlight_update(N0120GpioKbdAdcState *s)
{
    if (!s->lcd) {
        return;
    }
    bool is_output = ((s->ports[3].moder >> 6) & 3U) == 1U; /* PD3 */
    bool high = ((s->ports[3].odr >> 3) & 1U) != 0;

    if (!is_output) {
        s->pd3_prev_output = false;
        s->pd3_prev_high = false;
        timer_del(s->bl_off_timer);
        if (s->pd3_seen_high) {
            pd3_set_backlight(s, 0);
        }
        return;
    }
    if (!s->pd3_prev_output) {
        s->pd3_prev_output = true;
        s->pd3_prev_high = high;
        if (high) {
            if (s->pd3_seen_high && n0120_lcd_get_backlight(s->lcd) == 0) {
                pd3_set_backlight(s, 15);
            }
            s->pd3_seen_high = true;
        }
        return;
    }
    if (high == s->pd3_prev_high) {
        return;
    }
    s->pd3_prev_high = high;

    uint64_t now_us = (uint64_t)(qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL) / 1000);
    if (high) {
        timer_del(s->bl_off_timer);
        if (!s->pd3_seen_high) {
            s->pd3_seen_high = true;
            return;
        }
        uint64_t dt_us = now_us >= s->pd3_low_us ? now_us - s->pd3_low_us : 0;
        if (dt_us >= 2000) {
            pd3_set_backlight(s, 15);
        } else {
            int bl = n0120_lcd_get_backlight(s->lcd);
            pd3_set_backlight(s, (bl - 1 + 16) % 16);
        }
    } else if (s->pd3_seen_high) {
        s->pd3_low_us = now_us;
        timer_mod(s->bl_off_timer,
                  qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL) + 5000000LL);
    }
}

/* ---- USB / Charger / Battery / TE ---- */

static inline bool is_charging(const N0120GpioKbdAdcState *s)
{
    return s->usb_plugged;
}

void n0120_gpio_set_pb1_te(N0120GpioKbdAdcState *s, bool level)
{
    if (s) {
        s->pb1_te = level;
    }
}

void n0120_board_plug_usb(N0120GpioKbdAdcState *s, bool plugged)
{
    if (!s) {
        return;
    }
    s->usb_plugged = plugged;
    if (s->rcc) {
        n0120_exti_notify_event(s->rcc, 9);
    }
}

bool n0120_board_usb_plugged(N0120GpioKbdAdcState *s)
{
    return s ? s->usb_plugged : false;
}

void n0120_board_set_battery_mv(N0120GpioKbdAdcState *s, int mv)
{
    if (!s) {
        return;
    }
    if (mv < 2500) {
        mv = 2500;
    } else if (mv > 4500) {
        mv = 4500;
    }
    s->battery_mv = mv;
}

void n0120_board_hardware_status(N0120GpioKbdAdcState *s, char *buf, size_t len)
{
    if (!s || !buf || len == 0) {
        return;
    }
    int r = 0, g = 0, b = 0;
    char led_buf[24];
    if (s->rcc && n0120_tim3_read_rgb(s->rcc, &r, &g, &b)) {
        snprintf(led_buf, sizeof(led_buf), "%d,%d,%d", r, g, b);
    } else {
        snprintf(led_buf, sizeof(led_buf), "off");
    }
    snprintf(buf, len, "led=%s bat=%d chg=%d usb=%d bl=%d",
             led_buf,
             s->battery_mv,
             is_charging(s) ? 1 : 0,
             s->usb_plugged ? 1 : 0,
             n0120_lcd_get_backlight(s->lcd));
}

/* ---- GPIOA..GPIOK MMIO ---- */

static uint32_t gpio_compute_idr(N0120GpioKbdAdcState *s, int p)
{
    const N0120GpioPort *port = &s->ports[p];
    uint32_t idr = 0;

    for (int pin = 0; pin < 16; pin++) {
        uint32_t mode = (port->moder >> (2 * pin)) & 3U;
        if (mode == 1U) {
            idr |= port->odr & (1U << pin);
        } else {
            uint32_t pupd = (port->pupdr >> (2 * pin)) & 3U;
            if (pupd == 1U) {
                idr |= (1U << pin);
            }
        }
    }

    if (p == 0) { /* PA9: VBUS sense */
        if (s->usb_plugged) {
            idr |= (1U << 9);
        } else {
            idr &= ~(1U << 9);
        }
    } else if (p == 1) { /* PB1: LCD TE */
        if (s->pb1_te) {
            idr |= (1U << 1);
        } else {
            idr &= ~(1U << 1);
        }
    } else if (p == 2) { /* PC1..PC6: keyboard columns, PC10: charging (active low) */
        bool levels[KBD_COLS];
        kbd_sample_rows(s);
        kbd_column_levels(s, levels);
        for (int c = 0; c < KBD_COLS; c++) {
            uint32_t bit = 1U << kbd_col_pins[c];
            if (levels[c]) {
                idr |= bit;
            } else {
                idr &= ~bit;
            }
        }
        kbd_push_exti(s, levels);

        if (is_charging(s)) {
            idr &= ~(1U << 10);
        } else {
            idr |= (1U << 10);
        }
    }

    return idr;
}

static uint64_t n0120_gpio_read(void *opaque, hwaddr offset, unsigned size)
{
    N0120GpioKbdAdcState *s = opaque;
    int p = (int)(offset >> 10);
    hwaddr reg = offset & 0x3FF;

    if (p >= N0120_GPIO_PORTS) {
        return 0;
    }
    const N0120GpioPort *port = &s->ports[p];
    uint32_t val = 0;

    switch (reg & ~3ULL) {
    case GPIO_MODER:   val = port->moder; break;
    case GPIO_OTYPER:  val = port->otyper; break;
    case GPIO_OSPEEDR: val = port->ospeedr; break;
    case GPIO_PUPDR:   val = port->pupdr; break;
    case GPIO_IDR:     val = gpio_compute_idr(s, p); break;
    case GPIO_ODR:     val = port->odr; break;
    case GPIO_BSRR:    val = 0; break;
    case GPIO_LCKR:    val = port->lckr; break;
    case GPIO_AFRL:    val = port->afrl; break;
    case GPIO_AFRH:    val = port->afrh; break;
    default:           val = 0; break;
    }

    if (size == 2) {
        return (val >> ((reg & 2) * 8)) & 0xFFFFU;
    }
    if (size == 1) {
        return (val >> ((reg & 3) * 8)) & 0xFFU;
    }
    return val;
}

static void n0120_gpio_write(void *opaque, hwaddr offset, uint64_t value,
                             unsigned size)
{
    N0120GpioKbdAdcState *s = opaque;
    int p = (int)(offset >> 10);
    hwaddr reg = offset & 0x3FF;

    if (p >= N0120_GPIO_PORTS) {
        return;
    }
    N0120GpioPort *port = &s->ports[p];
    uint32_t v32 = (uint32_t)value;
    bool state_changed = false;

    if (reg == GPIO_BSRR && size == 4) {
        port->odr = (port->odr & ~(v32 >> 16)) | (v32 & 0xFFFFU);
        state_changed = true;
    } else if (reg == GPIO_BSRR && size == 2) {
        port->odr = (port->odr | (v32 & 0xFFFFU)) & 0xFFFFU;
        state_changed = true;
    } else if (reg == GPIO_BSRR + 2 && size == 2) {
        port->odr &= ~(v32 & 0xFFFFU);
        state_changed = true;
    } else {
        hwaddr aligned = reg & ~3ULL;
        if (size == 2) {
            int shift = (int)((reg & 2) * 8);
            uint32_t mask = 0xFFFFU << shift;
            uint32_t cur = (uint32_t)n0120_gpio_read(opaque, (p << 10) | aligned, 4);
            v32 = (cur & ~mask) | ((v32 & 0xFFFFU) << shift);
        } else if (size == 1) {
            int shift = (int)((reg & 3) * 8);
            uint32_t mask = 0xFFU << shift;
            uint32_t cur = (uint32_t)n0120_gpio_read(opaque, (p << 10) | aligned, 4);
            v32 = (cur & ~mask) | ((v32 & 0xFFU) << shift);
        }

        switch (aligned) {
        case GPIO_MODER:
            port->moder = v32;
            state_changed = true;
            break;
        case GPIO_OTYPER:
            port->otyper = v32 & 0xFFFFU;
            break;
        case GPIO_OSPEEDR:
            port->ospeedr = v32;
            break;
        case GPIO_PUPDR:
            port->pupdr = v32;
            break;
        case GPIO_ODR:
            port->odr = v32 & 0xFFFFU;
            state_changed = true;
            break;
        case GPIO_LCKR:
            port->lckr = v32;
            break;
        case GPIO_AFRL:
            port->afrl = v32;
            break;
        case GPIO_AFRH:
            port->afrh = v32;
            break;
        default:
            break;
        }
    }

    if (state_changed) {
        if (p == 0) {
            kbd_update(s);
        } else if (p == 3) {
            pd3_backlight_update(s);
        }
    }
}

static const MemoryRegionOps n0120_gpio_ops = {
    .read = n0120_gpio_read,
    .write = n0120_gpio_write,
    .endianness = DEVICE_LITTLE_ENDIAN,
    .valid.min_access_size = 1,
    .valid.max_access_size = 8,
    .impl.min_access_size = 1,
    .impl.max_access_size = 4,
};

/* ---- Shared ADC1 (16-bit) & ADC3 (12-bit) model ---- */

static void adc_update_irq(N0120AdcState *adc)
{
    if (adc->irq) {
        qemu_set_irq(adc->irq, (adc->isr & adc->ier) != 0);
    }
}

static uint32_t adc_read_isr(const N0120AdcState *adc)
{
    uint32_t ldordy = (adc->has_ldordy && adc->advregen && !adc->deeppwd)
                          ? ADC_ISR_LDORDY
                          : 0;
    return adc->isr | ldordy;
}

static uint32_t adc_full_scale(const N0120AdcState *adc)
{
    if (adc->bit_width == 12) {
        uint32_t res12 = (adc->cfgr >> 3) & 3U;
        return 0xFFFU >> (2U * res12);
    }
    switch ((adc->cfgr >> 2) & 7U) {
    case 0:  return 0xFFFFU; /* 16-bit */
    case 1:
    case 5:
    case 6:  return 0x3FFFU; /* 14-bit */
    case 2:  return 0xFFFU;  /* 12-bit */
    case 3:  return 0x3FFU;  /* 10-bit */
    default: return 0xFFU;   /* 8-bit */
    }
}

static uint32_t adc_sample(N0120AdcState *adc, int channel)
{
    N0120GpioKbdAdcState *s = adc->parent;
    uint32_t full = adc_full_scale(adc);

    if (adc->bit_width == 12 && (channel == 0 || channel == 1)) {
        /* ADC3 ch0/1 = PC2/PC3 keyboard columns */
        bool levels[KBD_COLS];
        kbd_sample_rows(s);
        kbd_column_levels(s, levels);
        int col = (channel == 0) ? 1 : 2; /* PC2 is col index 1, PC3 is col index 2 */
        return levels[col] ? full : 0;
    }

    if (adc->bit_width == 16 && channel == 9) {
        /* ADC1 ch9 = PB0 battery voltage */
        uint32_t raw = (uint32_t)((uint64_t)s->battery_mv * 65535ULL / 5000ULL);
        return raw > full ? full : raw;
    }

    return full;
}

static int adc_seq_len(const N0120AdcState *adc)
{
    return (int)(adc->sqr[0] & 0xFU) + 1;
}

static int adc_channel_at_rank(const N0120AdcState *adc, int r)
{
    int reg, shift;
    if (r < 4) {
        reg = 0;
        shift = 6 * (r + 1);
    } else {
        reg = 1 + (r - 4) / 5;
        shift = 6 * ((r - 4) % 5);
    }
    return (int)((adc->sqr[reg] >> shift) & 0x1FU);
}

static void adc_convert(N0120AdcState *adc)
{
    int ch = adc_channel_at_rank(adc, adc->rank);
    adc->dr = adc_sample(adc, ch);
    adc->isr |= ADC_ISR_EOSMP | ADC_ISR_EOC;
    if (adc->rank == adc_seq_len(adc) - 1) {
        adc->isr |= ADC_ISR_EOS;
        if ((adc->cfgr & (1U << 13)) == 0) { /* !CONT */
            adc->started = false;
        }
    }
    adc_update_irq(adc);
}

static void adc_cont_cb(void *opaque)
{
    N0120AdcState *adc = opaque;
    if (adc->ad_enabled && adc->started && (adc->cfgr & (1U << 13))) {
        adc_convert(adc);
    }
}

static uint32_t adc_read_dr(N0120AdcState *adc)
{
    uint32_t val = adc->dr;
    int len = adc_seq_len(adc);

    adc->isr &= ~ADC_ISR_EOC;
    if (adc->started || adc->rank < len - 1) {
        adc->rank = (adc->rank + 1) % len;
        if (adc->rank != 0) {
            adc_convert(adc);
        } else if (adc->started && (adc->cfgr & (1U << 13))) {
            timer_mod(adc->cont_timer,
                      qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL) + 10000LL);
        }
    }
    adc_update_irq(adc);
    return val;
}

static uint32_t adc_read32(N0120AdcState *adc, hwaddr offset)
{
    switch (offset) {
    case ADC_ISR:      return adc_read_isr(adc);
    case ADC_IER:      return adc->ier;
    case ADC_CR:
        return (adc->ad_enabled ? (1U << 0) : 0) |
               (adc->started ? (1U << 2) : 0) |
               (adc->advregen ? (1U << 28) : 0) |
               (adc->deeppwd ? (1U << 29) : 0);
    case ADC_CFGR:     return adc->cfgr;
    case ADC_CFGR2:    return adc->cfgr2;
    case ADC_SMPR1:    return adc->smpr1;
    case ADC_SMPR2:    return adc->smpr2;
    case ADC_PCSEL:    return adc->has_pcsel ? adc->pcsel : 0;
    case ADC_TR1:      return adc->tr[0];
    case ADC_TR2:      return adc->tr[1];
    case ADC_TR3:      return adc->tr[2];
    case ADC_SQR1:     return adc->sqr[0];
    case ADC_SQR2:     return adc->sqr[1];
    case ADC_SQR3:     return adc->sqr[2];
    case ADC_SQR4:     return adc->sqr[3];
    case ADC_DR:       return adc_read_dr(adc);
    case ADC_JSQR:     return adc->jsqr;
    case ADC_OFR1:     return adc->ofr[0];
    case ADC_OFR2:     return adc->ofr[1];
    case ADC_OFR3:     return adc->ofr[2];
    case ADC_OFR4:     return adc->ofr[3];
    case ADC_JDR1:     return 0;
    case ADC_AWD2CR:   return adc->awd2cr;
    case ADC_AWD3CR:   return adc->awd3cr;
    case ADC_DIFSEL:   return adc->difsel;
    case ADC_CALFACT:  return adc->calfact;
    case ADC_CALFACT2: return adc->calfact2;
    case ADC_CSR:      return adc_read_isr(adc);
    case ADC_CCR:      return adc->ccr;
    default:           return 0;
    }
}

static void adc_write32(N0120AdcState *adc, hwaddr offset, uint32_t v)
{
    switch (offset) {
    case ADC_ISR:
        adc->isr &= ~(v & 0x7FFU);
        adc_update_irq(adc);
        break;
    case ADC_IER:
        adc->ier = v & 0x7FFU;
        adc_update_irq(adc);
        break;
    case ADC_CR:
        if (v & (1U << 0)) { /* ADEN */
            adc->ad_enabled = true;
            adc->isr |= ADC_ISR_ADRDY;
            adc_update_irq(adc);
        }
        if (v & (1U << 1)) { /* ADDIS */
            adc->ad_enabled = false;
            adc->started = false;
            timer_del(adc->cont_timer);
        }
        if ((v & (1U << 2)) && adc->ad_enabled) { /* ADSTART */
            timer_del(adc->cont_timer);
            adc->started = true;
            adc->rank = 0;
            adc_convert(adc);
        }
        if (v & (1U << 4)) { /* ADSTP */
            adc->started = false;
            timer_del(adc->cont_timer);
        }
        adc->advregen = (v & (1U << 28)) != 0;
        adc->deeppwd = (v & (1U << 29)) != 0;
        break;
    case ADC_CFGR:     adc->cfgr = v; break;
    case ADC_CFGR2:    adc->cfgr2 = v; break;
    case ADC_SMPR1:    adc->smpr1 = v; break;
    case ADC_SMPR2:    adc->smpr2 = v; break;
    case ADC_PCSEL:
        if (adc->has_pcsel) {
            adc->pcsel = v & 0xFFFFFU;
        }
        break;
    case ADC_TR1:      adc->tr[0] = v; break;
    case ADC_TR2:      adc->tr[1] = v; break;
    case ADC_TR3:      adc->tr[2] = v; break;
    case ADC_SQR1:     adc->sqr[0] = v; break;
    case ADC_SQR2:     adc->sqr[1] = v; break;
    case ADC_SQR3:     adc->sqr[2] = v; break;
    case ADC_SQR4:     adc->sqr[3] = v; break;
    case ADC_JSQR:     adc->jsqr = v; break;
    case ADC_OFR1:     adc->ofr[0] = v; break;
    case ADC_OFR2:     adc->ofr[1] = v; break;
    case ADC_OFR3:     adc->ofr[2] = v; break;
    case ADC_OFR4:     adc->ofr[3] = v; break;
    case ADC_AWD2CR:   adc->awd2cr = v; break;
    case ADC_AWD3CR:   adc->awd3cr = v; break;
    case ADC_DIFSEL:   adc->difsel = v; break;
    case ADC_CALFACT:  adc->calfact = v; break;
    case ADC_CALFACT2: adc->calfact2 = v; break;
    case ADC_CCR:      adc->ccr = v; break;
    default:           break;
    }
}

static uint64_t n0120_adc_read(void *opaque, hwaddr offset, unsigned size)
{
    N0120AdcState *adc = opaque;
    hwaddr aligned = offset & ~3ULL;
    uint32_t val = adc_read32(adc, aligned);

    if (size == 2) {
        return (val >> ((offset & 2) * 8)) & 0xFFFFU;
    }
    return val;
}

static void n0120_adc_write(void *opaque, hwaddr offset, uint64_t value,
                            unsigned size)
{
    N0120AdcState *adc = opaque;
    hwaddr aligned = offset & ~3ULL;

    if (size == 2) {
        int shift = (int)((offset & 2) * 8);
        uint32_t v16 = (uint32_t)value & 0xFFFFU;
        if (aligned == ADC_ISR) {
            adc_write32(adc, aligned, v16 << shift);
            return;
        }
        uint32_t cur = adc_read32(adc, aligned);
        uint32_t mask = 0xFFFFU << shift;
        adc_write32(adc, aligned, (cur & ~mask) | (v16 << shift));
        return;
    }

    adc_write32(adc, aligned, (uint32_t)value);
}

static const MemoryRegionOps n0120_adc_ops = {
    .read = n0120_adc_read,
    .write = n0120_adc_write,
    .endianness = DEVICE_LITTLE_ENDIAN,
    .valid.min_access_size = 1,
    .valid.max_access_size = 8,
    .impl.min_access_size = 2,
    .impl.max_access_size = 4,
};

static void adc_reset(N0120AdcState *adc)
{
    if (adc->cont_timer) {
        timer_del(adc->cont_timer);
    }
    adc->isr = 0;
    adc->ier = 0;
    adc->cfgr = 0x80000000U;
    adc->cfgr2 = 0;
    adc->smpr1 = 0;
    adc->smpr2 = 0;
    adc->pcsel = 0;
    memset(adc->tr, 0, sizeof(adc->tr));
    memset(adc->sqr, 0, sizeof(adc->sqr));
    adc->dr = 0;
    adc->jsqr = 0;
    memset(adc->ofr, 0, sizeof(adc->ofr));
    adc->awd2cr = 0;
    adc->awd3cr = 0;
    adc->difsel = 0;
    adc->calfact = 0;
    adc->calfact2 = 0;
    adc->ccr = 0;
    adc->ad_enabled = false;
    adc->started = false;
    adc->advregen = false;
    adc->deeppwd = true;
    adc->rank = 0;
    adc_update_irq(adc);
}

/* ---- QOM lifecycle ---- */

static void n0120_gpio_kbd_adc_init(Object *obj)
{
    N0120GpioKbdAdcState *s = N0120_GPIO_KBD_ADC(obj);
    SysBusDevice *sbd = SYS_BUS_DEVICE(s);

    memory_region_init_io(&s->gpio_iomem, obj, &n0120_gpio_ops, s,
                          TYPE_N0120_GPIO_KBD_ADC "-gpio",
                          N0120_GPIO_PORTS * N0120_GPIO_STRIDE);
    sysbus_init_mmio(sbd, &s->gpio_iomem);

    memory_region_init_io(&s->adc3_iomem, obj, &n0120_adc_ops, &s->adc3,
                          TYPE_N0120_GPIO_KBD_ADC "-adc3", 0x400);
    sysbus_init_mmio(sbd, &s->adc3_iomem);

    memory_region_init_io(&s->adc1_iomem, obj, &n0120_adc_ops, &s->adc1,
                          TYPE_N0120_GPIO_KBD_ADC "-adc1", 0x400);
    sysbus_init_mmio(sbd, &s->adc1_iomem);

    sysbus_init_irq(sbd, &s->adc1_irq);
    sysbus_init_irq(sbd, &s->adc3_irq);
}

static void n0120_gpio_kbd_adc_reset(DeviceState *dev)
{
    N0120GpioKbdAdcState *s = N0120_GPIO_KBD_ADC(dev);

    for (int p = 0; p < N0120_GPIO_PORTS; p++) {
        memset(&s->ports[p], 0, sizeof(s->ports[p]));
        s->ports[p].moder = 0xFFFFFFFFU;
    }
    /* STM32H7 RM0468 reset values for GPIOA and GPIOB */
    s->ports[0].moder = 0xABFFFFFFU;
    s->ports[0].pupdr = 0x64000000U;
    s->ports[1].moder = 0xFFFFFEBFU;
    s->ports[1].ospeedr = 0x000000C0U;
    s->ports[1].pupdr = 0x00000100U;

    s->pb1_te = false;
    memset(s->pressed, 0, sizeof(s->pressed));
    memset(s->col_pushed_valid, 0, sizeof(s->col_pushed_valid));
    for (int r = 0; r < KBD_ROWS; r++) {
        s->row_level[r] = true;
    }

    s->battery_mv = 4000;

    if (s->bl_off_timer) {
        timer_del(s->bl_off_timer);
    }
    s->pd3_prev_output = false;
    s->pd3_prev_high = false;
    s->pd3_seen_high = false;
    s->pd3_low_us = 0;

    adc_reset(&s->adc3);
    adc_reset(&s->adc1);
}

static void n0120_gpio_kbd_adc_realize(DeviceState *dev, Error **errp)
{
    N0120GpioKbdAdcState *s = N0120_GPIO_KBD_ADC(dev);

    s->bl_off_timer = timer_new_ns(QEMU_CLOCK_VIRTUAL, n0120_bl_off_cb, s);

    s->adc3.parent = s;
    s->adc3.bit_width = 12;
    s->adc3.has_pcsel = false;
    s->adc3.has_ldordy = false;
    s->adc3.irq = s->adc3_irq;
    s->adc3.cont_timer = timer_new_ns(QEMU_CLOCK_VIRTUAL, adc_cont_cb, &s->adc3);

    s->adc1.parent = s;
    s->adc1.bit_width = 16;
    s->adc1.has_pcsel = true;
    s->adc1.has_ldordy = true;
    s->adc1.irq = s->adc1_irq;
    s->adc1.cont_timer = timer_new_ns(QEMU_CLOCK_VIRTUAL, adc_cont_cb, &s->adc1);

    n0120_gpio_kbd_adc_reset(dev);
}

static void n0120_gpio_kbd_adc_unrealize(DeviceState *dev)
{
    N0120GpioKbdAdcState *s = N0120_GPIO_KBD_ADC(dev);

    if (s->bl_off_timer) {
        timer_free(s->bl_off_timer);
        s->bl_off_timer = NULL;
    }
    if (s->adc3.cont_timer) {
        timer_free(s->adc3.cont_timer);
        s->adc3.cont_timer = NULL;
    }
    if (s->adc1.cont_timer) {
        timer_free(s->adc1.cont_timer);
        s->adc1.cont_timer = NULL;
    }
}

static const Property n0120_gpio_kbd_adc_properties[] = {
    DEFINE_PROP_LINK("rcc-pwr", N0120GpioKbdAdcState, rcc,
                     TYPE_N0120_RCC_PWR, N0120RccPwrState *),
    DEFINE_PROP_LINK("lcd", N0120GpioKbdAdcState, lcd,
                     TYPE_N0120_LCD, N0120LcdState *),
};

static void n0120_gpio_kbd_adc_class_init(ObjectClass *klass, const void *data)
{
    DeviceClass *dc = DEVICE_CLASS(klass);

    dc->realize = n0120_gpio_kbd_adc_realize;
    dc->unrealize = n0120_gpio_kbd_adc_unrealize;
    device_class_set_legacy_reset(dc, n0120_gpio_kbd_adc_reset);
    device_class_set_props(dc, n0120_gpio_kbd_adc_properties);
}

static const TypeInfo n0120_gpio_kbd_adc_info = {
    .name = TYPE_N0120_GPIO_KBD_ADC,
    .parent = TYPE_SYS_BUS_DEVICE,
    .instance_size = sizeof(N0120GpioKbdAdcState),
    .instance_init = n0120_gpio_kbd_adc_init,
    .class_init = n0120_gpio_kbd_adc_class_init,
};

static void n0120_gpio_kbd_adc_register_types(void)
{
    type_register_static(&n0120_gpio_kbd_adc_info);
}

type_init(n0120_gpio_kbd_adc_register_types)
