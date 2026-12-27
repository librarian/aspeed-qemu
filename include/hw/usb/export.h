/*
 * USB export host controller: a private USB bus with a minimal host
 * driver, from which devices are exported (for example over usbredir).
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#ifndef HW_USB_EXPORT_H
#define HW_USB_EXPORT_H

#include "hw/core/sysbus.h"
#include "hw/usb/usb.h"
#include "qemu/queue.h"
#include "qemu/timer.h"

#define TYPE_USB_EXPORT_HC "usb-export-hc"
/* Ports of a hub on the root port that can be exported, "1.1" to "1.15" */
#define USB_EXPORT_HUB_PORTS 15
OBJECT_DECLARE_SIMPLE_TYPE(USBExportHC, USB_EXPORT_HC)

typedef struct USBExportXfer USBExportXfer;
typedef void USBExportXferDone(USBExportXfer *x);

typedef enum USBExportXferState {
    USB_EXPORT_XFER_IDLE,
    USB_EXPORT_XFER_ACTIVE,
    USB_EXPORT_XFER_DONE,
} USBExportXferState;

/*
 * One transfer to a device on the export bus.  A control transfer carries
 * its 8 setup bytes in @setup and runs setup, data and status in one
 * packet.  @done runs from a bottom half, never from inside device code;
 * the packet's status and actual_length hold the result.
 */
struct USBExportXfer {
    USBPacket packet;
    bool woken;
    USBExportHC *hc;
    uint8_t addr;
    uint8_t ep;
    uint8_t setup[8];
    uint8_t *buf;
    uint32_t len;
    int64_t retry_ns;
    QEMUTimer *retry;
    USBExportXferDone *done;
    USBExportXferState state;
    QTAILQ_ENTRY(USBExportXfer) next;
};

/* Called from a bottom half when a device behind @path may have changed */
typedef void USBExportWatchFn(void *opaque);
typedef void USBExportResetDone(void *opaque, bool ok);

/*
 * A user of one port.  The controller gives each watch its own device
 * address, which the device at @path gets on every addressed reset.
 */
typedef struct USBExportWatch {
    char path[16];
    USBExportWatchFn *changed;
    void *opaque;
    uint8_t addr;
    /* Set while the user has a peer: a hub is run only for active users */
    bool active;
    USBExportResetDone *reset_done;
    bool reset_address;
    bool reset_queued;
    QTAILQ_ENTRY(USBExportWatch) next;
    QTAILQ_ENTRY(USBExportWatch) reset_next;
} USBExportWatch;

struct USBExportHC {
    SysBusDevice parent_obj;

    USBBus bus;
    USBPort root;
    uint64_t packet_id;
    uint32_t generation;
    DECLARE_BITMAP(addrs, 128);
    QEMUBH *done_bh;
    QEMUBH *notify_bh;
    QEMUBH *wake_bh;
    QTAILQ_HEAD(, USBExportXfer) active;
    QTAILQ_HEAD(, USBExportXfer) done;
    QTAILQ_HEAD(, USBExportWatch) watches;
    /* Resets wait here: only one device may answer at address 0 */
    QTAILQ_HEAD(, USBExportWatch) resets;
    USBExportXfer reset_xfer;
    USBExportWatch *resetting;
    USBExportResetDone *reset_done;
    void *reset_opaque;
    bool reset_ok;
    QEMUBH *reset_bh;
    QEMUTimer *address_timer;

    /* A hub on the root port, driven for the users of its ports */
    int hub_state;
    uint8_t hub_addr;
    int hub_ports;
    int hub_step_port;
    uint32_t hub_dirty;
    uint16_t hub_status[USB_EXPORT_HUB_PORTS + 1];
    uint16_t hub_change[USB_EXPORT_HUB_PORTS + 1];
    int hub_reset_port;
    int hub_address_port;
    bool hub_reset_sent;
    int hub_reset_polls;
    int hub_ctl_op;
    int hub_ctl_port;
    USBExportXfer hub_ctl;
    USBExportXfer hub_int;
    uint8_t hub_buf[64];
    uint8_t hub_int_buf[2];
    int64_t next_poll_ns;
    QEMUTimer *hub_timer;
};

void usb_export_xfer_init(USBExportXfer *x, USBExportHC *hc,
                          USBExportXferDone *done);
void usb_export_xfer_cleanup(USBExportXfer *x);
/*
 * Sends @len bytes at @buf to (or fills them from) endpoint @ep of the
 * device at @addr.  For endpoint 0, x->setup must be filled in first.
 * NAKs are retried every @retry_ns of virtual time, or at once when the
 * device wakes the endpoint.
 */
void usb_export_xfer_submit(USBExportXfer *x, uint8_t addr, uint8_t ep,
                            uint8_t *buf, uint32_t len, int64_t retry_ns);
/* Stops a transfer; @done is not called for it. */
void usb_export_xfer_cancel(USBExportXfer *x);

bool usb_export_hc_watch(USBExportHC *hc, USBExportWatch *w, Error **errp);
void usb_export_hc_unwatch(USBExportHC *hc, USBExportWatch *w);
/* Marks whether @w has a peer; a hub is run while a user below it does. */
void usb_export_hc_set_active(USBExportHC *hc, USBExportWatch *w, bool on);
int usb_export_hc_speed(USBExportHC *hc, USBDevice *dev);
/* The device at @path, if attached; NULL otherwise. */
USBDevice *usb_export_hc_find(USBExportHC *hc, const char *path);
/*
 * Fails the transfers to the device at w->path and resets it; with
 * @address, then gives it w->addr.  @done, if set, runs from a bottom
 * half with the outcome.
 */
void usb_export_hc_reset(USBExportHC *hc, USBExportWatch *w, bool address,
                         USBExportResetDone *done);
/* Drops a reset that has not finished; its @done is not called. */
void usb_export_hc_reset_cancel(USBExportHC *hc, USBExportWatch *w);

#endif
