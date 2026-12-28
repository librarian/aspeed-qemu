/*
 * Optional ASPEED capture model for the QATENtion lab.
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#include "qemu/osdep.h"
#include "qapi/error.h"
#include "aspeed_lab_video.h"
#include "hw/core/irq.h"
#include "hw/misc/unimp.h"
#include "hw/misc/aspeed_scu.h"
#include "migration/blocker.h"
#include "qemu/error-report.h"
#include "qemu/timer.h"
#include "system/reset.h"
#include "aspeed_ast2400_video.h"

#ifdef CONFIG_ASPEED_LAB_JPEG
#include <jpeglib.h>
#endif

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
    VE_JPEG_SIZE = 0x084,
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

static void video_irq(AspeedLabMachine *s)
{
    qemu_set_irq(s->irq, !!(REG(s, VE_IRQ_ENABLE) & REG(s, VE_IRQ_STATUS)));
}

static bool video_load(AspeedLabMachine *s)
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

static size_t video_jpeg(AspeedLabMachine *s)
{
#ifdef CONFIG_ASPEED_LAB_JPEG
    struct jpeg_compress_struct c;
    struct jpeg_error_mgr err;
    unsigned long len = 0;
    unsigned char *data = NULL;

    c.err = jpeg_std_error(&err);
    jpeg_create_compress(&c);
    jpeg_mem_dest(&c, &data, &len);
    c.image_width = VE_WIDTH;
    c.image_height = VE_HEIGHT;
    c.input_components = 3;
    c.in_color_space = JCS_RGB;
    jpeg_set_defaults(&c);
    jpeg_start_compress(&c, TRUE);
    while (c.next_scanline < c.image_height) {
        JSAMPROW row = s->pixels + c.next_scanline * VE_WIDTH * 3;
        jpeg_write_scanlines(&c, &row, 1);
    }
    jpeg_finish_compress(&c);
    jpeg_destroy_compress(&c);
    if (len <= VE_MAX_STREAM) {
        memcpy(s->encoded, data, len);
    } else {
        len = 0;
    }
    free(data);
    return len;
#else
    return 0;
#endif
}

static void video_encode(AspeedLabMachine *s)
{
    MemoryRegion *ram = s->parent.soc->dram_mr;
    uint32_t dst = REG(s, VE_BUFFER);
    uint64_t end = memory_region_size(ram);
    unsigned quality = extract32(REG(s, VE_COMP), 11, 5);
    bool yuv420 = REG(s, VE_SEQ) & BIT(10);
    unsigned cfg = REG(s, VE_CAPACITY);
    unsigned limit = 4096U << (extract32(cfg, 3, 3) + extract32(cfg, 0, 3));
    size_t len;

    REG(s, VE_WORDS) = 0;
    REG(s, VE_BLOCKS) = 0;
    REG(s, VE_END) = 0;
    REG(s, VE_JPEG_SIZE) = 0;
    if (REG(s, VE_CAP_WINDOW) != VE_SIZE || REG(s, VE_COMP_WINDOW) != VE_SIZE ||
        !video_load(s)) {
        return;
    }
    if (s->ast2600) {
        /* AMI programs a physical address without the X10 bounds registers. */
        AspeedSoCClass *sc = ASPEED_SOC_GET_CLASS(s->parent.soc);
        hwaddr base = sc->memmap[ASPEED_DEV_SDRAM];

        if (dst < base) {
            return;
        }
        dst -= base;
    } else {
        /* Supermicro programs offsets into the upper half of DRAM. */
        if (dst < 64 * MiB || dst < REG(s, VE_MEM_START)) {
            return;
        }
        end = MIN(end, REG(s, VE_MEM_END));
    }
    if (s->ast2600 && (REG(s, VE_SEQ) & BIT(13))) {
        len = video_jpeg(s);
    } else {
        len = ast2400_encode_frame(s->pixels, s->encoded, quality, yuv420);
    }
    if (!len || len > limit || (uint64_t)dst + len > end) {
        return;
    }

    /* Both profiles write directly to guest RAM, never to MMIO. */
    memcpy((uint8_t *)memory_region_get_ram_ptr(ram) + dst, s->encoded, len);
    memory_region_set_dirty(ram, dst, len);
    REG(s, VE_WORDS) = len / 4;
    REG(s, VE_BLOCKS) = (VE_WIDTH * VE_HEIGHT / (yuv420 ? 256 : 64)) << 16;
    REG(s, VE_END) = len;
    if (s->ast2600) {
        REG(s, VE_JPEG_SIZE) = len;
    }
}

static void video_done(void *opaque)
{
    AspeedLabMachine *s = opaque;

    if (s->pending & VE_IRQ_COMPRESS) {
        video_encode(s);
    }
    REG(s, VE_IRQ_STATUS) |= s->pending;
    s->pending = 0;
    video_irq(s);
}

static uint64_t video_read(void *opaque, hwaddr addr, unsigned size)
{
    AspeedLabMachine *s = opaque;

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
    AspeedLabMachine *s = opaque;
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
    AspeedLabMachine *s = opaque;

    timer_del(s->timer);
    s->pending = 0;
    memset(s->regs, 0, sizeof(s->regs));
    video_irq(s);
}

static char *video_get_source(Object *obj, Error **errp)
{
    return g_strdup(((AspeedLabMachine *)obj)->source);
}

static void video_set_source(Object *obj, const char *path, Error **errp)
{
    AspeedLabMachine *s = (AspeedLabMachine *)obj;

    if (s->parent.soc) {
        error_setg(errp, "video-source must be specified at startup");
        return;
    }
    g_free(s->source);
    s->source = g_strdup(path);
}

static void aspeed_lab_init(MachineState *machine)
{
    AspeedLabMachine *s = (AspeedLabMachine *)machine;
    AspeedSoCState *soc;

    MACHINE_CLASS(object_class_by_name(TYPE_ASPEED_MACHINE))->init(machine);
    if (!s->source) {
        return;
    }
    soc = s->parent.soc;
    s->ast2600 = !!object_dynamic_cast(OBJECT(soc), TYPE_ASPEED2600_SOC);
    if (!s->ast2600 && machine->ram_size != 128 * MiB) {
        error_report("video-source requires -m 128M");
        exit(1);
    }
    s->pixels = g_malloc(VE_RGB_SIZE);
    s->encoded = g_malloc(VE_MAX_STREAM);
    if (!video_load(s)) {
        error_report("video-source requires a 640x480 RGB24 file");
        exit(1);
    }
    error_setg(&s->blocker, "ASPEED video-source uses external frames");
    migrate_add_blocker(&s->blocker, &error_fatal);
    if (s->ast2600) {
        /* X14 U-Boot writes the SCU base to the unlock key as an
         * address. Consume that stray write without changing the SCU. */
        create_unimplemented_device("aspeed.scu-key-write",
                                    ASPEED_SCU_PROT_KEY, 4);
        s->irq = qdev_get_gpio_in(DEVICE(&ASPEED2600_SOC(soc)->a7mpcore), 7);
    } else {
        /* Mirror the top 64 MiB for the X10 video driver's low CPU mappings. */
        memory_region_init_alias(&s->window, OBJECT(s), "video.dram-alias",
                                 soc->dram_mr, 64 * MiB, 64 * MiB);
        memory_region_add_subregion(&soc->spi_boot_container, 64 * MiB,
                                     &s->window);
        s->irq = qdev_get_gpio_in(DEVICE(&ASPEED2400_SOC(soc)->vic), 7);
    }
    s->timer = timer_new_ms(QEMU_CLOCK_VIRTUAL, video_done, s);
    qemu_register_reset(video_reset, s);
    memory_region_init_io(&s->video, OBJECT(s), &video_ops, s,
                          "aspeed.lab-video", 0x1000);
    memory_region_add_subregion_overlap(soc->memory, 0x1e700000, &s->video, 1);
}

void aspeed_lab_video_class_init(ObjectClass *oc)
{
    MACHINE_CLASS(oc)->init = aspeed_lab_init;
    object_class_property_add_str(oc, "video-source", video_get_source,
                                  video_set_source);
}
