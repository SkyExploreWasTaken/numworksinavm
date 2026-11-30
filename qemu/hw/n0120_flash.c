/*
 * NumWorks N0120 (STM32H730) Internal Flash & OCTOSPI1 External Flash.
 *
 * Implements:
 *   - TYPE_N0120_FLASH   (0x52002000, 0x100, NVIC IRQ 4, + 0x08000000 1 MB rom_device)
 *   - TYPE_N0120_OCTOSPI (0x52005000, 0x400, NVIC IRQ 92, + 0x90000000 8 MB rom_device)
 *
 * SPDX-License-Identifier: MIT
 */

#include "qemu/osdep.h"
#include "n0120.h"
#include "exec/tb-flush.h"
#include "exec/translation-block.h"
#include "hw/core/cpu.h"
#include "hw/core/irq.h"
#include "hw/core/qdev-properties.h"
#include "qapi/error.h"
#include "qemu/log.h"
#include "qemu/module.h"
#include "qemu/timer.h"

#include <math.h>
#include <stdio.h>

/* ========================================================================= */
/* 1. STM32H730 Internal Flash Controller (TYPE_N0120_FLASH)                 */
/* ========================================================================= */

#define N0120_FLASH(obj) \
    OBJECT_CHECK(N0120FlashState, (obj), TYPE_N0120_FLASH)

#define FLASH_SECTOR_SIZE       0x20000U /* 128 KB */
#define FLASH_WORD_SIZE         32U      /* 256-bit flash word */
#define FLASH_QUEUE_CAP         64U

#define FLASH_KEY1              0x45670123U
#define FLASH_KEY2              0xCDEF89ABU
#define FLASH_OPTKEY1           0x08192A3BU
#define FLASH_OPTKEY2           0x4C5D6E7FU

#define FLASH_CR_PG             (1U << 1)
#define FLASH_CR_SER            (1U << 2)
#define FLASH_CR_BER            (1U << 3)
#define FLASH_CR_FW             (1U << 6)
#define FLASH_CR_START          (1U << 7)
#define FLASH_CR_WRITABLE_MASK  0x1FFF873EU

#define FLASH_SR_BSY            (1U << 0)
#define FLASH_SR_WBNE           (1U << 1)
#define FLASH_SR_QW             (1U << 2)
#define FLASH_SR_EOP            (1U << 16)
#define FLASH_SR_WRPERR         (1U << 17)
#define FLASH_SR_PGSERR         (1U << 18)
#define FLASH_SR_STRBERR        (1U << 19)
#define FLASH_SR_INCERR         (1U << 21)
#define FLASH_SR_ERR_EOP_MASK   0x1FEF0000U

#define FLASH_OPTCR_OPTSTART        (1U << 1)
#define FLASH_OPTCR_MER             (1U << 4)
#define FLASH_OPTCR_PG_OTP          (1U << 5)
#define FLASH_OPTCR_OPTCHANGEERRIE  (1U << 30)
#define FLASH_OPT_CHANGE_ERR        (1U << 30)

#define FLASH_RDP_LEVEL0        0xAAU
#define FLASH_RDP_LEVEL2        0xCCU
#define FLASH_SECTOR_MASK       0xFFU
#define FLASH_OPT_MAGIC         0x424F304EU /* "N0OB" */

enum {
    FLASH_REG_ACR        = 0x00,
    FLASH_REG_KEYR       = 0x04,
    FLASH_REG_OPTKEYR    = 0x08,
    FLASH_REG_CR         = 0x0C,
    FLASH_REG_SR         = 0x10,
    FLASH_REG_CCR        = 0x14,
    FLASH_REG_OPTCR      = 0x18,
    FLASH_REG_OPTSR_CUR  = 0x1C,
    FLASH_REG_OPTSR_PRG  = 0x20,
    FLASH_REG_OPTCCR     = 0x24,
    FLASH_REG_PRAR_CUR   = 0x28,
    FLASH_REG_PRAR_PRG   = 0x2C,
    FLASH_REG_SCAR_CUR   = 0x30,
    FLASH_REG_SCAR_PRG   = 0x34,
    FLASH_REG_WPSN_CUR   = 0x38,
    FLASH_REG_WPSN_PRG   = 0x3C,
    FLASH_REG_BOOT_CUR   = 0x40,
    FLASH_REG_BOOT_PRG   = 0x44,
    FLASH_REG_OPTSR2_CUR = 0x70,
    FLASH_REG_OPTSR2_PRG = 0x74,
};

typedef enum {
    FLASH_OP_PROGRAM = 0,
    FLASH_OP_SECTOR_ERASE,
    FLASH_OP_BANK_ERASE,
    FLASH_OP_OPTIONS,
} N0120FlashOpKind;

typedef struct {
    N0120FlashOpKind kind;
    uint32_t offset;
    uint8_t data[FLASH_WORD_SIZE];
} N0120FlashOp;

struct N0120FlashState {
    SysBusDevice parent_obj;

    MemoryRegion iomem;
    MemoryRegion flash_mr;
    qemu_irq irq;
    ARMv7MState *armv7m;

    /* Properties */
    char *state_dir;
    uint32_t flash_time_pct;

    /* Backing memory & files */
    uint8_t *flash_buf;
    uint8_t *committed;
    char *backing_path;
    char *options_path;

    /* Timer & operation queue */
    QEMUTimer *timer;
    N0120FlashOp queue[FLASH_QUEUE_CAP];
    uint32_t q_head;
    uint32_t q_count;
    bool has_current;
    N0120FlashOp current;

    /* 32-byte write buffer */
    int64_t buffer_word;
    uint32_t buffer_mask;
    uint8_t buffer_data[FLASH_WORD_SIZE];

    /* Controller state */
    bool romd_mode;
    bool locked;
    bool key_fault;
    bool opt_locked;
    bool opt_key_fault;
    bool opt_busy;
    bool opt_change_error;
    int key_stage;
    int opt_key_stage;

    uint32_t cr;
    uint32_t sr;
    uint32_t acr;
    uint32_t optcr_bits;

    uint32_t optsr_cur, optsr_prg;
    uint32_t prar_cur, prar_prg;
    uint32_t scar_cur, scar_prg;
    uint32_t wpsn_cur, wpsn_prg;
    uint32_t boot_cur, boot_prg;
    uint32_t optsr2_cur, optsr2_prg;
};

static uint64_t n0120_flash_scale_us(uint64_t base_us, uint32_t pct)
{
    uint64_t us = (base_us * (uint64_t)pct + 50ULL) / 100ULL;
    return us < 1 ? 1 : us;
}

static void n0120_flash_update_irq(N0120FlashState *s)
{
    bool pending = ((s->sr & FLASH_SR_ERR_EOP_MASK & s->cr) != 0) ||
                   (s->opt_change_error && (s->optcr_bits & FLASH_OPTCR_OPTCHANGEERRIE) != 0);
    qemu_set_irq(s->irq, pending ? 1 : 0);
}

static void n0120_flash_sync_romd(N0120FlashState *s)
{
    bool romd = (s->cr & FLASH_CR_PG) == 0;
    if (romd != s->romd_mode) {
        s->romd_mode = romd;
        memory_region_rom_device_set_romd(&s->flash_mr, romd);
    }
}

static void n0120_flash_clear_buffer(N0120FlashState *s)
{
    s->buffer_word = -1;
    s->buffer_mask = 0;
}

static void n0120_flash_set_error(N0120FlashState *s, uint32_t flag)
{
    s->sr |= flag;
    n0120_flash_update_irq(s);
}

static bool n0120_flash_is_write_protected(const N0120FlashState *s, uint32_t offset)
{
    uint32_t sector = offset / FLASH_SECTOR_SIZE;
    return sector < 8 && (s->wpsn_cur & (1U << sector)) == 0;
}

static void n0120_flash_apply_boot_address(N0120FlashState *s)
{
    if (s->armv7m) {
        uint32_t addr = n0120_flash_boot_address(s);
        s->armv7m->init_svtor = addr;
        s->armv7m->init_nsvtor = addr;
        if (s->armv7m->cpu && object_property_find(OBJECT(s->armv7m->cpu), "init-nsvtor")) {
            object_property_set_uint(OBJECT(s->armv7m->cpu), "init-nsvtor", addr, &error_abort);
        }
    }
}

static void n0120_flash_reset_option_bytes(N0120FlashState *s)
{
    s->optsr_cur = s->optsr_prg = 0x0006AAF0U;
    s->prar_cur  = s->prar_prg  = 0x000000FFU;
    s->scar_cur  = s->scar_prg  = 0x000000FFU;
    s->wpsn_cur  = s->wpsn_prg  = 0xFFU;
    s->boot_cur  = s->boot_prg  = 0x1FF00800U;
    s->optsr2_cur = s->optsr2_prg = 0;
}

static void n0120_flash_save_options(N0120FlashState *s)
{
    uint32_t vals[7];
    FILE *f;

    if (!s->options_path) {
        return;
    }
    vals[0] = FLASH_OPT_MAGIC;
    vals[1] = s->optsr_cur;
    vals[2] = s->prar_cur;
    vals[3] = s->scar_cur;
    vals[4] = s->wpsn_cur;
    vals[5] = s->boot_cur;
    vals[6] = s->optsr2_cur;

    f = fopen(s->options_path, "wb");
    if (!f) {
        qemu_log_mask(LOG_GUEST_ERROR, "n0120-flash: could not write %s\n", s->options_path);
        return;
    }
    fwrite(vals, sizeof(uint32_t), 7, f);
    fclose(f);
}

static bool n0120_flash_load_options(N0120FlashState *s)
{
    uint32_t vals[7];
    FILE *f;
    size_t n;

    if (!s->options_path) {
        return false;
    }
    f = fopen(s->options_path, "rb");
    if (!f) {
        return false;
    }
    n = fread(vals, sizeof(uint32_t), 7, f);
    fclose(f);
    if (n != 7 || vals[0] != FLASH_OPT_MAGIC) {
        return false;
    }
    s->optsr_cur = s->optsr_prg = vals[1];
    s->prar_cur  = s->prar_prg  = vals[2];
    s->scar_cur  = s->scar_prg  = vals[3];
    s->wpsn_cur  = s->wpsn_prg  = vals[4];
    s->boot_cur  = s->boot_prg  = vals[5];
    s->optsr2_cur = s->optsr2_prg = vals[6];
    return true;
}

static void n0120_flash_commit(N0120FlashState *s, uint32_t offset, uint32_t length)
{
    uint32_t clamped;
    FILE *f;

    if (offset >= N0120_INTFLASH_SIZE || length == 0) {
        return;
    }
    clamped = MIN(length, (uint32_t)(N0120_INTFLASH_SIZE - offset));
    memcpy(s->flash_buf + offset, s->committed + offset, clamped);
    memory_region_set_dirty(&s->flash_mr, offset, clamped);
    if (current_cpu) {
        tb_invalidate_phys_range(current_cpu,
                                 N0120_INTFLASH_BASE + offset,
                                 N0120_INTFLASH_BASE + offset + clamped - 1);
    }

    if (!s->backing_path) {
        return;
    }
    f = fopen(s->backing_path, "r+b");
    if (!f) {
        f = fopen(s->backing_path, "wb");
        if (!f) {
            qemu_log_mask(LOG_GUEST_ERROR, "n0120-flash: could not write %s\n", s->backing_path);
            return;
        }
        fwrite(s->committed, 1, N0120_INTFLASH_SIZE, f);
        fflush(f);
        fclose(f);
        return;
    }
    if (fseek(f, (long)offset, SEEK_SET) == 0) {
        fwrite(s->committed + offset, 1, clamped, f);
        fflush(f);
    }
    fclose(f);
}

static void n0120_flash_erase(N0120FlashState *s, uint32_t offset, uint32_t length)
{
    uint32_t clamped;

    if (offset >= N0120_INTFLASH_SIZE || length == 0) {
        return;
    }
    clamped = MIN(length, (uint32_t)(N0120_INTFLASH_SIZE - offset));
    memset(s->committed + offset, 0xFF, clamped);
    n0120_flash_commit(s, offset, clamped);
}

static void n0120_flash_start_next(N0120FlashState *s)
{
    uint64_t base_us;
    uint64_t delay_us;

    if (s->q_count == 0) {
        s->has_current = false;
        return;
    }
    s->current = s->queue[s->q_head];
    s->q_head = (s->q_head + 1) % FLASH_QUEUE_CAP;
    s->q_count--;
    s->has_current = true;

    switch (s->current.kind) {
    case FLASH_OP_PROGRAM:
        base_us = 20ULL;
        break;
    case FLASH_OP_SECTOR_ERASE:
        base_us = 500000ULL;
        break;
    case FLASH_OP_BANK_ERASE:
        base_us = 2000000ULL;
        break;
    case FLASH_OP_OPTIONS:
    default:
        base_us = 5000ULL;
        break;
    }
    delay_us = n0120_flash_scale_us(base_us, s->flash_time_pct);
    timer_mod(s->timer, qemu_clock_get_us(QEMU_CLOCK_VIRTUAL) + (int64_t)delay_us);
}

static void n0120_flash_enqueue(N0120FlashState *s, const N0120FlashOp *op)
{
    uint32_t idx;

    if (s->q_count >= FLASH_QUEUE_CAP) {
        qemu_log_mask(LOG_GUEST_ERROR, "n0120-flash: operation queue overflow\n");
        n0120_flash_set_error(s, FLASH_SR_PGSERR);
        return;
    }
    idx = (s->q_head + s->q_count) % FLASH_QUEUE_CAP;
    s->queue[idx] = *op;
    s->q_count++;
    if (!s->has_current) {
        n0120_flash_start_next(s);
    }
}

static void n0120_flash_apply_option_bytes(N0120FlashState *s)
{
    uint32_t old_rdp = (s->optsr_cur >> 8) & 0xFFU;
    uint32_t new_rdp = (s->optsr_prg >> 8) & 0xFFU;

    if (old_rdp == FLASH_RDP_LEVEL2 && new_rdp != FLASH_RDP_LEVEL2) {
        qemu_log_mask(LOG_GUEST_ERROR, "n0120-flash: RDP level 2 is permanent (OPTCHANGEERR)\n");
        s->opt_change_error = true;
        return;
    }
    if (old_rdp != FLASH_RDP_LEVEL0 && old_rdp != FLASH_RDP_LEVEL2 && new_rdp == FLASH_RDP_LEVEL0) {
        qemu_log_mask(LOG_UNIMP, "n0120-flash: RDP regression L1->L0: mass erase\n");
        n0120_flash_erase(s, 0, N0120_INTFLASH_SIZE);
    }
    s->optsr_cur = s->optsr_prg & ~(1U | FLASH_OPT_CHANGE_ERR);
    s->prar_cur = s->prar_prg;
    s->scar_cur = s->scar_prg;
    s->wpsn_cur = s->wpsn_prg;
    s->boot_cur = s->boot_prg;
    s->optsr2_cur = s->optsr2_prg;
    n0120_flash_save_options(s);
    n0120_flash_apply_boot_address(s);
}

static void n0120_flash_execute_op(N0120FlashState *s, const N0120FlashOp *op)
{
    switch (op->kind) {
    case FLASH_OP_PROGRAM: {
        uint32_t i;
        if (op->offset + FLASH_WORD_SIZE > N0120_INTFLASH_SIZE) {
            s->sr |= FLASH_SR_PGSERR;
            break;
        }
        for (i = 0; i < FLASH_WORD_SIZE; i++) {
            s->committed[op->offset + i] &= op->data[i];
        }
        n0120_flash_commit(s, op->offset, FLASH_WORD_SIZE);
        s->sr |= FLASH_SR_EOP;
        break;
    }
    case FLASH_OP_SECTOR_ERASE: {
        uint32_t erase_len;
        if (op->offset >= N0120_INTFLASH_SIZE) {
            s->sr |= FLASH_SR_PGSERR;
            break;
        }
        if (n0120_flash_is_write_protected(s, op->offset)) {
            s->sr |= FLASH_SR_WRPERR;
            break;
        }
        erase_len = MIN(FLASH_SECTOR_SIZE, (uint32_t)(N0120_INTFLASH_SIZE - op->offset));
        n0120_flash_erase(s, op->offset, erase_len);
        s->sr |= FLASH_SR_EOP;
        break;
    }
    case FLASH_OP_BANK_ERASE:
        if ((s->wpsn_cur & FLASH_SECTOR_MASK) != FLASH_SECTOR_MASK) {
            s->sr |= FLASH_SR_WRPERR;
            break;
        }
        n0120_flash_erase(s, 0, N0120_INTFLASH_SIZE);
        s->sr |= FLASH_SR_EOP;
        break;
    case FLASH_OP_OPTIONS:
        n0120_flash_apply_option_bytes(s);
        s->opt_busy = false;
        break;
    }
}

static void n0120_flash_timer_cb(void *opaque)
{
    N0120FlashState *s = opaque;

    if (s->has_current) {
        N0120FlashOp op = s->current;
        s->has_current = false;
        n0120_flash_execute_op(s, &op);
    }
    n0120_flash_start_next(s);
    n0120_flash_update_irq(s);
}

static void n0120_flash_queue_buffer(N0120FlashState *s)
{
    N0120FlashOp op = {
        .kind = FLASH_OP_PROGRAM,
        .offset = (uint32_t)s->buffer_word,
    };
    uint32_t i;

    for (i = 0; i < FLASH_WORD_SIZE; i++) {
        op.data[i] = (s->buffer_mask & (1U << i)) ? s->buffer_data[i] : 0xFFU;
    }
    n0120_flash_enqueue(s, &op);
    n0120_flash_clear_buffer(s);
}

static uint32_t n0120_flash_read_cr(const N0120FlashState *s)
{
    return (s->cr & ~1U) | (s->locked ? 1U : 0U);
}

static uint32_t n0120_flash_read_sr(const N0120FlashState *s)
{
    uint32_t v = s->sr & FLASH_SR_ERR_EOP_MASK;
    if (s->has_current) {
        v |= FLASH_SR_BSY;
    }
    if (s->has_current || s->q_count > 0) {
        v |= FLASH_SR_QW;
    }
    if (s->buffer_word >= 0) {
        v |= FLASH_SR_WBNE;
    }
    return v;
}

static void n0120_flash_write_cr(N0120FlashState *s, uint32_t value)
{
    bool old_pg, pg;

    if (s->locked) {
        return;
    }
    old_pg = (s->cr & FLASH_CR_PG) != 0;
    s->cr = value & FLASH_CR_WRITABLE_MASK;
    pg = (s->cr & FLASH_CR_PG) != 0;

    if (old_pg && !pg && s->buffer_word >= 0) {
        n0120_flash_clear_buffer(s);
        n0120_flash_set_error(s, FLASH_SR_PGSERR);
    }
    if (value & FLASH_CR_FW) {
        if (s->buffer_word >= 0) {
            n0120_flash_queue_buffer(s);
        }
    }
    if (value & FLASH_CR_START) {
        if (s->cr & FLASH_CR_BER) {
            N0120FlashOp op = { .kind = FLASH_OP_BANK_ERASE };
            n0120_flash_enqueue(s, &op);
        } else if (s->cr & FLASH_CR_SER) {
            uint32_t sector = (s->cr >> 8) & 0x7U;
            uint32_t sector_offset = sector * FLASH_SECTOR_SIZE;
            if (sector_offset >= N0120_INTFLASH_SIZE) {
                n0120_flash_set_error(s, FLASH_SR_PGSERR);
            } else {
                N0120FlashOp op = {
                    .kind = FLASH_OP_SECTOR_ERASE,
                    .offset = sector_offset,
                };
                n0120_flash_enqueue(s, &op);
            }
        } else {
            n0120_flash_set_error(s, FLASH_SR_PGSERR);
        }
    }
    if (value & 1U) {
        s->locked = true;
        s->key_stage = 0;
    }
    n0120_flash_sync_romd(s);
    n0120_flash_update_irq(s);
}

static void n0120_flash_consume_key(N0120FlashState *s, uint32_t value)
{
    if (s->key_fault || !s->locked) {
        return;
    }
    if (s->key_stage == 0 && value == FLASH_KEY1) {
        s->key_stage = 1;
        return;
    }
    if (s->key_stage == 1 && value == FLASH_KEY2) {
        s->key_stage = 0;
        s->locked = false;
        n0120_flash_sync_romd(s);
        return;
    }
    s->key_fault = true;
}

static void n0120_flash_consume_optkey(N0120FlashState *s, uint32_t value)
{
    if (s->opt_key_fault || !s->opt_locked) {
        return;
    }
    if (s->opt_key_stage == 0 && value == FLASH_OPTKEY1) {
        s->opt_key_stage = 1;
        return;
    }
    if (s->opt_key_stage == 1 && value == FLASH_OPTKEY2) {
        s->opt_key_stage = 0;
        s->opt_locked = false;
        return;
    }
    s->opt_key_fault = true;
}

static void n0120_flash_write_optcr(N0120FlashState *s, uint32_t value)
{
    if (s->opt_locked) {
        return;
    }
    s->optcr_bits = value & (FLASH_OPTCR_PG_OTP | FLASH_OPTCR_OPTCHANGEERRIE);
    if (value & FLASH_OPTCR_MER) {
        N0120FlashOp op = { .kind = FLASH_OP_BANK_ERASE };
        n0120_flash_enqueue(s, &op);
    }
    if ((value & FLASH_OPTCR_OPTSTART) && !s->opt_busy) {
        N0120FlashOp op = { .kind = FLASH_OP_OPTIONS };
        s->opt_busy = true;
        n0120_flash_enqueue(s, &op);
    }
    if (value & 1U) {
        s->opt_locked = true;
        s->opt_key_stage = 0;
    }
    n0120_flash_update_irq(s);
}

static uint64_t n0120_flash_reg_read(void *opaque, hwaddr offset, unsigned size)
{
    N0120FlashState *s = opaque;

    switch (offset) {
    case FLASH_REG_ACR:        return s->acr;
    case FLASH_REG_KEYR:
    case FLASH_REG_OPTKEYR:
    case FLASH_REG_CCR:
    case FLASH_REG_OPTCCR:     return 0;
    case FLASH_REG_CR:         return n0120_flash_read_cr(s);
    case FLASH_REG_SR:         return n0120_flash_read_sr(s);
    case FLASH_REG_OPTCR:      return (s->opt_locked ? 1U : 0U) | s->optcr_bits;
    case FLASH_REG_OPTSR_CUR:
        return (s->optsr_cur & ~(1U | FLASH_OPT_CHANGE_ERR)) |
               (s->opt_busy ? 1U : 0U) |
               (s->opt_change_error ? FLASH_OPT_CHANGE_ERR : 0U);
    case FLASH_REG_OPTSR_PRG:  return s->optsr_prg;
    case FLASH_REG_PRAR_CUR:   return s->prar_cur;
    case FLASH_REG_PRAR_PRG:   return s->prar_prg;
    case FLASH_REG_SCAR_CUR:   return s->scar_cur;
    case FLASH_REG_SCAR_PRG:   return s->scar_prg;
    case FLASH_REG_WPSN_CUR:   return s->wpsn_cur;
    case FLASH_REG_WPSN_PRG:   return s->wpsn_prg;
    case FLASH_REG_BOOT_CUR:   return s->boot_cur;
    case FLASH_REG_BOOT_PRG:   return s->boot_prg;
    case FLASH_REG_OPTSR2_CUR: return s->optsr2_cur;
    case FLASH_REG_OPTSR2_PRG: return s->optsr2_prg;
    default:                   return 0;
    }
}

static void n0120_flash_reg_write(void *opaque, hwaddr offset, uint64_t val, unsigned size)
{
    N0120FlashState *s = opaque;
    uint32_t value = (uint32_t)val;

    switch (offset) {
    case FLASH_REG_ACR:
        s->acr = value & 0x3FU;
        break;
    case FLASH_REG_KEYR:
        n0120_flash_consume_key(s, value);
        break;
    case FLASH_REG_OPTKEYR:
        n0120_flash_consume_optkey(s, value);
        break;
    case FLASH_REG_CR:
        n0120_flash_write_cr(s, value);
        break;
    case FLASH_REG_CCR:
        s->sr &= ~(value & FLASH_SR_ERR_EOP_MASK);
        n0120_flash_update_irq(s);
        break;
    case FLASH_REG_OPTCR:
        n0120_flash_write_optcr(s, value);
        break;
    case FLASH_REG_OPTCCR:
        if (value & FLASH_OPT_CHANGE_ERR) {
            s->opt_change_error = false;
            n0120_flash_update_irq(s);
        }
        break;
    case FLASH_REG_OPTSR_PRG:
        if (!s->opt_locked) { s->optsr_prg = value; }
        break;
    case FLASH_REG_PRAR_PRG:
        if (!s->opt_locked) { s->prar_prg = value; }
        break;
    case FLASH_REG_SCAR_PRG:
        if (!s->opt_locked) { s->scar_prg = value; }
        break;
    case FLASH_REG_WPSN_PRG:
        if (!s->opt_locked) { s->wpsn_prg = value & 0xFFU; }
        break;
    case FLASH_REG_BOOT_PRG:
        if (!s->opt_locked) { s->boot_prg = value; }
        break;
    case FLASH_REG_OPTSR2_PRG:
        if (!s->opt_locked) { s->optsr2_prg = value; }
        break;
    default:
        break;
    }
}

static const MemoryRegionOps n0120_flash_ops = {
    .read = n0120_flash_reg_read,
    .write = n0120_flash_reg_write,
    .endianness = DEVICE_LITTLE_ENDIAN,
    .valid = {
        .min_access_size = 1,
        .max_access_size = 8,
    },
    .impl = {
        .min_access_size = 4,
        .max_access_size = 4,
    },
};

static uint64_t n0120_intflash_mem_read(void *opaque, hwaddr addr, unsigned size)
{
    N0120FlashState *s = opaque;
    uint64_t v = 0;
    unsigned i;

    for (i = 0; i < size; i++) {
        if (addr + i < N0120_INTFLASH_SIZE) {
            v |= (uint64_t)s->committed[addr + i] << (8 * i);
        }
    }
    return v;
}

static void n0120_intflash_mem_write(void *opaque, hwaddr addr, uint64_t val, unsigned size)
{
    N0120FlashState *s = opaque;
    uint64_t word;
    unsigned i;

    if (addr >= N0120_INTFLASH_SIZE) {
        return;
    }
    if ((s->cr & FLASH_CR_PG) == 0 || s->locked) {
        n0120_flash_set_error(s, FLASH_SR_PGSERR);
        return;
    }
    if (s->sr & (FLASH_SR_PGSERR | FLASH_SR_WRPERR | FLASH_SR_STRBERR | FLASH_SR_INCERR)) {
        n0120_flash_set_error(s, FLASH_SR_PGSERR);
        return;
    }
    if (n0120_flash_is_write_protected(s, (uint32_t)addr)) {
        n0120_flash_clear_buffer(s);
        n0120_flash_set_error(s, FLASH_SR_WRPERR);
        return;
    }

    word = addr & ~((uint64_t)FLASH_WORD_SIZE - 1ULL);
    if (word + FLASH_WORD_SIZE > N0120_INTFLASH_SIZE) {
        n0120_flash_clear_buffer(s);
        n0120_flash_set_error(s, FLASH_SR_INCERR);
        return;
    }
    if (s->buffer_word >= 0 && s->buffer_word != (int64_t)word) {
        n0120_flash_clear_buffer(s);
        n0120_flash_set_error(s, FLASH_SR_INCERR);
        return;
    }

    s->buffer_word = (int64_t)word;
    for (i = 0; i < size; i++) {
        uint32_t idx;
        if (addr + i >= N0120_INTFLASH_SIZE) {
            n0120_flash_clear_buffer(s);
            n0120_flash_set_error(s, FLASH_SR_INCERR);
            return;
        }
        idx = (uint32_t)(addr - word) + i;
        if (idx >= FLASH_WORD_SIZE) {
            n0120_flash_clear_buffer(s);
            n0120_flash_set_error(s, FLASH_SR_INCERR);
            return;
        }
        if (s->buffer_mask & (1U << idx)) {
            n0120_flash_clear_buffer(s);
            n0120_flash_set_error(s, FLASH_SR_STRBERR);
            return;
        }
        s->buffer_data[idx] = (uint8_t)(val >> (8 * i));
        s->buffer_mask |= (1U << idx);
    }

    if (s->buffer_mask == 0xFFFFFFFFU) {
        n0120_flash_queue_buffer(s);
    }
}

static const MemoryRegionOps n0120_intflash_mem_ops = {
    .read = n0120_intflash_mem_read,
    .write = n0120_intflash_mem_write,
    .endianness = DEVICE_LITTLE_ENDIAN,
    .valid = {
        .min_access_size = 1,
        .max_access_size = 8,
    },
    .impl = {
        .min_access_size = 1,
        .max_access_size = 8,
    },
};

void n0120_flash_set_armv7m(N0120FlashState *s, ARMv7MState *armv7m)
{
    s->armv7m = armv7m;
    n0120_flash_apply_boot_address(s);
}

uint32_t n0120_flash_boot_address(N0120FlashState *s)
{
    return (s->boot_cur & 0xFFFFU) << 16;
}

static void n0120_flash_reset(DeviceState *dev)
{
    N0120FlashState *s = N0120_FLASH(dev);

    s->locked = true;
    s->key_stage = 0;
    s->key_fault = false;
    s->opt_locked = true;
    s->opt_key_stage = 0;
    s->opt_key_fault = false;
    s->cr = 0x30U; /* PSIZE = 3 */
    s->sr = 0;
    s->acr = 0x37U;
    s->optcr_bits = 0;
    s->opt_busy = false;
    s->opt_change_error = false;
    n0120_flash_clear_buffer(s);
    s->q_head = 0;
    s->q_count = 0;
    s->has_current = false;
    if (s->timer) {
        timer_del(s->timer);
    }
    n0120_flash_sync_romd(s);
    n0120_flash_apply_boot_address(s);
    n0120_flash_update_irq(s);
}

static void n0120_flash_realize(DeviceState *dev, Error **errp)
{
    N0120FlashState *s = N0120_FLASH(dev);
    SysBusDevice *sbd = SYS_BUS_DEVICE(dev);

    memory_region_init_io(&s->iomem, OBJECT(s), &n0120_flash_ops, s,
                          TYPE_N0120_FLASH, 0x100);
    sysbus_init_mmio(sbd, &s->iomem);

    memory_region_init_rom_device(&s->flash_mr, OBJECT(s), &n0120_intflash_mem_ops, s,
                                  "n0120.intflash", N0120_INTFLASH_SIZE, &error_fatal);
    sysbus_init_mmio(sbd, &s->flash_mr);
    sysbus_init_irq(sbd, &s->irq);

    s->flash_buf = memory_region_get_ram_ptr(&s->flash_mr);
    s->committed = g_malloc(N0120_INTFLASH_SIZE);
    memset(s->committed, 0xFF, N0120_INTFLASH_SIZE);

    n0120_flash_reset_option_bytes(s);

    if (s->state_dir && s->state_dir[0]) {
        FILE *f;

        g_mkdir_with_parents(s->state_dir, 0755);
        s->backing_path = g_build_filename(s->state_dir, "intflash.bin", NULL);
        s->options_path = g_build_filename(s->state_dir, "intflash.opt", NULL);

        f = fopen(s->backing_path, "rb");
        if (f) {
            size_t n = fread(s->committed, 1, N0120_INTFLASH_SIZE, f);
            fclose(f);
            if (n < N0120_INTFLASH_SIZE) {
                memset(s->committed + n, 0xFF, N0120_INTFLASH_SIZE - n);
            }
        } else {
            f = fopen(s->backing_path, "wb");
            if (f) {
                fwrite(s->committed, 1, N0120_INTFLASH_SIZE, f);
                fclose(f);
            }
        }

        if (!n0120_flash_load_options(s)) {
            n0120_flash_save_options(s);
        }
    }

    memcpy(s->flash_buf, s->committed, N0120_INTFLASH_SIZE);
    s->timer = timer_new_us(QEMU_CLOCK_VIRTUAL, n0120_flash_timer_cb, s);
    s->romd_mode = true;
    memory_region_rom_device_set_romd(&s->flash_mr, true);
}

static void n0120_flash_finalize(Object *obj)
{
    N0120FlashState *s = N0120_FLASH(obj);

    if (s->timer) {
        timer_free(s->timer);
        s->timer = NULL;
    }
    g_free(s->committed);
    g_free(s->backing_path);
    g_free(s->options_path);
}

static const Property n0120_flash_properties[] = {
    DEFINE_PROP_STRING("state-dir", N0120FlashState, state_dir),
    DEFINE_PROP_UINT32("flash-time-pct", N0120FlashState, flash_time_pct, 10),
};

static void n0120_flash_class_init(ObjectClass *klass, const void *data)
{
    DeviceClass *dc = DEVICE_CLASS(klass);

    dc->realize = n0120_flash_realize;
    device_class_set_legacy_reset(dc, n0120_flash_reset);
    device_class_set_props(dc, n0120_flash_properties);
}

static const TypeInfo n0120_flash_info = {
    .name          = TYPE_N0120_FLASH,
    .parent        = TYPE_SYS_BUS_DEVICE,
    .instance_size = sizeof(N0120FlashState),
    .instance_finalize = n0120_flash_finalize,
    .class_init    = n0120_flash_class_init,
};


/* ========================================================================= */
/* 2. STM32H730 OCTOSPI1 + External NOR Flash (TYPE_N0120_OCTOSPI)           */
/* ========================================================================= */

#define N0120_OCTOSPI(obj) \
    OBJECT_CHECK(N0120OctoSpiState, (obj), TYPE_N0120_OCTOSPI)

#define OSPI_REG_SIZE           0x400U
#define OSPI_NUM_REGS           (OSPI_REG_SIZE / 4U)

#define OSPI_REG_CR             0x000
#define OSPI_REG_DCR1           0x008
#define OSPI_REG_SR             0x020
#define OSPI_REG_FCR            0x024
#define OSPI_REG_DLR            0x040
#define OSPI_REG_AR             0x048
#define OSPI_REG_DR             0x050
#define OSPI_REG_PSMKR          0x080
#define OSPI_REG_PSMAR          0x088
#define OSPI_REG_CCR            0x100
#define OSPI_REG_TCR            0x108
#define OSPI_REG_IR             0x110

#define OSPI_SR_TEF             (1U << 0)
#define OSPI_SR_TCF             (1U << 1)
#define OSPI_SR_FTF             (1U << 2)
#define OSPI_SR_SMF             (1U << 3)
#define OSPI_SR_TOF             (1U << 4)
#define OSPI_SR_BUSY            (1U << 5)

#define NOR_WEL                 0x02U

struct N0120OctoSpiState {
    SysBusDevice parent_obj;

    MemoryRegion iomem;
    MemoryRegion flash_mr;
    qemu_irq irq;

    /* Properties */
    char *state_dir;
    uint32_t flash_time_pct;
    uint32_t jedec_id;

    /* Backing memory & file */
    uint8_t *flash_buf;
    char *backing_path;
    FILE *backing;

    /* Controller registers */
    uint32_t regs[OSPI_NUM_REGS];
    uint32_t sr;

    bool ir_written;
    bool ar_written;
    bool polling;
    uint8_t write_cmd;
    uint32_t write_addr;
    uint8_t poll_cmd;
    uint32_t poll_addr;

    /* Read FIFO */
    uint8_t *fifo;
    uint32_t fifo_cap;
    uint32_t fifo_head;
    uint32_t fifo_count;

    /* Write buffer */
    uint8_t *write_buf;
    uint32_t write_cap;
    uint32_t write_len;

    /* NOR flash chip state */
    QEMUTimer *poll_timer;
    int64_t busy_until_us;
    uint8_t status1;
    uint8_t status2;
    uint8_t status3;
    bool volatile_wel;
    bool reset_enabled;
};

static inline uint32_t ospi_reg(const N0120OctoSpiState *s, uint32_t offset)
{
    return (offset >> 2) < OSPI_NUM_REGS ? s->regs[offset >> 2] : 0;
}

static inline int ospi_fmode(const N0120OctoSpiState *s)
{
    return (int)((ospi_reg(s, OSPI_REG_CR) >> 28) & 3U);
}

static inline int ospi_admode(const N0120OctoSpiState *s)
{
    return (int)((ospi_reg(s, OSPI_REG_CCR) >> 8) & 7U);
}

static inline int ospi_dmode(const N0120OctoSpiState *s)
{
    return (int)((ospi_reg(s, OSPI_REG_CCR) >> 24) & 7U);
}

static inline uint64_t ospi_data_length(const N0120OctoSpiState *s)
{
    return (uint64_t)ospi_reg(s, OSPI_REG_DLR) + 1ULL;
}

static inline bool ospi_is_ftf_set(const N0120OctoSpiState *s)
{
    int fmode = ospi_fmode(s);
    return (fmode == 1 && s->fifo_count > 0) ||
           (fmode == 0 && (uint64_t)s->write_len < ospi_data_length(s));
}

static void ospi_update_irq(N0120OctoSpiState *s)
{
    uint32_t cr = ospi_reg(s, OSPI_REG_CR);
    bool irq = ((s->sr & OSPI_SR_TEF) && (cr & (1U << 16))) ||
               ((s->sr & OSPI_SR_TCF) && (cr & (1U << 17))) ||
               (ospi_is_ftf_set(s) && (cr & (1U << 18))) ||
               ((s->sr & OSPI_SR_SMF) && (cr & (1U << 19))) ||
               ((s->sr & OSPI_SR_TOF) && (cr & (1U << 20)));
    qemu_set_irq(s->irq, irq ? 1 : 0);
}

static void ospi_complete(N0120OctoSpiState *s)
{
    s->sr |= OSPI_SR_TCF;
    ospi_update_irq(s);
}

static bool ospi_chip_is_busy(const N0120OctoSpiState *s)
{
    return qemu_clock_get_us(QEMU_CLOCK_VIRTUAL) < s->busy_until_us;
}

static void ospi_chip_set_busy(N0120OctoSpiState *s, double ms)
{
    int64_t us = (int64_t)llround(ms * 1000.0 * (double)s->flash_time_pct / 100.0);
    if (us < 1) {
        us = 1;
    }
    s->busy_until_us = qemu_clock_get_us(QEMU_CLOCK_VIRTUAL) + us;
}

static void ospi_persist(N0120OctoSpiState *s, uint32_t start, uint32_t length)
{
    uint32_t wrapped_start;
    uint32_t clamped_len;

    if (length == 0) {
        return;
    }
    wrapped_start = start % N0120_EXTFLASH_SIZE;
    clamped_len = MIN(length, N0120_EXTFLASH_SIZE - wrapped_start);
    if (clamped_len == 0) {
        return;
    }
    memory_region_set_dirty(&s->flash_mr, wrapped_start, clamped_len);
    if (current_cpu) {
        tb_invalidate_phys_range(current_cpu,
                                 N0120_EXTFLASH_BASE + wrapped_start,
                                 N0120_EXTFLASH_BASE + wrapped_start + clamped_len - 1);
    }
    if (!s->backing) {
        return;
    }
    if (fseek(s->backing, (long)wrapped_start, SEEK_SET) == 0) {
        fwrite(s->flash_buf + wrapped_start, 1, clamped_len, s->backing);
        fflush(s->backing);
    }
}

static bool ospi_require_wel(N0120OctoSpiState *s, bool allow_volatile)
{
    if ((s->status1 & NOR_WEL) == 0 && !(allow_volatile && s->volatile_wel)) {
        return false;
    }
    if (ospi_chip_is_busy(s)) {
        return false;
    }
    s->status1 &= (uint8_t)~NOR_WEL;
    s->volatile_wel = false;
    return true;
}

static void ospi_chip_erase(N0120OctoSpiState *s, uint32_t addr, uint32_t length, double ms)
{
    uint32_t actual_len, start;

    if (!ospi_require_wel(s, false) || length == 0) {
        return;
    }
    actual_len = MIN(length, (uint32_t)N0120_EXTFLASH_SIZE);
    start = (addr & ~(actual_len - 1U)) % N0120_EXTFLASH_SIZE;
    if (start + actual_len > N0120_EXTFLASH_SIZE) {
        actual_len = N0120_EXTFLASH_SIZE - start;
    }
    memset(s->flash_buf + start, 0xFF, actual_len);
    ospi_persist(s, start, actual_len);
    ospi_chip_set_busy(s, ms);
}

static void ospi_fill_bytes(uint8_t *dst, uint32_t dst_len, const uint8_t *src,
                            uint32_t src_len, bool repeat)
{
    uint32_t i;

    for (i = 0; i < dst_len; i++) {
        if (src_len == 0) {
            dst[i] = 0xFF;
        } else if (repeat) {
            dst[i] = src[i % src_len];
        } else {
            dst[i] = i < src_len ? src[i] : 0xFF;
        }
    }
}

static void ospi_execute(N0120OctoSpiState *s, uint8_t cmd, uint32_t addr,
                         const uint8_t *data, uint32_t data_len,
                         uint8_t *out, uint32_t read_len)
{
    uint32_t i;

    switch (cmd) {
    case 0x9F: { /* RDID */
        uint8_t id[3] = {
            (uint8_t)(s->jedec_id >> 16),
            (uint8_t)(s->jedec_id >> 8),
            (uint8_t)s->jedec_id,
        };
        if (out && read_len > 0) {
            ospi_fill_bytes(out, read_len, id, 3, false);
        }
        break;
    }
    case 0x05: { /* RDSR1 */
        uint8_t sr1 = (uint8_t)((s->status1 & ~1U) | (ospi_chip_is_busy(s) ? 1U : 0U));
        if (out && read_len > 0) {
            ospi_fill_bytes(out, read_len, &sr1, 1, true);
        }
        break;
    }
    case 0x35: /* RDSR2 */
        if (out && read_len > 0) {
            ospi_fill_bytes(out, read_len, &s->status2, 1, true);
        }
        break;
    case 0x15: /* RDSR3 */
        if (out && read_len > 0) {
            ospi_fill_bytes(out, read_len, &s->status3, 1, true);
        }
        break;
    case 0x06: /* WREN */
        s->status1 |= NOR_WEL;
        break;
    case 0x04: /* WRDI */
        s->status1 &= (uint8_t)~NOR_WEL;
        s->volatile_wel = false;
        break;
    case 0x50: /* Volatile SR Write Enable */
        s->volatile_wel = true;
        break;
    case 0x66: /* Enable Reset */
        s->reset_enabled = true;
        break;
    case 0x99: /* Reset */
        if (s->reset_enabled) {
            s->status1 = 0;
            s->volatile_wel = false;
            s->busy_until_us = 0;
        }
        s->reset_enabled = false;
        break;
    case 0xAB: { /* Release Power-Down / Device ID */
        uint8_t id = 0x16;
        if (out && read_len > 0) {
            ospi_fill_bytes(out, read_len, &id, 1, true);
        }
        break;
    }
    case 0xB9: /* Deep Power-Down */
        break;
    case 0x01: /* WRSR1 (and optional SR2) */
        if (ospi_require_wel(s, true) && data && data_len > 0) {
            s->status1 = data[0] & 0xFCU;
            if (data_len > 1) {
                s->status2 = data[1];
            }
            ospi_chip_set_busy(s, 1.0);
        }
        break;
    case 0x31: /* WRSR2 */
        if (ospi_require_wel(s, true) && data && data_len > 0) {
            s->status2 = data[0];
            ospi_chip_set_busy(s, 1.0);
        }
        break;
    case 0x11: /* WRSR3 */
        if (ospi_require_wel(s, true) && data && data_len > 0) {
            s->status3 = data[0];
            ospi_chip_set_busy(s, 1.0);
        }
        break;
    case 0x03: case 0x0B: case 0x3B: case 0x6B: case 0xBB:
    case 0xEB: case 0xE7: case 0x0C: case 0xEC:
        if (out && read_len > 0) {
            for (i = 0; i < read_len; i++) {
                out[i] = s->flash_buf[(addr + i) % N0120_EXTFLASH_SIZE];
            }
        }
        break;
    case 0x02: case 0x32: case 0x12: case 0x34: /* Page program */
        if (ospi_require_wel(s, false) && data && data_len > 0) {
            uint32_t page = addr & ~0xFFU;
            for (i = 0; i < data_len; i++) {
                uint32_t a = (page + ((addr + i) & 0xFFU)) % N0120_EXTFLASH_SIZE;
                s->flash_buf[a] &= data[i];
            }
            ospi_persist(s, page, 256);
            ospi_chip_set_busy(s, 0.4);
        }
        break;
    case 0x20:
        ospi_chip_erase(s, addr, 0x1000U, 45.0);
        break;
    case 0x52:
        ospi_chip_erase(s, addr, 0x8000U, 120.0);
        break;
    case 0xD8: case 0xDC:
        ospi_chip_erase(s, addr, 0x10000U, 150.0);
        break;
    case 0x60: case 0xC7:
        ospi_chip_erase(s, 0, N0120_EXTFLASH_SIZE, 3000.0);
        break;
    case 0x75: case 0x7A: case 0x38: case 0xFF:
        break;
    default:
        qemu_log_mask(LOG_UNIMP, "n0120-octospi: unmodelled flash cmd 0x%02x (addr 0x%x)\n",
                      cmd, addr);
        if (out && read_len > 0) {
            memset(out, 0xFF, read_len);
        }
        break;
    }
}

static void ospi_evaluate_polling(N0120OctoSpiState *s)
{
    uint32_t len = (uint32_t)MIN(4ULL, MAX(1ULL, ospi_data_length(s)));
    uint8_t bytes[4] = { 0 };
    uint32_t value = 0, mask, match;
    uint32_t cr = ospi_reg(s, OSPI_REG_CR);
    bool or_mode, hit;
    uint32_t i;

    ospi_execute(s, s->poll_cmd, s->poll_addr, NULL, 0, bytes, len);
    for (i = 0; i < len; i++) {
        value |= (uint32_t)bytes[i] << (8 * i);
    }

    mask = ospi_reg(s, OSPI_REG_PSMKR);
    match = ospi_reg(s, OSPI_REG_PSMAR);
    or_mode = (cr & (1U << 23)) != 0; /* PMM */
    hit = or_mode ? (((~(value ^ match)) & mask) != 0)
                  : ((value & mask) == (match & mask));

    if (hit) {
        s->sr |= OSPI_SR_SMF;
        s->regs[OSPI_REG_DR >> 2] = value;
        if (cr & (1U << 22)) { /* APMS: stop on match */
            s->polling = false;
            s->sr |= OSPI_SR_TCF;
        }
        ospi_update_irq(s);
    } else if (ospi_chip_is_busy(s)) {
        timer_mod(s->poll_timer, s->busy_until_us);
    }
}

static void ospi_poll_timer_cb(void *opaque)
{
    N0120OctoSpiState *s = opaque;

    if (s->polling) {
        ospi_evaluate_polling(s);
    }
}

static void ospi_ensure_fifo_cap(N0120OctoSpiState *s, uint32_t need)
{
    if (need > s->fifo_cap) {
        s->fifo_cap = need;
        s->fifo = g_realloc(s->fifo, s->fifo_cap);
    }
}

static void ospi_ensure_write_cap(N0120OctoSpiState *s, uint32_t need)
{
    if (need > s->write_cap) {
        s->write_cap = MAX(need, 256U);
        s->write_buf = g_realloc(s->write_buf, s->write_cap);
    }
}

static void ospi_start_operation(N0120OctoSpiState *s)
{
    uint8_t cmd = (uint8_t)(ospi_reg(s, OSPI_REG_IR) & 0xFFU);
    uint32_t addr = ospi_reg(s, OSPI_REG_AR);
    int fmode = ospi_fmode(s);
    int dmode = ospi_dmode(s);

    s->ir_written = false;
    s->ar_written = false;

    switch (fmode) {
    case 0: /* Indirect write */
        if (dmode == 0) {
            ospi_execute(s, cmd, addr, NULL, 0, NULL, 0);
            ospi_complete(s);
        } else {
            s->write_len = 0;
            s->write_cmd = cmd;
            s->write_addr = addr;
        }
        break;
    case 1: { /* Indirect read */
        uint32_t read_len = 0;
        s->fifo_head = 0;
        s->fifo_count = 0;
        if (dmode != 0) {
            uint64_t dl = ospi_data_length(s);
            read_len = (uint32_t)MIN(dl, (uint64_t)N0120_EXTFLASH_SIZE);
        }
        if (read_len > 0) {
            ospi_ensure_fifo_cap(s, read_len);
            ospi_execute(s, cmd, addr, NULL, 0, s->fifo, read_len);
            s->fifo_count = read_len;
            ospi_update_irq(s);
        } else {
            ospi_complete(s);
        }
        break;
    }
    case 2: /* Automatic status polling */
        s->poll_cmd = cmd;
        s->poll_addr = addr;
        s->polling = true;
        ospi_evaluate_polling(s);
        break;
    default:
        break;
    }
}

static void ospi_push_data(N0120OctoSpiState *s, uint32_t value, unsigned width)
{
    uint64_t target_len;
    unsigned i;

    if (ospi_fmode(s) != 0) {
        return;
    }
    target_len = ospi_data_length(s);
    ospi_ensure_write_cap(s, (uint32_t)MIN(target_len, (uint64_t)N0120_EXTFLASH_SIZE));

    for (i = 0; i < width && (uint64_t)s->write_len < target_len; i++) {
        if (s->write_len < s->write_cap) {
            s->write_buf[s->write_len] = (uint8_t)(value >> (8 * i));
        }
        s->write_len++;
    }

    if ((uint64_t)s->write_len >= target_len) {
        ospi_execute(s, s->write_cmd, s->write_addr, s->write_buf,
                     MIN(s->write_len, s->write_cap), NULL, 0);
        s->write_len = 0;
        ospi_complete(s);
    }
}

static uint32_t ospi_pop_data(N0120OctoSpiState *s, unsigned width)
{
    uint32_t v = 0;
    unsigned i;

    if (ospi_fmode(s) == 2) {
        return ospi_reg(s, OSPI_REG_DR);
    }
    for (i = 0; i < width && s->fifo_count > 0; i++) {
        v |= (uint32_t)s->fifo[s->fifo_head++] << (8 * i);
        s->fifo_count--;
    }
    if (ospi_fmode(s) == 1) {
        if (s->fifo_count == 0) {
            ospi_complete(s);
        } else {
            ospi_update_irq(s);
        }
    }
    return v;
}

static uint32_t ospi_read_sr(N0120OctoSpiState *s)
{
    uint32_t v;
    bool busy;

    if (s->polling) {
        ospi_evaluate_polling(s);
    }
    v = s->sr;
    busy = s->polling ||
           (ospi_fmode(s) == 1 && s->fifo_count > 0) ||
           (ospi_fmode(s) == 0 && s->write_len > 0);
    if (busy) {
        v |= OSPI_SR_BUSY;
    }
    if (ospi_is_ftf_set(s)) {
        v |= OSPI_SR_FTF;
    }
    v |= MIN(s->fifo_count, 32U) << 8;
    return v;
}

static uint32_t ospi_read_reg32(N0120OctoSpiState *s, uint32_t offset)
{
    if (offset == OSPI_REG_SR) {
        return ospi_read_sr(s);
    }
    if (offset == OSPI_REG_FCR) {
        return 0;
    }
    return ospi_reg(s, offset);
}

static void ospi_write_reg32(N0120OctoSpiState *s, uint32_t offset, uint32_t value)
{
    if (offset == OSPI_REG_CR) {
        if (value & 2U) { /* ABORT */
            s->fifo_head = 0;
            s->fifo_count = 0;
            s->write_len = 0;
            s->ir_written = false;
            s->ar_written = false;
            s->polling = false;
            if (s->poll_timer) {
                timer_del(s->poll_timer);
            }
            value &= ~2U;
        }
        s->regs[OSPI_REG_CR >> 2] = value;
        ospi_update_irq(s);
        return;
    }
    if (offset == OSPI_REG_FCR) {
        s->sr &= ~(value & 0x1BU);
        ospi_update_irq(s);
        return;
    }
    if (offset == OSPI_REG_SR) {
        return;
    }

    if ((offset >> 2) < OSPI_NUM_REGS) {
        s->regs[offset >> 2] = value;
    }

    if (offset == OSPI_REG_DLR && ospi_fmode(s) == 0) {
        ospi_update_irq(s);
        return;
    }

    if (offset == OSPI_REG_IR) {
        s->ir_written = true;
        if (ospi_fmode(s) != 3 && (ospi_admode(s) == 0 || s->ar_written)) {
            ospi_start_operation(s);
        }
    } else if (offset == OSPI_REG_AR) {
        s->ar_written = true;
        if (ospi_fmode(s) != 3 && ospi_admode(s) != 0 && s->ir_written) {
            ospi_start_operation(s);
        }
    } else if (offset == OSPI_REG_CCR) {
        if (ospi_fmode(s) != 3 && s->ir_written && (ospi_admode(s) == 0 || s->ar_written)) {
            ospi_start_operation(s);
        }
    }
}

static uint64_t n0120_octospi_reg_read(void *opaque, hwaddr offset, unsigned size)
{
    N0120OctoSpiState *s = opaque;
    uint32_t aligned, shift, regv;

    if (offset == OSPI_REG_DR) {
        return ospi_pop_data(s, size);
    }
    aligned = (uint32_t)(offset & ~3ULL);
    shift = (uint32_t)((offset & 3ULL) * 8U);
    regv = ospi_read_reg32(s, aligned);
    return (regv >> shift) & ((size == 4) ? 0xFFFFFFFFULL : ((1ULL << (size * 8)) - 1ULL));
}

static void n0120_octospi_reg_write(void *opaque, hwaddr offset, uint64_t val, unsigned size)
{
    N0120OctoSpiState *s = opaque;
    uint32_t aligned, shift, mask, cur;

    if (offset == OSPI_REG_DR) {
        ospi_push_data(s, (uint32_t)val, size);
        return;
    }
    if (size == 4 && (offset & 3ULL) == 0) {
        ospi_write_reg32(s, (uint32_t)offset, (uint32_t)val);
        return;
    }
    aligned = (uint32_t)(offset & ~3ULL);
    shift = (uint32_t)((offset & 3ULL) * 8U);
    mask = ((1U << (size * 8)) - 1U) << shift;
    cur = ospi_read_reg32(s, aligned);
    ospi_write_reg32(s, aligned, (cur & ~mask) | (((uint32_t)val << shift) & mask));
}

static const MemoryRegionOps n0120_octospi_ops = {
    .read = n0120_octospi_reg_read,
    .write = n0120_octospi_reg_write,
    .endianness = DEVICE_LITTLE_ENDIAN,
    .valid = {
        .min_access_size = 1,
        .max_access_size = 8,
    },
    .impl = {
        .min_access_size = 1,
        .max_access_size = 4,
    },
};

static uint64_t n0120_extflash_mem_read(void *opaque, hwaddr addr, unsigned size)
{
    N0120OctoSpiState *s = opaque;
    uint64_t v = 0;
    unsigned i;

    for (i = 0; i < size; i++) {
        if (addr + i < N0120_EXTFLASH_SIZE) {
            v |= (uint64_t)s->flash_buf[addr + i] << (8 * i);
        }
    }
    return v;
}

static void n0120_extflash_mem_write(void *opaque, hwaddr addr, uint64_t val, unsigned size)
{
    qemu_log_mask(LOG_GUEST_ERROR,
                  "n0120-octospi: direct write to XIP flash 0x%" HWADDR_PRIx " ignored\n",
                  addr);
}

static const MemoryRegionOps n0120_extflash_mem_ops = {
    .read = n0120_extflash_mem_read,
    .write = n0120_extflash_mem_write,
    .endianness = DEVICE_LITTLE_ENDIAN,
    .valid = {
        .min_access_size = 1,
        .max_access_size = 8,
    },
    .impl = {
        .min_access_size = 1,
        .max_access_size = 8,
    },
};

static void n0120_octospi_reset(DeviceState *dev)
{
    N0120OctoSpiState *s = N0120_OCTOSPI(dev);

    memset(s->regs, 0, sizeof(s->regs));
    s->sr = 0;
    s->fifo_head = 0;
    s->fifo_count = 0;
    s->write_len = 0;
    s->ir_written = false;
    s->ar_written = false;
    s->polling = false;
    s->reset_enabled = false;
    s->volatile_wel = false;
    s->status1 = 0;
    s->status2 = 0x02;
    s->status3 = 0x60;
    s->busy_until_us = 0;
    if (s->poll_timer) {
        timer_del(s->poll_timer);
    }
    ospi_update_irq(s);
}

static void n0120_octospi_realize(DeviceState *dev, Error **errp)
{
    N0120OctoSpiState *s = N0120_OCTOSPI(dev);
    SysBusDevice *sbd = SYS_BUS_DEVICE(dev);

    memory_region_init_io(&s->iomem, OBJECT(s), &n0120_octospi_ops, s,
                          TYPE_N0120_OCTOSPI, OSPI_REG_SIZE);
    sysbus_init_mmio(sbd, &s->iomem);

    memory_region_init_rom_device(&s->flash_mr, OBJECT(s), &n0120_extflash_mem_ops, s,
                                  "n0120.extflash", N0120_EXTFLASH_SIZE, &error_fatal);
    sysbus_init_mmio(sbd, &s->flash_mr);
    sysbus_init_irq(sbd, &s->irq);

    s->flash_buf = memory_region_get_ram_ptr(&s->flash_mr);
    memset(s->flash_buf, 0xFF, N0120_EXTFLASH_SIZE);

    if (s->state_dir && s->state_dir[0]) {
        FILE *f;

        g_mkdir_with_parents(s->state_dir, 0755);
        s->backing_path = g_build_filename(s->state_dir, "extflash.bin", NULL);

        f = fopen(s->backing_path, "rb");
        if (f) {
            size_t n = fread(s->flash_buf, 1, N0120_EXTFLASH_SIZE, f);
            fclose(f);
            if (n < N0120_EXTFLASH_SIZE) {
                memset(s->flash_buf + n, 0xFF, N0120_EXTFLASH_SIZE - n);
            }
        } else {
            f = fopen(s->backing_path, "wb");
            if (f) {
                fwrite(s->flash_buf, 1, N0120_EXTFLASH_SIZE, f);
                fclose(f);
            }
        }
        s->backing = fopen(s->backing_path, "r+b");
    }

    s->poll_timer = timer_new_us(QEMU_CLOCK_VIRTUAL, ospi_poll_timer_cb, s);
    memory_region_rom_device_set_romd(&s->flash_mr, true);
}

static void n0120_octospi_finalize(Object *obj)
{
    N0120OctoSpiState *s = N0120_OCTOSPI(obj);

    if (s->poll_timer) {
        timer_free(s->poll_timer);
        s->poll_timer = NULL;
    }
    if (s->backing) {
        fclose(s->backing);
        s->backing = NULL;
    }
    g_free(s->fifo);
    g_free(s->write_buf);
    g_free(s->backing_path);
}

static const Property n0120_octospi_properties[] = {
    DEFINE_PROP_STRING("state-dir", N0120OctoSpiState, state_dir),
    DEFINE_PROP_UINT32("flash-time-pct", N0120OctoSpiState, flash_time_pct, 10),
    DEFINE_PROP_UINT32("jedec-id", N0120OctoSpiState, jedec_id, 0x1F8917U),
};

static void n0120_octospi_class_init(ObjectClass *klass, const void *data)
{
    DeviceClass *dc = DEVICE_CLASS(klass);

    dc->realize = n0120_octospi_realize;
    device_class_set_legacy_reset(dc, n0120_octospi_reset);
    device_class_set_props(dc, n0120_octospi_properties);
}

static const TypeInfo n0120_octospi_info = {
    .name          = TYPE_N0120_OCTOSPI,
    .parent        = TYPE_SYS_BUS_DEVICE,
    .instance_size = sizeof(N0120OctoSpiState),
    .instance_finalize = n0120_octospi_finalize,
    .class_init    = n0120_octospi_class_init,
};

static void n0120_flash_register_types(void)
{
    type_register_static(&n0120_flash_info);
    type_register_static(&n0120_octospi_info);
}

type_init(n0120_flash_register_types)
