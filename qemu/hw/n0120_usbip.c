/*
 * NumWorks N0120 built-in loopback-only USB/IP v1.1.1 server.
 *
 * Exports the emulated calculator USB device on 127.0.0.1:<port> using
 * QEMU's main-loop fd handlers (qemu_set_fd_handler) and non-blocking TCP I/O.
 *
 * SPDX-License-Identifier: MIT
 */

#include "qemu/osdep.h"
#include "qemu/sockets.h"
#include "qemu/main-loop.h"
#include "qemu/bswap.h"
#include "qapi/error.h"
#include "qemu/log.h"
#include "qemu/timer.h"
#include "n0120_usb.h"

#define USBIP_VERSION           0x0111
#define USBIP_OP_REQ_IMPORT     0x8003
#define USBIP_OP_REP_IMPORT     0x0003
#define USBIP_OP_REQ_DEVLIST    0x8005
#define USBIP_OP_REP_DEVLIST    0x0005

#define USBIP_CMD_SUBMIT        0x00000001u
#define USBIP_CMD_UNLINK        0x00000002u
#define USBIP_RET_SUBMIT        0x00000003u
#define USBIP_RET_UNLINK        0x00000004u

#define USBIP_DIR_OUT           0u
#define USBIP_DIR_IN            1u

#define USBIP_EPIPE             (-32)
#define USBIP_ECONNRESET        (-104)

#define USBIP_BUSID             "1-1"
#define USBIP_PATH              "/sys/devices/platform/n0120-usb/1-1"
#define USBIP_BUSNUM            1u
#define USBIP_DEVNUM            2u
#define USBIP_DEVID             ((USBIP_BUSNUM << 16) | USBIP_DEVNUM)

#define USBIP_PROBE_SEQ_FLAG    0x80000000u
#define USBIP_MAX_CLIENTS       4
#define USBIP_MAX_PENDING_URBS  64
#define USBIP_MAX_PAYLOAD       (1024u * 1024u)
#define USBIP_INIT_RX_CAP       8192u
#define USBIP_INIT_TX_CAP       8192u
#define USBIP_MAX_CFG_DESC      4096u
#define USBIP_MAX_IFACES        32
#define USBIP_MAX_EPS           16

typedef enum {
    CLIENT_PHASE_OP = 0,
    CLIENT_PHASE_URB = 1,
} UsbIpClientPhase;

typedef enum {
    PROBE_IDLE = 0,
    PROBE_DEV_DESC,
    PROBE_CFG_HDR,
    PROBE_CFG_FULL,
} UsbIpProbeStage;

typedef struct UsbIpPendingUrb {
    bool active;
    uint32_t seqnum;
    uint32_t devid;
    uint32_t direction;
    uint32_t ep;
} UsbIpPendingUrb;

typedef struct UsbIpIfaceInfo {
    bool valid;
    uint8_t cls;
    uint8_t subcls;
    uint8_t proto;
} UsbIpIfaceInfo;

typedef struct UsbIpClient {
    int fd;
    N0120UsbIpState *ip;
    UsbIpClientPhase phase;

    uint8_t *rx_buf;
    size_t rx_len;
    size_t rx_cap;

    uint8_t *tx_buf;
    size_t tx_len;
    size_t tx_off;
    size_t tx_cap;

    bool waiting_probe;
    uint16_t probe_op;
} UsbIpClient;

struct N0120UsbIpState {
    N0120UsbState *usb;
    uint16_t port;
    int listen_fd;
    bool attached;
    QEMUTimer *drop_timer;

    UsbIpClient clients[USBIP_MAX_CLIENTS];
    UsbIpPendingUrb pending[USBIP_MAX_PENDING_URBS];

    /* Cached device & configuration descriptors for current attachment */
    bool desc_cached;
    bool desc_probing;
    UsbIpProbeStage probe_stage;
    uint32_t probe_seq;
    uint32_t probe_counter;

    uint8_t dev_desc[18];
    uint8_t cfg_desc[USBIP_MAX_CFG_DESC];
    size_t cfg_len;
    uint8_t num_ifaces;
    uint8_t cfg_value;
    UsbIpIfaceInfo ifaces[USBIP_MAX_IFACES];
    uint8_t ep_xfer_type[USBIP_MAX_EPS][2];
};

static inline bool n0120_sock_would_block(void)
{
#ifdef _WIN32
    int err = WSAGetLastError();
    return err == WSAEWOULDBLOCK || errno == EAGAIN || errno == EWOULDBLOCK;
#else
    return errno == EAGAIN || errno == EWOULDBLOCK;
#endif
}

static inline void n0120_close_socket(int fd)
{
#ifdef _WIN32
    closesocket(fd);
#else
    close(fd);
#endif
}

static void client_read_cb(void *opaque);
static void client_write_cb(void *opaque);

static void reset_cached_descriptors(N0120UsbIpState *ip)
{
    ip->desc_cached = false;
    ip->desc_probing = false;
    ip->probe_stage = PROBE_IDLE;
    ip->cfg_len = 0;
    ip->num_ifaces = 0;
    ip->cfg_value = 1;
    memset(ip->dev_desc, 0, sizeof(ip->dev_desc));
    memset(ip->ifaces, 0, sizeof(ip->ifaces));
    for (int i = 0; i < USBIP_MAX_EPS; i++) {
        ip->ep_xfer_type[i][0] = (i == 0) ? N0120_USB_XFER_CONTROL : N0120_USB_XFER_BULK;
        ip->ep_xfer_type[i][1] = (i == 0) ? N0120_USB_XFER_CONTROL : N0120_USB_XFER_BULK;
    }
}

static UsbIpClient *find_imported_client(N0120UsbIpState *ip)
{
    for (int i = 0; i < USBIP_MAX_CLIENTS; i++) {
        if (ip->clients[i].fd >= 0 && ip->clients[i].phase == CLIENT_PHASE_URB) {
            return &ip->clients[i];
        }
    }
    return NULL;
}

static void cancel_all_pending_urbs(N0120UsbIpState *ip)
{
    for (int i = 0; i < USBIP_MAX_PENDING_URBS; i++) {
        if (ip->pending[i].active) {
            uint32_t seq = ip->pending[i].seqnum;
            ip->pending[i].active = false;
            n0120_usb_cancel_urb(ip->usb, seq);
        }
    }
}

static void client_close(UsbIpClient *c)
{
    N0120UsbIpState *ip = c->ip;
    bool was_imported = (c->fd >= 0 && c->phase == CLIENT_PHASE_URB);

    if (c->fd >= 0) {
        qemu_set_fd_handler(c->fd, NULL, NULL, NULL);
        n0120_close_socket(c->fd);
        c->fd = -1;
    }
    g_free(c->rx_buf);
    c->rx_buf = NULL;
    c->rx_len = 0;
    c->rx_cap = 0;

    g_free(c->tx_buf);
    c->tx_buf = NULL;
    c->tx_len = 0;
    c->tx_off = 0;
    c->tx_cap = 0;

    c->phase = CLIENT_PHASE_OP;
    c->waiting_probe = false;
    c->probe_op = 0;

    if (was_imported && ip) {
        cancel_all_pending_urbs(ip);
    }
}

static void client_update_handlers(UsbIpClient *c)
{
    if (c->fd < 0) {
        return;
    }
    qemu_set_fd_handler(c->fd,
                        client_read_cb,
                        c->tx_off < c->tx_len ? client_write_cb : NULL,
                        c);
}

static void client_flush_tx(UsbIpClient *c)
{
    while (c->tx_off < c->tx_len) {
        ssize_t n = send(c->fd,
                         (const char *)(c->tx_buf + c->tx_off),
                         (int)(c->tx_len - c->tx_off),
                         0);
        if (n > 0) {
            c->tx_off += (size_t)n;
        } else if (n < 0 && n0120_sock_would_block()) {
            break;
        } else {
            client_close(c);
            return;
        }
    }
    if (c->tx_off >= c->tx_len) {
        c->tx_off = 0;
        c->tx_len = 0;
    }
    client_update_handlers(c);
}

static void client_queue_tx(UsbIpClient *c, const uint8_t *data, size_t len)
{
    if (c->fd < 0 || len == 0) {
        return;
    }
    if (c->tx_off > 0 && c->tx_len + len > c->tx_cap) {
        size_t rem = c->tx_len - c->tx_off;
        if (rem > 0) {
            memmove(c->tx_buf, c->tx_buf + c->tx_off, rem);
        }
        c->tx_len = rem;
        c->tx_off = 0;
    }
    if (c->tx_len + len > c->tx_cap) {
        size_t new_cap = c->tx_cap ? c->tx_cap : USBIP_INIT_TX_CAP;
        while (new_cap < c->tx_len + len) {
            new_cap *= 2;
        }
        c->tx_buf = g_realloc(c->tx_buf, new_cap);
        c->tx_cap = new_cap;
    }
    memcpy(c->tx_buf + c->tx_len, data, len);
    c->tx_len += len;
    client_flush_tx(c);
}

static void client_write_cb(void *opaque)
{
    client_flush_tx(opaque);
}

static void pack_device_info(const N0120UsbIpState *ip, uint8_t out[312])
{
    memset(out, 0, 312);
    snprintf((char *)out, 256, "%s", USBIP_PATH);
    snprintf((char *)(out + 256), 32, "%s", USBIP_BUSID);

    uint32_t speed = n0120_usb_get_speed(ip->usb);
    uint16_t vid = lduw_le_p(ip->dev_desc + 8);
    uint16_t pid = lduw_le_p(ip->dev_desc + 10);
    uint16_t bcd = lduw_le_p(ip->dev_desc + 12);

    stl_be_p(out + 288, USBIP_BUSNUM);
    stl_be_p(out + 292, USBIP_DEVNUM);
    stl_be_p(out + 296, speed);
    stw_be_p(out + 300, vid);
    stw_be_p(out + 302, pid);
    stw_be_p(out + 304, bcd);
    out[306] = ip->dev_desc[4];  /* bDeviceClass */
    out[307] = ip->dev_desc[5];  /* bDeviceSubClass */
    out[308] = ip->dev_desc[6];  /* bDeviceProtocol */
    out[309] = ip->cfg_value;    /* bConfigurationValue */
    out[310] = ip->dev_desc[17]; /* bNumConfigurations */
    out[311] = ip->num_ifaces;   /* bNumInterfaces */
}

static void send_op_rep_devlist(UsbIpClient *c, bool ok)
{
    N0120UsbIpState *ip = c->ip;
    uint8_t hdr[12];
    memset(hdr, 0, sizeof(hdr));
    stw_be_p(hdr + 0, USBIP_VERSION);
    stw_be_p(hdr + 2, USBIP_OP_REP_DEVLIST);
    stl_be_p(hdr + 4, 0);

    if (!ok) {
        stl_be_p(hdr + 8, 0);
        client_queue_tx(c, hdr, sizeof(hdr));
        return;
    }

    stl_be_p(hdr + 8, 1);
    uint8_t dev[312];
    pack_device_info(ip, dev);

    size_t nif = ip->num_ifaces;
    size_t total = sizeof(hdr) + sizeof(dev) + nif * 4;
    uint8_t *buf = g_malloc(total);
    memcpy(buf, hdr, sizeof(hdr));
    memcpy(buf + sizeof(hdr), dev, sizeof(dev));

    uint8_t *p = buf + sizeof(hdr) + sizeof(dev);
    for (size_t i = 0; i < nif; i++) {
        p[0] = (i < USBIP_MAX_IFACES && ip->ifaces[i].valid) ? ip->ifaces[i].cls : 0;
        p[1] = (i < USBIP_MAX_IFACES && ip->ifaces[i].valid) ? ip->ifaces[i].subcls : 0;
        p[2] = (i < USBIP_MAX_IFACES && ip->ifaces[i].valid) ? ip->ifaces[i].proto : 0;
        p[3] = 0;
        p += 4;
    }

    client_queue_tx(c, buf, total);
    g_free(buf);
}

static void send_op_rep_import(UsbIpClient *c, bool ok)
{
    N0120UsbIpState *ip = c->ip;
    uint8_t hdr[8];
    stw_be_p(hdr + 0, USBIP_VERSION);
    stw_be_p(hdr + 2, USBIP_OP_REP_IMPORT);

    if (!ok || find_imported_client(ip) != NULL) {
        stl_be_p(hdr + 4, 1);
        client_queue_tx(c, hdr, sizeof(hdr));
        return;
    }

    stl_be_p(hdr + 4, 0);
    uint8_t buf[8 + 312];
    memcpy(buf, hdr, 8);
    pack_device_info(ip, buf + 8);
    c->phase = CLIENT_PHASE_URB;
    client_queue_tx(c, buf, sizeof(buf));
}

static void finish_probe(N0120UsbIpState *ip, bool ok)
{
    ip->desc_probing = false;
    ip->probe_stage = PROBE_IDLE;
    ip->desc_cached = ok;

    for (int i = 0; i < USBIP_MAX_CLIENTS; i++) {
        UsbIpClient *c = &ip->clients[i];
        if (c->fd >= 0 && c->waiting_probe) {
            uint16_t op = c->probe_op;
            c->waiting_probe = false;
            c->probe_op = 0;
            if (op == USBIP_OP_REQ_DEVLIST) {
                send_op_rep_devlist(c, ok);
            } else if (op == USBIP_OP_REQ_IMPORT) {
                send_op_rep_import(c, ok);
            }
        }
    }
}

static void parse_config_descriptor(N0120UsbIpState *ip)
{
    ip->num_ifaces = 0;
    ip->cfg_value = 1;
    memset(ip->ifaces, 0, sizeof(ip->ifaces));
    for (int i = 1; i < USBIP_MAX_EPS; i++) {
        ip->ep_xfer_type[i][0] = N0120_USB_XFER_BULK;
        ip->ep_xfer_type[i][1] = N0120_USB_XFER_BULK;
    }

    if (ip->cfg_len >= 9 && ip->cfg_desc[1] == 2) {
        ip->num_ifaces = ip->cfg_desc[4];
        ip->cfg_value = ip->cfg_desc[5];
    }

    size_t i = 0;
    while (i + 2 <= ip->cfg_len) {
        uint8_t blen = ip->cfg_desc[i];
        uint8_t btype = ip->cfg_desc[i + 1];
        if (blen < 2 || i + blen > ip->cfg_len) {
            break;
        }
        if (btype == 4 && blen >= 9) {
            uint8_t ifnum = ip->cfg_desc[i + 2];
            uint8_t alt = ip->cfg_desc[i + 3];
            if (ifnum < USBIP_MAX_IFACES && (alt == 0 || !ip->ifaces[ifnum].valid)) {
                ip->ifaces[ifnum].valid = true;
                ip->ifaces[ifnum].cls = ip->cfg_desc[i + 5];
                ip->ifaces[ifnum].subcls = ip->cfg_desc[i + 6];
                ip->ifaces[ifnum].proto = ip->cfg_desc[i + 7];
            }
        } else if (btype == 5 && blen >= 7) {
            uint8_t ep_addr = ip->cfg_desc[i + 2];
            uint8_t ep_num = ep_addr & 0x0F;
            uint8_t dir = (ep_addr & 0x80) ? 1 : 0;
            uint8_t xfer = ip->cfg_desc[i + 3] & 0x03;
            if (ep_num > 0 && ep_num < USBIP_MAX_EPS) {
                ip->ep_xfer_type[ep_num][dir] = xfer;
            }
        }
        i += blen;
    }
}

static int submit_probe_get_descriptor(N0120UsbIpState *ip, uint8_t dtype, uint16_t wlen)
{
    uint8_t setup[8] = {
        0x80,
        0x06,
        0x00,
        dtype,
        0x00,
        0x00,
        (uint8_t)(wlen & 0xFF),
        (uint8_t)(wlen >> 8),
    };
    ip->probe_seq = USBIP_PROBE_SEQ_FLAG | ((++ip->probe_counter) & 0x7FFFFFFFu);
    return n0120_usb_submit_urb(ip->usb, ip->probe_seq, 0, true,
                                N0120_USB_XFER_CONTROL, setup, true, NULL, wlen);
}

static void start_probe(N0120UsbIpState *ip)
{
    if (ip->desc_probing) {
        return;
    }
    ip->desc_probing = true;
    ip->probe_stage = PROBE_DEV_DESC;
    if (submit_probe_get_descriptor(ip, 1, 18) < 0) {
        finish_probe(ip, false);
    }
}

static void handle_probe_complete(N0120UsbIpState *ip, int32_t status,
                                  const uint8_t *data, uint32_t actual_len)
{
    if (status != 0 || !data) {
        finish_probe(ip, false);
        return;
    }

    if (ip->probe_stage == PROBE_DEV_DESC) {
        if (actual_len < 18) {
            finish_probe(ip, false);
            return;
        }
        memcpy(ip->dev_desc, data, 18);
        ip->probe_stage = PROBE_CFG_HDR;
        if (submit_probe_get_descriptor(ip, 2, 9) < 0) {
            finish_probe(ip, false);
        }
    } else if (ip->probe_stage == PROBE_CFG_HDR) {
        if (actual_len < 9) {
            finish_probe(ip, false);
            return;
        }
        uint16_t total = lduw_le_p(data + 2);
        if (total > USBIP_MAX_CFG_DESC) {
            total = USBIP_MAX_CFG_DESC;
        }
        if (total <= 9 || actual_len >= total) {
            size_t copy_len = MIN(actual_len, USBIP_MAX_CFG_DESC);
            memcpy(ip->cfg_desc, data, copy_len);
            ip->cfg_len = copy_len;
            parse_config_descriptor(ip);
            finish_probe(ip, true);
        } else {
            ip->probe_stage = PROBE_CFG_FULL;
            if (submit_probe_get_descriptor(ip, 2, total) < 0) {
                finish_probe(ip, false);
            }
        }
    } else if (ip->probe_stage == PROBE_CFG_FULL) {
        size_t copy_len = MIN(actual_len, USBIP_MAX_CFG_DESC);
        memcpy(ip->cfg_desc, data, copy_len);
        ip->cfg_len = copy_len;
        parse_config_descriptor(ip);
        finish_probe(ip, true);
    }
}

static void send_ret_submit(UsbIpClient *c, uint32_t seqnum, uint32_t devid,
                            uint32_t direction, uint32_t ep, int32_t status,
                            const uint8_t *data, uint32_t actual_len)
{
    uint8_t hdr[48];
    memset(hdr, 0, sizeof(hdr));
    stl_be_p(hdr + 0, USBIP_RET_SUBMIT);
    stl_be_p(hdr + 4, seqnum);
    stl_be_p(hdr + 8, devid);
    stl_be_p(hdr + 12, direction);
    stl_be_p(hdr + 16, ep);
    stl_be_p(hdr + 20, (uint32_t)status);
    stl_be_p(hdr + 24, actual_len);

    if (direction == USBIP_DIR_IN && actual_len > 0 && data != NULL) {
        uint8_t *pkt = g_malloc(sizeof(hdr) + actual_len);
        memcpy(pkt, hdr, sizeof(hdr));
        memcpy(pkt + sizeof(hdr), data, actual_len);
        client_queue_tx(c, pkt, sizeof(hdr) + actual_len);
        g_free(pkt);
    } else {
        client_queue_tx(c, hdr, sizeof(hdr));
    }
}

static void send_ret_unlink(UsbIpClient *c, uint32_t seqnum, uint32_t devid,
                            uint32_t direction, uint32_t ep, int32_t status)
{
    uint8_t hdr[48];
    memset(hdr, 0, sizeof(hdr));
    stl_be_p(hdr + 0, USBIP_RET_UNLINK);
    stl_be_p(hdr + 4, seqnum);
    stl_be_p(hdr + 8, devid);
    stl_be_p(hdr + 12, direction);
    stl_be_p(hdr + 16, ep);
    stl_be_p(hdr + 20, (uint32_t)status);
    client_queue_tx(c, hdr, sizeof(hdr));
}

static bool process_op_phase(UsbIpClient *c)
{
    N0120UsbIpState *ip = c->ip;
    if (c->rx_len < 8) {
        return false;
    }

    uint16_t ver = lduw_be_p(c->rx_buf + 0);
    uint16_t cmd = lduw_be_p(c->rx_buf + 2);
    if (ver != USBIP_VERSION) {
        client_close(c);
        return false;
    }

    if (cmd == USBIP_OP_REQ_DEVLIST) {
        memmove(c->rx_buf, c->rx_buf + 8, c->rx_len - 8);
        c->rx_len -= 8;

        if (!n0120_usb_is_ready(ip->usb)) {
            send_op_rep_devlist(c, false);
        } else if (ip->desc_cached) {
            send_op_rep_devlist(c, true);
        } else {
            c->waiting_probe = true;
            c->probe_op = USBIP_OP_REQ_DEVLIST;
            start_probe(ip);
        }
        return c->fd >= 0;
    }

    if (cmd == USBIP_OP_REQ_IMPORT) {
        if (c->rx_len < 40) {
            return false;
        }
        char busid[33];
        memcpy(busid, c->rx_buf + 8, 32);
        busid[32] = '\0';

        memmove(c->rx_buf, c->rx_buf + 40, c->rx_len - 40);
        c->rx_len -= 40;

        if (strcmp(busid, USBIP_BUSID) != 0 || !n0120_usb_is_ready(ip->usb) ||
            find_imported_client(ip) != NULL) {
            send_op_rep_import(c, false);
        } else if (ip->desc_cached) {
            send_op_rep_import(c, true);
        } else {
            c->waiting_probe = true;
            c->probe_op = USBIP_OP_REQ_IMPORT;
            start_probe(ip);
        }
        return c->fd >= 0;
    }

    client_close(c);
    return false;
}

static bool process_urb_phase(UsbIpClient *c)
{
    N0120UsbIpState *ip = c->ip;
    if (c->rx_len < 48) {
        return false;
    }

    uint32_t cmd = ldl_be_p(c->rx_buf + 0);
    uint32_t seqnum = ldl_be_p(c->rx_buf + 4);
    uint32_t devid = ldl_be_p(c->rx_buf + 8);
    uint32_t direction = ldl_be_p(c->rx_buf + 12);
    uint32_t ep = ldl_be_p(c->rx_buf + 16);

    if (cmd == USBIP_CMD_SUBMIT) {
        uint32_t buflen = ldl_be_p(c->rx_buf + 24);
        size_t payload_len = (direction == USBIP_DIR_OUT) ? buflen : 0;
        if (payload_len > USBIP_MAX_PAYLOAD) {
            client_close(c);
            return false;
        }
        if (c->rx_len < 48 + payload_len) {
            return false;
        }

        uint8_t setup[8];
        memcpy(setup, c->rx_buf + 40, 8);
        const uint8_t *out_data = (payload_len > 0) ? (c->rx_buf + 48) : NULL;

        bool dir_in = (direction != USBIP_DIR_OUT);
        uint8_t ep_num = (uint8_t)(ep & 0x0Fu);
        uint8_t xfer_type = (ep_num == 0)
                            ? N0120_USB_XFER_CONTROL
                            : ip->ep_xfer_type[ep_num][dir_in ? 1 : 0];
        bool has_setup = (ep_num == 0);

        UsbIpPendingUrb *slot = NULL;
        for (int i = 0; i < USBIP_MAX_PENDING_URBS; i++) {
            if (!ip->pending[i].active) {
                slot = &ip->pending[i];
                break;
            }
        }

        int rc = -1;
        if (slot && (seqnum & USBIP_PROBE_SEQ_FLAG) == 0) {
            slot->active = true;
            slot->seqnum = seqnum;
            slot->devid = devid;
            slot->direction = direction;
            slot->ep = ep;
            rc = n0120_usb_submit_urb(ip->usb, seqnum, ep_num, dir_in, xfer_type,
                                      setup, has_setup, out_data, buflen);
            if (rc < 0) {
                slot->active = false;
            }
        }

        size_t consumed = 48 + payload_len;
        if (c->rx_len > consumed) {
            memmove(c->rx_buf, c->rx_buf + consumed, c->rx_len - consumed);
        }
        c->rx_len -= consumed;

        if (rc < 0) {
            send_ret_submit(c, seqnum, devid, direction, ep, USBIP_EPIPE, NULL, 0);
        }
        return c->fd >= 0;
    }

    if (cmd == USBIP_CMD_UNLINK) {
        uint32_t unlink_seqnum = ldl_be_p(c->rx_buf + 20);
        if (c->rx_len > 48) {
            memmove(c->rx_buf, c->rx_buf + 48, c->rx_len - 48);
        }
        c->rx_len -= 48;

        int32_t st = 0;
        for (int i = 0; i < USBIP_MAX_PENDING_URBS; i++) {
            if (ip->pending[i].active && ip->pending[i].seqnum == unlink_seqnum) {
                ip->pending[i].active = false;
                st = USBIP_ECONNRESET;
                break;
            }
        }
        n0120_usb_cancel_urb(ip->usb, unlink_seqnum);
        send_ret_unlink(c, seqnum, devid, direction, ep, st);
        return c->fd >= 0;
    }

    client_close(c);
    return false;
}

static void client_read_cb(void *opaque)
{
    UsbIpClient *c = opaque;

    for (;;) {
        if (c->rx_cap - c->rx_len < 2048) {
            if (c->rx_cap >= 48 + USBIP_MAX_PAYLOAD) {
                client_close(c);
                return;
            }
            size_t new_cap = c->rx_cap ? c->rx_cap * 2 : USBIP_INIT_RX_CAP;
            if (new_cap > 48 + USBIP_MAX_PAYLOAD) {
                new_cap = 48 + USBIP_MAX_PAYLOAD;
            }
            c->rx_buf = g_realloc(c->rx_buf, new_cap);
            c->rx_cap = new_cap;
        }

        ssize_t n = recv(c->fd,
                         (char *)(c->rx_buf + c->rx_len),
                         (int)(c->rx_cap - c->rx_len),
                         0);
        if (n > 0) {
            c->rx_len += (size_t)n;
            while (c->fd >= 0) {
                bool again = (c->phase == CLIENT_PHASE_OP)
                             ? process_op_phase(c)
                             : process_urb_phase(c);
                if (!again) {
                    break;
                }
            }
            if (c->fd < 0) {
                return;
            }
        } else if (n == 0) {
            client_close(c);
            return;
        } else {
            if (n0120_sock_would_block()) {
                return;
            }
            client_close(c);
            return;
        }
    }
}

static void n0120_usbip_accept_cb(void *opaque)
{
    N0120UsbIpState *ip = opaque;
    int cfd = qemu_accept(ip->listen_fd, NULL, NULL);
    if (cfd < 0) {
        return;
    }

    UsbIpClient *slot = NULL;
    for (int i = 0; i < USBIP_MAX_CLIENTS; i++) {
        if (ip->clients[i].fd < 0) {
            slot = &ip->clients[i];
            break;
        }
    }
    if (!slot) {
        n0120_close_socket(cfd);
        return;
    }

    qemu_set_blocking(cfd, false, NULL);
    socket_set_nodelay(cfd);

    slot->fd = cfd;
    slot->ip = ip;
    slot->phase = CLIENT_PHASE_OP;
    slot->rx_cap = USBIP_INIT_RX_CAP;
    slot->rx_buf = g_malloc(slot->rx_cap);
    slot->rx_len = 0;
    slot->tx_cap = USBIP_INIT_TX_CAP;
    slot->tx_buf = g_malloc(slot->tx_cap);
    slot->tx_len = 0;
    slot->tx_off = 0;
    slot->waiting_probe = false;
    slot->probe_op = 0;

    qemu_set_fd_handler(cfd, client_read_cb, NULL, slot);
}

/* ---- Public API declared in n0120_usb.h ---- */

static void n0120_usbip_drop_cb(void *opaque)
{
    N0120UsbIpState *ip = opaque;
    UsbIpClient *imp = find_imported_client(ip);
    if (imp) {
        client_flush_tx(imp);
        client_close(imp);
    }
}

N0120UsbIpState *n0120_usbip_init(N0120UsbState *usb, uint16_t port)
{
    N0120UsbIpState *ip = g_new0(N0120UsbIpState, 1);
    ip->usb = usb;
    ip->port = port;
    ip->listen_fd = -1;
    for (int i = 0; i < USBIP_MAX_CLIENTS; i++) {
        ip->clients[i].fd = -1;
        ip->clients[i].ip = ip;
    }
    reset_cached_descriptors(ip);
    ip->drop_timer = timer_new_ms(QEMU_CLOCK_REALTIME, n0120_usbip_drop_cb, ip);

    if (port > 0) {
        Error *local_err = NULL;
        char addr_str[32];
        snprintf(addr_str, sizeof(addr_str), "127.0.0.1:%u", port);
        SocketAddress *addr = socket_parse(addr_str, &local_err);
        if (addr) {
            ip->listen_fd = socket_listen(addr, 4, &local_err);
            qapi_free_SocketAddress(addr);
        }
        if (ip->listen_fd >= 0) {
            qemu_set_blocking(ip->listen_fd, false, NULL);
            qemu_set_fd_handler(ip->listen_fd, n0120_usbip_accept_cb, NULL, ip);
        } else if (local_err) {
            qemu_log_mask(LOG_GUEST_ERROR, "n0120_usbip: listen %s failed: %s\n",
                          addr_str, error_get_pretty(local_err));
            error_free(local_err);
        }
    }

    return ip;
}

void n0120_usbip_destroy(N0120UsbIpState *ip)
{
    if (!ip) {
        return;
    }

    for (int i = 0; i < USBIP_MAX_CLIENTS; i++) {
        client_close(&ip->clients[i]);
    }
    if (ip->listen_fd >= 0) {
        qemu_set_fd_handler(ip->listen_fd, NULL, NULL, NULL);
        n0120_close_socket(ip->listen_fd);
        ip->listen_fd = -1;
    }
    if (ip->drop_timer) {
        timer_free(ip->drop_timer);
        ip->drop_timer = NULL;
    }
    g_free(ip);
}

void n0120_usbip_set_attached(N0120UsbIpState *ip, bool attached)
{
    if (!ip) {
        return;
    }
    if (ip->attached == attached) {
        return;
    }
    ip->attached = attached;
    if (!attached) {
        if (ip->drop_timer) {
            timer_del(ip->drop_timer);
        }
        if (ip->desc_probing) {
            finish_probe(ip, false);
        }
        reset_cached_descriptors(ip);
        UsbIpClient *imp = find_imported_client(ip);
        if (imp) {
            client_close(imp);
        }
    } else {
        reset_cached_descriptors(ip);
    }
}

void n0120_usbip_device_reset(N0120UsbIpState *ip)
{
    if (!ip) {
        return;
    }
    if (ip->desc_probing) {
        finish_probe(ip, false);
    }
    reset_cached_descriptors(ip);
    UsbIpClient *imp = find_imported_client(ip);
    if (imp) {
        client_flush_tx(imp);
        if (ip->drop_timer) {
            timer_mod(ip->drop_timer,
                      qemu_clock_get_ms(QEMU_CLOCK_REALTIME) + 300);
        } else {
            client_close(imp);
        }
    }
}

void n0120_usbip_complete_urb(N0120UsbIpState *ip, uint32_t seqnum,
                              int32_t status, const uint8_t *data,
                              uint32_t actual_len)
{
    if (!ip) {
        return;
    }

    if ((seqnum & USBIP_PROBE_SEQ_FLAG) != 0) {
        if (ip->desc_probing && seqnum == ip->probe_seq) {
            handle_probe_complete(ip, status, data, actual_len);
        }
        return;
    }

    UsbIpPendingUrb *slot = NULL;
    for (int i = 0; i < USBIP_MAX_PENDING_URBS; i++) {
        if (ip->pending[i].active && ip->pending[i].seqnum == seqnum) {
            slot = &ip->pending[i];
            break;
        }
    }
    if (!slot) {
        return;
    }

    uint32_t devid = slot->devid;
    uint32_t direction = slot->direction;
    uint32_t ep = slot->ep;
    slot->active = false;

    UsbIpClient *c = find_imported_client(ip);
    if (c) {
        send_ret_submit(c, seqnum, devid, direction, ep, status, data, actual_len);
    }
}
