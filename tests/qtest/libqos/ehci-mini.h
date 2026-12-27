/*
 * A minimal EHCI driver for qtests: one queue head on the asynchronous
 * schedule, high-speed control and bulk transfers.
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#ifndef LIBQOS_EHCI_MINI_H
#define LIBQOS_EHCI_MINI_H

#include "../libqtest.h"

#define EHCI_MINI_MEM_SIZE  0x6000
#define EHCI_MINI_DATA_MAX  0x4000

/* Results of a transfer, besides a non-negative byte count */
#define EHCI_MINI_HALTED    (-1)
#define EHCI_MINI_TIMEOUT   (-2)

typedef void EhciMiniPoll(void *opaque);

typedef struct EhciMini {
    QTestState *qts;
    uint64_t op;
    uint64_t mem;
    /* Called on every polling round, e.g. to serve another QEMU */
    EhciMiniPoll *poll;
    void *poll_opaque;
    /* Wall-clock bound on one transfer */
    int64_t timeout_us;
} EhciMini;

/*
 * @base is the controller's capability registers; @mem is
 * EHCI_MINI_MEM_SIZE bytes of guest RAM the driver may use.
 */
void ehci_mini_init(EhciMini *e, QTestState *qts, uint64_t base, uint64_t mem);
bool ehci_mini_connected(EhciMini *e, int port);
/* Resets @port; returns whether it came out enabled. */
bool ehci_mini_port_reset(EhciMini *e, int port);
/*
 * Runs one control transfer; @data is read for OUT and written for IN.
 * Returns the data stage length, or EHCI_MINI_HALTED or EHCI_MINI_TIMEOUT.
 */
int ehci_mini_control(EhciMini *e, uint8_t addr, const uint8_t setup[8],
                      void *data);
/* Runs one bulk qTD of @len bytes; same results as ehci_mini_control(). */
int ehci_mini_bulk(EhciMini *e, uint8_t addr, uint8_t ep, uint16_t mps,
                   bool in, void *buf, uint32_t len);

#endif
