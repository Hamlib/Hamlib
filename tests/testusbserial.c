/*
 *  Hamlib tests - "usb:" ports (src/usb_serial.c) against a fake adapter
 *  Copyright (c) 2026 by Rafael Diniz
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
 * No hardware: src/usb_serial.c is compiled here with its usbfs, sysfs and
 * thread calls going to a fake adapter.  The pseudo-terminals and the pump
 * threads are the real ones.  The fake's bulk IN behaves as usbfs does: a
 * transfer that times out before it fills, with no short packet, returns
 * nothing of what it received.
 */

#include "hamlib/config.h"

#if defined(__linux__) && defined(HAVE_LINUX_USBDEVICE_FS_H)

#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <termios.h>
#include <time.h>
#include <unistd.h>
#include <linux/usbdevice_fs.h>

static int fake_ioctl(int fd, unsigned long req, void *arg);
static ssize_t fake_read(int fd, void *buf, size_t len);
static off_t fake_lseek(int fd, off_t off, int whence);
static int fake_open(const char *node, int flags);
static int fake_close(int fd);
static int fake_pthread_create(pthread_t *t, const pthread_attr_t *a,
                               void *(*fn)(void *), void *arg);
static char sysfs_root[256];

#define USBSER_IOCTL fake_ioctl
#define USBSER_READ fake_read
#define USBSER_LSEEK fake_lseek
#define USBSER_OPEN fake_open
#define USBSER_CLOSE fake_close
#define USBSER_SYSFS sysfs_root
#define USBSER_PTHREAD_CREATE fake_pthread_create

/* Shorten the drain deadline only in the two tests that exercise it. */
static uint64_t drain_ns = 30000000000ULL;
#define TX_DRAIN_MAX_NS drain_ns
#include "../src/usb_serial.c"
#include "misc.h"
#include "serial.h"
#include "iofunc.h"

/* ---- the fake adapter ---- */

#define MPS 64
#define RXQ 4096

static struct
{
    pthread_mutex_t lock;
    uint8_t desc[8192];
    size_t desc_len;
    char node[64];                      /* the usbfs node it answers at */
    int claim_fail;                     /* interface whose claim fails, or -1 */
    int thread_fail;                    /* fail the Nth thread start (1, 2), or 0 */
    int threads;
    int gone;                           /* unplugged: everything ENODEV */
    int slow_out_ms;                    /* each bulk OUT takes this long */
    int out_fail;                       /* fail the next N bulk OUTs */
    int out_errno;                      /* with this (ETIMEDOUT, EPIPE) */
    int out_short;                      /* take half of the next N bulk OUTs */
    int stall_in, permanent_stall, cleared_in;
    int pause_release, pause_status, pause_packet, entered;
    int first_open_only;
    int halts;                          /* CLEAR_HALTs */
    int released;                       /* RELEASEINTERFACEs */
    double first_out, last_out;         /* when bulk OUT data arrived */
    int ctl_fail;                       /* control transfers fail */
    uint8_t rx[RXQ][MPS];
    int rx_len[RXQ];
    int rx_head, rx_tail;
    uint8_t tx[1 << 16];
    size_t tx_len;
    int claimed[8];
    int claim_fd[8];                    /* the usbfs file holding each claim */
    int stolen;                         /* claims taken from another usbfs file */
    int rts_on_fail;                    /* CP210x: fail SET_MHS that raises RTS */
    int reads;                          /* descriptor reads */
    int ch_version;                     /* what CH_READ_VERSION answers */
    int early_visible;                  /* a port was found before its open ended */
    int reconnected[8];
    int opened, closed;
    struct { uint8_t type, req; uint16_t value, index; uint8_t data[8]; double t; } ctl[64];
    int nctl;
} F;

/* the fake's knobs the pump threads read while the test sets them */
#define FAKE_GET(field) __atomic_load_n(&F.field, __ATOMIC_ACQUIRE)
#define FAKE_SET(field, v) __atomic_store_n(&F.field, (v), __ATOMIC_RELEASE)

/* the next n bulk OUTs fail with err */
static void fail_out(int n, int err)
{
    pthread_mutex_lock(&F.lock);
    F.out_errno = err;
    F.out_fail = n;
    pthread_mutex_unlock(&F.lock);
}

/* the adapter takes half of the next n bulk OUTs */
static void short_out(int n)
{
    pthread_mutex_lock(&F.lock);
    F.out_short = n;
    pthread_mutex_unlock(&F.lock);
}

/* what the adapter has received */
static size_t tx_len(void)
{
    size_t n;

    pthread_mutex_lock(&F.lock);
    n = F.tx_len;
    pthread_mutex_unlock(&F.lock);
    return n;
}

static double fake_now(void)
{
    struct timespec ts;

    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (double)ts.tv_sec + ts.tv_nsec / 1e9;
}

static void fake_reset(void)
{
    pthread_mutex_destroy(&F.lock);
    memset(&F, 0, sizeof(F));
    pthread_mutex_init(&F.lock, NULL);
    F.claim_fail = -1;
}

static void rx_queue(const uint8_t *p, int len)
{
    pthread_mutex_lock(&F.lock);
    memcpy(F.rx[F.rx_tail % RXQ], p, (size_t)len);
    F.rx_len[F.rx_tail % RXQ] = len;
    F.rx_tail++;
    pthread_mutex_unlock(&F.lock);
}

static int fake_ioctl(int fd, unsigned long req, void *arg)
{
    if (FAKE_GET(gone))
    {
        errno = ENODEV;
        return -1;
    }

    if (req == USBDEVFS_CONTROL)
    {
        struct usbdevfs_ctrltransfer *c = arg;

        if (FAKE_GET(pause_status) && c->bRequestType == CP_IN)
        {
            FAKE_SET(entered, 1);
            while (FAKE_GET(pause_status)) { usleep(1000); }
        }

        if (F.ctl_fail || (F.rts_on_fail && c->bRequestType == CP_OUT
                           && c->bRequest == CP_SET_MHS && (c->wValue & 0x02)))
        {
            errno = EPIPE;
            return -1;
        }

        pthread_mutex_lock(&F.lock);

        if (F.nctl < 64)
        {
            F.ctl[F.nctl].type = c->bRequestType;
            F.ctl[F.nctl].req = c->bRequest;
            F.ctl[F.nctl].value = c->wValue;
            F.ctl[F.nctl].index = c->wIndex;
            F.ctl[F.nctl].t = fake_now();

            if (!(c->bRequestType & 0x80) && c->data)
            {
                memcpy(F.ctl[F.nctl].data, c->data, c->wLength < 8 ? c->wLength : 8);
            }

            F.nctl++;
        }

        pthread_mutex_unlock(&F.lock);

        if (c->bRequestType & 0x80)
        {
            memset(c->data, 0, c->wLength);

            if (c->wLength && c->bRequestType == CH_IN && c->bRequest == CH_READ_VERSION)
            {
                ((uint8_t *)c->data)[0] = (uint8_t)F.ch_version;
            }
            else if (c->wLength)
            {
                ((uint8_t *)c->data)[0] = 0x10;                     /* CP210x: CTS */
            }
        }

        return c->wLength;
    }

    if (req == USBDEVFS_BULK)
    {
        struct usbdevfs_bulktransfer *b = arg;
        unsigned int got = 0;
        int ms;

        if (!(b->ep & 0x80))
        {
            unsigned int len = b->len;

            if (FAKE_GET(pause_packet))
            {
                FAKE_SET(entered, 1);
                while (FAKE_GET(pause_packet)) { usleep(1000); }
            }

            if (FAKE_GET(slow_out_ms)) { usleep((useconds_t)FAKE_GET(slow_out_ms) * 1000); }

            pthread_mutex_lock(&F.lock);

            if (F.out_fail > 0)
            {
                int err = F.out_errno;

                F.out_fail--;
                pthread_mutex_unlock(&F.lock);
                errno = err;
                return -1;
            }

            if (F.out_short > 0 && len > 1)
            {
                F.out_short--;
                len /= 2;
            }

            if (F.tx_len + len <= sizeof(F.tx))
            {
                memcpy(F.tx + F.tx_len, b->data, len);
                F.tx_len += len;
            }

            F.last_out = fake_now();

            if (F.first_out == 0) { F.first_out = F.last_out; }

            pthread_mutex_unlock(&F.lock);
            return (int)len;
        }

        if (FAKE_GET(stall_in))
        {
            errno = EPIPE;
            return -1;
        }

        /* IN: packets until the buffer is full or one is short */
        for (ms = 0; ms <= (int)b->timeout; ms++)
        {
            pthread_mutex_lock(&F.lock);

            while (F.rx_head < F.rx_tail && got + (unsigned)F.rx_len[F.rx_head % RXQ] <= b->len)
            {
                int n = F.rx_len[F.rx_head % RXQ];

                memcpy((uint8_t *)b->data + got, F.rx[F.rx_head % RXQ], (size_t)n);
                got += (unsigned)n;
                F.rx_head++;

                if (n < MPS || got == b->len)
                {
                    pthread_mutex_unlock(&F.lock);
                    return (int)got;
                }
            }

            pthread_mutex_unlock(&F.lock);

            if (FAKE_GET(gone))
            {
                errno = ENODEV;
                return -1;
            }

            usleep(1000);
        }

        errno = ETIMEDOUT;              /* and what arrived is lost, as in usbfs */
        return -1;
    }

    if (req == USBDEVFS_DISCONNECT_CLAIM || req == USBDEVFS_CLAIMINTERFACE)
    {
        struct usbdevfs_disconnect_claim *dc = arg;
        int ifno = req == USBDEVFS_CLAIMINTERFACE ? (int) * (unsigned int *)arg
                   : (int)dc->interface;
        int held = F.claimed[ifno & 7];
        int other = held && F.claim_fd[ifno & 7] != fd;

        if (ifno == F.claim_fail)
        {
            errno = EBUSY;
            return -1;
        }

        /* a usbfs file has it, this one or another: as on Linux, "usbfs" is
         * then the driver bound, which DISCONNECT_CLAIM detaches unless told
         * not to; CLAIMINTERFACE succeeds on the file holding it */
        if ((req == USBDEVFS_CLAIMINTERFACE && other)
                || (req == USBDEVFS_DISCONNECT_CLAIM && held
                    && (dc->flags & USBDEVFS_DISCONNECT_CLAIM_EXCEPT_DRIVER)
                    && !strcmp(dc->driver, "usbfs")))
        {
            errno = EBUSY;
            return -1;
        }

        if (other) { F.stolen++; }

        F.claimed[ifno & 7] = 1;
        F.claim_fd[ifno & 7] = fd;
        return 0;
    }

    if (req == USBDEVFS_RELEASEINTERFACE)
    {
        if (FAKE_GET(pause_release))
        {
            FAKE_SET(entered, 1);
            while (FAKE_GET(pause_release)) { usleep(1000); }
        }

        if (F.claim_fd[*(unsigned int *)arg & 7] == fd)
        {
            F.claimed[*(unsigned int *)arg & 7] = 0;
        }

        F.released++;
        return 0;
    }

    if (req == USBDEVFS_CLEAR_HALT)
    {
        if (*(unsigned int *)arg == 0x81)
        {
            F.cleared_in++;
            if (!F.permanent_stall) { FAKE_SET(stall_in, 0); }
        }

        F.halts++;
        return 0;
    }

    if (req == USBDEVFS_IOCTL)
    {
        F.reconnected[((struct usbdevfs_ioctl *)arg)->ifno & 7] = 1;
        return 0;
    }

    errno = ENOTTY;
    return -1;
}

static ssize_t fake_read(int fd, void *buf, size_t len)
{
    (void)fd;
    F.reads++;

    if (len > F.desc_len) { len = F.desc_len; }

    memcpy(buf, F.desc, len);
    return (ssize_t)len;
}

static off_t fake_lseek(int fd, off_t off, int whence)
{
    (void)fd; (void)whence;
    return off;
}

static int fake_open(const char *node, int flags)
{
    (void)flags;

    if (strcmp(node, F.node) || (F.first_open_only && F.opened))
    {
        errno = ENOENT;
        return -1;
    }

    F.opened++;
    return open("/dev/null", O_RDWR | O_CLOEXEC);
}

static int fake_close(int fd)
{
    F.closed++;
    return close(fd);
}

static int fake_pthread_create(pthread_t *t, const pthread_attr_t *a,
                               void *(*fn)(void *), void *arg)
{
    /* the port being opened must not be found by another call yet */
    if (usb_serial_is_fd(((struct usbser *)arg)->slave))
    {
        F.early_visible = 1;
    }

    if (++F.threads == F.thread_fail)
    {
        return EAGAIN;
    }

    return pthread_create(t, a, fn, arg);
}

/* ---- descriptors ---- */

static size_t put(uint8_t *d, size_t at, const uint8_t *p, size_t n)
{
    memcpy(d + at, p, n);
    return at + n;
}

static size_t device(uint8_t *d, unsigned vid, unsigned pid, uint8_t cls)
{
    const uint8_t dev[18] = { 18, 1, 0x00, 0x02, cls, 0, 0, 64,
                              (uint8_t)vid, (uint8_t)(vid >> 8), (uint8_t)pid, (uint8_t)(pid >> 8),
                              0x00, 0x01, 1, 2, 3, 1
                            };
    const uint8_t cfg[9] = { 9, 2, 0, 0, 2, 1, 0, 0x80, 50 };
    return put(d, put(d, 0, dev, 18), cfg, 9);
}

static size_t interface(uint8_t *d, size_t at, uint8_t ifno, uint8_t neps,
                        uint8_t cls, uint8_t sub)
{
    const uint8_t i[9] = { 9, 4, ifno, 0, neps, cls, sub, 0, 0 };
    return put(d, at, i, 9);
}

static size_t endpoint(uint8_t *d, size_t at, uint8_t addr, uint8_t type)
{
    const uint8_t e[7] = { 7, 5, addr, type, MPS, 0, 0 };
    return put(d, at, e, 7);
}

/* a CP2105: two vendor interfaces, bulk 0x81/0x01 and 0x82/0x02 */
static void cp2105(void)
{
    size_t n = device(F.desc, 0x10c4, 0xea70, 0);

    n = interface(F.desc, n, 0, 2, 0xff, 0);
    n = endpoint(F.desc, n, 0x81, 2);
    n = endpoint(F.desc, n, 0x01, 2);
    n = interface(F.desc, n, 1, 2, 0xff, 0);
    n = endpoint(F.desc, n, 0x82, 2);
    n = endpoint(F.desc, n, 0x02, 2);
    F.desc_len = n;
}

/* a vendor-class chip with bulk endpoints that no driver here knows */
static void unknown_chip(void)
{
    size_t n = device(F.desc, 0x1234, 0x5678, 0);

    n = interface(F.desc, n, 0, 2, 0xff, 0);
    n = endpoint(F.desc, n, 0x81, 2);
    n = endpoint(F.desc, n, 0x01, 2);
    F.desc_len = n;
}

/* an FT232R */
static void ft232r(void)
{
    size_t n = device(F.desc, 0x0403, 0x6001, 0);

    F.desc[12] = 0x00;                  /* bcdDevice 0x0600 */
    F.desc[13] = 0x06;
    n = interface(F.desc, n, 0, 2, 0xff, 0xff);
    n = endpoint(F.desc, n, 0x81, 2);
    n = endpoint(F.desc, n, 0x02, 2);
    F.desc_len = n;
}

/* a CDC-ACM device of no listed vendor: control interface 0 (with its
 * notification endpoint and a Union naming interface 1), data interface 1 */
static void cdc_acm_dev(void)
{
    const uint8_t uni[5] = { 5, 0x24, 0x06, 0, 1 };
    size_t n = device(F.desc, 0x1209, 0x4321, 2);

    n = interface(F.desc, n, 0, 1, 2, 2);
    n = put(F.desc, n, uni, 5);
    n = endpoint(F.desc, n, 0x83, 3);
    n = interface(F.desc, n, 1, 2, 0x0a, 0);
    n = endpoint(F.desc, n, 0x81, 2);
    n = endpoint(F.desc, n, 0x01, 2);
    F.desc_len = n;
}

/* a composite device listing a CDC Ethernet function (control 0 with a
 * Union naming data 1, which has two bulk endpoints) before a CDC-ACM one
 * (control 2, data 3) */
static void ecm_then_acm(void)
{
    const uint8_t ecm_union[5] = { 5, 0x24, 0x06, 0, 1 };
    const uint8_t acm_union[5] = { 5, 0x24, 0x06, 2, 3 };
    size_t n = device(F.desc, 0x1209, 0x4322, 0xef);

    n = interface(F.desc, n, 0, 1, 2, 6);               /* CDC ECM control */
    n = put(F.desc, n, ecm_union, 5);
    n = endpoint(F.desc, n, 0x83, 3);
    n = interface(F.desc, n, 1, 2, 0x0a, 0);            /* its data */
    n = endpoint(F.desc, n, 0x81, 2);
    n = endpoint(F.desc, n, 0x01, 2);
    n = interface(F.desc, n, 2, 1, 2, 2);               /* CDC ACM control */
    n = put(F.desc, n, acm_union, 5);
    n = endpoint(F.desc, n, 0x84, 3);
    n = interface(F.desc, n, 3, 2, 0x0a, 0);            /* its data */
    n = endpoint(F.desc, n, 0x82, 2);
    n = endpoint(F.desc, n, 0x02, 2);
    F.desc_len = n;
}

/* a CH340: one vendor interface, bulk 0x82/0x02 */
static void ch340(void)
{
    size_t n = device(F.desc, 0x1a86, 0x7523, 0xff);

    n = interface(F.desc, n, 0, 2, 0xff, 1);
    n = endpoint(F.desc, n, 0x82, 2);
    n = endpoint(F.desc, n, 0x02, 2);
    F.desc_len = n;
}

/* a PL2303 (HXN by its descriptors): one vendor interface */
static void pl2303_dev(void)
{
    size_t n = device(F.desc, 0x067b, 0x23a3, 0);

    n = interface(F.desc, n, 0, 2, 0xff, 0);
    n = endpoint(F.desc, n, 0x83, 2);
    n = endpoint(F.desc, n, 0x02, 2);
    F.desc_len = n;
}

/* the Raspberry Pi Debug Probe's layout: a vendor (CMSIS-DAP) interface
 * with a bulk pair, then a CDC-ACM UART (control 1, data 2) */
static void debug_probe(void)
{
    const uint8_t uni[5] = { 5, 0x24, 0x06, 1, 2 };
    size_t n = device(F.desc, 0x2e8a, 0x000c, 0xef);

    n = interface(F.desc, n, 0, 2, 0xff, 0);
    n = endpoint(F.desc, n, 0x04, 2);
    n = endpoint(F.desc, n, 0x85, 2);
    n = interface(F.desc, n, 1, 1, 2, 2);
    n = put(F.desc, n, uni, 5);
    n = endpoint(F.desc, n, 0x81, 3);
    n = interface(F.desc, n, 2, 2, 0x0a, 0);
    n = endpoint(F.desc, n, 0x83, 2);
    n = endpoint(F.desc, n, 0x02, 2);
    F.desc_len = n;
}

/* sysfs for one device, 1-1: vid:pid, serial ABC123, at /dev/bus/usb/001/005 */
static void sysfs(unsigned vid, unsigned pid)
{
    char p[512];
    const char *files[][2] = { { "idVendor", NULL }, { "idProduct", NULL },
        { "serial", "ABC123" }, { "busnum", "1" }, { "devnum", "5" }
    };
    char v[8], q[8];
    size_t i;

    snprintf(v, sizeof(v), "%04x", vid);
    snprintf(q, sizeof(q), "%04x", pid);
    files[0][1] = v;
    files[1][1] = q;
    snprintf(p, sizeof(p), "%s/1-1", sysfs_root);
    mkdir(p, 0755);

    for (i = 0; i < 5; i++)
    {
        FILE *f;

        snprintf(p, sizeof(p), "%s/1-1/%s", sysfs_root, files[i][0]);
        f = fopen(p, "w");

        if (f)
        {
            fprintf(f, "%s\n", files[i][1]);
            fclose(f);
        }
    }

    snprintf(F.node, sizeof(F.node), "/dev/bus/usb/001/005");
}

/* ---- checks ---- */

static int failures;

#define CHECK(cond, ...) do { if (!(cond)) { failures++; \
        fprintf(stderr, "FAIL %s:%d: ", __FILE__, __LINE__); \
        fprintf(stderr, __VA_ARGS__); fputc('\n', stderr); } } while (0)

static void port(hamlib_port_t *rp, const char *path)
{
    memset(rp, 0, sizeof(*rp));
    snprintf(rp->pathname, sizeof(rp->pathname), "%s", path);
    rp->parm.serial.rate = 38400;
    rp->parm.serial.data_bits = 8;
    rp->parm.serial.stop_bits = 1;
    rp->parm.serial.parity = RIG_PARITY_NONE;
}

static int open_port(const char *path)
{
    hamlib_port_t rp;

    port(&rp, path);
    return usb_serial_open(&rp);
}

/* a test that hangs fails instead */
static const char *running;

static void watchdog(int sig)
{
    (void)sig;
    fprintf(stderr, "FAIL %s: hung\n", running);
    _exit(1);
}

#define RUN(t) do { running = #t; alarm(20); t(); alarm(0); } while (0)

static double now(void)
{
    struct timespec ts;

    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (double)ts.tv_sec + ts.tv_nsec / 1e9;
}

/* read exactly n bytes from fd within secs */
static int read_all(int fd, uint8_t *b, size_t n, double secs)
{
    size_t got = 0;
    double end = now() + secs;

    while (got < n && now() < end)
    {
        ssize_t r = read(fd, b + got, n - got);

        if (r > 0) { got += (size_t)r; }
        else { usleep(1000); }
    }

    return (int)got;
}

/* wait until the adapter has n bytes, up to secs */
static int tx_has(size_t n, double secs);

static int slots_free(void)
{
    int i, n = 0;

    for (i = 0; i < USBSER_MAX; i++) { n += !usbser[i].used; }

    return n;
}

static void test_path_forms(void)
{
    const char *ok[] = { "usb:", "usb:10c4:ea70", "usb:10c4:ea70:ABC123",
                         "usb:/dev/bus/usb/001/005"
                       };
    size_t i;
    int fd, raw;
    char path[64];

    for (i = 0; i < sizeof(ok) / sizeof(ok[0]); i++)
    {
        fake_reset();
        cp2105();
        sysfs(0x10c4, 0xea70);
        fd = open_port(ok[i]);
        CHECK(fd >= 0, "%s: open = %d", ok[i], fd);
        CHECK(F.claimed[0] && !F.claimed[1], "%s: interface 0 not the one claimed", ok[i]);
        usb_serial_close(fd);
        CHECK(!F.claimed[0] && F.reconnected[0], "%s: interface 0 not given back", ok[i]);
        CHECK(F.opened == F.closed, "%s: usbfs node left open", ok[i]);
    }

    fake_reset();
    cp2105();
    sysfs(0x10c4, 0xea70);
    CHECK(open_port("usb:10c4:ea70:WRONG") < 0, "a wrong serial number opened");
    CHECK(open_port("usb:0403:6001") < 0, "an absent vid:pid opened");
    CHECK(open_port("usb:0000:abcd") == -RIG_EINVAL && !F.opened,
          "zero VID fell back to automatic discovery");
    CHECK(open_port("usb:xyz") < 0, "a malformed path opened");

    /* @1: the second UART */
    fd = open_port("usb:10c4:ea70@1");
    CHECK(fd >= 0 && F.claimed[1] && !F.claimed[0], "@1 did not take interface 1");
    usb_serial_close(fd);

    /* usbfd:N: the caller's descriptor, which close leaves open */
    raw = open("/dev/null", O_RDWR);
    snprintf(path, sizeof(path), "usbfd:%d", raw);
    fd = open_port(path);
    CHECK(fd >= 0, "%s: open = %d", path, fd);
    usb_serial_close(fd);
    CHECK(fcntl(raw, F_GETFD) != -1, "close closed the caller's usbfd");
    close(raw);
}

/* the CAT port and a PTT port on the same chip at once */
static void test_two_interfaces(void)
{
    int cat, ptt;

    fake_reset();
    cp2105();
    sysfs(0x10c4, 0xea70);
    cat = open_port("usb:10c4:ea70@0");
    ptt = open_port("usb:10c4:ea70@1");
    CHECK(cat >= 0 && ptt >= 0 && F.claimed[0] && F.claimed[1], "both interfaces not open");
    CHECK(usb_serial_set_rts(ptt, 1) == RIG_OK, "RTS on the PTT port");
    usb_serial_close(ptt);
    CHECK(F.claimed[0] && !F.claimed[1], "closing the PTT port released the CAT one");
    usb_serial_close(cat);
    CHECK(!F.claimed[0], "the CAT port not released");
}

static void test_failed_opens(void)
{
    int fd, t;

    /* a failed open leaves stdin alone and frees what it took */
    if (fcntl(0, F_GETFD) == -1) { open("/dev/null", O_RDONLY); }

    fake_reset();
    cp2105();
    sysfs(0x10c4, 0xea70);
    F.claim_fail = 0;
    fd = open_port("usb:10c4:ea70");
    CHECK(fd < 0, "an unclaimable interface opened");
    CHECK(F.opened == F.closed, "claim failure: usbfs node left open");
    CHECK(slots_free() == USBSER_MAX, "claim failure: slot not freed");
    CHECK(fcntl(0, F_GETFD) != -1, "claim failure closed stdin");

    for (t = 1; t <= 2; t++)
    {
        fake_reset();
        cp2105();
        sysfs(0x10c4, 0xea70);
        F.thread_fail = t;
        fd = open_port("usb:10c4:ea70");
        CHECK(fd < 0, "thread %d failing: opened", t);
        CHECK(F.opened == F.closed && !F.claimed[0], "thread %d failing: not released", t);
        CHECK(slots_free() == USBSER_MAX, "thread %d failing: slot not freed", t);
        CHECK(fcntl(0, F_GETFD) != -1, "thread %d failing: stdin closed", t);
    }

    /* truncated descriptors: the device's, then mid-endpoint */
    for (t = 0; t < 2; t++)
    {
        fake_reset();
        cp2105();
        sysfs(0x10c4, 0xea70);
        F.desc_len = t == 0 ? 10 : 18 + 9 + 9 + 4;
        fd = open_port("usb:10c4:ea70");
        CHECK(fd < 0, "truncated descriptors (%d): opened", t);
        CHECK(F.opened == F.closed && slots_free() == USBSER_MAX,
              "truncated descriptors (%d): not released", t);
    }

    /* descriptors that lie about their length: one too short to be an
     * interface, and the last one cut off in the middle */
    {
        const uint8_t bad[] = { 3, 4, 0 };

        fake_reset();
        cp2105();
        sysfs(0x10c4, 0xea70);
        F.desc_len = put(F.desc, 18 + 9, bad, 3);
        F.desc_len = put(F.desc, F.desc_len, (const uint8_t[]) { 9, 4, 0, 2, 0xff, 0 }, 6);
        CHECK(open_port("usb:10c4:ea70") < 0, "malformed descriptors: opened");
        CHECK(slots_free() == USBSER_MAX, "malformed descriptors: not released");
    }

    /* descriptors filling usbfs' read, the last one cut off at its end:
     * nothing may be read past it */
    {
        const uint8_t pad[2] = { 255, 0x30 };   /* a vendor descriptor */
        size_t n;

        fake_reset();
        cp2105();
        sysfs(0x10c4, 0xea70);
        n = 18 + 9;

        while (n + 255 <= 4094)
        {
            put(F.desc, n, pad, 2);
            memset(F.desc + n + 2, 0, 253);
            n += 255;
        }

        while (n < 4094) { F.desc[n++] = 2; F.desc[n++] = 0x30; }   /* 2-byte fillers */

        F.desc[n++] = 9;                        /* an interface, 2 bytes of it */
        F.desc[n++] = 4;
        F.desc_len = n;                         /* = 4096, the read's size */
        CHECK(F.desc_len == 4096, "test setup: %zu bytes", F.desc_len);
        CHECK(open_port("usb:10c4:ea70") < 0, "descriptors cut at the read's end: opened");
    }

    /* a framing the chip cannot do: refused, not opened as 8N1 */
    {
        hamlib_port_t rp;

        fake_reset();
        cp2105();
        sysfs(0x10c4, 0xea70);
        port(&rp, "usb:10c4:ea70");
        rp.parm.serial.data_bits = 9;
        CHECK(usb_serial_open(&rp) < 0, "9 data bits opened");
        port(&rp, "usb:10c4:ea70");
        rp.parm.serial.stop_bits = 3;
        CHECK(usb_serial_open(&rp) < 0, "3 stop bits opened");
        CHECK(slots_free() == USBSER_MAX, "framing refusal: slot not freed");
    }
}

static void test_no_lost_bytes(void)
{
    uint8_t p[MPS], b[3 * MPS], out[3000];
    int fd, i;
    size_t sent = 0;

    fake_reset();
    cp2105();
    sysfs(0x10c4, 0xea70);
    fd = open_port("usb:10c4:ea70");

    /* full packets, then nothing: no short packet ever ends the transfer */
    for (i = 0; i < 3; i++)
    {
        memset(p, 'a' + i, sizeof(p));
        rx_queue(p, MPS);
    }

    CHECK(read_all(fd, b, sizeof(b), 2) == (int)sizeof(b),
          "full packets then a timeout: bytes lost");
    CHECK(b[0] == 'a' && b[MPS] == 'b' && b[2 * MPS] == 'c', "packets out of order");

    /* output queued just before close reaches the adapter: the adapter is
     * slow, so close comes while most of it still waits */
    FAKE_SET(slow_out_ms, 20);
    memset(out, 'x', sizeof(out));

    while (sent < sizeof(out))
    {
        ssize_t w = write(fd, out + sent, sizeof(out) - sent);

        if (w > 0) { sent += (size_t)w; }
        else { usleep(1000); }
    }

    usb_serial_close(fd);
    CHECK(F.tx_len == sizeof(out), "close dropped queued output: %zu of %zu sent",
          F.tx_len, sizeof(out));
}

static void test_shutdown_and_unplug(void)
{
    uint8_t p[MPS], b[16];
    int fd, i, failed = 0;
    double t;

    /* nobody reads: close still finishes */
    fake_reset();
    cp2105();
    sysfs(0x10c4, 0xea70);
    fd = open_port("usb:10c4:ea70");
    memset(p, 'z', sizeof(p));

    for (i = 0; i < RXQ - 1; i++) { rx_queue(p, MPS); }

    usleep(300 * 1000);                 /* the pseudo-terminal fills */
    t = now();
    usb_serial_close(fd);
    CHECK(now() - t < 2.0, "close with a full receive queue took %.1f s", now() - t);

    /* unplugged: the port fails instead of writes going nowhere */
    fake_reset();
    cp2105();
    sysfs(0x10c4, 0xea70);
    fd = open_port("usb:10c4:ea70");
    FAKE_SET(gone, 1);
    t = now();

    while (now() - t < 2.0 && !failed)
    {
        failed = write(fd, "x", 1) < 0 || (read(fd, b, sizeof(b)) < 0 && errno != EAGAIN);
        usleep(10 * 1000);
    }

    CHECK(failed, "after unplug, the port still looked alive");
    usb_serial_close(fd);
    CHECK(slots_free() == USBSER_MAX, "unplugged port: slot not freed");
}

/* A hub reset re-enumerates the adapter: the same chip comes back under a
 * new device number. Closing the dead port and opening the same "usb:"
 * path again, as an application does to recover, reaches it there. */
static void test_replug(void)
{
    uint8_t b[8];
    char p[512];
    FILE *f;
    int fd, failed = 0;
    double t;

    fake_reset();
    cp2105();
    sysfs(0x10c4, 0xea70);
    fd = open_port("usb:10c4:ea70:ABC123");
    CHECK(fd > 0, "first open failed");
    FAKE_SET(gone, 1);
    t = now();

    while (now() - t < 2.0 && !failed)
    {
        failed = write(fd, "x", 1) < 0;
        usleep(10 * 1000);
    }

    CHECK(failed, "after unplug, the port still looked alive");
    usb_serial_close(fd);

    fake_reset();                       /* back, as device 6 */
    cp2105();
    sysfs(0x10c4, 0xea70);
    snprintf(p, sizeof(p), "%s/1-1/devnum", sysfs_root);
    f = fopen(p, "w");

    if (f)
    {
        fprintf(f, "6\n");
        fclose(f);
    }

    snprintf(F.node, sizeof(F.node), "/dev/bus/usb/001/006");

    fd = open_port("usb:10c4:ea70:ABC123");
    CHECK(fd > 0, "reopen after a replug failed");

    if (fd <= 0) { return; }

    CHECK(write(fd, "FA;", 3) == 3, "write after a replug failed");
    rx_queue((const uint8_t *)"FA7074000;", 10);
    CHECK(read_all(fd, b, sizeof(b), 2) == (int)sizeof(b), "no reply after a replug");
    t = now();

    tx_has(3, 2.0);

    CHECK(F.tx_len == 3 && !memcmp(F.tx, "FA;", 3), "the command did not reach the adapter");
    usb_serial_close(fd);
    CHECK(slots_free() == USBSER_MAX, "replugged port: slot not freed");
}

/* what the rest of Hamlib does with a "usb:" port */
static void test_hamlib_paths(void)
{
    hamlib_port_t cat, ptt;
    char host[256], portstr[6];
    struct termios t;
    int st = -1;

    /* not a network address */
    CHECK(parse_hoststr((char *)"usb:", 5, host, portstr) != RIG_OK, "usb: taken for a host");
    CHECK(parse_hoststr((char *)"usbfd:42", 9, host, portstr) != RIG_OK, "usbfd:42 taken for a host");
    CHECK(parse_hoststr((char *)"usb:10c4:ea70", 14, host, portstr) != RIG_OK,
          "usb:10c4:ea70 taken for a host");

    /* CAT on @0, RTS PTT through ser_open() on @1 */
    fake_reset();
    cp2105();
    sysfs(0x10c4, 0xea70);
    port(&cat, "usb:10c4:ea70@0");
    cat.parm.serial.handshake = RIG_HANDSHAKE_XONXOFF;
    cat.fd = usb_serial_open(&cat);
    CHECK(cat.fd >= 0, "CAT open = %d", cat.fd);
    CHECK(serial_setup(&cat) == RIG_OK, "serial_setup on the CAT port");
    CHECK(tcgetattr(cat.fd, &t) == 0 && (t.c_iflag & IXON), "XON/XOFF not set on the port");
    port(&ptt, "usb:10c4:ea70@1");
    CHECK(ser_open(&ptt) >= 0 && F.claimed[1], "ser_open() did not open the PTT port");
    CHECK(ser_set_rts(&ptt, 1) == RIG_OK, "RTS on the PTT port");

    /* a failed RTS is not reported as set, nor sent again with DTR */
    F.ctl_fail = 1;
    CHECK(usb_serial_set_rts(ptt.fd, 0) != RIG_OK, "RTS off with the adapter failing");
    CHECK(usb_serial_get_rts(ptt.fd, &st) == RIG_OK && st == 1, "a failed RTS off changed the state");
    F.ctl_fail = 0;
    CHECK(usb_serial_set_rts(ptt.fd, 0) == RIG_OK, "RTS off");
    F.ctl_fail = 1;
    CHECK(usb_serial_set_rts(ptt.fd, 1) != RIG_OK, "RTS on with the adapter failing");
    CHECK(usb_serial_get_rts(ptt.fd, &st) == RIG_OK && st == 0, "a failed RTS on reported as on");
    F.ctl_fail = 0;
    F.nctl = 0;
    CHECK(usb_serial_set_dtr(ptt.fd, 1) == RIG_OK && F.nctl == 1
          && !(F.ctl[0].value & 0x02), "a DTR change keyed RTS after a failed RTS");
    ser_close(&ptt);
    usb_serial_close(cat.fd);
    CHECK(!F.claimed[0] && !F.claimed[1], "ports not released");
}

/* an FTDI's two status bytes per packet do not reach the caller */
static void test_ftdi(void)
{
    const uint8_t pkt[6] = { 0x11, 0x60, 'A', 'B', 'C', 'D' };
    const uint8_t empty[2] = { 0x11, 0x60 };
    uint8_t b[4];
    int fd;

    fake_reset();
    ft232r();
    sysfs(0x0403, 0x6001);
    fd = open_port("usb:0403:6001");
    CHECK(fd >= 0, "FTDI open = %d", fd);
    rx_queue(empty, 2);
    rx_queue(pkt, 6);
    CHECK(read_all(fd, b, 4, 2) == 4 && !memcmp(b, "ABCD", 4), "FTDI status bytes not removed");
    usb_serial_close(fd);
}

/* CDC-ACM: found by class, its requests go to the control interface */
static void test_cdc_acm(void)
{
    int fd, i, coded = 0;

    fake_reset();
    cdc_acm_dev();
    sysfs(0x1209, 0x4321);
    CHECK(open_port("usb:") < 0, "\"usb:\" picked an unlisted CDC device");
    fd = open_port("usb:1209:4321");
    CHECK(fd >= 0, "CDC-ACM open = %d", fd);
    CHECK(F.claimed[0] && F.claimed[1], "control and data interfaces not both claimed");

    for (i = 0; i < F.nctl; i++)
    {
        if (F.ctl[i].req == 0x20 && F.ctl[i].index == 0 && F.ctl[i].data[0] == (38400 & 0xff))
        {
            coded = 1;
        }
    }

    CHECK(coded, "SET_LINE_CODING not sent to the control interface");
    usb_serial_close(fd);
    CHECK(!F.claimed[0] && !F.claimed[1], "CDC interfaces not released");
}


/* serial_setup() checks for a port before it looks at its descriptor */
static void test_null_port(void)
{
    CHECK(serial_setup(NULL) == -RIG_EINVAL, "serial_setup(NULL) did not refuse");
}

/* wait until the adapter has n bytes, up to secs */
static int tx_has(size_t n, double secs)
{
    double end = now() + secs;

    while (tx_len() < n && now() < end) { usleep(1000); }

    return tx_len() >= n;
}

/* A bulk OUT that times out, stalls or takes part of a packet: what the
 * port took still reaches the adapter, in order; one that never goes fails
 * the port instead of dropping the bytes. */
static void test_tx_retries(void)
{
    uint8_t big[100];
    uint8_t b[4];
    int fd, i, failed = 0;
    double t;

    fake_reset();
    cp2105();
    sysfs(0x10c4, 0xea70);
    fd = open_port("usb:10c4:ea70");
    CHECK(fd >= 0, "open = %d", fd);

    fail_out(2, ETIMEDOUT);
    CHECK(write(fd, "ABCD", 4) == 4, "write");
    CHECK(tx_has(4, 3) && !memcmp(F.tx, "ABCD", 4), "timed-out packets lost: %zu sent",
          F.tx_len);
    CHECK(write(fd, "EFGH", 4) == 4, "write");
    CHECK(tx_has(8, 3) && !memcmp(F.tx, "ABCDEFGH", 8),
          "the write after a timeout: %zu sent", F.tx_len);

    fail_out(1, EPIPE);
    CHECK(write(fd, "IJKL", 4) == 4, "write");
    CHECK(tx_has(12, 3) && !memcmp(F.tx + 8, "IJKL", 4), "stalled packet lost");
    CHECK(F.halts >= 1, "the stall was not cleared");

    for (i = 0; i < (int)sizeof(big); i++) { big[i] = (uint8_t)i; }

    short_out(2);
    CHECK(write(fd, big, sizeof(big)) == (int)sizeof(big), "write");
    CHECK(tx_has(12 + sizeof(big), 3) && !memcmp(F.tx + 12, big, sizeof(big)),
          "short writes lost bytes: %zu of %zu sent", F.tx_len - 12, sizeof(big));
    usb_serial_close(fd);

    /* the adapter takes nothing any more */
    fake_reset();
    cp2105();
    sysfs(0x10c4, 0xea70);
    fd = open_port("usb:10c4:ea70");
    fail_out(1 << 30, ETIMEDOUT);
    CHECK(write(fd, "x", 1) == 1, "write");
    t = now();

    while (now() - t < 5.0 && !failed)
    {
        failed = write(fd, "y", 1) < 0 || (read(fd, b, sizeof(b)) < 0 && errno != EAGAIN);
        usleep(10 * 1000);
    }

    CHECK(failed, "an adapter that takes no output: the port still looked alive");
    usb_serial_close(fd);
    CHECK(slots_free() == USBSER_MAX, "failed port: slot not freed");
}

/* Close waits for what the chip took to go out on the line before it
 * disables the UART: 400 bytes at 1200 baud (they fit in a CP2102's
 * 640-byte buffer) are 3.33 s. */
static void test_close_drains(void)
{
    hamlib_port_t rp;
    uint8_t out[400];
    double off = 0, t;
    int fd, i;

    fake_reset();
    cp2105();
    sysfs(0x10c4, 0xea70);
    port(&rp, "usb:10c4:ea70");
    rp.parm.serial.rate = 1200;
    fd = usb_serial_open(&rp);
    CHECK(fd >= 0, "open = %d", fd);
    memset(out, 'd', sizeof(out));
    CHECK(write(fd, out, sizeof(out)) == (int)sizeof(out), "write");
    CHECK(tx_has(sizeof(out), 2), "the adapter did not get the bytes");
    t = now();
    usb_serial_close(fd);

    for (i = 0; i < F.nctl; i++)
    {
        if (F.ctl[i].type == CP_OUT && F.ctl[i].req == CP_IFC_ENABLE && F.ctl[i].value == 0)
        {
            off = F.ctl[i].t;
        }
    }

    CHECK(off > 0, "the UART was not disabled");
    CHECK(off - F.first_out >= 0.95 * sizeof(out) * 10 / 1200.0,
          "the UART went off %.3f s after the bytes, before they were on the line",
          off - F.first_out);
    CHECK(now() - t < 5.0, "close took %.1f s", now() - t);
}

/* "usbfd:N" to a chip no driver here knows: the interface found was never
 * claimed, so it is not released or given to a kernel driver either */
static void test_usbfd_unsupported(void)
{
    char path[32];
    int raw, fd;

    fake_reset();
    unknown_chip();
    raw = open("/dev/null", O_RDWR);
    snprintf(path, sizeof(path), "usbfd:%d", raw);
    fd = open_port(path);
    CHECK(fd < 0, "an unsupported chip opened");
    CHECK(F.released == 0 && !F.reconnected[0],
          "an interface never claimed was released (%d) or given back (%d)",
          F.released, F.reconnected[0]);
    CHECK(fcntl(raw, F_GETFD) != -1, "the caller's usbfd was closed");
    CHECK(slots_free() == USBSER_MAX, "slot not freed");
    close(raw);
}

/* FTDI rates: the 14-bit divisor and the rates it can make */
static void test_ftdi_rates(void)
{
    static const struct { int rate, ok; } r[] =
    {
        { 183, 0 }, { 184, 1 }, { 9600, 1 }, { 38400, 1 }, { 1600000, 0 },
        { 1750000, 0 }, { 2000000, 1 }, { 2500000, 0 }, { 3000000, 1 }, { 3600000, 0 }
    };
    hamlib_port_t rp;
    size_t k;
    int fd, i, divisor;

    for (k = 0; k < sizeof(r) / sizeof(r[0]); k++)
    {
        fake_reset();
        ft232r();
        sysfs(0x0403, 0x6001);
        port(&rp, "usb:0403:6001");
        rp.parm.serial.rate = r[k].rate;
        fd = usb_serial_open(&rp);
        CHECK((fd >= 0) == r[k].ok, "%d baud: open = %d", r[k].rate, fd);

        if (fd >= 0)
        {
            usb_serial_close(fd);
        }

        CHECK(slots_free() == USBSER_MAX, "%d baud: slot not freed", r[k].rate);
    }

    /* 184 baud: 24 MHz / 184 = 130434.8 eighths, 16304 and 3/8 */
    fake_reset();
    ft232r();
    sysfs(0x0403, 0x6001);
    port(&rp, "usb:0403:6001");
    rp.parm.serial.rate = 184;
    fd = usb_serial_open(&rp);
    divisor = -1;

    for (i = 0; i < F.nctl; i++)
    {
        if (F.ctl[i].type == FT_OUT && F.ctl[i].req == FT_SET_BAUD)
        {
            divisor = F.ctl[i].value & 0x3fff;
        }
    }

    CHECK(divisor == 16304, "184 baud: divisor %d, not 16304", divisor);

    if (fd >= 0)
    {
        usb_serial_close(fd);
    }
}

/* Unplugged with a Hamlib read waiting: the read fails (-RIG_EIO) instead
 * of retrying the hung-up port's end of file for ever. */
static void test_unplug_read(void)
{
    hamlib_port_t rp;
    unsigned char b[1];
    int r = -RIG_ETIMEOUT;
    double t;

    fake_reset();
    cp2105();
    sysfs(0x10c4, 0xea70);
    port(&rp, "usb:10c4:ea70");
    rp.fd = usb_serial_open(&rp);
    CHECK(rp.fd >= 0, "open = %d", rp.fd);
    rp.timeout = 100;
    rp.timeout_retry = 0;
    FAKE_SET(gone, 1);
    t = now();

    while (r == -RIG_ETIMEOUT && now() - t < 3.0)
    {
        r = read_block_direct(&rp, b, 1);
    }

    CHECK(r == -RIG_EIO, "a one-byte read after unplug returned %d, not -RIG_EIO", r);
    int state = -1;
    CHECK(ser_get_rts(&rp, &state) == -RIG_EIO && state == -1, "stale RTS after unplug");
    CHECK(ser_get_dtr(&rp, &state) == -RIG_EIO && state == -1, "stale DTR after unplug");
    usb_serial_close(rp.fd);
    CHECK(slots_free() == USBSER_MAX, "unplugged port: slot not freed");
}

/* Zero (or negative) data or stop bits: refused on the CAT port, as on a
 * tty; a PTT or DCD port, which uses only the lines, opens with no framing
 * given. */
static void test_zero_framing(void)
{
    hamlib_port_t rp;
    int k;

    for (k = 0; k < 4; k++)
    {
        int v = k < 2 ? 0 : -1;

        fake_reset();
        cp2105();
        sysfs(0x10c4, 0xea70);
        port(&rp, "usb:10c4:ea70");

        if (k % 2 == 0) { rp.parm.serial.data_bits = v; }
        else { rp.parm.serial.stop_bits = v; }

        CHECK(serial_open(&rp) < 0, "%s bits = %d: the CAT port opened",
              k % 2 ? "stop" : "data", v);
        CHECK(slots_free() == USBSER_MAX && !F.claimed[0], "refused CAT port not released");
    }

    fake_reset();
    cp2105();
    sysfs(0x10c4, 0xea70);
    memset(&rp, 0, sizeof(rp));
    snprintf(rp.pathname, sizeof(rp.pathname), "usb:10c4:ea70@1");
    CHECK(ser_open(&rp) >= 0, "a line-only port with no framing did not open");
    ser_close(&rp);
    CHECK(slots_free() == USBSER_MAX, "line-only port: slot not freed");
}

/* A second program opening the same port is refused; the first keeps it. */
static void test_second_open_busy(void)
{
    int a, b;

    fake_reset();
    cp2105();
    sysfs(0x10c4, 0xea70);
    a = open_port("usb:10c4:ea70@0");
    CHECK(a >= 0, "first open = %d", a);
    b = open_port("usb:10c4:ea70@0");
    CHECK(b == -RIG_EACCESS, "second open of the same interface = %d", b);
    CHECK(F.stolen == 0, "the second open took the first one's claim");
    CHECK(F.claimed[0], "the first open lost its interface");
    CHECK(write(a, "ID;", 3) == 3 && tx_has(3, 2) && !memcmp(F.tx, "ID;", 3),
          "the first port stopped working");
    usb_serial_close(a);
    CHECK(slots_free() == USBSER_MAX, "slots not freed");
}

/* A CDC Ethernet function listed first, with the same Union shape: "usb:"
 * passes it by and opens the ACM function; asking for its data interface
 * fails, touching nothing. */
static void test_cdc_ethernet_skipped(void)
{
    int fd, i, k, coded = 0;

    fake_reset();
    ecm_then_acm();
    sysfs(0x1209, 0x4322);
    fd = open_port("usb:1209:4322");
    CHECK(fd >= 0, "open = %d", fd);
    CHECK(!F.claimed[0] && !F.claimed[1], "the Ethernet function was taken");
    CHECK(F.claimed[2] && F.claimed[3], "the ACM function not claimed");

    for (i = 0; i < F.nctl; i++)
    {
        if (F.ctl[i].req == ACM_SET_LINE_CODING)
        {
            coded = 1;
            CHECK(F.ctl[i].index == 2, "SET_LINE_CODING to interface %d", F.ctl[i].index);
        }
    }

    CHECK(coded, "SET_LINE_CODING not sent");
    usb_serial_close(fd);

    fake_reset();
    ecm_then_acm();
    sysfs(0x1209, 0x4322);
    fd = open_port("usb:1209:4322@1");
    CHECK(fd < 0, "the Ethernet data interface opened as a serial port");

    for (k = 0; k < 4; k++) { CHECK(!F.claimed[k], "interface %d claimed", k); }

    CHECK(F.nctl == 0, "%d control requests sent", F.nctl);
    CHECK(slots_free() == USBSER_MAX, "slot not freed");
}

/* "usbfd:" takes a whole descriptor number, or nothing is opened: never
 * descriptor discovery on stdin. */
static void test_usbfd_parse(void)
{
    const char *bad[] = { "usbfd:", "usbfd:typo", "usbfd:12x", "usbfd:-1",
                          "usbfd:99999999999", "usbfd: 3"
                        };
    size_t i;

    for (i = 0; i < sizeof(bad) / sizeof(bad[0]); i++)
    {
        fake_reset();
        CHECK(open_port(bad[i]) == -RIG_EINVAL, "%s opened", bad[i]);
        CHECK(F.reads == 0, "%s: descriptors read from a descriptor", bad[i]);
        CHECK(slots_free() == USBSER_MAX, "%s: slot not freed", bad[i]);
    }
}

struct closer { int fd; int done; };

static void *close_in_thread(void *arg)
{
    struct closer *c = arg;

    usb_serial_close(c->fd);
    __atomic_store_n(&c->done, 1, __ATOMIC_RELEASE);
    return NULL;
}

/* One port draining at close does not hold up another port's PTT. */
static void test_close_does_not_block_others(void)
{
    hamlib_port_t rp;
    uint8_t out[400];
    struct closer c;
    pthread_t th;
    int ptt;
    double t;

    fake_reset();
    cp2105();
    sysfs(0x10c4, 0xea70);
    port(&rp, "usb:10c4:ea70@0");
    rp.parm.serial.rate = 1200;
    c.fd = usb_serial_open(&rp);
    ptt = open_port("usb:10c4:ea70@1");
    CHECK(c.fd >= 0 && ptt >= 0, "opens = %d, %d", c.fd, ptt);
    memset(out, 'q', sizeof(out));
    CHECK(write(c.fd, out, sizeof(out)) == (int)sizeof(out), "write");
    CHECK(tx_has(sizeof(out), 2), "the adapter did not get the bytes");
    c.done = 0;
    pthread_create(&th, NULL, close_in_thread, &c);
    usleep(200 * 1000);                 /* the close is waiting for the line */
    t = now();
    CHECK(usb_serial_set_rts(ptt, 1) == RIG_OK, "RTS on the other port");
    CHECK(now() - t < 0.5, "RTS on the other port waited %.1f s for the close", now() - t);
    CHECK(!__atomic_load_n(&c.done, __ATOMIC_ACQUIRE), "the close did not wait for the line (test setup)");
    pthread_join(th, NULL);
    usb_serial_close(ptt);
    CHECK(slots_free() == USBSER_MAX, "slots not freed");
}

/* A failure after the claim, in the normal open path: port_open() setting
 * the configured RTS fails.  The interface is released, the slot freed, and
 * opening again works. */
static void test_open_failure_after_claim(void)
{
    hamlib_port_t rp;

    fake_reset();
    cp2105();
    sysfs(0x10c4, 0xea70);
    port(&rp, "usb:10c4:ea70");
    rp.type.rig = RIG_PORT_SERIAL;
    rp.parm.serial.rts_state = RIG_SIGNAL_ON;
    rp.parm.serial.handshake = RIG_HANDSHAKE_NONE;
    F.rts_on_fail = 1;
    CHECK(port_open(&rp) < 0, "port_open succeeded with RTS failing");
    CHECK(!F.claimed[0] && F.opened == F.closed, "interface not released");
    CHECK(slots_free() == USBSER_MAX, "slot not freed");
    F.rts_on_fail = 0;
    CHECK(port_open(&rp) == RIG_OK, "retry failed");
    port_close(&rp, RIG_PORT_SERIAL);
    CHECK(slots_free() == USBSER_MAX && !F.claimed[0], "not released after the retry");
}

/* ---- the fourth review ---- */

#define UNPLUG_AFTER_US 300000          /* the read is waiting by then */
#define WOKE_WITHIN_S 2.0               /* well before the read's 5 s timeout */
#define READ_TIMEOUT_MS 5000

static void *unplug_later(void *arg)
{
    (void)arg;
    usleep(UNPLUG_AFTER_US);
    FAKE_SET(gone, 1);
    return NULL;
}

/* An unplug wakes a one-byte read that is already waiting, with -RIG_EIO,
 * and not at the read's timeout. */
static void test_unplug_wakes_read(void)
{
    hamlib_port_t rp;
    unsigned char b[1];
    pthread_t t;
    double t0, took;
    int r;

    fake_reset();
    cp2105();
    sysfs(0x10c4, 0xea70);
    port(&rp, "usb:10c4:ea70");
    rp.fd = usb_serial_open(&rp);
    CHECK(rp.fd >= 0, "open = %d", rp.fd);
    rp.timeout = READ_TIMEOUT_MS;
    rp.timeout_retry = 0;
    pthread_create(&t, NULL, unplug_later, NULL);
    t0 = now();
    r = read_block_direct(&rp, b, 1);
    took = now() - t0;
    pthread_join(t, NULL);
    CHECK(r == -RIG_EIO, "a read waiting at the unplug returned %d, not -RIG_EIO", r);
    CHECK(took < WOKE_WITHIN_S, "the waiting read took %.2f s to see the unplug", took);
    usb_serial_close(rp.fd);
    CHECK(slots_free() == USBSER_MAX, "unplugged port: slot not freed");
}

/* Two ports on one usbfs descriptor (an app passing the same "usbfd:N"
 * twice) and the same interface: the second is refused, the first keeps
 * working.  An interface the app claimed itself opens, and stays claimed. */
static void test_shared_descriptor(void)
{
    char path[32];
    hamlib_port_t rp;
    int raw, a, b;

    fake_reset();
    cp2105();
    raw = open("/dev/null", O_RDWR);
    snprintf(path, sizeof(path), "usbfd:%d", raw);
    a = open_port(path);
    CHECK(a >= 0, "first port: open = %d", a);
    port(&rp, path);
    b = usb_serial_open(&rp);
    CHECK(b == -RIG_EACCESS, "a second port on the same descriptor and interface: %d", b);
    CHECK(F.claimed[0] && F.claim_fd[0] == raw, "the first port lost its claim");
    CHECK(write(a, "abc", 3) == 3 && tx_has(3, 1.0), "the first port no longer sends");
    usb_serial_close(a);
    CHECK(!F.claimed[0] && slots_free() == USBSER_MAX, "not released");

    fake_reset();
    cp2105();
    F.claimed[0] = 1;                   /* by the app, on this descriptor */
    F.claim_fd[0] = raw;
    a = open_port(path);
    CHECK(a >= 0, "an interface the app claimed did not open: %d", a);
    usb_serial_close(a);
    CHECK(F.claimed[0] && F.released == 0, "close released the app's own claim");
    CHECK(slots_free() == USBSER_MAX, "app's claim: slot not freed");
    close(raw);
}

/* "@N" is a whole decimal interface number, and "usb:VID:PID" has nothing
 * after it but ":serial": anything else is refused before a claim. */
static void test_bad_interface_suffix(void)
{
    const char *bad[] = { "usb:10c4:ea70@0x1", "usb:10c4:ea70@1x", "usb:10c4:ea70@",
                          "usb:10c4:ea70@-1", "usb:10c4:ea70@32",
                          "usb:10c4:ea70@99999999999999999999", "usb:10c4:ea70@1@1",
                          "usb:10c4:ea70x"
                        };
    size_t i;

    for (i = 0; i < sizeof(bad) / sizeof(bad[0]); i++)
    {
        int fd;

        fake_reset();
        cp2105();
        sysfs(0x10c4, 0xea70);
        fd = open_port(bad[i]);
        CHECK(fd == -RIG_EINVAL, "%s: open = %d, not -RIG_EINVAL", bad[i], fd);
        CHECK(!F.claimed[0] && !F.claimed[1] && F.opened == 0,
              "%s: the device opened or claimed before the refusal", bad[i]);
        CHECK(slots_free() == USBSER_MAX, "%s: slot not freed", bad[i]);
    }
}

/* A port is found by its descriptor only once its open has finished. */
static void test_not_found_while_opening(void)
{
    int fd;

    fake_reset();
    cp2105();
    sysfs(0x10c4, 0xea70);
    fd = open_port("usb:10c4:ea70");
    CHECK(fd >= 0, "open = %d", fd);
    CHECK(!F.early_visible, "the port was found before its open finished");
    CHECK(usb_serial_is_fd(fd), "the open port is not found");
    usb_serial_close(fd);
}

/* A device not in the chip list: its vendor interface is passed over for
 * the CDC-ACM UART after it, and asked for by number it is refused. */
static void test_unlisted_vendor_interface(void)
{
    int fd;

    fake_reset();
    debug_probe();
    sysfs(0x2e8a, 0x000c);
    fd = open_port("usb:2e8a:000c");
    CHECK(fd >= 0, "the UART after the vendor interface did not open: %d", fd);
    CHECK(!F.claimed[0] && F.claimed[1] && F.claimed[2],
          "claimed %d %d %d, not the CDC-ACM function", F.claimed[0], F.claimed[1],
          F.claimed[2]);
    usb_serial_close(fd);
    fd = open_port("usb:2e8a:000c@0");
    CHECK(fd == -RIG_ENIMPL && !F.claimed[0], "its vendor interface: open = %d", fd);
    CHECK(slots_free() == USBSER_MAX, "slot not freed");
}

#define CH_NO_WAIT_BIT 0x80             /* in the divisor byte: send short packets */

/* whether the CH340's divisor write asked for short packets, at a version */
static int ch_no_wait(int version)
{
    int fd, i, bit = -1;

    fake_reset();
    ch340();
    sysfs(0x1a86, 0x7523);
    F.ch_version = version;
    fd = open_port("usb:1a86:7523");
    CHECK(fd >= 0, "CH340 version 0x%02x: open = %d", version, fd);
    pthread_mutex_lock(&F.lock);

    for (i = 0; i < F.nctl; i++)
    {
        if (F.ctl[i].type == CH_OUT && F.ctl[i].req == CH_WRITE_REG && F.ctl[i].value == 0x1312)
        {
            bit = (F.ctl[i].index & CH_NO_WAIT_BIT) != 0;
        }
    }

    pthread_mutex_unlock(&F.lock);
    usb_serial_close(fd);
    return bit;
}

/* The CH340's timer bit, by its version: inverted up to 0x27. */
static void test_ch340_version(void)
{
    CHECK(ch_no_wait(0x30) == 1, "version 0x30: the bit not set");
    CHECK(ch_no_wait(0x27) == 0, "version 0x27: the bit set, which it reads inverted");
}

/* A PL2303's close keeps what the chip holds (RTS/CTS may be holding it). */
static void test_pl2303_close_keeps_queue(void)
{
    int fd, i, n0, purged = 0;

    fake_reset();
    pl2303_dev();
    sysfs(0x067b, 0x23a3);
    fd = open_port("usb:067b:23a3");
    CHECK(fd >= 0, "PL2303: open = %d", fd);
    pthread_mutex_lock(&F.lock);
    n0 = F.nctl;
    pthread_mutex_unlock(&F.lock);
    usb_serial_close(fd);

    for (i = n0; i < F.nctl; i++)
    {
        /* HXN: vendor request 0x80, value 7 purges both pipes */
        purged |= F.ctl[i].type == PL_OUT && F.ctl[i].req == 0x80 && F.ctl[i].value == 0x07;
    }

    CHECK(!purged, "close purged the PL2303's queues");
}

#define XOFF_SLOW_MS 200                /* each packet the adapter takes */
#define XOFF_AFTER_US 50000             /* the first packet is going out */
#define XOFF_WATCH_US 700000            /* three more packets' time */
#define XONXOFF_BYTES 200

/* XOFF holds bytes already queued when it arrives, XON lets them go, and
 * neither reaches the reply parser. */
static void test_xonxoff(void)
{
    hamlib_port_t rp;
    uint8_t buf[XONXOFF_BYTES], junk[8];
    const uint8_t xoff = 0x13, xon = 0x11;

    fake_reset();
    cp2105();
    sysfs(0x10c4, 0xea70);
    port(&rp, "usb:10c4:ea70");
    rp.parm.serial.handshake = RIG_HANDSHAKE_XONXOFF;
    CHECK(serial_open(&rp) == RIG_OK, "XON/XOFF port did not open");
    memset(buf, 'A', sizeof(buf));
    FAKE_SET(slow_out_ms, XOFF_SLOW_MS);
    CHECK(write(rp.fd, buf, sizeof(buf)) == (ssize_t)sizeof(buf), "write");
    usleep(XOFF_AFTER_US);
    rx_queue(&xoff, 1);
    usleep(XOFF_WATCH_US);
    CHECK(tx_len() <= MPS, "XOFF did not hold the queued bytes: %zu sent", tx_len());
    FAKE_SET(slow_out_ms, 0);
    rx_queue(&xon, 1);
    CHECK(tx_has(sizeof(buf), 2.0), "XON did not let them go: %zu of %zu", tx_len(),
          sizeof(buf));
    CHECK(read(rp.fd, junk, sizeof(junk)) <= 0, "XON or XOFF reached the reader");
    ser_close(&rp);
    CHECK(slots_free() == USBSER_MAX, "slot not freed");
}

#define PCR_OLD_RATE 9600
#define PCR_NEW_RATE 38400
#define PCR_CMD_BYTES 130               /* three packets */
#define PCR_SLOW_MS 50
#define PCR_BITS_PER_CHAR 10            /* 8N1 */

/* A baud change on a running port (the PCR1500/2500 tell the rig the new
 * rate at the old one): what was written goes out at the old rate, and the
 * chip is not reset or purged. */
static void test_live_baud_change(void)
{
    hamlib_port_t rp;
    uint8_t cmd[PCR_CMD_BYTES];
    double set_t = 0, wire = PCR_CMD_BYTES * PCR_BITS_PER_CHAR / (double)PCR_OLD_RATE;
    int i, n0, reinit = 0, rate = 0;

    fake_reset();
    cp2105();
    sysfs(0x10c4, 0xea70);
    port(&rp, "usb:10c4:ea70");
    rp.parm.serial.rate = PCR_OLD_RATE;
    CHECK(serial_open(&rp) == RIG_OK, "open at the old rate");
    pthread_mutex_lock(&F.lock);
    n0 = F.nctl;
    pthread_mutex_unlock(&F.lock);
    FAKE_SET(slow_out_ms, PCR_SLOW_MS);
    memset(cmd, 'B', sizeof(cmd));
    CHECK(write(rp.fd, cmd, sizeof(cmd)) == (ssize_t)sizeof(cmd), "write");
    rp.parm.serial.rate = PCR_NEW_RATE;
    CHECK(serial_setup(&rp) == RIG_OK, "the new rate");
    CHECK(tx_len() == sizeof(cmd), "the rate changed with %zu of %zu bytes sent", tx_len(),
          sizeof(cmd));
    pthread_mutex_lock(&F.lock);

    for (i = n0; i < F.nctl; i++)
    {
        if (F.ctl[i].type == CP_OUT && F.ctl[i].req == CP_SET_BAUDRATE)
        {
            set_t = F.ctl[i].t;
            rate = F.ctl[i].data[0] | F.ctl[i].data[1] << 8 | F.ctl[i].data[2] << 16;
        }

        reinit |= F.ctl[i].type == CP_OUT && (F.ctl[i].req == CP_PURGE
                                              || (F.ctl[i].req == CP_IFC_ENABLE && F.ctl[i].value));
    }

    CHECK(rate == PCR_NEW_RATE, "rate set to %d", rate);
    CHECK(set_t - F.first_out >= wire, "the rate changed %.3f s after the first byte went "
          "to the chip, before the command's %.3f s on the line", set_t - F.first_out, wire);
    pthread_mutex_unlock(&F.lock);
    CHECK(!reinit, "a live change reset or purged the chip");
    FAKE_SET(slow_out_ms, 0);
    ser_close(&rp);
}

static void test_probe_teardown(void)
{
    hamlib_port_t rp;
    int fd;

    fake_reset();
    cp2105();
    sysfs(0x10c4, 0xea70);
    port(&rp, "usb:10c4:ea70");
    rp.type.rig = RIG_PORT_SERIAL;
    F.first_open_only = 1;      /* one unanswered probe, skip later baud rates */
    CHECK(rig_probe(&rp) == RIG_MODEL_NONE, "identified an unresponsive rig");
    CHECK(F.threads == 2 && F.closed == 1 && !F.claimed[0]
          && slots_free() == USBSER_MAX, "probe left a USB port open");
    F.first_open_only = 0;
    fd = open_port("usb:10c4:ea70");
    CHECK(fd >= 0, "could not reopen after probe");
    usb_serial_close(fd);
}

static void test_inactive_alternate(void)
{
    size_t n;

    fake_reset();
    cdc_acm_dev();
    sysfs(0x1209, 0x4321);
    n = F.desc_len - 14;       /* put the two bulk endpoints in alternate 1 */
    F.desc[n - 5] = 0;
    n = interface(F.desc, n, 1, 2, 0x0a, 0);
    F.desc[n - 6] = 1;
    n = endpoint(F.desc, n, 0x81, 2);
    F.desc_len = endpoint(F.desc, n, 0x01, 2);
    CHECK(open_port("usb:1209:4321") < 0 && !F.threads && !F.claimed[1],
          "opened inactive CDC endpoints");
}

static void test_in_stall(void)
{
    uint8_t b;
    int fd, state;
    double until;

    fake_reset();
    cp2105();
    sysfs(0x10c4, 0xea70);
    FAKE_SET(stall_in, 1);
    fd = open_port("usb:10c4:ea70");
    rx_queue((const uint8_t *)"x", 1);
    CHECK(read_all(fd, &b, 1, 2) && b == 'x', "no data after clearing bulk IN");
    usb_serial_close(fd);
    CHECK(F.cleared_in == 1, "wrong endpoint or retry count");

    fake_reset();
    cp2105();
    sysfs(0x10c4, 0xea70);
    F.permanent_stall = 1;
    FAKE_SET(stall_in, 1);
    fd = open_port("usb:10c4:ea70");
    until = now() + 2;
    while (usb_serial_get_rts(fd, &state) == RIG_OK && now() < until) { usleep(1000); }
    CHECK(usb_serial_get_dtr(fd, &state) == -RIG_EIO, "permanent stall invisible");
    usb_serial_close(fd);
    CHECK(F.cleared_in == 3, "unbounded halt recovery");
}

static void wait_for_transfer(void)
{
    double until = now() + 2;

    while (!FAKE_GET(entered) && now() < until) { usleep(1000); }
    CHECK(FAKE_GET(entered), "did not enter blocked ioctl");
}

static void test_interface_teardown(void)
{
    struct closer c = {0};
    pthread_t th;
    int raw, fd;
    char path[64];

    fake_reset();
    cp2105();
    raw = open("/dev/null", O_RDWR);
    snprintf(path, sizeof(path), "usbfd:%d@0", raw);
    c.fd = open_port(path);
    FAKE_SET(pause_release, 1);
    pthread_create(&th, NULL, close_in_thread, &c);
    wait_for_transfer();
    CHECK(open_port(path) == -RIG_EACCESS, "reopened during RELEASEINTERFACE");
    FAKE_SET(pause_release, 0);
    pthread_join(th, NULL);
    fd = open_port(path);
    CHECK(fd >= 0 && F.claimed[0], "reopen after reconnect");
    usb_serial_close(fd);
    close(raw);
}

static void *read_lines(void *arg)
{
    int cts;
    int *fd = arg;

    usb_serial_get_status(*fd, &cts, NULL, NULL);
    return NULL;
}

static void test_parallel_lines(void)
{
    int a, b;
    pthread_t th;

    fake_reset();
    cp2105();
    sysfs(0x10c4, 0xea70);
    a = open_port("usb:10c4:ea70@0");
    b = open_port("usb:10c4:ea70@1");
    CHECK(usb_serial_set_rts(b, 1) == RIG_OK, "set RTS");
    FAKE_SET(pause_status, 1);
    pthread_create(&th, NULL, read_lines, &a);
    wait_for_transfer();
    CHECK(usb_serial_is_fd(b) && usb_serial_set_rts(b, 0) == RIG_OK,
          "another port blocked RTS off");
    FAKE_SET(pause_status, 0);
    pthread_join(th, NULL);
    usb_serial_close(b);
    usb_serial_close(a);
}

/* Delay the first packet until the receive pump has seen XOFF. */
static struct usbser *held_write(hamlib_port_t *rp)
{
    uint8_t out[XONXOFF_BYTES];
    const uint8_t xoff = USBSER_XOFF;
    double until;
    struct usbser *u;

    fake_reset();
    cp2105();
    sysfs(0x10c4, 0xea70);
    port(rp, "usb:10c4:ea70");
    rp->parm.serial.handshake = RIG_HANDSHAKE_XONXOFF;
    CHECK(serial_open(rp) == RIG_OK, "XON/XOFF open");
    u = by_fd(rp->fd);
    if (!u) { return NULL; }

    memset(out, 'X', sizeof(out));
    FAKE_SET(pause_packet, 1);
    CHECK(write(rp->fd, out, sizeof(out)) == (ssize_t)sizeof(out), "write");
    wait_for_transfer();
    rx_queue(&xoff, 1);
    until = now() + 2;
    while (!FLAG_GET(u->held) && now() < until) { usleep(1000); }
    FAKE_SET(pause_packet, 0);
    CHECK(FLAG_GET(u->held) && tx_has(MPS, 2), "missing XOFF or first packet");
    return u;
}

static void test_drain_xon(void)
{
    hamlib_port_t rp;
    struct closer c = {0};
    pthread_t th;
    const uint8_t xon = USBSER_XON;
    struct usbser *u = held_write(&rp);
    double until;

    if (!u) { return; }
    c.fd = rp.fd;
    pthread_create(&th, NULL, close_in_thread, &c);
    until = now() + 2;
    while (!FLAG_GET(u->closing) && now() < until) { usleep(1000); }
    CHECK(FLAG_GET(u->closing) && tx_len() == MPS, "close not draining");
    rx_queue(&xon, 1);
    pthread_join(th, NULL);
    CHECK(tx_len() == XONXOFF_BYTES, "XON during close lost bytes");
}

struct setup_call { hamlib_port_t rp; int rc; };

static void *setup_thread(void *arg)
{
    struct setup_call *call = arg;

    call->rc = usb_serial_setup(&call->rp);
    return NULL;
}

static void test_drain_timeout(void)
{
    struct setup_call call;
    struct usbser *u = held_write(&call.rp);
    double until;
    int active;
    pthread_t th;

    if (!u) { return; }
    drain_ns = 1000000000ULL;
    pthread_create(&th, NULL, setup_thread, &call);
    until = now() + 2;
    do
    {
        usleep(1000);
        pthread_mutex_lock(&usbser_lock);
        active = u->inuse;
        pthread_mutex_unlock(&usbser_lock);
    }
    while (!active && now() < until);

    CHECK(active, "setup did not retain the port");
    usb_serial_close(call.rp.fd);
    pthread_join(th, NULL);
    CHECK(call.rc == -RIG_EIO && !F.claimed[0] && slots_free() == USBSER_MAX,
          "close did not interrupt setup, rc %d", call.rc);
    drain_ns = 30000000000ULL;
}

static void test_live_timeout(void)
{
    hamlib_port_t rp;
    const uint8_t xon = USBSER_XON;
    struct usbser *u = held_write(&rp);
    int before;

    if (!u) { return; }
    before = F.nctl;
    drain_ns = 150000000ULL;
    rp.parm.serial.rate = 9600;
    CHECK(usb_serial_setup(&rp) == -RIG_ETIMEOUT && F.nctl == before,
          "changed baud under XOFF");
    rx_queue(&xon, 1);
    CHECK(tx_has(XONXOFF_BYTES, 2), "data never drained");
    pthread_mutex_lock(&u->tx_lock);
    u->tx_done_ns = mono_ns() + 500000000ULL;
    pthread_mutex_unlock(&u->tx_lock);
    CHECK(usb_serial_setup(&rp) == -RIG_ETIMEOUT && F.nctl == before,
          "changed baud while bytes still on the wire");
    drain_ns = 30000000000ULL;
    CHECK(usb_serial_setup(&rp) == RIG_OK && F.nctl > before, "retry after drain");
    ser_close(&rp);
}

static int failing_open(RIG *rig)
{
    (void)rig;
    return -RIG_EPROTO;
}

/* A backend whose open fails, with a DCD port of its own: the unwind closes
 * that port as it was opened (ser_open), and nothing else (stdin). */
static void test_dcd_port_when_backend_open_fails(void)
{
    static struct rig_caps caps;
    struct rig_caps *orig;
    RIG *rig;

    if (fcntl(0, F_GETFD) == -1) { open("/dev/null", O_RDONLY); }

    fake_reset();
    cp2105();
    sysfs(0x10c4, 0xea70);
    rig = rig_init(RIG_MODEL_DUMMY);
    CHECK(rig != NULL, "rig_init");

    if (!rig) { return; }

    orig = rig->caps;
    caps = *orig;
    caps.rig_open = failing_open;
    rig->caps = &caps;
    rig_set_conf(rig, rig_token_lookup(rig, "dcd_type"), "CTS");
    rig_set_conf(rig, rig_token_lookup(rig, "dcd_pathname"), "usb:10c4:ea70@1");
    CHECK(rig_open(rig) != RIG_OK, "rig_open succeeded with the backend failing");
    CHECK(!F.claimed[1] && slots_free() == USBSER_MAX, "the DCD port was left open");
    CHECK(fcntl(0, F_GETFD) != -1, "the unwind closed stdin");
    rig->caps = orig;
    rig_cleanup(rig);

    if (fcntl(0, F_GETFD) == -1) { open("/dev/null", O_RDONLY); }
}

int main(void)
{
    char tmpl[] = "/tmp/testusbserial.XXXXXX";

    if (!mkdtemp(tmpl))
    {
        perror("mkdtemp");
        return 1;
    }

    snprintf(sysfs_root, sizeof(sysfs_root), "%s", tmpl);
    pthread_mutex_init(&F.lock, NULL);
    rig_set_debug(RIG_DEBUG_NONE);

    signal(SIGALRM, watchdog);
    RUN(test_path_forms);
    RUN(test_two_interfaces);
    RUN(test_failed_opens);
    RUN(test_no_lost_bytes);
    RUN(test_shutdown_and_unplug);
    RUN(test_replug);
    RUN(test_hamlib_paths);
    RUN(test_ftdi);
    RUN(test_cdc_acm);
    RUN(test_null_port);
    RUN(test_tx_retries);
    RUN(test_close_drains);
    RUN(test_usbfd_unsupported);
    RUN(test_ftdi_rates);
    RUN(test_unplug_read);
    RUN(test_zero_framing);
    RUN(test_second_open_busy);
    RUN(test_cdc_ethernet_skipped);
    RUN(test_usbfd_parse);
    RUN(test_close_does_not_block_others);
    RUN(test_open_failure_after_claim);
    RUN(test_unplug_wakes_read);
    RUN(test_shared_descriptor);
    RUN(test_bad_interface_suffix);
    RUN(test_not_found_while_opening);
    RUN(test_unlisted_vendor_interface);
    RUN(test_ch340_version);
    RUN(test_pl2303_close_keeps_queue);
    RUN(test_xonxoff);
    RUN(test_live_baud_change);
    RUN(test_dcd_port_when_backend_open_fails);
    RUN(test_probe_teardown);
    RUN(test_inactive_alternate);
    RUN(test_in_stall);
    RUN(test_interface_teardown);
    RUN(test_parallel_lines);
    RUN(test_drain_xon);
    RUN(test_drain_timeout);
    RUN(test_live_timeout);

    {
        char cmd[300];

        snprintf(cmd, sizeof(cmd), "rm -rf '%s'", tmpl);

        if (system(cmd) != 0) { /* only a leftover directory */ }
    }

    printf("testusbserial: %s\n", failures ? "FAILED" : "ok");
    return failures ? 1 : 0;
}

#else

#include <stdio.h>

int main(void)
{
    printf("testusbserial: no Linux usbfs, skipped\n");
    return 77;
}

#endif
