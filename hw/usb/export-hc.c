/*
 * USB export host controller
 *
 * A device with no registers that owns a private USB bus with one root port and
 * plays the host for whatever is plugged into it: it assigns addresses,
 * resets devices and runs their transfers.  It has no guest-visible
 * registers; its users are export channels such as usb-redir-export.
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#include "qemu/osdep.h"
#include "qapi/error.h"
#include "qemu/bitmap.h"
#include "qemu/bswap.h"
#include "qemu/cutils.h"
#include "qemu/main-loop.h"
#include "qemu/module.h"
#include "hw/core/qdev-properties.h"
#include "migration/vmstate.h"
#include "hw/usb/export.h"
#include "trace.h"

static void usb_export_xfer_finish(USBExportXfer *x, int status)
{
    USBExportHC *hc = x->hc;

    assert(x->state == USB_EXPORT_XFER_ACTIVE);
    timer_del(x->retry);
    x->packet.status = status;
    QTAILQ_REMOVE(&hc->active, x, next);
    QTAILQ_INSERT_TAIL(&hc->done, x, next);
    x->state = USB_EXPORT_XFER_DONE;
    qemu_bh_schedule(hc->done_bh);
}

static void usb_export_done_bh(void *opaque)
{
    USBExportHC *hc = opaque;
    USBExportXfer *x;

    while ((x = QTAILQ_FIRST(&hc->done))) {
        QTAILQ_REMOVE(&hc->done, x, next);
        x->state = USB_EXPORT_XFER_IDLE;
        trace_usb_export_xfer_done(x->addr, x->ep, x->packet.status,
                                   x->packet.actual_length);
        x->done(x);
    }
}

static USBDevice *usb_export_hub_child(USBExportHC *hc, int p);

static void usb_export_xfer_run(USBExportXfer *x)
{
    USBExportHC *hc = x->hc;
    USBDevice *dev;
    USBPacket *p = &x->packet;
    bool in;

    /*
     * An unexported sibling can also be at address zero. Route SET_ADDRESS
     * only to the port we reset, including on retries.
     */
    if (x == &hc->reset_xfer && hc->hub_address_port) {
        dev = usb_export_hub_child(hc, hc->hub_address_port);
        if (dev && (dev->state != USB_STATE_DEFAULT || dev->addr != 0)) {
            dev = NULL;
        }
    } else {
        dev = usb_find_device(&hc->root, x->addr);
    }
    if (!dev) {
        usb_export_xfer_finish(x, USB_RET_NODEV);
        return;
    }
    if (x->ep & 0x0f) {
        in = x->ep & USB_DIR_IN;
    } else {
        in = x->setup[0] & USB_DIR_IN;
        /* An all-zero setup would read as no setup at all */
        if (!ldq_le_p(x->setup)) {
            usb_export_xfer_finish(x, USB_RET_STALL);
            return;
        }
    }
    usb_packet_setup(p, in ? USB_TOKEN_IN : USB_TOKEN_OUT,
                     usb_ep_get(dev, in ? USB_TOKEN_IN : USB_TOKEN_OUT,
                                x->ep & 0x0f),
                     0, ++hc->packet_id, false, false);
    usb_packet_addbuf(p, x->buf, x->len);
    if (!(x->ep & 0x0f)) {
        p->parameter = ldq_le_p(x->setup);
    }
    usb_handle_packet(dev, p);
    if (p->status == USB_RET_ASYNC) {
        usb_device_flush_ep_queue(dev, p->ep);
    } else if (p->status == USB_RET_NAK) {
        timer_mod(x->retry,
                  qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL) + x->retry_ns);
    } else {
        usb_export_xfer_finish(x, p->status);
    }
}

static void usb_export_xfer_retry(void *opaque)
{
    USBExportXfer *x = opaque;

    if (x->state == USB_EXPORT_XFER_ACTIVE &&
        !usb_packet_is_inflight(&x->packet)) {
        usb_export_xfer_run(x);
    }
}

void usb_export_xfer_init(USBExportXfer *x, USBExportHC *hc,
                          USBExportXferDone *done)
{
    memset(x, 0, sizeof(*x));
    usb_packet_init(&x->packet);
    x->hc = hc;
    x->done = done;
    x->retry = timer_new_ns(QEMU_CLOCK_VIRTUAL, usb_export_xfer_retry, x);
}

void usb_export_xfer_cleanup(USBExportXfer *x)
{
    usb_export_xfer_cancel(x);
    timer_free(x->retry);
    usb_packet_cleanup(&x->packet);
}

void usb_export_xfer_submit(USBExportXfer *x, uint8_t addr, uint8_t ep,
                            uint8_t *buf, uint32_t len, int64_t retry_ns)
{
    assert(x->state == USB_EXPORT_XFER_IDLE);
    x->addr = addr;
    x->ep = ep;
    x->buf = buf;
    x->len = len;
    x->retry_ns = retry_ns;
    x->state = USB_EXPORT_XFER_ACTIVE;
    QTAILQ_INSERT_TAIL(&x->hc->active, x, next);
    trace_usb_export_xfer_submit(addr, ep, len);
    usb_export_xfer_run(x);
}

void usb_export_xfer_cancel(USBExportXfer *x)
{
    USBExportHC *hc = x->hc;

    switch (x->state) {
    case USB_EXPORT_XFER_IDLE:
        return;
    case USB_EXPORT_XFER_ACTIVE:
        timer_del(x->retry);
        if (usb_packet_is_inflight(&x->packet)) {
            usb_cancel_packet(&x->packet);
        }
        QTAILQ_REMOVE(&hc->active, x, next);
        break;
    case USB_EXPORT_XFER_DONE:
        QTAILQ_REMOVE(&hc->done, x, next);
        break;
    }
    x->state = USB_EXPORT_XFER_IDLE;
}

/*
 * Fails the transfers to @dev, or to every device if @dev is NULL.
 * Devices drop parked packets on reset and detach without completing
 * them, so this must run first.
 */
static void usb_export_fail(USBExportHC *hc, USBDevice *dev, int status)
{
    USBExportXfer *x, *next;

    QTAILQ_FOREACH_SAFE(x, &hc->active, next, next) {
        if (dev && x->packet.ep->dev != dev) {
            continue;
        }
        if (usb_packet_is_inflight(&x->packet)) {
            usb_cancel_packet(&x->packet);
        }
        usb_export_xfer_finish(x, status);
    }
}

static void usb_export_hub_step(USBExportHC *hc);
static int usb_export_hub_port(const char *path);

static void usb_export_notify_bh(void *opaque)
{
    USBExportHC *hc = opaque;
    USBExportWatch *w, *next;

    usb_export_hub_step(hc);
    QTAILQ_FOREACH_SAFE(w, &hc->watches, next, next) {
        w->changed(w->opaque);
    }
}

static uint8_t usb_export_alloc_addr(USBExportHC *hc)
{
    unsigned long a = find_next_zero_bit(hc->addrs, 128, 1);

    if (a >= 128) {
        return 0;
    }
    set_bit(a, hc->addrs);
    return a;
}

bool usb_export_hc_watch(USBExportHC *hc, USBExportWatch *w, Error **errp)
{
    USBExportWatch *o;

    if (strcmp(w->path, hc->root.path) && !usb_export_hub_port(w->path)) {
        error_setg(errp, "port %s is not 1 or 1.1 to 1.%d", w->path,
                   USB_EXPORT_HUB_PORTS);
        return false;
    }
    QTAILQ_FOREACH(o, &hc->watches, next) {
        if (!strcmp(o->path, w->path)) {
            error_setg(errp, "port %s is already exported", w->path);
            return false;
        }
        if (!usb_export_hub_port(o->path) != !usb_export_hub_port(w->path)) {
            error_setg(errp, "port %s and port %s cannot both be exported",
                       o->path, w->path);
            return false;
        }
    }
    w->addr = usb_export_alloc_addr(hc);
    if (!w->addr) {
        error_setg(errp, "no USB address left");
        return false;
    }
    w->reset_queued = false;
    QTAILQ_INSERT_TAIL(&hc->watches, w, next);
    qemu_bh_schedule(hc->notify_bh);
    return true;
}

void usb_export_hc_unwatch(USBExportHC *hc, USBExportWatch *w)
{
    usb_export_hc_reset_cancel(hc, w);
    clear_bit(w->addr, hc->addrs);
    QTAILQ_REMOVE(&hc->watches, w, next);
    usb_export_hub_step(hc);
}

static void usb_export_reset_next(USBExportHC *hc);
static void usb_export_reset_later(USBExportHC *hc, bool ok);

static void usb_export_reset_finish(USBExportHC *hc, bool ok)
{
    USBExportResetDone *done = hc->reset_done;

    hc->hub_address_port = 0;
    hc->resetting = NULL;
    hc->reset_done = NULL;
    if (done) {
        done(hc->reset_opaque, ok);
    }
    usb_export_reset_next(hc);
    /* A downstream reset suspends hub polling. Resume for later hotplug. */
    usb_export_hub_step(hc);
}

static void usb_export_address_done(void *opaque)
{
    usb_export_reset_finish(opaque, true);
}

static void usb_export_reset_xfer_done(USBExportXfer *x)
{
    if (x->packet.status != USB_RET_SUCCESS) {
        usb_export_reset_finish(x->hc, false);
        return;
    }
    /* USB 2.0 address recovery before the first descriptor request. */
    timer_mod(x->hc->address_timer,
              qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL) + 2 * SCALE_MS);
}

static void usb_export_reset_bh(void *opaque)
{
    USBExportHC *hc = opaque;

    usb_export_reset_finish(hc, hc->reset_ok);
}

/* Finishes the current reset from a bottom half, as transfers do */
static void usb_export_reset_later(USBExportHC *hc, bool ok)
{
    hc->reset_ok = ok;
    qemu_bh_schedule(hc->reset_bh);
}

/*
 * The hub driver: USB 2.0 chapter 11, one level deep.  The hub on the
 * root port is enumerated while a user of one of its ports is active,
 * and reset when the last one goes, as a host leaving the bus would.
 */

#define PORT_STAT_CONNECTION    0x0001
#define PORT_STAT_ENABLE        0x0002
#define PORT_STAT_RESET         0x0010
#define PORT_STAT_LOW_SPEED     0x0200
#define PORT_STAT_HIGH_SPEED    0x0400
#define PORT_RESET              4
#define PORT_POWER              8
#define PORT_C_CONNECTION       16
#define HUB_POLL_NS             (8 * SCALE_MS)
#define HUB_RESET_POLLS         500

enum {
    HUB_IDLE,
    HUB_RESET_RECOVERY,
    HUB_ADDRESS_RECOVERY,
    HUB_STARTING,
    HUB_RUNNING,
    HUB_FAILED,
};

enum {
    OP_SET_ADDRESS,
    OP_DEVICE,
    OP_CONFIG,
    OP_HUB_DESC,
    OP_POWER,
    OP_STATUS,
    OP_CLEAR,
    OP_RESET,
};

/* The hub port of @path ("1.<n>"), or 0 */
static int usb_export_hub_port(const char *path)
{
    unsigned long n;
    const char *end;

    if (strncmp(path, "1.", 2) || qemu_strtoul(path + 2, &end, 10, &n) ||
        *end || n < 1 || n > USB_EXPORT_HUB_PORTS) {
        return 0;
    }
    return n;
}

static bool usb_export_hub_wanted(USBExportHC *hc)
{
    USBExportWatch *w;

    QTAILQ_FOREACH(w, &hc->watches, next) {
        if (w->active && usb_export_hub_port(w->path)) {
            return true;
        }
    }
    return false;
}

static void usb_export_hub_ctl(USBExportHC *hc, int op, int port,
                               uint8_t type, uint8_t req, uint16_t value,
                               uint16_t len)
{
    uint8_t *setup = hc->hub_ctl.setup;

    hc->hub_ctl_op = op;
    hc->hub_ctl_port = port;
    setup[0] = type;
    setup[1] = req;
    stw_le_p(setup + 2, value);
    stw_le_p(setup + 4, port);
    stw_le_p(setup + 6, len);
    usb_export_xfer_submit(&hc->hub_ctl, op == OP_SET_ADDRESS ? 0 :
                           hc->hub_addr, 0, hc->hub_buf, len, SCALE_MS);
}

static void usb_export_hub_stop(USBExportHC *hc, bool reset)
{
    USBDevice *dev = hc->root.dev;

    if (hc->hub_state == HUB_IDLE) {
        return;
    }
    trace_usb_export_hub_stop(reset);
    usb_export_xfer_cancel(&hc->hub_ctl);
    usb_export_xfer_cancel(&hc->hub_int);
    timer_del(hc->hub_timer);
    if (hc->hub_reset_port) {
        hc->hub_reset_port = 0;
        usb_export_reset_later(hc, false);
    }
    clear_bit(hc->hub_addr, hc->addrs);
    hc->hub_state = HUB_IDLE;
    hc->hub_ports = 0;
    hc->hub_dirty = 0;
    hc->next_poll_ns = 0;
    memset(hc->hub_status, 0, sizeof(hc->hub_status));
    memset(hc->hub_change, 0, sizeof(hc->hub_change));
    if (reset && dev && dev->attached) {
        usb_export_fail(hc, NULL, USB_RET_IOERROR);
        usb_device_reset(dev);
    }
    qemu_bh_schedule(hc->notify_bh);
}

static void usb_export_hub_int(USBExportHC *hc)
{
    usb_export_xfer_submit(&hc->hub_int, hc->hub_addr, USB_DIR_IN | 1,
                           hc->hub_int_buf, DIV_ROUND_UP(hc->hub_ports + 1, 8),
                           HUB_POLL_NS);
}

static void usb_export_hub_int_done(USBExportXfer *x)
{
    USBExportHC *hc = x->hc;
    uint32_t bits;

    if (hc->hub_state != HUB_RUNNING) {
        return;
    }
    if (x->packet.status == USB_RET_SUCCESS) {
        /* Firmware can leave a change bit set for several USB frames. */
        hc->next_poll_ns = qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL) + HUB_POLL_NS;
        bits = hc->hub_int_buf[0] | hc->hub_int_buf[1] << 8;
        hc->hub_dirty |= (bits >> 1) & MAKE_64BIT_MASK(0, hc->hub_ports);
    }
    usb_export_hub_step(hc);
}

static void usb_export_hub_timer(void *opaque)
{
    USBExportHC *hc = opaque;

    if (hc->hub_state == HUB_RESET_RECOVERY) {
        hc->hub_state = HUB_STARTING;
        usb_export_hub_ctl(hc, OP_SET_ADDRESS, 0, 0x00, 5, hc->hub_addr, 0);
        return;
    }
    if (hc->hub_state == HUB_ADDRESS_RECOVERY) {
        hc->hub_state = HUB_STARTING;
        usb_export_hub_ctl(hc, OP_DEVICE, 0, 0x80, 6, USB_DT_DEVICE << 8, 18);
        return;
    }
    if (hc->hub_reset_port) {
        hc->hub_dirty |= 1 << (hc->hub_reset_port - 1);
    }
    usb_export_hub_step(hc);
}

static void usb_export_hub_fail(USBExportHC *hc)
{
    trace_usb_export_hub_failed(hc->hub_ctl_op);
    usb_export_hub_stop(hc, false);
    hc->hub_state = HUB_FAILED;
}

static void usb_export_hub_ctl_done(USBExportXfer *x)
{
    USBExportHC *hc = x->hc;
    int p = hc->hub_ctl_port, len = x->packet.actual_length;
    uint8_t *d = hc->hub_buf;
    uint16_t old;

    if (x->packet.status != USB_RET_SUCCESS) {
        usb_export_hub_fail(hc);
        return;
    }
    switch (hc->hub_ctl_op) {
    case OP_SET_ADDRESS:
        hc->hub_state = HUB_ADDRESS_RECOVERY;
        timer_mod(hc->hub_timer,
                  qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL) + 2 * SCALE_MS);
        return;
    case OP_DEVICE:
        if (len != 18 || d[1] != USB_DT_DEVICE || d[4] != USB_CLASS_HUB) {
            usb_export_hub_fail(hc);
            return;
        }
        usb_export_hub_ctl(hc, OP_CONFIG, 0, 0x00, 9, 1, 0);
        return;
    case OP_CONFIG:
        usb_export_hub_ctl(hc, OP_HUB_DESC, 0, 0xa0, 6, 0x29 << 8,
                           sizeof(hc->hub_buf));
        return;
    case OP_HUB_DESC:
        if (len < 3 || d[1] != 0x29 || !d[2]) {
            usb_export_hub_fail(hc);
            return;
        }
        hc->hub_ports = MIN(d[2], USB_EXPORT_HUB_PORTS);
        usb_export_hub_ctl(hc, OP_POWER, 1, 0x23, 3, PORT_POWER, 0);
        return;
    case OP_POWER:
        if (p < hc->hub_ports) {
            usb_export_hub_ctl(hc, OP_POWER, p + 1, 0x23, 3, PORT_POWER, 0);
            return;
        }
        hc->hub_state = HUB_RUNNING;
        hc->hub_dirty = MAKE_64BIT_MASK(0, hc->hub_ports);
        trace_usb_export_hub_running(hc->hub_ports);
        break;
    case OP_STATUS:
        if (len != 4) {
            usb_export_hub_fail(hc);
            return;
        }
        old = hc->hub_status[p];
        hc->hub_status[p] = lduw_le_p(d);
        hc->hub_change[p] = lduw_le_p(d + 2);
        trace_usb_export_hub_port(p, hc->hub_status[p], hc->hub_change[p]);
        if ((old ^ hc->hub_status[p]) &
            (PORT_STAT_CONNECTION | PORT_STAT_ENABLE)) {
            qemu_bh_schedule(hc->notify_bh);
        }
        break;
    case OP_CLEAR:
        hc->hub_change[p] &= ~(1 << (x->setup[2] - PORT_C_CONNECTION));
        break;
    case OP_RESET:
        hc->hub_dirty |= 1 << (p - 1);
        break;
    }
    usb_export_hub_step(hc);
}

static void usb_export_hub_start(USBExportHC *hc)
{
    hc->hub_addr = usb_export_alloc_addr(hc);
    if (!hc->hub_addr) {
        hc->hub_state = HUB_FAILED;
        return;
    }
    hc->hub_state = HUB_STARTING;
    trace_usb_export_hub_start(hc->hub_addr);
    usb_export_fail(hc, NULL, USB_RET_IOERROR);
    usb_device_reset(hc->root.dev);
    /* Let the firmware service its reset IRQ before the first SETUP. */
    hc->hub_state = HUB_RESET_RECOVERY;
    timer_mod(hc->hub_timer,
              qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL) + 20 * SCALE_MS);
}

/* The port reset a user asked for: reset, wait for enable, address */
static void usb_export_hub_reset_step(USBExportHC *hc)
{
    static const uint8_t set_address[8] = { 0x00, 5 };
    int p = hc->hub_reset_port;
    uint16_t st = hc->hub_status[p];

    if (!(st & PORT_STAT_CONNECTION)) {
        hc->hub_reset_port = 0;
        usb_export_reset_later(hc, false);
        return;
    }
    if (!hc->hub_reset_sent) {
        hc->hub_reset_sent = true;
        usb_export_hub_ctl(hc, OP_RESET, p, 0x23, 3, PORT_RESET, 0);
        return;
    }
    if (!(st & PORT_STAT_ENABLE) || (st & PORT_STAT_RESET)) {
        if (++hc->hub_reset_polls > HUB_RESET_POLLS) {
            hc->hub_reset_port = 0;
            usb_export_reset_later(hc, false);
            return;
        }
        timer_mod(hc->hub_timer,
                  qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL) + SCALE_MS);
        return;
    }
    hc->hub_reset_port = 0;
    if (!hc->resetting->reset_address) {
        usb_export_reset_later(hc, true);
        return;
    }
    memcpy(hc->reset_xfer.setup, set_address, 8);
    hc->reset_xfer.setup[2] = hc->resetting->addr;
    hc->hub_address_port = p;
    usb_export_xfer_submit(&hc->reset_xfer, 0, 0, NULL, 0, SCALE_MS);
}

static void usb_export_hub_step(USBExportHC *hc)
{
    USBDevice *root = hc->root.dev;
    int p;

    if (hc->hub_state != HUB_IDLE && !usb_export_hub_wanted(hc)) {
        usb_export_hub_stop(hc, true);
        return;
    }
    if (hc->hub_ctl.state != USB_EXPORT_XFER_IDLE) {
        return;
    }
    switch (hc->hub_state) {
    case HUB_IDLE:
        if (usb_export_hub_wanted(hc) && root && root->attached) {
            usb_export_hub_start(hc);
        }
        return;
    case HUB_RUNNING:
        break;
    default:
        return;
    }
    /* Changes are acknowledged before more status is read */
    for (p = 1; p <= hc->hub_ports; p++) {
        if (hc->hub_change[p] & 0x1f) {
            usb_export_hub_ctl(hc, OP_CLEAR, p, 0x23, 1, PORT_C_CONNECTION +
                               ctz32(hc->hub_change[p] & 0x1f), 0);
            return;
        }
    }
    if (hc->hub_dirty) {
        p = ctz32(hc->hub_dirty) + 1;
        hc->hub_dirty &= ~(1 << (p - 1));
        usb_export_hub_ctl(hc, OP_STATUS, p, 0xa3, 0, 0, 4);
        return;
    }
    if (hc->hub_reset_port && !timer_pending(hc->hub_timer)) {
        usb_export_hub_reset_step(hc);
        return;
    }
    /* The status-change endpoint is polled only while nothing is pending */
    if (hc->hub_int.state == USB_EXPORT_XFER_IDLE && !hc->hub_reset_port) {
        if (hc->next_poll_ns > qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL)) {
            timer_mod(hc->hub_timer, hc->next_poll_ns);
        } else {
            usb_export_hub_int(hc);
        }
    }
}

void usb_export_hc_set_active(USBExportHC *hc, USBExportWatch *w, bool on)
{
    w->active = on;
    usb_export_hub_step(hc);
}

static USBDevice *usb_export_hub_child(USBExportHC *hc, int p)
{
    g_autofree char *path = g_strdup_printf("1.%d", p);
    USBPort *port;

    if (hc->hub_state != HUB_RUNNING || p > hc->hub_ports ||
        !(hc->hub_status[p] & PORT_STAT_CONNECTION)) {
        return NULL;
    }
    QTAILQ_FOREACH(port, &hc->bus.used, next) {
        if (!strcmp(port->path, path) && port->dev->attached) {
            return port->dev;
        }
    }
    return NULL;
}


USBDevice *usb_export_hc_find(USBExportHC *hc, const char *path)
{
    USBDevice *dev = hc->root.dev;
    int p = usb_export_hub_port(path);

    if (p) {
        return usb_export_hub_child(hc, p);
    }
    if (!dev || !dev->attached || strcmp(path, hc->root.path)) {
        return NULL;
    }
    return dev;
}

/*
 * A virtual hub can present devices of different speeds on the same port.
 * Its guest reports the current speed in the USB 2.0 port status.
 */
int usb_export_hc_speed(USBExportHC *hc, USBDevice *dev)
{
    int p = usb_export_hub_port(dev->port->path);

    if (!p) {
        return dev->speed;
    }
    if (hc->hub_status[p] & PORT_STAT_LOW_SPEED) {
        return USB_SPEED_LOW;
    }
    return hc->hub_status[p] & PORT_STAT_HIGH_SPEED ?
           USB_SPEED_HIGH : USB_SPEED_FULL;
}

static void usb_export_reset_next(USBExportHC *hc)
{
    static const uint8_t set_address[8] = { 0x00, 5 };
    USBExportWatch *w;
    USBDevice *dev;

    w = QTAILQ_FIRST(&hc->resets);
    if (hc->resetting || !w) {
        return;
    }
    QTAILQ_REMOVE(&hc->resets, w, reset_next);
    w->reset_queued = false;
    hc->resetting = w;
    hc->reset_done = w->reset_done;
    hc->reset_opaque = w->opaque;
    dev = usb_export_hc_find(hc, w->path);
    if (!dev) {
        usb_export_reset_later(hc, false);
        return;
    }
    trace_usb_export_reset(w->path);
    if (usb_export_hub_port(w->path)) {
        usb_export_fail(hc, dev, USB_RET_IOERROR);
        hc->hub_reset_port = usb_export_hub_port(w->path);
        hc->hub_reset_sent = false;
        hc->hub_reset_polls = 0;
        usb_export_hub_step(hc);
        return;
    }
    usb_export_fail(hc, NULL, USB_RET_IOERROR);
    usb_device_reset(dev);
    if (!w->reset_address) {
        usb_export_reset_later(hc, true);
        return;
    }
    memcpy(hc->reset_xfer.setup, set_address, 8);
    hc->reset_xfer.setup[2] = w->addr;
    usb_export_xfer_submit(&hc->reset_xfer, 0, 0, NULL, 0, SCALE_MS);
}

void usb_export_hc_reset(USBExportHC *hc, USBExportWatch *w, bool address,
                         USBExportResetDone *done)
{
    usb_export_hc_reset_cancel(hc, w);
    w->reset_address = address;
    w->reset_done = done;
    w->reset_queued = true;
    QTAILQ_INSERT_TAIL(&hc->resets, w, reset_next);
    usb_export_reset_next(hc);
}

void usb_export_hc_reset_cancel(USBExportHC *hc, USBExportWatch *w)
{
    if (w->reset_queued) {
        QTAILQ_REMOVE(&hc->resets, w, reset_next);
        w->reset_queued = false;
    }
    if (hc->resetting == w) {
        hc->reset_done = NULL;
    }
}

static void usb_export_port_attach(USBPort *port)
{
    USBExportHC *hc = port->opaque;

    trace_usb_export_attach(port->path);
    qemu_bh_schedule(hc->notify_bh);
}

static void usb_export_port_detach(USBPort *port)
{
    USBExportHC *hc = port->opaque;

    trace_usb_export_detach(port->path);
    usb_export_hub_stop(hc, false);
    usb_export_fail(hc, NULL, USB_RET_NODEV);
    qemu_bh_schedule(hc->notify_bh);
}

static void usb_export_port_child_detach(USBPort *port, USBDevice *child)
{
    USBExportHC *hc = port->opaque;

    usb_export_fail(hc, child, USB_RET_NODEV);
    if (hc->hub_state == HUB_RUNNING) {
        hc->hub_dirty = MAKE_64BIT_MASK(0, hc->hub_ports);
    }
    qemu_bh_schedule(hc->notify_bh);
}

static void usb_export_port_wakeup(USBPort *port)
{
}

static void usb_export_port_complete(USBPort *port, USBPacket *p)
{
    USBExportXfer *x = container_of(p, USBExportXfer, packet);

    usb_export_xfer_finish(x, p->status);
}

static USBPortOps usb_export_port_ops = {
    .attach = usb_export_port_attach,
    .detach = usb_export_port_detach,
    .child_detach = usb_export_port_child_detach,
    .wakeup = usb_export_port_wakeup,
    .complete = usb_export_port_complete,
};

/* Runs from a bottom half: a wakeup arrives from inside device code */
static void usb_export_wake_bh(void *opaque)
{
    USBExportHC *hc = opaque;
    USBExportXfer *x, *next;

    QTAILQ_FOREACH_SAFE(x, &hc->active, next, next) {
        if (x->woken && timer_pending(x->retry)) {
            timer_del(x->retry);
            usb_export_xfer_run(x);
        }
        x->woken = false;
    }
}

static void usb_export_wakeup_endpoint(USBBus *bus, USBEndpoint *ep,
                                       unsigned int stream)
{
    USBExportHC *hc = container_of(bus, USBExportHC, bus);
    USBExportXfer *x;

    QTAILQ_FOREACH(x, &hc->active, next) {
        if (timer_pending(x->retry) && x->packet.ep == ep) {
            x->woken = true;
            qemu_bh_schedule(hc->wake_bh);
        }
    }
}

static USBBusOps usb_export_bus_ops = {
    .wakeup_endpoint = usb_export_wakeup_endpoint,
};

static void usb_export_hc_reset_hold(Object *obj, ResetType type)
{
    USBExportHC *hc = USB_EXPORT_HC(obj);

    usb_export_hub_stop(hc, false);
    usb_export_fail(hc, NULL, USB_RET_IOERROR);
    hc->generation++;
    qemu_bh_schedule(hc->notify_bh);
}

static void usb_export_hc_realize(DeviceState *dev, Error **errp)
{
    USBExportHC *hc = USB_EXPORT_HC(dev);

    QTAILQ_INIT(&hc->active);
    QTAILQ_INIT(&hc->done);
    QTAILQ_INIT(&hc->watches);
    QTAILQ_INIT(&hc->resets);
    hc->done_bh = qemu_bh_new_guarded(usb_export_done_bh, hc,
                                      &dev->mem_reentrancy_guard);
    hc->notify_bh = qemu_bh_new_guarded(usb_export_notify_bh, hc,
                                        &dev->mem_reentrancy_guard);
    hc->wake_bh = qemu_bh_new_guarded(usb_export_wake_bh, hc,
                                      &dev->mem_reentrancy_guard);
    hc->reset_bh = qemu_bh_new_guarded(usb_export_reset_bh, hc,
                                       &dev->mem_reentrancy_guard);
    usb_export_xfer_init(&hc->reset_xfer, hc, usb_export_reset_xfer_done);
    usb_export_xfer_init(&hc->hub_ctl, hc, usb_export_hub_ctl_done);
    usb_export_xfer_init(&hc->hub_int, hc, usb_export_hub_int_done);
    hc->address_timer = timer_new_ns(QEMU_CLOCK_VIRTUAL,
                                     usb_export_address_done, hc);
    hc->hub_timer = timer_new_ns(QEMU_CLOCK_VIRTUAL, usb_export_hub_timer, hc);
    usb_bus_new(&hc->bus, sizeof(hc->bus), &usb_export_bus_ops, dev);
    usb_register_port(&hc->bus, &hc->root, hc, 0, &usb_export_port_ops,
                      USB_SPEED_MASK_LOW | USB_SPEED_MASK_FULL |
                      USB_SPEED_MASK_HIGH);
}

static void usb_export_hc_unrealize(DeviceState *dev)
{
    USBExportHC *hc = USB_EXPORT_HC(dev);

    usb_unregister_port(&hc->bus, &hc->root);
    usb_bus_release(&hc->bus);
    qemu_bh_delete(hc->done_bh);
    qemu_bh_delete(hc->notify_bh);
    qemu_bh_delete(hc->wake_bh);
    qemu_bh_delete(hc->reset_bh);
    usb_export_xfer_cleanup(&hc->reset_xfer);
    usb_export_xfer_cleanup(&hc->hub_ctl);
    usb_export_xfer_cleanup(&hc->hub_int);
    timer_free(hc->hub_timer);
    timer_free(hc->address_timer);
}

/* Packets in flight belong to the devices and cannot be migrated */
static const VMStateDescription vmstate_usb_export_hc = {
    .name = TYPE_USB_EXPORT_HC,
    .unmigratable = 1,
};

static void usb_export_hc_class_init(ObjectClass *klass, const void *data)
{
    DeviceClass *dc = DEVICE_CLASS(klass);
    ResettableClass *rc = RESETTABLE_CLASS(klass);

    dc->desc = "USB host controller for exporting devices";
    dc->realize = usb_export_hc_realize;
    dc->unrealize = usb_export_hc_unrealize;
    dc->vmsd = &vmstate_usb_export_hc;
    rc->phases.hold = usb_export_hc_reset_hold;
    set_bit(DEVICE_CATEGORY_USB, dc->categories);
}

static const TypeInfo usb_export_hc_info = {
    .name          = TYPE_USB_EXPORT_HC,
    .parent        = TYPE_DYNAMIC_SYS_BUS_DEVICE,
    .instance_size = sizeof(USBExportHC),
    .class_init    = usb_export_hc_class_init,
};

static void usb_export_hc_register_types(void)
{
    type_register_static(&usb_export_hc_info);
}

type_init(usb_export_hc_register_types)
