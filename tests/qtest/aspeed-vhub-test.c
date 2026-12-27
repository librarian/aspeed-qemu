/*
 * QTest testcase for the ASPEED USB virtual hub
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 *
 * The test plays both sides of the link on one machine: the host, through
 * a minimal EHCI async-schedule driver on EHCI1, and the guest's vhub
 * driver, through the vhub registers. Every host transfer is started, then
 * answered over MMIO while its qTD is still active, then waited for.
 */

#include "qemu/osdep.h"
#include "qobject/qdict.h"
#include "libqtest.h"
#include "hw/usb/ehci-regs.h"

#define VHUB                    0x1E6A0000
#define VHUB_CTRL               (VHUB + 0x00)
#define VHUB_CONF               (VHUB + 0x04)
#define VHUB_IER                (VHUB + 0x08)
#define VHUB_ISR                (VHUB + 0x0c)
#define VHUB_EP_ACK_IER         (VHUB + 0x10)
#define VHUB_EP_ACK_ISR         (VHUB + 0x18)
#define VHUB_SW_RESET           (VHUB + 0x20)
#define VHUB_USBSTS             (VHUB + 0x24)
#define VHUB_EP1_CTRL           (VHUB + 0x38)
#define VHUB_EP1_STS_CHG        (VHUB + 0x3c)
#define VHUB_SETUP(e)           (VHUB + 0x80 + 8 * (e))
#define VHUB_DEV(n)             (VHUB + 0x100 + 0x10 * (n))
#define VHUB_EPN(i)             (VHUB + 0x200 + 0x10 * (i))

#define CTRL_LONG_DESC          (1 << 18)
#define CTRL_UPSTREAM_CONNECT   (1 << 0)
#define ISR_EP0_SETUP           (1 << 0)
#define ISR_EP0_OUT_ACK         (1 << 1)
#define ISR_EP0_IN_ACK          (1 << 3)
#define ISR_EP0_OUT_NAK         (1 << 2)
#define ISR_EP0_IN_NAK          (1 << 4)
#define ISR_BUS_RESET           (1 << 6)
#define ISR_DEVICE(n)           (1 << (9 + (n)))
#define ISR_EP_POOL_ACK         (1 << 16)
#define USBSTS_HISPEED          (1 << 27)
#define EP0_STALL               (1 << 0)
#define EP0_TX_RDY              (1 << 1)
#define EP0_RX_RDY              (1 << 2)
#define EP0_TX_LEN(n)           ((n) << 8)
#define EP0_RX_LEN(v)           (((v) >> 16) & 0x7f)
#define EP1_ENABLE              (1 << 0)
#define EP1_STALL               (1 << 1)

#define DEV_EN_ENABLE_PORT      (1 << 0)
#define DEV_EN_SETUP_IRQ        (1 << 2)
#define DEV_EN_EP0_IRQS         (DEV_EN_SETUP_IRQ | (1 << 3) | (1 << 5))
#define DEV_ISR                 0x4
#define DEV_EP0_CTRL            0x8
#define DEV_EP0_DATA            0xc

#define EPN_CONFIG              0x0
#define EPN_DMA_CTRL            0x4
#define EPN_DESC_BASE           0x8
#define EPN_DESC_STATUS         0xc
#define EPN_CFG(dev, ep, out, type, mps) (1 | ((dev) + 1) << 1 | (out) << 4 | \
                                          (type) << 5 | (ep) << 8 | \
                                          (mps) << 16)
#define EPN_CFG_STALL           (1 << 12)
#define EPN_BULK                1
#define EPN_INT                 2
#define EPN_DMA_DESC_MODE       (1 << 0)
#define EPN_DMA_SINGLE_STAGE    (1 << 1)
#define EPN_DMA_CTRL_RESET      (1 << 2)
#define EPN_DMA_IN_LONG         (1 << 3)
#define EPN_PROC_STS(v)         (((v) >> 4) & 0xf)
#define EPN_RPTR(v)             (((v) >> 8) & 0xff)
#define EPN_TX_SIZE(v)          (((v) >> 16) & 0x7ff)
#define EPN_SET_TX_SIZE(n)      ((n) << 16)
#define DESC1_INTR              (1u << 31)

/* AST2600 EHCI1: platform-ehci, no companion, sharing the vhub's IRQ */
#define EHCI1_OPREGS            (0x1E6A1000 + 0x20)
#define EHCI1_PORTSC0           (EHCI1_OPREGS + 0x44)
#define ORGATE                  "/machine/soc/ehci1-vhub-orgate"

static uint32_t dram = 0x80000000;
#define QH_ADDR                 (dram + 0x1000)
#define SETUP_ADDR              (dram + 0x1100)
#define TD_ADDR(n)              (dram + 0x1200 + (n) * 0x20)
#define DATA_ADDR               (dram + 0x2000)
#define DATA_MAX                4096
#define EP0_BUF(e)              (dram + 0x8000 + 64 * (e))
#define RING(i)                 (dram + 0x10000 + 0x800 * (i))
#define BUF(i)                  (dram + 0x20000 + 0x1000 * (i))

#define NLPTR_T                 1
#define NLPTR_QH                (1 << 1)
#define QH_EPCHAR(addr, ep, mps) (((mps) << 16) | (1 << 15) | (1 << 14) | \
                                  (2 << 12) | ((ep) << 8) | (addr))
#define QTD_PID_OUT             (0 << 8)
#define QTD_PID_IN              (1 << 8)
#define QTD_PID_SETUP           (2 << 8)
#define QTD_ACTIVE              (1 << 7)
#define QTD_HALTED              (1 << 6)
#define QTD_XACTERR             (1 << 3)
#define QTD_CERR3               (3 << 10)
#define QTD_TOGGLE              (1u << 31)
#define QTD_BYTES(t)            (((t) >> 16) & 0x7fff)

#define POLL_FRAMES             100

/* The hub sits on EHCI1 port 1; the guest enables downstream device 2 */
#define HUB_ADDR                1
#define DEV                     2

static QTestState *start(bool with_hub)
{
    QTestState *qts;

    qts = qtest_initf("-machine ast2600-evb%s", with_hub ?
                      " -device aspeed.vhub-hub,vhub=/machine/soc/vhub,"
                      "bus=usb-bus.0" : "");
    qtest_irq_intercept_in(qts, ORGATE);
    return qts;
}

static bool vhub_irq(QTestState *qts)
{
    return qtest_get_irq(qts, 1);
}

static bool port_connected(QTestState *qts)
{
    return qtest_readl(qts, EHCI1_PORTSC0) & PORTSC_CONNECT;
}

static void port_reset(QTestState *qts)
{
    qtest_writel(qts, EHCI1_PORTSC0, PORTSC_PPOWER | PORTSC_PRESET);
    qtest_writel(qts, EHCI1_PORTSC0, PORTSC_PPOWER);
    g_assert_true(qtest_readl(qts, EHCI1_PORTSC0) & PORTSC_PED);
}

/* Engine 0 is the hub's EP0, engine n + 1 is device n's */
static uint32_t ep0_isr(int e)
{
    return e ? VHUB_DEV(e - 1) + DEV_ISR : VHUB_ISR;
}

static uint32_t ep0_ctrl(int e)
{
    return e ? VHUB_DEV(e - 1) + DEV_EP0_CTRL : VHUB + 0x30;
}

/* What the vhub driver does at probe, plus enabling the hub's pull-up */
static void guest_init(QTestState *qts)
{
    int e;

    qtest_writel(qts, VHUB + 0x34, EP0_BUF(0));
    for (e = 1; e <= 7; e++) {
        qtest_writel(qts, VHUB_DEV(e - 1) + DEV_EP0_DATA, EP0_BUF(e));
    }
    qtest_writel(qts, VHUB_EP1_CTRL, EP1_ENABLE);
    qtest_writel(qts, VHUB_IER, ISR_EP0_SETUP | ISR_EP0_OUT_ACK |
                 ISR_EP0_IN_ACK | ISR_BUS_RESET | ISR_EP_POOL_ACK);
    qtest_writel(qts, VHUB_CTRL, CTRL_UPSTREAM_CONNECT);
}

static void qtd(QTestState *qts, int n, bool last, uint32_t token,
                uint32_t len, uint32_t buf)
{
    uint32_t at = TD_ADDR(n);

    qtest_writel(qts, at + 0x00, last ? NLPTR_T : TD_ADDR(n + 1));
    qtest_writel(qts, at + 0x04, NLPTR_T);
    qtest_writel(qts, at + 0x08, token | (len << 16) | QTD_CERR3 | QTD_ACTIVE);
    qtest_writel(qts, at + 0x0c, buf);
}

static uint32_t qtd_token(QTestState *qts, int n)
{
    return qtest_readl(qts, TD_ADDR(n) + 0x08);
}

/* Runs the qTD chain at TD_ADDR(0) on one QH in the async schedule */
static void ehci_start(QTestState *qts, uint32_t epchar)
{
    qtest_writel(qts, QH_ADDR + 0x00, QH_ADDR | NLPTR_QH);
    qtest_writel(qts, QH_ADDR + 0x04, epchar);
    qtest_writel(qts, QH_ADDR + 0x08, 1u << 30);
    qtest_writel(qts, QH_ADDR + 0x0c, 0);
    qtest_writel(qts, QH_ADDR + 0x10, TD_ADDR(0));
    qtest_writel(qts, QH_ADDR + 0x14, NLPTR_T);
    qtest_writel(qts, QH_ADDR + 0x18, 0);
    qtest_writel(qts, EHCI1_OPREGS + ASYNCLISTADDR, QH_ADDR);
    qtest_writel(qts, EHCI1_OPREGS + USBCMD, USBCMD_RUNSTOP | USBCMD_ASE);
}

static void ehci_stop(QTestState *qts)
{
    qtest_writel(qts, EHCI1_OPREGS + USBCMD, 0);
    qtest_clock_step(qts, 1000 * 1000);
}

/* Steps frames until qTD @n retires; false if it is still active */
static bool ehci_wait(QTestState *qts, int n)
{
    int i;

    for (i = 0; i < POLL_FRAMES; i++) {
        if (!(qtd_token(qts, n) & QTD_ACTIVE)) {
            return true;
        }
        qtest_clock_step(qts, 1000 * 1000);
    }
    return false;
}

/* Steps frames until any of @mask is set at @reg; false if none is */
static bool vhub_wait(QTestState *qts, uint32_t reg, uint32_t mask)
{
    int i;

    for (i = 0; i < POLL_FRAMES; i++) {
        if (qtest_readl(qts, reg) & mask) {
            return true;
        }
        qtest_clock_step(qts, 1000 * 1000);
    }
    return false;
}

/* The guest takes the SETUP on engine @e and checks it is @req */
static void guest_take_setup(QTestState *qts, int e, const uint8_t req[8])
{
    uint8_t got[8];

    g_assert_true(vhub_wait(qts, ep0_isr(e), ISR_EP0_SETUP));
    qtest_memread(qts, VHUB_SETUP(e), got, 8);
    g_assert_cmpmem(got, 8, req, 8);
    qtest_writel(qts, ep0_isr(e), ISR_EP0_SETUP);
}

static void guest_ack(QTestState *qts, int e, uint32_t bit)
{
    g_assert_cmphex(qtest_readl(qts, ep0_isr(e)) & bit, ==, bit);
    qtest_writel(qts, ep0_isr(e), bit);
}

/* The guest answers an IN request in 64-byte packets, as the driver does */
static void guest_send(QTestState *qts, int e, const uint8_t *buf, int len)
{
    int off = 0, n;

    do {
        n = MIN(len - off, 64);
        qtest_memwrite(qts, EP0_BUF(e), buf + off, n);
        qtest_writel(qts, ep0_ctrl(e), EP0_TX_LEN(n));
        qtest_writel(qts, ep0_ctrl(e), EP0_TX_LEN(n) | EP0_TX_RDY);
        guest_ack(qts, e, ISR_EP0_IN_ACK);
        off += n;
    } while (n == 64);
    qtest_writel(qts, ep0_ctrl(e), EP0_RX_RDY);
    guest_ack(qts, e, ISR_EP0_OUT_ACK);
}

/* Host side of a control IN request; the qTDs are left active */
static void host_control_in(QTestState *qts, uint8_t addr,
                            const uint8_t req[8])
{
    uint16_t len = req[6] | req[7] << 8;

    qtest_memwrite(qts, SETUP_ADDR, req, 8);
    qtd(qts, 0, false, QTD_PID_SETUP, 8, SETUP_ADDR);
    qtd(qts, 1, false, QTD_TOGGLE | QTD_PID_IN, len, DATA_ADDR);
    qtd(qts, 2, true, QTD_TOGGLE | QTD_PID_OUT, 0, 0);
    ehci_start(qts, QH_EPCHAR(addr, 0, 64));
}

/* Returns the IN length the host received */
static int host_finish_in(QTestState *qts, uint8_t *in)
{
    uint16_t want = qtest_readw(qts, SETUP_ADDR + 6);
    uint32_t token;
    int len;

    g_assert_true(ehci_wait(qts, 2));
    g_assert_false(qtd_token(qts, 2) & QTD_HALTED);
    token = qtd_token(qts, 1);
    g_assert_false(token & QTD_HALTED);
    len = want - QTD_BYTES(token);
    qtest_memread(qts, DATA_ADDR, in, len);
    ehci_stop(qts);
    return len;
}

static int control_in(QTestState *qts, uint8_t addr, int e,
                      const uint8_t req[8], const uint8_t *reply, int rlen,
                      uint8_t *in)
{
    host_control_in(qts, addr, req);
    guest_take_setup(qts, e, req);
    guest_send(qts, e, reply, rlen);
    return host_finish_in(qts, in);
}

/* A request with no data stage, which the guest completes */
static void control_nodata(QTestState *qts, uint8_t addr, int e,
                           const uint8_t req[8])
{
    qtest_memwrite(qts, SETUP_ADDR, req, 8);
    qtd(qts, 0, false, QTD_PID_SETUP, 8, SETUP_ADDR);
    qtd(qts, 1, true, QTD_TOGGLE | QTD_PID_IN, 0, 0);
    ehci_start(qts, QH_EPCHAR(addr, 0, 64));
    guest_take_setup(qts, e, req);
    qtest_writel(qts, ep0_ctrl(e), EP0_TX_RDY);
    guest_ack(qts, e, ISR_EP0_IN_ACK);
    g_assert_true(ehci_wait(qts, 1));
    g_assert_false(qtd_token(qts, 1) & QTD_HALTED);
    ehci_stop(qts);
}

/* Nothing answers @addr: QEMU's EHCI leaves the qTD active */
static void control_unanswered(QTestState *qts, uint8_t addr)
{
    const uint8_t req[8] = { 0x80, 6, 0, 1, 0, 0, 18, 0 };

    qtest_memwrite(qts, SETUP_ADDR, req, 8);
    qtd(qts, 0, true, QTD_PID_SETUP, 8, SETUP_ADDR);
    ehci_start(qts, QH_EPCHAR(addr, 0, 64));
    g_assert_false(ehci_wait(qts, 0));
    ehci_stop(qts);
}

/* Enumerates the hub: reset, SET_ADDRESS(HUB_ADDR) */
static void hub_up(QTestState *qts)
{
    const uint8_t set_addr[8] = { 0x00, 5, HUB_ADDR, 0, 0, 0, 0, 0 };

    guest_init(qts);
    port_reset(qts);
    qtest_writel(qts, VHUB_ISR, ISR_BUS_RESET);
    control_nodata(qts, 0, 0, set_addr);
}

/* The guest's answer to a port reset on port DEV + 1 */
static void dev_up(QTestState *qts, uint32_t irqs)
{
    qtest_writel(qts, VHUB_DEV(DEV), DEV_EN_ENABLE_PORT | irqs);
    qtest_writel(qts, VHUB_IER, qtest_readl(qts, VHUB_IER) |
                 ISR_DEVICE(DEV));
}

static void test_pullup(void)
{
    QTestState *qts = start(true);
    g_autofree char *info = NULL;

    g_assert_false(port_connected(qts));
    guest_init(qts);
    g_assert_true(port_connected(qts));
    info = qtest_hmp(qts, "info usb");
    g_assert(strstr(info, "ASPEED vHub"));
    g_assert(strstr(info, "Speed 480 Mb/s"));

    qtest_writel(qts, VHUB_CTRL, 0);
    g_assert_false(port_connected(qts));

    qtest_quit(qts);
}

static void test_pullup_without_hub(void)
{
    QTestState *qts = start(false);

    guest_init(qts);
    g_assert_false(port_connected(qts));
    g_assert_cmphex(qtest_readl(qts, VHUB_CTRL), ==, CTRL_UPSTREAM_CONNECT);

    qtest_quit(qts);
}

static void test_bus_reset(void)
{
    QTestState *qts = start(true);

    guest_init(qts);
    qtest_writel(qts, VHUB_IER, 0);
    g_assert_cmphex(qtest_readl(qts, VHUB_ISR), ==, 0);
    g_assert_cmphex(qtest_readl(qts, VHUB_USBSTS), ==, 0);

    port_reset(qts);
    g_assert_cmphex(qtest_readl(qts, VHUB_ISR), ==, ISR_BUS_RESET);
    g_assert_cmphex(qtest_readl(qts, VHUB_USBSTS), ==, USBSTS_HISPEED);
    g_assert_false(vhub_irq(qts));
    qtest_writel(qts, VHUB_IER, ISR_BUS_RESET);
    g_assert_true(vhub_irq(qts));

    /* write-1-to-clear: other bits and zero leave it set */
    qtest_writel(qts, VHUB_ISR, 0);
    qtest_writel(qts, VHUB_ISR, ~ISR_BUS_RESET);
    g_assert_cmphex(qtest_readl(qts, VHUB_ISR), ==, ISR_BUS_RESET);
    g_assert_true(vhub_irq(qts));
    qtest_writel(qts, VHUB_ISR, ISR_BUS_RESET);
    g_assert_cmphex(qtest_readl(qts, VHUB_ISR), ==, 0);
    g_assert_false(vhub_irq(qts));

    qtest_quit(qts);
}

static void test_hub_descriptor(void)
{
    const uint8_t get_dev[8] = { 0x80, 6, 0, 1, 0, 0, 64, 0 };
    const uint8_t get_cfg[8] = { 0x80, 6, 0, 2, 0, 0, 0xff, 0 };
    QTestState *qts = start(true);
    uint8_t reply[100], in[DATA_MAX];
    int i;

    for (i = 0; i < sizeof(reply); i++) {
        reply[i] = 0x40 + i;
    }
    guest_init(qts);
    port_reset(qts);

    /* shorter than wLength: the short packet ends it */
    g_assert_cmpint(control_in(qts, 0, 0, get_dev, reply, 18, in), ==, 18);
    g_assert_cmpmem(in, 18, reply, 18);

    /* several packets, the last one short */
    g_assert_cmpint(control_in(qts, 0, 0, get_cfg, reply, 100, in), ==, 100);
    g_assert_cmpmem(in, 100, reply, 100);

    /* exactly wLength: done without a short packet */
    g_assert_cmpint(control_in(qts, 0, 0, get_dev, reply, 64, in), ==, 64);
    g_assert_cmpmem(in, 64, reply, 64);

    qtest_quit(qts);
}

/*
 * A control IN transfer ends with the status stage: while the guest has
 * sent the data but not armed the status OUT, the host's transfer stays
 * open, so its next request cannot overtake the driver.
 */
static void test_control_in_status_stage(void)
{
    const uint8_t get_dev[8] = { 0x80, 6, 0, 1, 0, 0, 18, 0 };
    QTestState *qts = start(true);
    uint8_t reply[18] = { 18, 1, 0, 2, 9 }, in[DATA_MAX];

    hub_up(qts);
    host_control_in(qts, HUB_ADDR, get_dev);
    guest_take_setup(qts, 0, get_dev);
    qtest_memwrite(qts, EP0_BUF(0), reply, sizeof(reply));
    qtest_writel(qts, ep0_ctrl(0), EP0_TX_LEN(18) | EP0_TX_RDY);
    guest_ack(qts, 0, ISR_EP0_IN_ACK);
    g_assert_false(ehci_wait(qts, 2));

    qtest_writel(qts, ep0_ctrl(0), EP0_RX_RDY);
    guest_ack(qts, 0, ISR_EP0_OUT_ACK);
    g_assert_cmpint(host_finish_in(qts, in), ==, sizeof(reply));
    g_assert_cmpmem(in, sizeof(reply), reply, sizeof(reply));
    qtest_quit(qts);
}

static void test_set_address(void)
{
    const uint8_t get_dev[8] = { 0x80, 6, 0, 1, 0, 0, 18, 0 };
    QTestState *qts = start(true);
    uint8_t reply[18] = { 18, 1 }, in[DATA_MAX];

    hub_up(qts);
    /* the old address no longer reaches the hub, and the guest sees nothing */
    control_unanswered(qts, 0);
    g_assert_cmphex(qtest_readl(qts, VHUB_ISR) & ISR_EP0_SETUP, ==, 0);

    g_assert_cmpint(control_in(qts, HUB_ADDR, 0, get_dev, reply, 18, in), ==,
                    18);
    g_assert_cmpmem(in, 18, reply, 18);

    qtest_quit(qts);
}

static void test_hub_stall(void)
{
    const uint8_t bad[8] = { 0xc0, 0x55, 0, 0, 0, 0, 8, 0 };
    const uint8_t get_dev[8] = { 0x80, 6, 0, 1, 0, 0, 18, 0 };
    QTestState *qts = start(true);
    uint8_t reply[18] = { 18, 1 }, in[DATA_MAX];

    guest_init(qts);
    port_reset(qts);

    host_control_in(qts, 0, bad);
    guest_take_setup(qts, 0, bad);
    qtest_writel(qts, ep0_ctrl(0), EP0_STALL);
    /* QEMU's USB core fails the stage that is waiting, here the SETUP */
    g_assert_true(ehci_wait(qts, 0));
    g_assert_cmphex(qtd_token(qts, 0) & (QTD_HALTED | QTD_XACTERR), ==,
                    QTD_HALTED);
    ehci_stop(qts);

    /* the next SETUP clears the stall */
    host_control_in(qts, 0, get_dev);
    guest_take_setup(qts, 0, get_dev);
    g_assert_cmphex(qtest_readl(qts, ep0_ctrl(0)) & EP0_STALL, ==, 0);
    guest_send(qts, 0, reply, 18);
    g_assert_cmpint(host_finish_in(qts, in), ==, 18);

    qtest_quit(qts);
}

static void host_ep1_in(QTestState *qts)
{
    qtd(qts, 0, true, QTD_PID_IN, 1, DATA_ADDR);
    ehci_start(qts, QH_EPCHAR(HUB_ADDR, 1, 1));
}

static void test_hub_status_change(void)
{
    QTestState *qts = start(true);
    uint8_t in;

    hub_up(qts);

    /* no change: the poll is NAKed and stays active */
    host_ep1_in(qts);
    g_assert_false(ehci_wait(qts, 0));
    qtest_writel(qts, VHUB_EP1_STS_CHG, 1 << (DEV + 1));
    g_assert_true(ehci_wait(qts, 0));
    g_assert_false(qtd_token(qts, 0) & QTD_HALTED);
    g_assert_cmpint(QTD_BYTES(qtd_token(qts, 0)), ==, 0);
    in = qtest_readb(qts, DATA_ADDR);
    g_assert_cmphex(in, ==, 1 << (DEV + 1));
    ehci_stop(qts);

    /* a disabled endpoint NAKs even with a change pending */
    qtest_writel(qts, VHUB_EP1_CTRL, 0);
    host_ep1_in(qts);
    g_assert_false(ehci_wait(qts, 0));
    ehci_stop(qts);

    qtest_writel(qts, VHUB_EP1_CTRL, EP1_ENABLE | EP1_STALL);
    host_ep1_in(qts);
    g_assert_true(ehci_wait(qts, 0));
    g_assert_true(qtd_token(qts, 0) & QTD_HALTED);
    ehci_stop(qts);

    qtest_quit(qts);
}

static void test_port_enable(void)
{
    const uint8_t get_dev[8] = { 0x80, 6, 0, 1, 0, 0, 18, 0 };
    QTestState *qts = start(true);
    uint8_t reply[18] = { 18, 1, 0, 2 }, in[DATA_MAX];

    hub_up(qts);
    control_unanswered(qts, 0);

    /* enabled, with the device's SETUP interrupt masked */
    dev_up(qts, 0);
    host_control_in(qts, 0, get_dev);
    g_assert_true(vhub_wait(qts, ep0_isr(DEV + 1), ISR_EP0_SETUP));
    g_assert_cmphex(qtest_readl(qts, VHUB_ISR) & ISR_DEVICE(DEV), ==, 0);
    g_assert_cmphex(qtest_readl(qts, ep0_isr(0)) & ISR_EP0_SETUP, ==, 0);
    g_assert_false(vhub_irq(qts));
    qtest_writel(qts, ep0_isr(DEV + 1), 0);
    qtest_writel(qts, ep0_isr(DEV + 1), ISR_EP0_IN_ACK);
    g_assert_cmphex(qtest_readl(qts, ep0_isr(DEV + 1)), ==, ISR_EP0_SETUP);

    /* the enable rolls the device's status up into the hub's */
    qtest_writel(qts, VHUB_DEV(DEV), DEV_EN_ENABLE_PORT | DEV_EN_EP0_IRQS);
    g_assert_cmphex(qtest_readl(qts, VHUB_ISR) & ISR_DEVICE(DEV), ==,
                    ISR_DEVICE(DEV));
    g_assert_true(vhub_irq(qts));
    guest_take_setup(qts, DEV + 1, get_dev);
    g_assert_cmphex(qtest_readl(qts, VHUB_ISR) & ISR_DEVICE(DEV), ==, 0);
    g_assert_false(vhub_irq(qts));
    guest_send(qts, DEV + 1, reply, 18);
    g_assert_cmpint(host_finish_in(qts, in), ==, 18);
    g_assert_cmpmem(in, 18, reply, 18);

    /* disabled again: the address is gone */
    qtest_writel(qts, VHUB_DEV(DEV), 0);
    control_unanswered(qts, 0);
    g_assert_cmphex(qtest_readl(qts, ep0_isr(DEV + 1)), ==, 0);

    qtest_quit(qts);
}

static void test_bus_reset_drops_devices(void)
{
    const uint8_t set_addr[8] = { 0x00, 5, HUB_ADDR, 0, 0, 0, 0, 0 };
    QTestState *qts = start(true);

    hub_up(qts);
    dev_up(qts, DEV_EN_EP0_IRQS);
    port_reset(qts);
    qtest_writel(qts, VHUB_ISR, ISR_BUS_RESET);
    control_nodata(qts, 0, 0, set_addr);
    /* the guest keeps ENABLE_PORT set, but the device is gone from 0 */
    g_assert_true(qtest_readl(qts, VHUB_DEV(DEV)) & DEV_EN_ENABLE_PORT);
    control_unanswered(qts, 0);
    g_assert_cmphex(qtest_readl(qts, ep0_isr(DEV + 1)), ==, 0);

    qtest_quit(qts);
}

static void test_ep0_out(void)
{
    const uint8_t req[8] = { 0x41, 0x22, 0, 0, 0, 0, 10, 0 };
    uint8_t data[20], got[64];
    QTestState *qts = start(true);
    uint32_t ctrl;
    int i;

    for (i = 0; i < sizeof(data); i++) {
        data[i] = 0xa0 + i;
    }
    hub_up(qts);
    dev_up(qts, DEV_EN_EP0_IRQS);

    /* the host sends more than wLength; the device gets wLength */
    qtest_memwrite(qts, SETUP_ADDR, req, 8);
    qtest_memwrite(qts, DATA_ADDR, data, sizeof(data));
    qtest_memset(qts, EP0_BUF(DEV + 1), 0, 64);
    qtd(qts, 0, false, QTD_PID_SETUP, 8, SETUP_ADDR);
    qtd(qts, 1, false, QTD_TOGGLE | QTD_PID_OUT, sizeof(data), DATA_ADDR);
    qtd(qts, 2, true, QTD_TOGGLE | QTD_PID_IN, 0, 0);
    ehci_start(qts, QH_EPCHAR(0, 0, 64));
    guest_take_setup(qts, DEV + 1, req);

    qtest_writel(qts, ep0_ctrl(DEV + 1), EP0_RX_RDY);
    guest_ack(qts, DEV + 1, ISR_EP0_OUT_ACK);
    ctrl = qtest_readl(qts, ep0_ctrl(DEV + 1));
    g_assert_cmpint(EP0_RX_LEN(ctrl), ==, 10);
    qtest_memread(qts, EP0_BUF(DEV + 1), got, sizeof(got));
    g_assert_cmpmem(got, 10, data, 10);
    g_assert_cmpint(got[10], ==, 0);
    /* the status stage waits for the guest */
    g_assert_false(ehci_wait(qts, 2));

    qtest_writel(qts, ep0_ctrl(DEV + 1), EP0_TX_RDY);
    guest_ack(qts, DEV + 1, ISR_EP0_IN_ACK);
    g_assert_true(ehci_wait(qts, 2));
    g_assert_false(qtd_token(qts, 2) & QTD_HALTED);
    ehci_stop(qts);

    qtest_quit(qts);
}

/* Pool endpoint @i as the driver enables it */
static void epn_enable(QTestState *qts, int i, uint32_t cfg, bool in)
{
    uint32_t dma = in ? EPN_DMA_DESC_MODE | EPN_DMA_IN_LONG :
                        EPN_DMA_SINGLE_STAGE;

    qtest_writel(qts, VHUB_EPN(i) + EPN_CONFIG, 0);
    qtest_writel(qts, VHUB_EPN(i) + EPN_DMA_CTRL, EPN_DMA_CTRL_RESET);
    qtest_writel(qts, VHUB_EPN(i) + EPN_CONFIG, cfg);
    if (in) {
        qtest_writel(qts, VHUB_EPN(i) + EPN_DESC_STATUS, 0);
        qtest_writel(qts, VHUB_EPN(i) + EPN_DESC_BASE, RING(i));
    }
    qtest_writel(qts, VHUB_EPN(i) + EPN_DMA_CTRL, dma | EPN_DMA_CTRL_RESET);
    qtest_writel(qts, VHUB_EPN(i) + EPN_DMA_CTRL, dma);
    if (!in) {
        qtest_writel(qts, VHUB_EPN(i) + EPN_DESC_STATUS, 0);
    }
    qtest_writel(qts, VHUB_EP_ACK_ISR, 1 << i);
    qtest_writel(qts, VHUB_EP_ACK_IER,
                 qtest_readl(qts, VHUB_EP_ACK_IER) | 1 << i);
}

static void desc(QTestState *qts, int i, int d, uint32_t addr, uint32_t len,
                 bool intr)
{
    qtest_writel(qts, RING(i) + 8 * d, addr);
    qtest_writel(qts, RING(i) + 8 * d + 4, len | (intr ? DESC1_INTR : 0));
}

static void host_bulk(QTestState *qts, uint8_t ep, bool in, uint32_t len)
{
    qtd(qts, 0, true, in ? QTD_PID_IN : QTD_PID_OUT, len, DATA_ADDR);
    ehci_start(qts, QH_EPCHAR(0, ep, 512));
}

static void pool_setup(QTestState *qts)
{
    hub_up(qts);
    dev_up(qts, DEV_EN_EP0_IRQS);
}

static void test_bulk_in(void)
{
    QTestState *qts = start(true);
    uint8_t data[1124], got[DATA_MAX];
    uint32_t sts;
    int i;

    for (i = 0; i < sizeof(data); i++) {
        data[i] = i * 7;
    }
    pool_setup(qts);
    epn_enable(qts, 5, EPN_CFG(DEV, 1, 0, EPN_BULK, 512), true);
    g_assert_cmpint(EPN_PROC_STS(qtest_readl(qts, VHUB_EPN(5) +
                                             EPN_DMA_CTRL)), ==, 8);

    /* three descriptors, one host qTD */
    qtest_memwrite(qts, BUF(0), data, sizeof(data));
    desc(qts, 5, 0, BUF(0), 512, false);
    desc(qts, 5, 1, BUF(0) + 512, 512, false);
    desc(qts, 5, 2, BUF(0) + 1024, 100, true);
    qtest_writel(qts, VHUB_EPN(5) + EPN_DESC_STATUS, 3);
    g_assert_false(vhub_irq(qts));

    host_bulk(qts, 1, true, DATA_MAX);
    g_assert_true(ehci_wait(qts, 0));
    g_assert_false(qtd_token(qts, 0) & QTD_HALTED);
    g_assert_cmpint(DATA_MAX - QTD_BYTES(qtd_token(qts, 0)), ==, 1124);
    qtest_memread(qts, DATA_ADDR, got, 1124);
    g_assert_cmpmem(got, 1124, data, 1124);
    ehci_stop(qts);

    sts = qtest_readl(qts, VHUB_EPN(5) + EPN_DESC_STATUS);
    g_assert_cmpint(EPN_RPTR(sts), ==, 3);
    g_assert_cmphex(qtest_readl(qts, VHUB_EP_ACK_ISR), ==, 1 << 5);
    g_assert_cmphex(qtest_readl(qts, VHUB_ISR) & ISR_EP_POOL_ACK, ==,
                    ISR_EP_POOL_ACK);
    g_assert_true(vhub_irq(qts));
    qtest_writel(qts, VHUB_EP_ACK_ISR, 1 << 5);
    g_assert_cmphex(qtest_readl(qts, VHUB_ISR) & ISR_EP_POOL_ACK, ==, 0);
    g_assert_false(vhub_irq(qts));

    /* an empty ring parks the IN until the guest kicks */
    host_bulk(qts, 1, true, DATA_MAX);
    g_assert_false(ehci_wait(qts, 0));
    desc(qts, 5, 3, BUF(0), 100, true);
    qtest_writel(qts, VHUB_EPN(5) + EPN_DESC_STATUS, 4);
    g_assert_true(ehci_wait(qts, 0));
    g_assert_cmpint(DATA_MAX - QTD_BYTES(qtd_token(qts, 0)), ==, 100);
    ehci_stop(qts);

    /* one long descriptor: its last packet is short and ends the transfer */
    desc(qts, 5, 4, BUF(0), 1100, true);
    qtest_writel(qts, VHUB_EPN(5) + EPN_DESC_STATUS, 5);
    host_bulk(qts, 1, true, DATA_MAX);
    g_assert_true(ehci_wait(qts, 0));
    g_assert_cmpint(DATA_MAX - QTD_BYTES(qtd_token(qts, 0)), ==, 1100);
    qtest_memread(qts, DATA_ADDR, got, 1100);
    g_assert_cmpmem(got, 1100, data, 1100);
    ehci_stop(qts);

    qtest_quit(qts);
}

static void test_bulk_in_drop(void)
{
    QTestState *qts = start(true);
    uint32_t sts;

    pool_setup(qts);
    epn_enable(qts, 5, EPN_CFG(DEV, 1, 0, EPN_BULK, 512), true);
    desc(qts, 5, 0, BUF(0), 100, true);
    desc(qts, 5, 1, BUF(0), 50, true);
    qtest_writel(qts, VHUB_EPN(5) + EPN_DESC_STATUS, 1);

    /* the driver's dequeue: DMA reset, then RPTR = WPTR */
    qtest_writel(qts, VHUB_EPN(5) + EPN_DMA_CTRL, EPN_DMA_CTRL_RESET);
    qtest_writel(qts, VHUB_EPN(5) + EPN_DESC_STATUS, 1 << 8 | 1);
    qtest_writel(qts, VHUB_EPN(5) + EPN_DMA_CTRL,
                 EPN_DMA_DESC_MODE | EPN_DMA_IN_LONG);
    sts = qtest_readl(qts, VHUB_EPN(5) + EPN_DESC_STATUS);
    g_assert_cmpint(EPN_RPTR(sts), ==, 1);

    /* a plain kick never moves the read pointer */
    qtest_writel(qts, VHUB_EPN(5) + EPN_DESC_STATUS, 2);
    sts = qtest_readl(qts, VHUB_EPN(5) + EPN_DESC_STATUS);
    g_assert_cmpint(EPN_RPTR(sts), ==, 1);

    host_bulk(qts, 1, true, DATA_MAX);
    g_assert_true(ehci_wait(qts, 0));
    g_assert_cmpint(DATA_MAX - QTD_BYTES(qtd_token(qts, 0)), ==, 50);
    ehci_stop(qts);

    /* enabling clears the ring, read pointer included */
    epn_enable(qts, 5, EPN_CFG(DEV, 1, 0, EPN_BULK, 512), true);
    sts = qtest_readl(qts, VHUB_EPN(5) + EPN_DESC_STATUS);
    g_assert_cmphex(sts, ==, 0);

    qtest_quit(qts);
}

static void bulk_in_stalls(QTestState *qts)
{
    host_bulk(qts, 1, true, DATA_MAX);
    g_assert_true(ehci_wait(qts, 0));
    g_assert_cmphex(qtd_token(qts, 0) & (QTD_HALTED | QTD_XACTERR), ==,
                    QTD_HALTED);
    ehci_stop(qts);
}

static void test_bulk_in_unmatched(void)
{
    QTestState *qts = start(true);

    pool_setup(qts);
    desc(qts, 5, 0, BUF(0), 100, true);

    /* bound to another device */
    epn_enable(qts, 5, EPN_CFG(DEV + 1, 1, 0, EPN_BULK, 512), true);
    qtest_writel(qts, VHUB_EPN(5) + EPN_DESC_STATUS, 1);
    bulk_in_stalls(qts);

    /* the OUT direction of that endpoint number */
    epn_enable(qts, 5, EPN_CFG(DEV, 1, 1, EPN_BULK, 512), true);
    bulk_in_stalls(qts);

    /* halted by the guest */
    epn_enable(qts, 5, EPN_CFG(DEV, 1, 0, EPN_BULK, 512) | EPN_CFG_STALL,
               true);
    qtest_writel(qts, VHUB_EPN(5) + EPN_DESC_STATUS, 1);
    bulk_in_stalls(qts);
    g_assert_cmpint(EPN_RPTR(qtest_readl(qts, VHUB_EPN(5) +
                                         EPN_DESC_STATUS)), ==, 0);

    qtest_quit(qts);
}

static void test_bulk_out(void)
{
    QTestState *qts = start(true);
    uint8_t data[612], got[512];
    uint32_t sts;
    int i;

    for (i = 0; i < sizeof(data); i++) {
        data[i] = i * 3;
    }
    pool_setup(qts);
    epn_enable(qts, 6, EPN_CFG(DEV, 2, 1, EPN_BULK, 512), false);
    g_assert_cmpint(EPN_PROC_STS(qtest_readl(qts, VHUB_EPN(6) +
                                             EPN_DMA_CTRL)), ==, 0);

    /* the OUT arrives before the guest arms a buffer: it waits */
    qtest_memwrite(qts, DATA_ADDR, data, sizeof(data));
    host_bulk(qts, 2, false, sizeof(data));
    g_assert_false(ehci_wait(qts, 0));
    g_assert_cmphex(qtest_readl(qts, VHUB_EP_ACK_ISR), ==, 0);

    qtest_writel(qts, VHUB_EPN(6) + EPN_DESC_BASE, BUF(1));
    qtest_writel(qts, VHUB_EPN(6) + EPN_DESC_STATUS, EPN_SET_TX_SIZE(512));
    g_assert_false(ehci_wait(qts, 0));
    qtest_writel(qts, VHUB_EPN(6) + EPN_DESC_STATUS,
                 EPN_SET_TX_SIZE(512) | 1);
    sts = qtest_readl(qts, VHUB_EPN(6) + EPN_DESC_STATUS);
    g_assert_cmpint(EPN_RPTR(sts), ==, 0);
    g_assert_cmpint(EPN_TX_SIZE(sts), ==, 512);
    g_assert_cmphex(qtest_readl(qts, VHUB_EP_ACK_ISR), ==, 1 << 6);
    qtest_memread(qts, BUF(1), got, 512);
    g_assert_cmpmem(got, 512, data, 512);
    /* 100 bytes are still to come */
    g_assert_false(ehci_wait(qts, 0));

    qtest_writel(qts, VHUB_EP_ACK_ISR, 1 << 6);
    qtest_writel(qts, VHUB_EPN(6) + EPN_DESC_BASE, BUF(2));
    qtest_writel(qts, VHUB_EPN(6) + EPN_DESC_STATUS,
                 EPN_SET_TX_SIZE(512) | 1);
    sts = qtest_readl(qts, VHUB_EPN(6) + EPN_DESC_STATUS);
    g_assert_cmpint(EPN_TX_SIZE(sts), ==, 100);
    qtest_memread(qts, BUF(2), got, 100);
    g_assert_cmpmem(got, 100, data + 512, 100);
    g_assert_true(ehci_wait(qts, 0));
    g_assert_false(qtd_token(qts, 0) & QTD_HALTED);
    ehci_stop(qts);

    qtest_quit(qts);
}

static void test_out_descriptors(void)
{
    QTestState *qts = start(true);
    uint8_t data[543], got[544];
    uint32_t base = VHUB_EPN(2);
    int i;

    pool_setup(qts);
    for (i = 0; i < sizeof(data); i++) {
        data[i] = i * 7;
    }
    /* The X10 CD-ROM driver posts a buffer before enabling descriptor DMA. */
    qtest_writel(qts, base + EPN_CONFIG, EPN_CFG(DEV, 1, 1, EPN_BULK, 0));
    desc(qts, 2, 0, BUF(0), 0, true);
    desc(qts, 2, 1, BUF(1), 0, true);
    qtest_writel(qts, base + EPN_DESC_STATUS, 1);
    qtest_writel(qts, base + EPN_DMA_CTRL, 0);
    qtest_writel(qts, base + EPN_DESC_BASE, RING(2));
    qtest_memwrite(qts, DATA_ADDR, data, sizeof(data));
    qtest_writeb(qts, BUF(1) + 31, 0xff);
    host_bulk(qts, 1, false, sizeof(data));
    g_assert_false(ehci_wait(qts, 0));
    g_assert_cmphex(qtest_readl(qts, VHUB_EP_ACK_ISR), ==, 0);
    qtest_writel(qts, base + EPN_DMA_CTRL, EPN_DMA_DESC_MODE);
    g_assert_cmphex(qtest_readl(qts, RING(2) + 4), ==, DESC1_INTR | 512);
    g_assert_cmphex(qtest_readl(qts, VHUB_EP_ACK_ISR), ==, 1 << 2);
    qtest_writel(qts, VHUB_EP_ACK_ISR, 1 << 2);
    qtest_writel(qts, base + EPN_DESC_STATUS, 2);
    g_assert_true(ehci_wait(qts, 0));
    g_assert_false(qtd_token(qts, 0) & QTD_HALTED);
    g_assert_cmphex(qtest_readl(qts, RING(2) + 12), ==, DESC1_INTR | 31);
    g_assert_cmphex(qtest_readl(qts, VHUB_EP_ACK_ISR), ==, 1 << 2);
    g_assert_cmphex(EPN_RPTR(qtest_readl(qts, base + EPN_DESC_STATUS)), ==, 2);
    qtest_memread(qts, BUF(0), got, 512);
    qtest_memread(qts, BUF(1), got + 512, 32);
    g_assert_cmpmem(got, sizeof(data), data, sizeof(data));
    g_assert_cmphex(got[543], ==, 0xff);
    ehci_stop(qts);
    qtest_quit(qts);
}

static void test_out_stop_drops_buffer(void)
{
    QTestState *qts = start(true);
    uint8_t data[64] = { 1, 2, 3 };

    pool_setup(qts);
    epn_enable(qts, 6, EPN_CFG(DEV, 2, 1, EPN_BULK, 512), false);
    qtest_writel(qts, VHUB_EPN(6) + EPN_DESC_BASE, BUF(1));
    qtest_writel(qts, VHUB_EPN(6) + EPN_DESC_STATUS,
                 EPN_SET_TX_SIZE(512) | 1);
    /* the driver's dequeue in single-stage mode */
    qtest_writel(qts, VHUB_EPN(6) + EPN_DMA_CTRL, 0);
    qtest_writel(qts, VHUB_EPN(6) + EPN_DMA_CTRL, EPN_DMA_SINGLE_STAGE);

    qtest_memwrite(qts, DATA_ADDR, data, sizeof(data));
    host_bulk(qts, 2, false, sizeof(data));
    g_assert_false(ehci_wait(qts, 0));
    g_assert_cmpint(qtest_readb(qts, BUF(1)), ==, 0);

    qtest_quit(qts);
}

static void test_interrupt_in_parks(void)
{
    QTestState *qts = start(true);
    uint8_t data[16] = { 0xa1, 0xb2 }, got[16];

    pool_setup(qts);
    epn_enable(qts, 7, EPN_CFG(DEV, 3, 0, EPN_INT, 16), true);
    host_bulk(qts, 3, true, 16);
    g_assert_false(ehci_wait(qts, 0));

    /* the port goes away under the parked packet, then comes back */
    qtest_writel(qts, VHUB_DEV(DEV), 0);
    g_assert_false(ehci_wait(qts, 0));
    dev_up(qts, DEV_EN_EP0_IRQS);
    qtest_memwrite(qts, BUF(0), data, sizeof(data));
    desc(qts, 7, 0, BUF(0), sizeof(data), true);
    qtest_writel(qts, VHUB_EPN(7) + EPN_DESC_STATUS, 1);
    g_assert_true(ehci_wait(qts, 0));
    g_assert_false(qtd_token(qts, 0) & QTD_HALTED);
    qtest_memread(qts, DATA_ADDR, got, sizeof(got));
    g_assert_cmpmem(got, sizeof(got), data, sizeof(data));
    ehci_stop(qts);

    qtest_quit(qts);
}

static void test_descriptor_wrap(void)
{
    QTestState *qts = start(true);
    int last;

    pool_setup(qts);
    for (last = 31; last <= 255; last += 224) {
        uint32_t base = VHUB_EPN(1);

        qtest_writel(qts, VHUB_CTRL, CTRL_UPSTREAM_CONNECT |
                     (last == 255 ? CTRL_LONG_DESC : 0));
        epn_enable(qts, 1, EPN_CFG(DEV, 2, 0, EPN_INT, 6), true);
        qtest_writel(qts, base + EPN_DMA_CTRL, 0);
        qtest_writel(qts, base + EPN_DESC_STATUS, last << 8 | last);
        qtest_writel(qts, base + EPN_DMA_CTRL, EPN_DMA_DESC_MODE);
        desc(qts, 1, last, BUF(0), 6, true);
        qtest_writeb(qts, BUF(0), last);
        /* X10 firmware leaves nonzero bits above its five-bit index. */
        qtest_writel(qts, base + EPN_DESC_STATUS, last == 31 ? 0xa0 : 0);
        host_bulk(qts, 2, true, 6);
        g_assert_true(ehci_wait(qts, 0));
        g_assert_false(qtd_token(qts, 0) & QTD_HALTED);
        g_assert_cmphex(qtest_readb(qts, DATA_ADDR), ==, last);
        g_assert_cmphex(qtest_readl(qts, base + EPN_DESC_STATUS), ==, 0);
        ehci_stop(qts);
    }
    qtest_quit(qts);
}

static void test_disable_stalls_parked(void)
{
    QTestState *qts = start(true);

    pool_setup(qts);
    epn_enable(qts, 5, EPN_CFG(DEV, 1, 0, EPN_BULK, 512), true);
    host_bulk(qts, 1, true, DATA_MAX);
    g_assert_false(ehci_wait(qts, 0));
    qtest_writel(qts, VHUB_EPN(5) + EPN_CONFIG,
                 EPN_CFG(DEV, 1, 0, EPN_BULK, 512) | EPN_CFG_STALL);
    g_assert_true(ehci_wait(qts, 0));
    g_assert_cmphex(qtd_token(qts, 0) & (QTD_HALTED | QTD_XACTERR), ==,
                    QTD_HALTED);
    ehci_stop(qts);

    host_bulk(qts, 1, true, DATA_MAX);
    g_assert_true(ehci_wait(qts, 0));
    g_assert_true(qtd_token(qts, 0) & QTD_HALTED);
    ehci_stop(qts);

    /* the guest drops the endpoint under a parked packet */
    epn_enable(qts, 5, EPN_CFG(DEV, 1, 0, EPN_BULK, 512), true);
    host_bulk(qts, 1, true, DATA_MAX);
    g_assert_false(ehci_wait(qts, 0));
    qtest_writel(qts, VHUB_EPN(5) + EPN_CONFIG, 0);
    g_assert_true(ehci_wait(qts, 0));
    g_assert_cmphex(qtd_token(qts, 0) & (QTD_HALTED | QTD_XACTERR), ==,
                    QTD_HALTED | QTD_XACTERR);
    ehci_stop(qts);

    qtest_quit(qts);
}

static void test_iso_refused(void)
{
    QTestState *qts = start(true);

    pool_setup(qts);
    epn_enable(qts, 5, EPN_CFG(DEV, 1, 0, 3, 512), true);
    desc(qts, 5, 0, BUF(0), 100, true);
    qtest_writel(qts, VHUB_EPN(5) + EPN_DESC_STATUS, 1);
    bulk_in_stalls(qts);

    qtest_quit(qts);
}

static void test_hub_unplug(void)
{
    QTestState *qts;
    QDict *resp;

    qts = qtest_init("-machine ast2600-evb -device aspeed.vhub-hub,id=vh,"
                     "vhub=/machine/soc/vhub,bus=usb-bus.0");
    qtest_irq_intercept_in(qts, ORGATE);
    pool_setup(qts);
    epn_enable(qts, 5, EPN_CFG(DEV, 1, 0, EPN_BULK, 512), true);
    host_bulk(qts, 1, true, DATA_MAX);
    g_assert_false(ehci_wait(qts, 0));

    resp = qtest_qmp(qts, "{'execute': 'device_del',"
                     " 'arguments': {'id': 'vh'}}");
    g_assert(qdict_haskey(resp, "return"));
    qobject_unref(resp);
    g_assert_false(port_connected(qts));

    /* the guest goes on driving a controller with no hub behind it */
    desc(qts, 5, 0, BUF(0), 100, true);
    qtest_writel(qts, VHUB_EPN(5) + EPN_DESC_STATUS, 1);
    qtest_writel(qts, VHUB_DEV(DEV), 0);
    qtest_writel(qts, VHUB_CTRL, 0);
    qtest_writel(qts, VHUB_CTRL, CTRL_UPSTREAM_CONNECT);
    g_assert_false(port_connected(qts));
    g_assert_cmphex(qtest_readl(qts, VHUB_EP_ACK_ISR), ==, 0);
    ehci_stop(qts);

    qtest_quit(qts);
}

static void wait_migration(QTestState *qts)
{
    QDict *resp, *ret;
    const char *status;
    int i;

    for (i = 0; i < 1000; i++) {
        resp = qtest_qmp(qts, "{'execute': 'query-migrate'}");
        ret = qdict_get_qdict(resp, "return");
        status = qdict_haskey(ret, "status") ?
                 qdict_get_str(ret, "status") : "none";
        if (!strcmp(status, "completed")) {
            qobject_unref(resp);
            return;
        }
        g_assert_cmpstr(status, !=, "failed");
        qobject_unref(resp);
        g_usleep(10 * 1000);
    }
    g_assert_not_reached();
}

static void test_migration(void)
{
    g_autofree char *dir = g_dir_make_tmp("vhub-XXXXXX", NULL);
    g_autofree char *file = g_strdup_printf("%s/state", dir);
    g_autofree char *uri = g_strdup_printf("file:%s", file);
    const char *dev = " -device aspeed.vhub-hub,vhub=/machine/soc/vhub,"
                      "bus=usb-bus.0";
    QTestState *src, *dst;

    src = qtest_initf("-machine ast2600-evb%s", dev);
    qtest_writel(src, VHUB_EPN(20) + EPN_CONFIG,
                 EPN_CFG(6, 15, 1, EPN_BULK, 512));
    qtest_writel(src, VHUB_EPN(20) + EPN_DESC_BASE, 0x4560);
    qtest_writel(src, VHUB_DEV(6), DEV_EN_ENABLE_PORT | DEV_EN_EP0_IRQS);
    qtest_writel(src, VHUB_CONF, 0x21);
    qtest_qmp_assert_success(src, "{'execute': 'stop'}");
    qtest_qmp_assert_success(src, "{'execute': 'migrate', 'arguments':"
                             " {'uri': %s}}", uri);
    wait_migration(src);
    qtest_quit(src);

    dst = qtest_initf("-machine ast2600-evb%s -incoming defer", dev);
    qtest_qmp_assert_success(dst, "{'execute': 'migrate-incoming',"
                             " 'arguments': {'uri': %s}}", uri);
    wait_migration(dst);
    g_assert_cmphex(qtest_readl(dst, VHUB_EPN(20) + EPN_CONFIG), ==,
                    EPN_CFG(6, 15, 1, EPN_BULK, 512));
    g_assert_cmphex(qtest_readl(dst, VHUB_EPN(20) + EPN_DESC_BASE), ==,
                    0x4560);
    g_assert_cmphex(qtest_readl(dst, VHUB_DEV(6)), ==,
                    DEV_EN_ENABLE_PORT | DEV_EN_EP0_IRQS);
    g_assert_cmphex(qtest_readl(dst, VHUB_CONF), ==, 0x21);
    qtest_quit(dst);

    unlink(file);
    rmdir(dir);
}

static void test_registers(void)
{
    QTestState *qts = start(false);

    /* last pool endpoint and last device of the AST2600 */
    qtest_writel(qts, VHUB_EPN(20) + EPN_DESC_BASE, 0x1234);
    g_assert_cmphex(qtest_readl(qts, VHUB_EPN(20) + EPN_DESC_BASE), ==,
                    0x1234);
    qtest_writel(qts, VHUB_DEV(6) + DEV_EP0_DATA, 0x5678);
    g_assert_cmphex(qtest_readl(qts, VHUB_DEV(6) + DEV_EP0_DATA), ==, 0x5678);
    /* past them nothing is stored */
    qtest_writel(qts, VHUB_EPN(21) + EPN_DESC_BASE, 0x1234);
    g_assert_cmphex(qtest_readl(qts, VHUB_EPN(21) + EPN_DESC_BASE), ==, 0);
    qtest_writel(qts, VHUB_DEV(7) + DEV_EP0_DATA, 0x5678);
    g_assert_cmphex(qtest_readl(qts, VHUB_DEV(7) + DEV_EP0_DATA), ==, 0);

    /* SETUP buffers belong to the hardware */
    qtest_writel(qts, VHUB_SETUP(3), 0xffffffff);
    g_assert_cmphex(qtest_readl(qts, VHUB_SETUP(3)), ==, 0);

    /* the soft reset clears the pool and the devices it names, only */
    qtest_writel(qts, VHUB_EPN(0) + EPN_CONFIG,
                 EPN_CFG(0, 1, 0, EPN_BULK, 64));
    qtest_writel(qts, VHUB_DEV(0), DEV_EN_EP0_IRQS);
    qtest_writel(qts, VHUB_DEV(1), DEV_EN_EP0_IRQS);
    qtest_writel(qts, VHUB_CONF, 0x12);
    qtest_writel(qts, VHUB_SW_RESET, 1 << 9 | 1 << 1);
    qtest_writel(qts, VHUB_SW_RESET, 0);
    g_assert_cmphex(qtest_readl(qts, VHUB_EPN(0) + EPN_CONFIG), ==, 0);
    g_assert_cmphex(qtest_readl(qts, VHUB_DEV(0)), ==, 0);
    g_assert_cmphex(qtest_readl(qts, VHUB_DEV(1)), ==, DEV_EN_EP0_IRQS);
    g_assert_cmphex(qtest_readl(qts, VHUB_CONF), ==, 0x12);

    qtest_quit(qts);
}

static void test_ast2400_hid(void)
{
    const uint8_t get_dev[8] = { 0x80, 6, 0, 1, 0, 0, 18, 0 };
    const uint8_t reply[18] = { 18, 1, 0, 2, 0, 0, 0, 8, 1, 2, 3, 4,
                                5, 6, 7, 8, 9, 1 };
    uint8_t in[DATA_MAX];
    QTestState *qts = qtest_init("-machine supermicrox11-bmc -m 128M "
                                 "-device aspeed.vhub-hub,"
                                 "vhub=/machine/soc/vhub,bus=usb-bus.0");
    int e = DEV + 1;
    int off, n;

    qtest_irq_intercept_in(qts, ORGATE);
    dram = 0x40000000;
    hub_up(qts);
    g_assert_cmphex(qtest_readl(qts, VHUB_DEV(DEV) + DEV_EP0_DATA), ==,
                    EP0_BUF(e) - dram);
    dev_up(qts, DEV_EN_EP0_IRQS | (ISR_EP0_IN_NAK | ISR_EP0_OUT_NAK) << 2);
    host_control_in(qts, 0, get_dev);
    guest_take_setup(qts, e, get_dev);
    g_assert_true(vhub_irq(qts));
    guest_ack(qts, e, ISR_EP0_IN_NAK);
    /* Queue the next eight bytes before clearing the previous completion. */
    for (off = 0; off < sizeof(reply); off += n) {
        n = MIN(8, sizeof(reply) - off);
        qtest_memwrite(qts, EP0_BUF(e), reply + off, n);
        qtest_writel(qts, ep0_ctrl(e), EP0_TX_LEN(n) | EP0_TX_RDY);
        if (off) {
            guest_ack(qts, e, ISR_EP0_IN_ACK);
        }
    }
    guest_ack(qts, e, ISR_EP0_IN_ACK);
    guest_ack(qts, e, ISR_EP0_OUT_NAK);
    qtest_writel(qts, ep0_ctrl(e), EP0_RX_RDY);
    guest_ack(qts, e, ISR_EP0_OUT_ACK);
    g_assert_cmpint(host_finish_in(qts, in), ==, sizeof(reply));
    g_assert_cmpmem(in, sizeof(reply), reply, sizeof(reply));
    qtest_quit(qts);
    dram = 0x80000000;
}

static void test_ast2500(void)
{
    const uint8_t get_dev[8] = { 0x80, 6, 0, 1, 0, 0, 18, 0 };
    uint8_t reply[18] = { 18, 1, 0, 2 }, in[DATA_MAX];
    QTestState *qts;

    qts = qtest_init("-machine ast2500-evb -device aspeed.vhub-hub,"
                     "vhub=/machine/soc/vhub,bus=usb-bus.0");
    qtest_irq_intercept_in(qts, ORGATE);

    /* five devices and fifteen pool endpoints */
    qtest_writel(qts, VHUB_EPN(14) + EPN_DESC_BASE, 0x1234);
    g_assert_cmphex(qtest_readl(qts, VHUB_EPN(14) + EPN_DESC_BASE), ==,
                    0x1234);
    qtest_writel(qts, VHUB_EPN(15) + EPN_DESC_BASE, 0x1234);
    g_assert_cmphex(qtest_readl(qts, VHUB_EPN(15) + EPN_DESC_BASE), ==, 0);
    qtest_writel(qts, VHUB_DEV(4) + DEV_EP0_DATA, 0x5678);
    g_assert_cmphex(qtest_readl(qts, VHUB_DEV(4) + DEV_EP0_DATA), ==, 0x5678);
    qtest_writel(qts, VHUB_DEV(5) + DEV_EP0_DATA, 0x5678);
    g_assert_cmphex(qtest_readl(qts, VHUB_DEV(5) + DEV_EP0_DATA), ==, 0);

    /* the hub on EHCI1, sharing its interrupt line */
    g_assert_false(port_connected(qts));
    guest_init(qts);
    g_assert_true(port_connected(qts));
    g_assert_false(vhub_irq(qts));
    port_reset(qts);
    g_assert_true(vhub_irq(qts));
    qtest_writel(qts, VHUB_ISR, ISR_BUS_RESET);
    g_assert_false(vhub_irq(qts));
    g_assert_cmpint(control_in(qts, 0, 0, get_dev, reply, 18, in), ==, 18);
    g_assert_cmpmem(in, 18, reply, 18);

    qtest_quit(qts);
}

int main(int argc, char **argv)
{
    g_test_init(&argc, &argv, NULL);

    if (!qtest_has_machine("ast2600-evb")) {
        g_test_skip("ast2600-evb not available");
        return g_test_run();
    }

    qtest_add_func("/aspeed-vhub/registers", test_registers);
    qtest_add_func("/aspeed-vhub/pullup", test_pullup);
    qtest_add_func("/aspeed-vhub/pullup-without-hub", test_pullup_without_hub);
    qtest_add_func("/aspeed-vhub/bus-reset", test_bus_reset);
    qtest_add_func("/aspeed-vhub/hub-descriptor", test_hub_descriptor);
    qtest_add_func("/aspeed-vhub/control-in-status-stage",
                   test_control_in_status_stage);
    qtest_add_func("/aspeed-vhub/set-address", test_set_address);
    qtest_add_func("/aspeed-vhub/hub-stall", test_hub_stall);
    qtest_add_func("/aspeed-vhub/hub-status-change", test_hub_status_change);
    qtest_add_func("/aspeed-vhub/port-enable", test_port_enable);
    qtest_add_func("/aspeed-vhub/bus-reset-drops-devices",
                   test_bus_reset_drops_devices);
    qtest_add_func("/aspeed-vhub/ep0-out", test_ep0_out);
    qtest_add_func("/aspeed-vhub/bulk-in", test_bulk_in);
    qtest_add_func("/aspeed-vhub/bulk-in-drop", test_bulk_in_drop);
    qtest_add_func("/aspeed-vhub/bulk-in-unmatched", test_bulk_in_unmatched);
    qtest_add_func("/aspeed-vhub/out-descriptors", test_out_descriptors);
    qtest_add_func("/aspeed-vhub/bulk-out", test_bulk_out);
    qtest_add_func("/aspeed-vhub/out-stop-drops-buffer",
                   test_out_stop_drops_buffer);
    qtest_add_func("/aspeed-vhub/descriptor-wrap", test_descriptor_wrap);
    qtest_add_func("/aspeed-vhub/interrupt-in-parks", test_interrupt_in_parks);
    qtest_add_func("/aspeed-vhub/disable-stalls-parked",
                   test_disable_stalls_parked);
    qtest_add_func("/aspeed-vhub/iso-refused", test_iso_refused);
    qtest_add_func("/aspeed-vhub/hub-unplug", test_hub_unplug);
    qtest_add_func("/aspeed-vhub/migration", test_migration);
    if (qtest_has_machine("supermicrox11-bmc")) {
        qtest_add_func("/aspeed-vhub/ast2400-hid", test_ast2400_hid);
    }
    if (qtest_has_machine("ast2500-evb")) {
        qtest_add_func("/aspeed-vhub/ast2500", test_ast2500);
    }

    return g_test_run();
}
