/*
 * ASPEED USB 2.0 virtual hub (vHub)
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#ifndef HW_USB_ASPEED_VHUB_H
#define HW_USB_ASPEED_VHUB_H

#include "hw/core/sysbus.h"
#include "hw/usb/usb.h"
#include "qom/object.h"

#define TYPE_ASPEED_VHUB "aspeed.vhub"
#define TYPE_ASPEED_VHUB_AST2400 TYPE_ASPEED_VHUB "-ast2400"
#define TYPE_ASPEED_VHUB_AST2500 TYPE_ASPEED_VHUB "-ast2500"
#define TYPE_ASPEED_VHUB_AST2600 TYPE_ASPEED_VHUB "-ast2600"
OBJECT_DECLARE_TYPE(AspeedVHubState, AspeedVHubClass, ASPEED_VHUB)

/* The hub function, presented on a host controller's bus */
#define TYPE_ASPEED_VHUB_HUB "aspeed.vhub-hub"
OBJECT_DECLARE_SIMPLE_TYPE(AspeedVHubHub, ASPEED_VHUB_HUB)

/* One downstream device, created by the hub on each of its ports */
#define TYPE_ASPEED_VHUB_PORT "aspeed.vhub-port"
OBJECT_DECLARE_SIMPLE_TYPE(AspeedVHubPort, ASPEED_VHUB_PORT)

#define ASPEED_VHUB_MAX_PORTS   7
#define ASPEED_VHUB_MAX_EPNS    21

/* Global block 0x000 - 0x0ff, including the SETUP buffers from 0x80 */
#define ASPEED_VHUB_NR_REGS     (0x100 >> 2)
#define ASPEED_VHUB_DEV_BASE    0x100
#define ASPEED_VHUB_EPN_BASE    0x200
#define ASPEED_VHUB_BANK_SIZE   0x10
#define ASPEED_VHUB_BANK_REGS   (ASPEED_VHUB_BANK_SIZE >> 2)

/* EP0 engine 0 is the hub's, engine n + 1 is downstream device n's */
typedef struct AspeedVHubEp0 {
    USBPacket *packet;
    uint8_t *data;
    uint32_t setup_len;
    uint32_t offset;
    uint32_t pending_ack;
    uint8_t max_packet;
    bool dir_in;
    /* IN data stage sent; the transfer ends with the status stage */
    bool data_done;
} AspeedVHubEp0;

typedef struct AspeedVHubEpn {
    uint32_t regs[ASPEED_VHUB_BANK_REGS];
    /* host packet parked until the guest queues (IN) or arms (OUT) data */
    USBPacket *pkt;
    /* bytes of the current IN descriptor already served */
    uint32_t desc_off;
} AspeedVHubEpn;

struct AspeedVHubPort {
    USBDevice parent_obj;
    AspeedVHubState *vhub;
    uint32_t index;
};

struct AspeedVHubHub {
    USBDevice parent_obj;
    AspeedVHubState *vhub;
    USBPort ports[ASPEED_VHUB_MAX_PORTS];
    AspeedVHubPort *port_dev[ASPEED_VHUB_MAX_PORTS];
};

struct AspeedVHubState {
    SysBusDevice parent_obj;

    MemoryRegion mmio;
    MemoryRegion *dram_mr;
    AddressSpace dram_as;
    qemu_irq irq;

    uint32_t regs[ASPEED_VHUB_NR_REGS];
    uint32_t dev_regs[ASPEED_VHUB_MAX_PORTS][ASPEED_VHUB_BANK_REGS];
    AspeedVHubEpn epn[ASPEED_VHUB_MAX_EPNS];
    AspeedVHubEp0 ep0[1 + ASPEED_VHUB_MAX_PORTS];
    /*
     * A downstream device answers host tokens only between the guest
     * enabling its port and the next disable or bus reset.
     */
    bool port_live[ASPEED_VHUB_MAX_PORTS];

    AspeedVHubHub *hub;
};

struct AspeedVHubClass {
    SysBusDeviceClass parent_class;

    uint32_t dma_mask;
    uint32_t num_ports;
    uint32_t num_epns;
    uint64_t mmio_size;
};

#endif /* HW_USB_ASPEED_VHUB_H */
