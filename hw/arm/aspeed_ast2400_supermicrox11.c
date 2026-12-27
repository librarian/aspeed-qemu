/*
 * Supermicro X11
 *
 * Copyright 2016 IBM Corp.
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#include "qemu/osdep.h"
#include "qapi/error.h"
#include "hw/arm/aspeed.h"
#include "hw/arm/aspeed_soc.h"
#include "hw/i2c/smbus_eeprom.h"
#include "hw/rtc/ds1338.h"
#include "hw/core/irq.h"
#include "migration/blocker.h"
#include "qemu/error-report.h"
#include "qemu/timer.h"
#include "system/reset.h"
#include "aspeed_ast2400_video.h"

/*
 * Optional X10 lab configuration. This models the registers and DMA used
 * by Supermicro 4.07, not a general-purpose Video Engine. The unmodified
 * board still uses the SoC's unimplemented window.
 */
typedef struct SupermicroMachine {
    AspeedMachineState parent;
    char *source;
    MemoryRegion window;
    MemoryRegion video;
    qemu_irq irq;
    uint32_t regs[1024];
    QEMUTimer *timer;
    uint32_t pending;
    Error *blocker;
    uint8_t *pixels;
    uint8_t *encoded;
} SupermicroMachine;

enum {
    VE_SEQ = 0x004,
    VE_CAP_WINDOW = 0x030,
    VE_COMP_WINDOW = 0x034,
    VE_BUFFER = 0x054,
    VE_CAPACITY = 0x058,
    VE_COMP = 0x060,
    VE_WORDS = 0x070,
    VE_BLOCKS = 0x074,
    VE_END = 0x078,
    VE_IRQ_ENABLE = 0x304,
    VE_IRQ_STATUS = 0x308,
    VE_MEM_START = 0x310,
    VE_MEM_END = 0x314,
};

#define REG(s, offset) ((s)->regs[(offset) / 4])
#define VE_SIZE ((VE_WIDTH << 16) | VE_HEIGHT)
#define VE_IRQ_CAPTURE BIT(1)
#define VE_IRQ_COMPRESS BIT(3)
#define VE_IRQ_DETECT BIT(4)

static void video_irq(SupermicroMachine *s)
{
    qemu_set_irq(s->irq, !!(REG(s, VE_IRQ_ENABLE) & REG(s, VE_IRQ_STATUS)));
}

static bool video_load(SupermicroMachine *s)
{
    struct stat st;
    int fd = qemu_open_old(s->source, O_RDONLY | O_BINARY | O_NONBLOCK);
    bool ok;

    if (fd < 0) {
        return false;
    }
    ok = !fstat(fd, &st) && S_ISREG(st.st_mode) && st.st_size == VE_RGB_SIZE &&
         read(fd, s->pixels, VE_RGB_SIZE) == VE_RGB_SIZE;
    close(fd);
    return ok;
}

static void video_encode(SupermicroMachine *s)
{
    MemoryRegion *ram = s->parent.soc->dram_mr;
    uint32_t dst = REG(s, VE_BUFFER);
    unsigned quality = extract32(REG(s, VE_COMP), 11, 5);
    bool yuv420 = REG(s, VE_SEQ) & BIT(10);
    unsigned cfg = REG(s, VE_CAPACITY);
    unsigned limit = 4096U << (extract32(cfg, 3, 3) + extract32(cfg, 0, 3));
    size_t len;

    REG(s, VE_WORDS) = 0;
    REG(s, VE_BLOCKS) = 0;
    REG(s, VE_END) = 0;
    if (REG(s, VE_CAP_WINDOW) != VE_SIZE || REG(s, VE_COMP_WINDOW) != VE_SIZE ||
        dst < 64 * MiB || dst < REG(s, VE_MEM_START) || !video_load(s)) {
        return;
    }
    len = ast2400_encode_frame(s->pixels, s->encoded, quality, yuv420);
    if (!len || len > limit || (uint64_t)dst + len > REG(s, VE_MEM_END) ||
        (uint64_t)dst + len > memory_region_size(ram)) {
        return;
    }

    /* The vendor driver programs DRAM offsets. Never DMA to MMIO. */
    memcpy((uint8_t *)memory_region_get_ram_ptr(ram) + dst, s->encoded, len);
    memory_region_set_dirty(ram, dst, len);
    REG(s, VE_WORDS) = len / 4;
    REG(s, VE_BLOCKS) = (VE_WIDTH * VE_HEIGHT / (yuv420 ? 256 : 64)) << 16;
    REG(s, VE_END) = len;
}

static void video_done(void *opaque)
{
    SupermicroMachine *s = opaque;

    if (s->pending & VE_IRQ_COMPRESS) {
        video_encode(s);
    }
    REG(s, VE_IRQ_STATUS) |= s->pending;
    s->pending = 0;
    video_irq(s);
}

static uint64_t video_read(void *opaque, hwaddr addr, unsigned size)
{
    SupermicroMachine *s = opaque;

    /* Fixed 640x480 timing with 800x525 totals and inclusive edges. */
    switch (addr) {
    case VE_SEQ:
        return REG(s, VE_SEQ) | BIT(16) | BIT(18);
    case 0x090:
        return ((144 + VE_WIDTH - 1) << 16) | 144;
    case 0x094:
        return ((35 + VE_HEIGHT - 1) << 16) | 35;
    case 0x098:
        return 0xc0006000 | (525 << 16) | 800;
    case 0x09c:
        return (2 << 16) | 96;
    case 0x0a0:
        return 800;
    case 0x35c:
        /* Host VGA enabled, screen on, both syncs active. */
        return 0x3b000000;
    default:
        return REG(s, addr);
    }
}

static void video_write(void *opaque, hwaddr addr, uint64_t val, unsigned size)
{
    SupermicroMachine *s = opaque;
    uint32_t rising = val & ~REG(s, addr);

    if (addr == VE_IRQ_STATUS) {
        REG(s, addr) &= ~val;
    } else {
        REG(s, addr) = val;
    }
    if (addr == VE_SEQ) {
        if (rising & BIT(0)) {
            s->pending |= VE_IRQ_DETECT;
        }
        if (rising & BIT(1)) {
            s->pending |= VE_IRQ_CAPTURE;
        }
        if ((rising & BIT(4)) || ((rising & BIT(1)) && (val & BIT(5)))) {
            s->pending |= VE_IRQ_COMPRESS;
        }
        if (s->pending && !timer_pending(s->timer)) {
            timer_mod(s->timer, qemu_clock_get_ms(QEMU_CLOCK_VIRTUAL) +
                      (s->pending & VE_IRQ_COMPRESS ? 33 : 1));
        }
    }
    video_irq(s);
}

static const MemoryRegionOps video_ops = {
    .read = video_read,
    .write = video_write,
    .endianness = DEVICE_LITTLE_ENDIAN,
    .valid = { .min_access_size = 4, .max_access_size = 4 },
};

static void video_reset(void *opaque)
{
    SupermicroMachine *s = opaque;

    timer_del(s->timer);
    s->pending = 0;
    memset(s->regs, 0, sizeof(s->regs));
    video_irq(s);
}

static char *video_get_source(Object *obj, Error **errp)
{
    return g_strdup(((SupermicroMachine *)obj)->source);
}

static void video_set_source(Object *obj, const char *path, Error **errp)
{
    SupermicroMachine *s = (SupermicroMachine *)obj;

    if (s->parent.soc) {
        error_setg(errp, "video-source must be specified at startup");
        return;
    }
    g_free(s->source);
    s->source = g_strdup(path);
}

static void supermicro_init(MachineState *machine)
{
    SupermicroMachine *s = (SupermicroMachine *)machine;
    AspeedSoCState *soc;

    MACHINE_CLASS(object_class_by_name(TYPE_ASPEED_MACHINE))->init(machine);
    if (!s->source) {
        return;
    }
    if (machine->ram_size != 128 * MiB) {
        error_report("video-source requires -m 128M");
        exit(1);
    }
    s->pixels = g_malloc(VE_RGB_SIZE);
    s->encoded = g_malloc(VE_MAX_STREAM);
    if (!video_load(s)) {
        error_report("video-source requires a 640x480 RGB24 file");
        exit(1);
    }
    error_setg(&s->blocker, "AST2400 video-source uses external frames");
    migrate_add_blocker(&s->blocker, &error_fatal);
    soc = s->parent.soc;
    /* Mirror the top 64 MiB for the X10 video driver's low CPU mappings. */
    memory_region_init_alias(&s->window, OBJECT(s), "video.dram-alias",
                             soc->dram_mr, 64 * MiB, 64 * MiB);
    memory_region_add_subregion(&soc->spi_boot_container, 64 * MiB, &s->window);
    s->irq = qdev_get_gpio_in(DEVICE(&ASPEED2400_SOC(soc)->vic), 7);
    s->timer = timer_new_ms(QEMU_CLOCK_VIRTUAL, video_done, s);
    qemu_register_reset(video_reset, s);
    memory_region_init_io(&s->video, OBJECT(s), &video_ops, s,
                          "ast2400.video", 0x1000);
    memory_region_add_subregion_overlap(soc->memory, 0x1e700000, &s->video, 1);
}

/* TODO: Find the actual hardware value */
#define SUPERMICROX11_BMC_HW_STRAP1 (                                   \
        SCU_AST2400_HW_STRAP_DRAM_SIZE(DRAM_SIZE_128MB) |               \
        SCU_AST2400_HW_STRAP_DRAM_CONFIG(2) |                           \
        SCU_AST2400_HW_STRAP_ACPI_DIS |                                 \
        SCU_AST2400_HW_STRAP_SET_CLK_SOURCE(AST2400_CLK_48M_IN) |       \
        SCU_HW_STRAP_VGA_CLASS_CODE |                                   \
        SCU_HW_STRAP_LPC_RESET_PIN |                                    \
        SCU_HW_STRAP_SPI_MODE(SCU_HW_STRAP_SPI_M_S_EN) |                \
        SCU_AST2400_HW_STRAP_SET_CPU_AHB_RATIO(AST2400_CPU_AHB_RATIO_2_1) | \
        SCU_HW_STRAP_SPI_WIDTH |                                        \
        SCU_HW_STRAP_VGA_SIZE_SET(VGA_16M_DRAM) |                       \
        SCU_AST2400_HW_STRAP_BOOT_MODE(AST2400_SPI_BOOT))

static void supermicrox11_bmc_i2c_init(AspeedMachineState *bmc)
{
    AspeedSoCState *soc = bmc->soc;
    DeviceState *dev;
    uint8_t *eeprom_buf = g_malloc0(32 * 1024);

    /*
     * The palmetto platform expects a ds3231 RTC but a ds1338 is
     * enough to provide basic RTC features. Alarms will be missing
     */
    i2c_slave_create_simple(aspeed_i2c_get_bus(&soc->i2c, 0), TYPE_DS1338,
                            0x68);

    smbus_eeprom_init_one(aspeed_i2c_get_bus(&soc->i2c, 0), 0x50,
                          eeprom_buf);

    /* add a TMP423 temperature sensor */
    dev = DEVICE(i2c_slave_create_simple(aspeed_i2c_get_bus(&soc->i2c, 2),
                                         "tmp423", 0x4c));
    object_property_set_int(OBJECT(dev), "temperature0", 31000, &error_abort);
    object_property_set_int(OBJECT(dev), "temperature1", 28000, &error_abort);
    object_property_set_int(OBJECT(dev), "temperature2", 20000, &error_abort);
    object_property_set_int(OBJECT(dev), "temperature3", 110000, &error_abort);
}

static void aspeed_machine_supermicrox11_bmc_class_init(ObjectClass *oc,
                                                        const void *data)
{
    MachineClass *mc = MACHINE_CLASS(oc);
    AspeedMachineClass *amc = ASPEED_MACHINE_CLASS(oc);

    mc->init = supermicro_init;
    object_class_property_add_str(oc, "video-source", video_get_source,
                                  video_set_source);
    mc->desc       = "Supermicro X11 BMC (ARM926EJ-S)";
    amc->soc_name  = "ast2400-a1";
    amc->hw_strap1 = SUPERMICROX11_BMC_HW_STRAP1;
    amc->fmc_model = "mx25l25635e";
    amc->spi_model = "mx25l25635e";
    amc->num_cs    = 1;
    amc->macs_mask = ASPEED_MAC0_ON | ASPEED_MAC1_ON;
    amc->i2c_init  = supermicrox11_bmc_i2c_init;
    mc->default_ram_size = 256 * MiB;
    aspeed_machine_class_init_cpus_defaults(mc);
}

static const TypeInfo aspeed_ast2400_supermicrox11_types[] = {
    {
        .name          = MACHINE_TYPE_NAME("supermicrox11-bmc"),
        .parent        = TYPE_ASPEED_MACHINE,
        .instance_size = sizeof(SupermicroMachine),
        .class_init    = aspeed_machine_supermicrox11_bmc_class_init,
    }
};

DEFINE_TYPES(aspeed_ast2400_supermicrox11_types)
