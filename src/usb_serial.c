/*
 *  Hamlib Interface - USB-serial adapters driven from user space
 *  Copyright (c) 2026 by Rafael Diniz
 *
 *
 *   This library is free software; you can redistribute it and/or
 *   modify it under the terms of the GNU Lesser General Public
 *   License as published by the Free Software Foundation; either
 *   version 2.1 of the License, or (at your option) any later version.
 *
 *   This library is distributed in the hope that it will be useful,
 *   but WITHOUT ANY WARRANTY; without even the implied warranty of
 *   MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the GNU
 *   Lesser General Public License for more details.
 *
 *   You should have received a copy of the GNU Lesser General Public
 *   License along with this library; if not, write to the Free Software
 *   Foundation, Inc., 51 Franklin Street, Fifth Floor, Boston, MA  02110-1301  USA
 *
 */

/*
 * See usb_serial.h.  The CP210x protocol follows Silicon Labs AN571.  The
 * FTDI, CH34x, PL2303 and CDC-ACM ones are translated from
 * usb-serial-for-android (MIT; see usb_serial.LICENSE).
 */

#include "hamlib/config.h"

#include <string.h>
#include <errno.h>

#include "hamlib/rig.h"
#include "hamlib/port.h"
#include "usb_serial.h"

#if defined(__linux__) && defined(HAVE_LINUX_USBDEVICE_FS_H)

#include <dirent.h>
#include <fcntl.h>
#include <limits.h>
#include <linux/usbdevice_fs.h>
#include <poll.h>
#include <pthread.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <sys/ioctl.h>
#include <termios.h>
#include <time.h>
#include <unistd.h>

#define USBSER_MAX 4                    /* adapters open at once */
#define MAX_IF 32                       /* interface numbers we track (bitmask width) */
#define PUMP_POLL_MS 100                /* how often TX looks for close */
/* Close waits for the bytes the chip took to go out on the line.  The chip
 * only takes what its buffer holds, so that wait is short; this bounds it
 * for a line held by flow control: a CP2102's 640-byte buffer at 300 baud
 * is 21 s. */
#ifndef TX_DRAIN_MAX_NS
#define TX_DRAIN_MAX_NS 30000000000ULL
#endif
#define TX_DRAIN_MARGIN_NS 5000000ULL   /* past the last stop bit */
#define DRAIN_POLL_US 1000              /* a live setup's look at the queue */
#define XOFF_POLL_US 1000               /* how often a held TX looks for XON */
#define USBSER_XON 0x11                 /* DC1: the rig takes output again */
#define USBSER_XOFF 0x13                /* DC3: the rig wants output held */

/* What this calls to reach usbfs and sysfs, and to start its threads:
 * tests/testusbserial.c defines these to a fake adapter before including
 * this file. */
#ifndef USBSER_IOCTL
#define USBSER_IOCTL ioctl
#define USBSER_READ read
#define USBSER_LSEEK lseek
#define USBSER_OPEN open
#define USBSER_CLOSE close
#define USBSER_SYSFS "/sys/bus/usb/devices"
#define USBSER_PTHREAD_CREATE pthread_create
#endif

struct usbser;

/* the flags the pump threads and the caller's thread share */
#define FLAG_GET(flag) __atomic_load_n(&(flag), __ATOMIC_ACQUIRE)
#define FLAG_SET(flag, v) __atomic_store_n(&(flag), (v), __ATOMIC_RELEASE)

typedef struct
{
    const char *name;
    /* live: the port is running, so only its line settings change; the
     * chip is not reset or purged, and what it holds still goes out */
    int (*setup)(struct usbser *u, const hamlib_port_t *rp, int live);
    int (*set_lines)(struct usbser *u);
    int (*get_status)(struct usbser *u, int *cts, int *dsr, int *car);
    void (*fini)(struct usbser *u);
    /* received bytes as the chip sends them, in place: the data's length */
    int (*rx_filter)(struct usbser *u, uint8_t *b, int n);
} usbser_chip_t;

struct usbser
{
    int used;
    int usbfd;                          /* usbfs */
    int own_usbfd;                      /* we opened it (not "usbfd:N") */
    int ifno;
    int ctl_if;                         /* CDC-ACM's control interface, or -1 */
    unsigned int ep_in, ep_out;
    unsigned int in_mps;                /* ep_in's wMaxPacketSize */
    unsigned int out_mps;               /* ep_out's */
    uint32_t claimed;                   /* interfaces take() claimed, by bit */
    /* the interfaces this port uses, and on which usbfs descriptor: kept
     * under usbser_lock, for take() to see another port of this process on
     * the same descriptor */
    uint32_t holds;
    int holds_fd;
    /* tx_lock: held by tx_pump while it sends, and by a live setup, which
     * waits for the queue to go out at the old settings; it covers char_ns
     * and tx_done_ns, and the master's close once the pumps stop */
    pthread_mutex_t tx_lock;
    pthread_mutex_t control_lock;       /* UART settings, status and modem lines */
    uint64_t close_deadline;            /* published by setting closing */
    uint64_t char_ns;                   /* one character on the line */
    uint64_t tx_done_ns;                /* when the chip has sent what it took */
    unsigned int dev_class, mps0;       /* from the device descriptor */
    unsigned int bcd_usb, bcd_device;
    int ninterfaces;
    int cdc_data;                       /* ifno is a CDC data interface */
    int variant;                        /* the chip's: FTDI H/multi-port, PL2303 type */
    const usbser_chip_t *chip;
    int master, slave;                  /* the pseudo-terminal; Hamlib has slave */
    int rts, dtr;
    int run;                            /* these are shared with the pumps: */
    int gone;                           /* the adapter went away */
    int failed;                         /* a pump stopped on an I/O failure */
    int xonxoff;                        /* software flow control is on */
    int held;                           /* the rig sent XOFF, and no XON yet */
    int pumps;                          /* pump threads still running */
    /* under usbser_lock: */
    int ready;                          /* open finished: by_fd() finds it */
    int closing;                        /* atomic: also tells the pumps to drain */
    int inuse;                          /* operations holding a reference */
    pthread_t rx, tx;
};

static struct usbser usbser[USBSER_MAX];
static pthread_mutex_t usbser_lock = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t usbser_idle = PTHREAD_COND_INITIALIZER;   /* an inuse drops */

static struct usbser *by_fd(int fd)
{
    int i;

    if (fd < 0)
    {
        return NULL;
    }

    for (i = 0; i < USBSER_MAX; i++)
    {
        /* not one still opening: its fields are being set outside the lock */
        if (usbser[i].used && usbser[i].ready && !FLAG_GET(usbser[i].closing)
                && usbser[i].slave == fd)
        {
            return &usbser[i];
        }
    }

    return NULL;
}

/* ---- usbfs ---- */

static int ctrl(struct usbser *u, uint8_t type, uint8_t req, uint16_t value,
                uint16_t index, void *data, uint16_t len)
{
    struct usbdevfs_ctrltransfer c;
    int r;

    memset(&c, 0, sizeof(c));
    c.bRequestType = type;
    c.bRequest = req;
    c.wValue = value;
    c.wIndex = index;
    c.wLength = len;
    c.timeout = 1000;
    c.data = data;
    r = USBSER_IOCTL(u->usbfd, USBDEVFS_CONTROL, &c);

    if (r < 0)
    {
        rig_debug(RIG_DEBUG_ERR, "%s: request 0x%02x/0x%02x failed: %s\n", __func__,
                  type, req, strerror(errno));
    }

    return r;
}

static int bulk(struct usbser *u, unsigned int ep, void *buf, size_t len,
                int timeout_ms)
{
    struct usbdevfs_bulktransfer b;

    b.ep = ep;
    b.len = (unsigned int)len;
    b.timeout = (unsigned int)timeout_ms;
    b.data = buf;
    return USBSER_IOCTL(u->usbfd, USBDEVFS_BULK, &b);
}

/* Framing every chip refuses rather than replaces: a port opened at
 * settings other than the ones asked for would only fail later, quietly. */
static int framing(const hamlib_port_t *rp, int min_bits, int *bits, int *stop)
{
    *bits = rp->parm.serial.data_bits > 0 ? rp->parm.serial.data_bits : 8;
    *stop = rp->parm.serial.stop_bits > 0 ? rp->parm.serial.stop_bits : 1;

    if (*bits < min_bits || *bits > 8 || (*stop != 1 && *stop != 2))
    {
        rig_debug(RIG_DEBUG_ERR, "%s: %d data bits, %d stop bits: not supported\n",
                  __func__, *bits, *stop);
        return -RIG_EINVAL;
    }

    return RIG_OK;
}

/* ---- CP210x (AN571) ---- */

#define CP_OUT          0x41            /* host to device, vendor, interface */
#define CP_IN           0xc1
#define CP_IFC_ENABLE   0x00
#define CP_SET_LINE_CTL 0x03
#define CP_SET_MHS      0x07
#define CP_GET_MDMSTS   0x08
#define CP_PURGE        0x12
#define CP_SET_BAUDRATE 0x1e

static int cp_setup(struct usbser *u, const hamlib_port_t *rp, int live)
{
    int rate = rp->parm.serial.rate > 0 ? rp->parm.serial.rate : 9600;
    uint8_t b[4];
    uint16_t line = 0;
    int bits, stop, r;

    if ((r = framing(rp, 5, &bits, &stop)) != RIG_OK)
    {
        return r;
    }

    if (stop == 2)
    {
        line |= 2;
    }

    switch (rp->parm.serial.parity)
    {
    case RIG_PARITY_ODD:   line |= 1 << 4; break;
    case RIG_PARITY_EVEN:  line |= 2 << 4; break;
    case RIG_PARITY_MARK:  line |= 3 << 4; break;
    case RIG_PARITY_SPACE: line |= 4 << 4; break;
    default: break;
    }

    line |= (uint16_t)(bits << 8);

    if (rp->parm.serial.handshake == RIG_HANDSHAKE_HARDWARE)
    {
        rig_debug(RIG_DEBUG_WARN,
                  "%s: CP210x hardware handshake not implemented, using none\n", __func__);
    }

    b[0] = (uint8_t)rate;
    b[1] = (uint8_t)(rate >> 8);
    b[2] = (uint8_t)(rate >> 16);
    b[3] = (uint8_t)(rate >> 24);

    if ((!live && ctrl(u, CP_OUT, CP_IFC_ENABLE, 1, (uint16_t)u->ifno, NULL, 0) < 0)
            || ctrl(u, CP_OUT, CP_SET_BAUDRATE, 0, (uint16_t)u->ifno, b, 4) < 0
            || ctrl(u, CP_OUT, CP_SET_LINE_CTL, line, (uint16_t)u->ifno, NULL, 0) < 0)
    {
        return -RIG_EIO;
    }

    if (!live)
    {
        ctrl(u, CP_OUT, CP_PURGE, 0x000f, (uint16_t)u->ifno, NULL, 0);
    }

    rig_debug(RIG_DEBUG_VERBOSE, "%s: %d baud, line control 0x%04x\n", __func__,
              rate, line);
    return RIG_OK;
}

static int cp_set_lines(struct usbser *u)
{
    /* bit 0 DTR, bit 1 RTS; bits 8 and 9 say both are being set */
    uint16_t v = (uint16_t)(0x0300 | (u->dtr ? 0x01 : 0) | (u->rts ? 0x02 : 0));

    return ctrl(u, CP_OUT, CP_SET_MHS, v, (uint16_t)u->ifno, NULL, 0) < 0 ? -RIG_EIO : RIG_OK;
}

static int cp_get_status(struct usbser *u, int *cts, int *dsr, int *car)
{
    uint8_t s = 0;

    if (ctrl(u, CP_IN, CP_GET_MDMSTS, 0, (uint16_t)u->ifno, &s, 1) < 1)
    {
        return -RIG_EIO;
    }

    if (cts) { *cts = (s & 0x10) != 0; }
    if (dsr) { *dsr = (s & 0x20) != 0; }
    if (car) { *car = (s & 0x80) != 0; }

    return RIG_OK;
}

static void cp_fini(struct usbser *u)
{
    ctrl(u, CP_OUT, CP_IFC_ENABLE, 0, (uint16_t)u->ifno, NULL, 0);
}

static const usbser_chip_t cp210x = { "CP210x", cp_setup, cp_set_lines, cp_get_status, cp_fini, NULL };

/* RIG_PARITY_* as CDC (and PL2303) line coding numbers it: none, odd, even,
 * mark, space. */
static uint8_t cdc_parity(const hamlib_port_t *rp)
{
    switch (rp->parm.serial.parity)
    {
    case RIG_PARITY_ODD:   return 1;
    case RIG_PARITY_EVEN:  return 2;
    case RIG_PARITY_MARK:  return 3;
    case RIG_PARITY_SPACE: return 4;
    default:               return 0;
    }
}

static int rate_of(const hamlib_port_t *rp)
{
    return rp->parm.serial.rate > 0 ? rp->parm.serial.rate : 9600;
}

static uint64_t mono_ns(void)
{
    struct timespec t;

    clock_gettime(CLOCK_MONOTONIC, &t);
    return (uint64_t)t.tv_sec * 1000000000ULL + (uint64_t)t.tv_nsec;
}

/* One character's time on the line at rp's settings, start bit and all:
 * how long the chip takes to send what it has accepted. */
static void line_time(struct usbser *u, const hamlib_port_t *rp)
{
    int bits = rp->parm.serial.data_bits > 0 ? rp->parm.serial.data_bits : 8;
    int stop = rp->parm.serial.stop_bits > 0 ? rp->parm.serial.stop_bits : 1;
    int parity = rp->parm.serial.parity != RIG_PARITY_NONE;

    u->char_ns = (uint64_t)(1 + bits + parity + stop) * 1000000000ULL
                 / (uint64_t)rate_of(rp);
}

/* ---- FTDI (FT232R, FT2232H, FT4232H, FT232H, FT-X) ---- */

#define FT_OUT          0x40            /* vendor, device */
#define FT_IN           0xc0
#define FT_RESET        0x00
#define FT_MODEM_CTRL   0x01
#define FT_SET_FLOW     0x02
#define FT_SET_BAUD     0x03
#define FT_SET_DATA     0x04
#define FT_GET_STATUS   0x05

/* Every request names the port, 1 for the first. */
static uint16_t ft_port(const struct usbser *u) { return (uint16_t)(u->ifno + 1); }

static int ft_set_baud(struct usbser *u, int rate)
{
    int divisor, sub, actual;
    uint16_t value, index = 0;

    if (rate <= 0 || rate > 3500000)
    {
        rig_debug(RIG_DEBUG_ERR, "%s: %d baud: out of range\n", __func__, rate);
        return -RIG_EINVAL;
    }

    /* divisors 0 and 1 are 3 and 2 Mbaud; between 1 and 2 there are none */
    if (rate >= 2500000) { divisor = 0; sub = 0; actual = 3000000; }
    else if (rate >= 1750000) { divisor = 1; sub = 0; actual = 2000000; }
    else
    {
        int d8 = ((24000000 << 1) / rate + 1) >> 1;     /* in 1/8ths, rounded */

        divisor = d8 >> 3;
        sub = d8 & 7;
        actual = d8 >= 16 ? 24000000 / d8 : 0;
    }

    /* 14 bits of divisor, and a rate the UART at the other end can read:
     * 183 baud overflowed into the sub-divisor bits, and 1,750,000 became
     * 2,000,000 */
    if (divisor > 0x3fff || actual <= 0
            || (long)(actual > rate ? actual - rate : rate - actual) * 100 > (long)rate * 3)
    {
        rig_debug(RIG_DEBUG_ERR, "%s: %d baud: the chip cannot run within 3%% of it\n",
                  __func__, rate);
        return -RIG_EINVAL;
    }

    value = (uint16_t)divisor;

    /* the sub-integer divisor's three bits: 15..14 of value, 0 of index */
    switch (sub)
    {
    case 4: value |= 0x4000; break;
    case 2: value |= 0x8000; break;
    case 1: value |= 0xc000; break;
    case 3: index = 1; break;
    case 5: value |= 0x4000; index = 1; break;
    case 6: value |= 0x8000; index = 1; break;
    case 7: value |= 0xc000; index = 1; break;
    default: break;
    }

    if (u->variant)                     /* H and multi-port chips: and the port */
    {
        index = (uint16_t)(index << 8 | ft_port(u));
    }

    return ctrl(u, FT_OUT, FT_SET_BAUD, value, index, NULL, 0) < 0 ? -RIG_EIO : RIG_OK;
}

static int ft_setup(struct usbser *u, const hamlib_port_t *rp, int live)
{
    int bits, stop, r;
    uint16_t data, flow = 0;

    if ((r = framing(rp, 7, &bits, &stop)) != RIG_OK)
    {
        return r;
    }

    /* the baud rate's index carries the port on H chips and on chips with
     * more than one (bcdDevice 0x07xx-0x09xx: FT2232H, FT4232H, FT232H) */
    if (!live)
    {
        u->variant = (u->bcd_device >> 8) == 7 || (u->bcd_device >> 8) == 8
                     || (u->bcd_device >> 8) == 9 || u->ninterfaces > 1;
    }
    data = (uint16_t)(bits | cdc_parity(rp) << 8 | (stop == 2 ? 0x1000 : 0));

    if (rp->parm.serial.handshake == RIG_HANDSHAKE_HARDWARE)
    {
        flow = 0x100;                   /* RTS/CTS */
    }

    if ((!live && ctrl(u, FT_OUT, FT_RESET, 0, ft_port(u), NULL, 0) < 0)
            || (r = ft_set_baud(u, rate_of(rp))) != RIG_OK
            || ctrl(u, FT_OUT, FT_SET_DATA, data, ft_port(u), NULL, 0) < 0
            || ctrl(u, FT_OUT, FT_SET_FLOW, 0, (uint16_t)(flow | ft_port(u)), NULL, 0) < 0)
    {
        return r != RIG_OK ? r : -RIG_EIO;
    }

    rig_debug(RIG_DEBUG_VERBOSE, "%s: %d baud, data 0x%04x%s\n", __func__,
              rate_of(rp), data, flow ? ", RTS/CTS" : "");
    return RIG_OK;
}

static int ft_set_lines(struct usbser *u)
{
    /* the high byte says which lines are being set */
    uint16_t v = (uint16_t)(0x0300 | (u->dtr ? 0x01 : 0) | (u->rts ? 0x02 : 0));

    return ctrl(u, FT_OUT, FT_MODEM_CTRL, v, ft_port(u), NULL, 0) < 0 ? -RIG_EIO : RIG_OK;
}

static int ft_get_status(struct usbser *u, int *cts, int *dsr, int *car)
{
    uint8_t s[2] = { 0, 0 };

    if (ctrl(u, FT_IN, FT_GET_STATUS, 0, ft_port(u), s, 2) < 2)
    {
        return -RIG_EIO;
    }

    if (cts) { *cts = (s[0] & 0x10) != 0; }
    if (dsr) { *dsr = (s[0] & 0x20) != 0; }
    if (car) { *car = (s[0] & 0x80) != 0; }

    return RIG_OK;
}

/* Every packet the chip sends starts with two status bytes, data or not. */
static int ft_rx_filter(struct usbser *u, uint8_t *b, int n)
{
    int mps = u->in_mps ? (int)u->in_mps : 64;
    int src, dst = 0;

    for (src = 0; src < n; src += mps)
    {
        int len = (src + mps < n ? src + mps : n) - (src + 2);

        if (len > 0)
        {
            memmove(b + dst, b + src + 2, (size_t)len);
            dst += len;
        }
    }

    return dst;
}

static const usbser_chip_t ftdi = { "FTDI", ft_setup, ft_set_lines, ft_get_status, NULL, ft_rx_filter };

/* ---- CH340 / CH341 ---- */

#define CH_OUT          0x40            /* vendor, device */
#define CH_IN           0xc0
#define CH_READ_VERSION 0x5f
#define CH_READ_REG     0x95
#define CH_WRITE_REG    0x9a
#define CH_SERIAL_INIT  0xa1
#define CH_MODEM_CTRL   0xa4
/* The divisor byte's bit 7 makes the chip send what it has received
 * without waiting for a full packet; on chips up to version 0x27 the bit is
 * inverted, so it is set only above that (as Linux's ch341 driver does). */
#define CH_DIV_NO_WAIT          0x0080
#define CH_NO_WAIT_INVERTED_MAX 0x27

static int ch_set_baud(struct usbser *u, int rate)
{
    long factor, divisor;

    if (rate == 921600) { divisor = 7; factor = 0xf300; }
    else if (rate == 307200) { divisor = 7; factor = 0xd900; }
    else
    {
        factor = 1532620800L / rate;
        divisor = 3;

        while (factor > 0xfff0 && divisor > 0)
        {
            factor >>= 3;
            divisor--;
        }

        if (factor > 0xfff0)
        {
            rig_debug(RIG_DEBUG_ERR, "%s: %d baud: not supported\n", __func__, rate);
            return -RIG_EINVAL;
        }

        factor = 0x10000 - factor;
    }

    if (u->variant > CH_NO_WAIT_INVERTED_MAX)   /* the chip's version */
    {
        divisor |= CH_DIV_NO_WAIT;
    }

    if (ctrl(u, CH_OUT, CH_WRITE_REG, 0x1312, (uint16_t)((factor & 0xff00) | divisor), NULL, 0) < 0
            || ctrl(u, CH_OUT, CH_WRITE_REG, 0x0f2c, (uint16_t)(factor & 0xff), NULL, 0) < 0)
    {
        return -RIG_EIO;
    }

    return RIG_OK;
}

static int ch_setup(struct usbser *u, const hamlib_port_t *rp, int live)
{
    uint8_t v[2];
    int bits, stop, r;
    uint16_t lcr = 0x80 | 0x40;         /* RX and TX on */
    uint16_t flow = rp->parm.serial.handshake == RIG_HANDSHAKE_HARDWARE ? 0x0101 : 0;

    if ((r = framing(rp, 5, &bits, &stop)) != RIG_OK)
    {
        return r;
    }

    lcr |= (uint16_t)(bits - 5);

    switch (rp->parm.serial.parity)
    {
    case RIG_PARITY_ODD:   lcr |= 0x08; break;
    case RIG_PARITY_EVEN:  lcr |= 0x08 | 0x10; break;
    case RIG_PARITY_MARK:  lcr |= 0x08 | 0x20; break;
    case RIG_PARITY_SPACE: lcr |= 0x08 | 0x20 | 0x10; break;
    default: break;
    }

    if (stop == 2) { lcr |= 0x04; }

    if (live)
    {
        if ((r = ch_set_baud(u, rate_of(rp))) != RIG_OK
                || ctrl(u, CH_OUT, CH_WRITE_REG, 0x2518, lcr, NULL, 0) < 0
                || ctrl(u, CH_OUT, CH_WRITE_REG, 0x2727, flow, NULL, 0) < 0)
        {
            return r != RIG_OK ? r : -RIG_EIO;
        }

        return RIG_OK;
    }

    /* the chip's own start-up sequence, register reads included */
    if (ctrl(u, CH_IN, CH_READ_VERSION, 0, 0, v, 2) < 2)
    {
        return -RIG_EIO;
    }

    u->variant = v[0];

    if (ctrl(u, CH_OUT, CH_SERIAL_INIT, 0, 0, NULL, 0) < 0
            || (r = ch_set_baud(u, rate_of(rp))) != RIG_OK
            || ctrl(u, CH_IN, CH_READ_REG, 0x2518, 0, v, 2) < 2
            || ctrl(u, CH_OUT, CH_WRITE_REG, 0x2518, lcr, NULL, 0) < 0
            || ctrl(u, CH_IN, CH_READ_REG, 0x0706, 0, v, 2) < 2
            || ctrl(u, CH_OUT, CH_SERIAL_INIT, 0x501f, 0xd90a, NULL, 0) < 0
            || (r = ch_set_baud(u, rate_of(rp))) != RIG_OK
            || ctrl(u, CH_OUT, CH_WRITE_REG, 0x2727, flow, NULL, 0) < 0)
    {
        return r != RIG_OK ? r : -RIG_EIO;
    }

    rig_debug(RIG_DEBUG_VERBOSE, "%s: version 0x%02x, %d baud, line control 0x%02x\n",
              __func__, u->variant, rate_of(rp), lcr);
    return RIG_OK;
}

static int ch_set_lines(struct usbser *u)
{
    /* active low: bit 5 DTR, bit 6 RTS */
    uint16_t v = (uint16_t)~((u->dtr ? 0x20 : 0) | (u->rts ? 0x40 : 0));

    return ctrl(u, CH_OUT, CH_MODEM_CTRL, v, 0, NULL, 0) < 0 ? -RIG_EIO : RIG_OK;
}

static int ch_get_status(struct usbser *u, int *cts, int *dsr, int *car)
{
    uint8_t s[2] = { 0xff, 0xff };

    if (ctrl(u, CH_IN, CH_READ_REG, 0x0706, 0, s, 2) < 2)
    {
        return -RIG_EIO;
    }

    /* active low */
    if (cts) { *cts = !(s[0] & 0x01); }
    if (dsr) { *dsr = !(s[0] & 0x02); }
    if (car) { *car = !(s[0] & 0x08); }

    return RIG_OK;
}

static const usbser_chip_t ch34x = { "CH34x", ch_setup, ch_set_lines, ch_get_status, NULL, NULL };

/* ---- PL2303 (01, T, HX, HXN) ---- */

#define PL_OUT          0x40            /* vendor, device */
#define PL_IN           0xc0
#define PL_CLASS_OUT    0x21            /* class, interface */
#define PL_SET_LINE     0x20
#define PL_SET_CONTROL  0x22

enum { PL_01, PL_T, PL_HX, PL_HXN };

static int pl_vendor_in(struct usbser *u, uint16_t value, uint16_t index, uint8_t *b)
{
    return ctrl(u, PL_IN, u->variant == PL_HXN ? 0x81 : 0x01, value, index, b, 1) == 1
           ? RIG_OK : -RIG_EIO;
}

static int pl_vendor_out(struct usbser *u, uint16_t value, uint16_t index)
{
    return ctrl(u, PL_OUT, u->variant == PL_HXN ? 0x80 : 0x01, value, index, NULL, 0) < 0
           ? -RIG_EIO : RIG_OK;
}

/* Both queues, at open.  Not at close: like Linux's pl2303 driver, close
 * leaves what the chip holds to go out, as when CTS (RTS/CTS flow control)
 * lets it, after close has waited for the line. */
static void pl_purge(struct usbser *u)
{
    if (u->variant == PL_HXN)
    {
        pl_vendor_out(u, 0x07, 3);       /* both pipes */
    }
    else
    {
        pl_vendor_out(u, 0x08, 0);
        pl_vendor_out(u, 0x09, 0);
    }
}

/* Which PL2303 it is, from its device descriptor; a T answers 0x8080. */
static int pl_variant(struct usbser *u)
{
    uint8_t b;
    int saved = u->variant;

    if (u->dev_class == 0x02 || u->mps0 != 64)
    {
        return PL_01;
    }

    if (u->bcd_usb != 0x200)
    {
        return PL_HX;
    }

    u->variant = PL_HX;                 /* pl_vendor_in's request 0x01 */

    if ((u->bcd_device == 0x300 || u->bcd_device == 0x500)
            && pl_vendor_in(u, 0x8080, 0, &b) == RIG_OK)
    {
        u->variant = saved;
        return PL_T;
    }

    u->variant = saved;
    return PL_HXN;
}

/* A rate the chip has no table entry for, as its divisor encoding. */
static uint32_t pl_rate(const struct usbser *u, int rate)
{
    static const int std[] = { 75, 150, 300, 600, 1200, 1800, 2400, 3600, 4800, 7200,
                               9600, 14400, 19200, 28800, 38400, 57600, 115200, 230400,
                               460800, 614400, 921600, 1228800, 2457600, 3000000, 6000000
                             };
    uint32_t baseline = 12000000U * 32, mantissa, exponent = 0;
    size_t i;

    if (u->variant == PL_HXN)
    {
        return (uint32_t)rate;
    }

    for (i = 0; i < sizeof(std) / sizeof(std[0]); i++)
    {
        if (std[i] == rate)
        {
            return (uint32_t)rate;
        }
    }

    mantissa = baseline / (uint32_t)rate;

    if (u->variant == PL_T)
    {
        while (mantissa >= 2048 && exponent < 15)
        {
            mantissa >>= 1;
            exponent++;
        }

        return mantissa + ((exponent & ~1U) << 12) + ((exponent & 1U) << 16) + (1U << 31);
    }

    while (mantissa >= 512 && exponent < 7)
    {
        mantissa >>= 2;
        exponent++;
    }

    return mantissa + (exponent << 9) + (1U << 31);
}

static int pl_setup(struct usbser *u, const hamlib_port_t *rp, int live)
{
    uint8_t line[7], b;
    uint32_t rate;
    int bits, stop, r, hw = rp->parm.serial.handshake == RIG_HANDSHAKE_HARDWARE;

    if ((r = framing(rp, 5, &bits, &stop)) != RIG_OK)
    {
        return r;
    }

    if (!live)
    {
        u->variant = pl_variant(u);
        pl_purge(u);
    }

    if (!live && u->variant != PL_HXN)  /* the vendor's start-up sequence */
    {
        if (pl_vendor_in(u, 0x8484, 0, &b) || pl_vendor_out(u, 0x0404, 0)
                || pl_vendor_in(u, 0x8484, 0, &b) || pl_vendor_in(u, 0x8383, 0, &b)
                || pl_vendor_in(u, 0x8484, 0, &b) || pl_vendor_out(u, 0x0404, 1)
                || pl_vendor_in(u, 0x8484, 0, &b) || pl_vendor_in(u, 0x8383, 0, &b)
                || pl_vendor_out(u, 0, 1) || pl_vendor_out(u, 1, 0)
                || pl_vendor_out(u, 2, u->variant == PL_01 ? 0x24 : 0x44))
        {
            return -RIG_EIO;
        }
    }

    rate = pl_rate(u, rate_of(rp));
    line[0] = (uint8_t)rate;
    line[1] = (uint8_t)(rate >> 8);
    line[2] = (uint8_t)(rate >> 16);
    line[3] = (uint8_t)(rate >> 24);
    line[4] = stop == 2 ? 2 : 0;
    line[5] = cdc_parity(rp);
    line[6] = (uint8_t)bits;

    if (ctrl(u, PL_CLASS_OUT, PL_SET_LINE, 0, 0, line, 7) < 0)
    {
        return -RIG_EIO;
    }

    if (!live)
    {
        pl_purge(u);
    }

    if (u->variant == PL_HXN ? pl_vendor_out(u, 0x0a, hw ? 0xfa : 0xff)
            : pl_vendor_out(u, 0, hw ? 0x61 : 0))
    {
        return -RIG_EIO;
    }

    rig_debug(RIG_DEBUG_VERBOSE, "%s: type %d, %d baud (0x%08x)%s\n", __func__,
              u->variant, rate_of(rp), rate, hw ? ", RTS/CTS" : "");
    return RIG_OK;
}

static int pl_set_lines(struct usbser *u)
{
    uint16_t v = (uint16_t)((u->dtr ? 0x01 : 0) | (u->rts ? 0x02 : 0));

    return ctrl(u, PL_CLASS_OUT, PL_SET_CONTROL, v, 0, NULL, 0) < 0 ? -RIG_EIO : RIG_OK;
}

static int pl_get_status(struct usbser *u, int *cts, int *dsr, int *car)
{
    uint8_t s = 0xff;
    int hxn = u->variant == PL_HXN;

    if (pl_vendor_in(u, hxn ? 0x80 : 0x87, 0, &s) != RIG_OK)
    {
        return -RIG_EIO;
    }

    /* active low */
    if (cts) { *cts = !(s & 0x08); }
    if (dsr) { *dsr = !(s & (hxn ? 0x20 : 0x04)); }
    if (car) { *car = !(s & (hxn ? 0x40 : 0x02)); }

    return RIG_OK;
}

static const usbser_chip_t pl2303 = { "PL2303", pl_setup, pl_set_lines, pl_get_status, NULL, NULL };

/* ---- CDC-ACM (USB class 2/2, by interface class, not by id) ---- */

#define ACM_OUT                 0x21    /* class, interface */
#define ACM_SET_LINE_CODING     0x20
#define ACM_SET_CONTROL_LINE    0x22

static int acm_setup(struct usbser *u, const hamlib_port_t *rp, int live)
{
    uint8_t line[7];
    int rate = rate_of(rp), bits, stop, r;

    (void)live;                         /* the line coding is all there is */

    if ((r = framing(rp, 5, &bits, &stop)) != RIG_OK)
    {
        return r;
    }

    if (rp->parm.serial.handshake == RIG_HANDSHAKE_HARDWARE)
    {
        rig_debug(RIG_DEBUG_WARN,
                  "%s: CDC-ACM has no hardware handshake to set, using none\n", __func__);
    }

    line[0] = (uint8_t)rate;
    line[1] = (uint8_t)(rate >> 8);
    line[2] = (uint8_t)(rate >> 16);
    line[3] = (uint8_t)(rate >> 24);
    line[4] = stop == 2 ? 2 : 0;
    line[5] = cdc_parity(rp);
    line[6] = (uint8_t)bits;

    if (ctrl(u, ACM_OUT, ACM_SET_LINE_CODING, 0, (uint16_t)u->ctl_if, line, 7) < 0)
    {
        return -RIG_EIO;
    }

    rig_debug(RIG_DEBUG_VERBOSE, "%s: %d baud on control interface %d\n", __func__,
              rate, u->ctl_if);
    return RIG_OK;
}

static int acm_set_lines(struct usbser *u)
{
    uint16_t v = (uint16_t)((u->dtr ? 0x01 : 0) | (u->rts ? 0x02 : 0));

    return ctrl(u, ACM_OUT, ACM_SET_CONTROL_LINE, v, (uint16_t)u->ctl_if, NULL, 0) < 0
           ? -RIG_EIO : RIG_OK;
}

/* CTS, DSR and DCD arrive as notifications on an interrupt endpoint, which
 * this does not read: get_status is not implemented. */
static const usbser_chip_t cdc_acm = { "CDC-ACM", acm_setup, acm_set_lines, NULL, NULL, NULL };

static const struct
{
    uint16_t vid, pid;
    const usbser_chip_t *chip;
} usbser_ids[] =
{
    { 0x10c4, 0xea60, &cp210x },        /* CP2102/CP2104/CP2109: Icom IC-7100/7300, many cables */
    { 0x10c4, 0xea70, &cp210x },        /* CP2105: Yaesu FT-710, FT-991A */
    { 0x10c4, 0xea71, &cp210x },        /* CP2108 */
    { 0x0403, 0x6001, &ftdi },          /* FT232R */
    { 0x0403, 0x6010, &ftdi },          /* FT2232H */
    { 0x0403, 0x6011, &ftdi },          /* FT4232H */
    { 0x0403, 0x6014, &ftdi },          /* FT232H */
    { 0x0403, 0x6015, &ftdi },          /* FT230X, FT231X, FT234XD */
    { 0x1a86, 0x7523, &ch34x },         /* CH340 */
    { 0x1a86, 0x5523, &ch34x },         /* CH341A */
    { 0x067b, 0x2303, &pl2303 },        /* PL2303 (01, T, HX) */
    { 0x067b, 0x23a3, &pl2303 },        /* PL2303GC (HXN) */
    { 0x067b, 0x23b3, &pl2303 },        /* PL2303GB */
    { 0x067b, 0x23c3, &pl2303 },        /* PL2303GT */
    { 0x067b, 0x23d3, &pl2303 },        /* PL2303GL */
    { 0x067b, 0x23e3, &pl2303 },        /* PL2303GE */
    { 0x067b, 0x23f3, &pl2303 },        /* PL2303GS */
};

static const usbser_chip_t *chip_for(unsigned int vid, unsigned int pid)
{
    size_t i;

    for (i = 0; i < sizeof(usbser_ids) / sizeof(usbser_ids[0]); i++)
    {
        if (usbser_ids[i].vid == vid && usbser_ids[i].pid == pid)
        {
            return usbser_ids[i].chip;
        }
    }

    return NULL;
}

/* ---- finding the device ---- */

static int sysfs_read(const char *dev, const char *name, char *out, size_t len)
{
    char p[512];
    FILE *f;

    snprintf(p, sizeof(p), "%s/%s/%s", USBSER_SYSFS, dev, name);
    f = fopen(p, "r");

    if (!f)
    {
        return -1;
    }

    if (!fgets(out, (int)len, f))
    {
        fclose(f);
        return -1;
    }

    fclose(f);
    out[strcspn(out, "\r\n")] = '\0';
    return 0;
}

/* The usbfs node of the first device matching vid:pid[:serial]; vid 0: any
 * supported chip. */
static int find_node(unsigned int vid, unsigned int pid, const char *serial,
                     char *node, size_t len)
{
    DIR *dir = opendir(USBSER_SYSFS);
    struct dirent *e;
    int found = -1;

    if (!dir)
    {
        return -1;
    }

    while (found < 0 && (e = readdir(dir)))
    {
        char v[16], p[16], s[128] = "", bus[16], dev[16];
        unsigned int dv, dp;

        if (e->d_name[0] == '.' || strchr(e->d_name, ':'))
        {
            continue;                   /* interfaces have a ':' */
        }

        if (sysfs_read(e->d_name, "idVendor", v, sizeof(v))
                || sysfs_read(e->d_name, "idProduct", p, sizeof(p)))
        {
            continue;
        }

        dv = (unsigned int)strtoul(v, NULL, 16);
        dp = (unsigned int)strtoul(p, NULL, 16);

        if (vid ? (dv != vid || dp != pid) : !chip_for(dv, dp))
        {
            continue;
        }

        sysfs_read(e->d_name, "serial", s, sizeof(s));

        if (serial && *serial && strcmp(serial, s))
        {
            continue;
        }

        if (sysfs_read(e->d_name, "busnum", bus, sizeof(bus))
                || sysfs_read(e->d_name, "devnum", dev, sizeof(dev)))
        {
            continue;
        }

        snprintf(node, len, "/dev/bus/usb/%03d/%03d", atoi(bus), atoi(dev));
        rig_debug(RIG_DEBUG_VERBOSE, "%s: %04x:%04x \"%s\" is %s\n", __func__, dv,
                  dp, s, node);
        found = 0;
    }

    closedir(dir);
    return found;
}

/* The first interface with a bulk IN and a bulk OUT endpoint (or interface
 * "want"), from the descriptors usbfs returns on read(): the device's, then
 * its configuration's.  Also what the chips need from them: the device's
 * class, EP0 size and versions, the IN endpoint's packet size, the number
 * of interfaces, and for a CDC data interface its control interface (from
 * the Union descriptor, else the IAD, else the interface before it).  On a
 * device not in usbser_ids[] only a CDC-ACM function will do: its other
 * interfaces are no chip's we know (the Raspberry Pi Debug Probe lists its
 * debug interface before its UART). */
static int find_endpoints(struct usbser *u, int want, unsigned int *vid,
                          unsigned int *pid)
{
    uint8_t d[4096];
    uint8_t cls[MAX_IF];                /* bInterfaceClass by number */
    int sub_acm[MAX_IF];                /* subclass 2 (ACM) under class 2 */
    int union_ctl[MAX_IF];              /* data interface -> control, from Union */
    struct { int ifno; unsigned int in, out, mps, out_mps; } cand[MAX_IF];
    int ncand = 0, vendor_skipped = 0;
    int iad_first = -1, iad_count = 0;
    ssize_t n, i;
    int cur = -1, k;
    unsigned int in = 0, out = 0, mps = 0, out_mps = 0;

    memset(cls, 0, sizeof(cls));
    memset(sub_acm, 0, sizeof(sub_acm));

    for (k = 0; k < MAX_IF; k++) { union_ctl[k] = -1; }

    USBSER_LSEEK(u->usbfd, 0, SEEK_SET);
    n = USBSER_READ(u->usbfd, d, sizeof(d));

    if (n < 18 || d[1] != 1)
    {
        rig_debug(RIG_DEBUG_ERR, "%s: no device descriptor\n", __func__);
        return -RIG_EIO;
    }

    u->bcd_usb = (unsigned int)(d[2] | d[3] << 8);
    u->dev_class = d[4];
    u->mps0 = d[7];
    *vid = (unsigned int)(d[8] | d[9] << 8);
    *pid = (unsigned int)(d[10] | d[11] << 8);
    u->bcd_device = (unsigned int)(d[12] | d[13] << 8);
    u->ninterfaces = 0;

    /* Only use the default alternate setting. We never switch settings on
     * the caller's interface. Which one is the serial function is
     * decided below, once the Union and IAD descriptors are all known */
    for (i = d[0]; ; i += d[i])
    {
        int end = !(i + 2 <= n && d[i] >= 2) || d[i] > n - i;   /* or cut off */

        if (end || (d[i + 1] == 4 && d[i] >= 9))        /* interface, or the end */
        {
            if (cur >= 0 && cur < MAX_IF && in && out && ncand < MAX_IF)
            {
                for (k = 0; k < ncand && cand[k].ifno != cur; k++) { }

                if (k == ncand)
                {
                    cand[ncand].ifno = cur;
                    cand[ncand].in = in;
                    cand[ncand].out = out;
                    cand[ncand].mps = mps;
                    cand[ncand].out_mps = out_mps;
                    ncand++;
                }
            }

            if (end)
            {
                break;
            }

            cur = d[i + 2];
            in = out = mps = out_mps = 0;

            if (d[i + 3] != 0)
            {
                cur = -1;
                continue;
            }

            u->ninterfaces++;

            if (cur < MAX_IF)
            {
                cls[cur] = d[i + 5];
                sub_acm[cur] = d[i + 5] == 2 && d[i + 6] == 2;
            }
        }
        else if (d[i + 1] == 0x0b && d[i] >= 8 && d[i + 4] == 2 && d[i + 5] == 2)
        {
            /* an IAD grouping a CDC-ACM function: the one holding "want" */
            if (want < 0 ? iad_first < 0 : (want >= d[i + 2] && want < d[i + 2] + d[i + 3]))
            {
                iad_first = d[i + 2];
                iad_count = d[i + 3];
            }
        }
        else if (cur >= 0 && d[i + 1] == 0x24 && d[i] >= 5 && d[i + 2] == 0x06)
        {
            /* CDC Union: bMasterInterface, then its bSlaveInterfaces */
            for (k = 4; k < d[i]; k++)
            {
                if (d[i + k] < MAX_IF) { union_ctl[d[i + k]] = d[i + 3]; }
            }
        }
        else if (d[i + 1] == 5 && d[i] >= 7 && cur >= 0 && (d[i + 3] & 3) == 2)   /* bulk */
        {
            if (d[i + 2] & 0x80)
            {
                if (!in)
                {
                    in = d[i + 2];
                    mps = (unsigned int)(d[i + 4] | (d[i + 5] & 0x07) << 8);
                }
            }
            else if (!out)
            {
                out = d[i + 2];
                out_mps = (unsigned int)(d[i + 4] | (d[i + 5] & 0x07) << 8);
            }
        }
    }

    /* The first candidate (or the one asked for) that is a serial port.  A
     * CDC data interface is one only with an ACM control interface: the
     * Union's master when there is a Union (a CDC Ethernet function has the
     * same Union and a data interface with two bulk endpoints, and is not
     * touched), else the ACM IAD holding it, else an ACM interface just
     * before it. */
    for (k = 0; k < ncand; k++)
    {
        int c = cand[k].ifno, ctl = -1;
        int cdc = cls[c] == 0x0a || sub_acm[c];

        if (want >= 0 && c != want)
        {
            continue;
        }

        if (sub_acm[c])
        {
            ctl = c;                                    /* one interface does both */
        }
        else if (cls[c] == 0x0a && union_ctl[c] >= 0)
        {
            ctl = union_ctl[c] < MAX_IF && sub_acm[union_ctl[c]] ? union_ctl[c] : -1;
        }
        else if (cls[c] == 0x0a && iad_first >= 0 && c >= iad_first && c < iad_first + iad_count)
        {
            ctl = iad_first;
        }
        else if (cls[c] == 0x0a && c > 0 && sub_acm[c - 1])
        {
            ctl = c - 1;
        }

        if (cdc && ctl < 0)
        {
            rig_debug(RIG_DEBUG_VERBOSE, "%s: interface %d is a CDC data interface of no "
                      "ACM function: not a serial port\n", __func__, c);
            continue;
        }

        if (!cdc && !chip_for(*vid, *pid))
        {
            rig_debug(RIG_DEBUG_VERBOSE, "%s: interface %d is not CDC, and %04x:%04x is "
                      "no chip known here: not a serial port\n", __func__, c, *vid, *pid);
            vendor_skipped = 1;
            continue;
        }

        u->ifno = c;
        u->ep_in = cand[k].in;
        u->ep_out = cand[k].out;
        u->in_mps = cand[k].mps;
        u->out_mps = cand[k].out_mps;
        u->ctl_if = ctl;
        u->cdc_data = cdc;
        return RIG_OK;
    }

    if (vendor_skipped)
    {
        rig_debug(RIG_DEBUG_ERR, "%s: %04x:%04x is not a supported USB-serial chip\n",
                  __func__, *vid, *pid);
        return -RIG_ENIMPL;
    }

    rig_debug(RIG_DEBUG_ERR, "%s: %04x:%04x has no serial bulk endpoint pair%s\n",
              __func__, *vid, *pid, want >= 0 ? " on that interface" : "");
    return -RIG_EIO;
}

/* ---- the pump ---- */

/* A pump stopping.  The last one to stop after the adapter went away hangs
 * up the pseudo-terminal, so Hamlib's reads and writes on it fail (EIO)
 * instead of writes going nowhere until a reply times out. */
static void pump_done(struct usbser *u)
{
    if (__atomic_sub_fetch(&u->pumps, 1, __ATOMIC_ACQ_REL) == 0
            && (FLAG_GET(u->gone) || FLAG_GET(u->failed)))
    {
        pthread_mutex_lock(&u->tx_lock);        /* a live setup may be looking at it */

        if (u->master >= 0)
        {
            close(u->master);
            u->master = -1;
        }

        pthread_mutex_unlock(&u->tx_lock);
    }
}

/* XON/XOFF as a tty does it: the rig's XOFF holds what is still queued for
 * it, here and in tx_pump, not only Hamlib's next write.  The bytes go on to
 * the pseudo-terminal, whose IXON keeps them from the reply parser. */
static void xonxoff_scan(struct usbser *u, const uint8_t *b, int n)
{
    int i;

    if (!FLAG_GET(u->xonxoff))
    {
        return;
    }

    for (i = 0; i < n; i++)
    {
        if (b[i] == USBSER_XOFF) { FLAG_SET(u->held, 1); }
        else if (b[i] == USBSER_XON) { FLAG_SET(u->held, 0); }
    }
}

static int unplugged(int err)
{
    return err == ENODEV || err == ESHUTDOWN;
}

static void *rx_pump(void *arg)
{
    struct usbser *u = arg;
    uint8_t b[1024];
    unsigned int stalls = 0;
    /* One packet per transfer: usbfs hands back nothing of a transfer that
     * times out, so a longer one would drop the full packets that arrived
     * before the deadline. */
    size_t want = u->in_mps ? u->in_mps : 64;

    if (want > sizeof(b))
    {
        want = sizeof(b);
    }

    while (FLAG_GET(u->run) && !FLAG_GET(u->gone) && !FLAG_GET(u->failed))
    {
        int n = bulk(u, u->ep_in, b, want, 100);
        int off = 0;

        if (n < 0)
        {
            if (unplugged(errno))
            {
                rig_debug(RIG_DEBUG_ERR, "%s: adapter gone\n", __func__);
                FLAG_SET(u->gone, 1);
                break;
            }

            if (errno == EPIPE)
            {
                unsigned int ep = u->ep_in;

                if (++stalls > 3 || USBSER_IOCTL(u->usbfd, USBDEVFS_CLEAR_HALT, &ep) < 0)
                {
                    FLAG_SET(u->failed, 1);
                    break;
                }

                continue;
            }

            if (errno == ETIMEDOUT)
            {
                stalls = 0;   /* the endpoint accepted an idle read */
            }
            else
            {
                hl_usleep(20 * 1000);
            }

            continue;
        }

        stalls = 0;

        if (u->chip->rx_filter)
        {
            n = u->chip->rx_filter(u, b, n);
        }

        xonxoff_scan(u, b, n);

        /* the master is non-blocking: with nobody reading the port, this
         * waits for room, but never past a close */
        while (off < n && FLAG_GET(u->run) && !FLAG_GET(u->closing)
                && !FLAG_GET(u->gone) && !FLAG_GET(u->failed))
        {
            ssize_t w = write(u->master, b + off, (size_t)(n - off));

            if (w < 0)
            {
                if (errno == EINTR || errno == EAGAIN)
                {
                    hl_usleep(1000);
                    continue;
                }

                break;
            }

            off += (int)w;
        }
    }

    pump_done(u);
    return NULL;
}

/* Send n bytes, a packet at a time: a failed bulk OUT may have sent part
 * of a longer transfer, and nothing says how much.  A packet that times out
 * (the chip holding back: its FIFO full, flow control) or stalls is sent
 * again, a short write goes on from where it stopped; when nothing goes for
 * 2 s the port fails, as an unplugged one does, so the caller sees it
 * rather than its bytes being dropped while the port looks fine.  Each
 * packet the chip takes moves tx_done_ns on by its time on the line.  A rig
 * holding output with XOFF holds it here for as long as it likes, but past a
 * close only for TX_DRAIN_MAX_NS.  With tx_lock held. */
static int tx_send(struct usbser *u, const uint8_t *b, size_t n)
{
    size_t mps = u->out_mps ? u->out_mps : 64, off = 0;
    uint64_t give_up = mono_ns() + 2000000000ULL;

    while (off < n)
    {
        size_t k = n - off < mps ? n - off : mps;
        int r;

        /* One deadline for the entire drain, including multiple XOFFs. */
        if (FLAG_GET(u->gone) || FLAG_GET(u->failed)
                || (FLAG_GET(u->closing) && mono_ns() >= u->close_deadline))
        {
            return -1;
        }

        if (FLAG_GET(u->held))
        {
            hl_usleep(XOFF_POLL_US);
            give_up = mono_ns() + 2000000000ULL;
            continue;
        }

        r = bulk(u, u->ep_out, (void *)(b + off), k, 500);

        if (r > 0)
        {
            uint64_t t = mono_ns();

            off += (size_t)r;
            u->tx_done_ns = (u->tx_done_ns > t ? u->tx_done_ns : t)
                            + (uint64_t)r * u->char_ns;
            give_up = t + 2000000000ULL;
            continue;
        }

        if (r < 0 && unplugged(errno))
        {
            rig_debug(RIG_DEBUG_ERR, "%s: adapter gone\n", __func__);
            FLAG_SET(u->gone, 1);
            return -1;
        }

        if (r < 0 && errno == EPIPE)
        {
            unsigned int ep = u->ep_out;

            USBSER_IOCTL(u->usbfd, USBDEVFS_CLEAR_HALT, &ep);
        }

        if (mono_ns() > give_up)
        {
            rig_debug(RIG_DEBUG_ERR, "%s: the adapter takes no output: %s\n", __func__,
                      r < 0 ? strerror(errno) : "nothing sent");
            FLAG_SET(u->failed, 1);
            return -1;
        }

        if (r < 0 && errno != ETIMEDOUT)
        {
            hl_usleep(10 * 1000);
        }
    }

    return 0;
}

/* Until close, and then what is still queued: bytes written just before
 * a close reach the adapter. */
static void *tx_pump(void *arg)
{
    struct usbser *u = arg;
    uint8_t b[512];
    int closing = 0;

    while (!FLAG_GET(u->gone) && !FLAG_GET(u->failed))
    {
        struct pollfd p;
        ssize_t n = 0;
        int r = 0;

        p.fd = u->master;
        p.events = POLLIN;
        p.revents = 0;

        if (poll(&p, 1, closing ? 0 : PUMP_POLL_MS) > 0 && (p.revents & POLLIN))
        {
            /* read and sent under tx_lock: a live setup that finds the
             * queue empty knows no byte is on its way to the chip */
            pthread_mutex_lock(&u->tx_lock);
            n = read(u->master, b, sizeof(b));

            if (n > 0)
            {
                r = tx_send(u, b, (size_t)n);
            }

            pthread_mutex_unlock(&u->tx_lock);
        }

        if (n > 0)
        {
            if (r < 0)
            {
                break;
            }

            continue;
        }

        /* Seeing the close is not enough: the caller may have written its
         * last command after this poll timed out and before it closed.  The
         * queue is empty only when a look made after seeing the close finds
         * nothing. */
        if (closing)
        {
            break;
        }

        if (FLAG_GET(u->closing))
        {
            closing = 1;
        }
    }

    pump_done(u);
    return NULL;
}

/* ---- the interface ---- */

int usb_serial_is_path(const char *pathname)
{
    return pathname && (!strncmp(pathname, "usb:", 4)
                        || !strncmp(pathname, "usbfd:", 6));
}

int usb_serial_is_fd(int fd)
{
    int r;

    pthread_mutex_lock(&usbser_lock);
    r = by_fd(fd) != NULL;
    pthread_mutex_unlock(&usbser_lock);
    return r;
}

/* Release a claimed interface, and give it back to a kernel driver that
 * had it. */
static void give_back(struct usbser *u, int ifno)
{
    unsigned int i = (unsigned int)ifno;
    struct usbdevfs_ioctl c;

    /* only what take() claimed: an interface found and then refused (an
     * unsupported chip behind "usbfd:N") is the caller's, left as it is */
    if (ifno < 0 || ifno >= MAX_IF || u->usbfd < 0 || !(u->claimed & (1U << ifno)))
    {
        return;
    }

    /* Keep holds until release() clears the slot, after driver reconnect. */
    u->claimed &= ~(1U << ifno);
    USBSER_IOCTL(u->usbfd, USBDEVFS_RELEASEINTERFACE, &i);
    c.ifno = ifno;
    c.ioctl_code = USBDEVFS_CONNECT;
    c.data = NULL;
    USBSER_IOCTL(u->usbfd, USBDEVFS_IOCTL, &c);
}

/* Interface ifno on this port's descriptor, unless another port of this
 * process has it on the same one: the kernel's claim does not tell two
 * ports on one descriptor apart.  Under usbser_lock, so two opens at once
 * cannot both have it. */
static int hold(struct usbser *u, int ifno)
{
    int j, shared = 0;

    pthread_mutex_lock(&usbser_lock);

    for (j = 0; j < USBSER_MAX; j++)
    {
        if (&usbser[j] != u && usbser[j].used && usbser[j].holds_fd == u->usbfd
                && (usbser[j].holds & (1U << ifno)))
        {
            shared = 1;
        }
    }

    if (!shared)
    {
        u->holds |= 1U << ifno;
        u->holds_fd = u->usbfd;
    }

    pthread_mutex_unlock(&usbser_lock);
    return !shared;
}

/* Claim an interface, detaching a kernel driver bound to it (cp210x,
 * ftdi_sio, cdc_acm on a PC) for now, but not another program's usbfs
 * claim: a second open of the same port is refused, the first keeps it. */
static int take(struct usbser *u, int ifno)
{
    struct usbdevfs_disconnect_claim dc;
    unsigned int i = (unsigned int)ifno;
    int ours = 1;

    if (ifno < 0 || ifno >= MAX_IF)
    {
        rig_debug(RIG_DEBUG_ERR, "%s: interface %d out of range\n", __func__, ifno);
        return -RIG_EIO;
    }

    if (!hold(u, ifno))
    {
        rig_debug(RIG_DEBUG_ERR, "%s: interface %d: in use by another port on this "
                  "descriptor\n", __func__, ifno);
        return -RIG_EACCESS;
    }

    memset(&dc, 0, sizeof(dc));
    dc.interface = i;
    dc.flags = USBDEVFS_DISCONNECT_CLAIM_EXCEPT_DRIVER;
    snprintf(dc.driver, sizeof(dc.driver), "usbfs");

    if (USBSER_IOCTL(u->usbfd, USBDEVFS_DISCONNECT_CLAIM, &dc) < 0)
    {
        int busy = errno == EBUSY;

        /* Busy: usbfs holds it, for another file or for this one.  On this
         * one CLAIMINTERFACE succeeds, the claim being there already: the
         * app that passed "usbfd:N" made it, and it stays the app's.  Not
         * busy: a kernel without DISCONNECT_CLAIM; a plain claim, then. */
        if (USBSER_IOCTL(u->usbfd, USBDEVFS_CLAIMINTERFACE, &i) < 0)
        {
            busy = errno == EBUSY;
            rig_debug(RIG_DEBUG_ERR, "%s: cannot claim interface %d: %s\n", __func__,
                      ifno, busy ? "in use by another program" : strerror(errno));
            pthread_mutex_lock(&usbser_lock);
            u->holds &= ~(1U << ifno);
            pthread_mutex_unlock(&usbser_lock);
            return busy ? -RIG_EACCESS : -RIG_EIO;
        }

        ours = !busy;
    }

    if (ours)
    {
        u->claimed |= 1U << ifno;       /* give_back() releases it at close */
    }

    return RIG_OK;
}

/* Tear a port down and free its slot.  Called without usbser_lock: the
 * slot is either not yet visible (a failed open) or marked closing, so no
 * other call reaches it, and the wait for the line and the thread joins
 * hold up nobody else's PTT.  A usb_serial_setup() that found it before it
 * was marked is let finish first. */
static void release(struct usbser *u)
{
    pthread_mutex_lock(&usbser_lock);

    while (u->inuse)
    {
        pthread_cond_wait(&usbser_idle, &usbser_lock);
    }

    pthread_mutex_unlock(&usbser_lock);

    if (FLAG_GET(u->run))
    {
        /* RX must still be able to receive XON while TX drains. */
        pthread_join(u->tx, NULL);
        FLAG_SET(u->run, 0);
        pthread_join(u->rx, NULL);
    }

    /* USB only says the chip took the bytes: they are still going out at the
     * line's rate, so wait for that before the chip's fini disables its UART
     * (CP210x) */
    if (!FLAG_GET(u->gone) && u->tx_done_ns)
    {
        uint64_t t = mono_ns(), end = u->tx_done_ns + 2 * u->char_ns + TX_DRAIN_MARGIN_NS;

        if (end > u->close_deadline) { end = u->close_deadline; }

        if (end > t)
        {
            hl_usleep((end - t) / 1000);
        }
    }

    if (u->chip && u->ifno >= 0 && !FLAG_GET(u->gone))
    {
        u->rts = u->dtr = 0;
        u->chip->set_lines(u);

        if (u->chip->fini) { u->chip->fini(u); }
    }

    give_back(u, u->ifno);

    if (u->ctl_if != u->ifno)
    {
        give_back(u, u->ctl_if);
    }

    if (u->own_usbfd && u->usbfd >= 0) { USBSER_CLOSE(u->usbfd); }
    if (u->slave >= 0) { close(u->slave); }
    if (u->master >= 0) { close(u->master); }

    pthread_mutex_destroy(&u->control_lock);
    pthread_mutex_destroy(&u->tx_lock);
    pthread_mutex_lock(&usbser_lock);
    memset(u, 0, sizeof(*u));
    pthread_mutex_unlock(&usbser_lock);
}

int usb_serial_open(hamlib_port_t *rp)
{
    struct usbser *u = NULL;
    char spec[HAMLIB_FILPATHLEN];
    char *a = spec, *at;
    char node[HAMLIB_FILPATHLEN] = "";
    int want = -1;
    char tty[64];
    unsigned int vid = 0, pid = 0;
    struct termios t;
    int i, err = -RIG_EIO;

    pthread_mutex_lock(&usbser_lock);

    for (i = 0; i < USBSER_MAX && !u; i++)
    {
        if (!usbser[i].used)
        {
            u = &usbser[i];
        }
    }

    if (!u)
    {
        pthread_mutex_unlock(&usbser_lock);
        rig_debug(RIG_DEBUG_ERR, "%s: too many USB-serial ports open\n", __func__);
        return -RIG_ENOMEM;
    }

    memset(u, 0, sizeof(*u));
    u->used = 1;
    u->usbfd = u->master = u->slave = u->ifno = u->ctl_if = u->holds_fd = -1;
    pthread_mutex_init(&u->tx_lock, NULL);
    pthread_mutex_init(&u->control_lock, NULL);
    pthread_mutex_unlock(&usbser_lock);

    /* "...@N": interface N of a multi-port chip (the CP2105's second UART),
     * the whole of N a decimal number: "@0x1" is not interface 0 */
    snprintf(spec, sizeof(spec), "%s", rp->pathname);
    at = strrchr(spec, '@');

    if (at)
    {
        char *end;
        long n;

        errno = 0;
        n = strtol(at + 1, &end, 10);

        if (at[1] < '0' || at[1] > '9' || *end != '\0' || errno || n >= MAX_IF)
        {
            rig_debug(RIG_DEBUG_ERR, "%s: bad interface in \"%s\" (@N, N below %d)\n",
                      __func__, rp->pathname, MAX_IF);
            err = -RIG_EINVAL;
            goto fail;
        }

        want = (int)n;
        *at = '\0';
    }

    if (!strncmp(a, "usbfd:", 6))
    {
        char *end;
        long fd;

        errno = 0;
        fd = strtol(a + 6, &end, 10);

        /* the whole of it a descriptor number: "usbfd:typo" is not stdin */
        if (a[6] < '0' || a[6] > '9' || *end != '\0' || errno || fd > INT_MAX)
        {
            rig_debug(RIG_DEBUG_ERR, "%s: bad descriptor \"%s\" (usbfd:N)\n", __func__,
                      rp->pathname);
            err = -RIG_EINVAL;
            goto fail;
        }

        u->usbfd = (int)fd;
    }
    else
    {
        a += 4;

        if (*a == '/')
        {
            snprintf(node, sizeof(node), "%s", a);
        }
        else
        {
            char serial[128] = "";
            int end = 0;

            /* vid:pid, then nothing or ":serial" */
            if (*a && (sscanf(a, "%4x:%4x%n", &vid, &pid, &end) < 2 || !vid
                       || (a[end] != '\0' && a[end] != ':')
                       || (a[end] == ':' && sscanf(a + end, ":%127[^\n]", serial) < 1)))
            {
                rig_debug(RIG_DEBUG_ERR, "%s: bad device \"%s\" (usb:VVVV:PPPP[:serial])\n",
                          __func__, rp->pathname);
                err = -RIG_EINVAL;
                goto fail;
            }

            if (find_node(vid, pid, serial, node, sizeof(node)) < 0)
            {
                rig_debug(RIG_DEBUG_ERR, "%s: no USB-serial adapter matches \"%s\"\n",
                          __func__, rp->pathname);
                goto fail;
            }
        }

        u->usbfd = USBSER_OPEN(node, O_RDWR | O_CLOEXEC);

        if (u->usbfd < 0)
        {
            rig_debug(RIG_DEBUG_ERR, "%s: cannot open %s: %s\n", __func__, node,
                      strerror(errno));
            err = errno == EACCES ? -RIG_EACCESS : -RIG_EIO;
            goto fail;
        }

        u->own_usbfd = 1;
    }

    if ((err = find_endpoints(u, want, &vid, &pid)) != RIG_OK)
    {
        goto fail;
    }

    u->chip = chip_for(vid, pid);

    if (!u->chip && u->cdc_data)
    {
        u->chip = &cdc_acm;             /* a class device: any vendor's */
    }

    if (!u->chip)
    {
        rig_debug(RIG_DEBUG_ERR, "%s: %04x:%04x is not a supported USB-serial chip\n",
                  __func__, vid, pid);
        err = -RIG_ENIMPL;
        goto fail;
    }

    if (u->chip != &cdc_acm)
    {
        u->ctl_if = -1;
    }

    if ((err = take(u, u->ifno)) != RIG_OK)
    {
        u->ifno = u->ctl_if = -1;
        goto fail;
    }

    if (u->ctl_if >= 0 && u->ctl_if != u->ifno && (err = take(u, u->ctl_if)) != RIG_OK)
    {
        u->ctl_if = -1;
        goto fail;
    }

    if ((err = u->chip->setup(u, rp, 0)) != RIG_OK || (err = u->chip->set_lines(u)) != RIG_OK)
    {
        goto fail;
    }

    line_time(u, rp);

    u->master = posix_openpt(O_RDWR | O_NOCTTY | O_CLOEXEC);

    if (u->master < 0 || grantpt(u->master) || unlockpt(u->master)
            || ptsname_r(u->master, tty, sizeof(tty)))
    {
        rig_debug(RIG_DEBUG_ERR, "%s: no pseudo-terminal: %s\n", __func__,
                  strerror(errno));
        err = -RIG_EIO;
        goto fail;
    }

    if (tcgetattr(u->master, &t) == 0)
    {
        cfmakeraw(&t);
        tcsetattr(u->master, TCSANOW, &t);
    }

    fcntl(u->master, F_SETFL, fcntl(u->master, F_GETFL) | O_NONBLOCK);

    u->slave = open(tty, O_RDWR | O_NOCTTY | O_NDELAY | O_CLOEXEC);

    if (u->slave < 0)
    {
        rig_debug(RIG_DEBUG_ERR, "%s: cannot open %s: %s\n", __func__, tty,
                  strerror(errno));
        err = -RIG_EIO;
        goto fail;
    }

    FLAG_SET(u->run, 1);
    u->pumps = 2;

    if (USBSER_PTHREAD_CREATE(&u->rx, NULL, rx_pump, u))
    {
        FLAG_SET(u->run, 0);
        err = -RIG_EIO;
        goto fail;
    }

    if (USBSER_PTHREAD_CREATE(&u->tx, NULL, tx_pump, u))
    {
        FLAG_SET(u->run, 0);
        pthread_join(u->rx, NULL);
        err = -RIG_EIO;
        goto fail;
    }

    rig_debug(RIG_DEBUG_VERBOSE,
              "%s: %s %04x:%04x interface %d (in 0x%02x, out 0x%02x) on %s\n", __func__,
              u->chip->name, vid, pid, u->ifno, u->ep_in, u->ep_out, tty);
    pthread_mutex_lock(&usbser_lock);
    u->ready = 1;                       /* by_fd() finds it from now on */
    pthread_mutex_unlock(&usbser_lock);
    return u->slave;

fail:
    release(u);
    /* never a descriptor: 0 would hand the caller stdin as the port */
    return err < 0 ? err : -RIG_EIO;
}

/* The registry protects lifetimes only. In particular a slow control
 * transfer on one radio must never hold up PTT on another. */
static struct usbser *retain_port(int fd)
{
    struct usbser *u;

    pthread_mutex_lock(&usbser_lock);
    u = by_fd(fd);

    if (u) { u->inuse++; }

    pthread_mutex_unlock(&usbser_lock);
    return u;
}

static void drop_port(struct usbser *u)
{
    pthread_mutex_lock(&usbser_lock);

    if (--u->inuse == 0) { pthread_cond_broadcast(&usbser_idle); }

    pthread_mutex_unlock(&usbser_lock);
}

static int port_stopped(struct usbser *u)
{
    return FLAG_GET(u->closing) || FLAG_GET(u->gone) || FLAG_GET(u->failed);
}

/* serial_setup() runs on the pseudo-terminal too (raw mode, its termios
 * checks); this gives the chip the port's line settings.  The port is
 * running, so like tcsetattr(TCSADRAIN) on a tty this first lets what
 * Hamlib wrote go out at the old settings: a PCR1000 is told its new rate
 * at the old one, and the next byte goes at the new one.  Until the chip has
 * the new settings tx_pump sends nothing. */
static int live_setup(struct usbser *u, const hamlib_port_t *rp)
{
    uint64_t give_up = mono_ns() + TX_DRAIN_MAX_NS;
    int r;

    for (;;)
    {
        struct pollfd p;
        uint64_t end;

        if (port_stopped(u)) { return -RIG_EIO; }
        if (mono_ns() >= give_up) { return -RIG_ETIMEOUT; }

        /* XOFF can hold tx_lock indefinitely. Never block close behind it. */
        r = pthread_mutex_trylock(&u->tx_lock);

        if (r == EBUSY)
        {
            hl_usleep(DRAIN_POLL_US);
            continue;
        }

        if (r) { return -RIG_EIO; }

        p.fd = u->master;
        p.events = POLLIN;
        p.revents = 0;
        r = poll(&p, 1, 0);

        if (p.fd < 0 || (r < 0 && errno != EINTR) || (p.revents & (POLLERR | POLLHUP | POLLNVAL)))
        {
            pthread_mutex_unlock(&u->tx_lock);
            return -RIG_EIO;
        }

        end = u->tx_done_ns ? u->tx_done_ns + 2 * u->char_ns + TX_DRAIN_MARGIN_NS : 0;

        if (end > give_up)
        {
            pthread_mutex_unlock(&u->tx_lock);
            return -RIG_ETIMEOUT;
        }

        /* Recheck the PTY after each wait. More output may have arrived. */
        if (r == 0 && mono_ns() >= end && !pthread_mutex_trylock(&u->control_lock))
        {
            break;
        }

        pthread_mutex_unlock(&u->tx_lock);
        hl_usleep(DRAIN_POLL_US);
    }

    if (port_stopped(u)) { r = -RIG_EIO; }
    else if (mono_ns() >= give_up) { r = -RIG_ETIMEOUT; }
    else { r = u->chip->setup(u, rp, 1); }

    if (r == RIG_OK)
    {
        /* Do not change the PTY's IXON on a failed drain. Keep the port
         * reference and control lock until the PTY matches the UART. */
        struct termios t;

        if (tcgetattr(u->slave, &t) == 0)
        {
            cfmakeraw(&t);
            if (rp->parm.serial.handshake == RIG_HANDSHAKE_XONXOFF)
            {
                t.c_iflag |= IXON;
            }

            tcsetattr(u->slave, TCSANOW, &t);
        }

        line_time(u, rp);
        FLAG_SET(u->xonxoff, rp->parm.serial.handshake == RIG_HANDSHAKE_XONXOFF);

        if (!FLAG_GET(u->xonxoff))
        {
            FLAG_SET(u->held, 0);
        }
    }

    pthread_mutex_unlock(&u->control_lock);
    pthread_mutex_unlock(&u->tx_lock);
    return r;
}

int usb_serial_setup(hamlib_port_t *rp)
{
    struct usbser *u;
    int r;

    /* A PTT or DCD port, which uses only the lines, is opened with no
     * framing and gets 8N1; this is the CAT port's setup, and as on a tty
     * data or stop bits of zero or less are refused, not taken for a
     * default. */
    if (rp->parm.serial.data_bits <= 0 || rp->parm.serial.stop_bits <= 0)
    {
        rig_debug(RIG_DEBUG_ERR, "%s: %d data bits, %d stop bits: not supported\n",
                  __func__, rp->parm.serial.data_bits, rp->parm.serial.stop_bits);
        return -RIG_EINVAL;
    }

    u = retain_port(rp->fd);

    if (!u) { return -RIG_EINVAL; }

    r = live_setup(u, rp);
    drop_port(u);
    return r;
}

static int set_line(int fd, int rts, int state)
{
    struct usbser *u = retain_port(fd);
    int r = -RIG_EIO;

    if (!u) { return -RIG_EINVAL; }

    pthread_mutex_lock(&u->control_lock);

    if (!port_stopped(u))
    {
        int old_rts = u->rts, old_dtr = u->dtr;

        if (rts) { u->rts = state != 0; }
        else { u->dtr = state != 0; }

        r = u->chip->set_lines(u);

        if (r != RIG_OK)
        {
            /* the lines are as they were: a failed RTS (PTT) must not be
             * sent again by the next DTR change */
            u->rts = old_rts;
            u->dtr = old_dtr;
        }
    }

    pthread_mutex_unlock(&u->control_lock);
    drop_port(u);
    return r;
}

int usb_serial_set_rts(int fd, int state) { return set_line(fd, 1, state); }
int usb_serial_set_dtr(int fd, int state) { return set_line(fd, 0, state); }

static int get_line(int fd, int rts, int *state)
{
    struct usbser *u;
    int r = -RIG_EIO;

    if (!state) { return -RIG_EINVAL; }

    u = retain_port(fd);

    if (!u) { return -RIG_EINVAL; }

    pthread_mutex_lock(&u->control_lock);

    if (!port_stopped(u))
    {
        *state = rts ? u->rts : u->dtr;
        r = RIG_OK;
    }

    pthread_mutex_unlock(&u->control_lock);
    drop_port(u);
    return r;
}

int usb_serial_get_rts(int fd, int *state) { return get_line(fd, 1, state); }
int usb_serial_get_dtr(int fd, int *state) { return get_line(fd, 0, state); }

int usb_serial_get_status(int fd, int *cts, int *dsr, int *car)
{
    struct usbser *u = retain_port(fd);
    int r = -RIG_EIO;

    if (!u) { return -RIG_EINVAL; }

    pthread_mutex_lock(&u->control_lock);

    if (!port_stopped(u))
    {
        r = u->chip->get_status ? u->chip->get_status(u, cts, dsr, car) : -RIG_ENIMPL;
    }

    pthread_mutex_unlock(&u->control_lock);
    drop_port(u);
    return r;
}

void usb_serial_close(int fd)
{
    struct usbser *u;

    pthread_mutex_lock(&usbser_lock);
    u = by_fd(fd);

    if (u)
    {
        u->close_deadline = mono_ns() + TX_DRAIN_MAX_NS;
        FLAG_SET(u->closing, 1);         /* stop new calls and cancel live setup */
    }

    pthread_mutex_unlock(&usbser_lock);

    if (u)
    {
        release(u);
    }
}

#else /* not Linux usbfs */

int usb_serial_is_path(const char *pathname)
{
    return pathname && (!strncmp(pathname, "usb:", 4)
                        || !strncmp(pathname, "usbfd:", 6));
}

int usb_serial_is_fd(int fd) { (void)fd; return 0; }

int usb_serial_open(hamlib_port_t *rp)
{
    rig_debug(RIG_DEBUG_ERR, "%s: \"%s\": USB-serial ports need Linux usbfs\n",
              __func__, rp->pathname);
    return -RIG_ENIMPL;
}

int usb_serial_setup(hamlib_port_t *rp) { (void)rp; return -RIG_ENIMPL; }
int usb_serial_set_rts(int fd, int state) { (void)fd; (void)state; return -RIG_ENIMPL; }
int usb_serial_set_dtr(int fd, int state) { (void)fd; (void)state; return -RIG_ENIMPL; }
int usb_serial_get_rts(int fd, int *state) { (void)fd; (void)state; return -RIG_ENIMPL; }
int usb_serial_get_dtr(int fd, int *state) { (void)fd; (void)state; return -RIG_ENIMPL; }
int usb_serial_get_status(int fd, int *cts, int *dsr, int *car)
{
    (void)fd; (void)cts; (void)dsr; (void)car;
    return -RIG_ENIMPL;
}
void usb_serial_close(int fd) { (void)fd; }

#endif
