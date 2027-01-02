/*
 *  GPS time tests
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

/* Unit tests for rig_get_time(), its options and the GPS time marks. */
/* No device is opened: the tests publish the records themselves, set the */
/* clocks, and the pathnames they use do not exist. */

#include "acutest.h"
#include "test_debug.h"

#include <pthread.h>
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <time.h>

#include "gps.h"
#include "gps_nmea.h"
#include "misc.h"
#include "rig_internal.h"
#include "stream_time.h"

#define NO_SUCH_GPS "/nonexistent/gps"

#define FIX_SECONDS  1798808801             /* 2027-01-01T13:06:41Z */
#define WALL_SECONDS 1798808804             /* the computer's clock at 2180 */
#define WALL_PS      490400000000ULL

#define HOUR_MS 3600000

#define LOOPS 2000

static const struct rig_position FIXT =
{
    .valid = RIG_POSITION_VALID_LATLON | RIG_POSITION_VALID_ALTITUDE
             | RIG_POSITION_VALID_FIX_TIME | RIG_POSITION_VALID_TIME_IS_GPS,
    .fix = RIG_POSITION_FIX_3D, .origin = RIG_POSITION_ORIGIN_EXTERNAL,
    .latitude = 41.406667, .longitude = -81.654317, .altitude = 312.0,
    .fix_seconds = FIX_SECONDS,
};

static int64_t fake_mono_ms;
static int64_t fake_wall_step_ms;      /* how far the computer's clock has jumped */


static int64_t read_fake_mono(void)
{
    return fake_mono_ms;
}


/* In step with the steady clock but for the jumps. */
static void read_fake_wall(int64_t *seconds, uint64_t *picoseconds)
{
    stream_time_from_ns(WALL_SECONDS * 1000000000LL + (int64_t)(WALL_PS / 1000)
                        + (fake_mono_ms - 2180 + fake_wall_step_ms) * 1000000,
                        seconds, picoseconds);
}


static const struct gps_clocks FAKE = { read_fake_mono, read_fake_wall };


static RIG *new_rig(void)
{
    RIG *rig = rig_init(RIG_MODEL_DUMMY);

    TEST_ASSERT(rig != NULL);
    return rig;
}


static int set_conf(RIG *rig, const char *name, const char *val)
{
    hamlib_token_t token = rig_token_lookup(rig, name);

    TEST_ASSERT_(token != RIG_CONF_END, "%s is a known option", name);
    return rig_set_conf(rig, token, val);
}


static void check_conf(RIG *rig, const char *name, const char *expected)
{
    char actual[HAMLIB_FILPATHLEN] = "not written";
    hamlib_token_t token = rig_token_lookup(rig, name);

    TEST_ASSERT_(token != RIG_CONF_END, "%s is a known option", name);
    TEST_CHECK(rig_get_conf2(rig, token, actual, sizeof(actual)) == RIG_OK);
    TEST_CHECK_(strcmp(actual, expected) == 0, "%s: expected '%s', got '%s'",
                name, expected, actual);
}


/* A rig with the test's clocks at steady time 1000. */
static RIG *new_rig_with_clocks(void)
{
    RIG *rig = new_rig();

    fake_mono_ms = 1000;
    fake_wall_step_ms = 0;
    gps_service_set_clocks(rig_gps_service(rig), &FAKE);
    return rig;
}


/* A fix received at steady time 1000; it is read at 2180. */
static void publish_fix(RIG *rig)
{
    fake_mono_ms = 1000;
    gps_service_publish(rig_gps_service(rig), &FIXT, 1000);
    fake_mono_ms = 2180;
}


/* A fix received at steady time mono_ms, since_ms of GPS time after the one
 * above. */
static void publish_since(RIG *rig, int64_t mono_ms, int64_t since_ms)
{
    struct rig_position pos = FIXT;

    pos.fix_seconds += since_ms / 1000;
    pos.fix_millis = (uint32_t)(since_ms % 1000);
    gps_service_publish(rig_gps_service(rig), &pos, mono_ms);
}


/* The same with the GPS time that has come since then, and ahead_ms more,
 * handed over at once. */
static void publish_at(RIG *rig, int64_t mono_ms, int64_t ahead_ms)
{
    fake_mono_ms = mono_ms;
    publish_since(rig, mono_ms, mono_ms - 1000 + ahead_ms);
}


static RIG *new_marked_rig(void)
{
    RIG *rig = new_rig_with_clocks();

    TEST_ASSERT(set_conf(rig, "gps_pathname", NO_SUCH_GPS) == RIG_OK);
    publish_fix(rig);
    return rig;
}


/* What rig_get_time() gives; the structure is dirty before the call. */
static struct rig_time get_time(RIG *rig)
{
    static const uint64_t zeros[4];
    struct rig_time t;

    memset(&t, 0xff, sizeof(t));
    TEST_ASSERT(rig_get_time(rig, &t) == RIG_OK);
    TEST_CHECK(memcmp(t._reserved, zeros, sizeof(zeros)) == 0);
    return t;
}


static void check_offset_and_age(const struct rig_time *t)
{
    TEST_CHECK(t->valid == (RIG_TIME_VALID_HOST_OFFSET | RIG_TIME_VALID_AGE));
    TEST_CHECK_(t->host_offset_us == -2310400, "host_offset_us %lld",
                (long long) t->host_offset_us);
    TEST_CHECK_(t->age_ms == 1180, "age_ms %u", (unsigned) t->age_ms);
}


/* The answer for a rig that is marked as above. */
static void check_gps_answer(RIG *rig)
{
    struct rig_time t = get_time(rig);

    TEST_CHECK_(t.seconds == 1798808802, "seconds %lld", (long long) t.seconds);
    TEST_CHECK_(t.picoseconds == 180000000000ULL, "picoseconds %llu",
                (unsigned long long) t.picoseconds);
    TEST_CHECK(t.source == RIG_STREAM_TIME_SRC_GPS);
    TEST_CHECK(t.accuracy == RIG_STREAM_TIME_ACC_COARSE);
    TEST_CHECK(t.flags == RIG_STREAM_TIME_FLAG_LOCKED);
    TEST_CHECK(t.uncertainty_ms == 500);
    check_offset_and_age(&t);
}


/* Locked GPS time, the whole of it. */
static void check_gps_time(RIG *rig, int64_t utc_ms, int64_t host_offset_us)
{
    struct rig_time t = get_time(rig);
    int64_t ms = t.seconds * 1000
                 + (int64_t)(t.picoseconds / RIG_STREAM_PS_PER_MS);

    TEST_CHECK_(t.source == RIG_STREAM_TIME_SRC_GPS, "source %d", t.source);
    TEST_CHECK_(t.flags == RIG_STREAM_TIME_FLAG_LOCKED, "flags %d", t.flags);
    TEST_CHECK_(ms == utc_ms, "%lld ms off", (long long)(ms - utc_ms));
    TEST_CHECK_(t.host_offset_us == host_offset_us, "host_offset_us %lld",
                (long long) t.host_offset_us);
}


/* The computer's clock and nothing else, all that there is without GPS time. */
static void check_host_answer(RIG *rig)
{
    struct rig_time t = get_time(rig);
    int64_t seconds;
    uint64_t picoseconds;

    read_fake_wall(&seconds, &picoseconds);
    TEST_CHECK_(t.source == RIG_STREAM_TIME_SRC_HOST, "source %d", t.source);
    TEST_CHECK(t.accuracy == RIG_STREAM_TIME_ACC_UNKNOWN);
    TEST_CHECK(t.flags == 0);
    TEST_CHECK(t.seconds == seconds);
    TEST_CHECK(t.picoseconds == picoseconds);
    TEST_CHECK(t.uncertainty_ms == 0);
    TEST_CHECK(t.valid == 0);
    TEST_CHECK(t.age_ms == 0);
    TEST_CHECK(t.host_offset_us == 0);
}


/* No GPS time: "auto" gives the host's and "gps" none. */
static void check_no_gps_time(RIG *rig)
{
    struct rig_time t;

    TEST_ASSERT(set_conf(rig, "time_source", "auto") == RIG_OK);
    check_host_answer(rig);
    TEST_ASSERT(set_conf(rig, "time_source", "gps") == RIG_OK);
    TEST_CHECK(rig_get_time(rig, &t) == -RIG_ENAVAIL);
}


void test_time_null_args(void)
{
    RIG *rig = new_rig();
    struct rig_time t;

    TEST_CHECK(rig_get_time(NULL, &t) == -RIG_EINVAL);
    TEST_CHECK(rig_get_time(rig, NULL) == -RIG_EINVAL);
    TEST_CHECK(rig_cleanup(rig) == RIG_OK);
}


void test_time_host_by_default(void)
{
    RIG *rig = new_rig_with_clocks();

    check_host_answer(rig);
    TEST_CHECK(rig_cleanup(rig) == RIG_OK);
}


void test_time_real_clocks(void)
{
    RIG *rig = new_rig();
    struct rig_time t = get_time(rig);
    int64_t off = t.seconds - (int64_t) time(NULL);

    TEST_CHECK(t.source == RIG_STREAM_TIME_SRC_HOST);
    TEST_CHECK_(off >= -8 && off <= 8, "%lld s off", (long long) off);
    TEST_CHECK(rig_cleanup(rig) == RIG_OK);
}


void test_time_from_mark(void)
{
    RIG *rig = new_marked_rig();

    check_gps_answer(rig);
    TEST_CHECK(rig_cleanup(rig) == RIG_OK);
}


/* A radio's own time keeps its label and is never locked. */
void test_time_from_radio_mark(void)
{
    RIG *rig = new_rig_with_clocks();
    struct rig_time t;

    gps_service_mark(rig_gps_service(rig), FIX_SECONDS * 1000LL, 1000,
                     RIG_STREAM_TIME_SRC_RADIO, 1000);
    fake_mono_ms = 2180;
    t = get_time(rig);
    TEST_CHECK(t.seconds == 1798808802);
    TEST_CHECK(t.source == RIG_STREAM_TIME_SRC_RADIO);
    TEST_CHECK(t.flags == 0);
    TEST_CHECK(t.uncertainty_ms == 1000);
    check_offset_and_age(&t);
    TEST_CHECK(rig_cleanup(rig) == RIG_OK);
}


void test_time_read_clock(void)
{
    RIG *rig = new_rig_with_clocks();
    struct gps_service *svc = rig_gps_service(rig);
    struct gps_clock_reading r = { 0 };
    int64_t wall_us = 0;

    TEST_CHECK(gps_service_read_clock(svc, &r, &wall_us) == 0);
    publish_fix(rig);
    TEST_CHECK(gps_service_read_clock(svc, &r, &wall_us) == 1);
    TEST_CHECK(r.utc_ms == 1798808802180LL);
    TEST_CHECK(wall_us == 1798808804490400LL);
    TEST_CHECK(gps_service_read_clock(svc, &r, NULL) == 1);
    TEST_CHECK(rig_cleanup(rig) == RIG_OK);
}


void test_time_gps_only(void)
{
    RIG *rig = new_rig_with_clocks();
    struct rig_time t;

    TEST_ASSERT(set_conf(rig, "time_source", "gps") == RIG_OK);
    TEST_CHECK(rig_get_time(rig, &t) == -RIG_ENAVAIL);
    TEST_ASSERT(set_conf(rig, "gps_pathname", NO_SUCH_GPS) == RIG_OK);
    publish_fix(rig);
    check_gps_answer(rig);
    TEST_CHECK(rig_cleanup(rig) == RIG_OK);
}


void test_time_host_only(void)
{
    RIG *rig = new_marked_rig();
    struct rig_time t;

    TEST_ASSERT(set_conf(rig, "time_source", "host") == RIG_OK);
    t = get_time(rig);
    TEST_CHECK(t.source == RIG_STREAM_TIME_SRC_HOST);
    TEST_CHECK(t.seconds == WALL_SECONDS);
    TEST_CHECK(t.picoseconds == WALL_PS);
    TEST_CHECK(t.accuracy == RIG_STREAM_TIME_ACC_UNKNOWN);
    TEST_CHECK(t.flags == 0);
    TEST_CHECK(t.uncertainty_ms == 0);
    check_offset_and_age(&t);
    TEST_CHECK(rig_cleanup(rig) == RIG_OK);
}


void test_time_no_mark_without_fix(void)
{
    static const uint32_t missing[] =
    {
        RIG_POSITION_VALID_TIME_IS_GPS, RIG_POSITION_VALID_FIX_TIME
    };

    for (size_t i = 0; i < sizeof(missing) / sizeof(missing[0]); i++)
    {
        RIG *rig = new_rig_with_clocks();
        struct rig_position pos = FIXT;

        pos.valid &= ~missing[i];
        TEST_ASSERT(set_conf(rig, "gps_pathname", NO_SUCH_GPS) == RIG_OK);
        gps_service_publish(rig_gps_service(rig), &pos, 1000);
        check_no_gps_time(rig);
        TEST_CHECK(rig_cleanup(rig) == RIG_OK);
    }
}


/* What a feed publishes is a time mark only if the options pick the feed. */
void test_time_mark_needs_feed_source(void)
{
    static const struct
    {
        const char *gps_source;
        int has_time;
    } rows[] = { { "feed", 1 }, { "rig", 0 } };

    for (size_t i = 0; i < sizeof(rows) / sizeof(rows[0]); i++)
    {
        RIG *rig = new_rig_with_clocks();
        struct gps_clock_reading r;

        TEST_CASE(rows[i].gps_source);
        TEST_ASSERT(set_conf(rig, "gps_pathname", NO_SUCH_GPS) == RIG_OK);
        TEST_ASSERT(set_conf(rig, "gps_source", rows[i].gps_source) == RIG_OK);
        publish_fix(rig);
        TEST_CHECK(gps_service_read_clock(rig_gps_service(rig), &r, NULL)
                   == rows[i].has_time);
        TEST_CHECK(rig_cleanup(rig) == RIG_OK);
    }
}


/* A fix of a year before 1970 or after 9999 gives no time. */
void test_time_limits(void)
{
    static const struct
    {
        int64_t fix_seconds;
        int has_time;
    } rows[] =
    {
        { INT64_MIN, 0 }, { -1, 0 }, { 0, 1 }, { 253402300799LL, 1 },
        { 253402300800LL, 0 }, { INT64_MAX, 0 },
    };

    for (size_t i = 0; i < sizeof(rows) / sizeof(rows[0]); i++)
    {
        RIG *rig = new_rig_with_clocks();
        struct rig_position pos = FIXT;
        struct gps_clock_reading r;

        TEST_CASE_("%lld", (long long) rows[i].fix_seconds);
        pos.fix_seconds = rows[i].fix_seconds;
        gps_service_publish(rig_gps_service(rig), &pos, 1000);
        TEST_CHECK(gps_service_read_clock(rig_gps_service(rig), &r, NULL)
                   == rows[i].has_time);
        TEST_CHECK(rig_cleanup(rig) == RIG_OK);
    }
}


void test_time_holdover_withdraw(void)
{
    RIG *rig = new_marked_rig();
    struct rig_time t;

    fake_mono_ms = 6000;
    t = get_time(rig);
    TEST_CHECK(t.source == RIG_STREAM_TIME_SRC_GPS);
    TEST_CHECK(t.flags == RIG_STREAM_TIME_FLAG_HOLDOVER);

    fake_mono_ms = 601000;
    check_no_gps_time(rig);
    TEST_CHECK(rig_cleanup(rig) == RIG_OK);
}


void test_time_offset_option(void)
{
    RIG *rig = new_marked_rig();
    struct rig_time t;

    TEST_ASSERT(set_conf(rig, "gps_time_offset_ms", "250") == RIG_OK);
    t = get_time(rig);
    TEST_CHECK(t.seconds == 1798808802);
    TEST_CHECK(t.picoseconds == 430000000000ULL);
    TEST_CHECK(t.host_offset_us == -2060400);
    TEST_CHECK(rig_cleanup(rig) == RIG_OK);
}


/* A rig that received a fix at steady time 1000 and the next one at 2000. */
static RIG *new_twice_marked_rig(void)
{
    RIG *rig = new_rig_with_clocks();

    TEST_ASSERT(set_conf(rig, "gps_pathname", NO_SUCH_GPS) == RIG_OK);
    publish_at(rig, 1000, 0);
    publish_at(rig, 2000, 0);
    return rig;
}


/* No GPS time, with time_source "auto" again after that. */
static void check_unproven(RIG *rig)
{
    check_no_gps_time(rig);
    TEST_ASSERT(set_conf(rig, "time_source", "auto") == RIG_OK);
}


/* Sentences at first_ms and one and two seconds later: the third proves the
 * time. */
static void check_third_proves(RIG *rig, int64_t first_ms, int64_t ahead_ms,
                               int64_t host_offset_us)
{
    publish_at(rig, first_ms, ahead_ms);
    check_unproven(rig);
    publish_at(rig, first_ms + 1000, ahead_ms);
    check_unproven(rig);
    publish_at(rig, first_ms + 2000, ahead_ms);
    check_gps_time(rig, FIX_SECONDS * 1000LL + first_ms + 1000 + ahead_ms,
                   host_offset_us);
}


/* A slow receiver's second sentence of each second comes 660 ms after the
 * first: that one is late and nothing else. */
void test_time_two_a_second(void)
{
    RIG *rig = new_twice_marked_rig();

    for (int i = 0; i < 10; i++)
    {
        int64_t first_ms = 3000 + 1000 * (i / 2);

        fake_mono_ms = first_ms + 660 * (i % 2);
        publish_since(rig, fake_mono_ms, first_ms - 1000);
        check_gps_time(rig, FIX_SECONDS * 1000LL + fake_mono_ms - 1000,
                       -2310400);
    }

    TEST_CHECK(rig_cleanup(rig) == RIG_OK);
}


/* The first mark is the late sentence of a second, and the time begins late by
 * as much. The early ones that follow put it right. */
void test_time_late_sentence_first(void)
{
    RIG *rig = new_rig_with_clocks();

    TEST_ASSERT(set_conf(rig, "gps_pathname", NO_SUCH_GPS) == RIG_OK);

    for (int i = 1; i < 16; i++)
    {
        int64_t first_ms = 1000 + 1000 * (i / 2);

        fake_mono_ms = first_ms + 660 * (i % 2);
        publish_since(rig, fake_mono_ms, first_ms - 1000);

        /* the third early sentence came */
        if (i >= 6)
        {
            check_gps_time(rig, FIX_SECONDS * 1000LL + fake_mono_ms - 1000,
                           -2310400);
        }
    }

    TEST_CHECK(rig_cleanup(rig) == RIG_OK);
}


/* Hands over what a sentence received now tells, if it is a record. */
static void feed_sentence(RIG *rig, struct gps_nmea *nmea, const char *body)
{
    struct rig_position pos;
    char line[128];
    unsigned sum = 0;
    int ret;

    for (const char *p = body; *p != '\0'; p++)
    {
        sum ^= (unsigned char) *p;
    }

    snprintf(line, sizeof(line), "$%s*%02X", body, sum);
    ret = gps_nmea_feed_line(nmea, line, &pos);
    TEST_ASSERT_(ret >= 0, "%s: %d", line, ret);

    if (ret == 1)
    {
        gps_service_publish(rig_gps_service(rig), &pos, fake_mono_ms);
    }
}


/* GGA has no date, so that the first mark is the RMC that comes 660 ms later. */
void test_time_nmea_gga_first(void)
{
    RIG *rig = new_rig_with_clocks();
    struct gps_nmea nmea;

    TEST_ASSERT(set_conf(rig, "gps_pathname", NO_SUCH_GPS) == RIG_OK);
    gps_nmea_init(&nmea);

    for (int i = 0; i < 8; i++)
    {
        char body[100];

        fake_mono_ms = 1000 + 1000 * i;
        snprintf(body, sizeof(body), "GPGGA,1306%02d.00,4124.400,N,08139.259,W,"
                 "1,08,0.9,312.0,M,,M,,", 41 + i);
        feed_sentence(rig, &nmea, body);

        if (i == 0)
        {
            TEST_CHECK(get_time(rig).source == RIG_STREAM_TIME_SRC_HOST);
        }
        else if (i >= 3)
        {
            check_gps_time(rig, FIX_SECONDS * 1000LL + 1000 * i, -2310400);
        }

        fake_mono_ms += 660;
        snprintf(body, sizeof(body), "GPRMC,1306%02d.00,A,4124.400,N,08139.259,"
                 "W,0.00,,010127,,,A", 41 + i);
        feed_sentence(rig, &nmea, body);

        if (i >= 3)
        {
            check_gps_time(rig, FIX_SECONDS * 1000LL + 1000 * i + 660,
                           -2310400);
        }
    }

    TEST_CHECK(rig_cleanup(rig) == RIG_OK);
}


/* The computer slept for an hour, which a read finds at steady time 2050. */
static RIG *new_slept_rig(void)
{
    RIG *rig = new_twice_marked_rig();

    fake_wall_step_ms = HOUR_MS;
    fake_mono_ms = 2050;
    check_unproven(rig);
    return rig;
}


/* The computer slept: its clock ran on and the steady clock did not. */
void test_time_sleep(void)
{
    RIG *rig = new_slept_rig();

    check_third_proves(rig, 3000, HOUR_MS, -2310400);
    TEST_CHECK(rig_cleanup(rig) == RIG_OK);
}


/* What a server had sent before the sleep is read after it. */
void test_time_sleep_old_sentence(void)
{
    RIG *rig = new_twice_marked_rig();

    fake_wall_step_ms = HOUR_MS;
    publish_at(rig, 2100, 0);
    check_unproven(rig);
    TEST_CHECK(rig_cleanup(rig) == RIG_OK);
}


void test_time_sleep_burst(void)
{
    RIG *rig = new_slept_rig();

    for (int i = 0; i < 8; i++)
    {
        fake_mono_ms = 2100 + i;
        /* five with their own second, then three of one second */
        publish_since(rig, fake_mono_ms, 2000 + 1000 * (i < 5 ? i : 5));
        check_unproven(rig);
    }

    check_third_proves(rig, 3000, HOUR_MS, -2310400);
    TEST_CHECK(rig_cleanup(rig) == RIG_OK);
}


/* A slow receiver's second sentence of each second comes 660 ms after the
 * first. */
void test_time_sleep_two_a_second(void)
{
    RIG *rig = new_slept_rig();

    for (int i = 0; i < 8; i++)
    {
        int64_t first_ms = 3000 + 1000 * (i / 2);

        fake_mono_ms = first_ms + 660 * (i % 2);
        publish_since(rig, fake_mono_ms, first_ms - 1000 + HOUR_MS);

        if (i < 4)
        {
            check_unproven(rig);
        }
        else
        {
            check_gps_time(rig, FIX_SECONDS * 1000LL + fake_mono_ms - 1000
                           + HOUR_MS, -2310400);
        }
    }

    TEST_CHECK(rig_cleanup(rig) == RIG_OK);
}


/* A sentence that began before the sleep has a steady time from before it. */
void test_time_sleep_half_read_sentence(void)
{
    RIG *rig = new_twice_marked_rig();

    fake_wall_step_ms = HOUR_MS;
    fake_mono_ms = 2100;
    check_unproven(rig);
    publish_since(rig, 2050, 1050);
    check_third_proves(rig, 3000, HOUR_MS, -2310400);
    TEST_CHECK(rig_cleanup(rig) == RIG_OK);
}


void test_time_second_jump(void)
{
    RIG *rig = new_slept_rig();

    publish_at(rig, 3000, HOUR_MS);
    publish_at(rig, 4000, HOUR_MS);
    fake_wall_step_ms += HOUR_MS;
    fake_mono_ms = 4500;
    publish_at(rig, 5000, HOUR_MS);     /* this one finds the jump */
    check_unproven(rig);
    check_third_proves(rig, 6000, HOUR_MS, -2310400 - HOUR_MS * 1000LL);
    TEST_CHECK(rig_cleanup(rig) == RIG_OK);
}


static int count_jumps(enum rig_debug_level_e level, rig_ptr_t count,
                       const char *format, va_list ap)
{
    (void) level;
    (void) ap;
    *(int *) count += strstr(format, "the computer slept") != NULL;
    return RIG_OK;
}


void test_time_jump_is_found_once(void)
{
    RIG *rig = new_twice_marked_rig();
    enum rig_debug_level_e level;
    int count = 0;

    rig_get_debug(&level);
    rig_set_debug_callback(count_jumps, (rig_ptr_t) &count);
    rig_set_debug(RIG_DEBUG_VERBOSE);
    fake_wall_step_ms = HOUR_MS;
    fake_mono_ms = 2050;
    get_time(rig);
    check_third_proves(rig, 3000, HOUR_MS, -2310400);
    publish_at(rig, 6000, HOUR_MS);
    rig_set_debug(level);
    rig_set_debug_callback(NULL, NULL);
    TEST_CHECK_(count == 1, "%d jumps", count);
    TEST_CHECK(rig_cleanup(rig) == RIG_OK);
}


/* A reader of the clock without rig_get_time() gets no time either. */
void test_time_sleep_read_clock(void)
{
    RIG *rig = new_twice_marked_rig();
    struct gps_clock_reading r;

    fake_wall_step_ms = HOUR_MS;
    fake_mono_ms = 2100;
    TEST_CHECK(gps_service_read_clock(rig_gps_service(rig), &r, NULL) == 0);
    TEST_CHECK(rig_cleanup(rig) == RIG_OK);
}


/* Somebody set the computer's clock: that looks the same, and the GPS time
 * that comes back did not change with the step. */
void test_time_wall_clock_step(void)
{
    RIG *rig = new_twice_marked_rig();

    fake_wall_step_ms = -HOUR_MS;
    fake_mono_ms = 2500;
    check_host_answer(rig);
    check_third_proves(rig, 3000, 0, -2310400 + HOUR_MS * 1000LL);
    TEST_CHECK(rig_cleanup(rig) == RIG_OK);
}


/* A computer's clock that is being corrected slowly has not jumped. */
void test_time_wall_clock_slew(void)
{
    RIG *rig = new_twice_marked_rig();

    fake_wall_step_ms = 400;
    fake_mono_ms = 6000;
    check_gps_time(rig, FIX_SECONDS * 1000LL + 5000, -2310400 - 400 * 1000);

    fake_wall_step_ms = -500;
    check_gps_time(rig, FIX_SECONDS * 1000LL + 5000, -2310400 + 500 * 1000);
    fake_wall_step_ms = -501;
    check_host_answer(rig);
    TEST_CHECK(rig_cleanup(rig) == RIG_OK);
}


/* Each mark notes where the computer's clock is: a drift never adds up. */
void test_time_wall_clock_drift(void)
{
    RIG *rig = new_rig_with_clocks();

    TEST_ASSERT(set_conf(rig, "gps_pathname", NO_SUCH_GPS) == RIG_OK);

    for (int i = 0; i < 6; i++)
    {
        fake_wall_step_ms = 200 * i;
        publish_at(rig, 1000 + 1000 * i, 0);
        check_gps_time(rig, FIX_SECONDS * 1000LL + 1000 * i,
                       -2310400 - 200000 * i);
    }

    TEST_CHECK(rig_cleanup(rig) == RIG_OK);
}


/* Nobody read the time between the jump and the next sentence: that one finds
 * the jump, and was received no later than that. */
void test_time_mark_after_jump(void)
{
    RIG *rig = new_twice_marked_rig();

    fake_wall_step_ms = HOUR_MS;
    publish_at(rig, 3000, HOUR_MS);
    check_unproven(rig);
    check_third_proves(rig, 4000, HOUR_MS, -2310400);
    TEST_CHECK(rig_cleanup(rig) == RIG_OK);
}


/* What waited in a connection can still come after a change of its options. */
void test_time_new_source_after_jump(void)
{
    static const char *const options[][2] =
    {
        { "gps_source", "feed" },
        { "gps_pathname", "/nonexistent/other" }
    };

    for (size_t i = 0; i < sizeof(options) / sizeof(options[0]); i++)
    {
        RIG *rig = new_slept_rig();

        TEST_CASE(options[i][0]);
        TEST_ASSERT(set_conf(rig, options[i][0], options[i][1]) == RIG_OK);
        check_third_proves(rig, 3000, HOUR_MS, -2310400);
        TEST_CHECK(rig_cleanup(rig) == RIG_OK);
    }
}


void test_time_new_source_clears(void)
{
    RIG *rig = new_marked_rig();

    TEST_ASSERT(set_conf(rig, "gps_pathname", "/nonexistent/other") == RIG_OK);
    check_host_answer(rig);

    publish_fix(rig);
    check_gps_answer(rig);
    TEST_ASSERT(set_conf(rig, "gps_source", "none") == RIG_OK);
    check_host_answer(rig);

    /* and what a feed still sends gives no time */
    publish_fix(rig);
    check_host_answer(rig);
    TEST_CHECK(rig_cleanup(rig) == RIG_OK);
}


void test_time_survives_close(void)
{
    RIG *rig = new_rig_with_clocks();

    TEST_ASSERT(set_conf(rig, "gps_pathname", NO_SUCH_GPS) == RIG_OK);
    TEST_ASSERT(rig_open(rig) == RIG_OK);
    publish_fix(rig);
    TEST_CHECK(rig_close(rig) == RIG_OK);
    check_gps_answer(rig);
    TEST_CHECK(rig_cleanup(rig) == RIG_OK);

    /* never opened at all */
    rig = new_marked_rig();
    check_gps_answer(rig);
    TEST_CHECK(rig_cleanup(rig) == RIG_OK);
}


void test_time_options(void)
{
    static const struct
    {
        const char *name, *initial, *good, *bad[2];
    } options[] =
    {
        { "gps_time_offset_ms", "0", "-120", { "abc", "5001" } },
        { "time_source", "auto", "host", { "ntp", NULL } },
        { "gps_holdover_ms", "5000", "1000", { "999", NULL } },
        { "gps_withdraw_ms", "600000", "86400000", { "0", NULL } },
    };
    RIG *rig = new_rig();

    for (size_t i = 0; i < sizeof(options) / sizeof(options[0]); i++)
    {
        check_conf(rig, options[i].name, options[i].initial);
        TEST_CHECK_(set_conf(rig, options[i].name, options[i].good) == RIG_OK,
                    "%s=%s", options[i].name, options[i].good);
        check_conf(rig, options[i].name, options[i].good);

        for (int k = 0; k < 2 && options[i].bad[k] != NULL; k++)
        {
            TEST_CHECK_(set_conf(rig, options[i].name, options[i].bad[k])
                        == -RIG_EINVAL, "%s=%s is refused", options[i].name,
                        options[i].bad[k]);
            check_conf(rig, options[i].name, options[i].good);
        }
    }

    TEST_CHECK(rig_cleanup(rig) == RIG_OK);
}


static void *publish_often(void *arg)
{
    struct gps_service *svc = rig_gps_service((RIG *) arg);

    for (int i = 0; i < LOOPS; i++)
    {
        gps_service_publish(svc, &FIXT, rig_monotonic_ms());
    }

    return NULL;
}


/* Returns how many answers were not as they have to be. */
static void *read_often(void *arg)
{
    intptr_t wrong = 0;

    for (int i = 0; i < LOOPS; i++)
    {
        struct rig_time t;

        wrong += rig_get_time((RIG *) arg, &t) != RIG_OK
                 || (t.source != RIG_STREAM_TIME_SRC_HOST
                     && t.source != RIG_STREAM_TIME_SRC_GPS);
    }

    return (void *) wrong;
}


void test_time_two_threads(void)
{
    RIG *rig = new_rig();
    pthread_t publisher, reader;
    void *wrong;

    TEST_ASSERT(set_conf(rig, "gps_pathname", NO_SUCH_GPS) == RIG_OK);
    TEST_ASSERT(pthread_create(&publisher, NULL, publish_often, rig) == 0);
    TEST_ASSERT(pthread_create(&reader, NULL, read_often, rig) == 0);
    TEST_ASSERT(pthread_join(publisher, NULL) == 0);
    TEST_ASSERT(pthread_join(reader, &wrong) == 0);
    TEST_CHECK_(wrong == NULL, "%d wrong answers", (int)(intptr_t) wrong);
    TEST_CHECK(get_time(rig).source == RIG_STREAM_TIME_SRC_GPS);
    TEST_CHECK(rig_cleanup(rig) == RIG_OK);
}


TEST_LIST =
{
    { "time_null_args", test_time_null_args },
    { "time_host_by_default", test_time_host_by_default },
    { "time_real_clocks", test_time_real_clocks },
    { "time_from_mark", test_time_from_mark },
    { "time_from_radio_mark", test_time_from_radio_mark },
    { "time_read_clock", test_time_read_clock },
    { "time_gps_only", test_time_gps_only },
    { "time_host_only", test_time_host_only },
    { "time_no_mark_without_fix", test_time_no_mark_without_fix },
    { "time_mark_needs_feed_source", test_time_mark_needs_feed_source },
    { "time_limits", test_time_limits },
    { "time_holdover_withdraw", test_time_holdover_withdraw },
    { "time_offset_option", test_time_offset_option },
    { "time_two_a_second", test_time_two_a_second },
    { "time_late_sentence_first", test_time_late_sentence_first },
    { "time_nmea_gga_first", test_time_nmea_gga_first },
    { "time_sleep", test_time_sleep },
    { "time_sleep_old_sentence", test_time_sleep_old_sentence },
    { "time_sleep_burst", test_time_sleep_burst },
    { "time_sleep_two_a_second", test_time_sleep_two_a_second },
    { "time_sleep_half_read_sentence", test_time_sleep_half_read_sentence },
    { "time_second_jump", test_time_second_jump },
    { "time_jump_is_found_once", test_time_jump_is_found_once },
    { "time_sleep_read_clock", test_time_sleep_read_clock },
    { "time_wall_clock_step", test_time_wall_clock_step },
    { "time_wall_clock_slew", test_time_wall_clock_slew },
    { "time_wall_clock_drift", test_time_wall_clock_drift },
    { "time_mark_after_jump", test_time_mark_after_jump },
    { "time_new_source_after_jump", test_time_new_source_after_jump },
    { "time_new_source_clears", test_time_new_source_clears },
    { "time_survives_close", test_time_survives_close },
    { "time_options", test_time_options },
    { "time_two_threads", test_time_two_threads },
    { NULL, NULL }
};
