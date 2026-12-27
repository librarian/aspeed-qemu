/*
 * usbredir export channel
 *
 * Exports one device on a usb-export-hc bus over a chardev, as the
 * usb-host end of the usbredir protocol.  The other end is any usb-guest,
 * for example a stock usb-redir device in another QEMU.
 *
 * The peer is untrusted: every input is bounded by size and count, and
 * nothing it sends reaches the device without a check.
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#include "qemu/osdep.h"
#include "qapi/error.h"
#include "qemu/bswap.h"
#include "qemu/cutils.h"
#include "qemu/main-loop.h"
#include "qemu/module.h"
#include "qemu/units.h"
#include "chardev/char-fe.h"
#include "hw/core/qdev-properties.h"
#include "hw/core/qdev-properties-system.h"
#include "migration/vmstate.h"
#include "hw/usb/export.h"
#include "trace.h"

#include <usbredirparser.h>

#define TYPE_USB_REDIR_EXPORT "usb-redir-export"
OBJECT_DECLARE_SIMPLE_TYPE(USBRedirExport, USB_REDIR_EXPORT)

#define EP2I(ep)            ((((ep) & 0x80) >> 3) | ((ep) & 0x0f))
#define I2EP(i)             ((((i) & 0x10) << 3) | ((i) & 0x0f))
#define NUM_EPS             32
#define NUM_IFACES          32

/* Bounds on what the device and the peer may make us hold */
#define CONFIGS_MAX         8
#define CONTROL_MAX         4096    /* USBDevice.data_buf */
/* The most that Linux asks of a SuperSpeed drive; high speed is 120 KiB */
#define TRANSFER_MAX        (1 * MiB)
#define PACKET_MAX          (TRANSFER_MAX + 64)
#define EP_QUEUE_MAX        128
#define INFLIGHT_MAX        (1 * MiB)
#define BACKLOG_MAX         (1 * MiB)
#define READ_CHUNK          (16 * KiB)

#define RETRY_NS            (1 * SCALE_MS)
/* A failed enumeration is tried again, as hosts do, after a pause */
#define ENUM_ATTEMPTS       3
#define ENUM_PAUSE_NS       (100 * SCALE_MS)

typedef enum ExportReqKind {
    REQ_CONTROL,
    REQ_SET_CONFIG,
    REQ_GET_CONFIG,
    REQ_SET_ALT,
    REQ_GET_ALT,
    REQ_RESET,
    REQ_BULK,
    REQ_INT_OUT,
    REQ_INT_IN,
} ExportReqKind;

typedef struct USBRedirExport USBRedirExport;

typedef struct ExportReq {
    USBExportXfer xfer;
    USBRedirExport *s;
    ExportReqKind kind;
    uint8_t epi;
    uint64_t id;
    union {
        struct usb_redir_control_packet_header control;
        struct usb_redir_bulk_packet_header bulk;
        struct usb_redir_interrupt_packet_header interrupt;
        struct usb_redir_set_alt_setting_header alt;
        uint8_t config;
    } h;
    int config_index;
    uint8_t *buf;
    uint32_t len;
    bool started;
    QTAILQ_ENTRY(ExportReq) next;
} ExportReq;

typedef struct ExportEp {
    uint8_t type;
    uint8_t interval;
    uint8_t iface;
    uint16_t mps;
    QTAILQ_HEAD(, ExportReq) queue;
    unsigned count;
    ExportReq *int_in;
    bool int_in_waiting;
    /* Interrupt IN is polled once per interval, as a host does */
    QEMUTimer *int_timer;
    USBRedirExport *s;
} ExportEp;

typedef enum ExportDevState {
    DEV_ABSENT,
    DEV_ENUMERATING,
    DEV_READY,
    DEV_RETRY,
    DEV_FAILED,
} ExportDevState;

typedef enum ExportEnumStep {
    ENUM_RESET,
    ENUM_DEVICE,
    ENUM_CONFIG,
} ExportEnumStep;

struct USBRedirExport {
    DeviceState parent_obj;

    USBExportHC *hc;
    char *port;
    CharFrontend cs;

    USBExportWatch watch;
    QEMUBH *kick_bh;
    QEMUBH *close_bh;
    QEMUTimer *enum_timer;
    int enum_attempts;
    struct usbredirparser *parser;
    bool peer_ready;
    bool bad_peer;
    bool in_write;
    guint chr_watch;

    /* Input not yet parsed, and where its packet boundaries are */
    uint8_t stash[READ_CHUNK];
    uint32_t stash_len;
    uint32_t stash_pos;
    uint8_t hdr[16];
    uint32_t hdr_len;
    uint32_t hdr_got;
    uint32_t frame_left;

    ExportDevState dev_state;
    uint32_t generation;
    USBExportXfer enum_xfer;
    ExportEnumStep enum_step;
    uint8_t enum_buf[CONTROL_MAX];
    uint8_t dev_desc[18];
    uint8_t *configs[CONFIGS_MAX];
    uint16_t config_len[CONFIGS_MAX];
    int nconfigs;
    int config;
    uint8_t alt[NUM_IFACES];
    bool connected;
    bool resetting;
    ExportEp ep[NUM_EPS];
    uint64_t inflight_bytes;
};

static void export_pump(USBRedirExport *s, int epi);
static void export_process(USBRedirExport *s);
static void export_int_in_submit(USBRedirExport *s, ExportEp *e);

static uint8_t export_status(int usb_status)
{
    switch (usb_status) {
    case USB_RET_SUCCESS:
        return usb_redir_success;
    case USB_RET_STALL:
        return usb_redir_stall;
    case USB_RET_BABBLE:
        return usb_redir_babble;
    default:
        return usb_redir_ioerror;
    }
}

static void export_flush(USBRedirExport *s)
{
    if (s->parser) {
        usbredirparser_do_write(s->parser);
    }
}

static bool export_over_budget(USBRedirExport *s)
{
    int i;

    if (s->inflight_bytes >= INFLIGHT_MAX ||
        usbredirparser_get_bufferered_output_size(s->parser) >= BACKLOG_MAX) {
        return true;
    }
    for (i = 0; i < NUM_EPS; i++) {
        if (s->ep[i].count >= EP_QUEUE_MAX) {
            return true;
        }
    }
    return false;
}

/*
 * Requests
 */

static void export_req_done(USBExportXfer *x);

static ExportReq *export_req_new(USBRedirExport *s, ExportReqKind kind,
                                 int epi, uint64_t id, uint32_t len)
{
    ExportReq *r = g_new0(ExportReq, 1);

    usb_export_xfer_init(&r->xfer, s->hc, export_req_done);
    r->s = s;
    r->kind = kind;
    r->epi = epi;
    r->id = id;
    r->len = len;
    return r;
}

/*
 * Buffers are taken when data arrives or a transfer starts, so requests
 * that only wait in a queue cost no buffer.
 */
static void export_req_buf(ExportReq *r)
{
    if (!r->buf && r->len) {
        r->buf = g_malloc0(r->len);
        r->s->inflight_bytes += r->len;
    }
}

static void export_req_free(ExportReq *r)
{
    if (r->buf) {
        r->s->inflight_bytes -= r->len;
    }
    usb_export_xfer_cleanup(&r->xfer);
    g_free(r->buf);
    g_free(r);
}

static void export_enqueue(USBRedirExport *s, ExportReq *r)
{
    ExportEp *e = &s->ep[r->epi];

    QTAILQ_INSERT_TAIL(&e->queue, r, next);
    e->count++;
    export_pump(s, r->epi);
}

static void export_dequeue(USBRedirExport *s, ExportReq *r)
{
    ExportEp *e = &s->ep[r->epi];

    QTAILQ_REMOVE(&e->queue, r, next);
    e->count--;
}

static void export_reply_control(USBRedirExport *s, uint64_t id,
                                 struct usb_redir_control_packet_header *h,
                                 uint8_t status, uint8_t *data, int len)
{
    h->status = status;
    h->length = len;
    usbredirparser_send_control_packet(s->parser, id, h, data, data ? len : 0);
}

static void export_reply_bulk(USBRedirExport *s, uint64_t id,
                              struct usb_redir_bulk_packet_header *h,
                              uint8_t status, uint8_t *data, uint32_t len)
{
    h->status = status;
    h->length = len & 0xffff;
    h->length_high = len >> 16;
    usbredirparser_send_bulk_packet(s->parser, id, h, data, data ? len : 0);
}

static void export_reply_interrupt(USBRedirExport *s, uint64_t id,
                                   struct usb_redir_interrupt_packet_header *h,
                                   uint8_t status, uint8_t *data, int len)
{
    h->status = status;
    h->length = len;
    usbredirparser_send_interrupt_packet(s->parser, id, h, data,
                                         data ? len : 0);
}

/* Answers a data request that will not reach the device. */
static void export_reply_error(USBRedirExport *s, ExportReq *r, uint8_t st)
{
    switch (r->kind) {
    case REQ_CONTROL:
        export_reply_control(s, r->id, &r->h.control, st, NULL, 0);
        break;
    case REQ_BULK:
        export_reply_bulk(s, r->id, &r->h.bulk, st, NULL, 0);
        break;
    case REQ_INT_OUT:
        export_reply_interrupt(s, r->id, &r->h.interrupt, st, NULL, 0);
        break;
    default:
        break;
    }
}

static bool export_is_data(ExportReq *r)
{
    return r->kind == REQ_CONTROL || r->kind == REQ_BULK ||
           r->kind == REQ_INT_OUT;
}

/*
 * Drops the requests on endpoint @epi.  Accepted data requests get one
 * "cancelled" reply each if @reply is set.
 */
static void export_drop_ep(USBRedirExport *s, int epi, bool reply)
{
    ExportEp *e = &s->ep[epi];
    ExportReq *r, *next;

    QTAILQ_FOREACH_SAFE(r, &e->queue, next, next) {
        if (reply && s->parser && export_is_data(r)) {
            export_reply_error(s, r, usb_redir_cancelled);
        }
        export_dequeue(s, r);
        export_req_free(r);
    }
    if (e->int_in) {
        timer_del(e->int_timer);
        export_req_free(e->int_in);
        e->int_in = NULL;
        e->int_in_waiting = false;
    }
}

static void export_drop_data(USBRedirExport *s, int iface)
{
    int i;

    for (i = 1; i < NUM_EPS; i++) {
        if ((i & 0x0f) && (iface < 0 || s->ep[i].iface == iface)) {
            export_drop_ep(s, i, true);
        }
    }
}

static void export_drop_all(USBRedirExport *s, bool reply)
{
    int i;

    for (i = 0; i < NUM_EPS; i++) {
        export_drop_ep(s, i, reply);
    }
}

/*
 * Descriptors
 */

/* Calls @fn on each descriptor of @d that is at least @min bytes long */
#define FOR_EACH_DESC(d, len, off)                                  \
    for ((off) = 0; (off) + 2 <= (len) && (d)[(off)] >= 2 &&        \
         (off) + (d)[(off)] <= (len); (off) += (d)[(off)])

static bool export_has_alt(USBRedirExport *s, int iface, int alt)
{
    const uint8_t *d;
    int off, len;

    if (s->config < 0 || iface >= NUM_IFACES) {
        return false;
    }
    d = s->configs[s->config];
    len = s->config_len[s->config];
    FOR_EACH_DESC(d, len, off) {
        if (d[off + 1] == USB_DT_INTERFACE && d[off] >= 9 &&
            d[off + 2] == iface && d[off + 3] == alt) {
            return true;
        }
    }
    return false;
}

static void export_build_eps(USBRedirExport *s)
{
    const uint8_t *d;
    int off, len, i, iface = -1;
    bool cur = false;

    for (i = 0; i < NUM_EPS; i++) {
        s->ep[i].type = (i & 0x0f) ? usb_redir_type_invalid
                                   : usb_redir_type_control;
        s->ep[i].interval = 0;
        s->ep[i].iface = 0;
        s->ep[i].mps = (i & 0x0f) ? 0 : s->dev_desc[7];
    }
    if (s->config < 0) {
        return;
    }
    d = s->configs[s->config];
    len = s->config_len[s->config];
    FOR_EACH_DESC(d, len, off) {
        if (d[off + 1] == USB_DT_INTERFACE && d[off] >= 9) {
            iface = d[off + 2];
            cur = iface < NUM_IFACES && d[off + 3] == s->alt[iface];
        } else if (d[off + 1] == USB_DT_ENDPOINT && d[off] >= 7 && cur &&
                   (d[off + 2] & 0x0f) && !(d[off + 2] & 0x70) &&
                   (d[off + 3] & 3) != usb_redir_type_iso) {
            i = EP2I(d[off + 2]);
            s->ep[i].type = d[off + 3] & 3;
            s->ep[i].mps = lduw_le_p(d + off + 4) & 0x7ff;
            s->ep[i].interval = d[off + 6];
            s->ep[i].iface = iface;
        }
    }
}

static void export_send_info(USBRedirExport *s)
{
    struct usb_redir_interface_info_header ii = { 0 };
    struct usb_redir_ep_info_header ei = { 0 };
    const uint8_t *d;
    int off, len, i;

    if (s->config >= 0) {
        d = s->configs[s->config];
        len = s->config_len[s->config];
        FOR_EACH_DESC(d, len, off) {
            if (d[off + 1] == USB_DT_INTERFACE && d[off] >= 9 &&
                d[off + 2] < NUM_IFACES && d[off + 3] == s->alt[d[off + 2]] &&
                ii.interface_count < NUM_IFACES) {
                i = ii.interface_count++;
                ii.interface[i] = d[off + 2];
                ii.interface_class[i] = d[off + 5];
                ii.interface_subclass[i] = d[off + 6];
                ii.interface_protocol[i] = d[off + 7];
            }
        }
    }
    for (i = 0; i < NUM_EPS; i++) {
        ei.type[i] = s->ep[i].type;
        ei.interval[i] = s->ep[i].interval;
        ei.interface[i] = s->ep[i].iface;
        ei.max_packet_size[i] = s->ep[i].mps;
    }
    usbredirparser_send_interface_info(s->parser, &ii);
    usbredirparser_send_ep_info(s->parser, &ei);
}

static void export_send_connect(USBRedirExport *s)
{
    USBDevice *dev = usb_export_hc_find(s->hc, s->port);
    struct usb_redir_device_connect_header c;

    if (!dev) {
        return;
    }
    c.speed = usb_export_hc_speed(s->hc, dev);
    c.device_class = s->dev_desc[4];
    c.device_subclass = s->dev_desc[5];
    c.device_protocol = s->dev_desc[6];
    c.vendor_id = lduw_le_p(s->dev_desc + 8);
    c.product_id = lduw_le_p(s->dev_desc + 10);
    c.device_version_bcd = lduw_le_p(s->dev_desc + 12);
    export_send_info(s);
    usbredirparser_send_device_connect(s->parser, &c);
    s->connected = true;
    trace_usb_redir_export_connect(s->port, c.vendor_id, c.product_id);
}

/*
 * The exported device
 */

static void export_forget_device(USBRedirExport *s)
{
    int i;

    usb_export_xfer_cancel(&s->enum_xfer);
    usb_export_hc_reset_cancel(s->hc, &s->watch);
    for (i = 0; i < s->nconfigs; i++) {
        g_free(s->configs[i]);
        s->configs[i] = NULL;
    }
    s->nconfigs = 0;
    s->config = -1;
    s->resetting = false;
    s->dev_state = DEV_ABSENT;
}

static void export_drop_device(USBRedirExport *s)
{
    export_drop_all(s, false);
    if (s->connected && s->parser) {
        usbredirparser_send_device_disconnect(s->parser);
        export_flush(s);
    }
    s->connected = false;
    export_forget_device(s);
    trace_usb_redir_export_disconnect(s->port);
}

static void export_enum_control(USBRedirExport *s, ExportEnumStep step,
                                const uint8_t setup[8], uint32_t len)
{
    s->enum_step = step;
    memcpy(s->enum_xfer.setup, setup, 8);
    usb_export_xfer_submit(&s->enum_xfer, s->watch.addr, 0, s->enum_buf, len,
                           RETRY_NS);
}

static void export_enum_config(USBRedirExport *s)
{
    const uint8_t req[8] = { 0x80, 6, s->nconfigs, USB_DT_CONFIG, 0, 0,
                             CONTROL_MAX & 0xff, CONTROL_MAX >> 8 };

    export_enum_control(s, ENUM_CONFIG, req, CONTROL_MAX);
}

static void export_enum_fail(USBRedirExport *s);

static void export_enum_reset_done(void *opaque, bool ok)
{
    static const uint8_t get_device[8] = { 0x80, 6, 0, USB_DT_DEVICE,
                                           0, 0, 18, 0 };
    USBRedirExport *s = opaque;

    if (!ok) {
        export_enum_fail(s);
        return;
    }
    export_enum_control(s, ENUM_DEVICE, get_device, 18);
}

static void export_enum_start(USBRedirExport *s)
{
    s->generation = s->hc->generation;
    s->dev_state = DEV_ENUMERATING;
    s->enum_step = ENUM_RESET;
    trace_usb_redir_export_enumerate(s->port, s->watch.addr);
    usb_export_hc_reset(s->hc, &s->watch, true, export_enum_reset_done);
}

static void export_enum_fail(USBRedirExport *s)
{
    trace_usb_redir_export_enum_failed(s->port, s->enum_step);
    export_drop_device(s);
    if (++s->enum_attempts < ENUM_ATTEMPTS) {
        s->dev_state = DEV_RETRY;
        timer_mod(s->enum_timer,
                  qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL) + ENUM_PAUSE_NS);
        return;
    }
    s->dev_state = DEV_FAILED;
}

static void export_reset_done(void *opaque, bool ok)
{
    USBRedirExport *s = opaque;
    ExportReq *r = QTAILQ_FIRST(&s->ep[0].queue);

    assert(r && r->kind == REQ_RESET);
    export_dequeue(s, r);
    export_req_free(r);
    if (!ok) {
        export_enum_fail(s);
        return;
    }
    s->resetting = false;
    s->config = -1;
    memset(s->alt, 0, sizeof(s->alt));
    /* Data sent during the reset was for endpoints that are gone now */
    export_drop_data(s, -1);
    export_build_eps(s);
    export_pump(s, 0);
}

static void export_enum_done(USBExportXfer *x)
{
    USBRedirExport *s = container_of(x, USBRedirExport, enum_xfer);
    uint8_t *d = s->enum_buf;
    int len = x->packet.actual_length;
    bool ok = x->packet.status == USB_RET_SUCCESS;

    switch (s->enum_step) {
    case ENUM_RESET:
        g_assert_not_reached();
    case ENUM_DEVICE:
        /* Behind a hub only the hub would be exported */
        if (!ok || len != 18 || d[0] != 18 || d[1] != USB_DT_DEVICE ||
            !d[17] || d[4] == USB_CLASS_HUB) {
            break;
        }
        memcpy(s->dev_desc, d, 18);
        export_enum_config(s);
        return;
    case ENUM_CONFIG:
        if (!ok || len < 9 || d[0] < 9 || d[1] != USB_DT_CONFIG) {
            break;
        }
        len = MIN(len, lduw_le_p(d + 2));
        if (len < 9) {
            break;
        }
        s->configs[s->nconfigs] = g_memdup2(d, len);
        s->config_len[s->nconfigs++] = len;
        if (s->nconfigs < MIN(s->dev_desc[17], CONFIGS_MAX)) {
            export_enum_config(s);
            return;
        }
        s->dev_state = DEV_READY;
        s->enum_attempts = 0;
        s->config = -1;
        memset(s->alt, 0, sizeof(s->alt));
        export_build_eps(s);
        if (s->peer_ready) {
            export_send_connect(s);
            export_flush(s);
        }
        export_process(s);
        return;
    }
    export_enum_fail(s);
}

static void export_kick(USBRedirExport *s)
{
    USBDevice *dev = usb_export_hc_find(s->hc, s->port);

    if (s->dev_state != DEV_ABSENT &&
        (!dev || s->generation != s->hc->generation)) {
        export_drop_device(s);
    }
    if (!dev) {
        s->enum_attempts = 0;
        timer_del(s->enum_timer);
    }
    if (s->dev_state == DEV_ABSENT && dev && s->peer_ready) {
        export_enum_start(s);
    }
}

static void export_enum_retry(void *opaque)
{
    USBRedirExport *s = opaque;

    if (s->dev_state == DEV_RETRY) {
        s->dev_state = DEV_ABSENT;
        export_kick(s);
    }
}

static void export_kick_bh(void *opaque)
{
    export_kick(opaque);
}

static void export_watch_changed(void *opaque)
{
    export_kick(opaque);
}

/*
 * Running requests
 */

static int64_t export_int_retry_ns(USBRedirExport *s, ExportEp *e)
{
    USBDevice *dev = usb_export_hc_find(s->hc, s->port);
    int64_t ns;

    if (dev && usb_export_hc_speed(s->hc, dev) == USB_SPEED_HIGH) {
        ns = (125 * SCALE_US) << (MIN(MAX(e->interval, 1), 16) - 1);
    } else {
        ns = MAX(e->interval, 1) * SCALE_MS;
    }
    return MIN(ns, 32 * SCALE_MS);
}

static int export_find_config(USBRedirExport *s, uint8_t value)
{
    int i;

    for (i = 0; i < s->nconfigs; i++) {
        if (s->configs[i][5] == value) {
            return i;
        }
    }
    return -1;
}

static uint8_t export_config_value(USBRedirExport *s)
{
    return s->config < 0 ? 0 : s->configs[s->config][5];
}

static void export_control(ExportReq *r, uint8_t type, uint8_t req,
                           uint16_t value, uint16_t index)
{
    uint8_t *setup = r->xfer.setup;

    export_req_buf(r);
    setup[0] = type;
    setup[1] = req;
    stw_le_p(setup + 2, value);
    stw_le_p(setup + 4, index);
    stw_le_p(setup + 6, r->len);
    usb_export_xfer_submit(&r->xfer, r->s->watch.addr, 0, r->buf, r->len,
                           RETRY_NS);
}

/* Starts @r; returns false if it finished at once and is gone. */
static bool export_start(USBRedirExport *s, ExportReq *r)
{
    struct usb_redir_configuration_status_header cs;
    struct usb_redir_alt_setting_status_header as;
    ExportEp *e = &s->ep[r->epi];

    r->started = true;
    switch (r->kind) {
    case REQ_CONTROL:
        export_control(r, r->h.control.requesttype, r->h.control.request,
                       r->h.control.value, r->h.control.index);
        return true;
    case REQ_BULK:
    case REQ_INT_OUT:
        export_req_buf(r);
        usb_export_xfer_submit(&r->xfer, s->watch.addr, I2EP(r->epi), r->buf,
                               r->len, r->kind == REQ_BULK ? RETRY_NS :
                               export_int_retry_ns(s, e));
        return true;
    case REQ_SET_CONFIG:
        r->config_index = r->h.config ? export_find_config(s, r->h.config) : -1;
        if (r->h.config && r->config_index < 0) {
            break;
        }
        export_drop_data(s, -1);
        export_control(r, 0x00, 9, r->h.config, 0);
        return true;
    case REQ_SET_ALT:
        if (!export_has_alt(s, r->h.alt.interface, r->h.alt.alt)) {
            break;
        }
        export_drop_data(s, r->h.alt.interface);
        export_control(r, 0x01, 11, r->h.alt.alt, r->h.alt.interface);
        return true;
    case REQ_RESET:
        s->resetting = true;
        export_drop_data(s, -1);
        usb_export_hc_reset(s->hc, &s->watch, true, export_reset_done);
        return true;
    case REQ_GET_CONFIG:
        cs.status = usb_redir_success;
        cs.configuration = export_config_value(s);
        usbredirparser_send_configuration_status(s->parser, r->id, &cs);
        goto finished;
    case REQ_GET_ALT:
        as.interface = r->h.alt.interface;
        as.alt = r->h.alt.interface < NUM_IFACES ?
                 s->alt[r->h.alt.interface] : 0;
        as.status = export_has_alt(s, as.interface, as.alt) ?
                    usb_redir_success : usb_redir_inval;
        usbredirparser_send_alt_setting_status(s->parser, r->id, &as);
        goto finished;
    case REQ_INT_IN:
        g_assert_not_reached();
    }

    /* A configuration or setting the device does not have */
    if (r->kind == REQ_SET_CONFIG) {
        cs.status = usb_redir_inval;
        cs.configuration = export_config_value(s);
        usbredirparser_send_configuration_status(s->parser, r->id, &cs);
    } else {
        as.status = usb_redir_inval;
        as.interface = r->h.alt.interface;
        as.alt = 0;
        usbredirparser_send_alt_setting_status(s->parser, r->id, &as);
    }
finished:
    export_dequeue(s, r);
    export_req_free(r);
    return false;
}

static void export_pump(USBRedirExport *s, int epi)
{
    ExportReq *r;

    while (s->dev_state == DEV_READY && !s->resetting &&
           (r = QTAILQ_FIRST(&s->ep[epi].queue)) && !r->started) {
        if (export_start(s, r)) {
            break;
        }
    }
    export_flush(s);
}

static void export_config_done(USBRedirExport *s, ExportReq *r, int status)
{
    struct usb_redir_configuration_status_header cs;
    struct usb_redir_alt_setting_status_header as;

    if (r->kind == REQ_SET_CONFIG) {
        if (status == USB_RET_SUCCESS) {
            s->config = r->config_index;
            memset(s->alt, 0, sizeof(s->alt));
            export_build_eps(s);
            export_send_info(s);
        }
        cs.status = export_status(status);
        cs.configuration = export_config_value(s);
        usbredirparser_send_configuration_status(s->parser, r->id, &cs);
        return;
    }
    if (status == USB_RET_SUCCESS) {
        s->alt[r->h.alt.interface] = r->h.alt.alt;
        export_build_eps(s);
        export_send_info(s);
    }
    as.status = export_status(status);
    as.interface = r->h.alt.interface;
    as.alt = s->alt[r->h.alt.interface];
    usbredirparser_send_alt_setting_status(s->parser, r->id, &as);
}

static void export_req_done(USBExportXfer *x)
{
    ExportReq *r = container_of(x, ExportReq, xfer);
    USBRedirExport *s = r->s;
    int status = x->packet.status;
    uint8_t st = export_status(status);
    uint32_t got = MIN(x->packet.actual_length, r->len);
    bool in = I2EP(r->epi) & USB_DIR_IN;
    int epi = r->epi;

    switch (r->kind) {
    case REQ_CONTROL:
        in = r->h.control.requesttype & USB_DIR_IN;
        export_reply_control(s, r->id, &r->h.control, st,
                             in && got ? r->buf : NULL, got);
        break;
    case REQ_BULK:
        export_reply_bulk(s, r->id, &r->h.bulk, st, in && got ? r->buf : NULL,
                          got);
        break;
    case REQ_INT_OUT:
        export_reply_interrupt(s, r->id, &r->h.interrupt, st, NULL, got);
        break;
    case REQ_INT_IN:
        r->h.interrupt.endpoint = I2EP(epi);
        export_reply_interrupt(s, 0, &r->h.interrupt, st,
                               got ? r->buf : NULL, got);
        if (status == USB_RET_SUCCESS) {
            /*
             * A device may answer every poll at once; polling again only
             * after the interval keeps it from taking the main loop.
             */
            timer_mod(s->ep[epi].int_timer,
                      qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL) +
                      export_int_retry_ns(s, &s->ep[epi]));
        } else {
            s->ep[epi].int_in = NULL;
            export_req_free(r);
        }
        export_flush(s);
        return;
    case REQ_SET_CONFIG:
    case REQ_SET_ALT:
        export_config_done(s, r, status);
        break;
    case REQ_RESET:
    case REQ_GET_CONFIG:
    case REQ_GET_ALT:
        g_assert_not_reached();
    }
    export_dequeue(s, r);
    export_req_free(r);
    export_pump(s, epi);
    export_process(s);
}

static void export_int_in_poll(void *opaque)
{
    ExportEp *e = opaque;

    if (e->int_in) {
        export_int_in_submit(e->s, e);
    }
}

static void export_int_in_submit(USBRedirExport *s, ExportEp *e)
{
    ExportReq *r = e->int_in;

    e->int_in_waiting = false;
    if (usbredirparser_get_bufferered_output_size(s->parser) >= BACKLOG_MAX) {
        e->int_in_waiting = true;
        return;
    }
    if (s->dev_state == DEV_READY && !s->resetting) {
        usb_export_xfer_submit(&r->xfer, s->watch.addr, I2EP(r->epi),
                               r->buf, r->len, export_int_retry_ns(s, e));
    }
}

/*
 * Requests from the peer
 */

static bool export_accepting(USBRedirExport *s)
{
    return s->dev_state == DEV_READY && s->connected;
}

static bool export_ep_valid(ExportEp *e, uint8_t ep, uint8_t type)
{
    return (ep & 0x0f) && !(ep & 0x70) && e->type == type;
}

static void export_hello(void *priv, struct usb_redir_hello_header *h)
{
    USBRedirExport *s = priv;

    s->peer_ready = true;
    trace_usb_redir_export_hello(s->port);
    usb_export_hc_set_active(s->hc, &s->watch, true);
    export_kick(s);
}

static void export_reset(void *priv)
{
    USBRedirExport *s = priv;

    if (export_accepting(s)) {
        export_enqueue(s, export_req_new(s, REQ_RESET, 0, 0, 0));
    }
}

static void export_set_configuration(void *priv, uint64_t id,
    struct usb_redir_set_configuration_header *h)
{
    USBRedirExport *s = priv;
    struct usb_redir_configuration_status_header cs = {
        .status = usb_redir_ioerror,
    };
    ExportReq *r;

    if (!export_accepting(s)) {
        usbredirparser_send_configuration_status(s->parser, id, &cs);
        return;
    }
    r = export_req_new(s, REQ_SET_CONFIG, 0, id, 0);
    r->h.config = h->configuration;
    export_enqueue(s, r);
}

static void export_get_configuration(void *priv, uint64_t id)
{
    USBRedirExport *s = priv;
    struct usb_redir_configuration_status_header cs = {
        .status = usb_redir_ioerror,
    };

    if (!export_accepting(s)) {
        usbredirparser_send_configuration_status(s->parser, id, &cs);
        return;
    }
    export_enqueue(s, export_req_new(s, REQ_GET_CONFIG, 0, id, 0));
}

static void export_alt_request(USBRedirExport *s, ExportReqKind kind,
                               uint64_t id, uint8_t iface, uint8_t alt)
{
    struct usb_redir_alt_setting_status_header as = {
        .status = usb_redir_ioerror,
        .interface = iface,
    };
    ExportReq *r;

    if (!export_accepting(s)) {
        usbredirparser_send_alt_setting_status(s->parser, id, &as);
        return;
    }
    r = export_req_new(s, kind, 0, id, 0);
    r->h.alt.interface = iface;
    r->h.alt.alt = alt;
    export_enqueue(s, r);
}

static void export_set_alt_setting(void *priv, uint64_t id,
    struct usb_redir_set_alt_setting_header *h)
{
    export_alt_request(priv, REQ_SET_ALT, id, h->interface, h->alt);
}

static void export_get_alt_setting(void *priv, uint64_t id,
    struct usb_redir_get_alt_setting_header *h)
{
    export_alt_request(priv, REQ_GET_ALT, id, h->interface, 0);
}

static void export_start_iso_stream(void *priv, uint64_t id,
    struct usb_redir_start_iso_stream_header *h)
{
    USBRedirExport *s = priv;
    struct usb_redir_iso_stream_status_header st = {
        .status = usb_redir_inval,
        .endpoint = h->endpoint,
    };

    usbredirparser_send_iso_stream_status(s->parser, id, &st);
}

static void export_stop_iso_stream(void *priv, uint64_t id,
    struct usb_redir_stop_iso_stream_header *h)
{
    USBRedirExport *s = priv;
    struct usb_redir_iso_stream_status_header st = {
        .status = usb_redir_inval,
        .endpoint = h->endpoint,
    };

    usbredirparser_send_iso_stream_status(s->parser, id, &st);
}

static void export_start_interrupt_receiving(void *priv, uint64_t id,
    struct usb_redir_start_interrupt_receiving_header *h)
{
    USBRedirExport *s = priv;
    ExportEp *e = &s->ep[EP2I(h->endpoint)];
    struct usb_redir_interrupt_receiving_status_header st = {
        .status = usb_redir_success,
        .endpoint = h->endpoint,
    };

    if (!export_accepting(s)) {
        st.status = usb_redir_ioerror;
    } else if (!export_ep_valid(e, h->endpoint, usb_redir_type_interrupt)) {
        st.status = usb_redir_inval;
    } else if (!e->int_in) {
        e->int_in = export_req_new(s, REQ_INT_IN, EP2I(h->endpoint), 0,
                                   MAX(e->mps, 1));
        export_req_buf(e->int_in);
        export_int_in_submit(s, e);
    }
    usbredirparser_send_interrupt_receiving_status(s->parser, id, &st);
}

static void export_stop_interrupt_receiving(void *priv, uint64_t id,
    struct usb_redir_stop_interrupt_receiving_header *h)
{
    USBRedirExport *s = priv;
    ExportEp *e = &s->ep[EP2I(h->endpoint)];
    struct usb_redir_interrupt_receiving_status_header st = {
        .status = usb_redir_success,
        .endpoint = h->endpoint,
    };

    if (e->int_in) {
        timer_del(e->int_timer);
        export_req_free(e->int_in);
        e->int_in = NULL;
        e->int_in_waiting = false;
    }
    usbredirparser_send_interrupt_receiving_status(s->parser, id, &st);
}

static void export_alloc_bulk_streams(void *priv, uint64_t id,
    struct usb_redir_alloc_bulk_streams_header *h)
{
    USBRedirExport *s = priv;
    struct usb_redir_bulk_streams_status_header st = {
        .endpoints = h->endpoints,
        .status = usb_redir_inval,
    };

    usbredirparser_send_bulk_streams_status(s->parser, id, &st);
}

static void export_free_bulk_streams(void *priv, uint64_t id,
    struct usb_redir_free_bulk_streams_header *h)
{
    USBRedirExport *s = priv;
    struct usb_redir_bulk_streams_status_header st = {
        .endpoints = h->endpoints,
        .status = usb_redir_inval,
    };

    usbredirparser_send_bulk_streams_status(s->parser, id, &st);
}

static void export_cancel_data_packet(void *priv, uint64_t id)
{
    USBRedirExport *s = priv;
    ExportReq *r;
    int i;

    for (i = 0; i < NUM_EPS; i++) {
        QTAILQ_FOREACH(r, &s->ep[i].queue, next) {
            if (r->id == id && export_is_data(r)) {
                export_reply_error(s, r, usb_redir_cancelled);
                export_dequeue(s, r);
                export_req_free(r);
                export_pump(s, i);
                return;
            }
        }
    }
}

static void export_noop(void *priv)
{
}

static void export_start_bulk_receiving(void *priv, uint64_t id,
    struct usb_redir_start_bulk_receiving_header *h)
{
    USBRedirExport *s = priv;
    struct usb_redir_bulk_receiving_status_header st = {
        .stream_id = h->stream_id,
        .endpoint = h->endpoint,
        .status = usb_redir_inval,
    };

    usbredirparser_send_bulk_receiving_status(s->parser, id, &st);
}

static void export_stop_bulk_receiving(void *priv, uint64_t id,
    struct usb_redir_stop_bulk_receiving_header *h)
{
    USBRedirExport *s = priv;
    struct usb_redir_bulk_receiving_status_header st = {
        .stream_id = h->stream_id,
        .endpoint = h->endpoint,
        .status = usb_redir_inval,
    };

    usbredirparser_send_bulk_receiving_status(s->parser, id, &st);
}

/* Standard requests the peer must send as their own packet types */
static bool export_control_reserved(struct usb_redir_control_packet_header *h)
{
    return (h->requesttype == 0x00 && (h->request == 5 || h->request == 9)) ||
           (h->requesttype == 0x01 && h->request == 11);
}

static void export_control_packet(void *priv, uint64_t id,
    struct usb_redir_control_packet_header *h, uint8_t *data, int data_len)
{
    USBRedirExport *s = priv;
    bool in = h->requesttype & USB_DIR_IN;
    uint8_t st = usb_redir_success;
    ExportReq *r;

    if (!export_accepting(s)) {
        st = usb_redir_ioerror;
    } else if (h->endpoint != (in ? USB_DIR_IN : 0) ||
               data_len != (in ? 0 : h->length)) {
        st = usb_redir_inval;
    } else if (h->length > CONTROL_MAX || export_control_reserved(h) ||
               !(h->requesttype | h->request | h->value | h->index |
                 h->length)) {
        st = usb_redir_stall;
    }
    if (st != usb_redir_success) {
        export_reply_control(s, id, h, st, NULL, 0);
    } else {
        r = export_req_new(s, REQ_CONTROL, 0, id, h->length);
        r->h.control = *h;
        if (!in && data_len) {
            export_req_buf(r);
            memcpy(r->buf, data, data_len);
        }
        export_enqueue(s, r);
    }
    usbredirparser_free_packet_data(s->parser, data);
}

static void export_bulk_packet(void *priv, uint64_t id,
    struct usb_redir_bulk_packet_header *h, uint8_t *data, int data_len)
{
    USBRedirExport *s = priv;
    uint32_t len = (h->length_high << 16) | h->length;
    ExportEp *e = &s->ep[EP2I(h->endpoint)];
    uint8_t st = usb_redir_success;
    ExportReq *r;

    if (!export_accepting(s)) {
        st = usb_redir_ioerror;
    } else if (!export_ep_valid(e, h->endpoint, usb_redir_type_bulk) ||
               h->stream_id) {
        st = usb_redir_inval;
    } else if (len > TRANSFER_MAX) {
        st = usb_redir_ioerror;
    }
    if (st != usb_redir_success) {
        export_reply_bulk(s, id, h, st, NULL, 0);
    } else {
        r = export_req_new(s, REQ_BULK, EP2I(h->endpoint), id, len);
        r->h.bulk = *h;
        if (data_len) {
            export_req_buf(r);
            memcpy(r->buf, data, data_len);
        }
        export_enqueue(s, r);
    }
    usbredirparser_free_packet_data(s->parser, data);
}

static void export_iso_packet(void *priv, uint64_t id,
    struct usb_redir_iso_packet_header *h, uint8_t *data, int data_len)
{
    USBRedirExport *s = priv;

    usbredirparser_free_packet_data(s->parser, data);
}

static void export_interrupt_packet(void *priv, uint64_t id,
    struct usb_redir_interrupt_packet_header *h, uint8_t *data, int data_len)
{
    USBRedirExport *s = priv;
    ExportEp *e = &s->ep[EP2I(h->endpoint)];
    uint8_t st = usb_redir_success;
    ExportReq *r;

    if (!export_accepting(s)) {
        st = usb_redir_ioerror;
    } else if (!export_ep_valid(e, h->endpoint, usb_redir_type_interrupt)) {
        st = usb_redir_inval;
    }
    if (st != usb_redir_success) {
        export_reply_interrupt(s, id, h, st, NULL, 0);
    } else {
        r = export_req_new(s, REQ_INT_OUT, EP2I(h->endpoint), id, data_len);
        r->h.interrupt = *h;
        export_req_buf(r);
        memcpy(r->buf, data, data_len);
        export_enqueue(s, r);
    }
    usbredirparser_free_packet_data(s->parser, data);
}

/*
 * The parser and the chardev
 */

static void export_log(void *priv, int level, const char *msg)
{
    USBRedirExport *s = priv;

    /* The message may quote the peer; only its level is reported */
    trace_usb_redir_export_parser_log(s->port, level);
}

/*
 * Hands the parser stashed input, never past a packet boundary while
 * over budget, and refuses a packet longer than PACKET_MAX before the
 * parser allocates it.
 */
static int export_read(void *priv, uint8_t *data, int count)
{
    USBRedirExport *s = priv;
    uint32_t n, avail;

    if (s->hdr_got == 0 && s->frame_left == 0) {
        if (export_over_budget(s)) {
            return 0;
        }
        s->hdr_len = 12;
        if (usbredirparser_have_peer_caps(s->parser) &&
            usbredirparser_peer_has_cap(s->parser, usb_redir_cap_64bits_ids) &&
            usbredirparser_have_cap(s->parser, usb_redir_cap_64bits_ids)) {
            s->hdr_len = 16;
        }
    }
    avail = s->stash_len - s->stash_pos;
    if (s->hdr_got < s->hdr_len) {
        n = MIN(MIN(count, avail), s->hdr_len - s->hdr_got);
        memcpy(s->hdr + s->hdr_got, s->stash + s->stash_pos, n);
        if (s->hdr_got + n == s->hdr_len) {
            s->frame_left = ldl_le_p(s->hdr + 4);
            if (s->frame_left > PACKET_MAX) {
                s->bad_peer = true;
                return -1;
            }
            s->hdr_got = s->frame_left ? s->hdr_len : 0;
        } else {
            s->hdr_got += n;
        }
    } else {
        n = MIN(MIN(count, avail), s->frame_left);
        s->frame_left -= n;
        if (!s->frame_left) {
            s->hdr_got = 0;
        }
    }
    memcpy(data, s->stash + s->stash_pos, n);
    s->stash_pos += n;
    return n;
}

static gboolean export_write_unblocked(void *do_not_use, GIOCondition cond,
                                       void *opaque)
{
    USBRedirExport *s = opaque;
    int i;

    s->chr_watch = 0;
    export_flush(s);
    for (i = 0; s->parser && i < NUM_EPS; i++) {
        if (s->ep[i].int_in_waiting) {
            export_int_in_submit(s, &s->ep[i]);
        }
    }
    export_process(s);
    return G_SOURCE_REMOVE;
}

static int export_write(void *priv, uint8_t *data, int count)
{
    USBRedirExport *s = priv;
    int r;

    if (!qemu_chr_fe_backend_open(&s->cs) || s->in_write) {
        return 0;
    }
    s->in_write = true;
    r = qemu_chr_fe_write(&s->cs, data, count);
    if (r < count && !s->chr_watch) {
        s->chr_watch = qemu_chr_fe_add_watch(&s->cs, G_IO_OUT | G_IO_HUP,
                                             export_write_unblocked, s);
    }
    s->in_write = false;
    return MAX(r, 0);
}

static void export_process(USBRedirExport *s)
{
    int r;

    if (!s->parser || s->stash_pos == s->stash_len) {
        return;
    }
    r = usbredirparser_do_read(s->parser);
    if (r < 0) {
        trace_usb_redir_export_protocol_error(s->port);
        s->bad_peer = true;
        qemu_bh_schedule(s->close_bh);
        return;
    }
    if (s->stash_pos == s->stash_len) {
        s->stash_pos = s->stash_len = 0;
        qemu_chr_fe_accept_input(&s->cs);
    }
    export_flush(s);
}

static int export_can_read(void *opaque)
{
    USBRedirExport *s = opaque;

    if (!s->parser || s->bad_peer || s->stash_len) {
        return 0;
    }
    return READ_CHUNK;
}

static void export_chr_read(void *opaque, const uint8_t *buf, int size)
{
    USBRedirExport *s = opaque;

    assert(!s->stash_len && size <= READ_CHUNK);
    memcpy(s->stash, buf, size);
    s->stash_len = size;
    s->stash_pos = 0;
    export_process(s);
}

static void export_create_parser(USBRedirExport *s)
{
    uint32_t caps[USB_REDIR_CAPS_SIZE] = { 0 };
    struct usbredirparser *p = usbredirparser_create();

    if (!p) {
        return;
    }
    p->priv = s;
    p->log_func = export_log;
    p->read_func = export_read;
    p->write_func = export_write;
    p->hello_func = export_hello;
    p->reset_func = export_reset;
    p->set_configuration_func = export_set_configuration;
    p->get_configuration_func = export_get_configuration;
    p->set_alt_setting_func = export_set_alt_setting;
    p->get_alt_setting_func = export_get_alt_setting;
    p->start_iso_stream_func = export_start_iso_stream;
    p->stop_iso_stream_func = export_stop_iso_stream;
    p->start_interrupt_receiving_func = export_start_interrupt_receiving;
    p->stop_interrupt_receiving_func = export_stop_interrupt_receiving;
    p->alloc_bulk_streams_func = export_alloc_bulk_streams;
    p->free_bulk_streams_func = export_free_bulk_streams;
    p->cancel_data_packet_func = export_cancel_data_packet;
    p->filter_reject_func = export_noop;
    p->device_disconnect_ack_func = export_noop;
    p->start_bulk_receiving_func = export_start_bulk_receiving;
    p->stop_bulk_receiving_func = export_stop_bulk_receiving;
    p->control_packet_func = export_control_packet;
    p->bulk_packet_func = export_bulk_packet;
    p->iso_packet_func = export_iso_packet;
    p->interrupt_packet_func = export_interrupt_packet;

    usbredirparser_caps_set_cap(caps, usb_redir_cap_connect_device_version);
    usbredirparser_caps_set_cap(caps, usb_redir_cap_ep_info_max_packet_size);
    usbredirparser_caps_set_cap(caps, usb_redir_cap_64bits_ids);
    usbredirparser_caps_set_cap(caps, usb_redir_cap_32bits_bulk_length);

    s->parser = p;
    s->stash_len = s->stash_pos = 0;
    s->hdr_got = s->frame_left = 0;
    s->peer_ready = false;
    s->bad_peer = false;
    usbredirparser_init(p, "qemu usb-redir-export " QEMU_VERSION, caps,
                        USB_REDIR_CAPS_SIZE, usbredirparser_fl_usb_host);
    export_flush(s);
}

static void export_close(USBRedirExport *s)
{
    if (!s->parser) {
        return;
    }
    export_drop_all(s, false);
    usbredirparser_destroy(s->parser);
    s->parser = NULL;
    s->peer_ready = false;
    s->connected = false;
    if (s->chr_watch) {
        g_source_remove(s->chr_watch);
        s->chr_watch = 0;
    }
    if (s->dev_state != DEV_ABSENT) {
        /* Like a cable pull: the device loses its configuration */
        export_forget_device(s);
        usb_export_hc_reset(s->hc, &s->watch, false, NULL);
    }
    usb_export_hc_set_active(s->hc, &s->watch, false);
    s->enum_attempts = 0;
    timer_del(s->enum_timer);
    trace_usb_redir_export_closed(s->port);
}

static void export_close_bh(void *opaque)
{
    USBRedirExport *s = opaque;

    if (s->bad_peer) {
        export_close(s);
        qemu_chr_fe_disconnect(&s->cs);
        return;
    }
    export_close(s);
}

static void export_chr_event(void *opaque, QEMUChrEvent event)
{
    USBRedirExport *s = opaque;

    switch (event) {
    case CHR_EVENT_OPENED:
        export_close(s);
        qemu_bh_cancel(s->close_bh);
        export_create_parser(s);
        break;
    case CHR_EVENT_CLOSED:
        qemu_bh_schedule(s->close_bh);
        break;
    default:
        break;
    }
}

static void usb_redir_export_realize(DeviceState *dev, Error **errp)
{
    USBRedirExport *s = USB_REDIR_EXPORT(dev);
    int i;

    if (!s->hc) {
        error_setg(errp, "'hc' link is not set");
        return;
    }
    if (!s->port || !*s->port) {
        error_setg(errp, "'port' is not set");
        return;
    }
    if (!qemu_chr_fe_backend_connected(&s->cs)) {
        error_setg(errp, "'chardev' is not set");
        return;
    }
    if (strlen(s->port) >= sizeof(s->watch.path)) {
        error_setg(errp, "'port' is too long");
        return;
    }
    pstrcpy(s->watch.path, sizeof(s->watch.path), s->port);
    s->watch.changed = export_watch_changed;
    s->watch.opaque = s;
    if (!usb_export_hc_watch(s->hc, &s->watch, errp)) {
        return;
    }
    for (i = 0; i < NUM_EPS; i++) {
        QTAILQ_INIT(&s->ep[i].queue);
        s->ep[i].s = s;
        s->ep[i].int_timer = timer_new_ns(QEMU_CLOCK_VIRTUAL,
                                          export_int_in_poll, &s->ep[i]);
    }
    s->config = -1;
    usb_export_xfer_init(&s->enum_xfer, s->hc, export_enum_done);
    s->kick_bh = qemu_bh_new_guarded(export_kick_bh, s,
                                     &dev->mem_reentrancy_guard);
    s->close_bh = qemu_bh_new_guarded(export_close_bh, s,
                                      &dev->mem_reentrancy_guard);
    s->enum_timer = timer_new_ns(QEMU_CLOCK_VIRTUAL, export_enum_retry, s);
    qemu_chr_fe_set_handlers(&s->cs, export_can_read, export_chr_read,
                             export_chr_event, NULL, s, NULL, true);
}

static void usb_redir_export_unrealize(DeviceState *dev)
{
    USBRedirExport *s = USB_REDIR_EXPORT(dev);
    int i;

    qemu_chr_fe_deinit(&s->cs, true);
    export_close(s);
    export_forget_device(s);
    usb_export_xfer_cleanup(&s->enum_xfer);
    usb_export_hc_unwatch(s->hc, &s->watch);
    qemu_bh_delete(s->kick_bh);
    qemu_bh_delete(s->close_bh);
    timer_free(s->enum_timer);
    for (i = 0; i < NUM_EPS; i++) {
        timer_free(s->ep[i].int_timer);
    }
}

static const VMStateDescription vmstate_usb_redir_export = {
    .name = TYPE_USB_REDIR_EXPORT,
    .unmigratable = 1,
};

static const Property usb_redir_export_properties[] = {
    DEFINE_PROP_LINK("hc", USBRedirExport, hc, TYPE_USB_EXPORT_HC,
                     USBExportHC *),
    DEFINE_PROP_STRING("port", USBRedirExport, port),
    DEFINE_PROP_CHR("chardev", USBRedirExport, cs),
};

static void usb_redir_export_class_init(ObjectClass *klass, const void *data)
{
    DeviceClass *dc = DEVICE_CLASS(klass);

    dc->desc = "Export a USB device over usbredir";
    dc->realize = usb_redir_export_realize;
    dc->unrealize = usb_redir_export_unrealize;
    dc->vmsd = &vmstate_usb_redir_export;
    device_class_set_props(dc, usb_redir_export_properties);
    set_bit(DEVICE_CATEGORY_USB, dc->categories);
}

static const TypeInfo usb_redir_export_info = {
    .name          = TYPE_USB_REDIR_EXPORT,
    .parent        = TYPE_DEVICE,
    .instance_size = sizeof(USBRedirExport),
    .class_init    = usb_redir_export_class_init,
};
module_obj(TYPE_USB_REDIR_EXPORT);

static void usb_redir_export_register_types(void)
{
    type_register_static(&usb_redir_export_info);
}

type_init(usb_redir_export_register_types)
