/*
 * QTest testcase for usb-net at high speed on an EHCI without companion
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#include "qemu/osdep.h"
#include <sys/socket.h>
#include "qobject/qdict.h"
#include "libqtest.h"
#include "hw/usb/ehci-regs.h"

/* AST2600 EHCI1: platform-ehci, no companion controller */
#define EHCI1_OPREGS            (0x1E6A1000 + 0x20)
#define EHCI1_PORTSC0           (EHCI1_OPREGS + 0x44)
#define EHCI1_BUS               "usb-bus.0"

#define DRAM                    0x80000000
#define QH_ADDR                 (DRAM + 0x1000)
#define SETUP_ADDR              (DRAM + 0x1100)
#define TD_ADDR(n)              (DRAM + 0x1200 + (n) * 0x20)
#define DATA_ADDR               (DRAM + 0x2000)
#define DATA_MAX                2048

#define NLPTR_T                 1
#define NLPTR_QH                (1 << 1)
#define QH_EPCHAR_H             (1 << 15)
#define QH_EPCHAR_DTC           (1 << 14)
#define QH_EPCHAR_EPS_HIGH      (2 << 12)
#define QH_EPCHAR(ep, mps)      (((mps) << 16) | ((ep) << 8) | \
                                 QH_EPCHAR_H | QH_EPCHAR_DTC | \
                                 QH_EPCHAR_EPS_HIGH)
#define QTD_PID_OUT             (0 << 8)
#define QTD_PID_IN              (1 << 8)
#define QTD_PID_SETUP           (2 << 8)
#define QTD_ACTIVE              (1 << 7)
#define QTD_HALTED              (1 << 6)
#define QTD_CERR3               (3 << 10)
#define QTD_TOGGLE              (1u << 31)
#define QTD_BYTES(t)            (((t) >> 16) & 0x7fff)

#define USB_DT_CONFIG           2
#define USB_DT_OTHER_SPEED      7
#define USB_DT_ENDPOINT         5
#define DESC_LEN                255

/* Bulk frame sizes: a multiple of 64 but not of 512, and of 512 */
#define FRAME_SHORT             576
#define FRAME_FULL              1024

static QTestState *start(void)
{
    return qtest_init("-machine ast2600-evb");
}

static QDict *add_usb_net(QTestState *qts, int usb_version)
{
    return qtest_qmp(qts, "{'execute': 'device_add', 'arguments': {"
                     " 'driver': 'usb-net', 'bus': '" EHCI1_BUS "',"
                     " 'usb_version': %d}}", usb_version);
}

static const char *error_desc(QDict *resp)
{
    QDict *err = qdict_get_qdict(resp, "error");

    g_assert(err);
    return qdict_get_str(err, "desc");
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

/*
 * Run the qTD chain starting at TD_ADDR(0) on one QH in the async schedule
 * until qTD @last retires.  Returns false if it is still active.
 */
static bool run_async(QTestState *qts, uint32_t epchar, int last)
{
    bool done = false;
    int i;

    qtest_writel(qts, QH_ADDR + 0x00, QH_ADDR | NLPTR_QH);
    qtest_writel(qts, QH_ADDR + 0x04, epchar);
    qtest_writel(qts, QH_ADDR + 0x08, 1u << 30);
    qtest_writel(qts, QH_ADDR + 0x0c, 0);
    qtest_writel(qts, QH_ADDR + 0x10, TD_ADDR(0));
    qtest_writel(qts, QH_ADDR + 0x14, NLPTR_T);
    qtest_writel(qts, QH_ADDR + 0x18, 0);

    qtest_writel(qts, EHCI1_OPREGS + ASYNCLISTADDR, QH_ADDR);
    qtest_writel(qts, EHCI1_OPREGS + USBCMD, USBCMD_RUNSTOP | USBCMD_ASE);
    for (i = 0; i < 100 && !done; i++) {
        qtest_clock_step(qts, 1000 * 1000);
        done = !(qtd_token(qts, last) & QTD_ACTIVE);
    }
    qtest_writel(qts, EHCI1_OPREGS + USBCMD, 0);
    qtest_clock_step(qts, 1000 * 1000);
    return done;
}

/* A control request to address 0; returns the IN data length. */
static int control(QTestState *qts, const uint8_t req[8], uint8_t *in)
{
    uint16_t len = req[6] | req[7] << 8;
    uint32_t token;
    int n = 0;

    qtest_memwrite(qts, SETUP_ADDR, req, 8);
    qtd(qts, n++, false, QTD_PID_SETUP, 8, SETUP_ADDR);
    if (len) {
        qtd(qts, n++, false, QTD_TOGGLE | QTD_PID_IN, len, DATA_ADDR);
    }
    qtd(qts, n, true, QTD_TOGGLE | (len ? QTD_PID_OUT : QTD_PID_IN), 0, 0);
    g_assert_true(run_async(qts, QH_EPCHAR(0, 64), n));
    g_assert_false(qtd_token(qts, n) & QTD_HALTED);
    if (!len) {
        return 0;
    }
    token = qtd_token(qts, 1);
    g_assert_false(token & QTD_HALTED);
    len -= QTD_BYTES(token);
    qtest_memread(qts, DATA_ADDR, in, len);
    return len;
}

static int get_descriptor(QTestState *qts, uint8_t type, uint8_t *out)
{
    const uint8_t req[8] = { 0x80, 6, 0, type, 0, 0, DESC_LEN, 0 };

    return control(qts, req, out);
}

/* Checks the status and bulk endpoints of the first configuration. */
static void check_endpoints(const uint8_t *d, int len, uint8_t type,
                            uint16_t bulk_mps, uint8_t int_interval)
{
    int off, bulk = 0, intr = 0;

    g_assert_cmpint(len, >=, 9);
    g_assert_cmpint(d[1], ==, type);
    g_assert_cmpint(d[2] | d[3] << 8, ==, len);
    for (off = 0; off + 1 < len && d[off] >= 2; off += d[off]) {
        if (d[off + 1] != USB_DT_ENDPOINT) {
            continue;
        }
        g_assert_cmpint(off + 7, <=, len);
        if ((d[off + 3] & 3) == 2) {
            g_assert_cmpint(d[off + 4] | d[off + 5] << 8, ==, bulk_mps);
            bulk++;
        } else if ((d[off + 3] & 3) == 3) {
            g_assert_cmpint(d[off + 6], ==, int_interval);
            intr++;
        }
    }
    g_assert_cmpint(bulk, ==, 2);
    g_assert_cmpint(intr, ==, 1);
}

static void test_high_speed_attach(void)
{
    QTestState *qts = start();
    QDict *resp;
    g_autofree char *info = NULL;

    g_assert_false(port_connected(qts));
    resp = add_usb_net(qts, 2);
    g_assert(qdict_haskey(resp, "return"));
    qobject_unref(resp);

    g_assert_true(port_connected(qts));
    info = qtest_hmp(qts, "info usb");
    g_assert(strstr(info, "Speed 480 Mb/s"));
    g_assert(strstr(info, "QEMU USB Network Interface"));

    qtest_quit(qts);
}

static void test_high_speed_descriptors(void)
{
    QTestState *qts = start();
    QDict *resp;
    uint8_t d[DESC_LEN];
    int len;

    resp = add_usb_net(qts, 2);
    g_assert(qdict_haskey(resp, "return"));
    qobject_unref(resp);
    port_reset(qts);

    len = get_descriptor(qts, USB_DT_CONFIG, d);
    check_endpoints(d, len, USB_DT_CONFIG, 512, 9);

    len = get_descriptor(qts, USB_DT_OTHER_SPEED, d);
    check_endpoints(d, len, USB_DT_OTHER_SPEED, 64, 32);

    qtest_quit(qts);
}

static void bulk_out(QTestState *qts, const uint8_t *buf, uint32_t len)
{
    qtest_memwrite(qts, DATA_ADDR, buf, len);
    qtd(qts, 0, true, QTD_PID_OUT, len, DATA_ADDR);
    g_assert_true(run_async(qts, QH_EPCHAR(2, 512), 0));
    g_assert_false(qtd_token(qts, 0) & QTD_HALTED);
}

/* Returns the IN length, or -1 if the device NAKed throughout. */
static int bulk_in(QTestState *qts, uint8_t *buf)
{
    uint32_t token;
    int len;

    qtd(qts, 0, true, QTD_PID_IN, DATA_MAX, DATA_ADDR);
    if (!run_async(qts, QH_EPCHAR(2, 512), 0)) {
        return -1;
    }
    token = qtd_token(qts, 0);
    g_assert_false(token & QTD_HALTED);
    len = DATA_MAX - QTD_BYTES(token);
    qtest_memread(qts, DATA_ADDR, buf, len);
    return len;
}

static void sock_send(int fd, const uint8_t *buf, uint32_t len)
{
    uint32_t be = htonl(len);

    g_assert_cmpint(send(fd, &be, 4, 0), ==, 4);
    g_assert_cmpint(send(fd, buf, len, 0), ==, len);
}

static int sock_recv(int fd, uint8_t *buf)
{
    uint32_t be;
    ssize_t n = recv(fd, &be, 4, MSG_DONTWAIT);

    if (n < 0 && errno == EAGAIN) {
        return -1;
    }
    g_assert_cmpint(n, ==, 4);
    g_assert_cmpint(ntohl(be), <=, DATA_MAX);
    g_assert_cmpint(recv(fd, buf, ntohl(be), MSG_WAITALL), ==, ntohl(be));
    return ntohl(be);
}

/*
 * End of frame on the bulk pipes is a short packet, so it must be judged
 * against the 512-byte high speed packet size, not 64.
 */
static void test_high_speed_bulk_framing(void)
{
    const uint8_t set_config[8] = { 0x00, 9, 1, 0, 0, 0, 0, 0 };
    const uint8_t set_alt[8] = { 0x01, 11, 1, 0, 1, 0, 0, 0 };
    uint8_t frame[FRAME_FULL], got[DATA_MAX];
    QTestState *qts;
    QDict *resp;
    int sv[2], i;

    g_assert_cmpint(socketpair(PF_UNIX, SOCK_STREAM, 0, sv), ==, 0);
    qts = qtest_initf("-machine ast2600-evb -netdev socket,fd=%d,id=n0",
                      sv[1]);
    close(sv[1]);
    resp = qtest_qmp(qts, "{'execute': 'device_add', 'arguments': {"
                     " 'driver': 'usb-net', 'bus': '" EHCI1_BUS "',"
                     " 'netdev': 'n0', 'usb_version': 2}}");
    g_assert(qdict_haskey(resp, "return"));
    qobject_unref(resp);
    port_reset(qts);
    control(qts, set_config, NULL);
    control(qts, set_alt, NULL);

    for (i = 0; i < sizeof(frame); i++) {
        frame[i] = i * 7;
    }

    /* Guest to host */
    bulk_out(qts, frame, FRAME_SHORT);
    g_assert_cmpint(sock_recv(sv[0], got), ==, FRAME_SHORT);
    g_assert_cmpmem(got, FRAME_SHORT, frame, FRAME_SHORT);

    bulk_out(qts, frame, FRAME_FULL);
    g_assert_cmpint(sock_recv(sv[0], got), ==, -1);
    bulk_out(qts, frame, 0);
    g_assert_cmpint(sock_recv(sv[0], got), ==, FRAME_FULL);
    g_assert_cmpmem(got, FRAME_FULL, frame, FRAME_FULL);

    /* Host to guest */
    sock_send(sv[0], frame, FRAME_SHORT);
    sock_send(sv[0], frame + 1, FRAME_SHORT);
    g_assert_cmpint(bulk_in(qts, got), ==, FRAME_SHORT);
    g_assert_cmpmem(got, FRAME_SHORT, frame, FRAME_SHORT);
    g_assert_cmpint(bulk_in(qts, got), ==, FRAME_SHORT);
    g_assert_cmpmem(got, FRAME_SHORT, frame + 1, FRAME_SHORT);

    sock_send(sv[0], frame, FRAME_FULL);
    g_assert_cmpint(bulk_in(qts, got), ==, FRAME_FULL);
    g_assert_cmpint(bulk_in(qts, got), ==, 0);
    g_assert_cmpint(bulk_in(qts, got), ==, -1);

    qtest_quit(qts);
    close(sv[0]);
}

static void test_default_full_speed_refused(void)
{
    QTestState *qts = start();
    QDict *resp;
    g_autofree char *info = NULL;

    resp = qtest_qmp(qts, "{'execute': 'device_add', 'arguments': {"
                     " 'driver': 'usb-net', 'bus': '" EHCI1_BUS "'}}");
    g_assert(strstr(error_desc(resp), "speed mismatch"));
    g_assert(strstr(error_desc(resp), "(full speed)"));
    qobject_unref(resp);

    g_assert_false(port_connected(qts));
    info = qtest_hmp(qts, "info usb");
    g_assert_null(strstr(info, "QEMU USB Network Interface"));

    qtest_quit(qts);
}

static void test_bad_usb_version(void)
{
    QTestState *qts = start();
    QDict *resp;

    resp = add_usb_net(qts, 3);
    g_assert(strstr(error_desc(resp), "Invalid usb version 3"));
    qobject_unref(resp);
    g_assert_false(port_connected(qts));

    qtest_quit(qts);
}

int main(int argc, char **argv)
{
    g_test_init(&argc, &argv, NULL);

    if (!qtest_has_machine("ast2600-evb") || !qtest_has_device("usb-net")) {
        g_test_skip("ast2600-evb or usb-net not available");
        return g_test_run();
    }

    qtest_add_func("/usb-net/ehci/high-speed-attach", test_high_speed_attach);
    qtest_add_func("/usb-net/ehci/high-speed-descriptors",
                   test_high_speed_descriptors);
    qtest_add_func("/usb-net/ehci/high-speed-bulk-framing",
                   test_high_speed_bulk_framing);
    qtest_add_func("/usb-net/ehci/default-full-speed-refused",
                   test_default_full_speed_refused);
    qtest_add_func("/usb-net/ehci/bad-usb-version", test_bad_usb_version);

    return g_test_run();
}
