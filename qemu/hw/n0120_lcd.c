/*
 * NumWorks N0120 ST7789V LCD controller (16-bit 8080 FMC bus).
 *
 * Offset <  0x20000 (RS=0): command writes, status/ID reads return 0.
 * Offset >= 0x20000 (RS=1): GRAM pixel data & command parameters, with a
 * 32-bit burst fast-path (2 RGB565 pixels per MMIO write) and zero atomic fences.
 *
 * Includes:
 *   - 60 Hz TE signal on PB1 (1/16 high, 15/16 low via QEMUTimer)
 *   - Native 320x240 QemuConsole (GraphicHwOps)
 *   - Built-in loopback TCP frontend (127.0.0.1:<frontend-port>, default 4444)
 *     on QEMU's main loop via qemu_set_fd_handler.
 *
 * SPDX-License-Identifier: MIT
 */

#include "qemu/osdep.h"
#include "qapi/error.h"
#include "hw/core/qdev-properties.h"
#include "hw/core/sysbus.h"
#include "qemu/main-loop.h"
#include "qemu/module.h"
#include "qemu/sockets.h"
#include "qemu/timer.h"
#include "ui/console.h"
#include "n0120.h"

#define LCD_PHYS_W      240
#define LCD_PHYS_H      320
#define LCD_LOG_W       320
#define LCD_LOG_H       240
#define LCD_RGB_BYTES   (LCD_LOG_W * LCD_LOG_H * 3)
#define LCD_TX_BUF_SIZE (5 + LCD_RGB_BYTES)
#define LCD_MAX_CLIENTS 8

#define TE_HIGH_NS      (1000000000LL / (60 * 16))
#define TE_LOW_NS       ((1000000000LL * 15) / (60 * 16))

DECLARE_INSTANCE_CHECKER(N0120LcdState, N0120_LCD, TYPE_N0120_LCD)

typedef struct N0120FrontendClient {
    int fd;
    char rx_buf[256];
    size_t rx_len;
    uint8_t *tx_buf;
    size_t tx_len;
    size_t tx_off;
    N0120LcdState *lcd;
} N0120FrontendClient;

struct N0120LcdState {
    SysBusDevice parent_obj;

    MemoryRegion iomem;
    QemuConsole *con;
    QEMUTimer *te_timer;

    N0120GpioKbdAdcState *kbd;
    N0120GpioKbdAdcState *te_gpio;

    uint16_t frontend_port;
    int listen_fd;
    N0120FrontendClient clients[LCD_MAX_CLIENTS];

    uint16_t gram[LCD_PHYS_W * LCD_PHYS_H];
    uint32_t frame_ver;
    uint32_t last_gfx_ver;
    bool gfx_dirty;

    int current_command;
    uint8_t params[16];
    int param_count;

    uint16_t read_queue[16];
    int rq_head;
    int rq_tail;

    uint8_t madctl;
    uint8_t colmod;
    int backlight_level;
    bool sleeping;
    bool display_on;
    bool inverted;
    bool te_on;
    bool te_high;

    int xs, xe, ys, ye;
    int wx, wy, rx, ry;

    uint32_t cmd_stats[256];
    uint32_t madctl_stats[256];
    DeviceState *usb;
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

static inline void rq_clear(N0120LcdState *s)
{
    s->rq_head = 0;
    s->rq_tail = 0;
}

static inline void rq_push(N0120LcdState *s, uint16_t val)
{
    int next = (s->rq_tail + 1) & 15;
    if (next != s->rq_head) {
        s->read_queue[s->rq_tail] = val;
        s->rq_tail = next;
    }
}

static inline bool rq_pop(N0120LcdState *s, uint16_t *out)
{
    if (s->rq_head == s->rq_tail) {
        return false;
    }
    *out = s->read_queue[s->rq_head];
    s->rq_head = (s->rq_head + 1) & 15;
    return true;
}

static void set_te(N0120LcdState *s, bool on)
{
    s->te_on = on;
    s->te_high = false;
    if (s->te_gpio) {
        n0120_gpio_set_pb1_te(s->te_gpio, false);
    }
    if (s->te_timer) {
        timer_del(s->te_timer);
        if (on) {
            timer_mod(s->te_timer,
                      qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL) + TE_LOW_NS);
        }
    }
}

static void n0120_lcd_te_cb(void *opaque)
{
    N0120LcdState *s = opaque;

    if (!s->te_on) {
        if (s->te_gpio) {
            n0120_gpio_set_pb1_te(s->te_gpio, false);
        }
        return;
    }
    s->te_high = !s->te_high;
    if (s->te_gpio) {
        n0120_gpio_set_pb1_te(s->te_gpio, s->te_high);
    }
    timer_mod(s->te_timer,
              qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL) +
                  (s->te_high ? TE_HIGH_NS : TE_LOW_NS));
}

static void soft_reset(N0120LcdState *s)
{
    s->madctl = 0;
    s->colmod = 0x66;
    s->sleeping = true;
    s->display_on = false;
    s->inverted = false;
    set_te(s, false);
    s->current_command = -1;
    s->param_count = 0;
    s->xs = 0;
    s->xe = LCD_PHYS_W - 1;
    s->ys = 0;
    s->ye = LCD_PHYS_H - 1;
    s->wx = 0;
    s->wy = 0;
    s->rx = 0;
    s->ry = 0;
    rq_clear(s);
    s->frame_ver++;
}

static inline bool try_phys(const N0120LcdState *s, int col, int page, int *idx)
{
    bool mv = (s->madctl & 0x20) != 0;
    bool mx = (s->madctl & 0x40) != 0;
    bool my = (s->madctl & 0x80) != 0;
    int x = mv ? page : col;
    int y = mv ? col : page;

    if (mx) {
        x = LCD_PHYS_W - 1 - x;
    }
    if (my) {
        y = LCD_PHYS_H - 1 - y;
    }
    if ((unsigned)x >= LCD_PHYS_W || (unsigned)y >= LCD_PHYS_H) {
        return false;
    }
    *idx = y * LCD_PHYS_W + x;
    return true;
}

static inline void write_pixel_fast(N0120LcdState *s, uint16_t value)
{
    int p;
    if (try_phys(s, s->wx, s->wy, &p)) {
        s->gram[p] = value;
    }
    s->frame_ver++;
    if (++s->wx > s->xe) {
        s->wx = s->xs;
        if (++s->wy > s->ye) {
            s->wy = s->ys;
        }
    }
}

static uint16_t next_read_pixel(N0120LcdState *s)
{
    int p;
    uint16_t v = try_phys(s, s->rx, s->ry, &p) ? s->gram[p] : 0;

    if (++s->rx > s->xe) {
        s->rx = s->xs;
        if (++s->ry > s->ye) {
            s->ry = s->ys;
        }
    }
    return v;
}

static void write_command(N0120LcdState *s, uint8_t cmd)
{
    s->current_command = cmd;
    s->param_count = 0;
    s->cmd_stats[cmd]++;
    rq_clear(s);

    switch (cmd) {
    case 0x01: /* SWRESET (preserves GRAM and stats) */
        soft_reset(s);
        break;
    case 0x10: /* SLPIN */
        s->sleeping = true;
        s->frame_ver++;
        break;
    case 0x11: /* SLPOUT */
        s->sleeping = false;
        s->frame_ver++;
        break;
    case 0x20: /* INVOFF */
        s->inverted = false;
        s->frame_ver++;
        break;
    case 0x21: /* INVON */
        s->inverted = true;
        s->frame_ver++;
        break;
    case 0x28: /* DISPOFF */
        s->display_on = false;
        s->frame_ver++;
        break;
    case 0x29: /* DISPON */
        s->display_on = true;
        s->frame_ver++;
        break;
    case 0x34: /* TEOFF */
        set_te(s, false);
        break;
    case 0x35: /* TEON */
        set_te(s, true);
        break;
    case 0x2C: /* RAMWR */
        s->wx = s->xs;
        s->wy = s->ys;
        break;
    case 0x3C: /* RAMWRC */
        break;
    case 0x2E: /* RAMRD */
        s->rx = s->xs;
        s->ry = s->ys;
        rq_push(s, 0);
        break;
    case 0x3E: /* RAMRDC */
        rq_push(s, 0);
        break;
    case 0x04: /* RDDID */
        rq_push(s, 0);
        rq_push(s, 0x85);
        rq_push(s, 0x85);
        rq_push(s, 0x52);
        break;
    case 0xDA:
        rq_push(s, 0);
        rq_push(s, 0x85);
        break;
    case 0xDB:
        rq_push(s, 0);
        rq_push(s, 0x85);
        break;
    case 0xDC:
        rq_push(s, 0);
        rq_push(s, 0x52);
        break;
    case 0x09: /* RDDST */
        for (int i = 0; i < 5; i++) {
            rq_push(s, 0);
        }
        break;
    case 0x0A:
        rq_push(s, 0);
        rq_push(s, (s->sleeping ? 0 : 0x10) | (s->display_on ? 0x04 : 0) | 0x80);
        break;
    case 0x0B:
        rq_push(s, 0);
        rq_push(s, s->madctl);
        break;
    case 0x0C:
        rq_push(s, 0);
        rq_push(s, s->colmod);
        break;
    default:
        break;
    }
}

static void write_data(N0120LcdState *s, uint16_t value)
{
    if (s->current_command == 0x2C || s->current_command == 0x3C) {
        write_pixel_fast(s, value);
        return;
    }

    if (s->param_count < (int)sizeof(s->params)) {
        s->params[s->param_count++] = (uint8_t)value;
    }

    switch (s->current_command) {
    case 0x2A: /* CASET */
        if (s->param_count == 4) {
            s->xs = ((int)s->params[0] << 8) | s->params[1];
            s->xe = ((int)s->params[2] << 8) | s->params[3];
        }
        break;
    case 0x2B: /* RASET */
        if (s->param_count == 4) {
            s->ys = ((int)s->params[0] << 8) | s->params[1];
            s->ye = ((int)s->params[2] << 8) | s->params[3];
        }
        break;
    case 0x36: /* MADCTL */
        if (s->param_count == 1) {
            s->madctl = s->params[0];
            s->madctl_stats[s->madctl]++;
            s->frame_ver++;
        }
        break;
    case 0x3A: /* COLMOD */
        if (s->param_count == 1) {
            s->colmod = s->params[0];
        }
        break;
    default:
        break;
    }
}

static uint16_t read_data_word(N0120LcdState *s)
{
    uint16_t val;
    if (rq_pop(s, &val)) {
        return val;
    }
    return next_read_pixel(s);
}

static uint64_t n0120_lcd_read(void *opaque, hwaddr offset, unsigned size)
{
    N0120LcdState *s = opaque;

    if (offset < N0120_LCD_DATA_OFFSET) {
        return 0;
    }
    if (size == 4) {
        uint16_t lo = read_data_word(s);
        uint16_t hi = read_data_word(s);
        return (uint64_t)lo | ((uint64_t)hi << 16);
    }
    uint16_t v = read_data_word(s);
    return size == 1 ? (v & 0xFF) : v;
}

static void n0120_lcd_write(void *opaque, hwaddr offset, uint64_t value,
                            unsigned size)
{
    N0120LcdState *s = opaque;

    if (offset >= N0120_LCD_DATA_OFFSET) {
        if (size == 4 &&
            (s->current_command == 0x2C || s->current_command == 0x3C)) {
            write_pixel_fast(s, (uint16_t)value);
            write_pixel_fast(s, (uint16_t)(value >> 16));
            return;
        }
        if (size == 4) {
            write_data(s, (uint16_t)value);
            write_data(s, (uint16_t)(value >> 16));
        } else {
            write_data(s, (uint16_t)value);
        }
        return;
    }

    if (size == 4) {
        write_command(s, (uint8_t)value);
        write_command(s, (uint8_t)(value >> 16));
    } else {
        write_command(s, (uint8_t)value);
    }
}

static const MemoryRegionOps n0120_lcd_ops = {
    .read = n0120_lcd_read,
    .write = n0120_lcd_write,
    .endianness = DEVICE_LITTLE_ENDIAN,
    .valid.min_access_size = 1,
    .valid.max_access_size = 8,
    .impl.min_access_size = 1,
    .impl.max_access_size = 4,
};

/* ---- Rendering helpers (320x240 landscape) ---- */

static inline void gram_pixel_to_rgb8(uint16_t v, bool inverted, bool bgr,
                                      int bl, int *r8, int *g8, int *b8)
{
    if (!inverted) {
        v = (uint16_t)~v;
    }
    int r5 = (v >> 11) & 0x1F;
    int g6 = (v >> 5) & 0x3F;
    int b5 = v & 0x1F;
    if (bgr) {
        int tmp = r5;
        r5 = b5;
        b5 = tmp;
    }
    int r = (r5 << 3) | (r5 >> 2);
    int g = (g6 << 2) | (g6 >> 4);
    int b = (b5 << 3) | (b5 >> 2);
    if (bl < 15) {
        r = r * bl / 15;
        g = g * bl / 15;
        b = b * bl / 15;
    }
    *r8 = r;
    *g8 = g;
    *b8 = b;
}

static void render_rgb888(const N0120LcdState *s, uint8_t *rgb)
{
    int bl = s->backlight_level;
    if (!s->display_on || s->sleeping || bl <= 0) {
        memset(rgb, 0, LCD_RGB_BYTES);
        return;
    }

    bool bgr = (s->madctl & 0x08) != 0;
    for (int y = 0; y < LCD_LOG_H; y++) {
        uint8_t *row = rgb + y * LCD_LOG_W * 3;
        for (int x = 0; x < LCD_LOG_W; x++) {
            uint16_t v = s->gram[(LCD_PHYS_H - 1 - x) * LCD_PHYS_W + y];
            int r8, g8, b8;
            gram_pixel_to_rgb8(v, s->inverted, bgr, bl, &r8, &g8, &b8);
            row[0] = (uint8_t)r8;
            row[1] = (uint8_t)g8;
            row[2] = (uint8_t)b8;
            row += 3;
        }
    }
}

static void n0120_lcd_gfx_invalidate(void *opaque)
{
    N0120LcdState *s = opaque;
    s->gfx_dirty = true;
}

static bool n0120_lcd_gfx_update(void *opaque)
{
    N0120LcdState *s = opaque;

    if (!s->gfx_dirty && s->frame_ver == s->last_gfx_ver) {
        return true;
    }

    DisplaySurface *surface = qemu_console_surface(s->con);
    if (!surface || surface_width(surface) != LCD_LOG_W ||
        surface_height(surface) != LCD_LOG_H ||
        surface_bytes_per_pixel(surface) != 4) {
        return true;
    }

    int stride = surface_stride(surface);
    uint8_t *dst_base = surface_data(surface);
    int bl = s->backlight_level;

    if (!s->display_on || s->sleeping || bl <= 0) {
        for (int y = 0; y < LCD_LOG_H; y++) {
            memset(dst_base + y * stride, 0, LCD_LOG_W * 4);
        }
    } else {
        bool bgr = (s->madctl & 0x08) != 0;
        for (int y = 0; y < LCD_LOG_H; y++) {
            uint32_t *dst = (uint32_t *)(dst_base + y * stride);
            for (int x = 0; x < LCD_LOG_W; x++) {
                uint16_t v = s->gram[(LCD_PHYS_H - 1 - x) * LCD_PHYS_W + y];
                int r8, g8, b8;
                gram_pixel_to_rgb8(v, s->inverted, bgr, bl, &r8, &g8, &b8);
                dst[x] = 0xFF000000U |
                         ((uint32_t)r8 << 16) |
                         ((uint32_t)g8 << 8) |
                         (uint32_t)b8;
            }
        }
    }

    s->last_gfx_ver = s->frame_ver;
    s->gfx_dirty = false;
    qemu_console_update_full(s->con);
    return true;
}

static const GraphicHwOps n0120_lcd_gfx_ops = {
    .invalidate = n0120_lcd_gfx_invalidate,
    .gfx_update = n0120_lcd_gfx_update,
};

/* ---- Built-in loopback TCP frontend ---- */

static void n0120_lcd_client_read_cb(void *opaque);
static void n0120_lcd_client_write_cb(void *opaque);

static void client_close(N0120FrontendClient *c)
{
    if (c->fd >= 0) {
        qemu_set_fd_handler(c->fd, NULL, NULL, NULL);
        n0120_close_socket(c->fd);
        c->fd = -1;
    }
    g_free(c->tx_buf);
    c->tx_buf = NULL;
    c->tx_len = 0;
    c->tx_off = 0;
    c->rx_len = 0;
}

static void client_update_handlers(N0120FrontendClient *c)
{
    if (c->fd < 0) {
        return;
    }
    qemu_set_fd_handler(c->fd,
                        n0120_lcd_client_read_cb,
                        c->tx_off < c->tx_len ? n0120_lcd_client_write_cb : NULL,
                        c);
}

static void client_flush_tx(N0120FrontendClient *c)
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

static void client_queue_tx(N0120FrontendClient *c, size_t len)
{
    c->tx_off = 0;
    c->tx_len = len;
    client_flush_tx(c);
}

static void n0120_lcd_client_write_cb(void *opaque)
{
    client_flush_tx(opaque);
}

static void client_handle_line(N0120FrontendClient *c, char *line)
{
    N0120LcdState *s = c->lcd;
    char *p = line;

    while (*p == ' ' || *p == '\t' || *p == '\r') {
        p++;
    }
    size_t len = strlen(p);
    while (len > 0 && (p[len - 1] == ' ' || p[len - 1] == '\t' || p[len - 1] == '\r')) {
        p[--len] = '\0';
    }
    if (len == 0) {
        return;
    }

    if (p[0] == 'F' && (p[1] == '\0' || p[1] == ' ')) {
        if (c->tx_off < c->tx_len) {
            return;
        }
        bool conditional = false;
        uint32_t last_ver = 0;
        if (p[1] == ' ') {
            char *q = p + 2;
            while (*q == ' ') {
                q++;
            }
            if (*q >= '0' && *q <= '9') {
                last_ver = (uint32_t)strtoul(q, NULL, 10);
                conditional = true;
            }
        }
        uint32_t v = s->frame_ver;
        if (conditional && v == last_ver) {
            c->tx_buf[0] = 'U';
            stl_le_p(c->tx_buf + 1, v);
            client_queue_tx(c, 5);
        } else {
            c->tx_buf[0] = 'F';
            stl_le_p(c->tx_buf + 1, v);
            render_rgb888(s, c->tx_buf + 5);
            client_queue_tx(c, LCD_TX_BUF_SIZE);
        }
    } else if (p[0] == 'K' && p[1] == ' ') {
        char *key = p + 2;
        while (*key == ' ') {
            key++;
        }
        char *sp = strchr(key, ' ');
        if (sp && s->kbd) {
            *sp++ = '\0';
            while (*sp == ' ') {
                sp++;
            }
            bool down = (*sp == '1');
            n0120_kbd_set_key(s->kbd, key, down);
        }
    } else if (p[0] == 'U' && p[1] == ' ') {
        char *arg = p + 2;
        while (*arg == ' ') {
            arg++;
        }
        bool plugged = (*arg == '1');
        if (s->kbd) {
            n0120_board_plug_usb(s->kbd, plugged);
        }
        if (s->usb) {
            n0120_usb_set_plugged(s->usb, plugged);
        }
    } else if (p[0] == 'S' && p[1] == '\0') {
        if (c->tx_off < c->tx_len) {
            return;
        }
        n0120_lcd_status(s, (char *)c->tx_buf, LCD_TX_BUF_SIZE - 2);
        size_t slen = strlen((char *)c->tx_buf);
        c->tx_buf[slen++] = '\n';
        client_queue_tx(c, slen);
    } else if (p[0] == 'H' && p[1] == '\0') {
        if (c->tx_off < c->tx_len || !s->kbd) {
            return;
        }
        n0120_board_hardware_status(s->kbd, (char *)c->tx_buf,
                                    LCD_TX_BUF_SIZE - 2);
        size_t slen = strlen((char *)c->tx_buf);
        c->tx_buf[slen++] = '\n';
        client_queue_tx(c, slen);
    }
}

static void n0120_lcd_client_read_cb(void *opaque)
{
    N0120FrontendClient *c = opaque;

    for (;;) {
        if (c->rx_len >= sizeof(c->rx_buf) - 1) {
            c->rx_len = 0;
        }
        ssize_t n = recv(c->fd,
                         c->rx_buf + c->rx_len,
                         (int)(sizeof(c->rx_buf) - 1 - c->rx_len),
                         0);
        if (n > 0) {
            c->rx_len += (size_t)n;
            c->rx_buf[c->rx_len] = '\0';
            char *start = c->rx_buf;
            char *nl;
            while ((nl = memchr(start, '\n', (c->rx_buf + c->rx_len) - start)) != NULL) {
                *nl = '\0';
                client_handle_line(c, start);
                if (c->fd < 0) {
                    return;
                }
                start = nl + 1;
            }
            size_t rem = (size_t)((c->rx_buf + c->rx_len) - start);
            if (rem > 0 && start != c->rx_buf) {
                memmove(c->rx_buf, start, rem);
            }
            c->rx_len = rem;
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

static void n0120_lcd_accept_cb(void *opaque)
{
    N0120LcdState *s = opaque;
    int cfd = qemu_accept(s->listen_fd, NULL, NULL);
    if (cfd < 0) {
        return;
    }

    N0120FrontendClient *slot = NULL;
    for (int i = 0; i < LCD_MAX_CLIENTS; i++) {
        if (s->clients[i].fd < 0) {
            slot = &s->clients[i];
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
    slot->rx_len = 0;
    slot->tx_buf = g_malloc(LCD_TX_BUF_SIZE);
    slot->tx_len = 0;
    slot->tx_off = 0;
    slot->lcd = s;
    qemu_set_fd_handler(cfd, n0120_lcd_client_read_cb, NULL, slot);
}

/* ---- Public cross-device APIs ---- */

void n0120_lcd_set_backlight(N0120LcdState *s, int level)
{
    if (!s) {
        return;
    }
    int clamped = level < 0 ? 0 : (level > 15 ? 15 : level);
    if (clamped != s->backlight_level) {
        s->backlight_level = clamped;
        s->frame_ver++;
    }
}

int n0120_lcd_get_backlight(N0120LcdState *s)
{
    return s ? s->backlight_level : 0;
}

void n0120_lcd_set_kbd(N0120LcdState *s, N0120GpioKbdAdcState *kbd)
{
    if (s) {
        s->kbd = kbd;
    }
}

void n0120_lcd_set_te_gpio(N0120LcdState *s, N0120GpioKbdAdcState *gpio)
{
    if (s) {
        s->te_gpio = gpio;
    }
}

void n0120_lcd_set_usb(N0120LcdState *s, DeviceState *usb)
{
    if (s) {
        s->usb = usb;
    }
}

void n0120_lcd_status(N0120LcdState *s, char *buf, size_t len)
{
    if (!s || !buf || len == 0) {
        return;
    }
    snprintf(buf, len,
             "on=%d sleep=%d inv=%d te=%d bl=%d madctl=0x%02X colmod=0x%02X "
             "window=(%d..%d,%d..%d) pixels=%u",
             s->display_on ? 1 : 0,
             s->sleeping ? 1 : 0,
             s->inverted ? 1 : 0,
             s->te_on ? 1 : 0,
             s->backlight_level,
             s->madctl,
             s->colmod,
             s->xs, s->xe, s->ys, s->ye,
             s->frame_ver);
}

/* ---- QOM lifecycle ---- */

static void n0120_lcd_init(Object *obj)
{
    N0120LcdState *s = N0120_LCD(obj);

    s->listen_fd = -1;
    for (int i = 0; i < LCD_MAX_CLIENTS; i++) {
        s->clients[i].fd = -1;
    }

    memory_region_init_io(&s->iomem, obj, &n0120_lcd_ops, s,
                          TYPE_N0120_LCD, N0120_LCD_SIZE);
    sysbus_init_mmio(SYS_BUS_DEVICE(s), &s->iomem);
}

static void n0120_lcd_reset(DeviceState *dev)
{
    N0120LcdState *s = N0120_LCD(dev);

    memset(s->gram, 0, sizeof(s->gram));
    memset(s->cmd_stats, 0, sizeof(s->cmd_stats));
    memset(s->madctl_stats, 0, sizeof(s->madctl_stats));
    s->backlight_level = 15;
    soft_reset(s);
    s->frame_ver = 0;
    s->gfx_dirty = true;
}

static void n0120_lcd_realize(DeviceState *dev, Error **errp)
{
    N0120LcdState *s = N0120_LCD(dev);

    s->te_timer = timer_new_ns(QEMU_CLOCK_VIRTUAL, n0120_lcd_te_cb, s);
    s->con = qemu_graphic_console_create(dev, 0, &n0120_lcd_gfx_ops, s);
    qemu_console_resize(s->con, LCD_LOG_W, LCD_LOG_H);

    if (s->frontend_port > 0) {
        Error *local_err = NULL;
        char addr_str[32];
        snprintf(addr_str, sizeof(addr_str), "127.0.0.1:%u", s->frontend_port);
        SocketAddress *addr = socket_parse(addr_str, &local_err);
        if (addr) {
            s->listen_fd = socket_listen(addr, 4, &local_err);
            qapi_free_SocketAddress(addr);
        }
        if (s->listen_fd >= 0) {
            qemu_set_blocking(s->listen_fd, false, &local_err);
            qemu_set_fd_handler(s->listen_fd, n0120_lcd_accept_cb, NULL, s);
        } else if (local_err) {
            error_free(local_err);
        }
    }

    n0120_lcd_reset(dev);
}

static void n0120_lcd_unrealize(DeviceState *dev)
{
    N0120LcdState *s = N0120_LCD(dev);

    for (int i = 0; i < LCD_MAX_CLIENTS; i++) {
        client_close(&s->clients[i]);
    }
    if (s->listen_fd >= 0) {
        qemu_set_fd_handler(s->listen_fd, NULL, NULL, NULL);
        n0120_close_socket(s->listen_fd);
        s->listen_fd = -1;
    }
    if (s->te_timer) {
        timer_free(s->te_timer);
        s->te_timer = NULL;
    }
}

static const Property n0120_lcd_properties[] = {
    DEFINE_PROP_UINT16("frontend-port", N0120LcdState, frontend_port, 4444),
};

static void n0120_lcd_class_init(ObjectClass *klass, const void *data)
{
    DeviceClass *dc = DEVICE_CLASS(klass);

    dc->realize = n0120_lcd_realize;
    dc->unrealize = n0120_lcd_unrealize;
    device_class_set_legacy_reset(dc, n0120_lcd_reset);
    device_class_set_props(dc, n0120_lcd_properties);
}

static const TypeInfo n0120_lcd_info = {
    .name = TYPE_N0120_LCD,
    .parent = TYPE_SYS_BUS_DEVICE,
    .instance_size = sizeof(N0120LcdState),
    .instance_init = n0120_lcd_init,
    .class_init = n0120_lcd_class_init,
};

static void n0120_lcd_register_types(void)
{
    type_register_static(&n0120_lcd_info);
}

type_init(n0120_lcd_register_types)
