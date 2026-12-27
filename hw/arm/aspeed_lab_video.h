/* SPDX-License-Identifier: GPL-2.0-or-later */
#ifndef ASPEED_LAB_VIDEO_H
#define ASPEED_LAB_VIDEO_H

#include "hw/arm/aspeed.h"

typedef struct AspeedLabMachine {
    AspeedMachineState parent;
    bool ast2600;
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
} AspeedLabMachine;

void aspeed_lab_video_class_init(ObjectClass *oc);
#endif
