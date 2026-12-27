/*
 * QTest testcase for usb-export-hc and usb-redir-export
 *
 * Instance A exports a device over a unix socket.  The other end is
 * either the test itself, speaking usbredir by hand, or instance B, a
 * stock usb-redir device on EHCI1 that the test drives as the host.
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#include "qemu/osdep.h"
#include <poll.h>
#include <sys/socket.h>
#include <sys/un.h>
#include "qemu/bswap.h"
#include "qobject/qdict.h"
#include "libqtest.h"
#include "libqos/ehci-mini.h"

/* usbredir 0.7 packet types and capabilities */
enum {
    T_HELLO = 0, T_CONNECT = 1, T_DISCONNECT = 2, T_RESET = 3,
    T_IFACE_INFO = 4, T_EP_INFO = 5, T_SET_CONFIG = 6, T_CONFIG_STATUS = 8,
    T_SET_ALT = 9, T_ALT_STATUS = 11, T_START_INT = 15, T_INT_STATUS = 17,
    T_CANCEL = 21, T_CONTROL = 100, T_BULK = 101, T_INTERRUPT = 103,
};
#define CAP_CONNECT_VERSION     (1 << 1)
#define CAP_EP_INFO_MPS         (1 << 4)
#define CAP_BULK_LEN32          (1 << 6)
#define ST_SUCCESS              0
#define ST_CANCELLED            1
#define ST_INVAL                2
#define ST_IOERROR              3
#define ST_STALL                4
#define HDR_LEN                 12
#define EP_INFO_LEN             160
#define EP_TYPE_INVALID         255
#define EP_TYPE_BULK            2
#define EP_TYPE_INT             3
#define EP2I(ep)                ((((ep) & 0x80) >> 3) | ((ep) & 0x0f))

#define NET_VID                 0x0525
#define NET_PID                 0xa4a2
#define FRAME_LEN               300
#define TRANSFER_MAX            (1024 * 1024)
#define WAIT_US                 (10 * G_USEC_PER_SEC)
#define QUIET_US                (G_USEC_PER_SEC / 2)

#define UDC                     0x1E6A2000
#define UDC_FUNC_CTRL           (UDC + 0x00)
#define UDC_ISR                 (UDC + 0x0c)
#define UDC_EP0_CTRL            (UDC + 0x30)
#define UDC_EP0_DATA_BUFF       (UDC + 0x34)
#define UDC_SETUP0              (UDC + 0x80)
#define UDC_SETUP1              (UDC + 0x84)
#define ISR_SETUP               (1 << 0)
#define ISR_BUS_RESET           (1 << 6)
#define UDC_EP0_STALL           (1 << 0)
#define EP0_TX_RDY              (1 << 1)
#define EP0_RX_RDY              (1 << 2)
#define EP0_TX_LEN(n)           ((n) << 8)
#define GADGET_BUF              0x80020000

#define EHCI1                   0x1E6A1000
#define EHCI_MEM                0x80010000

typedef struct Pkt {
    uint32_t type;
    uint32_t len;
    uint32_t id;
    uint8_t data[TRANSFER_MAX + 64];
} Pkt;

typedef struct Ctx {
    QTestState *a;
    QTestState *b;
    char *dir;
    char *sock;
    int net[2];
    int peer;
    /* The exported port, and its bulk packet size; "1" and 512 if unset */
    const char *port;
    uint16_t mps;
    /* A second channel on port 1.3, at sock2 */
    bool second;
    char *sock2;
    EhciMini ehci;
    /* A's gadget driver, when A exports the UDC gadget */
    bool gadget;
    const uint8_t *dev_desc;
    const uint8_t *cfg_desc;
    int cfg_len;
    uint8_t last_setup[8];
    int setups;
    int dev_desc_reqs;
    /* Device descriptor requests the gadget stalls before it answers */
    int stall_dev_desc;
    /* A's vhub guest driver, when A exports a port of the virtual hub */
    int vport;
    uint16_t vport_status;
    uint16_t vport_change;
    int venable_in;
} Ctx;

static Pkt pkt;

/*
 * The host controller alone
 */

static void test_hc_attach(void)
{
    QTestState *qts = qtest_init("-machine ast2600-evb "
                                 "-device usb-export-hc,id=ux "
                                 "-device usb-net,bus=ux.0,port=1,"
                                 "usb_version=2");
    g_autofree char *info = qtest_hmp(qts, "info usb");
    g_autofree char *after = NULL;
    QDict *r;

    g_assert(strstr(info, "Port 1, Speed 480 Mb/s, "
                    "Product QEMU USB Network Interface"));
    r = qtest_qmp(qts, "{'execute': 'device_add', 'arguments': {"
                  " 'driver': 'usb-kbd', 'bus': 'ux.0', 'port': '2'}}");
    g_assert(strstr(qdict_get_str(qdict_get_qdict(r, "error"), "desc"),
                    "usb port 2 (bus ux.0) not found"));
    qobject_unref(r);
    qtest_system_reset(qts);
    after = qtest_hmp(qts, "info usb");
    g_assert_cmpstr(after, ==, info);
    qtest_quit(qts);
}

static void test_hc_not_on_machine(void)
{
    QTestState *qts = qtest_init("-machine none");
    QDict *r;

    r = qtest_qmp(qts, "{'execute': 'device_add', 'arguments': {"
                  " 'driver': 'usb-export-hc'}}");
    g_assert(qdict_haskey(r, "error"));
    qobject_unref(r);
    qtest_quit(qts);
}

/*
 * Instance A
 */

static void start_a(Ctx *c, const char *dev)
{
    c->dir = g_dir_make_tmp("usbexp-XXXXXX", NULL);
    g_autofree char *second = NULL;

    c->sock = g_strdup_printf("%s/x.sock", c->dir);
    c->sock2 = g_strdup_printf("%s/y.sock", c->dir);
    second = g_strdup_printf("-chardev socket,id=y,path=%s,server=on,wait=off "
                             "-device usb-redir-export,hc=ux,port=1.3,"
                             "chardev=y", c->sock2);
    g_assert_cmpint(socketpair(PF_UNIX, SOCK_STREAM, 0, c->net), ==, 0);
    c->a = qtest_initf("-machine ast2600-evb -netdev socket,fd=%d,id=n0 "
                       "-device usb-export-hc,id=ux %s "
                       "-chardev socket,id=x,path=%s,server=on,wait=off "
                       "-device usb-redir-export,hc=ux,port=%s,chardev=x %s",
                       c->net[1], dev, c->sock, c->port ? c->port : "1",
                       c->second ? second : "");
    close(c->net[1]);
    c->peer = -1;
}

static void stop(Ctx *c)
{
    if (c->peer >= 0) {
        close(c->peer);
    }
    if (c->b) {
        qtest_quit(c->b);
    }
    qtest_quit(c->a);
    close(c->net[0]);
    unlink(c->sock);
    unlink(c->sock2);
    g_rmdir(c->dir);
    g_free(c->sock);
    g_free(c->sock2);
    g_free(c->dir);
}

/* Answers A's gadget EP0 requests from the descriptors in @c. */
static void gadget_poll(Ctx *c)
{
    const uint8_t *reply = NULL;
    uint32_t s0, s1;
    int len = 0, off, n;

    if (!c->gadget || !(qtest_readl(c->a, UDC_ISR) & ISR_SETUP)) {
        return;
    }
    qtest_writel(c->a, UDC_ISR, ISR_SETUP);
    s0 = qtest_readl(c->a, UDC_SETUP0);
    s1 = qtest_readl(c->a, UDC_SETUP1);
    memcpy(c->last_setup, &s0, 4);
    memcpy(c->last_setup + 4, &s1, 4);
    c->setups++;
    if (c->last_setup[0] == 0x00 && c->last_setup[1] == 5) {
        return;
    }
    if (c->last_setup[0] == 0x80 && c->last_setup[1] == 6 &&
        c->last_setup[3] == 1) {
        c->dev_desc_reqs++;
    }
    if (c->last_setup[0] == 0x80 && c->last_setup[1] == 6 &&
        c->last_setup[3] == 1 && c->stall_dev_desc > 0) {
        c->stall_dev_desc--;
        qtest_writel(c->a, UDC_EP0_CTRL, UDC_EP0_STALL);
        return;
    }
    if (c->last_setup[0] == 0x80 && c->last_setup[1] == 6) {
        if (c->last_setup[3] == 1) {
            reply = c->dev_desc;
            len = 18;
        } else if (c->last_setup[3] == 2) {
            reply = c->cfg_desc;
            len = c->cfg_len;
        }
        len = MIN(len, c->last_setup[6] | c->last_setup[7] << 8);
    }
    qtest_writel(c->a, UDC_EP0_DATA_BUFF, GADGET_BUF);
    for (off = 0; off < len; off += 64) {
        n = MIN(64, len - off);
        qtest_memwrite(c->a, GADGET_BUF, reply + off, n);
        qtest_writel(c->a, UDC_EP0_CTRL, EP0_TX_LEN(n) | EP0_TX_RDY);
    }
    if (!reply) {
        qtest_writel(c->a, UDC_EP0_CTRL, EP0_TX_RDY);
    } else {
        /* the status stage, as the driver arms it after the last packet */
        qtest_writel(c->a, UDC_EP0_CTRL, EP0_RX_RDY);
    }
}

static void vhub_poll(Ctx *c);

/* One polling round: time for A's retries, and A's guest drivers. */
static void pump_a(Ctx *c)
{
    qtest_clock_step(c->a, 1000 * 1000);
    gadget_poll(c);
    vhub_poll(c);
}

static void pump_b(void *opaque)
{
    pump_a(opaque);
}

/*
 * The test as the usbredir peer
 */

static void peer_connect(Ctx *c)
{
    struct sockaddr_un sa = { .sun_family = AF_UNIX };

    c->peer = socket(AF_UNIX, SOCK_STREAM, 0);
    g_assert_cmpint(c->peer, >=, 0);
    g_strlcpy(sa.sun_path, c->sock, sizeof(sa.sun_path));
    g_assert_cmpint(connect(c->peer, (struct sockaddr *)&sa, sizeof(sa)),
                    ==, 0);
}

/* While set, packets collect here and go out in one write */
static GByteArray *corked;

static void peer_write(Ctx *c, const void *buf, size_t len)
{
    if (corked) {
        g_byte_array_append(corked, buf, len);
        return;
    }
    g_assert_cmpint(send(c->peer, buf, len, MSG_NOSIGNAL), ==, len);
}

static void peer_cork(void)
{
    corked = g_byte_array_new();
}

static void peer_uncork(Ctx *c)
{
    GByteArray *b = corked;

    corked = NULL;
    peer_write(c, b->data, b->len);
    g_byte_array_free(b, true);
}

static void peer_send(Ctx *c, uint32_t type, uint32_t id, const void *h,
                      uint32_t hlen, const void *data, uint32_t dlen)
{
    uint8_t hdr[HDR_LEN];

    stl_le_p(hdr, type);
    stl_le_p(hdr + 4, hlen + dlen);
    stl_le_p(hdr + 8, id);
    peer_write(c, hdr, sizeof(hdr));
    if (hlen) {
        peer_write(c, h, hlen);
    }
    if (dlen) {
        peer_write(c, data, dlen);
    }
}

/* Reads exactly @len bytes, pumping A meanwhile; false on EOF or timeout */
static bool peer_read(Ctx *c, uint8_t *buf, size_t len, int64_t timeout)
{
    int64_t deadline = g_get_monotonic_time() + timeout;
    struct pollfd pfd = { .fd = c->peer, .events = POLLIN };
    size_t got = 0;
    ssize_t n;

    while (got < len) {
        if (poll(&pfd, 1, 1) == 1) {
            n = recv(c->peer, buf + got, len - got, 0);
            if (n <= 0) {
                return false;
            }
            got += n;
            continue;
        }
        if (g_get_monotonic_time() > deadline) {
            return false;
        }
        pump_a(c);
    }
    return true;
}

static bool peer_recv(Ctx *c, int64_t timeout)
{
    uint8_t hdr[HDR_LEN];

    if (!peer_read(c, hdr, sizeof(hdr), timeout)) {
        return false;
    }
    pkt.type = ldl_le_p(hdr);
    pkt.len = ldl_le_p(hdr + 4);
    pkt.id = ldl_le_p(hdr + 8);
    g_assert_cmpint(pkt.len, <=, sizeof(pkt.data));
    return peer_read(c, pkt.data, pkt.len, timeout);
}

static void peer_expect(Ctx *c, uint32_t type)
{
    g_assert_true(peer_recv(c, WAIT_US));
    g_assert_cmpint(pkt.type, ==, type);
}

/* Asserts the connection is closed by A. */
static void peer_expect_eof(Ctx *c)
{
    uint8_t b;

    while (peer_read(c, &b, 1, WAIT_US)) {
        continue;
    }
    g_assert_cmpint(recv(c->peer, &b, 1, MSG_DONTWAIT), ==, 0);
}

static void peer_hello(Ctx *c)
{
    uint8_t h[68] = "usb-export-test";

    stl_le_p(h + 64, CAP_CONNECT_VERSION | CAP_EP_INFO_MPS | CAP_BULK_LEN32);
    peer_send(c, T_HELLO, 0, h, sizeof(h), NULL, 0);
    peer_expect(c, T_HELLO);
}

/* Connects as the peer and waits for usb-net to be offered. */
static void peer_attach(Ctx *c)
{
    peer_connect(c);
    peer_hello(c);
    peer_expect(c, T_IFACE_INFO);
    peer_expect(c, T_EP_INFO);
    g_assert_cmpint(pkt.data[EP2I(0x82)], ==, EP_TYPE_INVALID);
    peer_expect(c, T_CONNECT);
}

static void peer_control(Ctx *c, uint32_t id, uint8_t type, uint8_t req,
                         uint16_t value, uint16_t index, uint16_t len,
                         const void *data)
{
    uint8_t h[10] = { type & 0x80, req, type, 0 };

    stw_le_p(h + 4, value);
    stw_le_p(h + 6, index);
    stw_le_p(h + 8, len);
    peer_send(c, T_CONTROL, id, h, sizeof(h), data,
              type & 0x80 ? 0 : len);
}

static void peer_bulk(Ctx *c, uint32_t id, uint8_t ep, uint32_t len,
                      const void *data)
{
    uint8_t h[10] = { ep };

    stw_le_p(h + 2, len & 0xffff);
    stw_le_p(h + 8, len >> 16);
    peer_send(c, T_BULK, id, h, sizeof(h), data, ep & 0x80 ? 0 : len);
}

/* Waits for the reply to request @id; returns its status. */
static int peer_reply(Ctx *c, uint32_t type, uint32_t id)
{
    peer_expect(c, type);
    g_assert_cmpint(pkt.id, ==, id);
    return pkt.data[type == T_CONTROL ? 3 : 1];
}

static void peer_set_config(Ctx *c, uint8_t value, int status)
{
    peer_send(c, T_SET_CONFIG, 7, &value, 1, NULL, 0);
    if (status == ST_SUCCESS) {
        peer_expect(c, T_IFACE_INFO);
        peer_expect(c, T_EP_INFO);
    }
    peer_expect(c, T_CONFIG_STATUS);
    g_assert_cmpint(pkt.id, ==, 7);
    g_assert_cmpint(pkt.data[0], ==, status);
}

/* ECM configuration, data interface alternate setting 1: bulk on ep 2 */
static void peer_configure(Ctx *c)
{
    const uint8_t alt[2] = { 1, 1 };

    peer_set_config(c, 1, ST_SUCCESS);
    g_assert_cmpint(pkt.data[0], ==, ST_SUCCESS);
    peer_send(c, T_SET_ALT, 8, alt, 2, NULL, 0);
    peer_expect(c, T_IFACE_INFO);
    peer_expect(c, T_EP_INFO);
    g_assert_cmpint(pkt.data[EP2I(0x82)], ==, EP_TYPE_BULK);
    g_assert_cmpint(pkt.data[EP2I(0x02)], ==, EP_TYPE_BULK);
    g_assert_cmpint(lduw_le_p(pkt.data + 96 + 2 * EP2I(0x82)), ==,
                    c->mps ? c->mps : 512);
    peer_expect(c, T_ALT_STATUS);
    g_assert_cmpint(pkt.data[0], ==, ST_SUCCESS);
}

static void net_send(Ctx *c, const uint8_t *buf, uint32_t len)
{
    uint32_t be = htonl(len);

    g_assert_cmpint(send(c->net[0], &be, 4, 0), ==, 4);
    g_assert_cmpint(send(c->net[0], buf, len, 0), ==, len);
}

static int net_recv(Ctx *c, uint8_t *buf)
{
    struct pollfd pfd = { .fd = c->net[0], .events = POLLIN };
    int64_t deadline = g_get_monotonic_time() + WAIT_US;
    uint32_t be;

    while (poll(&pfd, 1, 1) != 1) {
        g_assert_cmpint(g_get_monotonic_time(), <, deadline);
        pump_a(c);
    }
    g_assert_cmpint(recv(c->net[0], &be, 4, MSG_WAITALL), ==, 4);
    g_assert_cmpint(ntohl(be), <=, 2048);
    g_assert_cmpint(recv(c->net[0], buf, ntohl(be), MSG_WAITALL), ==,
                    ntohl(be));
    return ntohl(be);
}

static void fill(uint8_t *buf, int len, uint8_t seed)
{
    int i;

    for (i = 0; i < len; i++) {
        buf[i] = seed + i * 7;
    }
}

#define USB_NET "-device usb-net,bus=ux.0,port=1,usb_version=2,netdev=n0"

static void test_raw_connect(void)
{
    Ctx c = { 0 };

    start_a(&c, USB_NET);
    peer_attach(&c);
    g_assert_cmpint(pkt.data[0], ==, 2);
    g_assert_cmpint(pkt.data[1], ==, 2);
    g_assert_cmphex(lduw_le_p(pkt.data + 4), ==, NET_VID);
    g_assert_cmphex(lduw_le_p(pkt.data + 6), ==, NET_PID);
    stop(&c);
}

static void test_raw_no_device(void)
{
    Ctx c = { 0 };

    start_a(&c, "");
    peer_connect(&c);
    peer_hello(&c);
    g_assert_false(peer_recv(&c, QUIET_US));
    stop(&c);
}

static void test_raw_hub_refused(void)
{
    Ctx c = { 0 };

    start_a(&c, "-device usb-hub,bus=ux.0,port=1");
    peer_connect(&c);
    peer_hello(&c);
    g_assert_false(peer_recv(&c, QUIET_US));
    stop(&c);
}

static void test_raw_hotplug(void)
{
    Ctx c = { 0 };
    QDict *r;

    start_a(&c, "");
    peer_connect(&c);
    peer_hello(&c);
    r = qtest_qmp(c.a, "{'execute': 'device_add', 'arguments': {"
                  " 'driver': 'usb-net', 'id': 'hot', 'bus': 'ux.0',"
                  " 'port': '1', 'usb_version': 2}}");
    g_assert(qdict_haskey(r, "return"));
    qobject_unref(r);
    peer_expect(&c, T_IFACE_INFO);
    peer_expect(&c, T_EP_INFO);
    peer_expect(&c, T_CONNECT);
    qtest_qmp_device_del(c.a, "hot");
    peer_expect(&c, T_DISCONNECT);
    stop(&c);
}

static void test_raw_descriptor(void)
{
    Ctx c = { 0 };

    start_a(&c, USB_NET);
    peer_attach(&c);
    peer_control(&c, 1, 0x80, 6, 0x0100, 0, 18, NULL);
    g_assert_cmpint(peer_reply(&c, T_CONTROL, 1), ==, ST_SUCCESS);
    g_assert_cmpint(lduw_le_p(pkt.data + 8), ==, 18);
    g_assert_cmpint(pkt.len, ==, 10 + 18);
    g_assert_cmphex(lduw_le_p(pkt.data + 10 + 8), ==, NET_VID);
    stop(&c);
}

static void test_raw_bulk(void)
{
    uint8_t frame[FRAME_LEN], got[2048];
    Ctx c = { 0 };

    start_a(&c, USB_NET);
    peer_attach(&c);
    peer_configure(&c);

    fill(frame, sizeof(frame), 1);
    peer_bulk(&c, 10, 0x02, sizeof(frame), frame);
    g_assert_cmpint(peer_reply(&c, T_BULK, 10), ==, ST_SUCCESS);
    g_assert_cmpint(lduw_le_p(pkt.data + 2), ==, sizeof(frame));
    g_assert_cmpint(net_recv(&c, got), ==, sizeof(frame));
    g_assert_cmpmem(got, sizeof(frame), frame, sizeof(frame));

    fill(frame, sizeof(frame), 2);
    peer_bulk(&c, 11, 0x82, 2048, NULL);
    net_send(&c, frame, sizeof(frame));
    g_assert_cmpint(peer_reply(&c, T_BULK, 11), ==, ST_SUCCESS);
    g_assert_cmpint(lduw_le_p(pkt.data + 2), ==, sizeof(frame));
    g_assert_cmpmem(pkt.data + 10, pkt.len - 10, frame, sizeof(frame));
    stop(&c);
}

/* One SCSI command to usb-storage, its data in a single transfer */
static void peer_scsi(Ctx *c, uint8_t op, uint8_t *data, uint32_t len,
                      int status)
{
    bool in = op != 0x2a;
    uint8_t cbw[31] = "USBC";

    stl_le_p(cbw + 4, op);
    stl_le_p(cbw + 8, len);
    cbw[12] = in ? 0x80 : 0;
    cbw[14] = 10;
    cbw[15] = op;
    stw_be_p(cbw + 22, len / 512);
    peer_bulk(c, 60, 0x02, sizeof(cbw), cbw);
    g_assert_cmpint(peer_reply(c, T_BULK, 60), ==, ST_SUCCESS);
    if (len) {
        peer_bulk(c, 61, in ? 0x81 : 0x02, len, data);
        g_assert_cmpint(peer_reply(c, T_BULK, 61), ==, ST_SUCCESS);
        g_assert_cmpint(lduw_le_p(pkt.data + 2) |
                        lduw_le_p(pkt.data + 8) << 16, ==, len);
        if (in) {
            g_assert_cmpint(pkt.len, ==, 10 + len);
            memcpy(data, pkt.data + 10, len);
        }
    }
    peer_bulk(c, 62, 0x81, 13, NULL);
    g_assert_cmpint(peer_reply(c, T_BULK, 62), ==, ST_SUCCESS);
    g_assert_cmpmem(pkt.data + 10, 4, "USBS", 4);
    g_assert_cmpint(pkt.data[10 + 12], ==, status);
}

/* A drive takes the largest transfer in one piece, both ways */
static void test_raw_bulk_large(void)
{
    g_autofree uint8_t *want = g_malloc(TRANSFER_MAX);
    g_autofree uint8_t *got = g_malloc0(TRANSFER_MAX);
    g_autofree char *path = NULL;
    g_autofree char *dev = NULL;
    Ctx c = { 0 };
    int fd, i;

    fd = g_file_open_tmp("usbexp-XXXXXX.img", &path, NULL);
    g_assert_cmpint(fd, >=, 0);
    g_assert_cmpint(ftruncate(fd, TRANSFER_MAX), ==, 0);
    close(fd);
    dev = g_strdup_printf("-drive if=none,id=d,format=raw,file=%s "
                          "-device usb-storage,bus=ux.0,port=1,drive=d", path);
    start_a(&c, dev);
    peer_attach(&c);
    peer_set_config(&c, 1, ST_SUCCESS);

    /* the first command reports the power-on unit attention */
    peer_scsi(&c, 0x00, NULL, 0, 1);
    /* a pattern that does not repeat within the transfer */
    for (i = 0; i < TRANSFER_MAX; i += 4) {
        stl_le_p(want + i, i * 2654435761u);
    }
    peer_scsi(&c, 0x2a, want, TRANSFER_MAX, 0);
    peer_scsi(&c, 0x28, got, TRANSFER_MAX, 0);
    g_assert_cmpmem(got, TRANSFER_MAX, want, TRANSFER_MAX);
    stop(&c);
    unlink(path);
}

static void test_raw_interrupt(void)
{
    const uint8_t start = 0x81, bad = 0x83;
    Ctx c = { 0 };

    start_a(&c, USB_NET);
    peer_attach(&c);
    peer_set_config(&c, 1, ST_SUCCESS);
    g_assert_cmpint(pkt.data[0], ==, ST_SUCCESS);
    peer_send(&c, T_START_INT, 3, &bad, 1, NULL, 0);
    peer_expect(&c, T_INT_STATUS);
    g_assert_cmpint(pkt.data[0], ==, ST_INVAL);
    peer_send(&c, T_START_INT, 4, &start, 1, NULL, 0);
    peer_expect(&c, T_INT_STATUS);
    g_assert_cmpint(pkt.data[0], ==, ST_SUCCESS);
    g_assert_cmpint(pkt.data[1], ==, 0x81);
    stop(&c);
}

/*
 * usb-net answers every status poll at once; the export polls an
 * interrupt endpoint once per interval (32 ms here), as a host does.
 */
static void test_raw_interrupt_paced(void)
{
    const uint8_t start = 0x81;
    struct pollfd pfd;
    Ctx c = { 0 };
    int i, n = 0;

    start_a(&c, USB_NET);
    peer_attach(&c);
    peer_set_config(&c, 1, ST_SUCCESS);
    peer_send(&c, T_START_INT, 4, &start, 1, NULL, 0);
    peer_expect(&c, T_INT_STATUS);
    g_assert_cmpint(pkt.data[0], ==, ST_SUCCESS);
    pfd.fd = c.peer;
    pfd.events = POLLIN;
    for (i = 0; i < 320; i++) {
        qtest_clock_step(c.a, 1000 * 1000);
        while (poll(&pfd, 1, 0) == 1) {
            g_assert_true(peer_recv(&c, WAIT_US));
            g_assert_cmpint(pkt.type, ==, T_INTERRUPT);
            g_assert_cmpint(++n, <=, 12);
        }
    }
    g_assert_cmpint(n, >=, 5);
    stop(&c);
}

/* Refused requests get an error reply and leave the channel usable */
static void test_raw_refused(void)
{
    static const uint8_t zero[8];
    Ctx c = { 0 };

    start_a(&c, USB_NET);
    peer_attach(&c);

    peer_control(&c, 1, 0x80, 6, 0x0100, 0, 4097, NULL);
    g_assert_cmpint(peer_reply(&c, T_CONTROL, 1), ==, ST_STALL);
    peer_control(&c, 2, 0x00, 5, 9, 0, 0, NULL);
    g_assert_cmpint(peer_reply(&c, T_CONTROL, 2), ==, ST_STALL);
    peer_control(&c, 3, 0x00, 0, 0, 0, 0, zero);
    g_assert_cmpint(peer_reply(&c, T_CONTROL, 3), ==, ST_STALL);
    peer_bulk(&c, 4, 0x82, 2048, NULL);
    g_assert_cmpint(peer_reply(&c, T_BULK, 4), ==, ST_INVAL);
    peer_set_config(&c, 7, ST_INVAL);
    g_assert_cmpint(pkt.data[1], ==, 0);

    peer_configure(&c);
    peer_bulk(&c, 5, 0x82, TRANSFER_MAX + 1, NULL);
    g_assert_cmpint(peer_reply(&c, T_BULK, 5), ==, ST_IOERROR);
    peer_bulk(&c, 6, 0x85, 512, NULL);
    g_assert_cmpint(peer_reply(&c, T_BULK, 6), ==, ST_INVAL);
    peer_bulk(&c, 7, 0x72, 512, zero);
    g_assert_cmpint(peer_reply(&c, T_BULK, 7), ==, ST_INVAL);

    peer_send(&c, T_CANCEL, 999, NULL, 0, NULL, 0);
    peer_control(&c, 8, 0x80, 6, 0x0100, 0, 18, NULL);
    g_assert_cmpint(peer_reply(&c, T_CONTROL, 8), ==, ST_SUCCESS);
    stop(&c);
}

static void test_raw_cancel(void)
{
    Ctx c = { 0 };

    start_a(&c, USB_NET);
    peer_attach(&c);
    peer_configure(&c);
    peer_bulk(&c, 20, 0x82, 2048, NULL);
    g_assert_false(peer_recv(&c, QUIET_US));
    peer_send(&c, T_CANCEL, 20, NULL, 0, NULL, 0);
    g_assert_cmpint(peer_reply(&c, T_BULK, 20), ==, ST_CANCELLED);
    g_assert_cmpint(lduw_le_p(pkt.data + 2), ==, 0);
    stop(&c);
}

/*
 * While an endpoint queue is full, A reads nothing more: a control
 * request behind the full queue is answered only after a bulk request
 * completes and makes room.
 */
static void test_raw_backpressure(void)
{
    uint8_t frame[FRAME_LEN];
    Ctx c = { 0 };
    int i;

    start_a(&c, USB_NET);
    peer_attach(&c);
    peer_configure(&c);
    for (i = 0; i < 128; i++) {
        peer_bulk(&c, 100 + i, 0x82, 2048, NULL);
    }
    peer_control(&c, 99, 0x80, 6, 0x0100, 0, 18, NULL);
    g_assert_false(peer_recv(&c, QUIET_US));

    fill(frame, sizeof(frame), 3);
    net_send(&c, frame, sizeof(frame));
    g_assert_cmpint(peer_reply(&c, T_BULK, 100), ==, ST_SUCCESS);
    g_assert_cmpint(peer_reply(&c, T_CONTROL, 99), ==, ST_SUCCESS);
    stop(&c);
}

static void test_raw_reset(void)
{
    Ctx c = { 0 };

    start_a(&c, USB_NET);
    peer_attach(&c);
    peer_configure(&c);
    /*
     * One write, so A parses the bulk request while the reset is still
     * running; its endpoint is gone when the reset ends.
     */
    peer_cork();
    peer_send(&c, T_RESET, 0, NULL, 0, NULL, 0);
    peer_bulk(&c, 32, 0x82, 2048, NULL);
    peer_control(&c, 31, 0x80, 6, 0x0100, 0, 18, NULL);
    peer_uncork(&c);
    g_assert_cmpint(peer_reply(&c, T_BULK, 32), ==, ST_CANCELLED);
    g_assert_cmpint(peer_reply(&c, T_CONTROL, 31), ==, ST_SUCCESS);
    peer_bulk(&c, 30, 0x82, 2048, NULL);
    g_assert_cmpint(peer_reply(&c, T_BULK, 30), ==, ST_INVAL);
    stop(&c);
}

/* A closed connection resets the device: the next peer finds it unset */
static void test_raw_reconnect(void)
{
    Ctx c = { 0 };

    start_a(&c, USB_NET);
    peer_attach(&c);
    peer_configure(&c);
    close(c.peer);
    peer_attach(&c);
    peer_bulk(&c, 40, 0x82, 2048, NULL);
    g_assert_cmpint(peer_reply(&c, T_BULK, 40), ==, ST_INVAL);
    peer_configure(&c);
    stop(&c);
}

/* A system reset of A takes the device away and offers it again, fresh */
static void test_raw_system_reset(void)
{
    Ctx c = { 0 };

    start_a(&c, USB_NET);
    peer_attach(&c);
    peer_configure(&c);
    qtest_system_reset(c.a);
    peer_expect(&c, T_DISCONNECT);
    peer_expect(&c, T_IFACE_INFO);
    peer_expect(&c, T_EP_INFO);
    g_assert_cmpint(pkt.data[EP2I(0x82)], ==, EP_TYPE_INVALID);
    peer_expect(&c, T_CONNECT);
    peer_bulk(&c, 60, 0x82, 2048, NULL);
    g_assert_cmpint(peer_reply(&c, T_BULK, 60), ==, ST_INVAL);
    peer_configure(&c);
    stop(&c);
}

static void check_a_alive(Ctx *c)
{
    QDict *r = qtest_qmp(c->a, "{'execute': 'query-status'}");

    g_assert(qdict_haskey(r, "return"));
    qobject_unref(r);
}

/* A packet longer than any request ends the connection, not A */
static void test_raw_oversize(void)
{
    uint8_t hdr[HDR_LEN + 10] = { 0 };
    Ctx c = { 0 };

    start_a(&c, USB_NET);
    peer_attach(&c);
    stl_le_p(hdr, T_BULK);
    stl_le_p(hdr + 4, 10 + 2 * TRANSFER_MAX);
    stl_le_p(hdr + 8, 50);
    hdr[HDR_LEN] = 0x02;
    peer_write(&c, hdr, sizeof(hdr));
    peer_expect_eof(&c);
    close(c.peer);
    check_a_alive(&c);
    peer_attach(&c);
    stop(&c);
}

static void test_raw_garbage(void)
{
    uint8_t junk[HDR_LEN] = { 0xde, 0xad, 0xbe, 0xef };
    Ctx c = { 0 };

    start_a(&c, USB_NET);
    peer_connect(&c);
    peer_write(&c, junk, sizeof(junk));
    peer_expect_eof(&c);
    close(c.peer);
    check_a_alive(&c);
    peer_attach(&c);
    stop(&c);
}

/*
 * Behind a stock usb-hub (full speed) on the root port
 */

#define HUB "-device usb-hub,bus=ux.0,port=1 "
#define HUB_NET HUB "-device usb-net,bus=ux.0,port=1.2,netdev=n0"

static void start_hub(Ctx *c, const char *dev, const char *port)
{
    c->port = port;
    c->mps = 64;
    start_a(c, dev);
}

static void test_hub_connect(void)
{
    uint8_t frame[FRAME_LEN], got[2048];
    Ctx c = { 0 };

    start_hub(&c, HUB_NET, "1.2");
    peer_attach(&c);
    g_assert_cmpint(pkt.data[0], ==, 1);
    g_assert_cmphex(lduw_le_p(pkt.data + 4), ==, NET_VID);
    peer_control(&c, 1, 0x80, 6, 0x0100, 0, 18, NULL);
    g_assert_cmpint(peer_reply(&c, T_CONTROL, 1), ==, ST_SUCCESS);
    g_assert_cmphex(lduw_le_p(pkt.data + 10 + 10), ==, NET_PID);
    peer_configure(&c);

    fill(frame, sizeof(frame), 6);
    peer_bulk(&c, 2, 0x02, sizeof(frame), frame);
    g_assert_cmpint(peer_reply(&c, T_BULK, 2), ==, ST_SUCCESS);
    g_assert_cmpint(net_recv(&c, got), ==, sizeof(frame));
    g_assert_cmpmem(got, sizeof(frame), frame, sizeof(frame));
    fill(frame, sizeof(frame), 7);
    peer_bulk(&c, 3, 0x82, 2048, NULL);
    net_send(&c, frame, sizeof(frame));
    g_assert_cmpint(peer_reply(&c, T_BULK, 3), ==, ST_SUCCESS);
    g_assert_cmpmem(pkt.data + 10, pkt.len - 10, frame, sizeof(frame));
    stop(&c);
}

static void test_hub_empty_port(void)
{
    Ctx c = { 0 };

    start_hub(&c, HUB_NET, "1.3");
    peer_connect(&c);
    peer_hello(&c);
    g_assert_false(peer_recv(&c, QUIET_US));
    stop(&c);
}

static void test_hub_hotplug(void)
{
    Ctx c = { 0 };
    QDict *r;

    start_hub(&c, HUB, "1.3");
    peer_connect(&c);
    peer_hello(&c);
    g_assert_false(peer_recv(&c, QUIET_US));
    r = qtest_qmp(c.a, "{'execute': 'device_add', 'arguments': {"
                  " 'driver': 'usb-net', 'id': 'hot', 'bus': 'ux.0',"
                  " 'port': '1.3'}}");
    g_assert(qdict_haskey(r, "return"));
    qobject_unref(r);
    peer_expect(&c, T_IFACE_INFO);
    peer_expect(&c, T_EP_INFO);
    peer_expect(&c, T_CONNECT);
    g_assert_cmpint(pkt.data[0], ==, 1);
    qtest_qmp_device_del(c.a, "hot");
    peer_expect(&c, T_DISCONNECT);
    stop(&c);
}

/* Whether `info usb` shows the hub at address 0, i.e. reset */
static bool hub_at_default_address(Ctx *c)
{
    g_autofree char *info = qtest_hmp(c->a, "info usb");
    char *hub = strstr(info, "Product QEMU USB Hub");
    char *line;

    g_assert(hub);
    *hub = 0;
    line = strrchr(info, '\n') ? strrchr(info, '\n') + 1 : info;
    return strstr(line, ".0, Port 1,") != NULL;
}

/* A peer leaving port 1.3 leaves the hub, and port 1.2's device, alone */
static void test_hub_two_ports(void)
{
    uint8_t frame[FRAME_LEN], got[2048];
    char *sock;
    Ctx c = { .second = true };
    int first;

    start_hub(&c, HUB_NET, "1.2");
    peer_attach(&c);
    peer_configure(&c);
    first = c.peer;
    sock = c.sock;
    c.sock = c.sock2;
    peer_connect(&c);
    peer_hello(&c);
    close(c.peer);
    c.sock = sock;
    c.peer = first;
    check_a_alive(&c);
    g_assert_false(hub_at_default_address(&c));

    fill(frame, sizeof(frame), 8);
    peer_bulk(&c, 9, 0x02, sizeof(frame), frame);
    g_assert_cmpint(peer_reply(&c, T_BULK, 9), ==, ST_SUCCESS);
    g_assert_cmpint(net_recv(&c, got), ==, sizeof(frame));
    g_assert_cmpmem(got, sizeof(frame), frame, sizeof(frame));
    stop(&c);
}

/* The last peer leaving resets the hub; the next one finds it again */
static void test_hub_reconnect(void)
{
    int64_t deadline;
    Ctx c = { 0 };

    start_hub(&c, HUB_NET, "1.2");
    peer_attach(&c);
    peer_configure(&c);
    g_assert_false(hub_at_default_address(&c));
    close(c.peer);
    deadline = g_get_monotonic_time() + WAIT_US;
    while (!hub_at_default_address(&c)) {
        g_assert_cmpint(g_get_monotonic_time(), <, deadline);
        pump_a(&c);
    }
    peer_attach(&c);
    peer_bulk(&c, 4, 0x82, 2048, NULL);
    g_assert_cmpint(peer_reply(&c, T_BULK, 4), ==, ST_INVAL);
    peer_configure(&c);
    stop(&c);
}

/* A peer reset reaches the device as a hub port reset */
static void test_hub_reset(void)
{
    Ctx c = { 0 };

    start_hub(&c, HUB_NET, "1.2");
    peer_attach(&c);
    peer_configure(&c);
    peer_send(&c, T_RESET, 0, NULL, 0, NULL, 0);
    peer_control(&c, 5, 0x80, 6, 0x0100, 0, 18, NULL);
    g_assert_cmpint(peer_reply(&c, T_CONTROL, 5), ==, ST_SUCCESS);
    peer_bulk(&c, 6, 0x82, 2048, NULL);
    g_assert_cmpint(peer_reply(&c, T_BULK, 6), ==, ST_INVAL);
    stop(&c);
}

/* Runs A's binary with @args; returns its stderr, asserting it fails */
static char *run_failing(const char *args)
{
    g_autofree char *cmd = g_strdup_printf("%s -machine ast2600-evb "
                                           "-display none -S %s",
                                           g_getenv("QTEST_QEMU_BINARY"),
                                           args);
    g_auto(GStrv) argv = NULL;
    char *err = NULL;
    int status;

    g_assert_true(g_shell_parse_argv(cmd, NULL, &argv, NULL));
    g_assert_true(g_spawn_sync(NULL, argv, NULL, G_SPAWN_SEARCH_PATH,
                               NULL, NULL, NULL, &err, &status, NULL));
    g_assert_false(WIFEXITED(status) && WEXITSTATUS(status) == 0);
    return err;
}

static void test_hub_bad_ports(void)
{
    g_autofree char *mixed = run_failing(
        "-device usb-export-hc,id=ux -chardev null,id=a -chardev null,id=b "
        "-device usb-redir-export,hc=ux,port=1.2,chardev=a "
        "-device usb-redir-export,hc=ux,port=1,chardev=b");
    g_autofree char *deep = run_failing(
        "-device usb-export-hc,id=ux -chardev null,id=a "
        "-device usb-redir-export,hc=ux,port=1.2.1,chardev=a");

    g_assert(strstr(mixed, "port 1.2 and port 1 cannot both be exported"));
    g_assert(strstr(deep, "port 1.2.1 is not 1 or 1.1 to 1.15"));
}

/*
 * Instance B: a stock usb-redir on EHCI1
 */

static void start_b(Ctx *c)
{
    c->b = qtest_initf("-machine ast2600-evb "
                       "-chardev socket,id=r,path=%s,reconnect-ms=100 "
                       "-device usb-redir,chardev=r,bus=usb-bus.0", c->sock);
    ehci_mini_init(&c->ehci, c->b, EHCI1, EHCI_MEM);
    c->ehci.poll = pump_b;
    c->ehci.poll_opaque = c;
}

/* Waits until B's root port shows the redirected device as @on. */
static void wait_b_port(Ctx *c, bool on)
{
    int64_t deadline = g_get_monotonic_time() + WAIT_US;

    while (ehci_mini_connected(&c->ehci, 0) != on) {
        g_assert_cmpint(g_get_monotonic_time(), <, deadline);
        qtest_clock_step(c->b, 10 * 1000 * 1000);
        pump_a(c);
    }
}

static void b_control(Ctx *c, const uint8_t setup[8], void *data, int want)
{
    g_assert_cmpint(ehci_mini_control(&c->ehci, 0, setup, data), ==, want);
}

static void test_peer_usb_net(void)
{
    static const uint8_t get_dev[8] = { 0x80, 6, 0, 1, 0, 0, 18, 0 };
    static const uint8_t set_config[8] = { 0x00, 9, 1, 0, 0, 0, 0, 0 };
    static const uint8_t set_alt[8] = { 0x01, 11, 1, 0, 1, 0, 0, 0 };
    uint8_t d[18], frame[FRAME_LEN], got[2048];
    Ctx c = { 0 };

    start_a(&c, USB_NET);
    start_b(&c);
    wait_b_port(&c, true);
    g_assert_true(ehci_mini_port_reset(&c.ehci, 0));
    b_control(&c, get_dev, d, 18);
    g_assert_cmphex(lduw_le_p(d + 8), ==, NET_VID);
    g_assert_cmphex(lduw_le_p(d + 10), ==, NET_PID);
    b_control(&c, set_config, NULL, 0);
    b_control(&c, set_alt, NULL, 0);

    fill(frame, sizeof(frame), 4);
    g_assert_cmpint(ehci_mini_bulk(&c.ehci, 0, 2, 512, false, frame,
                                   sizeof(frame)), ==, sizeof(frame));
    g_assert_cmpint(net_recv(&c, got), ==, sizeof(frame));
    g_assert_cmpmem(got, sizeof(frame), frame, sizeof(frame));

    fill(frame, sizeof(frame), 5);
    net_send(&c, frame, sizeof(frame));
    g_assert_cmpint(ehci_mini_bulk(&c.ehci, 0, 2, 512, true, got, 2048), ==,
                    sizeof(frame));
    g_assert_cmpmem(got, sizeof(frame), frame, sizeof(frame));
    stop(&c);
}

/* B is started first and connects once A's socket exists */
static void test_peer_late_exporter(void)
{
    Ctx c = { 0 };
    char *dir = g_dir_make_tmp("usbexp-XXXXXX", NULL);
    char *sock = g_strdup_printf("%s/x.sock", dir);

    c.sock = sock;
    start_b(&c);
    qtest_clock_step(c.b, 100 * 1000 * 1000);
    g_assert_false(ehci_mini_connected(&c.ehci, 0));
    g_assert_cmpint(socketpair(PF_UNIX, SOCK_STREAM, 0, c.net), ==, 0);
    c.a = qtest_initf("-machine ast2600-evb -netdev socket,fd=%d,id=n0 "
                      "-device usb-export-hc,id=ux " USB_NET " "
                      "-chardev socket,id=x,path=%s,server=on,wait=off "
                      "-device usb-redir-export,hc=ux,port=1,chardev=x",
                      c.net[1], sock);
    close(c.net[1]);
    c.dir = dir;
    c.peer = -1;
    wait_b_port(&c, true);
    stop(&c);
}

static const uint8_t gadget_dev[18] = {
    18, 1, 0x00, 0x02, 0xff, 0, 0, 64, 0x34, 0x12, 0x78, 0x56, 0x01, 0x00,
    0, 0, 0, 1,
};

static const uint8_t gadget_cfg[32] = {
    9, 2, 32, 0, 1, 1, 0, 0x80, 50,
    9, 4, 0, 0, 2, 0xff, 0, 0, 0,
    7, 5, 0x81, 2, 0x00, 0x02, 0,
    7, 5, 0x02, 2, 0x00, 0x02, 0,
};

/*
 * A's virtual hub guest driver, playing the hub in software as the Linux
 * driver does: one gadget on port 1, whose port comes up a few polling
 * rounds after the host resets it.
 */

#define VHUB                    0x1E6A0000
#define VHUB_CTRL               (VHUB + 0x00)
#define VHUB_IER                (VHUB + 0x08)
#define VHUB_ISR                (VHUB + 0x0c)
#define VHUB_EP0_CTRL           (VHUB + 0x30)
#define VHUB_EP0_DATA           (VHUB + 0x34)
#define VHUB_EP1_CTRL           (VHUB + 0x38)
#define VHUB_EP1_STS_CHG        (VHUB + 0x3c)
#define VHUB_SETUP(e)           (VHUB + 0x80 + 8 * (e))
#define VHUB_DEV(p)             (VHUB + 0x100 + 0x10 * ((p) - 1))
#define VHUB_DEV_ISR(p)         (VHUB_DEV(p) + 0x4)
#define VHUB_DEV_EP0_CTRL(p)    (VHUB_DEV(p) + 0x8)
#define VHUB_DEV_EP0_DATA(p)    (VHUB_DEV(p) + 0xc)
#define VHUB_ISR_SETUP          (1 << 0)
#define VHUB_ISR_OUT_ACK        (1 << 1)
#define VHUB_ISR_IN_ACK         (1 << 3)
#define VHUB_ISR_BUS_RESET      (1 << 6)
#define VHUB_ISR_DEVICE(p)      (1 << (8 + (p)))
#define VHUB_EP0_STALL          (1 << 0)
#define VHUB_EP0_TX_RDY         (1 << 1)
#define VHUB_EP0_RX_RDY         (1 << 2)
#define VHUB_DEV_ENABLE         (1 << 0)
#define VHUB_DEV_EP0_IRQS       ((1 << 2) | (1 << 3) | (1 << 5))
#define VHUB_EP0_BUF(e)         (0x80030000 + 64 * (e))
#define VPORT_CONNECTION        0x0001
#define VPORT_ENABLE            0x0002
#define VPORT_RESET             0x0010
#define VPORT_POWER             0x0100
#define VPORT_HIGH_SPEED        0x0400
#define VPORT_C_CONNECTION      0x0001
#define VPORT_C_RESET           0x0010
#define VPORT_ENABLE_ROUNDS     3

static const uint8_t vhub_dev_desc[18] = {
    18, 1, 0x00, 0x02, 9, 0, 1, 64, 0x6b, 0x1d, 0x07, 0x01, 0, 1, 0, 0, 0, 1,
};

static const uint8_t vhub_hub_desc[9] = { 9, 0x29, 7, 0, 0, 10, 0, 0, 0xff };

static void vhub_in(Ctx *c, uint32_t ctrl, uint32_t isr, int e,
                    const uint8_t *buf, int len)
{
    int off = 0, n;

    do {
        n = MIN(len - off, 64);
        qtest_memwrite(c->a, VHUB_EP0_BUF(e), buf + off, n);
        qtest_writel(c->a, ctrl, EP0_TX_LEN(n));
        qtest_writel(c->a, ctrl, EP0_TX_LEN(n) | VHUB_EP0_TX_RDY);
        qtest_writel(c->a, isr, VHUB_ISR_IN_ACK);
        off += n;
    } while (n == 64);
    qtest_writel(c->a, ctrl, VHUB_EP0_RX_RDY);
    qtest_writel(c->a, isr, VHUB_ISR_OUT_ACK);
}

static void vhub_status(Ctx *c, uint32_t ctrl, uint32_t isr)
{
    qtest_writel(c->a, ctrl, VHUB_EP0_TX_RDY);
    qtest_writel(c->a, isr, VHUB_ISR_IN_ACK);
}

static void vhub_change(Ctx *c)
{
    qtest_writel(c->a, VHUB_EP1_STS_CHG, c->vport_change ? 1 << c->vport : 0);
}

/* Answers @req on the hub's EP0 */
static void vhub_hub_request(Ctx *c, const uint8_t *req)
{
    uint16_t value = req[2] | req[3] << 8, port = req[4];
    uint8_t st[4];
    int len = req[6] | req[7] << 8;

    if (req[0] == 0x80 && req[1] == 6 && req[3] == 1) {
        vhub_in(c, VHUB_EP0_CTRL, VHUB_ISR, 0, vhub_dev_desc, MIN(len, 18));
    } else if (req[0] == 0xa0 && req[1] == 6) {
        vhub_in(c, VHUB_EP0_CTRL, VHUB_ISR, 0, vhub_hub_desc, MIN(len, 9));
    } else if (req[0] == 0xa3 && req[1] == 0) {
        stw_le_p(st, port == c->vport ? c->vport_status : VPORT_POWER);
        stw_le_p(st + 2, port == c->vport ? c->vport_change : 0);
        vhub_in(c, VHUB_EP0_CTRL, VHUB_ISR, 0, st, 4);
    } else if (req[0] == 0x23 && req[1] == 1 && port == c->vport) {
        c->vport_change &= ~(1 << (value - 16));
        vhub_change(c);
        vhub_status(c, VHUB_EP0_CTRL, VHUB_ISR);
    } else if (req[0] == 0x23 && req[1] == 3 && value == 4 &&
               port == c->vport) {
        c->vport_status |= VPORT_RESET;
        c->venable_in = VPORT_ENABLE_ROUNDS;
        vhub_status(c, VHUB_EP0_CTRL, VHUB_ISR);
    } else if (req[0] == 0x00 || req[0] == 0x23) {
        vhub_status(c, VHUB_EP0_CTRL, VHUB_ISR);
    } else {
        qtest_writel(c->a, VHUB_EP0_CTRL, VHUB_EP0_STALL);
    }
}

/* Answers @req on the gadget's EP0 */
static void vhub_dev_request(Ctx *c, const uint8_t *req)
{
    int len = req[6] | req[7] << 8;
    uint32_t ctrl = VHUB_DEV_EP0_CTRL(c->vport);
    uint32_t isr = VHUB_DEV_ISR(c->vport);

    c->setups++;
    memcpy(c->last_setup, req, 8);
    if (req[0] == 0x80 && req[1] == 6 && req[3] == 1) {
        vhub_in(c, ctrl, isr, c->vport, gadget_dev,
                MIN(len, 18));
    } else if (req[0] == 0x80 && req[1] == 6 && req[3] == 2) {
        vhub_in(c, ctrl, isr, c->vport, gadget_cfg,
                MIN(len, (int)sizeof(gadget_cfg)));
    } else if (req[0] == 0x00) {
        vhub_status(c, ctrl, isr);
    } else {
        qtest_writel(c->a, ctrl, VHUB_EP0_STALL);
    }
}

static void vhub_poll(Ctx *c)
{
    uint8_t req[8];

    if (!c->vport) {
        return;
    }
    if (qtest_readl(c->a, VHUB_ISR) & VHUB_ISR_BUS_RESET) {
        qtest_writel(c->a, VHUB_ISR, VHUB_ISR_BUS_RESET);
    }
    if (qtest_readl(c->a, VHUB_ISR) & VHUB_ISR_SETUP) {
        qtest_memread(c->a, VHUB_SETUP(0), req, 8);
        qtest_writel(c->a, VHUB_ISR, VHUB_ISR_SETUP);
        vhub_hub_request(c, req);
    }
    if (qtest_readl(c->a, VHUB_DEV_ISR(c->vport)) & VHUB_ISR_SETUP) {
        qtest_memread(c->a, VHUB_SETUP(c->vport), req, 8);
        qtest_writel(c->a, VHUB_DEV_ISR(c->vport), VHUB_ISR_SETUP);
        vhub_dev_request(c, req);
    }
    if (c->venable_in && !--c->venable_in) {
        if (c->vport == 2) {
            /* Unexported keyboard still at address zero. */
            qtest_writel(c->a, VHUB_DEV(1), VHUB_DEV_ENABLE);
        }
        qtest_writel(c->a, VHUB_DEV(c->vport),
                     VHUB_DEV_ENABLE | VHUB_DEV_EP0_IRQS);
        qtest_writel(c->a, VHUB_IER, qtest_readl(c->a, VHUB_IER) |
                     VHUB_ISR_DEVICE(c->vport));
        c->vport_status = (c->vport_status & ~VPORT_RESET) | VPORT_ENABLE |
                          VPORT_HIGH_SPEED;
        c->vport_change |= VPORT_C_RESET;
        vhub_change(c);
    }
}

static void test_hub_vhub(const void *data)
{
    static const uint8_t get_dev[8] = { 0x80, 6, 0, 1, 0, 0, 18, 0 };
    Ctx c = { 0 };
    int port = GPOINTER_TO_INT(data);
    int e;

    start_hub(&c, "-device aspeed.vhub-hub,vhub=/machine/soc/vhub,"
              "bus=ux.0,port=1", port == 1 ? "1.1" : "1.2");
    c.vport_status = VPORT_POWER | VPORT_CONNECTION;
    c.vport_change = VPORT_C_CONNECTION;
    qtest_writel(c.a, VHUB_EP0_DATA, VHUB_EP0_BUF(0));
    for (e = 1; e <= 7; e++) {
        qtest_writel(c.a, VHUB_DEV_EP0_DATA(e), VHUB_EP0_BUF(e));
    }
    qtest_writel(c.a, VHUB_EP1_CTRL, 1);
    qtest_writel(c.a, VHUB_IER, VHUB_ISR_SETUP | VHUB_ISR_OUT_ACK |
                 VHUB_ISR_IN_ACK | VHUB_ISR_BUS_RESET);
    c.vport = port;
    vhub_change(&c);
    qtest_writel(c.a, VHUB_CTRL, 1);

    peer_attach(&c);
    g_assert_cmpint(pkt.data[0], ==, 2);
    g_assert_cmphex(lduw_le_p(pkt.data + 4), ==, 0x1234);
    g_assert_cmphex(lduw_le_p(pkt.data + 6), ==, 0x5678);
    g_assert_cmpint(c.vport_status & VPORT_ENABLE, ==, VPORT_ENABLE);
    peer_control(&c, 1, 0x80, 6, 0x0100, 0, 18, NULL);
    g_assert_cmpint(peer_reply(&c, T_CONTROL, 1), ==, ST_SUCCESS);
    g_assert_cmpmem(pkt.data + 10, pkt.len - 10, gadget_dev, 18);
    g_assert_cmpmem(c.last_setup, 8, get_dev, 8);

    /* A later media attach must still trigger the hub status poll. */
    c.vport_change = VPORT_C_CONNECTION;
    vhub_change(&c);
    for (e = 0; e < 100 && c.vport_change; e++) {
        pump_a(&c);
    }
    g_assert_cmphex(c.vport_change, ==, 0);
    stop(&c);
}

static void start_udc(Ctx *c)
{
    start_a(c, "-device aspeed.udc-gadget,udc=/machine/soc/udc,"
            "bus=ux.0,port=1");
    c->gadget = true;
    c->dev_desc = gadget_dev;
    c->cfg_desc = gadget_cfg;
    c->cfg_len = sizeof(gadget_cfg);
    start_b(c);
    qtest_clock_step(c->b, 100 * 1000 * 1000);
    g_assert_false(ehci_mini_connected(&c->ehci, 0));
    qtest_writel(c->a, UDC_FUNC_CTRL, 1);
    wait_b_port(c, true);
    g_assert_true(ehci_mini_port_reset(&c->ehci, 0));
}

static void test_peer_udc(void)
{
    static const uint8_t get_dev[8] = { 0x80, 6, 0, 1, 0, 0, 18, 0 };
    static const uint8_t set_config[8] = { 0x00, 9, 1, 0, 0, 0, 0, 0 };
    uint8_t d[18];
    Ctx c = { 0 };

    start_udc(&c);
    b_control(&c, get_dev, d, 18);
    g_assert_cmpmem(d, 18, gadget_dev, 18);
    b_control(&c, set_config, NULL, 0);
    g_assert_cmpmem(c.last_setup, 8, set_config, 8);
    stop(&c);
}

/* B going away resets the gadget; B coming back re-enumerates it */
static void test_peer_udc_restart(void)
{
    static const uint8_t get_dev[8] = { 0x80, 6, 0, 1, 0, 0, 18, 0 };
    int64_t deadline;
    uint8_t d[18];
    Ctx c = { 0 };

    start_udc(&c);
    qtest_writel(c.a, UDC_ISR, ISR_BUS_RESET);
    qtest_quit(c.b);
    c.b = NULL;
    deadline = g_get_monotonic_time() + WAIT_US;
    while (!(qtest_readl(c.a, UDC_ISR) & ISR_BUS_RESET)) {
        g_assert_cmpint(g_get_monotonic_time(), <, deadline);
        pump_a(&c);
    }

    start_b(&c);
    wait_b_port(&c, true);
    g_assert_true(ehci_mini_port_reset(&c.ehci, 0));
    b_control(&c, get_dev, d, 18);
    g_assert_cmpmem(d, 18, gadget_dev, 18);
    stop(&c);
}

/* The gadget as the raw peer's device, pulled up once the peer is in */
static void start_raw_udc(Ctx *c, int stalls)
{
    start_a(c, "-device aspeed.udc-gadget,udc=/machine/soc/udc,"
            "bus=ux.0,port=1");
    c->gadget = true;
    c->dev_desc = gadget_dev;
    c->cfg_desc = gadget_cfg;
    c->cfg_len = sizeof(gadget_cfg);
    c->stall_dev_desc = stalls;
    peer_connect(c);
    peer_hello(c);
    qtest_writel(c->a, UDC_FUNC_CTRL, 1);
}

/* A gadget not ready at first is enumerated again after a pause */
static void test_raw_enum_retry(void)
{
    Ctx c = { 0 };

    start_raw_udc(&c, 1);
    peer_expect(&c, T_IFACE_INFO);
    peer_expect(&c, T_EP_INFO);
    peer_expect(&c, T_CONNECT);
    g_assert_cmphex(lduw_le_p(pkt.data + 4), ==, 0x1234);
    g_assert_cmpint(c.stall_dev_desc, ==, 0);
    g_assert_cmpint(c.dev_desc_reqs, ==, 2);
    stop(&c);
}

/* A gadget that never answers is given up after three attempts */
static void test_raw_enum_gives_up(void)
{
    Ctx c = { 0 };

    start_raw_udc(&c, 100);
    g_assert_false(peer_recv(&c, 2 * G_USEC_PER_SEC));
    g_assert_cmpint(c.dev_desc_reqs, ==, 3);
    g_assert_cmpint(c.stall_dev_desc, ==, 97);
    stop(&c);
}

static void test_peer_udc_pullup_off(void)
{
    Ctx c = { 0 };

    start_udc(&c);
    qtest_writel(c.a, UDC_FUNC_CTRL, 0);
    wait_b_port(&c, false);
    stop(&c);
}

int main(int argc, char **argv)
{
    g_test_init(&argc, &argv, NULL);

    if (!qtest_has_machine("ast2600-evb") ||
        !qtest_has_device("usb-redir-export") ||
        !qtest_has_device("usb-net")) {
        g_test_skip("ast2600-evb, usb-redir-export or usb-net missing");
        return g_test_run();
    }

    qtest_add_func("/usb-export/hc/attach", test_hc_attach);
    qtest_add_func("/usb-export/hc/not-on-machine", test_hc_not_on_machine);
    qtest_add_func("/usb-export/raw/connect", test_raw_connect);
    qtest_add_func("/usb-export/raw/no-device", test_raw_no_device);
    qtest_add_func("/usb-export/raw/hub-refused", test_raw_hub_refused);
    qtest_add_func("/usb-export/raw/hotplug", test_raw_hotplug);
    qtest_add_func("/usb-export/raw/descriptor", test_raw_descriptor);
    qtest_add_func("/usb-export/raw/bulk", test_raw_bulk);
    qtest_add_func("/usb-export/raw/bulk-large", test_raw_bulk_large);
    qtest_add_func("/usb-export/raw/interrupt", test_raw_interrupt);
    qtest_add_func("/usb-export/raw/interrupt-paced",
                   test_raw_interrupt_paced);
    qtest_add_func("/usb-export/raw/refused", test_raw_refused);
    qtest_add_func("/usb-export/raw/cancel", test_raw_cancel);
    qtest_add_func("/usb-export/raw/backpressure", test_raw_backpressure);
    qtest_add_func("/usb-export/raw/reset", test_raw_reset);
    qtest_add_func("/usb-export/raw/reconnect", test_raw_reconnect);
    qtest_add_func("/usb-export/raw/system-reset", test_raw_system_reset);
    qtest_add_func("/usb-export/raw/enum-retry", test_raw_enum_retry);
    qtest_add_func("/usb-export/raw/enum-gives-up", test_raw_enum_gives_up);
    qtest_add_func("/usb-export/raw/oversize", test_raw_oversize);
    qtest_add_func("/usb-export/raw/garbage", test_raw_garbage);
    qtest_add_func("/usb-export/hub/connect", test_hub_connect);
    qtest_add_func("/usb-export/hub/empty-port", test_hub_empty_port);
    qtest_add_func("/usb-export/hub/hotplug", test_hub_hotplug);
    qtest_add_func("/usb-export/hub/two-ports", test_hub_two_ports);
    qtest_add_func("/usb-export/hub/reconnect", test_hub_reconnect);
    qtest_add_func("/usb-export/hub/reset", test_hub_reset);
    qtest_add_func("/usb-export/hub/bad-ports", test_hub_bad_ports);
    if (qtest_has_device("aspeed.vhub-hub")) {
        qtest_add_data_func("/usb-export/hub/vhub", GINT_TO_POINTER(1),
                            test_hub_vhub);
        qtest_add_data_func("/usb-export/hub/vhub-second", GINT_TO_POINTER(2),
                            test_hub_vhub);
    }
    qtest_add_func("/usb-export/peer/usb-net", test_peer_usb_net);
    qtest_add_func("/usb-export/peer/late-exporter", test_peer_late_exporter);
    qtest_add_func("/usb-export/peer/udc", test_peer_udc);
    qtest_add_func("/usb-export/peer/udc-restart", test_peer_udc_restart);
    qtest_add_func("/usb-export/peer/udc-pullup-off",
                   test_peer_udc_pullup_off);

    return g_test_run();
}
