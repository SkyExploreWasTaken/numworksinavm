/*
 * NumWorks N0120 (STM32H730) machine model.
 *
 * SPDX-License-Identifier: MIT
 */

#include "qemu/osdep.h"
#include "qapi/error.h"
#include "qapi/visitor.h"
#include "qemu/cutils.h"
#include "qemu/error-report.h"
#include "qemu/guest-random.h"
#include "qemu/units.h"
#include "exec/tb-flush.h"
#include "hw/arm/armv7m.h"
#include "hw/arm/machines-qom.h"
#include "hw/core/boards.h"
#include "hw/core/irq.h"
#include "hw/core/qdev-clock.h"
#include "hw/core/qdev-properties.h"
#include "hw/misc/unimp.h"
#include "qom/object.h"
#include "system/address-spaces.h"
#include "system/memory.h"
#include "system/reset.h"
#include "system/runstate.h"
#include "system/system.h"

#include "n0120.h"

#define N0120_SYSCLK_HZ     540000000U
#define N0120_REFCLK_HZ     (N0120_SYSCLK_HZ / 8U)
#define N0120_UID_SIZE      12

struct N0120MachineState {
    MachineState parent_obj;

    ARMv7MState armv7m;
    Clock *sysclk;
    Clock *refclk;

    MemoryRegion itcm;
    MemoryRegion sysrom;
    MemoryRegion dtcm;
    MemoryRegion axiram;
    MemoryRegion sram12;
    MemoryRegion sram4;
    MemoryRegion bkpram;

    char *state_dir;
    uint32_t frontend_port;
    uint32_t usbip_port;
    uint32_t flash_time_pct;
};

OBJECT_DECLARE_SIMPLE_TYPE(N0120MachineState, N0120_MACHINE)

static void n0120_sysresetreq_cb(void *opaque, int n, int level)
{
    if (level) {
        qemu_system_reset_request(SHUTDOWN_CAUSE_GUEST_RESET);
    }
}

static void n0120_cpu_reset(void *opaque)
{
    ARMCPU *cpu = opaque;
    cpu_reset(CPU(cpu));
    queue_tb_flush(CPU(cpu));
}

static void n0120_make_ram(MemoryRegion *mr, Object *owner, const char *name,
                           hwaddr base, hwaddr size)
{
    memory_region_init_ram(mr, NULL, name, size, &error_fatal);
    memory_region_add_subregion(get_system_memory(), base, mr);
}

static void n0120_populate_uid(N0120MachineState *mms)
{
    uint8_t uid[N0120_UID_SIZE];
    g_autofree char *uid_path = NULL;
    g_autofree gchar *contents = NULL;
    gsize len = 0;
    uint8_t *sysrom_ptr;
    hwaddr uid_offset = N0120_UID_ADDR - N0120_SYSROM_BASE;

    uid_path = g_build_filename(mms->state_dir, "device_uid.bin", NULL);
    if (g_file_get_contents(uid_path, &contents, &len, NULL) &&
        len == N0120_UID_SIZE) {
        memcpy(uid, contents, N0120_UID_SIZE);
    } else {
        qemu_guest_getrandom_nofail(uid, sizeof(uid));
        g_mkdir_with_parents(mms->state_dir, 0755);
        g_file_set_contents(uid_path, (const gchar *)uid, sizeof(uid), NULL);
    }

    sysrom_ptr = memory_region_get_ram_ptr(&mms->sysrom);
    memset(sysrom_ptr, 0xFF, N0120_SYSROM_SIZE);
    memcpy(sysrom_ptr + uid_offset, uid, sizeof(uid));
    memory_region_set_readonly(&mms->sysrom, true);
}

static void n0120_set_prop_str_if_present(DeviceState *dev, const char *name,
                                          const char *val)
{
    if (object_property_find(OBJECT(dev), name)) {
        qdev_prop_set_string(dev, name, val);
    }
}

static void n0120_set_prop_uint32_if_present(DeviceState *dev, const char *name,
                                             uint32_t val)
{
    if (object_property_find(OBJECT(dev), name)) {
        qdev_prop_set_uint32(dev, name, val);
    }
}

static void n0120_connect_rcc_exti_irqs(DeviceState *rcc_dev,
                                        DeviceState *armv7m)
{
    SysBusDevice *sbd = SYS_BUS_DEVICE(rcc_dev);
    static const int exti16_irqs[16] = {
        N0120_IRQ_EXTI0,     N0120_IRQ_EXTI0 + 1, N0120_IRQ_EXTI0 + 2,
        N0120_IRQ_EXTI0 + 3, N0120_IRQ_EXTI0 + 4,
        N0120_IRQ_EXTI9_5,   N0120_IRQ_EXTI9_5,   N0120_IRQ_EXTI9_5,
        N0120_IRQ_EXTI9_5,   N0120_IRQ_EXTI9_5,
        N0120_IRQ_EXTI15_10, N0120_IRQ_EXTI15_10, N0120_IRQ_EXTI15_10,
        N0120_IRQ_EXTI15_10, N0120_IRQ_EXTI15_10, N0120_IRQ_EXTI15_10,
    };

    if (object_property_find(OBJECT(rcc_dev), "sysbus-irq[15]")) {
        for (int i = 0; i < 16; i++) {
            sysbus_connect_irq(sbd, i,
                               qdev_get_gpio_in(armv7m, exti16_irqs[i]));
        }
    } else if (object_property_find(OBJECT(rcc_dev), "sysbus-irq[6]")) {
        for (int i = 0; i < 5; i++) {
            sysbus_connect_irq(sbd, i,
                               qdev_get_gpio_in(armv7m, N0120_IRQ_EXTI0 + i));
        }
        sysbus_connect_irq(sbd, 5,
                           qdev_get_gpio_in(armv7m, N0120_IRQ_EXTI9_5));
        sysbus_connect_irq(sbd, 6,
                           qdev_get_gpio_in(armv7m, N0120_IRQ_EXTI15_10));
    } else if (object_property_find(OBJECT(rcc_dev), "sysbus-irq[2]")) {
        sysbus_connect_irq(sbd, 0, qdev_get_gpio_in(armv7m, N0120_IRQ_EXTI0));
        sysbus_connect_irq(sbd, 1, qdev_get_gpio_in(armv7m, N0120_IRQ_EXTI9_5));
        sysbus_connect_irq(sbd, 2, qdev_get_gpio_in(armv7m, N0120_IRQ_EXTI15_10));
    }
}

static void n0120_init(MachineState *machine)
{
    N0120MachineState *mms = N0120_MACHINE(machine);
    MemoryRegion *system_memory = get_system_memory();
    DeviceState *armv7m;
    DeviceState *flash_dev;
    DeviceState *octospi_dev;
    DeviceState *rcc_dev;
    DeviceState *gpio_dev;
    DeviceState *lcd_dev;
    SysBusDevice *sbd;
    uint32_t boot_addr;

    /* 1. Clocks */
    mms->sysclk = clock_new(OBJECT(machine), "SYSCLK");
    clock_set_hz(mms->sysclk, N0120_SYSCLK_HZ);
    mms->refclk = clock_new(OBJECT(machine), "REFCLK");
    clock_set_hz(mms->refclk, N0120_REFCLK_HZ);

    /* 2. On-chip SRAM / SysROM regions */
    n0120_make_ram(&mms->itcm, OBJECT(machine), "n0120.itcm",
                   N0120_ITCM_BASE, N0120_ITCM_SIZE);
    n0120_make_ram(&mms->sysrom, OBJECT(machine), "n0120.sysrom",
                   N0120_SYSROM_BASE, N0120_SYSROM_SIZE);
    n0120_populate_uid(mms);
    n0120_make_ram(&mms->dtcm, OBJECT(machine), "n0120.dtcm",
                   N0120_DTCM_BASE, N0120_DTCM_SIZE);
    n0120_make_ram(&mms->axiram, OBJECT(machine), "n0120.axiram",
                   N0120_AXIRAM_BASE, N0120_AXIRAM_SIZE);
    n0120_make_ram(&mms->sram12, OBJECT(machine), "n0120.sram12",
                   N0120_SRAM12_BASE, N0120_SRAM12_SIZE);
    n0120_make_ram(&mms->sram4, OBJECT(machine), "n0120.sram4",
                   N0120_SRAM4_BASE, N0120_SRAM4_SIZE);
    n0120_make_ram(&mms->bkpram, OBJECT(machine), "n0120.bkpram",
                   N0120_BKPRAM_BASE, N0120_BKPRAM_SIZE);

    /*
     * 3. Internal Flash controller & array (realized before armv7m so we can
     * query n0120_flash_boot_address()).
     */
    flash_dev = qdev_new(TYPE_N0120_FLASH);
    n0120_set_prop_str_if_present(flash_dev, "state-dir", mms->state_dir);
    n0120_set_prop_uint32_if_present(flash_dev, "flash-time-pct",
                                     mms->flash_time_pct);
    sbd = SYS_BUS_DEVICE(flash_dev);
    sysbus_realize_and_unref(sbd, &error_fatal);
    if (sysbus_has_mmio(sbd, 0)) {
        if (memory_region_size(sysbus_mmio_get_region(sbd, 0)) ==
            N0120_INTFLASH_SIZE) {
            sysbus_mmio_map(sbd, 0, N0120_INTFLASH_BASE);
            if (sysbus_has_mmio(sbd, 1)) {
                sysbus_mmio_map(sbd, 1, N0120_FLASH_CTRL_BASE);
            }
        } else {
            sysbus_mmio_map(sbd, 0, N0120_FLASH_CTRL_BASE);
            if (sysbus_has_mmio(sbd, 1)) {
                sysbus_mmio_map(sbd, 1, N0120_INTFLASH_BASE);
            }
        }
    }

    boot_addr = n0120_flash_boot_address((N0120FlashState *)flash_dev);
    if (boot_addr == 0) {
        boot_addr = N0120_INTFLASH_BASE;
    }

    /* 4. Cortex-M7 core + NVIC */
    object_initialize_child(OBJECT(machine), "armv7m", &mms->armv7m,
                            TYPE_ARMV7M);
    armv7m = DEVICE(&mms->armv7m);
    qdev_prop_set_uint32(armv7m, "num-irq", N0120_NUM_IRQS);
    qdev_prop_set_uint8(armv7m, "num-prio-bits", 4);
    qdev_prop_set_string(armv7m, "cpu-type", ARM_CPU_TYPE_NAME("cortex-m7"));
    qdev_prop_set_uint32(armv7m, "init-svtor", boot_addr);
    qdev_prop_set_uint32(armv7m, "init-nsvtor", boot_addr);
    qdev_prop_set_bit(armv7m, "enable-bitband", true);
    qdev_connect_clock_in(armv7m, "cpuclk", mms->sysclk);
    qdev_connect_clock_in(armv7m, "refclk", mms->refclk);
    object_property_set_link(OBJECT(&mms->armv7m), "memory",
                             OBJECT(system_memory), &error_abort);
    sysbus_realize(SYS_BUS_DEVICE(&mms->armv7m), &error_fatal);
    qemu_register_reset(n0120_cpu_reset, mms->armv7m.cpu);
    qdev_connect_gpio_out_named(armv7m, "SYSRESETREQ", 0,
                                qemu_allocate_irq(n0120_sysresetreq_cb, NULL, 0));

    /* 5. Wire Flash -> ARMv7M (vector reset / IRQ) */
    n0120_flash_set_armv7m((N0120FlashState *)flash_dev, &mms->armv7m);
    if (object_property_find(OBJECT(flash_dev), "sysbus-irq[0]")) {
        sysbus_connect_irq(SYS_BUS_DEVICE(flash_dev), 0,
                           qdev_get_gpio_in(armv7m, N0120_IRQ_FLASH));
    }

    /* 6. OCTOSPI1 & External Flash */
    octospi_dev = qdev_new(TYPE_N0120_OCTOSPI);
    n0120_set_prop_str_if_present(octospi_dev, "state-dir", mms->state_dir);
    n0120_set_prop_uint32_if_present(octospi_dev, "flash-time-pct",
                                     mms->flash_time_pct);
    sbd = SYS_BUS_DEVICE(octospi_dev);
    sysbus_realize_and_unref(sbd, &error_fatal);
    if (sysbus_has_mmio(sbd, 0)) {
        if (memory_region_size(sysbus_mmio_get_region(sbd, 0)) ==
            N0120_EXTFLASH_SIZE) {
            sysbus_mmio_map(sbd, 0, N0120_EXTFLASH_BASE);
            if (sysbus_has_mmio(sbd, 1)) {
                sysbus_mmio_map(sbd, 1, N0120_OCTOSPI1_BASE);
            }
        } else {
            sysbus_mmio_map(sbd, 0, N0120_OCTOSPI1_BASE);
            if (sysbus_has_mmio(sbd, 1)) {
                sysbus_mmio_map(sbd, 1, N0120_EXTFLASH_BASE);
            }
        }
    }
    if (object_property_find(OBJECT(octospi_dev), "sysbus-irq[0]")) {
        sysbus_connect_irq(sbd, 0,
                           qdev_get_gpio_in(armv7m, N0120_IRQ_OCTOSPI1));
    }

    /* 7. RCC / PWR / SYSCFG / EXTI / Timers / RTC / RNG / CRS / FMC */
    rcc_dev = qdev_new(TYPE_N0120_RCC_PWR);
    sysbus_realize_and_unref(SYS_BUS_DEVICE(rcc_dev), &error_fatal);
    n0120_rcc_set_clocks((N0120RccPwrState *)rcc_dev,
                         mms->sysclk, mms->refclk);
    n0120_connect_rcc_exti_irqs(rcc_dev, armv7m);

    /* 8. FMC LCD + Frontend TCP server */
    lcd_dev = qdev_new(TYPE_N0120_LCD);
    n0120_set_prop_uint32_if_present(lcd_dev, "frontend-port",
                                     mms->frontend_port);
    sbd = SYS_BUS_DEVICE(lcd_dev);
    sysbus_realize_and_unref(sbd, &error_fatal);
    if (sysbus_has_mmio(sbd, 0)) {
        sysbus_mmio_map(sbd, 0, N0120_LCD_BASE);
    }

    /* 9. GPIOA..K / Keyboard matrix / ADC1 & ADC3 */
    gpio_dev = qdev_new(TYPE_N0120_GPIO_KBD_ADC);
    if (object_property_find(OBJECT(gpio_dev), "rcc")) {
        object_property_set_link(OBJECT(gpio_dev), "rcc",
                                 OBJECT(rcc_dev), &error_abort);
    } else if (object_property_find(OBJECT(gpio_dev), "rcc-pwr")) {
        object_property_set_link(OBJECT(gpio_dev), "rcc-pwr",
                                 OBJECT(rcc_dev), &error_abort);
    }
    if (object_property_find(OBJECT(gpio_dev), "lcd")) {
        object_property_set_link(OBJECT(gpio_dev), "lcd",
                                 OBJECT(lcd_dev), &error_abort);
    }
    n0120_set_prop_str_if_present(gpio_dev, "state-dir", mms->state_dir);
    sbd = SYS_BUS_DEVICE(gpio_dev);
    sysbus_realize_and_unref(sbd, &error_fatal);
    if (sysbus_has_mmio(sbd, 0)) {
        sysbus_mmio_map(sbd, 0, N0120_GPIOA_BASE);
    }
    if (sysbus_has_mmio(sbd, 1)) {
        sysbus_mmio_map(sbd, 1, N0120_ADC3_BASE);
    }
    if (sysbus_has_mmio(sbd, 2)) {
        sysbus_mmio_map(sbd, 2, N0120_ADC1_BASE);
    }
    if (object_property_find(OBJECT(gpio_dev), "sysbus-irq[0]")) {
        sysbus_connect_irq(sbd, 0,
                           qdev_get_gpio_in(armv7m, N0120_IRQ_ADC1));
    }
    n0120_lcd_set_kbd((N0120LcdState *)lcd_dev,
                      (N0120GpioKbdAdcState *)gpio_dev);
    n0120_lcd_set_te_gpio((N0120LcdState *)lcd_dev,
                          (N0120GpioKbdAdcState *)gpio_dev);

    /*
     * 10. Unimplemented STM32H7 peripheral catch-all regions (mapped at
     * priority -1000 so realized peripherals sit on top without bus faults).
     */
    {
        DeviceState *usb = qdev_new(TYPE_N0120_USB);
        if (machine->usb) {
            object_property_set_bool(OBJECT(usb), "usb-plugged", true,
                                     &error_abort);
            n0120_board_plug_usb((N0120GpioKbdAdcState *)gpio_dev, true);
        }
        n0120_set_prop_uint32_if_present(usb, "usbip-port", mms->usbip_port);
        sbd = SYS_BUS_DEVICE(usb);
        sysbus_realize_and_unref(sbd, &error_fatal);
        sysbus_mmio_map(sbd, 0, N0120_USB1_BASE);
        sysbus_connect_irq(sbd, 0, qdev_get_gpio_in(armv7m, N0120_IRQ_USB1));
        n0120_lcd_set_usb((N0120LcdState *)lcd_dev, usb);
    }
    create_unimplemented_device("n0120.apb1-apb2", 0x40000000U, 0x40000);
    create_unimplemented_device("n0120.ahb2", 0x48020000U, 0x10000);
    create_unimplemented_device("n0120.ahb3", 0x52000000U, 0x10000);
    create_unimplemented_device("n0120.d3", 0x58000000U, 0x30000);
    create_unimplemented_device("n0120.dbgmcu", 0x5C001000U, 0x1000);
}

static char *n0120_get_state_dir(Object *obj, Error **errp)
{
    N0120MachineState *mms = N0120_MACHINE(obj);
    return g_strdup(mms->state_dir);
}

static void n0120_set_state_dir(Object *obj, const char *value, Error **errp)
{
    N0120MachineState *mms = N0120_MACHINE(obj);
    g_free(mms->state_dir);
    mms->state_dir = g_strdup(value);
}

static void n0120_get_frontend_port(Object *obj, Visitor *v, const char *name,
                                    void *opaque, Error **errp)
{
    N0120MachineState *mms = N0120_MACHINE(obj);
    visit_type_uint32(v, name, &mms->frontend_port, errp);
}

static void n0120_set_frontend_port(Object *obj, Visitor *v, const char *name,
                                    void *opaque, Error **errp)
{
    N0120MachineState *mms = N0120_MACHINE(obj);
    visit_type_uint32(v, name, &mms->frontend_port, errp);
}

static void n0120_get_usbip_port(Object *obj, Visitor *v, const char *name,
                                 void *opaque, Error **errp)
{
    N0120MachineState *mms = N0120_MACHINE(obj);
    visit_type_uint32(v, name, &mms->usbip_port, errp);
}

static void n0120_set_usbip_port(Object *obj, Visitor *v, const char *name,
                                 void *opaque, Error **errp)
{
    N0120MachineState *mms = N0120_MACHINE(obj);
    visit_type_uint32(v, name, &mms->usbip_port, errp);
}

static void n0120_get_flash_time_pct(Object *obj, Visitor *v,
                                     const char *name, void *opaque,
                                     Error **errp)
{
    N0120MachineState *mms = N0120_MACHINE(obj);
    visit_type_uint32(v, name, &mms->flash_time_pct, errp);
}

static void n0120_set_flash_time_pct(Object *obj, Visitor *v,
                                     const char *name, void *opaque,
                                     Error **errp)
{
    N0120MachineState *mms = N0120_MACHINE(obj);
    visit_type_uint32(v, name, &mms->flash_time_pct, errp);
}

static void n0120_instance_init(Object *obj)
{
    N0120MachineState *mms = N0120_MACHINE(obj);

    mms->state_dir = g_strdup("emu/state");
    mms->frontend_port = 4444;
    mms->usbip_port = 3240;
    mms->flash_time_pct = 10;
}

static void n0120_instance_finalize(Object *obj)
{
    N0120MachineState *mms = N0120_MACHINE(obj);

    g_free(mms->state_dir);
    mms->state_dir = NULL;
}

static void n0120_class_init(ObjectClass *oc, const void *data)
{
    MachineClass *mc = MACHINE_CLASS(oc);
    static const char * const valid_cpu_types[] = {
        ARM_CPU_TYPE_NAME("cortex-m7"),
        NULL
    };

    mc->desc = "NumWorks N0120 (STM32H730, Cortex-M7)";
    mc->init = n0120_init;
    mc->max_cpus = 1;
    mc->default_cpu_type = ARM_CPU_TYPE_NAME("cortex-m7");
    mc->valid_cpu_types = valid_cpu_types;

    object_class_property_add_str(oc, "state-dir",
                                  n0120_get_state_dir, n0120_set_state_dir);
    object_class_property_set_description(oc, "state-dir",
                                          "Directory for flash/UID state files");

    object_class_property_add(oc, "frontend-port", "uint32",
                              n0120_get_frontend_port, n0120_set_frontend_port,
                              NULL, NULL);
    object_class_property_set_description(oc, "frontend-port",
                                          "TCP port for LCD/keypad frontend");

    object_class_property_add(oc, "usbip-port", "uint32",
                              n0120_get_usbip_port, n0120_set_usbip_port,
                              NULL, NULL);
    object_class_property_set_description(oc, "usbip-port",
                                          "TCP port for USB/IP server");

    object_class_property_add(oc, "flash-time-pct", "uint32",
                              n0120_get_flash_time_pct,
                              n0120_set_flash_time_pct, NULL, NULL);
    object_class_property_set_description(oc, "flash-time-pct",
                                          "Flash timing percentage (0-100)");
}

static const TypeInfo n0120_machine_info = {
    .name = TYPE_N0120_MACHINE,
    .parent = TYPE_MACHINE,
    .instance_size = sizeof(N0120MachineState),
    .instance_init = n0120_instance_init,
    .instance_finalize = n0120_instance_finalize,
    .class_init = n0120_class_init,
    .interfaces = arm_machine_interfaces,
};

static void n0120_machine_register_types(void)
{
    type_register_static(&n0120_machine_info);
}

type_init(n0120_machine_register_types)
