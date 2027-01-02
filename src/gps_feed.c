/*
 *  Hamlib GPS feed
 *  Copyright (c) 2027 by Sardar Azari AC8L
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
/* SPDX-License-Identifier: LGPL-2.1-or-later */

/* The GPS feed: a thread that reads the device or connection named by the */
/* gps_pathname option and publishes each position to the GPS service. */

#include "hamlib/config.h"

#include <ctype.h>
#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/time.h>
#include <sys/types.h>
#include <time.h>
#include <unistd.h>

#include "hamlib/rig.h"
#include "hamlib/port.h"
#include "gps_feed.h"
#include "gps_gpsd.h"
#include "gps_nmea.h"
#include "iofunc.h"
#include "misc.h"
#include "network.h"
#include "serial.h"
#include "stream_proto.h"       /* the socket headers and socket_close() */

#define GPSD_SCHEME       "gpsd://"
#define GPSD_DEFAULT_PORT "2947"

#define NMEA_LINE_MAX 255       /* what the parser accepts */
#define GPSD_LINE_MAX 16383     /* a SKY with many satellites has thousands */

#define STOP_CHECK_MS      200  /* longest wait without a look at the stop flag */
#define PORT_TIMEOUT_MS    1000
#define CONNECT_TIMEOUT_MS 10000        /* for each address of the host */
#define NMEA_SILENCE_MS    5000         /* then a network peer counts as gone */
#define GPSD_SILENCE_MS    60000        /* quiet while it has no receiver */
#define RETRY_MIN_MS       1000
#define RETRY_MAX_MS       30000

struct gps_feed
{
    struct gps_service *svc;
    struct gps_config config;   /* our own copy */
    pthread_t thread;
    pthread_mutex_t mutex;      /* for cond */
    pthread_cond_t cond;        /* wakes the thread from a pause to stop */
    int use_monotonic;          /* the clock of cond */
    int stop;                   /* atomic */
    int silence_ms;             /* atomic */
    struct gps_feed_stats stats;        /* atomic, each counter by itself */

    /* Only the thread uses the rest once it runs. */
    struct gps_feed_address address;
    hamlib_port_t port;
    char reason[160];           /* why the last open failed */
    int open_failed;            /* since the last open that succeeded */
    int64_t retry_ms;           /* the next pause before another open */
    struct gps_nmea nmea;
    struct gps_gpsd gpsd;

    size_t line_max;
    size_t line_len;
    int line_dropped;           /* too long: skip the rest of it */
    int64_t line_ms;            /* when its first byte arrived */
    char line[GPSD_LINE_MAX + 1];
};


static int feed_stopping(const struct gps_feed *feed)
{
    return __atomic_load_n(&feed->stop, __ATOMIC_ACQUIRE);
}


static void count(unsigned *counter)
{
    __atomic_add_fetch(counter, 1, __ATOMIC_RELAXED);
}


static int feed_cond_init(struct gps_feed *feed)
{
#if !defined(__APPLE__) && !defined(_WIN32) && \
    defined(HAVE_PTHREAD_CONDATTR_SETCLOCK)
    pthread_condattr_t attr;

    if (pthread_condattr_init(&attr) == 0)
    {
        int err;

        feed->use_monotonic =
            pthread_condattr_setclock(&attr, CLOCK_MONOTONIC) == 0;
        err = pthread_cond_init(&feed->cond,
                                feed->use_monotonic ? &attr : NULL);
        pthread_condattr_destroy(&attr);
        return err;
    }

#endif
    return pthread_cond_init(&feed->cond, NULL);
}


/* Waits ms, or until the feed is stopped. */
static void feed_pause(struct gps_feed *feed, int64_t ms)
{
    int64_t end_ms = rig_monotonic_ms() + ms;

    pthread_mutex_lock(&feed->mutex);

    while (!feed_stopping(feed))
    {
        int64_t left_ms = end_ms - rig_monotonic_ms();
        struct timespec timeout = { 0 };

        if (left_ms <= 0)
        {
            break;
        }

#if defined(__APPLE__) || defined(_WIN32)
        timeout.tv_sec = left_ms / 1000;
        timeout.tv_nsec = (left_ms % 1000) * 1000000;
        pthread_cond_timedwait_relative_np(&feed->cond, &feed->mutex, &timeout);
#else
        clock_gettime(feed->use_monotonic ? CLOCK_MONOTONIC : CLOCK_REALTIME,
                      &timeout);
        timeout.tv_sec += left_ms / 1000;
        timeout.tv_nsec += (left_ms % 1000) * 1000000;

        if (timeout.tv_nsec >= 1000000000L)
        {
            timeout.tv_sec++;
            timeout.tv_nsec -= 1000000000L;
        }

        pthread_cond_timedwait(&feed->cond, &feed->mutex, &timeout);
#endif
    }

    pthread_mutex_unlock(&feed->mutex);
}


/* text is ":" and digits and nothing else */
static int is_port_suffix(const char *text)
{
    return text[0] == ':' && isdigit((unsigned char) text[1])
           && text[1 + strspn(text + 1, "0123456789")] == '\0';
}


void HAMLIB_API gps_feed_parse_pathname(const char *pathname,
                                        struct gps_feed_address *out)
{
    int is_gpsd = strncmp(pathname, GPSD_SCHEME, strlen(GPSD_SCHEME)) == 0;
    char text[HAMLIB_FILPATHLEN];       /* without the scheme */
    const char *host = text;
    const char *bracket;
    const char *rest;           /* what follows the host */
    size_t host_len;
    long port;

    SNPRINTF(text, sizeof(text), "%s",
             is_gpsd ? pathname + strlen(GPSD_SCHEME) : pathname);
    host_len = strlen(text);

    if (is_gpsd && host_len > 0 && text[host_len - 1] == '/')
    {
        text[host_len - 1] = '\0';      /* gpsd://host/ is a usual way to write it */
    }

    bracket = host[0] == '[' ? strchr(host, ']') : NULL;
    memset(out, 0, sizeof(*out));
    out->kind = is_gpsd ? GPS_FEED_GPSD : GPS_FEED_SERIAL;

    if (bracket != NULL)
    {
        host++;
        rest = bracket + 1;
        host_len = bracket - host;
    }
    else
    {
        rest = strchr(host, ':');

        /* More than one colon is an IPv6 address, which has no port then */
        if (rest == NULL || strchr(rest + 1, ':') != NULL)
        {
            rest = host + strlen(host);
        }

        host_len = rest - host;
    }

    if (!is_gpsd)
    {
        if (strpbrk(pathname, "/\\") != NULL || !is_port_suffix(rest))
        {
            return;
        }

        out->kind = GPS_FEED_TCP;
    }

    if (host_len == 0)
    {
        strcpy(out->host, "localhost");
    }
    else if (host_len < sizeof(out->host))
    {
        memcpy(out->host, host, host_len);      /* the rest is zero */
    }

    if (rest[0] == '\0')
    {
        strcpy(out->port, GPSD_DEFAULT_PORT);
    }
    else if (is_port_suffix(rest))
    {
        port = strtol(rest + 1, NULL, 10);

        if (port >= 1 && port <= 65535)
        {
            SNPRINTF(out->port, sizeof(out->port), "%ld", port);
        }
    }
}


/* Notes why an open fails, for the one message about it. */
static void set_reason(struct gps_feed *feed, const char *what,
                       const char *detail)
{
    snprintf(feed->reason, sizeof(feed->reason), "%s: %s", what, detail);
}


/* No serial port on Windows, see gps_feed_start() */
#ifndef _WIN32

/* An open serial port at the configured speed, with RTS and DTR as the options
 * say, or an error and nothing left open. */
static int open_serial(struct gps_feed *feed)
{
    hamlib_port_t *port = &feed->port;
    struct stat st;
    int ret;

    /* port_open() tries a missing device twice and logs several errors */
    if (stat(feed->config.pathname, &st) != 0)
    {
        set_reason(feed, "cannot find the device", strerror(errno));
        return -RIG_EIO;
    }

    port->type.rig = RIG_PORT_SERIAL;
    strcpy(port->pathname, feed->config.pathname);
    port->parm.serial.rate = feed->config.serial_speed;
    port->parm.serial.data_bits = 8;
    port->parm.serial.stop_bits = 1;
    port->parm.serial.parity = RIG_PARITY_NONE;
    port->parm.serial.handshake = RIG_HANDSHAKE_NONE;
    /* The flush in port_open() then does without read_string(), which keeps
     * static state and belongs to the thread that talks to the radio */
    port->flushx = 1;

    /* port_open() would set the lines too, but when it fails nobody can tell
     * whether it has closed the descriptor. Without the lines it always has. */
    port->parm.serial.rts_state = RIG_SIGNAL_UNSET;
    port->parm.serial.dtr_state = RIG_SIGNAL_UNSET;
    ret = port_open(port);

    if (ret != RIG_OK)
    {
        port->fd = -1;
        set_reason(feed, "cannot open the serial port",
                   "see the error before this");
        return ret;
    }

    port->parm.serial.rts_state = feed->config.rts_state;
    port->parm.serial.dtr_state = feed->config.dtr_state;

    if (feed->config.rts_state != RIG_SIGNAL_UNSET)
    {
        ret = ser_set_rts(port, feed->config.rts_state == RIG_SIGNAL_ON);
    }

    if (feed->config.dtr_state != RIG_SIGNAL_UNSET)     /* whatever RTS did */
    {
        int err = ser_set_dtr(port, feed->config.dtr_state == RIG_SIGNAL_ON);

        ret = ret != RIG_OK ? ret : err;
    }

    if (ret != RIG_OK)
    {
        /* A raised line may key a radio: do not keep such a port */
        set_reason(feed, "cannot set RTS and DTR",
                   "if the port has no such lines, set both gps_rts_state and "
                   "gps_dtr_state to Unset");
        port_close(port, RIG_PORT_SERIAL);
    }

    return ret;
}

#endif


#ifdef _WIN32

/* A blocking connect: it ends by itself after the system's own timeout. */
static int open_network(struct gps_feed *feed)
{
    hamlib_port_t *port = &feed->port;
    char detail[32];
    int len;
    int ret;

    port->type.rig = RIG_PORT_NETWORK;
    len = snprintf(port->pathname, sizeof(port->pathname),
                   strchr(feed->address.host, ':') ? "[%s]:%s" : "%s:%s",
                   feed->address.host, feed->address.port);

    if (len < 0 || (size_t) len >= sizeof(port->pathname))
    {
        set_reason(feed, "cannot connect", "the address is too long");
        return -RIG_ECONF;
    }

    ret = network_open(port, 0);

    if (ret != RIG_OK)
    {
        snprintf(detail, sizeof(detail), "network error %d", WSAGetLastError());
        set_reason(feed, "cannot connect", detail);
    }

    return ret;
}


static int send_watch(struct gps_feed *feed)
{
    return write_block(&feed->port, (const unsigned char *) GPS_GPSD_WATCH,
                       strlen(GPS_GPSD_WATCH));
}

#else

/* 1 when the non-blocking connect of fd has succeeded, otherwise 0 with the
 * reason in errno. */
static int wait_connected(const struct gps_feed *feed, int fd)
{
    int64_t end_ms = rig_monotonic_ms() + CONNECT_TIMEOUT_MS;

    while (!feed_stopping(feed) && rig_monotonic_ms() < end_ms)
    {
        struct timeval timeout = { 0, STOP_CHECK_MS * 1000 };
        fd_set fds;
        int ready;

        FD_ZERO(&fds);
        FD_SET(fd, &fds);
        ready = select(fd + 1, NULL, &fds, NULL, &timeout);

        if (ready > 0)
        {
            int err = 0;
            socklen_t len = sizeof(err);

            if (getsockopt(fd, SOL_SOCKET, SO_ERROR, &err, &len) != 0)
            {
                return 0;
            }

            errno = err;
            return err == 0;
        }

        if (ready < 0 && errno != EINTR)
        {
            return 0;
        }
    }

    errno = ETIMEDOUT;
    return 0;
}


/* A connected, non-blocking socket, or -1 with the reason in errno. */
static int connect_to(const struct gps_feed *feed, const struct addrinfo *ai)
{
    int fd = socket(ai->ai_family, ai->ai_socktype, ai->ai_protocol);
    int flags, err;

    if (fd < 0)
    {
        return -1;
    }

#ifdef SO_NOSIGPIPE
    /* Before the connect: a connection the peer has reset refuses it */
    int enabled = 1;

    if (setsockopt(fd, SOL_SOCKET, SO_NOSIGPIPE, &enabled,
                   sizeof(enabled)) != 0)
    {
        err = errno;
        socket_close(fd);
        errno = err;
        return -1;
    }

#endif

    if (fd >= FD_SETSIZE)       /* too high for select() */
    {
        socket_close(fd);
        errno = EMFILE;
        return -1;
    }

    flags = fcntl(fd, F_GETFL);

    if (flags != -1 && fcntl(fd, F_SETFL, flags | O_NONBLOCK) != -1
            && (connect(fd, ai->ai_addr, ai->ai_addrlen) == 0
                || ((errno == EINPROGRESS || errno == EINTR)
                    && wait_connected(feed, fd))))
    {
        return fd;
    }

    err = errno;
    socket_close(fd);
    errno = err;
    return -1;
}


/* Like network_open(), but its connect blocks for a minute and more when the
 * host is off, and rig_close() would have to wait for it. */
static int open_network(struct gps_feed *feed)
{
    struct addrinfo hints = { 0 };
    struct addrinfo *list;
    int err;

    feed->port.type.rig = RIG_PORT_NETWORK;
    hints.ai_family = AF_UNSPEC;
    hints.ai_socktype = SOCK_STREAM;

    err = getaddrinfo(feed->address.host, feed->address.port, &hints, &list);

    if (err != 0)
    {
        set_reason(feed, "cannot find the host", gai_strerror(err));
        return -RIG_ECONF;
    }

    for (const struct addrinfo *ai = list;
            ai != NULL && feed->port.fd == -1 && !feed_stopping(feed);
            ai = ai->ai_next)
    {
        feed->port.fd = connect_to(feed, ai);

        if (feed->port.fd == -1)
        {
            set_reason(feed, "cannot connect", strerror(errno));
        }
    }

    freeaddrinfo(list);
    return feed->port.fd == -1 ? -RIG_EIO : RIG_OK;
}


static int send_watch(struct gps_feed *feed)
{
    size_t len = strlen(GPS_GPSD_WATCH);
    int flags = 0;

#ifdef MSG_NOSIGNAL
    flags |= MSG_NOSIGNAL;      /* no SIGPIPE when the peer is gone */
#endif

    /* The buffer of a new connection has room for this line */
    return send(feed->port.fd, GPS_GPSD_WATCH, len, flags) == (ssize_t) len
           ? RIG_OK : -RIG_EIO;
}

#endif


static void close_port(struct gps_feed *feed)
{
    port_close(&feed->port, feed->port.type.rig);
}


static int open_port(struct gps_feed *feed)
{
    hamlib_port_t *port = &feed->port;
    int ret;

    memset(port, 0, sizeof(*port));
    port->fd = -1;
    port->timeout = PORT_TIMEOUT_MS;

#ifndef _WIN32

    if (feed->address.kind == GPS_FEED_SERIAL)
    {
        return open_serial(feed);
    }

#endif

    if (feed->address.port[0] == '\0')
    {
        set_reason(feed, "invalid port number", "must be 1 to 65535");
        return -RIG_ECONF;
    }

    ret = open_network(feed);

    if (ret == RIG_OK && feed->address.kind == GPS_FEED_GPSD)
    {
        ret = send_watch(feed);

        if (ret != RIG_OK)
        {
            set_reason(feed, "cannot send to gpsd", "the connection is lost");
            close_port(feed);
        }
    }

    return ret;
}


/* After a failed select() or read: whether it was only interrupted or early. */
static int is_passing_error(void)
{
#ifdef _WIN32
    int err = WSAGetLastError();        /* Winsock leaves errno alone */

    return err == WSAEINTR || err == WSAEWOULDBLOCK;
#else
    return errno == EINTR || errno == EAGAIN || errno == EWOULDBLOCK;
#endif
}


/* Reads what is there into buf. Returns the number of bytes, -RIG_ETIMEOUT
 * when none came for a moment, another error when the feed is gone.
 *
 * read_block_direct() would not do here: at the end of a connection it tries
 * again forever. */
static int read_port(struct gps_feed *feed, unsigned char *buf, size_t size)
{
    int fd = feed->port.fd;
    struct timeval timeout = { 0, STOP_CHECK_MS * 1000 };
    fd_set fds;
    int ready;
    ssize_t n;

#ifndef _WIN32

    if (fd >= FD_SETSIZE)
    {
        return -RIG_EIO;
    }

#endif

    FD_ZERO(&fds);
    FD_SET(fd, &fds);
    ready = select(fd + 1, &fds, NULL, NULL, &timeout);

    if (ready == 0)
    {
        return -RIG_ETIMEOUT;
    }

    if (ready < 0)
    {
        return is_passing_error() ? -RIG_ETIMEOUT : -RIG_EIO;
    }

    if (feed->address.kind == GPS_FEED_SERIAL)
    {
        n = read(fd, buf, size);
    }
    else
    {
        n = recv(fd, (void *) buf, size, 0);
    }

    if (n > 0)
    {
        return (int) n;
    }

    if (n < 0 && is_passing_error())
    {
        return -RIG_ETIMEOUT;
    }

    return -RIG_EIO;            /* an error or the end */
}


static void start_line(struct gps_feed *feed)
{
    feed->line_len = 0;
    feed->line_dropped = 0;
}


static void finish_line(struct gps_feed *feed)
{
    struct rig_position pos;
    int ret;

    if (feed->line_len > 0 && !feed->line_dropped)
    {
        feed->line[feed->line_len] = '\0';
        ret = feed->address.kind == GPS_FEED_GPSD
              ? gps_gpsd_feed_line(&feed->gpsd, feed->line, &pos)
              : gps_nmea_feed_line(&feed->nmea, feed->line, &pos);

        if (ret < 0)
        {
            count(&feed->stats.lines_bad);
        }
        else
        {
            count(&feed->stats.lines_good);
            feed->retry_ms = RETRY_MIN_MS;
        }

        if (ret == 1)
        {
            gps_service_publish(feed->svc, &pos, feed->line_ms);
        }
    }

    start_line(feed);
}


static void take_byte(struct gps_feed *feed, unsigned char byte, int64_t now_ms)
{
    if (byte == '\n')
    {
        finish_line(feed);
        return;
    }

    if (byte == '\r')
    {
        return;
    }

    /* A '$' begins a sentence and occurs nowhere else in one. What is in front
     * of it is other traffic on the port, which may have no line end of its
     * own, or a sentence that was cut off. */
    if (byte == '$' && feed->address.kind != GPS_FEED_GPSD)
    {
        if (feed->line_len > 0 && feed->line[0] == '$' && !feed->line_dropped)
        {
            count(&feed->stats.lines_bad);
        }

        start_line(feed);
    }

    if (feed->line_dropped)
    {
        return;
    }

    if (feed->line_len == feed->line_max)
    {
        count(&feed->stats.lines_bad);
        feed->line_dropped = 1;
        return;
    }

    if (feed->line_len == 0)
    {
        feed->line_ms = now_ms;
    }

    /* A zero byte would hide the rest of the line from the parser */
    feed->line[feed->line_len++] = byte == '\0' ? '?' : (char) byte;
}


/* Reads the open port until it fails, falls silent or the feed is stopped. */
static void read_lines(struct gps_feed *feed)
{
    unsigned char buf[256];
    int64_t last_ms = rig_monotonic_ms();

    gps_nmea_init(&feed->nmea);
    gps_gpsd_init(&feed->gpsd);
    start_line(feed);

    while (!feed_stopping(feed))
    {
        int n = read_port(feed, buf, sizeof(buf));
        int64_t now_ms = rig_monotonic_ms();

        if (n > 0)
        {
            last_ms = now_ms;

            for (int i = 0; i < n; i++)
            {
                take_byte(feed, buf[i], now_ms);
            }
        }
        else if (n == -RIG_ETIMEOUT)
        {
            if (feed->address.kind != GPS_FEED_SERIAL
                    && now_ms - last_ms >= __atomic_load_n(&feed->silence_ms,
                            __ATOMIC_RELAXED))
            {
                rig_debug(RIG_DEBUG_VERBOSE, "%s: nothing from the GPS at %s\n",
                          __func__, feed->config.pathname);
                return;
            }
        }
        else
        {
            rig_debug(RIG_DEBUG_WARN, "%s: lost the GPS at %s\n", __func__,
                      feed->config.pathname);
            return;
        }
    }
}


static void *feed_thread(void *arg)
{
    struct gps_feed *feed = arg;

    feed->retry_ms = RETRY_MIN_MS;

    while (!feed_stopping(feed))
    {
        if (open_port(feed) == RIG_OK)
        {
            rig_debug(RIG_DEBUG_VERBOSE, "%s: reading the GPS at %s\n", __func__,
                      feed->config.pathname);
            feed->open_failed = 0;
            count(&feed->stats.opens);
            read_lines(feed);
            close_port(feed);
        }
        else if (!feed_stopping(feed))
        {
            /* A GPS that stays away is worth one warning, not one every 30 s */
            rig_debug(feed->open_failed ? RIG_DEBUG_VERBOSE : RIG_DEBUG_WARN,
                      "%s: cannot open the GPS at %s, %s\n", __func__,
                      feed->config.pathname, feed->reason);
            feed->open_failed = 1;
            count(&feed->stats.open_failures);
        }

        feed_pause(feed, feed->retry_ms);
        feed->retry_ms *= 2;

        if (feed->retry_ms > RETRY_MAX_MS)
        {
            feed->retry_ms = RETRY_MAX_MS;
        }
    }

    return NULL;
}


struct gps_feed *HAMLIB_API gps_feed_start(struct gps_service *svc,
        const struct gps_config *cfg)
{
    struct gps_feed *feed;
    struct gps_feed_address address;
    int err;

    gps_feed_parse_pathname(cfg->pathname, &address);

#ifdef _WIN32

    if (address.kind == GPS_FEED_SERIAL)
    {
        rig_debug(RIG_DEBUG_WARN, "%s: a GPS on a serial port is not supported "
                  "on Windows yet; use host:port or gpsd://\n", __func__);
        return NULL;
    }

#endif

    feed = calloc(1, sizeof(*feed));

    if (feed == NULL)
    {
        rig_debug(RIG_DEBUG_ERR, "%s: out of memory\n", __func__);
        return NULL;
    }

    feed->svc = svc;
    feed->config = *cfg;
    feed->address = address;
    feed->line_max = address.kind == GPS_FEED_GPSD ? GPSD_LINE_MAX
                     : NMEA_LINE_MAX;
    feed->silence_ms = address.kind == GPS_FEED_GPSD ? GPSD_SILENCE_MS
                       : NMEA_SILENCE_MS;
    err = pthread_mutex_init(&feed->mutex, NULL);

    if (err == 0)
    {
        err = feed_cond_init(feed);

        if (err == 0)
        {
            err = pthread_create(&feed->thread, NULL, feed_thread, feed);

            if (err == 0)
            {
                return feed;
            }

            pthread_cond_destroy(&feed->cond);
        }

        pthread_mutex_destroy(&feed->mutex);
    }

    rig_debug(RIG_DEBUG_ERR, "%s: cannot start the GPS thread: %s\n", __func__,
              strerror(err));
    free(feed);
    return NULL;
}


void HAMLIB_API gps_feed_stop(struct gps_feed *feed)
{
    if (feed == NULL)
    {
        return;
    }

    pthread_mutex_lock(&feed->mutex);
    __atomic_store_n(&feed->stop, 1, __ATOMIC_RELEASE);
    pthread_cond_broadcast(&feed->cond);
    pthread_mutex_unlock(&feed->mutex);
    pthread_join(feed->thread, NULL);

    pthread_cond_destroy(&feed->cond);
    pthread_mutex_destroy(&feed->mutex);
    free(feed);
}


void HAMLIB_API gps_feed_get_stats(const struct gps_feed *feed,
                                   struct gps_feed_stats *out)
{
    out->opens = __atomic_load_n(&feed->stats.opens, __ATOMIC_RELAXED);
    out->open_failures = __atomic_load_n(&feed->stats.open_failures,
                                         __ATOMIC_RELAXED);
    out->lines_good = __atomic_load_n(&feed->stats.lines_good, __ATOMIC_RELAXED);
    out->lines_bad = __atomic_load_n(&feed->stats.lines_bad, __ATOMIC_RELAXED);
}


void HAMLIB_API gps_feed_set_silence_ms(struct gps_feed *feed, int ms)
{
    __atomic_store_n(&feed->silence_ms, ms, __ATOMIC_RELAXED);
}
