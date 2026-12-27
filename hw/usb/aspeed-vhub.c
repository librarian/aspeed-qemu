/*
 * ASPEED USB 2.0 virtual hub (vHub)
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 *
 * The vHub is a USB device controller that presents a hub with up to
 * seven downstream devices on one upstream port. Its hardware routes host
 * tokens by address and endpoint, runs one packet-level EP0 engine for the
 * hub and for each device, answers the hub's status-change endpoint from a
 * register, and runs a pool of generic endpoints with DMA. The guest driver
 * answers every standard and hub-class request itself, so this model holds
 * no hub logic: register semantics follow the Linux aspeed-vhub driver.
 *
 * Three objects make up the model:
 *   - aspeed.vhub, the sysbus device with the registers, IRQ and DMA;
 *   - aspeed.vhub-hub, the hub function, created by the user on a host
 *     controller's bus and linked to the controller with vhub=;
 *   - aspeed.vhub-port, one per downstream port, created by the hub and
 *     reachable by the host only while the guest has enabled that port.
 */

#include "qemu/osdep.h"
#include "qemu/error-report.h"
#include "qemu/log.h"
#include "qemu/module.h"
#include "qapi/error.h"
#include "hw/core/irq.h"
#include "hw/core/qdev-properties.h"
#include "hw/core/registerfields.h"
#include "hw/usb/aspeed-vhub.h"
#include "migration/vmstate.h"
#include "system/address-spaces.h"
#include "trace.h"

/* Global registers */
REG32(CTRL, 0x00)
    FIELD(CTRL, UPSTREAM_CONNECT,       0, 1)
    FIELD(CTRL, LONG_DESC,             18, 1)
REG32(CONF, 0x04)
REG32(IER, 0x08)
REG32(ISR, 0x0c)
    FIELD(ISR, EP0_SETUP,               0, 1)
    FIELD(ISR, EP0_OUT_ACK,             1, 1)
    FIELD(ISR, EP0_IN_ACK,              3, 1)
    FIELD(ISR, BUS_RESET,               6, 1)
    FIELD(ISR, DEVICE,                  9, 7)
    FIELD(ISR, EP_POOL_ACK,            16, 1)
    FIELD(ISR, EP_POOL_NAK,            17, 1)
REG32(EP_ACK_IER, 0x10)
REG32(EP_NACK_IER, 0x14)
REG32(EP_ACK_ISR, 0x18)
REG32(EP_NACK_ISR, 0x1c)
REG32(SW_RESET, 0x20)
    FIELD(SW_RESET, ROOT_HUB,           0, 1)
    FIELD(SW_RESET, DEVICE,             1, 7)
    FIELD(SW_RESET, EP_POOL,            9, 1)
REG32(USBSTS, 0x24)
    FIELD(USBSTS, HISPEED,             27, 1)
REG32(EP0_CTRL, 0x30)
    FIELD(EP0_CTRL, STALL,              0, 1)
    FIELD(EP0_CTRL, TX_RDY,             1, 1)
    FIELD(EP0_CTRL, RX_RDY,             2, 1)
    FIELD(EP0_CTRL, TX_LEN,             8, 7)
    FIELD(EP0_CTRL, RX_LEN,            16, 7)
REG32(EP0_DATA, 0x34)
REG32(EP1_CTRL, 0x38)
    FIELD(EP1_CTRL, ENABLE,             0, 1)
    FIELD(EP1_CTRL, STALL,              1, 1)
REG32(EP1_STS_CHG, 0x3c)
REG32(SETUP0, 0x80)

/* Per-device registers */
REG32(DEV_EN_CTRL, 0x0)
    FIELD(DEV_EN_CTRL, ENABLE_PORT,     0, 1)
    FIELD(DEV_EN_CTRL, IRQ_EN,          2, 5)
REG32(DEV_ISR, 0x4)
REG32(DEV_EP0_CTRL, 0x8)
REG32(DEV_EP0_DATA, 0xc)

/* Per generic-endpoint registers */
REG32(EP_CONFIG, 0x0)
    FIELD(EP_CONFIG, ENABLE,            0, 1)
    FIELD(EP_CONFIG, DEV,               1, 3)
    FIELD(EP_CONFIG, DIR_OUT,           4, 1)
    FIELD(EP_CONFIG, TYPE,              5, 2)
    FIELD(EP_CONFIG, EP_NUM,            8, 4)
    FIELD(EP_CONFIG, STALL,            12, 1)
    FIELD(EP_CONFIG, MAX_PKT,          16, 10)
REG32(EP_DMA_CTRL, 0x4)
    FIELD(EP_DMA_CTRL, DESC_MODE,       0, 1)
    FIELD(EP_DMA_CTRL, SINGLE_STAGE,    1, 1)
    FIELD(EP_DMA_CTRL, CTRL_RESET,      2, 1)
    FIELD(EP_DMA_CTRL, PROC_STS,        4, 4)
REG32(EP_DESC_BASE, 0x8)
REG32(EP_DESC_STATUS, 0xc)
    FIELD(EP_DESC_STATUS, WPTR,         0, 8)
    FIELD(EP_DESC_STATUS, RPTR,         8, 8)
    FIELD(EP_DESC_STATUS, TX_SIZE,     16, 11)

/* The EP0 status bits sit at the same positions in ISR and DEV_ISR */
#define EP0_SETUP               R_ISR_EP0_SETUP_MASK
#define EP0_OUT_ACK             R_ISR_EP0_OUT_ACK_MASK
#define EP0_IN_ACK              R_ISR_EP0_IN_ACK_MASK

#define EP0_OUT_NAK             BIT(2)
#define EP0_IN_NAK              BIT(4)

#define EP0_CTRL_WMASK          (R_EP0_CTRL_STALL_MASK | \
                                 R_EP0_CTRL_TX_RDY_MASK | \
                                 R_EP0_CTRL_RX_RDY_MASK | \
                                 R_EP0_CTRL_TX_LEN_MASK)

#define VHUB_EP0_MAXPKT         64
#define VHUB_EPN_MAXPKT         1024
/* Short rings have five-bit producer and consumer indices. */
#define VHUB_DESC_MASK(s)   (FIELD_EX32((s)->regs[R_CTRL], CTRL, LONG_DESC) ? \
                             0xff : 0x1f)
#define VHUB_DMA_MASK(s)        (ASPEED_VHUB_GET_CLASS(s)->dma_mask)

#define DESC1_LEN(w)            ((w) & 0xfff)
#define DESC1_INTR              BIT(31)

#define EP_TYPE_BULK            1
#define EP_TYPE_ISO             3

#define EP_DMA_RX_IDLE          0x0
#define EP_DMA_TX_IDLE          0x8

typedef enum {
    VHUB_XFER_DONE,
    VHUB_XFER_MORE,
    VHUB_XFER_ERROR,
} AspeedVHubXfer;

static uint32_t aspeed_vhub_isr(AspeedVHubState *s)
{
    AspeedVHubClass *k = ASPEED_VHUB_GET_CLASS(s);
    uint32_t isr = s->regs[R_ISR];
    uint32_t en;
    int n;

    /*
     * The device and pool summary bits follow their sources; the guest
     * acks those at the source, so latching them here would only go stale.
     */
    for (n = 0; n < k->num_ports; n++) {
        en = FIELD_EX32(s->dev_regs[n][R_DEV_EN_CTRL], DEV_EN_CTRL, IRQ_EN);
        if (s->dev_regs[n][R_DEV_ISR] & en) {
            isr |= BIT(R_ISR_DEVICE_SHIFT + n);
        }
    }
    if (s->regs[R_EP_ACK_ISR] & s->regs[R_EP_ACK_IER]) {
        isr |= R_ISR_EP_POOL_ACK_MASK;
    }
    if (s->regs[R_EP_NACK_ISR] & s->regs[R_EP_NACK_IER]) {
        isr |= R_ISR_EP_POOL_NAK_MASK;
    }
    return isr;
}

static void aspeed_vhub_update_irq(AspeedVHubState *s)
{
    uint32_t isr = aspeed_vhub_isr(s);
    bool level = isr & s->regs[R_IER];

    trace_aspeed_vhub_irq(isr, s->regs[R_IER], level);
    qemu_set_irq(s->irq, level);
}

static USBDevice *aspeed_vhub_engine_dev(AspeedVHubState *s, int e)
{
    if (!s->hub) {
        return NULL;
    }
    return e ? (USBDevice *)s->hub->port_dev[e - 1] : &s->hub->parent_obj;
}

static uint32_t *aspeed_vhub_ep0_ctrl(AspeedVHubState *s, int e)
{
    return e ? &s->dev_regs[e - 1][R_DEV_EP0_CTRL] : &s->regs[R_EP0_CTRL];
}

static uint32_t aspeed_vhub_ep0_buf(AspeedVHubState *s, int e)
{
    return e ? s->dev_regs[e - 1][R_DEV_EP0_DATA] : s->regs[R_EP0_DATA];
}

static void aspeed_vhub_ep0_raise(AspeedVHubState *s, int e, uint32_t mask)
{
    if (e) {
        /*
         * A driver can arm the next packet before clearing the previous
         * ACK. Preserve the second completion across that W1C.
         */
        s->ep0[e].pending_ack |= s->dev_regs[e - 1][R_DEV_ISR] & mask &
                                 (EP0_IN_ACK | EP0_OUT_ACK);
        s->dev_regs[e - 1][R_DEV_ISR] |= mask;
    } else {
        s->regs[R_ISR] |= mask;
    }
    aspeed_vhub_update_irq(s);
}

static void aspeed_vhub_ep0_finish(AspeedVHubState *s, int e, int status)
{
    AspeedVHubEp0 *ep = &s->ep0[e];
    USBPacket *p = ep->packet;

    if (!p) {
        return;
    }
    ep->packet = NULL;
    p->status = status;
    if (status == USB_RET_SUCCESS) {
        p->actual_length = ep->dir_in ? ep->offset : ep->setup_len;
    }
    trace_aspeed_vhub_ep0_complete(e, status, p->actual_length);
    usb_generic_async_ctrl_complete(p->ep->dev, p);
}

static void aspeed_vhub_ep0_tx_ready(AspeedVHubState *s, int e, uint32_t val)
{
    AspeedVHubEp0 *ep = &s->ep0[e];
    uint32_t txlen = FIELD_EX32(val, EP0_CTRL, TX_LEN);
    uint32_t n;

    if (!ep->dir_in) {
        /* status IN of an OUT or no-data request */
        aspeed_vhub_ep0_raise(s, e, EP0_IN_ACK);
        aspeed_vhub_ep0_finish(s, e, USB_RET_SUCCESS);
        return;
    }
    if (!ep->packet || ep->data_done) {
        /*
         * The data stage is over; the driver still sends a zero-length
         * packet after a full-sized last one, and waits for its ack before
         * priming the status stage.
         */
        aspeed_vhub_ep0_raise(s, e, EP0_IN_ACK);
        return;
    }

    n = MIN(txlen, ep->setup_len - ep->offset);
    if (n && address_space_read(&s->dram_as, aspeed_vhub_ep0_buf(s, e),
                                MEMTXATTRS_UNSPECIFIED, ep->data + ep->offset,
                                n) != MEMTX_OK) {
        qemu_log_mask(LOG_GUEST_ERROR, "%s: EP0 %d IN DMA read failed\n",
                      __func__, e);
        aspeed_vhub_ep0_finish(s, e, USB_RET_IOERROR);
        return;
    }
    ep->offset += n;
    /* bMaxPacketSize0 can be as small as eight for downstream HID. */
    if (e && ep->offset == n && n >= 8 &&
        s->regs[R_SETUP0 + 2 * e] == (USB_DIR_IN |
                                      USB_REQ_GET_DESCRIPTOR << 8 |
                                      USB_DT_DEVICE << 24) &&
        (ep->data[7] == 8 || ep->data[7] == 16 ||
         ep->data[7] == 32 || ep->data[7] == 64)) {
        ep->max_packet = ep->data[7];
    }
    if (txlen < ep->max_packet || ep->offset >= ep->setup_len) {
        ep->data_done = true;
    }
    aspeed_vhub_ep0_raise(s, e, EP0_IN_ACK);
}

static void aspeed_vhub_ep0_rx_ready(AspeedVHubState *s, int e)
{
    AspeedVHubEp0 *ep = &s->ep0[e];
    uint32_t *ctrl = aspeed_vhub_ep0_ctrl(s, e);
    uint32_t n;

    if (ep->dir_in) {
        /*
         * Status OUT of an IN request.  The host's transfer ends only
         * here: until the driver arms the status stage, a host cannot
         * start the next request on hardware.
         */
        aspeed_vhub_ep0_raise(s, e, EP0_OUT_ACK);
        if (ep->data_done) {
            aspeed_vhub_ep0_finish(s, e, USB_RET_SUCCESS);
        }
        return;
    }
    if (!ep->packet) {
        return;
    }

    n = MIN(ep->setup_len - ep->offset, ep->max_packet);
    if (n && address_space_write(&s->dram_as, aspeed_vhub_ep0_buf(s, e),
                                 MEMTXATTRS_UNSPECIFIED, ep->data + ep->offset,
                                 n) != MEMTX_OK) {
        qemu_log_mask(LOG_GUEST_ERROR, "%s: EP0 %d OUT DMA write failed\n",
                      __func__, e);
        aspeed_vhub_ep0_finish(s, e, USB_RET_IOERROR);
        return;
    }
    ep->offset += n;
    *ctrl = FIELD_DP32(*ctrl, EP0_CTRL, RX_LEN, n);
    aspeed_vhub_ep0_raise(s, e, EP0_OUT_ACK);
}

static void aspeed_vhub_ep0_ctrl_write(AspeedVHubState *s, int e,
                                       uint32_t val)
{
    uint32_t *ctrl = aspeed_vhub_ep0_ctrl(s, e);

    trace_aspeed_vhub_ep0_ctrl(e, val, s->ep0[e].dir_in, s->ep0[e].offset);
    *ctrl = val & EP0_CTRL_WMASK;
    if (val & R_EP0_CTRL_STALL_MASK) {
        aspeed_vhub_ep0_finish(s, e, USB_RET_STALL);
    } else if (val & R_EP0_CTRL_TX_RDY_MASK) {
        *ctrl &= ~R_EP0_CTRL_TX_RDY_MASK;
        aspeed_vhub_ep0_tx_ready(s, e, val);
    } else if (val & R_EP0_CTRL_RX_RDY_MASK) {
        *ctrl &= ~R_EP0_CTRL_RX_RDY_MASK;
        aspeed_vhub_ep0_rx_ready(s, e);
    }
}

static void aspeed_vhub_ep0_setup(AspeedVHubState *s, int e, USBDevice *udev,
                                  USBPacket *p, int request, int value,
                                  int index, int length, uint8_t *data)
{
    AspeedVHubEp0 *ep = &s->ep0[e];
    uint8_t type = request >> 8;
    uint8_t req = request & 0xff;
    uint32_t pending = e ? s->dev_regs[e - 1][R_DEV_ISR] : s->regs[R_ISR];
    uint32_t enabled = e ? FIELD_EX32(s->dev_regs[e - 1][R_DEV_EN_CTRL],
                                     DEV_EN_CTRL, IRQ_EN) : s->regs[R_IER];

    /*
     * Do not overwrite a SETUP while the firmware is acknowledging
     * the previous control transfer. The export bus retries a NAK.
     */
    if (p->parameter && (pending & enabled &
                         (EP0_SETUP | EP0_OUT_ACK | EP0_IN_ACK))) {
        p->status = USB_RET_NAK;
        return;
    }
    s->regs[R_SETUP0 + 2 * e] = type | req << 8 | (value & 0xffff) << 16;
    s->regs[R_SETUP0 + 2 * e + 1] = (index & 0xffff) | (length & 0xffff) << 16;
    /* a new SETUP clears the EP0 stall */
    *aspeed_vhub_ep0_ctrl(s, e) &= ~R_EP0_CTRL_STALL_MASK;

    ep->pending_ack = 0;
    if (!ep->max_packet) {
        ep->max_packet = VHUB_EP0_MAXPKT;
    }
    ep->packet = p;
    ep->data = data;
    ep->setup_len = length;
    ep->offset = 0;
    ep->dir_in = type & USB_DIR_IN;
    ep->data_done = false;
    trace_aspeed_vhub_ep0_setup(e, type, req, value, index, length);

    /*
     * The host controller keeps this transfer's queue bound to the old
     * address until it completes, so the address has to change as it
     * completes, not later when the guest answers. The guest still sees
     * the SETUP.
     */
    if (type == 0 && req == USB_REQ_SET_ADDRESS) {
        udev->addr = value;
        ep->packet = NULL;
        aspeed_vhub_ep0_raise(s, e, EP0_SETUP);
        p->status = USB_RET_SUCCESS;
        return;
    }

    aspeed_vhub_ep0_raise(s, e, EP0_SETUP);
    p->status = USB_RET_ASYNC;
}

static void aspeed_vhub_epn_complete(AspeedVHubState *s, int i, int status)
{
    USBPacket *p = s->epn[i].pkt;

    s->epn[i].pkt = NULL;
    p->status = status;
    usb_packet_complete(p->ep->dev, p);
}

/* Completes every packet parked for @udev, or for any device if NULL */
static void aspeed_vhub_abort(AspeedVHubState *s, USBDevice *udev)
{
    AspeedVHubClass *k = ASPEED_VHUB_GET_CLASS(s);
    USBPacket *p;
    int i;

    for (i = 0; i <= k->num_ports; i++) {
        p = s->ep0[i].packet;
        if (p && (!udev || p->ep->dev == udev)) {
            aspeed_vhub_ep0_finish(s, i, USB_RET_IOERROR);
        }
    }
    for (i = 0; i < k->num_epns; i++) {
        p = s->epn[i].pkt;
        if (p && (!udev || p->ep->dev == udev)) {
            aspeed_vhub_epn_complete(s, i, USB_RET_IOERROR);
        }
    }
}

static void aspeed_vhub_raise_ep_ack(AspeedVHubState *s, int i)
{
    trace_aspeed_vhub_epn_ack(i);
    s->regs[R_EP_ACK_ISR] |= BIT(i);
    aspeed_vhub_update_irq(s);
}

static uint32_t aspeed_vhub_packet_size(AspeedVHubEpn *e)
{
    uint32_t cfg = e->regs[R_EP_CONFIG];
    uint32_t mps = FIELD_EX32(cfg, EP_CONFIG, MAX_PKT);

    /* X10 firmware leaves MAX_PKT clear for high-speed bulk endpoints. */
    if (!mps) {
        return FIELD_EX32(cfg, EP_CONFIG, TYPE) == EP_TYPE_BULK ?
               512 : VHUB_EPN_MAXPKT;
    }
    return mps;
}

/*
 * Serves an IN packet from the descriptors queued between the read and
 * write pointers. A descriptor carries up to eight packets; one whose
 * length is not a multiple of the packet size ends the transfer with a
 * short packet. The read pointer moves past a descriptor only once it is
 * fully sent, so the guest can tell how far the host got.
 */
static AspeedVHubXfer aspeed_vhub_epn_xfer_in(AspeedVHubState *s, int i,
                                              USBPacket *p)
{
    QEMUIOVector *iov = p->combined ? &p->combined->iov : &p->iov;
    AspeedVHubEpn *e = &s->epn[i];
    uint32_t mps = aspeed_vhub_packet_size(e);
    uint32_t wptr = FIELD_EX32(e->regs[R_EP_DESC_STATUS], EP_DESC_STATUS,
                               WPTR);
    uint32_t rptr = FIELD_EX32(e->regs[R_EP_DESC_STATUS], EP_DESC_STATUS,
                               RPTR);
    uint8_t buf[VHUB_EPN_MAXPKT];
    uint32_t desc[2], dlen, addr, chunk, seg;
    bool done = false, ack = false;

    rptr &= VHUB_DESC_MASK(s);
    wptr &= VHUB_DESC_MASK(s);
    trace_aspeed_vhub_epn_in(i, rptr, wptr, iov->size);

    while (rptr != wptr) {
        if (address_space_read(&s->dram_as,
                               (e->regs[R_EP_DESC_BASE] + rptr * 8) &
                               VHUB_DMA_MASK(s), MEMTXATTRS_UNSPECIFIED,
                               desc, sizeof(desc)) != MEMTX_OK) {
            qemu_log_mask(LOG_GUEST_ERROR, "%s: ep %d descriptor read failed\n",
                          __func__, i);
            return VHUB_XFER_ERROR;
        }
        addr = le32_to_cpu(desc[0]) & VHUB_DMA_MASK(s);
        dlen = DESC1_LEN(le32_to_cpu(desc[1]));

        chunk = MIN(dlen - MIN(e->desc_off, dlen),
                    (uint32_t)(iov->size - p->actual_length));
        while (chunk) {
            seg = MIN(chunk, sizeof(buf));
            if (address_space_read(&s->dram_as,
                                   (addr + e->desc_off) & VHUB_DMA_MASK(s),
                                   MEMTXATTRS_UNSPECIFIED, buf,
                                   seg) != MEMTX_OK) {
                qemu_log_mask(LOG_GUEST_ERROR,
                              "%s: ep %d IN data read failed\n", __func__, i);
                return VHUB_XFER_ERROR;
            }
            usb_packet_copy(p, buf, seg);
            e->desc_off += seg;
            chunk -= seg;
        }
        if (e->desc_off < dlen) {
            /* the host packet is full in the middle of this descriptor */
            done = true;
            break;
        }

        rptr = (rptr + 1) & VHUB_DESC_MASK(s);
        e->desc_off = 0;
        if (le32_to_cpu(desc[1]) & DESC1_INTR) {
            ack = true;
        }
        if (dlen == 0 || dlen % mps || p->actual_length >= iov->size) {
            done = true;
            break;
        }
    }

    e->regs[R_EP_DESC_STATUS] = FIELD_DP32(e->regs[R_EP_DESC_STATUS],
                                           EP_DESC_STATUS, RPTR, rptr);
    if (ack || rptr == wptr) {
        aspeed_vhub_raise_ep_ack(s, i);
    }
    return done ? VHUB_XFER_DONE : VHUB_XFER_MORE;
}

/*
 * Descriptor OUT uses one posted buffer per USB packet. Report the actual
 * byte count back in the descriptor and leave the transfer parked if the
 * host supplied more packets than the guest has posted buffers for.
 */
static AspeedVHubXfer aspeed_vhub_epn_recv(AspeedVHubState *s, int i,
                                          USBPacket *p)
{
    AspeedVHubEpn *e = &s->epn[i];
    uint32_t *sts = &e->regs[R_EP_DESC_STATUS];
    uint32_t mask = VHUB_DESC_MASK(s);
    uint32_t rptr = FIELD_EX32(*sts, EP_DESC_STATUS, RPTR) & mask;
    uint32_t wptr = FIELD_EX32(*sts, EP_DESC_STATUS, WPTR) & mask;
    uint32_t mps = aspeed_vhub_packet_size(e);
    uint8_t buf[VHUB_EPN_MAXPKT];

    while (rptr != wptr) {
        uint32_t base = (e->regs[R_EP_DESC_BASE] + rptr * 8) &
                        VHUB_DMA_MASK(s);
        uint32_t desc[2], addr, flags;
        size_t len = MIN(p->iov.size - p->actual_length, mps);

        if (address_space_read(&s->dram_as, base, MEMTXATTRS_UNSPECIFIED,
                               desc, sizeof(desc)) != MEMTX_OK) {
            return VHUB_XFER_ERROR;
        }
        addr = le32_to_cpu(desc[0]) & VHUB_DMA_MASK(s);
        flags = le32_to_cpu(desc[1]);
        usb_packet_copy(p, buf, len);
        if (len && address_space_write(&s->dram_as, addr,
                                       MEMTXATTRS_UNSPECIFIED, buf,
                                       len) != MEMTX_OK) {
            return VHUB_XFER_ERROR;
        }
        desc[1] = cpu_to_le32(deposit32(flags, 0, 12, len));
        if (address_space_write(&s->dram_as, base + 4, MEMTXATTRS_UNSPECIFIED,
                                &desc[1], sizeof(desc[1])) != MEMTX_OK) {
            return VHUB_XFER_ERROR;
        }
        rptr = (rptr + 1) & mask;
        *sts = FIELD_DP32(*sts, EP_DESC_STATUS, RPTR, rptr);
        if ((flags & DESC1_INTR) || rptr == wptr) {
            aspeed_vhub_raise_ep_ack(s, i);
        }
        if (p->actual_length == p->iov.size) {
            return VHUB_XFER_DONE;
        }
    }
    return VHUB_XFER_MORE;
}

/*
 * Single-stage OUT: each kick arms one buffer of TX_SIZE bytes. The host
 * packet is delivered in buffer-sized pieces and stays parked until all of
 * it has been taken.
 */
static AspeedVHubXfer aspeed_vhub_epn_xfer_out(AspeedVHubState *s, int i,
                                               USBPacket *p)
{
    AspeedVHubEpn *e = &s->epn[i];
    uint32_t size = FIELD_EX32(e->regs[R_EP_DESC_STATUS], EP_DESC_STATUS,
                               TX_SIZE);
    uint32_t len = MIN(p->iov.size - p->actual_length, size);
    uint8_t buf[VHUB_EPN_MAXPKT];

    len = MIN(len, sizeof(buf));
    trace_aspeed_vhub_epn_out(i, size, p->iov.size);
    if (len) {
        usb_packet_copy(p, buf, len);
        if (address_space_write(&s->dram_as,
                                e->regs[R_EP_DESC_BASE] & VHUB_DMA_MASK(s),
                                MEMTXATTRS_UNSPECIFIED, buf,
                                len) != MEMTX_OK) {
            qemu_log_mask(LOG_GUEST_ERROR, "%s: ep %d OUT data write failed\n",
                          __func__, i);
            return VHUB_XFER_ERROR;
        }
    }

    e->regs[R_EP_DESC_STATUS] = FIELD_DP32(0, EP_DESC_STATUS, TX_SIZE, len);
    aspeed_vhub_raise_ep_ack(s, i);
    return p->actual_length >= p->iov.size ? VHUB_XFER_DONE : VHUB_XFER_MORE;
}

static bool aspeed_vhub_epn_ready(AspeedVHubState *s, AspeedVHubEpn *e)
{
    uint32_t sts = e->regs[R_EP_DESC_STATUS];

    if (FIELD_EX32(e->regs[R_EP_DMA_CTRL], EP_DMA_CTRL, DESC_MODE)) {
        return (FIELD_EX32(sts, EP_DESC_STATUS, RPTR) ^
                FIELD_EX32(sts, EP_DESC_STATUS, WPTR)) & VHUB_DESC_MASK(s);
    }
    return (e->regs[R_EP_DMA_CTRL] & R_EP_DMA_CTRL_SINGLE_STAGE_MASK) &&
           FIELD_EX32(sts, EP_DESC_STATUS, WPTR);
}

static AspeedVHubXfer aspeed_vhub_epn_xfer(AspeedVHubState *s, int i,
                                           USBPacket *p)
{
    bool desc = FIELD_EX32(s->epn[i].regs[R_EP_DMA_CTRL], EP_DMA_CTRL,
                           DESC_MODE);

    if (p->pid == USB_TOKEN_IN && desc) {
        return aspeed_vhub_epn_xfer_in(s, i, p);
    }
    if (p->pid == USB_TOKEN_OUT) {
        return desc ? aspeed_vhub_epn_recv(s, i, p) :
                      aspeed_vhub_epn_xfer_out(s, i, p);
    }
    qemu_log_mask(LOG_UNIMP, "%s: ep %d: %s in %s mode\n", __func__, i,
                  p->pid == USB_TOKEN_IN ? "IN" : "OUT",
                  desc ? "descriptor" : "single-stage");
    return VHUB_XFER_ERROR;
}

/* The guest made data or a buffer available: serve a parked packet */
static void aspeed_vhub_epn_kick(AspeedVHubState *s, int i)
{
    AspeedVHubEpn *e = &s->epn[i];

    if (!e->pkt || !aspeed_vhub_epn_ready(s, e)) {
        return;
    }
    switch (aspeed_vhub_epn_xfer(s, i, e->pkt)) {
    case VHUB_XFER_DONE:
        aspeed_vhub_epn_complete(s, i, USB_RET_SUCCESS);
        break;
    case VHUB_XFER_ERROR:
        aspeed_vhub_epn_complete(s, i, USB_RET_IOERROR);
        break;
    case VHUB_XFER_MORE:
        break;
    }
}

static void aspeed_vhub_epn_status_write(AspeedVHubState *s, int i,
                                         uint32_t val)
{
    AspeedVHubEpn *e = &s->epn[i];
    uint32_t rptr = FIELD_EX32(e->regs[R_EP_DESC_STATUS], EP_DESC_STATUS,
                               RPTR);

    /*
     * While descriptor mode runs the read pointer is the hardware's; the
     * driver sets it, to clear or drop the ring, with the mode turned off.
     */
    if (FIELD_EX32(e->regs[R_EP_DMA_CTRL], EP_DMA_CTRL, DESC_MODE)) {
        val = FIELD_DP32(val, EP_DESC_STATUS, RPTR, rptr);
    }
    e->regs[R_EP_DESC_STATUS] = val & (0x07ff0000 |
                                       VHUB_DESC_MASK(s) << 8 |
                                       VHUB_DESC_MASK(s));
    aspeed_vhub_epn_kick(s, i);
}

static void aspeed_vhub_epn_config_write(AspeedVHubState *s, int i,
                                         uint32_t val)
{
    AspeedVHubEpn *e = &s->epn[i];
    uint32_t old = e->regs[R_EP_CONFIG];
    uint32_t id = R_EP_CONFIG_ENABLE_MASK | R_EP_CONFIG_DEV_MASK |
                  R_EP_CONFIG_DIR_OUT_MASK | R_EP_CONFIG_EP_NUM_MASK;

    e->regs[R_EP_CONFIG] = val & 0x03ff3f7f;
    if (!e->pkt) {
        return;
    }
    if ((old ^ val) & id) {
        /* the endpoint the packet was routed to is gone */
        aspeed_vhub_epn_complete(s, i, USB_RET_IOERROR);
    } else if (val & R_EP_CONFIG_STALL_MASK) {
        aspeed_vhub_epn_complete(s, i, USB_RET_STALL);
    }
}

static void aspeed_vhub_epn_write(AspeedVHubState *s, int i, int reg,
                                  uint32_t val)
{
    AspeedVHubEpn *e = &s->epn[i];

    switch (reg) {
    case R_EP_CONFIG:
        aspeed_vhub_epn_config_write(s, i, val);
        break;
    case R_EP_DMA_CTRL:
        if ((e->regs[reg] & R_EP_DMA_CTRL_SINGLE_STAGE_MASK) &&
            !(val & R_EP_DMA_CTRL_SINGLE_STAGE_MASK)) {
            e->regs[R_EP_DESC_STATUS] &= ~R_EP_DESC_STATUS_WPTR_MASK;
        }
        e->regs[reg] = val & (R_EP_DMA_CTRL_DESC_MODE_MASK |
                              R_EP_DMA_CTRL_SINGLE_STAGE_MASK |
                              R_EP_DMA_CTRL_CTRL_RESET_MASK | BIT(3));
        if (val & R_EP_DMA_CTRL_CTRL_RESET_MASK) {
            e->desc_off = 0;
        } else if (val & R_EP_DMA_CTRL_DESC_MODE_MASK) {
            /* The driver can post buffers before starting the ring. */
            aspeed_vhub_epn_kick(s, i);
        }
        break;
    case R_EP_DESC_BASE:
        e->regs[reg] = val;
        break;
    case R_EP_DESC_STATUS:
        aspeed_vhub_epn_status_write(s, i, val);
        break;
    }
}

static uint32_t aspeed_vhub_epn_read(AspeedVHubState *s, int i, int reg)
{
    AspeedVHubEpn *e = &s->epn[i];
    uint32_t val = e->regs[reg];

    if (reg == R_EP_DMA_CTRL) {
        /* DMA is never caught mid-transfer, so it always reads idle */
        val = FIELD_DP32(val, EP_DMA_CTRL, PROC_STS,
                         (val & R_EP_DMA_CTRL_DESC_MODE_MASK) &&
                         !(e->regs[R_EP_CONFIG] & R_EP_CONFIG_DIR_OUT_MASK) ?
                         EP_DMA_TX_IDLE : EP_DMA_RX_IDLE);
    }
    return val;
}

static void aspeed_vhub_epn_reset(AspeedVHubState *s, int i)
{
    if (s->epn[i].pkt) {
        aspeed_vhub_epn_complete(s, i, USB_RET_IOERROR);
    }
    memset(s->epn[i].regs, 0, sizeof(s->epn[i].regs));
    s->epn[i].desc_off = 0;
}

/* The guest enabled the port, after its handling of a port reset */
static void aspeed_vhub_port_enable(AspeedVHubState *s, int n)
{
    USBDevice *udev = aspeed_vhub_engine_dev(s, n + 1);

    trace_aspeed_vhub_port(n, true);
    s->port_live[n] = true;
    if (udev) {
        usb_device_reset(udev);
    }
}

static void aspeed_vhub_port_disable(AspeedVHubState *s, int n)
{
    USBDevice *udev = aspeed_vhub_engine_dev(s, n + 1);
    USBDevice *hub = aspeed_vhub_engine_dev(s, 0);

    if (!s->port_live[n]) {
        return;
    }
    trace_aspeed_vhub_port(n, false);
    s->port_live[n] = false;
    if (!udev) {
        return;
    }
    /* let the host controller drop its queues for the device */
    hub->port->ops->child_detach(hub->port, udev);
    aspeed_vhub_abort(s, udev);
}

static void aspeed_vhub_dev_write(AspeedVHubState *s, int n, int reg,
                                  uint32_t val)
{
    uint32_t *regs = s->dev_regs[n];
    bool was, now;

    switch (reg) {
    case R_DEV_EN_CTRL:
        was = FIELD_EX32(regs[reg], DEV_EN_CTRL, ENABLE_PORT);
        now = FIELD_EX32(val, DEV_EN_CTRL, ENABLE_PORT);
        regs[reg] = val & 0xff7f;
        if (now && !was) {
            aspeed_vhub_port_enable(s, n);
        } else if (!now && was) {
            aspeed_vhub_port_disable(s, n);
        }
        break;
    case R_DEV_ISR: {
        AspeedVHubEp0 *ep = &s->ep0[n + 1];
        uint32_t ack = regs[reg] & val;
        uint32_t enabled = FIELD_EX32(regs[R_DEV_EN_CTRL], DEV_EN_CTRL, IRQ_EN);
        uint32_t nak = 0;

        regs[reg] &= ~val;
        regs[reg] |= ep->pending_ack & val;
        ep->pending_ack &= ~val;

        /*
         * The firmware waits for a NAK before priming the next stage.
         * A control read ends in OUT, a control write ends in IN.
         */
        if (ack & EP0_SETUP) {
            nak = ep->dir_in || !ep->setup_len ? EP0_IN_NAK : EP0_OUT_NAK;
        } else if (ep->packet && !(regs[reg] & (EP0_IN_ACK | EP0_OUT_ACK))) {
            if ((ack & EP0_IN_ACK) && ep->dir_in && ep->data_done) {
                nak = EP0_OUT_NAK;
            } else if ((ack & EP0_OUT_ACK) && !ep->dir_in &&
                       ep->offset == ep->setup_len) {
                nak = EP0_IN_NAK;
            }
        }
        regs[reg] |= nak & enabled;
        break;
    }
    case R_DEV_EP0_CTRL:
        aspeed_vhub_ep0_ctrl_write(s, n + 1, val);
        break;
    case R_DEV_EP0_DATA:
        regs[reg] = val & VHUB_DMA_MASK(s);
        break;
    }
    aspeed_vhub_update_irq(s);
}

static void aspeed_vhub_dev_reset(AspeedVHubState *s, int n)
{
    aspeed_vhub_port_disable(s, n);
    memset(s->dev_regs[n], 0, sizeof(s->dev_regs[n]));
    aspeed_vhub_ep0_finish(s, n + 1, USB_RET_IOERROR);
    s->ep0[n + 1].max_packet = 0;
    s->ep0[n + 1].pending_ack = 0;
}

static void aspeed_vhub_set_pullup(AspeedVHubState *s, bool on)
{
    AspeedVHubClass *k = ASPEED_VHUB_GET_CLASS(s);
    USBDevice *hub = aspeed_vhub_engine_dev(s, 0);
    Error *err = NULL;
    int n;

    if (!hub || !hub->port) {
        return;
    }
    trace_aspeed_vhub_pullup(on, hub->attached);
    if (on && !hub->attached) {
        usb_device_attach(hub, &err);
        if (err) {
            warn_report_err(err);
        }
    } else if (!on && hub->attached) {
        for (n = 0; n < k->num_ports; n++) {
            aspeed_vhub_port_disable(s, n);
        }
        usb_device_detach(hub);
    }
}

static void aspeed_vhub_sw_reset(AspeedVHubState *s, uint32_t val)
{
    AspeedVHubClass *k = ASPEED_VHUB_GET_CLASS(s);
    int i;

    if (val & R_SW_RESET_ROOT_HUB_MASK) {
        aspeed_vhub_ep0_finish(s, 0, USB_RET_IOERROR);
        s->regs[R_EP0_CTRL] = 0;
    }
    for (i = 0; i < k->num_ports; i++) {
        if (val & BIT(R_SW_RESET_DEVICE_SHIFT + i)) {
            aspeed_vhub_dev_reset(s, i);
        }
    }
    if (val & R_SW_RESET_EP_POOL_MASK) {
        for (i = 0; i < k->num_epns; i++) {
            aspeed_vhub_epn_reset(s, i);
        }
    }
    s->regs[R_SW_RESET] = val & 0x3ff;
}

static uint64_t aspeed_vhub_read(void *opaque, hwaddr offset, unsigned size)
{
    AspeedVHubState *s = ASPEED_VHUB(opaque);
    AspeedVHubClass *k = ASPEED_VHUB_GET_CLASS(s);
    uint32_t val = 0;
    hwaddr bank;

    if (offset < ASPEED_VHUB_DEV_BASE) {
        val = offset >> 2 == R_ISR ? aspeed_vhub_isr(s) : s->regs[offset >> 2];
    } else if (offset < ASPEED_VHUB_DEV_BASE +
               k->num_ports * ASPEED_VHUB_BANK_SIZE) {
        bank = offset - ASPEED_VHUB_DEV_BASE;
        val = s->dev_regs[bank / ASPEED_VHUB_BANK_SIZE][(bank & 0xf) >> 2];
    } else if (offset >= ASPEED_VHUB_EPN_BASE &&
               offset < ASPEED_VHUB_EPN_BASE +
               k->num_epns * ASPEED_VHUB_BANK_SIZE) {
        bank = offset - ASPEED_VHUB_EPN_BASE;
        val = aspeed_vhub_epn_read(s, bank / ASPEED_VHUB_BANK_SIZE,
                                   (bank & 0xf) >> 2);
    } else {
        qemu_log_mask(LOG_GUEST_ERROR, "%s: no register at 0x%" HWADDR_PRIx
                      "\n", __func__, offset);
    }
    trace_aspeed_vhub_read(offset, val);
    return val;
}

static void aspeed_vhub_write(void *opaque, hwaddr offset, uint64_t data,
                              unsigned size)
{
    AspeedVHubState *s = ASPEED_VHUB(opaque);
    AspeedVHubClass *k = ASPEED_VHUB_GET_CLASS(s);
    uint32_t reg = offset >> 2;
    uint32_t val = data;
    hwaddr bank;
    bool was;

    trace_aspeed_vhub_write(offset, val);

    if (offset >= ASPEED_VHUB_DEV_BASE) {
        if (offset < ASPEED_VHUB_DEV_BASE +
            k->num_ports * ASPEED_VHUB_BANK_SIZE) {
            bank = offset - ASPEED_VHUB_DEV_BASE;
            aspeed_vhub_dev_write(s, bank / ASPEED_VHUB_BANK_SIZE,
                                  (bank & 0xf) >> 2, val);
        } else if (offset >= ASPEED_VHUB_EPN_BASE &&
                   offset < ASPEED_VHUB_EPN_BASE +
                   k->num_epns * ASPEED_VHUB_BANK_SIZE) {
            bank = offset - ASPEED_VHUB_EPN_BASE;
            aspeed_vhub_epn_write(s, bank / ASPEED_VHUB_BANK_SIZE,
                                  (bank & 0xf) >> 2, val);
        } else {
            qemu_log_mask(LOG_GUEST_ERROR, "%s: no register at 0x%"
                          HWADDR_PRIx "\n", __func__, offset);
        }
        return;
    }

    switch (reg) {
    case R_CTRL:
        was = FIELD_EX32(s->regs[reg], CTRL, UPSTREAM_CONNECT);
        s->regs[reg] = val;
        if (FIELD_EX32(val, CTRL, UPSTREAM_CONNECT) != was) {
            aspeed_vhub_set_pullup(s, !was);
        }
        break;
    case R_CONF:
        s->regs[reg] = val & 0x7f;
        break;
    case R_IER:
    case R_EP_ACK_IER:
    case R_EP_NACK_IER:
        s->regs[reg] = val;
        break;
    case R_ISR:
    case R_EP_ACK_ISR:
    case R_EP_NACK_ISR:
        s->regs[reg] &= ~val;
        break;
    case R_SW_RESET:
        aspeed_vhub_sw_reset(s, val);
        break;
    case R_USBSTS:
        break;
    case R_EP0_CTRL:
        aspeed_vhub_ep0_ctrl_write(s, 0, val);
        break;
    case R_EP0_DATA:
        s->regs[reg] = val & VHUB_DMA_MASK(s);
        break;
    case R_EP1_CTRL:
        /* bit 2 resets the data toggle, which is not modelled */
        s->regs[reg] = val & 0x3;
        break;
    default:
        if (reg >= R_SETUP0) {
            qemu_log_mask(LOG_GUEST_ERROR, "%s: SETUP buffer 0x%" HWADDR_PRIx
                          " is read-only\n", __func__, offset);
            return;
        }
        s->regs[reg] = val;
        break;
    }
    aspeed_vhub_update_irq(s);
}

static const MemoryRegionOps aspeed_vhub_ops = {
    .read = aspeed_vhub_read,
    .write = aspeed_vhub_write,
    .endianness = DEVICE_LITTLE_ENDIAN,
    .valid = {
        .min_access_size = 1,
        .max_access_size = 4,
    },
    .impl = {
        .min_access_size = 4,
        .max_access_size = 4,
    },
};

static void aspeed_vhub_reset_hold(Object *obj, ResetType type)
{
    AspeedVHubState *s = ASPEED_VHUB(obj);
    USBDevice *hub = aspeed_vhub_engine_dev(s, 0);
    int i;

    memset(s->regs, 0, sizeof(s->regs));
    memset(s->dev_regs, 0, sizeof(s->dev_regs));
    memset(s->port_live, 0, sizeof(s->port_live));
    for (i = 0; i < ASPEED_VHUB_MAX_EPNS; i++) {
        memset(s->epn[i].regs, 0, sizeof(s->epn[i].regs));
        s->epn[i].pkt = NULL;
        s->epn[i].desc_off = 0;
    }
    for (i = 0; i <= ASPEED_VHUB_MAX_PORTS; i++) {
        s->ep0[i] = (AspeedVHubEp0) { 0 };
    }

    /*
     * A guest reboot leaves the hub attached with no driver behind it, and
     * the rebooted host cannot enumerate it; the new driver re-attaches it
     * through UPSTREAM_CONNECT.
     */
    if (hub && hub->attached) {
        usb_device_detach(hub);
    }
}

static void aspeed_vhub_realize(DeviceState *dev, Error **errp)
{
    AspeedVHubState *s = ASPEED_VHUB(dev);
    AspeedVHubClass *k = ASPEED_VHUB_GET_CLASS(s);

    if (!s->dram_mr) {
        error_setg(errp, TYPE_ASPEED_VHUB ": 'dram' link not set");
        return;
    }
    address_space_init(&s->dram_as, s->dram_mr, "aspeed.vhub-dma");
    memory_region_init_io(&s->mmio, OBJECT(s), &aspeed_vhub_ops, s,
                          TYPE_ASPEED_VHUB, k->mmio_size);
    sysbus_init_mmio(SYS_BUS_DEVICE(dev), &s->mmio);
    sysbus_init_irq(SYS_BUS_DEVICE(dev), &s->irq);
}

static const VMStateDescription vmstate_aspeed_vhub_epn = {
    .name = TYPE_ASPEED_VHUB "/epn",
    .version_id = 1,
    .minimum_version_id = 1,
    .fields = (const VMStateField[]) {
        VMSTATE_UINT32_ARRAY(regs, AspeedVHubEpn, ASPEED_VHUB_BANK_REGS),
        VMSTATE_UINT32(desc_off, AspeedVHubEpn),
        VMSTATE_END_OF_LIST(),
    },
};

/*
 * Parked packets belong to the host controller and are not migrated; the
 * host times out and retries them.
 */
static const VMStateDescription vmstate_aspeed_vhub = {
    .name = TYPE_ASPEED_VHUB,
    .version_id = 1,
    .minimum_version_id = 1,
    .fields = (const VMStateField[]) {
        VMSTATE_UINT32_ARRAY(regs, AspeedVHubState, ASPEED_VHUB_NR_REGS),
        VMSTATE_UINT32_2DARRAY(dev_regs, AspeedVHubState,
                               ASPEED_VHUB_MAX_PORTS, ASPEED_VHUB_BANK_REGS),
        VMSTATE_STRUCT_ARRAY(epn, AspeedVHubState, ASPEED_VHUB_MAX_EPNS, 1,
                             vmstate_aspeed_vhub_epn, AspeedVHubEpn),
        VMSTATE_BOOL_ARRAY(port_live, AspeedVHubState, ASPEED_VHUB_MAX_PORTS),
        VMSTATE_END_OF_LIST(),
    },
};

static const Property aspeed_vhub_properties[] = {
    DEFINE_PROP_LINK("dram", AspeedVHubState, dram_mr, TYPE_MEMORY_REGION,
                     MemoryRegion *),
};

static void aspeed_vhub_class_init(ObjectClass *klass, const void *data)
{
    DeviceClass *dc = DEVICE_CLASS(klass);
    ResettableClass *rc = RESETTABLE_CLASS(klass);

    ASPEED_VHUB_CLASS(klass)->dma_mask = 0x7fffffff;
    dc->desc = "ASPEED USB virtual hub";
    dc->realize = aspeed_vhub_realize;
    dc->vmsd = &vmstate_aspeed_vhub;
    rc->phases.hold = aspeed_vhub_reset_hold;
    device_class_set_props(dc, aspeed_vhub_properties);
}

static void aspeed_vhub_ast2500_class_init(ObjectClass *klass,
                                           const void *data)
{
    AspeedVHubClass *k = ASPEED_VHUB_CLASS(klass);

    k->num_ports = 5;
    k->num_epns = 15;
    k->mmio_size = 0x300;
}

static void aspeed_vhub_ast2400_class_init(ObjectClass *klass,
                                           const void *data)
{
    /* Same five-port layout, but DRAM starts at 0x40000000. */
    aspeed_vhub_ast2500_class_init(klass, data);
    ASPEED_VHUB_CLASS(klass)->dma_mask = 0x3fffffff;
}

static void aspeed_vhub_ast2600_class_init(ObjectClass *klass,
                                           const void *data)
{
    AspeedVHubClass *k = ASPEED_VHUB_CLASS(klass);

    k->num_ports = 7;
    k->num_epns = 21;
    k->mmio_size = 0x350;
}

/*
 * The hub function. Its EP0 goes to the guest; its status-change endpoint
 * is answered from EP1_STS_CHG; everything else is routed by address to the
 * downstream devices, as a hub's repeater does.
 */

static void aspeed_vhub_hub_handle_reset(USBDevice *udev)
{
    AspeedVHubState *s = ASPEED_VHUB_HUB(udev)->vhub;
    AspeedVHubClass *k = ASPEED_VHUB_GET_CLASS(s);
    int n;

    /* a bus reset resets every device below the hub too */
    for (n = 0; n < k->num_ports; n++) {
        aspeed_vhub_port_disable(s, n);
    }
    aspeed_vhub_ep0_finish(s, 0, USB_RET_IOERROR);
    s->regs[R_USBSTS] |= R_USBSTS_HISPEED_MASK;
    trace_aspeed_vhub_bus_reset();
    s->regs[R_ISR] |= R_ISR_BUS_RESET_MASK;
    aspeed_vhub_update_irq(s);
}

static void aspeed_vhub_hub_handle_control(USBDevice *udev, USBPacket *p,
                                           int request, int value, int index,
                                           int length, uint8_t *data)
{
    aspeed_vhub_ep0_setup(ASPEED_VHUB_HUB(udev)->vhub, 0, udev, p, request,
                          value, index, length, data);
}

static void aspeed_vhub_hub_handle_data(USBDevice *udev, USBPacket *p)
{
    AspeedVHubState *s = ASPEED_VHUB_HUB(udev)->vhub;
    uint32_t ctrl = s->regs[R_EP1_CTRL];
    uint8_t bitmap = s->regs[R_EP1_STS_CHG];

    if (p->pid != USB_TOKEN_IN || p->ep->nr != 1 ||
        FIELD_EX32(ctrl, EP1_CTRL, STALL)) {
        p->status = USB_RET_STALL;
        return;
    }
    if (!FIELD_EX32(ctrl, EP1_CTRL, ENABLE) || !bitmap || !p->iov.size) {
        p->status = USB_RET_NAK;
        return;
    }
    usb_packet_copy(p, &bitmap, 1);
}

static void aspeed_vhub_cancel(AspeedVHubState *s, USBPacket *p)
{
    int i;

    for (i = 0; i <= ASPEED_VHUB_MAX_PORTS; i++) {
        if (s->ep0[i].packet == p) {
            s->ep0[i].packet = NULL;
        }
    }
    for (i = 0; i < ASPEED_VHUB_MAX_EPNS; i++) {
        if (s->epn[i].pkt == p) {
            s->epn[i].pkt = NULL;
        }
    }
}

static void aspeed_vhub_hub_cancel_packet(USBDevice *udev, USBPacket *p)
{
    aspeed_vhub_cancel(ASPEED_VHUB_HUB(udev)->vhub, p);
}

static USBDevice *aspeed_vhub_hub_find_device(USBDevice *udev, uint8_t addr)
{
    AspeedVHubHub *hub = ASPEED_VHUB_HUB(udev);
    AspeedVHubClass *k = ASPEED_VHUB_GET_CLASS(hub->vhub);
    USBDevice *dev;
    int n;

    for (n = 0; n < k->num_ports; n++) {
        if (!hub->vhub->port_live[n]) {
            continue;
        }
        dev = usb_find_device(&hub->ports[n], addr);
        if (dev) {
            return dev;
        }
    }
    return NULL;
}

static void aspeed_vhub_hub_attach(USBPort *port)
{
}

static void aspeed_vhub_hub_detach(USBPort *port)
{
}

static void aspeed_vhub_hub_child_detach(USBPort *port, USBDevice *child)
{
    USBDevice *udev = port->opaque;

    udev->port->ops->child_detach(udev->port, child);
}

static void aspeed_vhub_hub_wakeup(USBPort *port)
{
    USBDevice *udev = port->opaque;

    if (udev->port->ops->wakeup) {
        udev->port->ops->wakeup(udev->port);
    }
}

static void aspeed_vhub_hub_complete(USBPort *port, USBPacket *p)
{
    USBDevice *udev = port->opaque;

    /* packet->owner is cleared already, so call upstream directly */
    udev->port->ops->complete(udev->port, p);
}

static USBPortOps aspeed_vhub_hub_port_ops = {
    .attach = aspeed_vhub_hub_attach,
    .detach = aspeed_vhub_hub_detach,
    .child_detach = aspeed_vhub_hub_child_detach,
    .wakeup = aspeed_vhub_hub_wakeup,
    .complete = aspeed_vhub_hub_complete,
};

static void aspeed_vhub_hub_realize(USBDevice *udev, Error **errp)
{
    AspeedVHubHub *hub = ASPEED_VHUB_HUB(udev);
    USBBus *bus = usb_bus_from_device(udev);
    AspeedVHubClass *k;
    AspeedVHubPort *port;
    char name[16];
    int n;

    if (!hub->vhub) {
        error_setg(errp, TYPE_ASPEED_VHUB_HUB ": 'vhub' link is not set");
        return;
    }
    if (hub->vhub->hub) {
        error_setg(errp, TYPE_ASPEED_VHUB_HUB ": the vhub already has a hub");
        return;
    }
    if (udev->port->hubcount == 5) {
        error_setg(errp, TYPE_ASPEED_VHUB_HUB ": usb hub chain too deep");
        return;
    }

    udev->auto_attach = 0;
    udev->speed = USB_SPEED_HIGH;
    udev->speedmask = USB_SPEED_MASK_HIGH;

    k = ASPEED_VHUB_GET_CLASS(hub->vhub);
    for (n = 0; n < k->num_ports; n++) {
        usb_register_port(bus, &hub->ports[n], udev, n,
                          &aspeed_vhub_hub_port_ops, USB_SPEED_MASK_HIGH);
        usb_port_location(&hub->ports[n], udev->port, n + 1);

        port = ASPEED_VHUB_PORT(qdev_new(TYPE_ASPEED_VHUB_PORT));
        port->vhub = hub->vhub;
        port->index = n;
        qdev_prop_set_string(DEVICE(port), "port", hub->ports[n].path);
        snprintf(name, sizeof(name), "port%d", n + 1);
        object_property_add_child(OBJECT(hub), name, OBJECT(port));
        usb_realize_and_unref(USB_DEVICE(port), bus, &error_abort);
        hub->port_dev[n] = port;
    }
    hub->vhub->hub = hub;
}

static void aspeed_vhub_hub_unrealize(USBDevice *udev)
{
    AspeedVHubHub *hub = ASPEED_VHUB_HUB(udev);
    AspeedVHubClass *k = ASPEED_VHUB_GET_CLASS(hub->vhub);
    USBBus *bus = usb_bus_from_device(udev);
    int n;

    /* nothing may stay parked for devices that are about to go away */
    for (n = 0; n < k->num_ports; n++) {
        aspeed_vhub_port_disable(hub->vhub, n);
    }
    aspeed_vhub_abort(hub->vhub, NULL);
    for (n = 0; n < k->num_ports; n++) {
        usb_unregister_port(bus, &hub->ports[n]);
        hub->port_dev[n] = NULL;
    }
    hub->vhub->hub = NULL;
}

static const VMStateDescription vmstate_aspeed_vhub_usbdev = {
    .name = TYPE_ASPEED_VHUB "-usbdev",
    .version_id = 1,
    .minimum_version_id = 1,
    .fields = (const VMStateField[]) {
        VMSTATE_USB_DEVICE(parent_obj, AspeedVHubHub),
        VMSTATE_END_OF_LIST(),
    },
};

static const Property aspeed_vhub_hub_properties[] = {
    DEFINE_PROP_LINK("vhub", AspeedVHubHub, vhub, TYPE_ASPEED_VHUB,
                     AspeedVHubState *),
};

static void aspeed_vhub_hub_class_init(ObjectClass *klass, const void *data)
{
    DeviceClass *dc = DEVICE_CLASS(klass);
    USBDeviceClass *uc = USB_DEVICE_CLASS(klass);

    dc->desc = "ASPEED USB virtual hub function";
    dc->vmsd = &vmstate_aspeed_vhub_usbdev;
    set_bit(DEVICE_CATEGORY_BRIDGE, dc->categories);
    uc->product_desc = "ASPEED vHub";
    uc->realize = aspeed_vhub_hub_realize;
    uc->unrealize = aspeed_vhub_hub_unrealize;
    uc->find_device = aspeed_vhub_hub_find_device;
    uc->handle_reset = aspeed_vhub_hub_handle_reset;
    uc->handle_control = aspeed_vhub_hub_handle_control;
    uc->handle_data = aspeed_vhub_hub_handle_data;
    uc->cancel_packet = aspeed_vhub_hub_cancel_packet;
    device_class_set_props(dc, aspeed_vhub_hub_properties);
}

/* A downstream device: EP0 and the pool endpoints bound to its index */

static int aspeed_vhub_find_epn(AspeedVHubState *s, int n, USBPacket *p)
{
    AspeedVHubClass *k = ASPEED_VHUB_GET_CLASS(s);
    bool out = p->pid == USB_TOKEN_OUT;
    uint32_t cfg;
    int i;

    for (i = 0; i < k->num_epns; i++) {
        cfg = s->epn[i].regs[R_EP_CONFIG];
        if (FIELD_EX32(cfg, EP_CONFIG, ENABLE) &&
            FIELD_EX32(cfg, EP_CONFIG, DEV) == n + 1 &&
            FIELD_EX32(cfg, EP_CONFIG, EP_NUM) == p->ep->nr &&
            FIELD_EX32(cfg, EP_CONFIG, DIR_OUT) == out) {
            return i;
        }
    }
    return -1;
}

static void aspeed_vhub_port_handle_reset(USBDevice *udev)
{
    AspeedVHubPort *port = ASPEED_VHUB_PORT(udev);

    aspeed_vhub_abort(port->vhub, udev);
}

static void aspeed_vhub_port_handle_control(USBDevice *udev, USBPacket *p,
                                            int request, int value, int index,
                                            int length, uint8_t *data)
{
    AspeedVHubPort *port = ASPEED_VHUB_PORT(udev);

    aspeed_vhub_ep0_setup(port->vhub, port->index + 1, udev, p, request,
                          value, index, length, data);
}

static void aspeed_vhub_port_handle_data(USBDevice *udev, USBPacket *p)
{
    AspeedVHubPort *port = ASPEED_VHUB_PORT(udev);
    AspeedVHubState *s = port->vhub;
    int i = aspeed_vhub_find_epn(s, port->index, p);

    trace_aspeed_vhub_handle_data(port->index, p->ep->nr,
                                  p->pid == USB_TOKEN_OUT, p->iov.size, i);
    if (i < 0 || FIELD_EX32(s->epn[i].regs[R_EP_CONFIG], EP_CONFIG, STALL)) {
        p->status = USB_RET_STALL;
        return;
    }
    if (FIELD_EX32(s->epn[i].regs[R_EP_CONFIG], EP_CONFIG, TYPE) ==
        EP_TYPE_ISO) {
        qemu_log_mask(LOG_UNIMP, "%s: isochronous ep %d\n", __func__, i);
        p->status = USB_RET_STALL;
        return;
    }
    if (!aspeed_vhub_epn_ready(s, &s->epn[i])) {
        /*
         * Park rather than NAK: a NAK makes the host retry slowly, and the
         * guest's kick completes the packet as soon as data is there.
         */
        s->epn[i].pkt = p;
        p->status = USB_RET_ASYNC;
        return;
    }
    switch (aspeed_vhub_epn_xfer(s, i, p)) {
    case VHUB_XFER_DONE:
        p->status = USB_RET_SUCCESS;
        break;
    case VHUB_XFER_MORE:
        s->epn[i].pkt = p;
        p->status = USB_RET_ASYNC;
        break;
    case VHUB_XFER_ERROR:
        p->status = USB_RET_IOERROR;
        break;
    }
}

static void aspeed_vhub_port_cancel_packet(USBDevice *udev, USBPacket *p)
{
    aspeed_vhub_cancel(ASPEED_VHUB_PORT(udev)->vhub, p);
}

static void aspeed_vhub_port_realize(USBDevice *udev, Error **errp)
{
    udev->speed = USB_SPEED_HIGH;
    udev->speedmask = USB_SPEED_MASK_HIGH;
}

static const VMStateDescription vmstate_aspeed_vhub_port = {
    .name = TYPE_ASPEED_VHUB_PORT,
    .version_id = 1,
    .minimum_version_id = 1,
    .fields = (const VMStateField[]) {
        VMSTATE_USB_DEVICE(parent_obj, AspeedVHubPort),
        VMSTATE_END_OF_LIST(),
    },
};

static void aspeed_vhub_port_class_init(ObjectClass *klass, const void *data)
{
    DeviceClass *dc = DEVICE_CLASS(klass);
    USBDeviceClass *uc = USB_DEVICE_CLASS(klass);

    dc->desc = "ASPEED USB virtual hub downstream device";
    dc->vmsd = &vmstate_aspeed_vhub_port;
    /* Reason: created by aspeed.vhub-hub, one per downstream port */
    dc->user_creatable = false;
    uc->product_desc = "ASPEED vHub device";
    uc->realize = aspeed_vhub_port_realize;
    uc->handle_reset = aspeed_vhub_port_handle_reset;
    uc->handle_control = aspeed_vhub_port_handle_control;
    uc->handle_data = aspeed_vhub_port_handle_data;
    uc->cancel_packet = aspeed_vhub_port_cancel_packet;
}

static const TypeInfo aspeed_vhub_types[] = {
    {
        .name          = TYPE_ASPEED_VHUB,
        .parent        = TYPE_SYS_BUS_DEVICE,
        .instance_size = sizeof(AspeedVHubState),
        .class_size    = sizeof(AspeedVHubClass),
        .class_init    = aspeed_vhub_class_init,
        .abstract      = true,
    },
    {
        .name          = TYPE_ASPEED_VHUB_AST2400,
        .parent        = TYPE_ASPEED_VHUB,
        .class_init    = aspeed_vhub_ast2400_class_init,
    },
    {
        .name          = TYPE_ASPEED_VHUB_AST2500,
        .parent        = TYPE_ASPEED_VHUB,
        .class_init    = aspeed_vhub_ast2500_class_init,
    },
    {
        .name          = TYPE_ASPEED_VHUB_AST2600,
        .parent        = TYPE_ASPEED_VHUB,
        .class_init    = aspeed_vhub_ast2600_class_init,
    },
    {
        .name          = TYPE_ASPEED_VHUB_HUB,
        .parent        = TYPE_USB_DEVICE,
        .instance_size = sizeof(AspeedVHubHub),
        .class_init    = aspeed_vhub_hub_class_init,
    },
    {
        .name          = TYPE_ASPEED_VHUB_PORT,
        .parent        = TYPE_USB_DEVICE,
        .instance_size = sizeof(AspeedVHubPort),
        .class_init    = aspeed_vhub_port_class_init,
    },
};

DEFINE_TYPES(aspeed_vhub_types)
