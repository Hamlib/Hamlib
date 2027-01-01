/*
 *  Hamlib NET rigctl GPS position and time tests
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

/* Tests of rig_get_position() and rig_get_time() through NET rigctl. The */
/* servers are a rigctld child with the dummy rig and a stand-in in this */
/* program, both on 127.0.0.1; no device is opened. */

#ifndef _WIN32
static void stop_server(void);
/* After every test, also one that a failed assertion ends. */
#define TEST_FINI stop_server();
#endif

#include "acutest.h"
#include "test_debug.h"

#ifndef _WIN32

#include <arpa/inet.h>
#include <fcntl.h>
#include <locale.h>
#include <math.h>
#include <netinet/in.h>
#include <pthread.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/select.h>
#include <sys/socket.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#include "../rigs/dummy/netrigctl_gps.h"
#include "gps.h"
#include "misc.h"
#include "rig_internal.h"
#include "rigctld_loopback.h"

#define RMC_W "$GPRMC,130641.00,A,4124.400,N,08139.259,W,0.00,,010127,,,A*5C\r\n"
#define GGA_W "$GPGGA,130641.00,4124.400,N,08139.259,W,1,08,0.9,312.0,M,-34.0,M,,*5E\r\n"
#define RMC_V "$GPRMC,130642.00,V,,,,,,,010127,,,N*7A\r\n"

/* 2027-01-01T13:06:41Z */
#define FIX_SECONDS 1798808801

/* A ceiling for slow machines, not the design */
#define WAIT_MS 8000

#define IS_NEAR(a, b) (fabs((a) - (b)) <= 1e-6)


/* A TCP listener on 127.0.0.1 with a port the kernel chose. */
static int listen_local(int *port)
{
    struct sockaddr_in addr = { .sin_family = AF_INET };
    socklen_t len = sizeof(addr);
    int fd = socket(AF_INET, SOCK_STREAM, 0);

    addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    TEST_ASSERT(fd >= 0);
    TEST_ASSERT(fcntl(fd, F_SETFD, FD_CLOEXEC) == 0);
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


/* --- The rigctld child --------------------------------------------------- */

static pid_t server_pid = -1;


/* A test that has started the server calls this at its end, so that a crash of
 * the server counts. What comes after a test can only clean up. */
static void stop_server(void)
{
    int status = 0;

    if (server_pid > 0)
    {
        kill(server_pid, SIGTERM);
        TEST_CHECK(waitpid(server_pid, &status, 0) == server_pid);
        TEST_CHECK_(!WIFSIGNALED(status) || WTERMSIG(status) == SIGTERM,
                    "rigctld died from signal %d", WTERMSIG(status));
        server_pid = -1;
    }
}


/* A crash of this program must not leave the child behind either. */
static void stop_server_and_die(int sig)
{
    if (server_pid > 0)
    {
        kill(server_pid, SIGTERM);
    }

    signal(sig, SIG_DFL);
    raise(sig);
}


/* rigctld with the dummy rig on a free port of 127.0.0.1. set_conf may be
 * NULL. Returns the port. */
static int start_server(const char *set_conf)
{
    const char *path = find_rigctld();

    signal(SIGSEGV, stop_server_and_die);
    signal(SIGABRT, stop_server_and_die);
    signal(SIGTERM, stop_server_and_die);
    signal(SIGINT, stop_server_and_die);

    /* Another process may take the port before rigctld binds it */
    for (int attempt = 0; attempt < 3; attempt++)
    {
        int port = find_free_port();
        char port_str[16];

        TEST_ASSERT(port > 0);
        snprintf(port_str, sizeof(port_str), "%d", port);
        server_pid = fork();
        TEST_ASSERT(server_pid >= 0);

        if (server_pid == 0)
        {
            char *argv[10] = { (char *) "rigctld", (char *) "-m", (char *) "1",
                               (char *) "-T", (char *) "127.0.0.1",
                               (char *) "-t", port_str
                             };

            if (set_conf != NULL)
            {
                argv[7] = (char *) "--set-conf";
                argv[8] = (char *) set_conf;
            }

            if (getenv("RIG_TEST_DEBUG") == NULL
                    && (freopen("/dev/null", "w", stdout) == NULL
                        || freopen("/dev/null", "w", stderr) == NULL))
            {
                _exit(126);
            }

            execv(path, argv);
            _exit(127);
        }

        if (wait_for_rigctld(port, WAIT_MS) == 0
                && waitpid(server_pid, NULL, WNOHANG) == 0)
        {
            return port;
        }

        stop_server();
    }

    TEST_ASSERT_(0, "rigctld starts");
    return -1;
}


/* --- The client ---------------------------------------------------------- */

static void set_conf(RIG *rig, const char *name, const char *val)
{
    TEST_ASSERT_(rig_set_conf(rig, rig_token_lookup(rig, name), val) == RIG_OK,
                 "%s=%s", name, val);
}


static RIG *new_client(int port)
{
    char address[64];
    RIG *rig = rig_init(RIG_MODEL_NETRIGCTL);

    TEST_ASSERT(rig != NULL);
    snprintf(address, sizeof(address), "127.0.0.1:%d", port);
    set_conf(rig, "rig_pathname", address);
    return rig;
}


static RIG *open_client(int port)
{
    RIG *rig = new_client(port);
    int ret = rig_open(rig);

    TEST_ASSERT_(ret == RIG_OK, "rig_open: %s", rigerror2(ret));
    return rig;
}


static void close_client(RIG *rig)
{
    rig_close(rig);
    rig_cleanup(rig);
}


/* --- Through a real rigctld ---------------------------------------------- */

/* The server's feed: sends text until the client's position has a fix time. */
static void feed_until_time(RIG *rig, int feed, const char *text,
                            struct rig_position *pos)
{
    int64_t end = rig_monotonic_ms() + WAIT_MS;

    do
    {
        int ret;

        TEST_ASSERT(write(feed, text, strlen(text)) == (ssize_t) strlen(text));
        hl_usleep(100 * 1000);
        ret = rig_get_position(rig, pos);
        TEST_ASSERT_(ret == RIG_OK, "rig_get_position: %s", rigerror2(ret));
    }
    while (!(pos->valid & RIG_POSITION_VALID_FIX_TIME)
            && rig_monotonic_ms() < end);

    TEST_ASSERT_(pos->valid & RIG_POSITION_VALID_FIX_TIME,
                 "the feed's sentences arrive");
}


/* rigctld with a feed that this test serves; *feed gets the feed's socket. */
static RIG *client_of_fed_server(int *feed)
{
    int feed_port;
    int listener = listen_local(&feed_port);
    char conf[64];
    int port;

    signal(SIGPIPE, SIG_IGN);
    snprintf(conf, sizeof(conf), "gps_pathname=127.0.0.1:%d", feed_port);
    port = start_server(conf);
    TEST_ASSERT_(readable_within(listener, WAIT_MS), "the feed connects");
    *feed = accept(listener, NULL, NULL);
    TEST_ASSERT(*feed >= 0);
    close(listener);
    return open_client(port);
}


static void test_forwarded_fix(void)
{
    struct rig_position pos;
    int feed;
    RIG *rig = client_of_fed_server(&feed);
    int64_t end = rig_monotonic_ms() + WAIT_MS;

    /* the altitude, satellites and HDOP come with the second sentence */
    do
    {
        feed_until_time(rig, feed, RMC_W GGA_W, &pos);
    }
    while (!(pos.valid & RIG_POSITION_VALID_ALTITUDE)
            && rig_monotonic_ms() < end);

    TEST_CHECK(pos.valid == (RIG_POSITION_VALID_LATLON
                             | RIG_POSITION_VALID_ALTITUDE
                             | RIG_POSITION_VALID_SPEED
                             | RIG_POSITION_VALID_FIX_TIME
                             | RIG_POSITION_VALID_SATELLITES
                             | RIG_POSITION_VALID_HDOP));
    TEST_MSG("valid 0x%x", (unsigned) pos.valid);
    TEST_CHECK(IS_NEAR(pos.latitude, 41.406667));
    TEST_CHECK(IS_NEAR(pos.longitude, -81.654317));
    TEST_CHECK(IS_NEAR(pos.altitude, 312.0));
    TEST_CHECK(pos.speed == 0.0);
    TEST_CHECK(pos.satellites == 8);
    TEST_CHECK(pos.hdop == 0.9f);
    /* no GSA sentence: a fix of a kind the feed does not say */
    TEST_CHECK(pos.fix == RIG_POSITION_FIX_UNKNOWN);
    TEST_CHECK(pos.origin == RIG_POSITION_ORIGIN_EXTERNAL);
    TEST_CHECK(pos.flags == 0);
    TEST_CHECK(pos.fix_seconds == FIX_SECONDS);
    TEST_CHECK(pos.fix_millis == 0);
    TEST_CHECK(pos.age_ms < 5000);

    close_client(rig);
    stop_server();
    close(feed);
}


/* ask_again() is further down, with the stand-in server */
static int ask_again(RIG *rig, struct rig_position *pos);


/* The client's gps_stale_ms counts for a position that the server still takes
 * for a fresh one. */
static void test_client_finds_it_stale(void)
{
    struct rig_position pos;
    int feed;
    RIG *rig = client_of_fed_server(&feed);

    feed_until_time(rig, feed, RMC_W, &pos);
    TEST_CHECK(pos.flags == 0);

    set_conf(rig, "gps_stale_ms", "300");
    hl_usleep(600 * 1000);
    TEST_CHECK(ask_again(rig, &pos) == RIG_OK);
    TEST_CHECK_(pos.flags == RIG_POSITION_FLAG_STALE, "age %u",
                (unsigned) pos.age_ms);
    /* the server's own limit is 10 s */
    TEST_CHECK_(pos.age_ms >= 500 && pos.age_ms < 10000, "age %u",
                (unsigned) pos.age_ms);
    TEST_CHECK(pos.valid & RIG_POSITION_VALID_LATLON);
    TEST_CHECK(IS_NEAR(pos.latitude, 41.406667));

    close_client(rig);
    stop_server();
    close(feed);
}


static void test_forwarded_no_fix(void)
{
    struct rig_position pos;
    int feed;
    RIG *rig = client_of_fed_server(&feed);

    feed_until_time(rig, feed, RMC_V, &pos);
    TEST_CHECK(pos.fix == RIG_POSITION_FIX_NONE);
    TEST_CHECK(pos.valid == RIG_POSITION_VALID_FIX_TIME);
    TEST_MSG("valid 0x%x", (unsigned) pos.valid);
    TEST_CHECK(pos.fix_seconds == FIX_SECONDS + 1);
    TEST_CHECK(pos.origin == RIG_POSITION_ORIGIN_EXTERNAL);

    close_client(rig);
    stop_server();
    close(feed);
}


static void test_server_without_source(void)
{
    struct rig_position pos;
    freq_t freq = 0;
    RIG *rig = open_client(start_server(NULL));

    TEST_CHECK(rig_get_position(rig, &pos) == -RIG_ENAVAIL);
    TEST_CHECK(rig_get_freq(rig, RIG_VFO_CURR, &freq) == RIG_OK);

    close_client(rig);
    stop_server();
}


/* --- A stand-in server --------------------------------------------------- */

/* What \dump_state of a rigctld with the dummy rig answers, up to "done",
 * without has_get_position and has_get_time */
static const char *const dump_state[] =
{
    "1\n"
    "1\n"
    "0\n"
    "150000.000000 1500000000.000000 0x1ff -1 -1 0x17e00007 0x1f\n"
    "0 0 0 0 0 0 0\n"
    "150000.000000 1500000000.000000 0x1ff 5000 100000 0x17e00007 0x1f\n"
    "0 0 0 0 0 0 0\n"
    "0x1ff 1\n"
    "0x1ff 0\n"
    "0 0\n"
    "0xc 2400\n"
    "0xc 1800\n"
    "0xc 3000\n"
    "0xc 0\n"
    "0x2 500\n"
    "0x2 2400\n"
    "0x2 50\n"
    "0x2 0\n"
    "0x10 300\n"
    "0x10 2400\n"
    "0x10 50\n"
    "0x10 0\n"
    "0x1 8000\n"
    "0x1 2400\n"
    "0x1 10000\n"
    "0x20 15000\n"
    "0x20 8000\n"
    "0x40 230000\n"
    "0 0\n"
    "9990\n"
    "9990\n"
    "10000\n"
    "0\n"
    "10 \n"
    "10 20 30 \n"
    "0xffffffffffffffff\n"
    "0xffffffffffffffff\n"
    "0xfffffffff7ffffff\n"
    "0xfffeff7083ffffff\n"
    "0xffffffffffffffff\n"
    "0xffffffffffffffbf\n"
    "vfo_ops=0x7ffffff\n"
    "ptt_type=0x1\n"
    "targetable_vfo=0x10c3\n"
    "has_set_vfo=1\n"
    "has_get_vfo=1\n"
    "has_set_freq=1\n"
    "has_get_freq=1\n"
    "has_set_conf=1\n"
    "has_get_conf=1\n"
    "has_power2mW=1\n"
    "has_mW2power=1\n"
    "has_get_ant=1\n"
    "has_set_ant=1\n"
    "timeout=0\n"
    "rig_model=1\n"
    "rigctld_version=Hamlib 5.0.0~git from indeterminate source revision."
    " 64-bit\n"
    "agc_levels=0=OFF 1=SUPERFAST 2=FAST 5=MEDIUM 3=SLOW 6=AUTO 4=USER\n"
    "ctcss_list= 67.0 69.3 71.9 74.4 77.0 79.7 82.5 85.4 88.5 91.5 94.8 9"
    "7.4 100.0 103.5 107.2 110.9 114.8 118.8 123.0 127.3 131.8 136.5 141."
    "3 146.2 151.4 156.7 159.8 162.2 165.5 167.9 171.3 173.8 177.3 179.9 "
    "183.5 186.2 189.9 192.8 196.6 199.5 203.5 206.5 210.7 218.1 225.7 22"
    "9.1 233.6 241.8 250.3 254.1\n"
    "dcs_list= 17 23 25 26 31 32 36 43 47 50 51 53 54 65 71 72 73 74 114 "
    "115 116 122 125 131 132 134 143 145 152 155 156 162 165 172 174 205 "
    "212 223 225 226 243 244 245 246 251 252 255 261 263 265 266 271 274 "
    "306 311 315 325 331 332 343 346 351 356 364 365 371 411 412 413 423 "
    "431 432 445 446 452 454 455 462 464 465 466 503 506 516 523 526 532 "
    "546 565 606 612 624 627 631 632 654 662 664 703 712 723 731 732 734 "
    "743 754\n"
    "level_gran=0=0,0,0;1=0,0,0;2=0,0,0;3=0,0,0;4=0,1,0.00392157;5=0,0,0;"
    "6=0,0,0;7=0,0,0;8=0,0,0;9=0,0,0;10=0,0,0;11=0,0,10;12=0.05,1,0.00195"
    "695;13=0,0,0;14=0,0,0;15=0,0,0;16=0,0,0;17=0,0,0;18=0,0,0;19=0,0,0;2"
    "0=0,0,0;21=0,0,0;22=0,0,0;23=0,0,0;24=0,0,0;25=0,0,0;26=0,0,0;27=0,0"
    ",0;28=0,0,0;29=0,0,0;30=0,0,0;31=0,0,0;32=0,1,0.00392157;33=0,0,0;34"
    "=0,0,0;35=0,0,0;36=0,0,0;37=0,0,0;38=0,0,0;39=0,100,0.00392157;40=0,"
    "0,0;41=0,0,0;42=0,0,0;43=0,0,0;44=0,2,1;45=-30,10,0.5;46=0,3,1;47=0,"
    "0,0;48=0,0,0;49=0,0,0;50=0,0,0;51=0,0,0;52=0,0,0;53=0,0,0;54=0,0,0;5"
    "5=0,0,0;56=0,0,0;57=0,0,0;58=0,0,0;59=0,0,0;60=0,0,0;61=0,0,0;62=0,0"
    ",0;63=0,0,0;\n"
    "parm_gran=0=0,0,0;1=0,0,0;2=0,1,0.00392157;3=0,0,0;4=0,1,0;5=0,0,0;6"
    "=0,0,0;7=0,0,0;8=0,3,1;9=0,0,0;10=BANDUNUSED,BAND70CM,BAND33CM,BAND2"
    "3CM;11=STRAIGHT,BUG,PADDLE;12=0,0,0;13=0,0,0;14=0,0,0;15=0,0,0;16=0,"
    "0,0;17=0,0,0;18=0,0,0;19=0,0,0;20=0,0,0;21=0,0,0;22=0,0,0;23=0,0,0;2"
    "4=0,0,0;25=0,0,0;26=0,0,0;27=0,0,0;28=0,0,0;29=0,0,0;30=0,0,0;31=0,0"
    ",0;32=0,0,0;33=0,0,0;34=0,0,0;35=0,0,0;36=0,0,0;37=0,0,0;38=0,0,0;39"
    "=0,0,0;40=0,0,0;41=0,0,0;42=0,0,0;43=0,0,0;44=0,0,0;45=0,0,0;46=0,0,"
    "0;47=0,0,0;48=0,0,0;49=0,0,0;50=0,0,0;51=0,0,0;52=0,0,0;53=0,0,0;54="
    "0,0,0;55=0,0,0;56=0,0,0;57=0,0,0;58=0,0,0;59=0,0,0;60=0,0,0;61=0,0,0"
    ";62=0,0,0;63=0,0,0;\n"
    "rig_model=1\n"
    "hamlib_version=Hamlib 5.0.0~git from indeterminate source revision. "
    "64-bit\n"
};

struct stand_in
{
    pthread_t thread;
    pthread_mutex_t mutex;      /* guards the nine below */
    int has_get_position;       /* -1: the key is not sent */
    const char *reply;          /* to get_position, NULL: none */
    int asked;                  /* lines with get_position received */
    int has_get_time;           /* -1: the key is not sent */
    const char *time_reply;     /* to get_time, NULL: none */
    int time_delay_ms;          /* slept before that reply */
    int time_rest_delay_ms;     /* slept after its first line */
    int asked_time;             /* lines with get_time received */
    int stop;
    int listener;
    int port;
};


static void reply_text(int fd, const char *text)
{
    /* a client that has gone is for the test to find out */
    if (write(fd, text, strlen(text)) != (ssize_t) strlen(text)) {}
}


/* Returns 0 when the client says it is leaving. */
static int answer_line(struct stand_in *s, int fd, const char *line)
{
    const char *reply = "RPRT -11\n";
    int has, has_time;
    int delay_ms = 0;
    int rest_delay_ms = 0;

    if (strcmp(line, "q") == 0)
    {
        reply_text(fd, "RPRT 0\n");
        return 0;
    }

    pthread_mutex_lock(&s->mutex);
    has = s->has_get_position;
    has_time = s->has_get_time;

    if (strstr(line, "get_position") != NULL)
    {
        s->asked++;
        reply = s->reply;
    }
    else if (strstr(line, "get_time") != NULL)
    {
        s->asked_time++;
        reply = s->time_reply;
        delay_ms = s->time_delay_ms;
        rest_delay_ms = s->time_rest_delay_ms;
    }
    else if (line[0] == 'f')
    {
        reply = "14074000\n";
    }

    pthread_mutex_unlock(&s->mutex);

    if (strcmp(line, "\\chk_vfo") == 0)
    {
        reply_text(fd, "0\n");
    }
    else if (strcmp(line, "\\dump_state") == 0)
    {
        for (size_t i = 0; i < sizeof(dump_state) / sizeof(dump_state[0]); i++)
        {
            reply_text(fd, dump_state[i]);
        }

        if (has >= 0)
        {
            reply_text(fd, has ? "has_get_position=1\n"
                       : "has_get_position=0\n");
        }

        if (has_time >= 0)
        {
            reply_text(fd, has_time ? "has_get_time=1\n"
                       : "has_get_time=0\n");
        }

        reply_text(fd, "done\n");
    }
    else if (reply != NULL)
    {
        if (delay_ms > 0)
        {
            hl_usleep(delay_ms * 1000);
        }

        if (rest_delay_ms > 0)
        {
            char first[64];
            size_t length = strcspn(reply, "\n") + 1;

            snprintf(first, sizeof(first), "%.*s", (int) length, reply);
            reply_text(fd, first);
            hl_usleep(rest_delay_ms * 1000);
            reply += length;
        }

        reply_text(fd, reply);
    }

    return 1;
}


static int stand_in_stopping(struct stand_in *s)
{
    int stop;

    pthread_mutex_lock(&s->mutex);
    stop = s->stop;
    pthread_mutex_unlock(&s->mutex);
    return stop;
}


/* One client after the other. */
static void *stand_in_run(void *arg)
{
    struct stand_in *s = arg;
    char buf[256];
    size_t len = 0;
    int fd = -1;

    while (!stand_in_stopping(s))
    {
        ssize_t n;
        char *end;

        if (fd < 0)
        {
            if (readable_within(s->listener, 20))
            {
                fd = accept(s->listener, NULL, NULL);
                len = 0;
            }

            continue;
        }

        if (!readable_within(fd, 20))
        {
            continue;
        }

        n = read(fd, buf + len, sizeof(buf) - 1 - len);

        if (n <= 0)
        {
            close(fd);
            fd = -1;
            continue;
        }

        len += (size_t) n;
        buf[len] = '\0';

        while (fd >= 0 && (end = strchr(buf, '\n')) != NULL)
        {
            *end = '\0';

            if (!answer_line(s, fd, buf))
            {
                close(fd);
                fd = -1;
                break;
            }

            len -= (size_t)(end + 1 - buf);
            memmove(buf, end + 1, len + 1);
        }
    }

    if (fd >= 0)
    {
        close(fd);
    }

    return NULL;
}


static void stand_in_start(struct stand_in *s, int has_get_position,
                           const char *reply)
{
    memset(s, 0, sizeof(*s));
    s->has_get_position = has_get_position;
    s->reply = reply;
    s->has_get_time = -1;
    signal(SIGPIPE, SIG_IGN);
    s->listener = listen_local(&s->port);
    TEST_ASSERT(pthread_mutex_init(&s->mutex, NULL) == 0);
    TEST_ASSERT(pthread_create(&s->thread, NULL, stand_in_run, s) == 0);
}


static void stand_in_set(struct stand_in *s, int has_get_position,
                         const char *reply)
{
    pthread_mutex_lock(&s->mutex);
    s->has_get_position = has_get_position;
    s->reply = reply;
    pthread_mutex_unlock(&s->mutex);
}


static void stand_in_set_time(struct stand_in *s, int has_get_time,
                              const char *reply, int delay_ms)
{
    pthread_mutex_lock(&s->mutex);
    s->has_get_time = has_get_time;
    s->time_reply = reply;
    s->time_delay_ms = delay_ms;
    pthread_mutex_unlock(&s->mutex);
}


/* rig_get_position() that asks the server: another gps_source makes the
 * service forget the answer that it keeps for a second. */
static int ask_again(RIG *rig, struct rig_position *pos)
{
    set_conf(rig, "gps_source", "rig");
    set_conf(rig, "gps_source", "auto");
    return rig_get_position(rig, pos);
}


static int stand_in_asked(struct stand_in *s)
{
    int asked;

    pthread_mutex_lock(&s->mutex);
    asked = s->asked;
    pthread_mutex_unlock(&s->mutex);
    return asked;
}


static int stand_in_asked_time(struct stand_in *s)
{
    int asked;

    pthread_mutex_lock(&s->mutex);
    asked = s->asked_time;
    pthread_mutex_unlock(&s->mutex);
    return asked;
}


static void stand_in_stop(struct stand_in *s)
{
    pthread_mutex_lock(&s->mutex);
    s->stop = 1;
    pthread_mutex_unlock(&s->mutex);
    pthread_join(s->thread, NULL);
    pthread_mutex_destroy(&s->mutex);
    close(s->listener);
}


static void test_old_server_answers_at_once(void)
{
    /* an old rigctld says nothing about the key, a newer one may say 0 */
    for (int has = -1; has <= 0; has++)
    {
        struct stand_in server;
        struct rig_position pos;
        int64_t started, took;
        int ret;
        RIG *rig;

        stand_in_start(&server, has, NULL);
        rig = open_client(server.port);

        started = rig_monotonic_ms();
        ret = rig_get_position(rig, &pos);
        took = rig_monotonic_ms() - started;

        TEST_CHECK(ret == -RIG_ENAVAIL);
        TEST_CHECK_(took < 1000, "answered after %d ms", (int) took);

        close_client(rig);
        stand_in_stop(&server);
        TEST_CHECK(stand_in_asked(&server) == 0);
    }
}


#define REPLY(latitude, longitude, fix, origin, fix_time) \
    "get_position:\n" \
    "Latitude: " latitude "\n" \
    "Longitude: " longitude "\n" \
    "Altitude: -12.5\n" \
    "Locator: EN91ej\n" \
    "Fix: " fix "\n" \
    "Origin: " origin "\n" \
    "Satellites: 11\n" \
    "HDOP: 1.5\n" \
    "Speed: 12.25\n" \
    "Course: 84.4\n" \
    "FixTime: " fix_time "\n" \
    "Age: 12345\n" \
    "Stale: 1\n" \
    "SomethingNewer: 7\n" \
    "RPRT 0\n"

#define GOOD_REPLY REPLY("-33.868800", "151.209300", "2D", "MANUAL", \
                         "2028-02-29T23:59:59.250Z")

static const char *const empty_reply =
    "get_position:\n"
    "Latitude: \nLongitude: \nAltitude: \nLocator: \nFix: NONE\n"
    "Origin: EXTERNAL\nSatellites: \nHDOP: \nSpeed: \nCourse: \nFixTime: \n"
    "Age: 0\nStale: 0\nRPRT 0\n";


static void check_good(const struct rig_position *pos)
{
    TEST_CHECK(pos->valid == (RIG_POSITION_VALID_LATLON
                              | RIG_POSITION_VALID_ALTITUDE
                              | RIG_POSITION_VALID_SPEED
                              | RIG_POSITION_VALID_COURSE
                              | RIG_POSITION_VALID_FIX_TIME
                              | RIG_POSITION_VALID_SATELLITES
                              | RIG_POSITION_VALID_HDOP));
    TEST_MSG("valid 0x%x", (unsigned) pos->valid);
    TEST_CHECK(pos->latitude == -33.8688);
    TEST_CHECK(pos->longitude == 151.2093);
    TEST_CHECK(pos->altitude == -12.5);
    TEST_CHECK(pos->speed == 12.25);
    TEST_CHECK(pos->course == 84.4);
    TEST_CHECK(pos->satellites == 11);
    TEST_CHECK(pos->hdop == 1.5f);
    TEST_CHECK(pos->fix == RIG_POSITION_FIX_2D);
    TEST_CHECK(pos->origin == RIG_POSITION_ORIGIN_MANUAL);
    TEST_CHECK(pos->flags == RIG_POSITION_FLAG_STALE);
    TEST_CHECK(pos->age_ms == 12345);
    TEST_CHECK(pos->fix_seconds == 1835481599);
    TEST_CHECK(pos->fix_millis == 250);

    for (int i = 0; i < 4; i++)
    {
        TEST_CHECK(pos->_reserved[i] == 0);
    }
}


static void test_answer_is_read(void)
{
    struct stand_in server;
    struct rig_position pos;
    RIG *rig;

    stand_in_start(&server, 1, GOOD_REPLY);
    rig = open_client(server.port);

    memset(&pos, 0xff, sizeof(pos));
    TEST_CHECK(ask_again(rig, &pos) == RIG_OK);
    check_good(&pos);

    /* a radio that does not say whether it has a fix */
    stand_in_set(&server, 1, REPLY("-33.868800", "151.209300", "UNKNOWN",
                                   "RIG", ""));
    TEST_CHECK(ask_again(rig, &pos) == RIG_OK);
    TEST_CHECK(pos.fix == RIG_POSITION_FIX_UNKNOWN);
    TEST_CHECK(pos.valid & RIG_POSITION_VALID_LATLON);

    /* empty values leave their bits clear */
    stand_in_set(&server, 1, empty_reply);
    memset(&pos, 0xff, sizeof(pos));
    TEST_CHECK(ask_again(rig, &pos) == RIG_OK);
    TEST_CHECK(pos.valid == 0);
    TEST_CHECK(pos.fix == RIG_POSITION_FIX_NONE);
    TEST_CHECK(pos.origin == RIG_POSITION_ORIGIN_EXTERNAL);
    TEST_CHECK(pos.flags == 0);
    TEST_CHECK(pos.age_ms == 0);

    /* a decimal comma on the client changes nothing */
    if (setlocale(LC_NUMERIC, "de_DE.UTF-8") != NULL)
    {
        stand_in_set(&server, 1, GOOD_REPLY);
        TEST_CHECK(ask_again(rig, &pos) == RIG_OK);
        check_good(&pos);
        setlocale(LC_NUMERIC, "C");
    }
    else
    {
        printf("skipped: no decimal-comma locale on this machine\n");
    }

    TEST_CHECK(stand_in_asked(&server) >= 2);
    close_client(rig);
    stand_in_stop(&server);
}


/* The words: RIG stays, and one that is unknown is "rig" to the service. */
static void test_origin_words(void)
{
    static const struct
    {
        const char *reply;
        int from_entry, from_service;
    } cases[] =
    {
        {
            "Fix: NONE\nOrigin: RIG\nRPRT 0\n",
            RIG_POSITION_ORIGIN_RIG, RIG_POSITION_ORIGIN_RIG
        },
        {
            "Fix: UNKNOWN\nOrigin: SATELLITE\nRPRT 0\n",
            RIG_POSITION_ORIGIN_UNKNOWN, RIG_POSITION_ORIGIN_RIG
        },
    };
    struct stand_in server;
    struct rig_position pos;
    RIG *rig;

    stand_in_start(&server, 1, cases[0].reply);
    rig = open_client(server.port);

    for (size_t i = 0; i < sizeof(cases) / sizeof(cases[0]); i++)
    {
        stand_in_set(&server, 1, cases[i].reply);
        TEST_CHECK(rig->caps->get_position(rig, &pos) == RIG_OK);
        TEST_CHECK(pos.origin == cases[i].from_entry);
        TEST_CHECK(ask_again(rig, &pos) == RIG_OK);
        TEST_CHECK(pos.origin == cases[i].from_service);
    }

    close_client(rig);
    stand_in_stop(&server);
}


/* A time that is not one leaves the bit clear and is no error. */
static void test_bad_fix_time(void)
{
    static const char *const times[] =
    {
        "2027-02-29T00:00:00.000Z", "2027-13-01T00:00:00.000Z",
        "2027-01-00T00:00:00.000Z", "2027-01-01T24:00:00.000Z",
        "2027-01-01T00:60:00.000Z", "2027-01-01T00:00:61.000Z",
        "2027-01-01 00:00:00.000Z", "2027-01-01T00:00:00.000",
        "2027-01-01T00:00:00.000Zx", "2027-1-1T0:0:0.000Z", "soon",
        /* times, but not in the form that the server prints */
        "2027-01-01T00:00:00Z", "2027-01-01T00:00:00.00Z",
        "2027-01-01T00:00:00.0000Z"
    };
    struct stand_in server;
    RIG *rig;

    stand_in_start(&server, 1, empty_reply);
    rig = open_client(server.port);

    for (size_t i = 0; i < sizeof(times) / sizeof(times[0]); i++)
    {
        struct rig_position pos;
        char reply[128];

        snprintf(reply, sizeof(reply), "Fix: NONE\nFixTime: %s\nRPRT 0\n",
                 times[i]);
        stand_in_set(&server, 1, reply);
        TEST_CHECK_(ask_again(rig, &pos) == RIG_OK, "%s", times[i]);
        TEST_CHECK_(pos.valid == 0 && pos.fix_seconds == 0, "%s", times[i]);
        stand_in_set(&server, 1, empty_reply);
    }

    close_client(rig);
    stand_in_stop(&server);
}


static void *try_lock(void *arg)
{
    RIG *rig = arg;

    if (rig_lock_until(rig, rig_monotonic_ms() + 100) != RIG_OK)
    {
        return NULL;
    }

    rig_lock(rig, 0);
    return rig;
}


static void check_lock_is_free(RIG *rig)
{
    pthread_t thread;
    void *got = NULL;

    TEST_ASSERT(pthread_create(&thread, NULL, try_lock, rig) == 0);
    TEST_ASSERT(pthread_join(thread, &got) == 0);
    TEST_CHECK_(got != NULL, "the rig lock is free");
}


static void test_bad_answers(void)
{
    static char endless[2048];
    static const struct
    {
        const char *name, *reply;
        int expected;
    } cases[] =
    {
        {
            "unknown fix", REPLY("1.0", "2.0", "4D", "RIG", ""),
            -RIG_EPROTO
        },
        {
            "latitude", REPLY("90.000001", "2.0", "3D", "RIG", ""),
            -RIG_EPROTO
        },
        {
            "longitude", REPLY("1.0", "-180.000001", "3D", "RIG", ""),
            -RIG_EPROTO
        },
        { "comma", REPLY("1,0", "2.0", "3D", "RIG", ""), -RIG_EPROTO },
        { "word", REPLY("north", "2.0", "3D", "RIG", ""), -RIG_EPROTO },
        { "satellites", "Satellites: 7x\nRPRT 0\n", -RIG_EPROTO },
        { "age", "Age: -1\nRPRT 0\n", -RIG_EPROTO },
        { "nothing", "RPRT 0\n", -RIG_EPROTO },
        /* coordinates and the kind of fix contradict each other */
        {
            "coordinates with fix NONE", REPLY("1.0", "2.0", "NONE", "RIG", ""),
            -RIG_EPROTO
        },
        {
            "coordinates without a fix line",
            "Latitude: 1.0\nLongitude: 2.0\nRPRT 0\n", -RIG_EPROTO
        },
        {
            "fix 2D without coordinates", "Fix: 2D\nRPRT 0\n", -RIG_EPROTO
        },
        {
            "fix 3D without coordinates", REPLY("", "", "3D", "RIG", ""),
            -RIG_EPROTO
        },
        {
            "fix 3D without a longitude", REPLY("1.0", "", "3D", "RIG", ""),
            -RIG_EPROTO
        },
        { "no rprt", endless, -RIG_EPROTO },
        /* what the server says */
        { "not available", "get_position:\nRPRT -11\n", -RIG_ENAVAIL },
        { "not implemented", "get_position:\nRPRT -4\n", -RIG_ENAVAIL },
        { "not available at once", "RPRT -11\n", -RIG_ENAVAIL },
        { "time out", "get_position:\nRPRT -5\n", -RIG_ETIMEOUT },
    };
    struct stand_in server;
    struct rig_position pos;
    RIG *rig;

    for (int i = 0; i < 100; i++)
    {
        strcat(endless, "Newer: 1\n");
    }

    stand_in_start(&server, 1, GOOD_REPLY);
    rig = open_client(server.port);

    for (size_t i = 0; i < sizeof(cases) / sizeof(cases[0]); i++)
    {
        int ret;

        stand_in_set(&server, 1, cases[i].reply);
        ret = ask_again(rig, &pos);
        TEST_CHECK_(ret == cases[i].expected, "%s: %s", cases[i].name,
                    rigerror2(ret));
        check_lock_is_free(rig);

        /* nothing of it is left over for the next answer */
        stand_in_set(&server, 1, GOOD_REPLY);
        TEST_CHECK_(ask_again(rig, &pos) == RIG_OK, "after %s",
                    cases[i].name);
        TEST_CHECK_(pos.age_ms == 12345, "after %s", cases[i].name);
    }

    close_client(rig);
    stand_in_stop(&server);
}


/* When the radio's entry is asked, and when not. */
static void test_when_the_server_is_asked(void)
{
    struct stand_in server;
    struct rig_position pos;
    RIG *rig;

    stand_in_start(&server, 1, GOOD_REPLY);

    /* the rig is not open */
    rig = new_client(server.port);
    TEST_CHECK(rig_get_position(rig, &pos) == -RIG_ENAVAIL);
    TEST_ASSERT(rig_open(rig) == RIG_OK);
    set_conf(rig, "gps_source", "feed");
    TEST_CHECK(rig_get_position(rig, &pos) == -RIG_ENAVAIL);
    set_conf(rig, "gps_source", "none");
    TEST_CHECK(rig_get_position(rig, &pos) == -RIG_ENAVAIL);
    TEST_CHECK(stand_in_asked(&server) == 0);

    /* a feed of the client's own is used instead: this one never arrives */
    set_conf(rig, "gps_source", "auto");
    set_conf(rig, "gps_pathname", "/nonexistent/gps");
    TEST_CHECK(rig_get_position(rig, &pos) == RIG_OK);
    TEST_CHECK(pos.fix == RIG_POSITION_FIX_NONE && pos.valid == 0);
    TEST_CHECK(stand_in_asked(&server) == 0);

    set_conf(rig, "gps_source", "rig");
    TEST_CHECK(rig_get_position(rig, &pos) == RIG_OK);
    check_good(&pos);
    TEST_CHECK(stand_in_asked(&server) == 1);

    /* an older server has taken the place of this one */
    rig_close(rig);
    TEST_CHECK(rig_get_position(rig, &pos) == -RIG_ENAVAIL);
    stand_in_set(&server, -1, NULL);
    TEST_ASSERT(rig_open(rig) == RIG_OK);
    TEST_CHECK(rig_get_position(rig, &pos) == -RIG_ENAVAIL);
    TEST_CHECK(stand_in_asked(&server) == 1);

    close_client(rig);
    stand_in_stop(&server);
}


/* --- The time ------------------------------------------------------------ */

#define TIME_REPLY_OF(utc, source, accuracy, locked, holdover, uncertainty, \
                      host_offset, age) \
    "get_time:\n" \
    "UTC: " utc "\n" \
    "Source: " source "\n" \
    "Accuracy: " accuracy "\n" \
    "Locked: " locked "\n" \
    "Holdover: " holdover "\n" \
    "Uncertainty: " uncertainty "\n" \
    "HostOffset: " host_offset "\n" \
    "Age: " age "\n" \
    "RPRT 0\n"

#define REPLY_UTC "2027-01-01T13:06:42.180Z"
#define TIME_REPLY TIME_REPLY_OF(REPLY_UTC, "GPS", "COARSE", "1", "0", "500", \
                                 "-2310.400", "1180")

/* REPLY_UTC in milliseconds */
#define TIME_MS INT64_C(1798808802180)


/* The stand-in with has_get_time=1 and a client that has opened it. */
static RIG *client_of_time_server(struct stand_in *server, const char *reply,
                                  int delay_ms)
{
    stand_in_start(server, 1, GOOD_REPLY);
    stand_in_set_time(server, 1, reply, delay_ms);
    return open_client(server->port);
}


/* TIME_REPLY, moved by at least min_shift ms for the exchange. The uncertainty
 * grows by as much, or by 1 ms more when the first wait was an odd number. */
static void check_time_reply(const struct rig_time *t, int min_shift)
{
    int64_t shift = t->seconds * 1000
                    + (int64_t)(t->picoseconds / 1000000000) - TIME_MS;
    int64_t grown = (int64_t) t->uncertainty_ms - 500;

    TEST_CHECK(t->source == RIG_STREAM_TIME_SRC_GPS);
    TEST_CHECK(t->accuracy == RIG_STREAM_TIME_ACC_COARSE);
    TEST_CHECK(t->flags == RIG_STREAM_TIME_FLAG_LOCKED);
    TEST_CHECK(t->valid == (RIG_TIME_VALID_HOST_OFFSET | RIG_TIME_VALID_AGE));
    TEST_CHECK_(t->host_offset_us == -2310400, "offset %lld",
                (long long) t->host_offset_us);
    TEST_CHECK(t->age_ms == 1180);
    TEST_CHECK_(shift >= min_shift && shift <= 4000, "shift %lld",
                (long long) shift);
    TEST_CHECK_(grown == shift || grown == shift + 1,
                "uncertainty grew by %lld, shift %lld", (long long) grown,
                (long long) shift);

    for (int i = 0; i < 4; i++)
    {
        TEST_CHECK(t->_reserved[i] == 0);
    }
}


/* This computer's own clock, with nothing of a server's answer in it */
static void check_host_time(RIG *rig)
{
    struct rig_time t;
    int ret;

    memset(&t, 0xff, sizeof(t));
    ret = rig_get_time(rig, &t);
    TEST_CHECK_(ret == RIG_OK, "rig_get_time: %s", rigerror2(ret));
    TEST_CHECK(t.source == RIG_STREAM_TIME_SRC_HOST);
    TEST_CHECK(t.accuracy == RIG_STREAM_TIME_ACC_UNKNOWN);
    TEST_CHECK(t.flags == 0 && t.valid == 0 && t.uncertainty_ms == 0);
    TEST_CHECK(t.age_ms == 0 && t.host_offset_us == 0);
    TEST_CHECK_(llabs((long long) t.seconds - (long long) time(NULL)) <= 8,
                "seconds %lld", (long long) t.seconds);
}


static void test_time_round_trip(void)
{
    struct stand_in server;
    struct rig_time t;
    RIG *rig = client_of_time_server(&server, TIME_REPLY, 400);

    memset(&t, 0xff, sizeof(t));
    TEST_CHECK(rig_get_time(rig, &t) == RIG_OK);
    check_time_reply(&t, 200);
    TEST_CHECK(stand_in_asked_time(&server) == 1);

    /* nothing is kept: the next call asks again */
    stand_in_set_time(&server, 1, TIME_REPLY, 0);
    TEST_CHECK(rig_get_time(rig, &t) == RIG_OK);
    check_time_reply(&t, 0);
    TEST_CHECK(stand_in_asked_time(&server) == 2);

    close_client(rig);
    stand_in_stop(&server);
}


/* A server that sends its first line at once and the rest late: all of that
 * wait counts, because the time cannot be from after the last line. */
static void test_time_trickles(void)
{
    struct stand_in server;
    struct rig_time t;
    RIG *rig = client_of_time_server(&server, TIME_REPLY, 0);

    pthread_mutex_lock(&server.mutex);
    server.time_rest_delay_ms = 400;
    pthread_mutex_unlock(&server.mutex);

    memset(&t, 0xff, sizeof(t));
    TEST_CHECK(rig_get_time(rig, &t) == RIG_OK);
    check_time_reply(&t, 400);
    TEST_CHECK(stand_in_asked_time(&server) == 1);

    close_client(rig);
    stand_in_stop(&server);
}


static void test_time_arithmetic(void)
{
    static const struct
    {
        int64_t first_line_ms, rest_ms;
        uint32_t uncertainty_ms;
        int shift;
        uint32_t expected_uncertainty_ms;
    } cases[] =
    {
        { 0, 0, 500, 0, 500 },
        { 300, 0, 500, 150, 650 },
        { 301, 0, 500, 150, 651 },
        { 100, 400, 500, 450, 950 },
        { 100, 400, 0, 450, 0 },        /* not known stays so */
        { 300, 0, UINT32_MAX - 149, 150, UINT32_MAX },
        { 100, 400, UINT32_MAX, 450, UINT32_MAX },
        { 1000, 2000, 500, 2500, 3000 }
    };

    for (size_t i = 0; i < sizeof(cases) / sizeof(cases[0]); i++)
    {
        struct netrigctl_time answer;
        struct rig_time t;
        int64_t shift;

        TEST_CASE_("case %d", (int) i);
        memset(&answer, 0, sizeof(answer));
        answer.has_utc = 1;
        answer.t.seconds = 1798808802;
        answer.t.picoseconds = UINT64_C(700000000000);
        answer.t.source = RIG_STREAM_TIME_SRC_GPS;
        answer.t.uncertainty_ms = cases[i].uncertainty_ms;

        TEST_CHECK(netrigctl_time_finish(&answer, cases[i].first_line_ms,
                                         cases[i].rest_ms, &t) == RIG_OK);
        shift = t.seconds * 1000 + (int64_t)(t.picoseconds / 1000000000)
                - INT64_C(1798808802700);
        TEST_CHECK_(shift == cases[i].shift, "shift %lld", (long long) shift);
        TEST_CHECK(t.picoseconds < UINT64_C(1000000000000));
        TEST_CHECK_(t.uncertainty_ms == cases[i].expected_uncertainty_ms,
                    "uncertainty %u", (unsigned) t.uncertainty_ms);
    }
}


/* A time in holdover is never locked, whatever the server says. */
static void test_time_locked_and_holdover(void)
{
    struct stand_in server;
    struct rig_time t;
    RIG *rig = client_of_time_server(
                   &server, TIME_REPLY_OF(REPLY_UTC, "GPS", "COARSE", "1", "1",
                                          "500", "-2310.400", "1180"), 0);

    TEST_CHECK(rig_get_time(rig, &t) == RIG_OK);
    TEST_CHECK(t.source == RIG_STREAM_TIME_SRC_GPS);
    TEST_CHECK_(t.flags == RIG_STREAM_TIME_FLAG_HOLDOVER, "flags 0x%x",
                (unsigned) t.flags);

    close_client(rig);
    stand_in_stop(&server);
}


/* Half the round trip carries into the seconds; an uncertainty that is not
 * known stays so, and empty values leave their bits clear. */
static void test_time_empty_values(void)
{
    struct stand_in server;
    struct rig_time t;
    int64_t shift;
    RIG *rig = client_of_time_server(
                   &server, TIME_REPLY_OF("2027-01-01T13:06:42.999Z", "GPS", "",
                                          "0", "1", "", "", ""), 20);

    memset(&t, 0xff, sizeof(t));
    TEST_CHECK(rig_get_time(rig, &t) == RIG_OK);
    shift = t.seconds * 1000 + (int64_t)(t.picoseconds / 1000000000)
            - INT64_C(1798808802999);
    TEST_CHECK_(shift >= 10 && shift <= 4000, "shift %lld", (long long) shift);
    TEST_CHECK(t.seconds > 1798808802);
    TEST_CHECK(t.picoseconds < UINT64_C(1000000000000));
    TEST_CHECK(t.source == RIG_STREAM_TIME_SRC_GPS);
    TEST_CHECK(t.accuracy == RIG_STREAM_TIME_ACC_UNKNOWN);
    TEST_CHECK(t.flags == RIG_STREAM_TIME_FLAG_HOLDOVER);
    TEST_CHECK(t.valid == 0);
    TEST_CHECK(t.uncertainty_ms == 0);
    TEST_CHECK(t.age_ms == 0 && t.host_offset_us == 0);

    close_client(rig);
    stand_in_stop(&server);
}


static void test_time_old_server(void)
{
    /* an old rigctld says nothing about the key, a newer one may say 0 */
    for (int has = -1; has <= 0; has++)
    {
        struct stand_in server;
        struct rig_time t;
        int64_t started, took;
        RIG *rig;

        stand_in_start(&server, 1, GOOD_REPLY);
        stand_in_set_time(&server, has, NULL, 0);
        rig = open_client(server.port);

        started = rig_monotonic_ms();
        check_host_time(rig);
        took = rig_monotonic_ms() - started;
        TEST_CHECK_(took < 1000, "answered after %d ms", (int) took);

        set_conf(rig, "time_source", "gps");
        TEST_CHECK(rig_get_time(rig, &t) == -RIG_ENAVAIL);

        close_client(rig);
        stand_in_stop(&server);
        TEST_CHECK(stand_in_asked_time(&server) == 0);
    }
}


static void test_time_server_has_no_gps(void)
{
    static const char *const replies[] =
    {
        TIME_REPLY_OF("2031-07-04T00:00:00.000Z", "HOST", "UNKNOWN", "0", "0",
                      "", "", ""),
        /* not a GPS either */
        TIME_REPLY_OF("2031-07-04T00:00:00.000Z", "NTP", "MS", "1", "0", "5",
                      "1.000", "10"),
        "get_time:\nRPRT -11\n",
        "get_time:\nRPRT -4\n"
    };
    struct stand_in server;
    RIG *rig = client_of_time_server(&server, NULL, 0);

    for (size_t i = 0; i < sizeof(replies) / sizeof(replies[0]); i++)
    {
        struct rig_time t;
        int ret;

        TEST_CASE_("reply %d", (int) i);
        stand_in_set_time(&server, 1, replies[i], 0);
        set_conf(rig, "time_source", "auto");
        check_host_time(rig);
        set_conf(rig, "time_source", "gps");
        ret = rig_get_time(rig, &t);
        TEST_CHECK_(ret == -RIG_ENAVAIL, "%s", rigerror2(ret));
    }

    TEST_CHECK(stand_in_asked_time(&server) == 8);
    close_client(rig);
    stand_in_stop(&server);
}


static void test_time_bad_answers(void)
{
    static char endless[2048];
    static const struct
    {
        const char *name, *reply;
        int expected;
    } cases[] =
    {
        {
            "UTC: yesterday", TIME_REPLY_OF("yesterday", "GPS", "COARSE", "1",
                                            "0", "500", "-2310.400", "1180"),
            -RIG_EPROTO
        },
        {
            /* a time, but not in the form that the server prints */
            "UTC without a fraction",
            TIME_REPLY_OF("2027-01-01T13:06:42Z", "GPS", "COARSE", "1", "0",
                          "500", "-2310.400", "1180"), -RIG_EPROTO
        },
        {
            "no UTC line", "get_time:\nSource: GPS\nAccuracy: COARSE\n"
            "Locked: 1\nHoldover: 0\nUncertainty: 500\nHostOffset: -2310.400\n"
            "Age: 1180\nRPRT 0\n", -RIG_EPROTO
        },
        {
            "Source: MOON", TIME_REPLY_OF(REPLY_UTC, "MOON", "COARSE", "1", "0",
                                          "500", "-2310.400", "1180"),
            -RIG_EPROTO
        },
        {
            "Source: NONE", TIME_REPLY_OF(REPLY_UTC, "NONE", "COARSE", "1", "0",
                                          "500", "-2310.400", "1180"),
            -RIG_EPROTO
        },
        {
            "Accuracy: FINE", TIME_REPLY_OF(REPLY_UTC, "GPS", "FINE", "1", "0",
                                            "500", "-2310.400", "1180"),
            -RIG_EPROTO
        },
        {
            "Uncertainty: -1", TIME_REPLY_OF(REPLY_UTC, "GPS", "COARSE", "1",
                                             "0", "-1", "-2310.400", "1180"),
            -RIG_EPROTO
        },
        {
            "Uncertainty: 0.5", TIME_REPLY_OF(REPLY_UTC, "GPS", "COARSE", "1",
                                              "0", "0.5", "-2310.400", "1180"),
            -RIG_EPROTO
        },
        {
            "HostOffset: 1,5", TIME_REPLY_OF(REPLY_UTC, "GPS", "COARSE", "1",
                                             "0", "500", "1,5", "1180"),
            -RIG_EPROTO
        },
        {
            "Age: 4294967296", TIME_REPLY_OF(REPLY_UTC, "GPS", "COARSE", "1",
                                             "0", "500", "-2310.400",
                                             "4294967296"), -RIG_EPROTO
        },
        { "70 lines", endless, -RIG_EPROTO },
        /* what the server says */
        { "time out", "get_time:\nRPRT -5\n", -RIG_ETIMEOUT }
    };
    struct stand_in server;
    RIG *rig;

    for (int i = 0; i < 70; i++)
    {
        strcat(endless, "Newer: 1\n");
    }

    strcat(endless, "RPRT 0\n");
    rig = client_of_time_server(&server, TIME_REPLY, 0);

    for (size_t i = 0; i < sizeof(cases) / sizeof(cases[0]); i++)
    {
        struct rig_time t;
        int ret;

        TEST_CASE(cases[i].name);
        stand_in_set_time(&server, 1, cases[i].reply, 0);
        set_conf(rig, "time_source", "gps");
        ret = rig_get_time(rig, &t);
        TEST_CHECK_(ret == cases[i].expected, "%s", rigerror2(ret));
        check_lock_is_free(rig);

        set_conf(rig, "time_source", "auto");
        check_host_time(rig);
        check_lock_is_free(rig);

        /* nothing of it is left over for the next answer */
        stand_in_set_time(&server, 1, TIME_REPLY, 0);
        memset(&t, 0xff, sizeof(t));
        TEST_CHECK(rig_get_time(rig, &t) == RIG_OK);
        check_time_reply(&t, 0);
    }

    close_client(rig);
    stand_in_stop(&server);
}


static void test_time_host_asks_nobody(void)
{
    struct stand_in server;
    RIG *rig;

    stand_in_start(&server, 1, GOOD_REPLY);
    stand_in_set_time(&server, 1, TIME_REPLY, 0);
    rig = new_client(server.port);
    check_host_time(rig);           /* the rig is not open */
    TEST_ASSERT(rig_open(rig) == RIG_OK);

    set_conf(rig, "time_source", "host");
    check_host_time(rig);

    set_conf(rig, "time_source", "auto");
    set_conf(rig, "gps_source", "feed");
    check_host_time(rig);
    set_conf(rig, "gps_source", "none");
    check_host_time(rig);
    TEST_CHECK(stand_in_asked_time(&server) == 0);

    close_client(rig);
    stand_in_stop(&server);
}


/* A feed of the client's own is used instead of the server's. */
static void test_time_local_feed_wins(void)
{
    struct stand_in server;
    struct rig_time t;
    RIG *rig = client_of_time_server(&server, TIME_REPLY, 0);

    set_conf(rig, "gps_pathname", "/nonexistent/gps");
    check_host_time(rig);           /* this feed has sent nothing yet */
    /* 2027-01-02T00:00:00Z */
    gps_service_mark(rig_gps_service(rig), INT64_C(1798848000000),
                     rig_monotonic_ms(), RIG_STREAM_TIME_SRC_GPS,
                     GPS_MARK_UNCERTAINTY_FEED_MS);
    TEST_CHECK(rig_get_time(rig, &t) == RIG_OK);
    TEST_CHECK(t.source == RIG_STREAM_TIME_SRC_GPS);
    TEST_CHECK_(t.seconds >= 1798848000 && t.seconds <= 1798848008,
                "seconds %lld", (long long) t.seconds);
    TEST_CHECK(stand_in_asked_time(&server) == 0);

    /* unless the client is told to ask the server */
    set_conf(rig, "gps_source", "rig");
    TEST_CHECK(rig_get_time(rig, &t) == RIG_OK);
    check_time_reply(&t, 0);
    TEST_CHECK(stand_in_asked_time(&server) == 1);

    close_client(rig);
    stand_in_stop(&server);
}


static void test_nobody_asks_no_traffic(void)
{
    struct stand_in server;
    RIG *rig = client_of_time_server(&server, TIME_REPLY, 0);

    for (int i = 0; i < 10; i++)
    {
        freq_t freq = 0;

        TEST_CHECK(rig_get_freq(rig, RIG_VFO_CURR, &freq) == RIG_OK);
        hl_usleep(250 * 1000);
    }

    close_client(rig);
    stand_in_stop(&server);
    TEST_CHECK(stand_in_asked(&server) == 0);
    TEST_CHECK(stand_in_asked_time(&server) == 0);
}


static void test_time_through_rigctld(void)
{
    struct rig_time t;
    int feed;
    RIG *rig = client_of_fed_server(&feed);
    int64_t end = rig_monotonic_ms() + WAIT_MS;

    do
    {
        int ret;

        TEST_ASSERT(write(feed, RMC_W, strlen(RMC_W))
                    == (ssize_t) strlen(RMC_W));
        hl_usleep(100 * 1000);
        ret = rig_get_time(rig, &t);
        TEST_ASSERT_(ret == RIG_OK, "rig_get_time: %s", rigerror2(ret));
    }
    while (t.source != RIG_STREAM_TIME_SRC_GPS && rig_monotonic_ms() < end);

    TEST_CHECK(t.source == RIG_STREAM_TIME_SRC_GPS);
    TEST_CHECK(t.flags & RIG_STREAM_TIME_FLAG_LOCKED);
    TEST_CHECK_(t.seconds >= 1798808801 && t.seconds <= 1798808809,
                "seconds %lld", (long long) t.seconds);
    TEST_CHECK_(t.uncertainty_ms >= 500, "uncertainty %u",
                (unsigned) t.uncertainty_ms);

    /* with RIG_TEST_DEBUG set, the log says how long each exchange took */
    for (int i = 0; i < 10; i++)
    {
        TEST_CHECK(rig_get_time(rig, &t) == RIG_OK);
        TEST_CHECK(t.source == RIG_STREAM_TIME_SRC_GPS);
    }

    close_client(rig);
    stop_server();
    close(feed);
}


TEST_LIST =
{
    { "forwarded_fix", test_forwarded_fix },
    { "client_finds_it_stale", test_client_finds_it_stale },
    { "forwarded_no_fix", test_forwarded_no_fix },
    { "server_without_source", test_server_without_source },
    { "old_server_answers_at_once", test_old_server_answers_at_once },
    { "answer_is_read", test_answer_is_read },
    { "origin_words", test_origin_words },
    { "bad_fix_time", test_bad_fix_time },
    { "bad_answers", test_bad_answers },
    { "when_the_server_is_asked", test_when_the_server_is_asked },
    { "time_round_trip", test_time_round_trip },
    { "time_trickles", test_time_trickles },
    { "time_arithmetic", test_time_arithmetic },
    { "time_locked_and_holdover", test_time_locked_and_holdover },
    { "time_empty_values", test_time_empty_values },
    { "time_old_server", test_time_old_server },
    { "time_server_has_no_gps", test_time_server_has_no_gps },
    { "time_bad_answers", test_time_bad_answers },
    { "time_host_asks_nobody", test_time_host_asks_nobody },
    { "time_local_feed_wins", test_time_local_feed_wins },
    { "nobody_asks_no_traffic", test_nobody_asks_no_traffic },
    { "time_through_rigctld", test_time_through_rigctld },
    { NULL, NULL }
};

#else /* _WIN32 */

void test_nothing_on_windows(void)
{
    TEST_CHECK(1);      /* no POSIX sockets or fork here */
}


TEST_LIST =
{
    { "nothing_on_windows", test_nothing_on_windows },
    { NULL, NULL }
};

#endif
