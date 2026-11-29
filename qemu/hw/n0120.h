/*
 * NumWorks N0120 (STM32H730) QEMU emulation - shared definitions.
 *
 * SPDX-License-Identifier: MIT
 */
#ifndef HW_ARM_N0120_H
#define HW_ARM_N0120_H

#include "qemu/osdep.h"
#include "hw/core/qdev.h"
#include "hw/core/sysbus.h"
#include "hw/arm/armv7m.h"
#include "system/memory.h"

#define TYPE_N0120_MACHINE MACHINE_TYPE_NAME("n0120")

#define TYPE_N0120_RCC_PWR      "n0120-rcc-pwr"
#define TYPE_N0120_FLASH        "n0120-flash"
#define TYPE_N0120_OCTOSPI      "n0120-octospi"
#define TYPE_N0120_LCD          "n0120-lcd"
#define TYPE_N0120_GPIO_KBD_ADC "n0120-gpio-kbd-adc"

/* STM32H730 memory map */
#define N0120_ITCM_BASE         0x00000000U
#define N0120_ITCM_SIZE         (64 * 1024)
#define N0120_INTFLASH_BASE     0x08000000U
#define N0120_INTFLASH_SIZE     (1024 * 1024)
#define N0120_SYSROM_BASE       0x1FF00000U
#define N0120_SYSROM_SIZE       (128 * 1024)
#define N0120_UID_ADDR          0x1FF1E800U
#define N0120_DTCM_BASE         0x20000000U
#define N0120_DTCM_SIZE         (128 * 1024)
#define N0120_AXIRAM_BASE       0x24000000U
#define N0120_AXIRAM_SIZE       (512 * 1024)
#define N0120_SRAM12_BASE       0x30000000U
#define N0120_SRAM12_SIZE       (288 * 1024)
#define N0120_SRAM4_BASE        0x38000000U
#define N0120_SRAM4_SIZE        (64 * 1024)
#define N0120_BKPRAM_BASE       0x38800000U
#define N0120_BKPRAM_SIZE       (4 * 1024)
#define N0120_EXTFLASH_BASE     0x90000000U
#define N0120_EXTFLASH_SIZE     (8 * 1024 * 1024)

/* Peripheral base addresses */
#define N0120_TIM3_BASE         0x40000400U
#define N0120_LPTIM1_BASE       0x40002400U
#define N0120_CRS_BASE          0x40008400U
#define N0120_TIM1_BASE         0x40010000U
#define N0120_ADC1_BASE         0x40022000U
#define N0120_USB1_BASE         0x40040000U
#define N0120_RNG_BASE          0x48021800U
#define N0120_FLASH_CTRL_BASE   0x52002000U
#define N0120_FMC_CTRL_BASE     0x52004000U
#define N0120_OCTOSPI1_BASE     0x52005000U
#define N0120_EXTI_BASE         0x58000000U
#define N0120_SYSCFG_BASE       0x58000400U
#define N0120_LPTIM2_BASE       0x58002400U
#define N0120_LPTIM3_BASE       0x58002800U
#define N0120_LPTIM4_BASE       0x58002C00U
#define N0120_LPTIM5_BASE       0x58003000U
#define N0120_VREFBUF_BASE      0x58003C00U
#define N0120_RTC_BASE          0x58004000U
#define N0120_GPIOA_BASE        0x58020000U
#define N0120_GPIO_STRIDE       0x00000400U
#define N0120_GPIO_PORTS        11 /* GPIOA..GPIOK */
#define N0120_RCC_BASE          0x58024400U
#define N0120_PWR_BASE          0x58024800U
#define N0120_ADC3_BASE         0x58026000U
#define N0120_LCD_BASE          0x60000000U
#define N0120_LCD_DATA_OFFSET   0x00020000U
#define N0120_LCD_SIZE          0x00040000U

/* NVIC IRQ numbers */
#define N0120_NUM_IRQS          160
#define N0120_IRQ_FLASH         4
#define N0120_IRQ_ADC1          18
#define N0120_IRQ_EXTI0         6
#define N0120_IRQ_EXTI9_5       23
#define N0120_IRQ_EXTI15_10     40
#define N0120_IRQ_USB1          77
#define N0120_IRQ_OCTOSPI1      92

/* Cross-device C APIs */
typedef struct N0120RccPwrState N0120RccPwrState;
typedef struct N0120FlashState N0120FlashState;
typedef struct N0120OctoSpiState N0120OctoSpiState;
typedef struct N0120LcdState N0120LcdState;
typedef struct N0120GpioKbdAdcState N0120GpioKbdAdcState;

/* RCC / PWR / EXTI / Clock */
void n0120_rcc_set_clocks(N0120RccPwrState *s, Clock *sysclk, Clock *refclk);
uint64_t n0120_rcc_cpu_hz(N0120RccPwrState *s);
void n0120_exti_notify_event(N0120RccPwrState *s, int line);
void n0120_exti_set_irq_line(N0120RccPwrState *s, int line, bool level);
bool n0120_tim3_read_rgb(N0120RccPwrState *s, int *r, int *g, int *b);

/* Flash */
void n0120_flash_set_armv7m(N0120FlashState *s, ARMv7MState *armv7m);
uint32_t n0120_flash_boot_address(N0120FlashState *s);

/* LCD */
void n0120_lcd_set_backlight(N0120LcdState *s, int level);
int n0120_lcd_get_backlight(N0120LcdState *s);
void n0120_lcd_set_kbd(N0120LcdState *s, N0120GpioKbdAdcState *kbd);
void n0120_lcd_set_te_gpio(N0120LcdState *s, N0120GpioKbdAdcState *gpio);
void n0120_lcd_set_usb(N0120LcdState *s, DeviceState *usb);
void n0120_lcd_status(N0120LcdState *s, char *buf, size_t len);

/* GPIO / Keyboard / ADC / Board */
void n0120_kbd_set_key(N0120GpioKbdAdcState *s, const char *name, bool down);
void n0120_kbd_release_all(N0120GpioKbdAdcState *s);
void n0120_gpio_set_pb1_te(N0120GpioKbdAdcState *s, bool level);
void n0120_board_plug_usb(N0120GpioKbdAdcState *s, bool plugged);
bool n0120_board_usb_plugged(N0120GpioKbdAdcState *s);
void n0120_board_set_battery_mv(N0120GpioKbdAdcState *s, int mv);
void n0120_board_hardware_status(N0120GpioKbdAdcState *s, char *buf, size_t len);

#define TYPE_N0120_USB "n0120-usb"
void n0120_usb_set_plugged(DeviceState *dev, bool plugged);

#endif /* HW_ARM_N0120_H */
