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

/* Before the system headers: with glibc it makes them declare the functions
 * for pseudo-terminals */
#ifdef HAVE_CONFIG_H
#  include "hamlib/config.h"
#endif

#ifndef _WIN32
static void remove_link(void);
/* After every test, also one that a failed assertion ends. */
#define TEST_FINI remove_link();
#endif

#include "acutest.h"
#include "test_debug.h"

#ifndef _WIN32

#include <arpa/inet.h>
#include <errno.h>
#include <fcntl.h>
#include <math.h>
#include <netinet/in.h>
#include <pthread.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/select.h>
#include <sys/socket.h>
#include <termios.h>
#include <unistd.h>

#include "gps.h"
#include "gps_feed.h"
#include "gps_gpsd.h"
#include "misc.h"
#include "rig_internal.h"

#define RMC_S "$GNRMC,130641.00,A,3352.128,S,15112.558,E,0.05,,010127,,,A*40"
#define RMC_W "$GPRMC,130641.00,A,4124.400,N,08139.259,W,0.00,,010127,,,A*5C"
#define RMC_V "$GPRMC,130642.00,V,,,,,,,010127,,,N*7A"
#define GGA "$GPGGA,123519,4807.038,N,01131.000,E,1,08,0.9,545.4,M,46.9,M,,*47"
#define TPV3 "{\"class\":\"TPV\",\"device\":\"/dev/ttyGPS0\",\"mode\":3,\"time\":\"2027-01-01T13:06:41.000Z\"," \
             "\"lat\":41.406667,\"lon\":-81.654317,\"altMSL\":312.0,\"alt\":278.1,\"speed\":0.051,\"track\":84.4}"
#define SKY_U "{\"class\":\"SKY\",\"hdop\":1.1,\"uSat\":9,\"nSat\":14}"
#define GPSD_VERSION "{\"class\":\"VERSION\",\"release\":\"3.25\",\"proto_major\":3,\"proto_minor\":15}"

#define LAT_W 41.406667
#define LON_W -81.654317
#define LAT_S -33.8688

/* A ceiling for slow machines, not the design: the first reconnect comes after
 * 1 s and the stale mark after gps_stale_ms. */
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


/* A symbolic link in a directory of its own, in $TMPDIR or /tmp. */
static char link_dir[256];
static char link_path[300];


static void make_link(const char *target)
{
    const char *tmp = getenv("TMPDIR");
    char dir[sizeof(link_dir)];

    snprintf(dir, sizeof(dir), "%s/hamlib-gps-XXXXXX",
             tmp != NULL && tmp[0] != '\0' ? tmp : "/tmp");
    TEST_ASSERT_(mkdtemp(dir) != NULL, "%s: %s", dir, strerror(errno));
    strcpy(link_dir, dir);
    snprintf(link_path, sizeof(link_path), "%s/gps", dir);
    TEST_ASSERT(symlink(target, link_path) == 0);
}


static void remove_link(void)
{
    if (link_dir[0] != '\0')
    {
        unlink(link_path);
        rmdir(link_dir);
        link_dir[0] = '\0';
    }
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


/* For a device nobody may have open yet: what does not fit is not sent. */
static void send_if_room(int fd, const char *text)
{
    TEST_ASSERT(write(fd, text, strlen(text)) >= 0 || errno == EAGAIN);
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


static void check_parse(const char *pathname, enum gps_feed_kind kind,
                        const char *host, const char *port)
{
    struct gps_feed_address address;

    TEST_CASE(pathname);
    gps_feed_parse_pathname(pathname, &address);
    TEST_CHECK_(address.kind == kind, "kind %d", (int) address.kind);
    TEST_CHECK_(strcmp(address.host, host) == 0, "host '%s'", address.host);
    TEST_CHECK_(strcmp(address.port, port) == 0, "port '%s'", address.port);
}


void test_parse_pathname(void)
{
    check_parse("gpsd://", GPS_FEED_GPSD, "localhost", "2947");
    check_parse("gpsd://pi", GPS_FEED_GPSD, "pi", "2947");
    check_parse("gpsd://pi:7", GPS_FEED_GPSD, "pi", "7");
    check_parse("gpsd://:7", GPS_FEED_GPSD, "localhost", "7");
    check_parse("gpsd://::1", GPS_FEED_GPSD, "::1", "2947");
    check_parse("gpsd://[::1]", GPS_FEED_GPSD, "::1", "2947");
    check_parse("gpsd://[::1]:2947", GPS_FEED_GPSD, "::1", "2947");
    check_parse("gpsd://pi:x", GPS_FEED_GPSD, "pi", "");
    check_parse("gpsd://pi:", GPS_FEED_GPSD, "pi", "");
    check_parse("gpsd://pi:65536", GPS_FEED_GPSD, "pi", "");
    check_parse("gpsd://[::1]7", GPS_FEED_GPSD, "::1", "");

    /* one slash at the end, as in a URL */
    check_parse("gpsd://pi/", GPS_FEED_GPSD, "pi", "2947");
    check_parse("gpsd://pi:7/", GPS_FEED_GPSD, "pi", "7");
    check_parse("gpsd://[::1]:7/", GPS_FEED_GPSD, "::1", "7");
    check_parse("gpsd:///", GPS_FEED_GPSD, "localhost", "2947");
    check_parse("gpsd://pi//", GPS_FEED_GPSD, "pi/", "2947");
    check_parse("pi:10110/", GPS_FEED_SERIAL, "", "");

    check_parse("127.0.0.1:10110", GPS_FEED_TCP, "127.0.0.1", "10110");
    check_parse("[::1]:10110", GPS_FEED_TCP, "::1", "10110");
    check_parse(":10110", GPS_FEED_TCP, "localhost", "10110");
    check_parse("pi:0", GPS_FEED_TCP, "pi", "");
    check_parse("pi:99999999999999999999", GPS_FEED_TCP, "pi", "");

    check_parse("::1", GPS_FEED_SERIAL, "", "");
    check_parse("::1:10110", GPS_FEED_SERIAL, "", "");
    check_parse("[::1]", GPS_FEED_SERIAL, "", "");
    check_parse("[::1:10110", GPS_FEED_SERIAL, "", "");
    check_parse("pi", GPS_FEED_SERIAL, "", "");
    check_parse("COM3", GPS_FEED_SERIAL, "", "");
    check_parse("\\\\.\\COM3", GPS_FEED_SERIAL, "", "");
    check_parse("/dev/serial/by-path/usb-0:1", GPS_FEED_SERIAL, "", "");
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


/* Sends text to the feed: the one sentence in it has to come through. */
static void check_resync(const struct gps_feed *feed, int peer,
                         const char *what, const char *text, size_t len,
                         unsigned lines_bad)
{
    struct gps_feed_stats before = stats_of(feed);

    TEST_CASE(what);
    send_bytes(peer, text, len);

    for (int ms = 0; ms < WAIT_MS
            && stats_of(feed).lines_good == before.lines_good; ms += 10)
    {
        hl_usleep(10 * 1000);
    }

    TEST_CHECK(stats_of(feed).lines_good == before.lines_good + 1);
    TEST_CHECK_(stats_of(feed).lines_bad == before.lines_bad + lines_bad,
                "%u bad lines", stats_of(feed).lines_bad - before.lines_bad);
}


void test_sentence_behind_other_data(void)
{
    static const char sentence[] = RMC_W "\r\n";
    static const char glued[] = "FA00014074000;" RMC_W "\r\n";
    static const char cut_off[] = "$GPRMC,1306" RMC_W "\r\n";
    static const char with_nul[] = "\0\0" RMC_W "\r\n";
    char junk[4096 + sizeof(sentence)];
    int port, peer;
    int listener = listen_local(&port);
    RIG *rig = rig_with_address("127.0.0.1:%d", port);
    struct gps_feed *feed = start_feed(rig);
    struct rig_position pos;

    peer = accept_feed(listener);
    check_resync(feed, peer, "CAT answer", glued, sizeof(glued) - 1, 0);
    check_resync(feed, peer, "sentence cut off", cut_off, sizeof(cut_off) - 1, 1);
    check_resync(feed, peer, "zero bytes", with_nul, sizeof(with_nul) - 1, 0);

    /* the sentence itself crosses the length limit */
    memset(junk, 0xff, sizeof(junk));
    memcpy(junk + 220, sentence, sizeof(sentence));
    check_resync(feed, peer, "220 bytes", junk, 220 + sizeof(sentence) - 1, 0);

    memset(junk, 0xff, sizeof(junk));
    memcpy(junk + 4096, sentence, sizeof(sentence));
    check_resync(feed, peer, "4096 bytes", junk, sizeof(junk) - 1, 1);

    TEST_CHECK(wait_fix(rig, &pos, WAIT_MS));
    TEST_CHECK(IS_NEAR(pos.latitude, LAT_W));
    gps_feed_stop(feed);
    TEST_CHECK(rig_cleanup(rig) == RIG_OK);
    close(peer);
    close(listener);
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

        if (has_lines ? stats.opens > 0 : stats.open_failures > 0)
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
        TEST_CHECK(stats.open_failures > 0);
        TEST_CHECK(stats.opens == 0);
    }

    gps_feed_stop(feed);
    TEST_CHECK_(count_descriptors() == descriptors, "%d descriptors, %d before",
                count_descriptors(), descriptors);
    TEST_CHECK(rig_cleanup(rig) == RIG_OK);
    close(master);
}


struct message_counts
{
    int warnings;               /* and worse */
    int verbose;                /* "cannot open the GPS" */
    int silences;               /* "nothing from the GPS" */
};


/* Counts what the feed logs. Called under the library's debug lock. */
static int count_messages(enum rig_debug_level_e level, rig_ptr_t arg,
                          const char *fmt, va_list ap)
{
    struct message_counts *counts = arg;
    char text[512];

    vsnprintf(text, sizeof(text), fmt, ap);

    if (level <= RIG_DEBUG_WARN)
    {
        counts->warnings++;
    }
    else if (strstr(text, "cannot open the GPS") != NULL)
    {
        counts->verbose++;
    }
    else if (strstr(text, "nothing from the GPS") != NULL)
    {
        counts->silences++;
    }

    return RIG_OK;
}


/* A GPS that stays away is worth one warning, with the reason. */
void test_missing_device_warns_once(void)
{
    struct message_counts counts = { 0, 0, 0 };
    enum rig_debug_level_e level;
    RIG *rig = new_rig();
    struct gps_feed *feed;

    set_conf(rig, "gps_pathname", "/nonexistent/gps");
    rig_get_debug(&level);
    rig_set_debug_callback(count_messages, &counts);
    rig_set_debug(RIG_DEBUG_VERBOSE);
    feed = start_feed(rig);

    for (int ms = 0; ms < WAIT_MS && stats_of(feed).open_failures < 2; ms += 20)
    {
        hl_usleep(20 * 1000);
    }

    TEST_CHECK(stats_of(feed).open_failures == 2);
    gps_feed_stop(feed);
    rig_set_debug(level);
    rig_set_debug_callback(NULL, NULL);
    TEST_CHECK_(counts.warnings == 1, "%d warnings", counts.warnings);
    TEST_CHECK_(counts.verbose == 1, "%d verbose messages", counts.verbose);
    TEST_CHECK(rig_cleanup(rig) == RIG_OK);
}


/* A peer that says nothing for too long is connected to again, which is nothing
 * to warn about. Without a good line the pauses grow, and no connection leaves
 * a descriptor behind. */
void test_reconnect_waits_and_leaks_nothing(void)
{
    struct message_counts counts = { 0, 0, 0 };
    enum rig_debug_level_e level;
    int port, peer;
    int listener = listen_local(&port);
    RIG *rig = rig_with_address("gpsd://127.0.0.1:%d", port);
    int descriptors = count_descriptors();
    struct gps_feed *feed;
    int64_t start;
    int64_t ms;

    rig_get_debug(&level);
    rig_set_debug_callback(count_messages, &counts);
    rig_set_debug(RIG_DEBUG_VERBOSE);
    feed = start_feed(rig);
    gps_feed_set_silence_ms(feed, 100);
    start = rig_monotonic_ms();
    peer = accept_feed(listener);       /* open and silent */
    close(accept_feed(listener));
    close(accept_feed(listener));
    ms = rig_monotonic_ms() - start;
    TEST_CHECK_(ms >= 2800, "two pauses of 1 s and 2 s took %d ms", (int) ms);

    gps_feed_stop(feed);
    rig_set_debug(level);
    rig_set_debug_callback(NULL, NULL);
    close(peer);
    TEST_CHECK_(counts.silences >= 1, "%d silences", counts.silences);
    /* for the connections that were closed, not for the silent one */
    TEST_CHECK_(counts.warnings <= 2, "%d warnings", counts.warnings);
    TEST_CHECK_(count_descriptors() == descriptors, "%d descriptors, %d before",
                count_descriptors(), descriptors);
    TEST_CHECK(rig_cleanup(rig) == RIG_OK);
    close(listener);
}


struct resetting_peer
{
    int listener;
    int stop;                   /* atomic */
};


/* Accepts every connection and resets it at once. */
static void *reset_connections(void *arg)
{
    struct resetting_peer *peer = arg;
    struct linger reset = { 1, 0 };

    while (!__atomic_load_n(&peer->stop, __ATOMIC_ACQUIRE))
    {
        if (readable_within(peer->listener, 50))
        {
            int fd = accept(peer->listener, NULL, NULL);

            if (fd >= 0)
            {
                setsockopt(fd, SOL_SOCKET, SO_LINGER, &reset, sizeof(reset));
                close(fd);
            }
        }
    }

    return NULL;
}


/* A program that has not touched SIGPIPE survives a peer that is gone before
 * the feed has sent it the request. */
void test_peer_resets_at_once(void)
{
    enum { ROUNDS = 400, MAX_MS = 2000 };
    int port;
    int listener = listen_local(&port);
    RIG *rig = rig_with_address("gpsd://127.0.0.1:%d", port);
    struct resetting_peer peer = { listener, 0 };
    enum rig_debug_level_e level;
    pthread_t thread;
    int64_t end;
    int rounds = 0;

    TEST_ASSERT(pthread_create(&thread, NULL, reset_connections, &peer) == 0);
    signal(SIGPIPE, SIG_DFL);
    rig_get_debug(&level);
    rig_set_debug(RIG_DEBUG_ERR);       /* hundreds of lost connections */
    end = rig_monotonic_ms() + MAX_MS;

    while (rounds < ROUNDS && rig_monotonic_ms() < end)
    {
        struct gps_feed *feed = start_feed(rig);

        while (stats_of(feed).opens + stats_of(feed).open_failures == 0
                && rig_monotonic_ms() < end + WAIT_MS)
        {
            hl_usleep(1000);
        }

        TEST_CHECK(stats_of(feed).opens + stats_of(feed).open_failures > 0);
        gps_feed_stop(feed);
        rounds++;
    }

    TEST_CHECK(rounds > 0);
    __atomic_store_n(&peer.stop, 1, __ATOMIC_RELEASE);
    pthread_join(thread, NULL);
    rig_set_debug(level);
    TEST_CHECK(rig_cleanup(rig) == RIG_OK);
    close(listener);
}


/* The GPS may not be read from a port that the radio is controlled or keyed
 * through, whatever name it is given: opening it raises RTS and DTR, and the
 * feed would take the radio's answers. */
static void check_radio_port_refused(const char *option, const char *port,
                                     const char *gps, int master,
                                     const char *slave)
{
    struct message_counts counts = { 0, 0, 0 };
    enum rig_debug_level_e level;
    struct rig_position pos;
    RIG *rig = new_rig();
    int fd = open(slave, O_RDONLY | O_NOCTTY | O_NONBLOCK);

    TEST_CASE_("%s, %s", option, strcmp(port, gps) == 0 ? "same name"
               : "symbolic link");
    TEST_ASSERT(fd >= 0);
    tcflush(fd, TCIFLUSH);              /* what the case before this left */
    set_conf(rig, option, port);        /* the dummy rig opens no port */
    set_pty_conf(rig, gps);

    rig_get_debug(&level);
    rig_set_debug_callback(count_messages, &counts);
    rig_set_debug(RIG_DEBUG_WARN);
    TEST_CHECK(rig_open(rig) == RIG_OK);
    send_if_room(master, RMC_W "\r\n");
    hl_usleep(400 * 1000);

    TEST_CHECK(rig_get_position(rig, &pos) == RIG_OK);
    TEST_CHECK(pos.fix == RIG_POSITION_FIX_NONE);
    TEST_CHECK(pos.valid == 0);
    /* nobody has read the sentence */
    TEST_CHECK(readable_within(fd, WAIT_MS));
    TEST_CHECK(rig_close(rig) == RIG_OK);
    rig_set_debug(level);
    rig_set_debug_callback(NULL, NULL);
    TEST_CHECK_(counts.warnings == 1, "%d warnings", counts.warnings);

    TEST_CHECK(rig_cleanup(rig) == RIG_OK);
    close(fd);
}


void test_radio_port_is_refused(void)
{
    static const char *const options[] =
    {
        "rig_pathname", "ptt_pathname", "dcd_pathname"
    };
    char slave[128];
    int master = open_pty(slave, sizeof(slave));

    make_link(slave);

    for (size_t i = 0; i < sizeof(options) / sizeof(options[0]); i++)
    {
        check_radio_port_refused(options[i], slave, slave, master, slave);
        check_radio_port_refused(options[i], slave, link_path, master, slave);
    }

    close(master);
}


/* A GPS mouse is unplugged and comes back, here as another device behind the
 * same name. */
void test_serial_device_goes_and_returns(void)
{
    char slave[2][128];
    int descriptors = count_descriptors();
    int master[2];
    RIG *rig = new_rig();
    struct rig_position pos;

    master[0] = open_pty(slave[0], sizeof(slave[0]));
    master[1] = open_pty(slave[1], sizeof(slave[1]));
    make_link(slave[0]);

    set_pty_conf(rig, link_path);
    TEST_ASSERT(rig_open(rig) == RIG_OK);
    TEST_CHECK(send_until_fix(rig, master[0], RMC_S "\r\n", &pos));
    TEST_CHECK(IS_NEAR(pos.latitude, LAT_S));

    close(master[0]);
    TEST_CHECK(unlink(link_path) == 0);
    TEST_CHECK(symlink(slave[1], link_path) == 0);

    for (int ms = 0; ms < WAIT_MS && !IS_NEAR(pos.latitude, LAT_W); ms += 100)
    {
        send_if_room(master[1], RMC_W "\r\n");
        hl_usleep(100 * 1000);
        TEST_ASSERT(rig_get_position(rig, &pos) == RIG_OK);
    }

    TEST_CHECK(IS_NEAR(pos.latitude, LAT_W));
    TEST_CHECK(!(pos.flags & RIG_POSITION_FLAG_STALE));

    TEST_CHECK(rig_close(rig) == RIG_OK);
    TEST_CHECK(rig_cleanup(rig) == RIG_OK);
    close(master[1]);
    TEST_CHECK_(count_descriptors() == descriptors, "%d descriptors, %d before",
                count_descriptors(), descriptors);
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
 * when that is not guarded, a normal build only crashes now and then.
 *
 * Each round has pseudo-terminals of its own: a port is opened for exclusive
 * use, and on Linux one whose master stays open keeps that after the close. */
void test_serial_ports_in_two_threads(void)
{
    enum { CYCLES = 10 };
    char slave[128];
    int master[2];
    RIG *rig[2];
    struct gps_feed *feed[2];
    int descriptors;

    rig[0] = new_rig();
    rig[1] = new_rig();
    descriptors = count_descriptors();

    /* in the last round both ports are seen to open */
    for (int cycle = 0; cycle <= CYCLES; cycle++)
    {
        for (int i = 0; i < 2; i++)
        {
            master[i] = open_pty(slave, sizeof(slave));
            set_pty_conf(rig[i], slave);
        }

        feed[0] = start_feed(rig[0]);
        feed[1] = start_feed(rig[1]);

        if (cycle < CYCLES)
        {
            hl_usleep(20 * 1000);       /* they are opening: it takes 50 ms */
        }
        else
        {
            wait_opens(feed[0], 1);
            wait_opens(feed[1], 1);
        }

        gps_feed_stop(feed[0]);
        gps_feed_stop(feed[1]);
        close(master[0]);
        close(master[1]);
    }

    TEST_CHECK_(count_descriptors() == descriptors, "%d descriptors, %d before",
                count_descriptors(), descriptors);
    TEST_CHECK(rig_cleanup(rig[0]) == RIG_OK);
    TEST_CHECK(rig_cleanup(rig[1]) == RIG_OK);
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
    TEST_CHECK_(!readable_within(listener, 200), "there is no second feed");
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
    TEST_CHECK(!wait_fix(rig, &pos, 300));
    TEST_CHECK(pos.valid == 0);
    TEST_CHECK(rig_close(rig) == RIG_OK);
    TEST_CHECK(rig_cleanup(rig) == RIG_OK);
    close(peer);
    close(listener);
}


/* 1 as soon as rig_get_time() answers from source with flag set, 0 after ms. */
static int wait_time(RIG *rig, struct rig_time *t, int source, int flag, int ms)
{
    int64_t end = rig_monotonic_ms() + ms;

    do
    {
        TEST_ASSERT(rig_get_time(rig, t) == RIG_OK);

        if (t->source == source && (t->flags & flag))
        {
            return 1;
        }

        hl_usleep(20 * 1000);
    }
    while (rig_monotonic_ms() < end);

    return 0;
}


/* The time of RMC_W and TPV3, 13:06:41, and up to WAIT_MS more */
static void check_gps_time(const struct rig_time *t)
{
    TEST_CHECK(t->source == RIG_STREAM_TIME_SRC_GPS);
    TEST_CHECK(t->flags & RIG_STREAM_TIME_FLAG_LOCKED);
    TEST_CHECK_(t->seconds >= 1798808801 && t->seconds <= 1798808809,
                "seconds %lld", (long long) t->seconds);
    TEST_CHECK(t->uncertainty_ms >= 500);
}


void test_time_from_serial_nmea(void)
{
    char slave[128];
    int master = open_pty(slave, sizeof(slave));
    RIG *rig = new_rig();
    struct rig_time t = { 0 };
    int found = 0;

    set_pty_conf(rig, slave);
    TEST_ASSERT(rig_open(rig) == RIG_OK);

    for (int ms = 0; ms < WAIT_MS && !found; ms += 200)
    {
        send_text(master, RMC_W "\r\n");
        found = wait_time(rig, &t, RIG_STREAM_TIME_SRC_GPS,
                          RIG_STREAM_TIME_FLAG_LOCKED, 200);
    }

    TEST_ASSERT(found);
    check_gps_time(&t);
    TEST_CHECK(rig_close(rig) == RIG_OK);
    TEST_CHECK(rig_cleanup(rig) == RIG_OK);
    close(master);
}


void test_time_from_gpsd(void)
{
    int port, peer;
    int listener = listen_local(&port);
    RIG *rig = rig_with_address("gpsd://127.0.0.1:%d", port);
    struct rig_time t;

    TEST_ASSERT(rig_open(rig) == RIG_OK);
    peer = accept_feed(listener);
    send_text(peer, GPSD_VERSION "\n" TPV3 "\n");
    TEST_ASSERT(wait_time(rig, &t, RIG_STREAM_TIME_SRC_GPS,
                          RIG_STREAM_TIME_FLAG_LOCKED, WAIT_MS));
    check_gps_time(&t);
    TEST_CHECK(rig_close(rig) == RIG_OK);
    TEST_CHECK(rig_cleanup(rig) == RIG_OK);
    close(peer);
    close(listener);
}


/* A receiver without a fix may tell the time of its own clock. */
void test_time_not_without_fix(void)
{
    int port, peer;
    int listener = listen_local(&port);
    RIG *rig = rig_with_address("127.0.0.1:%d", port);
    struct rig_position pos;
    struct rig_time t;

    TEST_ASSERT(rig_open(rig) == RIG_OK);
    peer = accept_feed(listener);

    for (int i = 0; i < 10; i++)
    {
        send_text(peer, RMC_V "\r\n");
        hl_usleep(50 * 1000);
    }

    TEST_ASSERT(rig_get_position(rig, &pos) == RIG_OK);

    for (int ms = 0; ms < WAIT_MS && !(pos.valid & RIG_POSITION_VALID_FIX_TIME);
            ms += 20)
    {
        hl_usleep(20 * 1000);
        TEST_ASSERT(rig_get_position(rig, &pos) == RIG_OK);
    }

    TEST_CHECK(pos.valid & RIG_POSITION_VALID_FIX_TIME);
    TEST_CHECK(pos.fix == RIG_POSITION_FIX_NONE);
    TEST_ASSERT(rig_get_time(rig, &t) == RIG_OK);
    TEST_CHECK(t.source == RIG_STREAM_TIME_SRC_HOST);
    TEST_CHECK(t.valid == 0);
    TEST_CHECK(rig_close(rig) == RIG_OK);
    TEST_CHECK(rig_cleanup(rig) == RIG_OK);
    close(peer);
    close(listener);
}


void test_time_holdover_when_feed_stops(void)
{
    int port, peer;
    int listener = listen_local(&port);
    RIG *rig = rig_with_address("127.0.0.1:%d", port);
    struct rig_time t;
    int found = 0;

    set_conf(rig, "gps_holdover_ms", "1000");
    TEST_ASSERT(rig_open(rig) == RIG_OK);
    peer = accept_feed(listener);

    /* again and again: on a busy machine one mark may be 1 s old when read */
    for (int ms = 0; ms < WAIT_MS && !found; ms += 200)
    {
        send_text(peer, RMC_W "\r\n");
        found = wait_time(rig, &t, RIG_STREAM_TIME_SRC_GPS,
                          RIG_STREAM_TIME_FLAG_LOCKED, 200);
    }

    TEST_ASSERT(found);
    close(peer);
    TEST_ASSERT(wait_time(rig, &t, RIG_STREAM_TIME_SRC_GPS,
                          RIG_STREAM_TIME_FLAG_HOLDOVER, WAIT_MS));
    TEST_CHECK(!(t.flags & RIG_STREAM_TIME_FLAG_LOCKED));
    TEST_CHECK(rig_close(rig) == RIG_OK);
    TEST_CHECK(rig_cleanup(rig) == RIG_OK);
    close(listener);
}


TEST_LIST =
{
    { "serial_nmea", test_serial_nmea },
    { "tcp_nmea", test_tcp_nmea },
    { "gpsd", test_gpsd },
    { "parse_pathname", test_parse_pathname },
    { "address_forms", test_address_forms },
    { "gpsd_long_lines", test_gpsd_long_lines },
    { "broken_feed_does_not_stop_the_rig", test_broken_feed_does_not_stop_the_rig },
    { "garbage_between_sentences", test_garbage_between_sentences },
    { "sentence_behind_other_data", test_sentence_behind_other_data },
    { "peer_closes_and_returns", test_peer_closes_and_returns },
    { "close_while_blocked", test_close_while_blocked },
    { "source_rig_starts_no_feed", test_source_rig_starts_no_feed },
    { "lines_not_set_is_a_failed_open", test_lines_not_set_is_a_failed_open },
    { "missing_device_warns_once", test_missing_device_warns_once },
    { "reconnect_waits_and_leaks_nothing", test_reconnect_waits_and_leaks_nothing },
    { "peer_resets_at_once", test_peer_resets_at_once },
    { "serial_device_goes_and_returns", test_serial_device_goes_and_returns },
    { "radio_port_is_refused", test_radio_port_is_refused },
    { "two_rigs", test_two_rigs },
    { "serial_ports_in_two_threads", test_serial_ports_in_two_threads },
    { "second_start_and_stop_do_nothing", test_second_start_and_stop_do_nothing },
    { "feed_runs_with_skip_init", test_feed_runs_with_skip_init },
    { "new_pathname_shuts_out_the_running_feed", test_new_pathname_shuts_out_the_running_feed },
    { "time_from_serial_nmea", test_time_from_serial_nmea },
    { "time_from_gpsd", test_time_from_gpsd },
    { "time_not_without_fix", test_time_not_without_fix },
    { "time_holdover_when_feed_stops", test_time_holdover_when_feed_stops },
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
