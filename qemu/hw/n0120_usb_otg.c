/*
 * NumWorks N0120 (STM32H730) DesignWare USB OTG HS controller (device mode).
 *
 * Ported from N0120_DesignWare_USB_OTG.cs (Renode) with all 6 Epsilon USB fixes:
 *   1. GUSBCFG.PHYSEL (bit 6) is writable and readable.
 *   2. Device readiness gating (n0120_usb_is_ready) + 10 ms reset recovery
 *      after firmware clears GINTSTS.USBRST and GINTSTS.ENUMDNE.
 *   3. OUT endpoint pending packet queue (holds packets while NAK/inactive,
 *      flushes on CNAK/EPENA) + EP0 EffectiveMaxPacketSize (64 >> (mpsiz & 3)).
 *   4. IN endpoint PKTCNT/XFRSIZ countdown, deferred XFRC (xfrc_pending) on
 *      back-to-back packets, and DiscardForNewSetup() on new SETUP.
 *   5. Control IN data delivered to host before status-stage OUT ZLP.
 *   6. Multi-packet Control/Bulk OUT splitting at EffectiveMaxPacketSize.
 *
 * SPDX-License-Identifier: MIT
 */

#include "qemu/osdep.h"
#include "hw/core/sysbus.h"
#include "hw/core/irq.h"
#include "hw/core/qdev-properties.h"
#include "qemu/timer.h"
#include "qemu/log.h"
#include "system/address-spaces.h"
#include "n0120.h"
#include "n0120_usb.h"

#ifndef TYPE_N0120_USB
#define TYPE_N0120_USB "n0120-usb"
#endif

DECLARE_INSTANCE_CHECKER(N0120UsbState, N0120_USB, TYPE_N0120_USB)

#define USB_OTG_MMIO_SIZE       0x40000
#define USB_NUM_EPS             9
#define USB_MAX_EPS             16
#define USB_ALL_TX_FIFOS_FLUSH  16
#define USB_RX_PKT_QUEUE_CAP    256
#define USB_RX_FIFO_WORDS_CAP   4096
#define USB_EP_TX_FIFO_CAP      4096
#define USB_EP_OUT_PENDING_CAP  256
#define USB_MAX_PKT_BYTES       1024
#define USB_MAX_URBS            64
#define USB_RESET_RECOVERY_NS   (10LL * 1000000LL)

/* Negative Linux errno values used by USB/IP */
#define USBIP_EPIPE             (-32)
#define USBIP_ECONNRESET        (-104)

/* Register offsets */
#define REG_GOTGCTL             0x000
#define REG_GOTGINT             0x004
#define REG_GAHBCFG             0x008
#define REG_GUSBCFG             0x00C
#define REG_GRSTCTL             0x010
#define REG_GINTSTS             0x014
#define REG_GINTMSK             0x018
#define REG_GRXSTSR             0x01C
#define REG_GRXSTSP             0x020
#define REG_GRXFSIZ             0x024
#define REG_DIEPTXF0            0x028
#define REG_GCCFG               0x038
#define REG_CID                 0x03C
#define REG_GSNPSID             0x040
#define REG_GLPMCFG             0x054
#define REG_DIEPTXF1            0x104
#define REG_DCFG                0x800
#define REG_DCTL                0x804
#define REG_DSTS                0x808
#define REG_DIEPMSK             0x810
#define REG_DOEPMSK             0x814
#define REG_DAINT               0x818
#define REG_DAINTMSK            0x81C
#define REG_DVBUSDIS            0x828
#define REG_DVBUSPULSE          0x82C
#define REG_DTHRCTL             0x830
#define REG_DIEPEMPMSK          0x834
#define REG_DEACHINT            0x838
#define REG_DEACHMSK            0x83C
#define REG_DIEPEACHMSK1        0x844
#define REG_DOEPEACHMSK1        0x884
#define REG_DIEP_BASE           0x900
#define REG_DOEP_BASE           0xB00
#define REG_PCGCCTL             0xE00
#define REG_FIFO_BASE           0x1000
#define REG_FIFO_END            0xA000

/* GOTGCTL bits */
#define GOTGCTL_CIDSTS          (1U << 16)
#define GOTGCTL_ASVLD           (1U << 18)
#define GOTGCTL_BSVLD           (1U << 19)

/* GOTGINT bits */
#define GOTGINT_SEDET           (1U << 2)
#define GOTGINT_W1C_MASK        ((1U << 2) | (1U << 8) | (1U << 9) | (1U << 17) | (1U << 18))

/* GAHBCFG bits */
#define GAHBCFG_GINTMSK         (1U << 0)

/* GUSBCFG bits */
#define GUSBCFG_FHMOD           (1U << 29)
#define GUSBCFG_FDMOD           (1U << 30)

/* GRSTCTL bits */
#define GRSTCTL_CSRST           (1U << 0)
#define GRSTCTL_PSRST           (1U << 1)
#define GRSTCTL_RXFFLSH         (1U << 4)
#define GRSTCTL_TXFFLSH         (1U << 5)
#define GRSTCTL_TXFNUM_SHIFT    6
#define GRSTCTL_TXFNUM_MASK     (0x1FU << GRSTCTL_TXFNUM_SHIFT)
#define GRSTCTL_AHBIDL          (1U << 31)

/* GINTSTS / GINTMSK bits */
#define GINTSTS_OTGINT          (1U << 2)
#define GINTSTS_RXFLVL          (1U << 4)
#define GINTSTS_USBRST          (1U << 12)
#define GINTSTS_ENUMDNE         (1U << 13)
#define GINTSTS_IEPINT          (1U << 18)
#define GINTSTS_OEPINT          (1U << 19)
#define GINTSTS_SRQINT          (1U << 30)
#define GINTSTS_W1C_MASK        0xF8FCFC0AU

/* GCCFG bits */
#define GCCFG_VBDEN             (1U << 21)

/* DCTL bits */
#define DCTL_SDIS               (1U << 1)

/* DSTS bits */
#define DSTS_ENUMSPD_MASK       (3U << 1)
#define DSTS_ENUMSPD_FS_HS      (1U << 1)

/* Endpoint Control (DIEPCTL / DOEPCTL) bits */
#define EPCTL_MPSIZ_MASK        0x7FFU
#define EPCTL_USBAEP            (1U << 15)
#define EPCTL_NAKSTS            (1U << 17)
#define EPCTL_EPTYP_SHIFT       18
#define EPCTL_EPTYP_MASK        (3U << EPCTL_EPTYP_SHIFT)
#define EPCTL_STALL             (1U << 21)
#define EPCTL_CNAK              (1U << 26)
#define EPCTL_SNAK              (1U << 27)
#define EPCTL_EPENA             (1U << 31)

/* Endpoint Interrupt (DIEPINT / DOEPINT) bits */
#define EPINT_XFRC              (1U << 0)
#define EPINT_EPD               (1U << 1)
#define EPINT_STUP              (1U << 3)
#define EPINT_INEPNE            (1U << 6)
#define EPINT_TXFE              (1U << 7)
#define EPINT_STPKTRX           (1U << 15)
#define DIEPINT_W1C_MASK        0x00002B7BU
#define DOEPINT_W1C_MASK        0x0000F27BU

/* Endpoint Transfer Size (DIEPTSIZ / DOEPTSIZ) bits */
#define EPTSIZ_XFRSIZ_MASK      0x7FFFFU
#define EPTSIZ_PKTCNT_SHIFT     19
#define EPTSIZ_PKTCNT_MASK      (0x3FFU << EPTSIZ_PKTCNT_SHIFT)

/* GRXSTSR / GRXSTSP PKTSTS values */
#define PKTSTS_OUT_DATA_RX      2
#define PKTSTS_SETUP_DATA_RX    6

typedef struct UsbRxPacket {
    bool is_setup;
    uint8_t ep;
    uint16_t len;
    uint8_t data[USB_MAX_PKT_BYTES];
} UsbRxPacket;

typedef struct UsbOutPendingPkt {
    uint16_t len;
    uint8_t data[USB_MAX_PKT_BYTES];
} UsbOutPendingPkt;

typedef struct UsbEndpointIn {
    uint32_t ctl;
    uint32_t intr;
    uint32_t tsiz;
    uint32_t dma;
    bool xfrc_pending;
    uint8_t fifo[USB_EP_TX_FIFO_CAP];
    uint32_t fifo_len;
} UsbEndpointIn;

typedef struct UsbEndpointOut {
    uint32_t ctl;
    uint32_t intr;
    uint32_t tsiz;
    uint32_t dma;
    UsbOutPendingPkt pending[USB_EP_OUT_PENDING_CAP];
    uint32_t pending_head;
    uint32_t pending_count;
} UsbEndpointOut;

typedef struct UsbPendingUrb {
    bool active;
    bool held_for_ready;
    uint32_t seqnum;
    uint8_t ep_num;
    bool dir_in;
    uint8_t xfer_type;
    bool has_setup;
    uint8_t setup[8];
    uint8_t *out_data;
    uint8_t *in_buf;
    uint32_t len;
    uint32_t in_len;
} UsbPendingUrb;

struct N0120UsbState {
    SysBusDevice parent_obj;

    MemoryRegion iomem;
    qemu_irq irq;
    QEMUTimer *ready_timer;
    N0120UsbIpState *usbip;

    /* Properties */
    bool usb_plugged;
    uint16_t usbip_port;

    /* Global registers */
    uint32_t gotgctl;
    uint32_t gotgint;
    uint32_t gahbcfg;
    uint32_t gusbcfg;
    uint32_t grstctl;
    uint32_t gintsts;
    uint32_t gintmsk;
    uint32_t grxfsiz;
    uint32_t dieptxf0;
    uint32_t gccfg;
    uint32_t cid;
    uint32_t gsnpsid;
    uint32_t glpmcfg;
    uint32_t dieptxf[USB_NUM_EPS - 1];

    /* Device registers */
    uint32_t dcfg;
    uint32_t dctl;
    uint32_t dsts;
    uint32_t diepmsk;
    uint32_t doepmsk;
    uint32_t daintmsk;
    uint32_t dvbusdis;
    uint32_t dvbuspulse;
    uint32_t dthrctl;
    uint32_t diepempmsk;
    uint32_t deachint;
    uint32_t deachmsk;
    uint32_t diepeachmsk1;
    uint32_t doepeachmsk1;
    uint32_t pcgcctl;

    /* Endpoints */
    UsbEndpointIn ep_in[USB_NUM_EPS];
    UsbEndpointOut ep_out[USB_NUM_EPS];

    /* RX packet & word FIFOs */
    UsbRxPacket rx_pkts[USB_RX_PKT_QUEUE_CAP];
    uint32_t rx_pkt_head;
    uint32_t rx_pkt_count;

    uint32_t rx_fifo[USB_RX_FIFO_WORDS_CAP];
    uint32_t rx_fifo_head;
    uint32_t rx_fifo_count;

    /* Host / connection state */
    bool host_attached;
    bool host_reset_pending;
    bool device_ready;
    bool awaiting_reset_ack;
    uint32_t reset_epoch;
    uint32_t ready_epoch;
    bool irq_level;

    /* Pending URBs */
    UsbPendingUrb urbs[USB_MAX_URBS];
};

static uint32_t ep_effective_mps(uint8_t ep_num, uint32_t ctl)
{
    if (ep_num == 0) {
        return 64U >> (ctl & 3U);
    }
    return ctl & EPCTL_MPSIZ_MASK;
}

static uint32_t ep_in_xfrsiz(const UsbEndpointIn *ep)
{
    return ep->tsiz & EPTSIZ_XFRSIZ_MASK;
}

static void ep_in_set_xfrsiz(UsbEndpointIn *ep, uint32_t val)
{
    ep->tsiz = (ep->tsiz & ~EPTSIZ_XFRSIZ_MASK) | (val & EPTSIZ_XFRSIZ_MASK);
}

static uint32_t ep_in_pktcnt(const UsbEndpointIn *ep)
{
    return (ep->tsiz & EPTSIZ_PKTCNT_MASK) >> EPTSIZ_PKTCNT_SHIFT;
}

static void ep_in_set_pktcnt(UsbEndpointIn *ep, uint32_t val)
{
    ep->tsiz = (ep->tsiz & ~EPTSIZ_PKTCNT_MASK) |
               ((val << EPTSIZ_PKTCNT_SHIFT) & EPTSIZ_PKTCNT_MASK);
}

static uint32_t ep_in_fifo_avail(const UsbEndpointIn *ep)
{
    uint32_t xfr = ep_in_xfrsiz(ep);
    if (xfr <= ep->fifo_len) {
        return 0;
    }
    return xfr - ep->fifo_len;
}

static bool ep_in_mask_matches(const N0120UsbState *s, uint8_t idx)
{
    const UsbEndpointIn *ep = &s->ep_in[idx];
    uint32_t msk = s->diepmsk & (EPINT_XFRC | EPINT_EPD | EPINT_INEPNE);
    if (ep->intr & msk) {
        return true;
    }
    if ((s->diepempmsk & (1U << idx)) && (ep->intr & EPINT_TXFE)) {
        return true;
    }
    return false;
}

static bool ep_out_mask_matches(const N0120UsbState *s, uint8_t idx)
{
    const UsbEndpointOut *ep = &s->ep_out[idx];
    uint32_t msk = s->doepmsk & (EPINT_XFRC | EPINT_EPD | EPINT_STUP);
    return (ep->intr & msk) != 0;
}

static bool in_endpoints_irq_active(const N0120UsbState *s)
{
    for (uint8_t i = 0; i < USB_NUM_EPS; i++) {
        if ((s->daintmsk & (1U << i)) && ep_in_mask_matches(s, i)) {
            return true;
        }
    }
    return false;
}

static bool out_endpoints_irq_active(const N0120UsbState *s)
{
    for (uint8_t i = 0; i < USB_NUM_EPS; i++) {
        if ((s->daintmsk & (1U << (16 + i))) && ep_out_mask_matches(s, i)) {
            return true;
        }
    }
    return false;
}

static void update_interrupts(N0120UsbState *s)
{
    bool level = false;
    if (s->gahbcfg & GAHBCFG_GINTMSK) {
        bool otg_int = (s->gotgint & GOTGINT_SEDET) != 0;
        if (otg_int && (s->gintmsk & GINTSTS_OTGINT)) {
            level = true;
        }
        if (s->rx_pkt_count > 0 && (s->gintmsk & GINTSTS_RXFLVL)) {
            level = true;
        }
        if ((s->gintsts & s->gintmsk) & (GINTSTS_USBRST | GINTSTS_ENUMDNE | GINTSTS_SRQINT)) {
            level = true;
        }
        if (in_endpoints_irq_active(s) && (s->gintmsk & GINTSTS_IEPINT)) {
            level = true;
        }
        if (out_endpoints_irq_active(s) && (s->gintmsk & GINTSTS_OEPINT)) {
            level = true;
        }
    }
    if (s->irq_level != level) {
        s->irq_level = level;
        qemu_set_irq(s->irq, level ? 1 : 0);
    }
}

static void rx_fifo_clear(N0120UsbState *s)
{
    s->rx_pkt_head = 0;
    s->rx_pkt_count = 0;
    s->rx_fifo_head = 0;
    s->rx_fifo_count = 0;
}

static void rx_pkt_enqueue(N0120UsbState *s, bool is_setup, uint8_t ep,
                           const uint8_t *data, uint16_t len)
{
    if (s->rx_pkt_count >= USB_RX_PKT_QUEUE_CAP) {
        qemu_log_mask(LOG_GUEST_ERROR, "n0120-usb: RX packet queue full\n");
        return;
    }
    uint32_t tail = (s->rx_pkt_head + s->rx_pkt_count) % USB_RX_PKT_QUEUE_CAP;
    UsbRxPacket *pkt = &s->rx_pkts[tail];
    pkt->is_setup = is_setup;
    pkt->ep = ep;
    pkt->len = len;
    if (len > 0 && data) {
        memcpy(pkt->data, data, len);
    }
    s->rx_pkt_count++;
}

static void rx_word_enqueue(N0120UsbState *s, uint32_t word)
{
    if (s->rx_fifo_count >= USB_RX_FIFO_WORDS_CAP) {
        qemu_log_mask(LOG_GUEST_ERROR, "n0120-usb: RX word FIFO full\n");
        return;
    }
    uint32_t tail = (s->rx_fifo_head + s->rx_fifo_count) % USB_RX_FIFO_WORDS_CAP;
    s->rx_fifo[tail] = word;
    s->rx_fifo_count++;
}

static uint32_t rx_word_dequeue(N0120UsbState *s)
{
    if (s->rx_fifo_count == 0) {
        return 0;
    }
    uint32_t val = s->rx_fifo[s->rx_fifo_head];
    s->rx_fifo_head = (s->rx_fifo_head + 1) % USB_RX_FIFO_WORDS_CAP;
    s->rx_fifo_count--;
    return val;
}

static uint32_t format_grxsts(const UsbRxPacket *pkt)
{
    uint32_t pktsts = pkt->is_setup ? PKTSTS_SETUP_DATA_RX : PKTSTS_OUT_DATA_RX;
    return (uint32_t)(pkt->ep & 0xFU) |
           ((uint32_t)(pkt->len & 0x7FFU) << 4) |
           (pktsts << 17);
}

static void ep_in_flush(UsbEndpointIn *ep)
{
    ep->fifo_len = 0;
    ep->xfrc_pending = false;
}

static void ep_in_discard_for_new_setup(UsbEndpointIn *ep)
{
    ep->fifo_len = 0;
    ep->xfrc_pending = false;
    ep->ctl &= ~(EPCTL_EPENA | EPCTL_STALL);
    ep->tsiz = 0;
}

static void ep_out_clear_pending(UsbEndpointOut *ep)
{
    ep->pending_head = 0;
    ep->pending_count = 0;
}

static void urb_free_slot(UsbPendingUrb *u)
{
    g_free(u->out_data);
    g_free(u->in_buf);
    memset(u, 0, sizeof(*u));
}

static void abort_all_urbs(N0120UsbState *s, int32_t status)
{
    for (int i = 0; i < USB_MAX_URBS; i++) {
        UsbPendingUrb *u = &s->urbs[i];
        if (!u->active) {
            continue;
        }
        uint32_t seq = u->seqnum;
        urb_free_slot(u);
        if (s->usbip) {
            n0120_usbip_complete_urb(s->usbip, seq, status, NULL, 0);
        }
    }
}

static void ep_out_deliver(N0120UsbState *s, uint8_t ep_num,
                           const uint8_t *data, uint16_t len)
{
    UsbEndpointOut *ep = &s->ep_out[ep_num];
    uint32_t mps = ep_effective_mps(ep_num, ep->ctl);
    if (len > mps) {
        qemu_log_mask(LOG_GUEST_ERROR,
                      "n0120-usb: EP%u OUT packet %u > MPS %u, dropping\n",
                      ep_num, len, mps);
        return;
    }
    rx_pkt_enqueue(s, false, ep_num, data, len);
    update_interrupts(s);
}

static void ep_out_write(N0120UsbState *s, uint8_t ep_num,
                         const uint8_t *data, uint16_t len)
{
    UsbEndpointOut *ep = &s->ep_out[ep_num];
    bool active = (ep->ctl & EPCTL_USBAEP) != 0;
    bool nak = (ep->ctl & EPCTL_NAKSTS) != 0;
    if (!active || nak || ep->pending_count > 0) {
        if (ep->pending_count >= USB_EP_OUT_PENDING_CAP) {
            qemu_log_mask(LOG_GUEST_ERROR,
                          "n0120-usb: EP%u OUT pending queue full, dropping\n",
                          ep_num);
            return;
        }
        uint32_t tail = (ep->pending_head + ep->pending_count) % USB_EP_OUT_PENDING_CAP;
        UsbOutPendingPkt *p = &ep->pending[tail];
        p->len = MIN(len, (uint16_t)USB_MAX_PKT_BYTES);
        if (p->len > 0 && data) {
            memcpy(p->data, data, p->len);
        }
        ep->pending_count++;
        return;
    }
    ep_out_deliver(s, ep_num, data, len);
}

static void ep_out_flush_pending(N0120UsbState *s, uint8_t ep_num)
{
    UsbEndpointOut *ep = &s->ep_out[ep_num];
    while (ep->pending_count > 0 &&
           (ep->ctl & EPCTL_USBAEP) &&
           !(ep->ctl & EPCTL_NAKSTS)) {
        UsbOutPendingPkt *p = &ep->pending[ep->pending_head];
        uint16_t len = p->len;
        uint8_t buf[USB_MAX_PKT_BYTES];
        if (len > 0) {
            memcpy(buf, p->data, len);
        }
        ep->pending_head = (ep->pending_head + 1) % USB_EP_OUT_PENDING_CAP;
        ep->pending_count--;
        ep_out_deliver(s, ep_num, buf, len);
    }
}

static void ep_out_setup_packet_write(N0120UsbState *s, uint8_t ep_num,
                                      const uint8_t setup[8])
{
    UsbEndpointOut *ep = &s->ep_out[ep_num];
    ep_out_clear_pending(ep);
    ep->ctl &= ~EPCTL_STALL;
    if (!(ep->ctl & EPCTL_USBAEP)) {
        qemu_log_mask(LOG_GUEST_ERROR,
                      "n0120-usb: SETUP on inactive EP%u\n", ep_num);
        return;
    }
    rx_pkt_enqueue(s, true, ep_num, setup, 8);
    update_interrupts(s);
}

static bool ep_in_try_read(N0120UsbState *s, uint8_t ep_num,
                           uint8_t *out_buf, uint32_t *out_len)
{
    UsbEndpointIn *ep = &s->ep_in[ep_num];
    if (!(ep->ctl & EPCTL_USBAEP) || !(ep->ctl & EPCTL_EPENA) ||
        (ep->ctl & EPCTL_NAKSTS)) {
        return false;
    }
    uint32_t xfr = ep_in_xfrsiz(ep);
    if (ep->fifo_len < xfr) {
        return false;
    }

    uint32_t n = xfr;
    if (n > 0 && out_buf) {
        memcpy(out_buf, ep->fifo, n);
    }
    *out_len = n;

    if (n < ep->fifo_len) {
        memmove(ep->fifo, ep->fifo + n, ep->fifo_len - n);
    }
    ep->fifo_len -= n;

    uint32_t pktcnt = ep_in_pktcnt(ep);
    if (pktcnt > 0) {
        ep_in_set_pktcnt(ep, pktcnt - 1);
    }

    if (ep->fifo_len == 0) {
        ep_in_set_xfrsiz(ep, 0);
        ep_in_set_pktcnt(ep, 0);
        ep->intr |= EPINT_TXFE;
        if (ep->intr & EPINT_XFRC) {
            ep->xfrc_pending = true;
        } else {
            ep->intr |= EPINT_XFRC;
        }
        ep->ctl &= ~EPCTL_EPENA;
    }

    update_interrupts(s);
    return true;
}

static void process_ep_urbs(N0120UsbState *s, uint8_t ep_num)
{
    for (int i = 0; i < USB_MAX_URBS; i++) {
        UsbPendingUrb *u = &s->urbs[i];
        if (!u->active || u->held_for_ready || u->ep_num != ep_num) {
            continue;
        }

        bool stalled = ((s->ep_in[ep_num].ctl & EPCTL_STALL) != 0) ||
                       ((s->ep_out[ep_num].ctl & EPCTL_STALL) != 0);
        if (stalled) {
            uint32_t seq = u->seqnum;
            urb_free_slot(u);
            if (s->usbip) {
                n0120_usbip_complete_urb(s->usbip, seq, USBIP_EPIPE, NULL, 0);
            }
            continue;
        }

        if (u->has_setup && !u->dir_in) {
            /* Control OUT: waiting for status-stage IN ZLP */
            uint8_t tmp[USB_MAX_PKT_BYTES];
            uint32_t n = 0;
            if (ep_in_try_read(s, ep_num, tmp, &n)) {
                uint32_t seq = u->seqnum;
                urb_free_slot(u);
                if (s->usbip) {
                    n0120_usbip_complete_urb(s->usbip, seq, 0, NULL, 0);
                }
            }
        } else if (u->has_setup && u->dir_in) {
            /* Control IN: either status-stage ZLP (len == 0) or data stage */
            uint32_t mps = MAX(8U, ep_effective_mps(ep_num, s->ep_in[ep_num].ctl));
            bool done = false;
            if (u->len == 0) {
                uint8_t tmp[USB_MAX_PKT_BYTES];
                uint32_t n = 0;
                if (ep_in_try_read(s, ep_num, tmp, &n)) {
                    done = true;
                }
            } else {
                uint8_t chunk[USB_MAX_PKT_BYTES];
                uint32_t n = 0;
                while (!done && u->in_len < u->len &&
                       ep_in_try_read(s, ep_num, chunk, &n)) {
                    uint32_t copy = MIN(n, u->len - u->in_len);
                    if (copy > 0) {
                        memcpy(u->in_buf + u->in_len, chunk, copy);
                        u->in_len += copy;
                    }
                    if (n < mps) {
                        done = true;
                    }
                }
                if (u->in_len >= u->len) {
                    done = true;
                }
            }
            if (done) {
                uint32_t seq = u->seqnum;
                uint32_t actual = MIN(u->in_len, u->len);
                uint32_t wanted = u->len;
                uint8_t *buf = u->in_buf;
                u->in_buf = NULL;
                urb_free_slot(u);
                if (seq & 0x80000000U) {
                    /*
                     * Internal USB/IP probe: enqueue the status-stage OUT ZLP
                     * before n0120_usbip_complete_urb(), because the latter
                     * synchronously sends OP_REP_IMPORT and lets the host
                     * submit its first URB immediately.
                     */
                    if (wanted > 0) {
                        ep_out_write(s, ep_num, NULL, 0);
                    }
                    if (s->usbip) {
                        n0120_usbip_complete_urb(s->usbip, seq, 0, buf, actual);
                    }
                } else {
                    /* Fix 5: deliver data to host BEFORE sending status-stage OUT ZLP */
                    if (s->usbip) {
                        n0120_usbip_complete_urb(s->usbip, seq, 0, buf, actual);
                    }
                    if (wanted > 0) {
                        ep_out_write(s, ep_num, NULL, 0);
                    }
                }
                g_free(buf);
            }
        } else if (!u->has_setup && u->dir_in) {
            /* Bulk / Interrupt / Isoc IN */
            uint32_t mps = MAX(8U, ep_effective_mps(ep_num, s->ep_in[ep_num].ctl));
            bool done = false;
            uint8_t chunk[USB_MAX_PKT_BYTES];
            uint32_t n = 0;
            while (!done && u->in_len < u->len &&
                   ep_in_try_read(s, ep_num, chunk, &n)) {
                uint32_t copy = MIN(n, u->len - u->in_len);
                if (copy > 0) {
                    memcpy(u->in_buf + u->in_len, chunk, copy);
                    u->in_len += copy;
                }
                if (n < mps) {
                    done = true;
                }
            }
            if (u->len == 0 && ep_in_try_read(s, ep_num, chunk, &n)) {
                done = true;
            }
            if (u->in_len >= u->len && u->len > 0) {
                done = true;
            }
            if (done) {
                uint32_t seq = u->seqnum;
                uint32_t actual = MIN(u->in_len, u->len);
                uint8_t *buf = u->in_buf;
                u->in_buf = NULL;
                urb_free_slot(u);
                if (s->usbip) {
                    n0120_usbip_complete_urb(s->usbip, seq, 0, buf, actual);
                }
                g_free(buf);
            }
        }
    }
}

static void dispatch_urb_now(N0120UsbState *s, UsbPendingUrb *u)
{
    uint8_t ep_num = u->ep_num;
    u->held_for_ready = false;

    if (u->has_setup) {
        s->ep_in[ep_num].ctl &= ~EPCTL_STALL;
        s->ep_out[ep_num].ctl &= ~EPCTL_STALL;
        ep_in_discard_for_new_setup(&s->ep_in[ep_num]);
        ep_out_setup_packet_write(s, ep_num, u->setup);
        if (!u->dir_in) {
            if (u->out_data && u->len > 0) {
                uint32_t mps = MAX(8U, ep_effective_mps(ep_num, s->ep_out[ep_num].ctl));
                for (uint32_t off = 0; off < u->len; off += mps) {
                    uint16_t chunk_len = (uint16_t)MIN(mps, u->len - off);
                    ep_out_write(s, ep_num, u->out_data + off, chunk_len);
                }
            }
            process_ep_urbs(s, ep_num);
        } else {
            process_ep_urbs(s, ep_num);
        }
    } else if (!u->dir_in) {
        /* Bulk / Interrupt / Isoc OUT */
        if (u->len == 0) {
            ep_out_write(s, ep_num, NULL, 0);
        } else {
            uint32_t mps = MAX(8U, ep_effective_mps(ep_num, s->ep_out[ep_num].ctl));
            for (uint32_t off = 0; off < u->len; off += mps) {
                uint16_t chunk_len = (uint16_t)MIN(mps, u->len - off);
                ep_out_write(s, ep_num, u->out_data + off, chunk_len);
            }
        }
        uint32_t seq = u->seqnum;
        uint32_t len = u->len;
        urb_free_slot(u);
        if (s->usbip) {
            n0120_usbip_complete_urb(s->usbip, seq, 0, NULL, len);
        }
    } else {
        /* Bulk / Interrupt / Isoc IN */
        process_ep_urbs(s, ep_num);
    }
}

static void ep_in_submit_data(N0120UsbState *s, uint8_t ep_num, uint32_t word)
{
    UsbEndpointIn *ep = &s->ep_in[ep_num];
    uint32_t avail = ep_in_fifo_avail(ep);
    uint32_t take = MIN(avail, 4U);
    if (ep->fifo_len + take > USB_EP_TX_FIFO_CAP) {
        take = USB_EP_TX_FIFO_CAP - ep->fifo_len;
    }
    for (uint32_t i = 0; i < take; i++) {
        ep->fifo[ep->fifo_len++] = (uint8_t)((word >> (8U * i)) & 0xFFU);
    }
    uint32_t xfr = ep_in_xfrsiz(ep);
    bool has_pkt = (ep->fifo_len >= xfr);
    if (has_pkt) {
        ep->intr &= ~EPINT_TXFE;
    } else {
        ep->intr |= EPINT_TXFE;
    }
    if (has_pkt) {
        process_ep_urbs(s, ep_num);
    }
    update_interrupts(s);
}

static void host_reset_internal(N0120UsbState *s)
{
    s->device_ready = false;
    s->awaiting_reset_ack = true;
    s->reset_epoch++;

    if (s->gccfg & GCCFG_VBDEN) {
        s->gintsts |= GINTSTS_SRQINT;
    }
    s->gintsts |= GINTSTS_USBRST | GINTSTS_ENUMDNE;
    update_interrupts(s);
}

static void drop_from_bus(N0120UsbState *s)
{
    bool was_ready = s->device_ready;
    s->device_ready = false;
    s->awaiting_reset_ack = false;
    s->reset_epoch++;
    if (s->ready_timer) {
        timer_del(s->ready_timer);
    }
    abort_all_urbs(s, USBIP_ECONNRESET);
    if (was_ready && s->host_attached && s->usbip) {
        n0120_usbip_device_reset(s->usbip);
    }
}

static void n0120_usb_ready_timer_cb(void *opaque)
{
    N0120UsbState *s = opaque;
    if (s->ready_epoch != s->reset_epoch || (s->dctl & DCTL_SDIS)) {
        return;
    }
    s->device_ready = true;
    for (int i = 0; i < USB_MAX_URBS; i++) {
        UsbPendingUrb *u = &s->urbs[i];
        if (u->active && u->held_for_ready) {
            dispatch_urb_now(s, u);
        }
    }
}

static void check_reset_handled(N0120UsbState *s)
{
    if (s->awaiting_reset_ack &&
        !(s->gintsts & (GINTSTS_USBRST | GINTSTS_ENUMDNE))) {
        s->awaiting_reset_ack = false;
        s->ready_epoch = s->reset_epoch;
        if (s->ready_timer) {
            timer_mod(s->ready_timer,
                      qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL) + USB_RESET_RECOVERY_NS);
        }
    }
}

static uint32_t ep_in_read(N0120UsbState *s, uint8_t idx, hwaddr reg)
{
    UsbEndpointIn *ep = &s->ep_in[idx];
    switch (reg) {
    case 0x00:
        return idx == 0 ? (ep->ctl | EPCTL_USBAEP) : ep->ctl;
    case 0x08:
        return ep->intr;
    case 0x10:
        return ep->tsiz;
    case 0x14:
        return ep->dma;
    case 0x18:
        return (ep_in_fifo_avail(ep) + 3U) / 4U;
    default:
        return 0;
    }
}

static void ep_in_write(N0120UsbState *s, uint8_t idx, hwaddr reg, uint32_t val)
{
    UsbEndpointIn *ep = &s->ep_in[idx];
    switch (reg) {
    case 0x00: {
        uint32_t old_ctl = ep->ctl;
        uint32_t keep_ro = old_ctl & EPCTL_NAKSTS;
        uint32_t wr_mask = EPCTL_MPSIZ_MASK | EPCTL_USBAEP | EPCTL_EPTYP_MASK |
                           EPCTL_STALL | (0xFU << 22);
        uint32_t new_ctl = (old_ctl & ~wr_mask) | (val & wr_mask) | keep_ro;
        if (idx == 0) {
            new_ctl |= EPCTL_USBAEP;
        }
        if (val & EPCTL_EPENA) {
            new_ctl |= EPCTL_EPENA;
        }
        if (val & EPCTL_CNAK) {
            new_ctl &= ~EPCTL_NAKSTS;
        }
        if (val & EPCTL_SNAK) {
            new_ctl |= EPCTL_NAKSTS;
            ep->intr |= EPINT_INEPNE;
        }
        ep->ctl = new_ctl;

        if ((val & EPCTL_STALL) && !(old_ctl & EPCTL_STALL)) {
            process_ep_urbs(s, idx);
        }
        if (val & EPCTL_CNAK) {
            uint32_t xfr = ep_in_xfrsiz(ep);
            if ((ep->ctl & EPCTL_EPENA) && ep->fifo_len >= xfr) {
                process_ep_urbs(s, idx);
            }
        }
        if (val & EPCTL_EPENA) {
            uint32_t xfr = ep_in_xfrsiz(ep);
            if (ep->fifo_len < xfr) {
                ep->intr |= EPINT_TXFE;
            } else {
                ep->intr &= ~EPINT_TXFE;
            }
            if (ep->fifo_len > 0 || xfr == 0) {
                process_ep_urbs(s, idx);
            }
        }
        update_interrupts(s);
        break;
    }
    case 0x08:
        ep->intr &= ~(val & DIEPINT_W1C_MASK);
        if (ep->xfrc_pending && !(ep->intr & EPINT_XFRC)) {
            ep->xfrc_pending = false;
            ep->intr |= EPINT_XFRC;
        }
        update_interrupts(s);
        break;
    case 0x10:
        ep->tsiz = val;
        break;
    case 0x14:
        ep->dma = val;
        break;
    default:
        break;
    }
}

static uint32_t ep_out_read(N0120UsbState *s, uint8_t idx, hwaddr reg)
{
    UsbEndpointOut *ep = &s->ep_out[idx];
    switch (reg) {
    case 0x00:
        return idx == 0 ? (ep->ctl | EPCTL_USBAEP | EPCTL_EPENA) : ep->ctl;
    case 0x08:
        return ep->intr;
    case 0x10:
        return ep->tsiz;
    case 0x14:
        return ep->dma;
    default:
        return 0;
    }
}

static void ep_out_write_reg(N0120UsbState *s, uint8_t idx, hwaddr reg, uint32_t val)
{
    UsbEndpointOut *ep = &s->ep_out[idx];
    switch (reg) {
    case 0x00: {
        uint32_t old_ctl = ep->ctl;
        uint32_t keep_ro = old_ctl & EPCTL_NAKSTS;
        uint32_t wr_mask = EPCTL_MPSIZ_MASK | EPCTL_USBAEP | EPCTL_EPTYP_MASK |
                           (1U << 20) | EPCTL_STALL;
        uint32_t new_ctl = (old_ctl & ~wr_mask) | (val & wr_mask) | keep_ro;
        if (idx == 0) {
            new_ctl |= EPCTL_USBAEP | EPCTL_EPENA;
        }
        if (val & EPCTL_EPENA) {
            new_ctl |= EPCTL_EPENA;
        }
        if (val & EPCTL_CNAK) {
            new_ctl &= ~EPCTL_NAKSTS;
        }
        if (val & EPCTL_SNAK) {
            new_ctl |= EPCTL_NAKSTS;
        }
        ep->ctl = new_ctl;

        if ((val & EPCTL_STALL) && !(old_ctl & EPCTL_STALL)) {
            process_ep_urbs(s, idx);
        }
        if ((val & EPCTL_CNAK) || (val & EPCTL_EPENA)) {
            ep_out_flush_pending(s, idx);
        }
        update_interrupts(s);
        break;
    }
    case 0x08:
        ep->intr &= ~(val & DOEPINT_W1C_MASK);
        update_interrupts(s);
        break;
    case 0x10:
        ep->tsiz = val;
        break;
    case 0x14:
        ep->dma = val;
        break;
    default:
        break;
    }
}

static uint64_t n0120_usb_read(void *opaque, hwaddr offset, unsigned size)
{
    N0120UsbState *s = opaque;

    if (offset >= REG_FIFO_BASE && offset < REG_FIFO_END) {
        if (offset < 0x2000) {
            return rx_word_dequeue(s);
        }
        return 0;
    }

    if (offset >= REG_DIEP_BASE && offset < REG_DIEP_BASE + 0x20U * USB_NUM_EPS) {
        uint8_t idx = (uint8_t)((offset - REG_DIEP_BASE) / 0x20U);
        hwaddr reg = (offset - REG_DIEP_BASE) % 0x20U;
        return ep_in_read(s, idx, reg);
    }

    if (offset >= REG_DOEP_BASE && offset < REG_DOEP_BASE + 0x20U * USB_NUM_EPS) {
        uint8_t idx = (uint8_t)((offset - REG_DOEP_BASE) / 0x20U);
        hwaddr reg = (offset - REG_DOEP_BASE) % 0x20U;
        return ep_out_read(s, idx, reg);
    }

    if (offset >= REG_DIEPTXF1 && offset < REG_DIEPTXF1 + 4U * (USB_NUM_EPS - 1)) {
        uint8_t idx = (uint8_t)((offset - REG_DIEPTXF1) / 4U);
        return s->dieptxf[idx];
    }

    switch (offset) {
    case REG_GOTGCTL:
        return s->gotgctl | GOTGCTL_CIDSTS;
    case REG_GOTGINT:
        return s->gotgint;
    case REG_GAHBCFG:
        return s->gahbcfg;
    case REG_GUSBCFG:
        return s->gusbcfg;
    case REG_GRSTCTL:
        return (s->grstctl & ~GRSTCTL_CSRST) | GRSTCTL_AHBIDL;
    case REG_GINTSTS: {
        uint32_t v = s->gintsts & ~(GINTSTS_OTGINT | GINTSTS_RXFLVL |
                                    GINTSTS_IEPINT | GINTSTS_OEPINT | 1U);
        if (s->gotgint & GOTGINT_SEDET) {
            v |= GINTSTS_OTGINT;
        }
        if (s->rx_pkt_count > 0) {
            v |= GINTSTS_RXFLVL;
        }
        if (in_endpoints_irq_active(s)) {
            v |= GINTSTS_IEPINT;
        }
        if (out_endpoints_irq_active(s)) {
            v |= GINTSTS_OEPINT;
        }
        return v;
    }
    case REG_GINTMSK:
        return s->gintmsk;
    case REG_GRXSTSR:
        if (s->rx_pkt_count == 0) {
            return 0;
        }
        return format_grxsts(&s->rx_pkts[s->rx_pkt_head]);
    case REG_GRXSTSP: {
        if (s->rx_pkt_count == 0) {
            return 0;
        }
        UsbRxPacket pkt = s->rx_pkts[s->rx_pkt_head];
        s->rx_pkt_head = (s->rx_pkt_head + 1) % USB_RX_PKT_QUEUE_CAP;
        s->rx_pkt_count--;

        uint32_t words = (pkt.len + 3U) / 4U;
        for (uint32_t w = 0; w < words; w++) {
            uint32_t word = 0;
            for (uint32_t b = 0; b < 4; b++) {
                uint32_t off = w * 4U + b;
                if (off < pkt.len) {
                    word |= (uint32_t)pkt.data[off] << (8U * b);
                }
            }
            rx_word_enqueue(s, word);
        }

        UsbEndpointOut *ep = &s->ep_out[pkt.ep];
        if (pkt.len > 0) {
            ep->intr |= EPINT_XFRC;
        }
        if (pkt.is_setup) {
            ep->intr |= EPINT_STUP | EPINT_STPKTRX;
        }
        update_interrupts(s);
        return format_grxsts(&pkt);
    }
    case REG_GRXFSIZ:
        return s->grxfsiz;
    case REG_DIEPTXF0:
        return s->dieptxf0;
    case REG_GCCFG:
        return s->gccfg;
    case REG_CID:
        return s->cid;
    case REG_GSNPSID:
        return s->gsnpsid;
    case REG_GLPMCFG:
        return s->glpmcfg;
    case REG_DCFG:
        return s->dcfg;
    case REG_DCTL:
        return s->dctl;
    case REG_DSTS:
        return (s->dsts & ~DSTS_ENUMSPD_MASK) | DSTS_ENUMSPD_FS_HS;
    case REG_DIEPMSK:
        return s->diepmsk;
    case REG_DOEPMSK:
        return s->doepmsk;
    case REG_DAINT: {
        uint32_t v = 0;
        for (uint8_t i = 0; i < USB_NUM_EPS; i++) {
            if (ep_in_mask_matches(s, i)) {
                v |= (1U << i);
            }
            if (ep_out_mask_matches(s, i)) {
                v |= (1U << (16 + i));
            }
        }
        return v;
    }
    case REG_DAINTMSK:
        return s->daintmsk;
    case REG_DVBUSDIS:
        return s->dvbusdis;
    case REG_DVBUSPULSE:
        return s->dvbuspulse;
    case REG_DTHRCTL:
        return s->dthrctl;
    case REG_DIEPEMPMSK:
        return s->diepempmsk;
    case REG_DEACHINT:
        return s->deachint;
    case REG_DEACHMSK:
        return s->deachmsk;
    case REG_DIEPEACHMSK1:
        return s->diepeachmsk1;
    case REG_DOEPEACHMSK1:
        return s->doepeachmsk1;
    case REG_PCGCCTL:
        return s->pcgcctl;
    default:
        return 0;
    }
}

static void n0120_usb_write(void *opaque, hwaddr offset, uint64_t value,
                            unsigned size)
{
    N0120UsbState *s = opaque;
    uint32_t val = (uint32_t)value;

    if (offset >= REG_FIFO_BASE && offset < REG_FIFO_END) {
        uint8_t ep_num = (uint8_t)((offset - REG_FIFO_BASE) / 0x1000U);
        if (ep_num < USB_NUM_EPS) {
            ep_in_submit_data(s, ep_num, val);
        }
        return;
    }

    if (offset >= REG_DIEP_BASE && offset < REG_DIEP_BASE + 0x20U * USB_NUM_EPS) {
        uint8_t idx = (uint8_t)((offset - REG_DIEP_BASE) / 0x20U);
        hwaddr reg = (offset - REG_DIEP_BASE) % 0x20U;
        ep_in_write(s, idx, reg, val);
        return;
    }

    if (offset >= REG_DOEP_BASE && offset < REG_DOEP_BASE + 0x20U * USB_NUM_EPS) {
        uint8_t idx = (uint8_t)((offset - REG_DOEP_BASE) / 0x20U);
        hwaddr reg = (offset - REG_DOEP_BASE) % 0x20U;
        ep_out_write_reg(s, idx, reg, val);
        return;
    }

    if (offset >= REG_DIEPTXF1 && offset < REG_DIEPTXF1 + 4U * (USB_NUM_EPS - 1)) {
        uint8_t idx = (uint8_t)((offset - REG_DIEPTXF1) / 4U);
        s->dieptxf[idx] = val;
        return;
    }

    switch (offset) {
    case REG_GOTGCTL:
        s->gotgctl = val;
        break;
    case REG_GOTGINT:
        s->gotgint &= ~(val & GOTGINT_W1C_MASK);
        update_interrupts(s);
        break;
    case REG_GAHBCFG:
        s->gahbcfg = val;
        update_interrupts(s);
        break;
    case REG_GUSBCFG:
        s->gusbcfg = val;
        if (val & GUSBCFG_FHMOD) {
            qemu_log_mask(LOG_UNIMP, "n0120-usb: Host mode unsupported\n");
        }
        break;
    case REG_GRSTCTL:
        if (val & GRSTCTL_RXFFLSH) {
            rx_fifo_clear(s);
        }
        if (val & GRSTCTL_TXFFLSH) {
            uint32_t idx = (val & GRSTCTL_TXFNUM_MASK) >> GRSTCTL_TXFNUM_SHIFT;
            if (idx == USB_ALL_TX_FIFOS_FLUSH) {
                for (uint8_t i = 0; i < USB_NUM_EPS; i++) {
                    ep_in_flush(&s->ep_in[i]);
                }
            } else if (idx < USB_NUM_EPS) {
                ep_in_flush(&s->ep_in[idx]);
            }
        }
        /* CSRST / PSRST / RXFFLSH / TXFFLSH self-clear immediately */
        s->grstctl = (val & ~(GRSTCTL_CSRST | GRSTCTL_PSRST |
                              GRSTCTL_RXFFLSH | GRSTCTL_TXFFLSH)) |
                     GRSTCTL_AHBIDL;
        break;
    case REG_GINTSTS:
        s->gintsts &= ~(val & GINTSTS_W1C_MASK);
        update_interrupts(s);
        check_reset_handled(s);
        break;
    case REG_GINTMSK:
        s->gintmsk = val;
        update_interrupts(s);
        break;
    case REG_GRXFSIZ:
        s->grxfsiz = val & 0xFFFFU;
        break;
    case REG_DIEPTXF0:
        s->dieptxf0 = val;
        break;
    case REG_GCCFG:
        s->gccfg = val;
        break;
    case REG_CID:
        s->cid = val;
        break;
    case REG_GLPMCFG:
        s->glpmcfg = val;
        break;
    case REG_DCFG:
        s->dcfg = val;
        break;
    case REG_DCTL: {
        bool old_sdis = (s->dctl & DCTL_SDIS) != 0;
        bool new_sdis = (val & DCTL_SDIS) != 0;
        s->dctl = val;
        if (old_sdis && !new_sdis) {
            if (s->host_reset_pending || s->host_attached) {
                s->host_reset_pending = false;
                host_reset_internal(s);
            }
        } else if (!old_sdis && new_sdis) {
            drop_from_bus(s);
        }
        break;
    }
    case REG_DIEPMSK:
        s->diepmsk = val;
        update_interrupts(s);
        break;
    case REG_DOEPMSK:
        s->doepmsk = val;
        update_interrupts(s);
        break;
    case REG_DAINTMSK:
        s->daintmsk = val;
        update_interrupts(s);
        break;
    case REG_DVBUSDIS:
        s->dvbusdis = val & 0xFFFFU;
        break;
    case REG_DVBUSPULSE:
        s->dvbuspulse = val & 0xFFFFU;
        break;
    case REG_DTHRCTL:
        s->dthrctl = val;
        break;
    case REG_DIEPEMPMSK:
        s->diepempmsk = val;
        update_interrupts(s);
        break;
    case REG_DEACHINT:
        s->deachint &= ~val;
        break;
    case REG_DEACHMSK:
        s->deachmsk = val;
        break;
    case REG_DIEPEACHMSK1:
        s->diepeachmsk1 = val;
        break;
    case REG_DOEPEACHMSK1:
        s->doepeachmsk1 = val;
        break;
    case REG_PCGCCTL:
        s->pcgcctl = val;
        break;
    default:
        break;
    }
}

static const MemoryRegionOps n0120_usb_ops = {
    .read = n0120_usb_read,
    .write = n0120_usb_write,
    .endianness = DEVICE_NATIVE_ENDIAN,
    .valid = {
        .min_access_size = 1,
        .max_access_size = 8,
    },
    .impl = {
        .min_access_size = 4,
        .max_access_size = 4,
    },
};

/* Public / USB-IP callbacks */

void n0120_usb_set_plugged(DeviceState *dev, bool plugged)
{
    N0120UsbState *s = N0120_USB(dev);
    s->usb_plugged = plugged;

    if (plugged) {
        s->gotgctl |= GOTGCTL_BSVLD | GOTGCTL_ASVLD;
        s->gotgint &= ~GOTGINT_SEDET;
        s->host_attached = true;
        if (s->gccfg & GCCFG_VBDEN) {
            s->gintsts |= GINTSTS_SRQINT;
        }
        if (s->usbip) {
            n0120_usbip_set_attached(s->usbip, true);
        }
        update_interrupts(s);
    } else {
        s->gotgctl &= ~(GOTGCTL_BSVLD | GOTGCTL_ASVLD);
        if (s->gccfg & GCCFG_VBDEN) {
            s->gotgint |= GOTGINT_SEDET;
        }
        drop_from_bus(s);
        if (s->usbip) {
            n0120_usbip_set_attached(s->usbip, false);
        }
        update_interrupts(s);
    }
}

bool n0120_usb_is_ready(N0120UsbState *usb)
{
    return usb->usb_plugged && !(usb->dctl & DCTL_SDIS);
}

uint32_t n0120_usb_get_speed(N0120UsbState *usb)
{
    (void)usb;
    return N0120_USB_SPEED_FULL;
}

void n0120_usb_host_reset(N0120UsbState *usb)
{
    usb->host_attached = true;
    if (usb->dctl & DCTL_SDIS) {
        usb->host_reset_pending = true;
        return;
    }
    host_reset_internal(usb);
}

int n0120_usb_submit_urb(N0120UsbState *usb, uint32_t seqnum,
                         uint8_t ep_num, bool dir_in, uint8_t xfer_type,
                         const uint8_t setup[8], bool has_setup,
                         const uint8_t *out_data, uint32_t len)
{
    if (ep_num >= USB_NUM_EPS) {
        return -1;
    }

    UsbPendingUrb *slot = NULL;
    for (int i = 0; i < USB_MAX_URBS; i++) {
        if (!usb->urbs[i].active) {
            slot = &usb->urbs[i];
            break;
        }
    }
    if (!slot) {
        qemu_log_mask(LOG_GUEST_ERROR, "n0120-usb: URB table full\n");
        return -1;
    }

    memset(slot, 0, sizeof(*slot));
    slot->active = true;
    slot->seqnum = seqnum;
    slot->ep_num = ep_num;
    slot->dir_in = dir_in;
    slot->xfer_type = xfer_type;
    slot->has_setup = has_setup;
    slot->len = len;
    if (has_setup && setup) {
        memcpy(slot->setup, setup, 8);
    }
    if (!dir_in && out_data && len > 0) {
        slot->out_data = g_memdup2(out_data, len);
    }
    if (dir_in && len > 0) {
        slot->in_buf = g_malloc0(len);
    }

    if (!n0120_usb_is_ready(usb) || !usb->device_ready) {
        slot->held_for_ready = true;
        return 0;
    }

    dispatch_urb_now(usb, slot);
    return 0;
}

void n0120_usb_cancel_urb(N0120UsbState *usb, uint32_t seqnum)
{
    for (int i = 0; i < USB_MAX_URBS; i++) {
        if (usb->urbs[i].active && usb->urbs[i].seqnum == seqnum) {
            urb_free_slot(&usb->urbs[i]);
            return;
        }
    }
}

/* QOM / SysBusDevice lifecycle */

static void n0120_usb_reset_state(N0120UsbState *s)
{
    drop_from_bus(s);
    s->host_reset_pending = false;

    s->gotgctl = GOTGCTL_CIDSTS;
    if (s->usb_plugged) {
        s->gotgctl |= GOTGCTL_BSVLD | GOTGCTL_ASVLD;
    }
    s->gotgint = 0;
    s->gahbcfg = 0;
    s->gusbcfg = 0x00001400;
    s->grstctl = GRSTCTL_AHBIDL;
    s->gintsts = 0x04000020;
    s->gintmsk = 0;
    s->grxfsiz = 0;
    s->dieptxf0 = 0x02000200;
    s->gccfg = 0;
    s->cid = 0x00002300;
    s->gsnpsid = 0x4F54310A;
    s->glpmcfg = 0;
    for (uint8_t i = 0; i < USB_NUM_EPS - 1; i++) {
        s->dieptxf[i] = 0x02000000U | (0x200U * (i + 2U));
    }

    s->dcfg = 0x02200000;
    s->dctl = DCTL_SDIS;
    s->dsts = 0x00000010 | DSTS_ENUMSPD_FS_HS;
    s->diepmsk = 0;
    s->doepmsk = 0;
    s->daintmsk = 0;
    s->dvbusdis = 0x17D7;
    s->dvbuspulse = 0x5B8;
    s->dthrctl = 0;
    s->diepempmsk = 0;
    s->deachint = 0;
    s->deachmsk = 0;
    s->diepeachmsk1 = 0;
    s->doepeachmsk1 = 0;
    s->pcgcctl = 0x200B8000;

    rx_fifo_clear(s);
    for (uint8_t i = 0; i < USB_NUM_EPS; i++) {
        memset(&s->ep_in[i], 0, sizeof(s->ep_in[i]));
        memset(&s->ep_out[i], 0, sizeof(s->ep_out[i]));
        s->ep_in[i].intr = EPINT_TXFE;
        if (i == 0) {
            s->ep_in[i].ctl = EPCTL_USBAEP;
            s->ep_out[i].ctl = EPCTL_USBAEP | EPCTL_EPENA;
        }
    }

    if (s->usb_plugged) {
        s->gotgctl |= GOTGCTL_BSVLD | GOTGCTL_ASVLD;
        s->gotgint &= ~GOTGINT_SEDET;
        s->host_attached = true;
    }
    if (s->usbip) {
        n0120_usbip_device_reset(s->usbip);
    }

    update_interrupts(s);
}

static void n0120_usb_reset(DeviceState *dev)
{
    N0120UsbState *s = N0120_USB(dev);
    n0120_usb_reset_state(s);
}

static void n0120_usb_init(Object *obj)
{
    N0120UsbState *s = N0120_USB(obj);
    SysBusDevice *sbd = SYS_BUS_DEVICE(obj);

    memory_region_init_io(&s->iomem, obj, &n0120_usb_ops, s,
                          TYPE_N0120_USB, USB_OTG_MMIO_SIZE);
    sysbus_init_mmio(sbd, &s->iomem);
    sysbus_init_irq(sbd, &s->irq);
}

static void n0120_usb_realize(DeviceState *dev, Error **errp)
{
    N0120UsbState *s = N0120_USB(dev);
    (void)errp;

    s->ready_timer = timer_new_ns(QEMU_CLOCK_VIRTUAL, n0120_usb_ready_timer_cb, s);
    s->usbip = n0120_usbip_init(s, s->usbip_port);
    n0120_usb_reset_state(s);
    if (s->usb_plugged) {
        s->gotgctl |= GOTGCTL_BSVLD | GOTGCTL_ASVLD;
        s->gotgint &= ~GOTGINT_SEDET;
        s->host_attached = true;
        if (s->usbip) {
            n0120_usbip_set_attached(s->usbip, true);
        }
    }
}

static void n0120_usb_unrealize(DeviceState *dev)
{
    N0120UsbState *s = N0120_USB(dev);

    abort_all_urbs(s, USBIP_ECONNRESET);
    if (s->ready_timer) {
        timer_free(s->ready_timer);
        s->ready_timer = NULL;
    }
    if (s->usbip) {
        n0120_usbip_destroy(s->usbip);
        s->usbip = NULL;
    }
}

static const Property n0120_usb_properties[] = {
    DEFINE_PROP_BOOL("usb-plugged", N0120UsbState, usb_plugged, false),
    DEFINE_PROP_UINT16("usbip-port", N0120UsbState, usbip_port, 3240),
};

static void n0120_usb_class_init(ObjectClass *klass, const void *data)
{
    DeviceClass *dc = DEVICE_CLASS(klass);
    (void)data;

    dc->realize = n0120_usb_realize;
    dc->unrealize = n0120_usb_unrealize;
    device_class_set_legacy_reset(dc, n0120_usb_reset);
    device_class_set_props(dc, n0120_usb_properties);
}

static const TypeInfo n0120_usb_info = {
    .name = TYPE_N0120_USB,
    .parent = TYPE_SYS_BUS_DEVICE,
    .instance_size = sizeof(N0120UsbState),
    .instance_init = n0120_usb_init,
    .class_init = n0120_usb_class_init,
};

static void n0120_usb_register_types(void)
{
    type_register_static(&n0120_usb_info);
}

type_init(n0120_usb_register_types)
