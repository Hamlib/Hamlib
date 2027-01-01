/*
 *  Hamlib GPS feed tests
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

/* Tests of the thread that reads a GPS feed. The only devices opened are */
/* pseudo-terminals made here and sockets on 127.0.0.1 with a free port. */

#include "acutest.h"
#include "test_debug.h"

#ifndef _WIN32

#include <arpa/inet.h>
#include <errno.h>
#include <fcntl.h>
#include <math.h>
#include <netinet/in.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/select.h>
#include <sys/socket.h>
#include <unistd.h>

#include "gps.h"
#include "gps_feed.h"
#include "gps_gpsd.h"
#include "misc.h"
#include "rig_internal.h"

#define RMC_S "$GNRMC,130641.00,A,3352.128,S,15112.558,E,0.05,,010127,,,A*40"
#define RMC_W "$GPRMC,130641.00,A,4124.400,N,08139.259,W,0.00,,010127,,,A*5C"
#define GGA "$GPGGA,123519,4807.038,N,01131.000,E,1,08,0.9,545.4,M,46.9,M,,*47"
#define TPV3 "{\"class\":\"TPV\",\"device\":\"/dev/ttyGPS0\",\"mode\":3,\"time\":\"2027-01-01T13:06:41.000Z\"," \
             "\"lat\":41.406667,\"lon\":-81.654317,\"altMSL\":312.0,\"alt\":278.1,\"speed\":0.051,\"track\":84.4}"
#define SKY_U "{\"class\":\"SKY\",\"hdop\":1.1,\"uSat\":9,\"nSat\":14}"
#define GPSD_VERSION "{\"class\":\"VERSION\",\"release\":\"3.25\",\"proto_major\":3,\"proto_minor\":15}"

#define LAT_W 41.406667
#define LON_W -81.654317
#define LAT_S -33.8688

/* Longest wait for something that has to happen. It comes at once on an idle
 * machine; a busy one gets time. */
#define WAIT_MS 8000

#define IS_NEAR(a, b) (fabs((a) - (b)) <= 1e-6)


/* A pseudo-terminal: returns the master, slave_path names the other side. */
static int open_pty(char *slave_path, size_t size)
{
    int master = posix_openpt(O_RDWR | O_NOCTTY);

    TEST_ASSERT(master >= 0);
    TEST_ASSERT(grantpt(master) == 0);
    TEST_ASSERT(unlockpt(master) == 0);
    /* On macOS a write waits until somebody opens the other side */
    TEST_ASSERT(fcntl(master, F_SETFL, O_NONBLOCK) == 0);
    snprintf(slave_path, size, "%s", ptsname(master));
    return master;
}


/* A TCP listener on 127.0.0.1 with a port the kernel chose. */
static int listen_local(int *port)
{
    struct sockaddr_in addr = { .sin_family = AF_INET };
    socklen_t len = sizeof(addr);
    int fd = socket(AF_INET, SOCK_STREAM, 0);

    addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    TEST_ASSERT(fd >= 0);
    TEST_ASSERT(bind(fd, (struct sockaddr *) &addr, sizeof(addr)) == 0);
    TEST_ASSERT(listen(fd, 4) == 0);
    TEST_ASSERT(getsockname(fd, (struct sockaddr *) &addr, &len) == 0);
    *port = ntohs(addr.sin_port);
    return fd;
}


static int readable_within(int fd, int ms)
{
    struct timeval tv = { ms / 1000, (ms % 1000) * 1000 };
    fd_set fds;

    FD_ZERO(&fds);
    FD_SET(fd, &fds);
    return select(fd + 1, &fds, NULL, NULL, &tv) == 1;
}


static int accept_feed(int listener)
{
    int fd;

    TEST_ASSERT_(readable_within(listener, WAIT_MS), "the feed connects");
    fd = accept(listener, NULL, NULL);
    TEST_ASSERT(fd >= 0);
    return fd;
}


static void send_bytes(int fd, const char *data, size_t len)
{
    int64_t end = rig_monotonic_ms() + WAIT_MS;

    while (len > 0)
    {
        ssize_t n = write(fd, data, len);

        if (n < 0 && errno == EAGAIN && rig_monotonic_ms() < end)
        {
            hl_usleep(5 * 1000);
            continue;
        }

        TEST_ASSERT_(n > 0, "write: %s", strerror(errno));
        data += n;
        len -= (size_t) n;
    }
}


static void send_text(int fd, const char *text)
{
    send_bytes(fd, text, strlen(text));
}


static RIG *new_rig(void)
{
    RIG *rig = rig_init(RIG_MODEL_DUMMY);

    TEST_ASSERT(rig != NULL);
    return rig;
}


static void set_conf(RIG *rig, const char *name, const char *val)
{
    TEST_ASSERT_(rig_set_conf(rig, rig_token_lookup(rig, name), val) == RIG_OK,
                 "%s=%s", name, val);
}


/* A pseudo-terminal has no modem lines on some systems, and a port whose lines
 * cannot be set is not read. */
static void set_pty_conf(RIG *rig, const char *slave_path)
{
    set_conf(rig, "gps_pathname", slave_path);
    set_conf(rig, "gps_rts_state", "Unset");
    set_conf(rig, "gps_dtr_state", "Unset");
}


/* format has one %d for the port */
static RIG *rig_with_address(const char *format, int port)
{
    char address[64];
    RIG *rig = new_rig();

    snprintf(address, sizeof(address), format, port);
    set_conf(rig, "gps_pathname", address);
    return rig;
}


/* Runs a feed without opening the rig, for its counters. */
static struct gps_feed *start_feed(RIG *rig)
{
    struct gps_config config;
    struct gps_feed *feed;

    gps_service_copy_config(rig_gps_service(rig), &config);
    feed = gps_feed_start(rig_gps_service(rig), &config);
    TEST_ASSERT(feed != NULL);
    return feed;
}


static struct gps_feed_stats stats_of(const struct gps_feed *feed)
{
    struct gps_feed_stats stats;

    gps_feed_get_stats(feed, &stats);
    return stats;
}


static void wait_opens(const struct gps_feed *feed, unsigned opens)
{
    for (int ms = 0; ms < WAIT_MS && stats_of(feed).opens < opens; ms += 20)
    {
        hl_usleep(20 * 1000);
    }

    TEST_ASSERT_(stats_of(feed).opens >= opens, "the feed opens its device");
}


/* 1 as soon as the rig has a fix, 0 after ms without one. */
static int wait_fix(RIG *rig, struct rig_position *p, int ms)
{
    int64_t end = rig_monotonic_ms() + ms;

    do
    {
        TEST_ASSERT(rig_get_position(rig, p) == RIG_OK);

        if (p->fix != RIG_POSITION_FIX_NONE)
        {
            return 1;
        }

        hl_usleep(20 * 1000);
    }
    while (rig_monotonic_ms() < end);

    return 0;
}


/* Sends text again and again: what arrives while the port is being opened is
 * flushed. */
static int send_until_fix(RIG *rig, int fd, const char *text,
                          struct rig_position *p)
{
    for (int ms = 0; ms < WAIT_MS; ms += 200)
    {
        send_text(fd, text);

        if (wait_fix(rig, p, 200))
        {
            return 1;
        }
    }

    return 0;
}


static int count_descriptors(void)
{
    int count = 0;

    for (int fd = 0; fd < 1024; fd++)
    {
        count += fcntl(fd, F_GETFD) != -1;
    }

    return count;
}


/* Closing has to be quick even with the feed blocked. */
static void close_in_time(RIG *rig)
{
    int64_t start = rig_monotonic_ms();
    int64_t ms;

    TEST_CHECK(rig_close(rig) == RIG_OK);
    ms = rig_monotonic_ms() - start;
    TEST_CHECK_(ms < 2500, "rig_close took %d ms", (int) ms);
}


void test_serial_nmea(void)
{
    char slave[128];
    int master = open_pty(slave, sizeof(slave));
    RIG *rig = new_rig();
    struct rig_position pos;

    set_pty_conf(rig, slave);
    TEST_ASSERT(rig_open(rig) == RIG_OK);
    TEST_ASSERT(send_until_fix(rig, master, RMC_W "\r\n", &pos));
    TEST_CHECK(IS_NEAR(pos.latitude, LAT_W));
    TEST_CHECK(IS_NEAR(pos.longitude, LON_W));
    TEST_CHECK(pos.origin == RIG_POSITION_ORIGIN_EXTERNAL);
    TEST_CHECK(pos.age_ms < WAIT_MS);

    /* the next sentence replaces the position */
    send_text(master, GGA "\r\n");

    for (int ms = 0; ms < WAIT_MS && !IS_NEAR(pos.latitude, 48.1173); ms += 20)
    {
        hl_usleep(20 * 1000);
        TEST_ASSERT(rig_get_position(rig, &pos) == RIG_OK);
    }

    TEST_CHECK(IS_NEAR(pos.latitude, 48.1173));
    TEST_CHECK(rig_close(rig) == RIG_OK);
    TEST_CHECK(rig_cleanup(rig) == RIG_OK);
    close(master);
}


void test_tcp_nmea(void)
{
    int port, peer;
    int listener = listen_local(&port);
    RIG *rig = rig_with_address("127.0.0.1:%d", port);
    struct rig_position pos;

    TEST_ASSERT(rig_open(rig) == RIG_OK);
    peer = accept_feed(listener);
    send_text(peer, RMC_S "\r\n");
    TEST_ASSERT(wait_fix(rig, &pos, WAIT_MS));
    TEST_CHECK(IS_NEAR(pos.latitude, LAT_S));
    TEST_CHECK(pos.origin == RIG_POSITION_ORIGIN_EXTERNAL);
    TEST_CHECK(rig_close(rig) == RIG_OK);
    TEST_CHECK(rig_cleanup(rig) == RIG_OK);
    close(peer);
    close(listener);
}


/* Reads from a feed's connection what it sends first. */
static void check_watch(int peer)
{
    char watch[sizeof(GPS_GPSD_WATCH) + 16] = "";
    size_t len = 0;

    while (len < strlen(GPS_GPSD_WATCH) && readable_within(peer, WAIT_MS))
    {
        ssize_t n = read(peer, watch + len, sizeof(watch) - 1 - len);

        TEST_ASSERT(n > 0);
        len += (size_t) n;
    }

    TEST_CHECK_(strcmp(watch, GPS_GPSD_WATCH) == 0, "got '%s'", watch);
    TEST_CHECK_(!readable_within(peer, 100), "nothing more is sent");
}


void test_gpsd(void)
{
    int port, peer;
    int listener = listen_local(&port);
    RIG *rig = rig_with_address("gpsd://127.0.0.1:%d", port);
    struct rig_position pos;

    TEST_ASSERT(rig_open(rig) == RIG_OK);
    peer = accept_feed(listener);
    check_watch(peer);
    send_text(peer, GPSD_VERSION "\n" SKY_U "\n" TPV3 "\n");
    TEST_ASSERT(wait_fix(rig, &pos, WAIT_MS));
    TEST_CHECK(IS_NEAR(pos.latitude, LAT_W));
    TEST_CHECK(pos.valid & RIG_POSITION_VALID_SATELLITES);
    TEST_CHECK(pos.satellites == 9);
    TEST_CHECK(rig_close(rig) == RIG_OK);
    TEST_CHECK(rig_cleanup(rig) == RIG_OK);
    close(peer);
    close(listener);
}


/* Host names, a host left out and a port that cannot be. */
void test_address_forms(void)
{
    static const char *const formats[] = { "localhost:%d", "gpsd://:%d" };
    int port, peer;
    int listener = listen_local(&port);
    struct gps_feed *feed;
    RIG *rig;

    for (size_t i = 0; i < sizeof(formats) / sizeof(formats[0]); i++)
    {
        TEST_CASE(formats[i]);
        rig = rig_with_address(formats[i], port);
        feed = start_feed(rig);
        peer = accept_feed(listener);
        gps_feed_stop(feed);
        TEST_CHECK(rig_cleanup(rig) == RIG_OK);
        close(peer);
    }

    TEST_CASE("no such port");
    rig = rig_with_address("127.0.0.1:%d", 65536 + port);
    feed = start_feed(rig);

    for (int ms = 0; ms < WAIT_MS && stats_of(feed).open_failures == 0; ms += 20)
    {
        hl_usleep(20 * 1000);
    }

    TEST_CHECK(stats_of(feed).open_failures > 0);
    TEST_CHECK_(!readable_within(listener, 100), "the port is not cut to 16 bits");
    gps_feed_stop(feed);
    TEST_CHECK(rig_cleanup(rig) == RIG_OK);
    close(listener);
}


/* gpsd's lines are much longer than any NMEA sentence. */
void test_gpsd_long_lines(void)
{
    static char sky[4096], junk[20000];
    int port, peer;
    int listener = listen_local(&port);
    RIG *rig = rig_with_address("gpsd://127.0.0.1:%d", port);
    struct gps_feed *feed = start_feed(rig);
    struct rig_position pos;
    size_t len;

    len = (size_t) snprintf(sky, sizeof(sky),
                            "{\"class\":\"SKY\",\"hdop\":1.1,\"satellites\":[");

    for (int i = 1; i <= 40; i++)
    {
        len += (size_t) snprintf(sky + len, sizeof(sky) - len,
                                 "%s{\"PRN\":%d,\"el\":45.0,\"az\":120.0,"
                                 "\"ss\":33.0,\"gnssid\":0,\"svid\":%d,"
                                 "\"used\":%s}", i > 1 ? "," : "", i, i,
                                 i == 7 || i == 21 ? "true" : "false");
    }

    snprintf(sky + len, sizeof(sky) - len, "]}\n");
    TEST_CHECK_(strlen(sky) > 2500, "%d bytes", (int) strlen(sky));

    memset(junk, 'x', sizeof(junk));
    junk[sizeof(junk) - 1] = '\n';

    peer = accept_feed(listener);
    send_text(peer, sky);
    send_bytes(peer, junk, sizeof(junk));
    send_text(peer, TPV3 "\n");
    TEST_ASSERT(wait_fix(rig, &pos, WAIT_MS));
    TEST_CHECK(pos.valid & RIG_POSITION_VALID_SATELLITES);
    TEST_CHECK_(pos.satellites == 2, "satellites %d", (int) pos.satellites);
    TEST_CHECK(stats_of(feed).lines_bad == 1);
    gps_feed_stop(feed);
    TEST_CHECK(rig_cleanup(rig) == RIG_OK);
    close(peer);
    close(listener);
}


void test_broken_feed_does_not_stop_the_rig(void)
{
    RIG *rig = new_rig();
    struct rig_position pos;
    freq_t freq = 0;

    set_conf(rig, "gps_pathname", "/nonexistent/gps");
    TEST_CHECK(rig_open(rig) == RIG_OK);
    TEST_CHECK(rig_get_freq(rig, RIG_VFO_CURR, &freq) == RIG_OK);
    TEST_CHECK(freq > 0);
    TEST_CHECK(rig_get_position(rig, &pos) == RIG_OK);
    TEST_CHECK(pos.fix == RIG_POSITION_FIX_NONE);
    close_in_time(rig);
    TEST_CHECK(rig_cleanup(rig) == RIG_OK);
}


void test_garbage_between_sentences(void)
{
    char slave[128], junk[4096], too_long[303];
    int master = open_pty(slave, sizeof(slave));
    RIG *rig = new_rig();
    struct gps_feed *feed;
    struct rig_position pos;

    memset(junk, 0xff, sizeof(junk));
    memset(too_long, 'A', sizeof(too_long));
    too_long[0] = '$';
    memcpy(too_long + 300, "\r\n", 3);

    set_pty_conf(rig, slave);
    feed = start_feed(rig);
    wait_opens(feed, 1);
    send_bytes(master, junk, sizeof(junk));
    send_text(master, "IF00014074000;\r\n");
    send_text(master, too_long);
    send_text(master, RMC_W "\r\n");
    TEST_ASSERT(wait_fix(rig, &pos, WAIT_MS));
    TEST_CHECK(IS_NEAR(pos.latitude, LAT_W));
    TEST_CHECK_(stats_of(feed).lines_bad >= 2, "%u bad lines",
                stats_of(feed).lines_bad);
    gps_feed_stop(feed);
    TEST_CHECK(rig_cleanup(rig) == RIG_OK);
    close(master);
}


/* Sends text to a new feed: the sentence in it has to come through. */
static void check_resync(const char *what, const char *text, size_t len,
                         unsigned lines_bad)
{
    int port, peer;
    int listener = listen_local(&port);
    RIG *rig = rig_with_address("127.0.0.1:%d", port);
    struct gps_feed *feed = start_feed(rig);
    struct rig_position pos;

    TEST_CASE(what);
    peer = accept_feed(listener);
    send_bytes(peer, text, len);
    TEST_CHECK(wait_fix(rig, &pos, WAIT_MS));
    TEST_CHECK(IS_NEAR(pos.latitude, LAT_W));
    TEST_CHECK_(stats_of(feed).lines_bad == lines_bad, "%u bad lines",
                stats_of(feed).lines_bad);
    TEST_CHECK(stats_of(feed).lines_good == 1);
    gps_feed_stop(feed);
    TEST_CHECK(rig_cleanup(rig) == RIG_OK);
    close(peer);
    close(listener);
}


void test_sentence_behind_other_data(void)
{
    static const char sentence[] = RMC_W "\r\n";
    static const char glued[] = "FA00014074000;" RMC_W "\r\n";
    static const char cut_off[] = "$GPRMC,1306" RMC_W "\r\n";
    static const char with_nul[] = "\0\0" RMC_W "\r\n";
    char junk[4096 + sizeof(sentence)];

    check_resync("CAT answer", glued, sizeof(glued) - 1, 0);
    check_resync("sentence cut off", cut_off, sizeof(cut_off) - 1, 1);
    check_resync("zero bytes", with_nul, sizeof(with_nul) - 1, 0);

    /* the sentence itself crosses the length limit */
    memset(junk, 0xff, sizeof(junk));
    memcpy(junk + 220, sentence, sizeof(sentence));
    check_resync("220 bytes", junk, 220 + sizeof(sentence) - 1, 0);

    memset(junk, 0xff, sizeof(junk));
    memcpy(junk + 4096, sentence, sizeof(sentence));
    check_resync("4096 bytes", junk, sizeof(junk) - 1, 1);
}


void test_peer_closes_and_returns(void)
{
    int port, peer;
    int listener = listen_local(&port);
    RIG *rig = rig_with_address("127.0.0.1:%d", port);
    struct rig_position pos;

    set_conf(rig, "gps_stale_ms", "300");
    TEST_ASSERT(rig_open(rig) == RIG_OK);
    peer = accept_feed(listener);
    send_text(peer, RMC_S "\r\n");
    TEST_ASSERT(wait_fix(rig, &pos, WAIT_MS));
    close(peer);

    for (int ms = 0; ms < WAIT_MS && !(pos.flags & RIG_POSITION_FLAG_STALE);
            ms += 20)
    {
        hl_usleep(20 * 1000);
        TEST_ASSERT(rig_get_position(rig, &pos) == RIG_OK);
    }

    TEST_CHECK(pos.flags & RIG_POSITION_FLAG_STALE);
    TEST_CHECK(IS_NEAR(pos.latitude, LAT_S));

    peer = accept_feed(listener);

    for (int ms = 0; ms < WAIT_MS; ms += 20)
    {
        send_text(peer, RMC_W "\r\n");
        hl_usleep(20 * 1000);
        TEST_ASSERT(rig_get_position(rig, &pos) == RIG_OK);

        if (IS_NEAR(pos.latitude, LAT_W)
                && !(pos.flags & RIG_POSITION_FLAG_STALE))
        {
            break;
        }
    }

    TEST_CHECK(IS_NEAR(pos.latitude, LAT_W));
    TEST_CHECK(!(pos.flags & RIG_POSITION_FLAG_STALE));
    TEST_CHECK(rig_close(rig) == RIG_OK);
    TEST_CHECK(rig_cleanup(rig) == RIG_OK);
    close(peer);
    close(listener);
}


void test_close_while_blocked(void)
{
    char slave[128];
    int port, peer;
    int listener = listen_local(&port);
    int master = open_pty(slave, sizeof(slave));
    RIG *rig = rig_with_address("127.0.0.1:%d", port);

    TEST_CASE("TCP peer connected and silent");
    TEST_ASSERT(rig_open(rig) == RIG_OK);
    peer = accept_feed(listener);
    hl_usleep(100 * 1000);
    close_in_time(rig);
    TEST_CHECK_(readable_within(peer, WAIT_MS), "the connection is closed");
    TEST_CHECK(rig_cleanup(rig) == RIG_OK);
    close(peer);
    close(listener);

    TEST_CASE("serial device open and silent");
    rig = new_rig();
    set_pty_conf(rig, slave);
    TEST_ASSERT(rig_open(rig) == RIG_OK);
    hl_usleep(300 * 1000);
    close_in_time(rig);
    TEST_CHECK(rig_cleanup(rig) == RIG_OK);
    close(master);
}


void test_source_rig_starts_no_feed(void)
{
    char slave[128];
    int master = open_pty(slave, sizeof(slave));
    RIG *rig = new_rig();
    struct rig_position pos;
    int fd = open(slave, O_RDONLY | O_NOCTTY | O_NONBLOCK);

    TEST_ASSERT(fd >= 0);
    set_pty_conf(rig, slave);
    set_conf(rig, "gps_source", "rig");
    TEST_ASSERT(rig_open(rig) == RIG_OK);
    send_text(master, RMC_W "\r\n");
    hl_usleep(500 * 1000);
    TEST_CHECK(rig_get_position(rig, &pos) == -RIG_ENAVAIL);

    /* nobody has read the sentence */
    TEST_CHECK(readable_within(fd, WAIT_MS));
    close(fd);

    TEST_CHECK(rig_close(rig) == RIG_OK);
    TEST_CHECK(rig_cleanup(rig) == RIG_OK);
    close(master);
}


/* A raised RTS or DTR can key a radio: a port that does not take the states
 * from the options is given back unread. */
void test_lines_not_set_is_a_failed_open(void)
{
    char slave[128];
    int master = open_pty(slave, sizeof(slave));
    int bits = TIOCM_RTS;
    int fd = open(slave, O_RDWR | O_NOCTTY | O_NONBLOCK);
    int has_lines, descriptors;
    RIG *rig = new_rig();
    struct gps_feed *feed;
    struct gps_feed_stats stats;

    TEST_ASSERT(fd >= 0);
    has_lines = ioctl(fd, TIOCMBIC, &bits) == 0;
    close(fd);

    set_conf(rig, "gps_pathname", slave);
    descriptors = count_descriptors();
    feed = start_feed(rig);

    for (int ms = 0; ms < WAIT_MS; ms += 20)
    {
        stats = stats_of(feed);

        if (has_lines ? stats.opens > 0 : stats.open_failures > 1)
        {
            break;
        }

        hl_usleep(20 * 1000);
    }

    if (has_lines)
    {
        TEST_CHECK(stats.opens == 1);
    }
    else
    {
        TEST_CHECK_(stats.open_failures > 1, "%u failures", stats.open_failures);
        TEST_CHECK(stats.opens == 0);
    }

    gps_feed_stop(feed);
    TEST_CHECK_(count_descriptors() == descriptors, "%d descriptors, %d before",
                count_descriptors(), descriptors);
    TEST_CHECK(rig_cleanup(rig) == RIG_OK);
    close(master);
}


/* A connection that ends at once is not tried again at once, and leaves no
 * descriptor behind. */
void test_reconnect_waits_and_leaks_nothing(void)
{
    int port;
    int listener = listen_local(&port);
    RIG *rig = rig_with_address("127.0.0.1:%d", port);
    int descriptors = count_descriptors();
    struct gps_feed *feed = start_feed(rig);
    int64_t start = rig_monotonic_ms();
    int64_t ms;

    close(accept_feed(listener));
    close(accept_feed(listener));
    close(accept_feed(listener));
    ms = rig_monotonic_ms() - start;
    TEST_CHECK_(ms >= 2800, "two pauses of 1 s and 2 s took %d ms", (int) ms);

    gps_feed_stop(feed);
    TEST_CHECK_(count_descriptors() == descriptors, "%d descriptors, %d before",
                count_descriptors(), descriptors);
    TEST_CHECK(rig_cleanup(rig) == RIG_OK);
    close(listener);
}


void test_two_rigs(void)
{
    int port1, port2, peer1, peer2;
    int listener1 = listen_local(&port1);
    int listener2 = listen_local(&port2);
    RIG *rig1 = rig_with_address("127.0.0.1:%d", port1);
    RIG *rig2 = rig_with_address("127.0.0.1:%d", port2);
    struct rig_position pos1, pos2;

    TEST_ASSERT(rig_open(rig1) == RIG_OK);
    TEST_ASSERT(rig_open(rig2) == RIG_OK);
    peer1 = accept_feed(listener1);
    peer2 = accept_feed(listener2);
    send_text(peer1, RMC_S "\r\n");
    send_text(peer2, RMC_W "\r\n");
    TEST_CHECK(wait_fix(rig1, &pos1, WAIT_MS));
    TEST_CHECK(wait_fix(rig2, &pos2, WAIT_MS));
    TEST_CHECK(IS_NEAR(pos1.latitude, LAT_S));
    TEST_CHECK(IS_NEAR(pos2.latitude, LAT_W));
    TEST_CHECK(rig_close(rig1) == RIG_OK);
    TEST_CHECK(rig_close(rig2) == RIG_OK);
    TEST_CHECK(rig_cleanup(rig1) == RIG_OK);
    TEST_CHECK(rig_cleanup(rig2) == RIG_OK);
    close(peer1);
    close(peer2);
    close(listener1);
    close(listener2);
}


/* Two threads that open and close serial ports at the same time. The library
 * keeps the settings of all open ports in one list; ThreadSanitizer reports it
 * when that is not guarded, a normal build only crashes now and then. */
void test_serial_ports_in_two_threads(void)
{
    enum { CYCLES = 150 };
    char slave[2][128];
    int master[2];
    RIG *rig[2];
    struct gps_feed *feed[2];
    int descriptors;

    for (int i = 0; i < 2; i++)
    {
        master[i] = open_pty(slave[i], sizeof(slave[i]));
        rig[i] = new_rig();
        set_pty_conf(rig[i], slave[i]);
    }

    descriptors = count_descriptors();

    for (int cycle = 0; cycle < CYCLES; cycle++)
    {
        feed[0] = start_feed(rig[0]);
        feed[1] = start_feed(rig[1]);
        hl_usleep(20 * 1000);   /* they are opening: it takes 50 ms */
        gps_feed_stop(feed[0]);
        gps_feed_stop(feed[1]);
    }

    TEST_CHECK_(count_descriptors() == descriptors, "%d descriptors, %d before",
                count_descriptors(), descriptors);

    /* and both ports can still be opened */
    for (int i = 0; i < 2; i++)
    {
        feed[i] = start_feed(rig[i]);
        wait_opens(feed[i], 1);
        gps_feed_stop(feed[i]);
        TEST_CHECK(rig_cleanup(rig[i]) == RIG_OK);
        close(master[i]);
    }
}


void test_second_start_and_stop_do_nothing(void)
{
    int port, peer;
    int listener = listen_local(&port);
    RIG *rig = rig_with_address("127.0.0.1:%d", port);

    gps_service_stop(rig);
    TEST_CHECK(gps_service_start(rig) == RIG_OK);
    peer = accept_feed(listener);
    TEST_CHECK(gps_service_start(rig) == RIG_OK);
    TEST_CHECK_(!readable_within(listener, 500), "there is no second feed");
    gps_service_stop(rig);
    gps_service_stop(rig);
    TEST_CHECK(rig_cleanup(rig) == RIG_OK);
    close(peer);
    close(listener);
}


/* rigctl sets skip_init to send the radio nothing at the start. The GPS is not
 * the radio. */
void test_feed_runs_with_skip_init(void)
{
    int port, peer;
    int listener = listen_local(&port);
    RIG *rig = rig_with_address("127.0.0.1:%d", port);
    struct rig_position pos;

    skip_init = 1;
    TEST_ASSERT(rig_open(rig) == RIG_OK);
    skip_init = 0;
    peer = accept_feed(listener);
    send_text(peer, RMC_W "\r\n");
    TEST_CHECK(wait_fix(rig, &pos, WAIT_MS));
    close_in_time(rig);
    TEST_CHECK(rig_cleanup(rig) == RIG_OK);
    close(peer);
    close(listener);
}


/* The running feed belongs to the old pathname: nothing it still sends counts
 * for the new one. */
void test_new_pathname_shuts_out_the_running_feed(void)
{
    int port, peer;
    int listener = listen_local(&port);
    RIG *rig = rig_with_address("127.0.0.1:%d", port);
    struct rig_position pos;

    TEST_ASSERT(rig_open(rig) == RIG_OK);
    peer = accept_feed(listener);
    send_text(peer, RMC_W "\r\n");
    TEST_ASSERT(wait_fix(rig, &pos, WAIT_MS));

    set_conf(rig, "gps_pathname", "/nonexistent/gps");
    send_text(peer, RMC_W "\r\n");
    TEST_CHECK(!wait_fix(rig, &pos, 600));
    TEST_CHECK(pos.valid == 0);
    TEST_CHECK(rig_close(rig) == RIG_OK);
    TEST_CHECK(rig_cleanup(rig) == RIG_OK);
    close(peer);
    close(listener);
}


TEST_LIST =
{
    { "serial_nmea", test_serial_nmea },
    { "tcp_nmea", test_tcp_nmea },
    { "gpsd", test_gpsd },
    { "address_forms", test_address_forms },
    { "gpsd_long_lines", test_gpsd_long_lines },
    { "broken_feed_does_not_stop_the_rig", test_broken_feed_does_not_stop_the_rig },
    { "garbage_between_sentences", test_garbage_between_sentences },
    { "sentence_behind_other_data", test_sentence_behind_other_data },
    { "peer_closes_and_returns", test_peer_closes_and_returns },
    { "close_while_blocked", test_close_while_blocked },
    { "source_rig_starts_no_feed", test_source_rig_starts_no_feed },
    { "lines_not_set_is_a_failed_open", test_lines_not_set_is_a_failed_open },
    { "reconnect_waits_and_leaks_nothing", test_reconnect_waits_and_leaks_nothing },
    { "two_rigs", test_two_rigs },
    { "serial_ports_in_two_threads", test_serial_ports_in_two_threads },
    { "second_start_and_stop_do_nothing", test_second_start_and_stop_do_nothing },
    { "feed_runs_with_skip_init", test_feed_runs_with_skip_init },
    { "new_pathname_shuts_out_the_running_feed", test_new_pathname_shuts_out_the_running_feed },
    { NULL, NULL }
};

#else /* _WIN32 */

void test_nothing_on_windows(void)
{
    TEST_CHECK(1);      /* no pseudo-terminals here */
}


TEST_LIST =
{
    { "nothing_on_windows", test_nothing_on_windows },
    { NULL, NULL }
};

#endif
