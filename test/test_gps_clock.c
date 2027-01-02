/*
 *  Hamlib GPS clock tests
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

/* Unit tests for the pairing of GPS time marks with the steady clock. */

#include "hamlib/config.h"

#include "acutest.h"

#include <stdint.h>

#include "hamlib/rig.h"
#include "gps_clock.h"

#define U       1798808801000LL     /* 2027-01-01T13:06:41Z */
#define LOCKED    RIG_STREAM_TIME_FLAG_LOCKED
#define HOLDOVER  RIG_STREAM_TIME_FLAG_HOLDOVER

static const struct gps_clock_params P = { 0, 5000, 600000 };


/* Hands over a mark and checks what became of it. */
static void mark_as(struct gps_clock *c, int64_t utc_ms, int64_t mono_ms,
                    uint8_t label, uint32_t uncertainty_ms, int expected)
{
    int result = gps_clock_mark(c, utc_ms, mono_ms, label, uncertainty_ms);

    TEST_CHECK_(result == expected, "mark at %lld: %d, expected %d",
                (long long) mono_ms, result, expected);
}


static void mark(struct gps_clock *c, int64_t utc_ms, int64_t mono_ms,
                 int expected)
{
    mark_as(c, utc_ms, mono_ms, RIG_STREAM_TIME_SRC_GPS, 500, expected);
}


/* Reads the clock, which must have a time, and checks the time. */
static struct gps_clock_reading read_utc(const struct gps_clock *c,
        int64_t now_ms, int64_t expected_utc_ms)
{
    struct gps_clock_reading r = { 0 };

    TEST_ASSERT_(gps_clock_read(c, now_ms, &P, &r) == 1, "no time at %lld",
                 (long long) now_ms);
    TEST_CHECK_(r.utc_ms == expected_utc_ms, "at %lld: U%+lld, expected U%+lld",
                (long long) now_ms, (long long)(r.utc_ms - U),
                (long long)(expected_utc_ms - U));
    return r;
}


static void check_flags(const struct gps_clock_reading *r, int expected)
{
    TEST_CHECK_(r->flags == expected, "flags %d, expected %d", r->flags,
                expected);
}


static void test_no_mark(void)
{
    struct gps_clock c;
    struct gps_clock_reading r;

    gps_clock_init(&c);
    TEST_CHECK(gps_clock_read(&c, 1000, &P, &r) == 0);
}


static void test_one_mark(void)
{
    struct gps_clock c;
    struct gps_clock_reading r;

    gps_clock_init(&c);
    mark(&c, U, 1000, GPS_CLOCK_MARK_TAKEN);
    r = read_utc(&c, 1380, U + 380);
    TEST_CHECK(r.age_ms == 380);
    check_flags(&r, LOCKED);
    TEST_CHECK(r.label == RIG_STREAM_TIME_SRC_GPS);
    TEST_CHECK(r.uncertainty_ms == 500);
}


static void test_least_late_wins(void)
{
    struct gps_clock c;

    gps_clock_init(&c);
    mark(&c, U, 1000, GPS_CLOCK_MARK_TAKEN);
    mark(&c, U + 1000, 2100, GPS_CLOCK_MARK_TAKEN);
    mark(&c, U + 2000, 3040, GPS_CLOCK_MARK_TAKEN);
    read_utc(&c, 3040, U + 2040);
    mark(&c, U + 3000, 3990, GPS_CLOCK_MARK_TAKEN);
    read_utc(&c, 3990, U + 3000);
}


static void test_window(void)
{
    struct gps_clock c;

    gps_clock_init(&c);
    mark(&c, U, 1000, GPS_CLOCK_MARK_TAKEN);

    for (int k = 1; k <= 59; k++)
    {
        mark(&c, U + k * 1000, 1100 + k * 1000, GPS_CLOCK_MARK_TAKEN);
    }

    read_utc(&c, 60100, U + 59100);

    /* the first mark leaves the window */
    mark(&c, U + 60000, 61100, GPS_CLOCK_MARK_TAKEN);
    read_utc(&c, 61100, U + 60000);
}


/* A second keeps only its best mark, so its second best leaves with it. */
static void test_window_keeps_one_per_second(void)
{
    struct gps_clock c;

    gps_clock_init(&c);
    mark(&c, U + 10, 1000, GPS_CLOCK_MARK_TAKEN);
    mark(&c, U + 909, 1900, GPS_CLOCK_MARK_TAKEN);

    for (int mono = 2500; mono <= 60500; mono += 1000)
    {
        mark(&c, U + mono - 1000, mono, GPS_CLOCK_MARK_TAKEN);
    }

    read_utc(&c, 60500, U + 59510);
    mark(&c, U + 60500, 61500, GPS_CLOCK_MARK_TAKEN);
    read_utc(&c, 61500, U + 60500);
}


static void test_boundary(void)
{
    struct gps_clock c;

    gps_clock_init(&c);
    mark(&c, U, 1000, GPS_CLOCK_MARK_TAKEN);
    mark(&c, U + 1000, 2500, GPS_CLOCK_MARK_TAKEN);

    gps_clock_init(&c);
    mark(&c, U, 1000, GPS_CLOCK_MARK_TAKEN);
    mark(&c, U + 1000, 2501, GPS_CLOCK_MARK_ASIDE);
}


static void test_offset(void)
{
    struct gps_clock c;
    struct gps_clock_params p = P;
    struct gps_clock_reading r = { 0 };

    gps_clock_init(&c);
    mark(&c, U, 1000, GPS_CLOCK_MARK_TAKEN);
    p.offset_ms = 250;
    TEST_CHECK(gps_clock_read(&c, 1380, &p, &r) == 1);
    TEST_CHECK(r.utc_ms == U + 630);
    p.offset_ms = -250;
    TEST_CHECK(gps_clock_read(&c, 1380, &p, &r) == 1);
    TEST_CHECK(r.utc_ms == U + 130);
}


static void test_holdover_withdraw(void)
{
    struct gps_clock c;
    struct gps_clock_reading r;

    gps_clock_init(&c);
    mark(&c, U, 1000, GPS_CLOCK_MARK_TAKEN);
    r = read_utc(&c, 5999, U + 4999);
    check_flags(&r, LOCKED);
    r = read_utc(&c, 6000, U + 5000);
    check_flags(&r, HOLDOVER);
    TEST_CHECK(gps_clock_read(&c, 600999, &P, &r) == 1);
    TEST_CHECK(gps_clock_read(&c, 601000, &P, &r) == 0);
}


static void test_uncertainty(void)
{
    struct gps_clock c;
    struct gps_clock_reading r;

    gps_clock_init(&c);
    mark(&c, U, 1000, GPS_CLOCK_MARK_TAKEN);
    r = read_utc(&c, 21000, U + 20000);
    TEST_CHECK_(r.uncertainty_ms == 501, "%u", (unsigned) r.uncertainty_ms);
    r = read_utc(&c, 600999, U + 599999);
    TEST_CHECK_(r.uncertainty_ms == 529, "%u", (unsigned) r.uncertainty_ms);
}


/* An inserted leap second, with second 60 counted as 59. */
static void test_aside_then_step(void)
{
    struct gps_clock c;
    struct gps_clock_reading r;

    gps_clock_init(&c);
    mark(&c, U, 1000, GPS_CLOCK_MARK_TAKEN);
    mark(&c, U + 1000, 2000, GPS_CLOCK_MARK_TAKEN);
    mark(&c, U + 1000, 3000, GPS_CLOCK_MARK_IGNORED);   /* only late so far */
    r = read_utc(&c, 3000, U + 2000);
    check_flags(&r, LOCKED);
    mark(&c, U + 2000, 4000, GPS_CLOCK_MARK_ASIDE);
    r = read_utc(&c, 4000, U + 3000);
    check_flags(&r, HOLDOVER);
    mark(&c, U + 3000, 5000, GPS_CLOCK_MARK_ASIDE);
    mark(&c, U + 4000, 6000, GPS_CLOCK_MARK_STEP);
    r = read_utc(&c, 6000, U + 4000);
    check_flags(&r, LOCKED);
    TEST_CHECK(r.age_ms == 0);
}


static void test_single_outlier(void)
{
    struct gps_clock c;
    struct gps_clock_reading r;

    gps_clock_init(&c);
    mark(&c, U, 1000, GPS_CLOCK_MARK_TAKEN);
    mark(&c, U + 5000, 2000, GPS_CLOCK_MARK_ASIDE);
    mark(&c, U + 2000, 3000, GPS_CLOCK_MARK_TAKEN);
    r = read_utc(&c, 3000, U + 2000);
    check_flags(&r, HOLDOVER);      /* it may be this one that is late */
    mark(&c, U + 4000, 5000, GPS_CLOCK_MARK_TAKEN);
    r = read_utc(&c, 5000, U + 4000);
    check_flags(&r, LOCKED);
}


static void test_outliers_disagree(void)
{
    struct gps_clock c;
    struct gps_clock_reading r;

    gps_clock_init(&c);
    mark(&c, U, 1000, GPS_CLOCK_MARK_TAKEN);
    mark(&c, U + 5000, 2000, GPS_CLOCK_MARK_ASIDE);
    mark(&c, U + 9000, 3000, GPS_CLOCK_MARK_ASIDE);
    mark(&c, U + 6000, 4000, GPS_CLOCK_MARK_IGNORED);   /* later than that */
    mark(&c, U + 4000, 5000, GPS_CLOCK_MARK_TAKEN);
    r = read_utc(&c, 5000, U + 4000);
    check_flags(&r, HOLDOVER);
    mark(&c, U + 5000, 6000, GPS_CLOCK_MARK_TAKEN);
    r = read_utc(&c, 6000, U + 5000);
    check_flags(&r, LOCKED);

    /* the last three agree, the one before them does not */
    gps_clock_init(&c);
    mark(&c, U, 1000, GPS_CLOCK_MARK_TAKEN);
    mark(&c, U + 5000, 2000, GPS_CLOCK_MARK_ASIDE);
    mark(&c, U + 9000, 3000, GPS_CLOCK_MARK_ASIDE);
    mark(&c, U + 10000, 4000, GPS_CLOCK_MARK_ASIDE);
    mark(&c, U + 11000, 5000, GPS_CLOCK_MARK_STEP);

    /* the same with an early one before them, which is given 3000 ms */
    gps_clock_init(&c);
    mark(&c, U, 1000, GPS_CLOCK_MARK_TAKEN);
    mark(&c, U + 9000, 2000, GPS_CLOCK_MARK_ASIDE);
    mark(&c, U + 5000, 3000, GPS_CLOCK_MARK_IGNORED);
    mark(&c, U + 6999, 4999, GPS_CLOCK_MARK_IGNORED);
    mark(&c, U + 7000, 5000, GPS_CLOCK_MARK_ASIDE);
    mark(&c, U + 8000, 6000, GPS_CLOCK_MARK_ASIDE);
    mark(&c, U + 9000, 7000, GPS_CLOCK_MARK_STEP);
}


/* The computer slept for an hour while its steady clock stood still. */
static void test_sleep_step(void)
{
    struct gps_clock c;
    struct gps_clock_reading r;

    gps_clock_init(&c);
    mark(&c, U, 1000, GPS_CLOCK_MARK_TAKEN);
    mark(&c, U + 1000, 2000, GPS_CLOCK_MARK_TAKEN);
    mark(&c, U + 3602000, 3000, GPS_CLOCK_MARK_ASIDE);
    r = read_utc(&c, 3000, U + 2000);
    check_flags(&r, HOLDOVER);
    mark(&c, U + 3603000, 4000, GPS_CLOCK_MARK_ASIDE);
    mark(&c, U + 3604000, 5000, GPS_CLOCK_MARK_STEP);
    r = read_utc(&c, 5000, U + 3604000);
    check_flags(&r, LOCKED);
}


/* A clock with marks that agree at steady times 1000, 2000 and 3000. */
static void pair(struct gps_clock *c)
{
    gps_clock_init(c);

    for (int i = 0; i < 3; i++)
    {
        mark(c, U + 1000 * i, 1000 + 1000 * i, GPS_CLOCK_MARK_TAKEN);
    }
}


/* Hands over the time U + since_ms and checks what became of it, the time then
 * told, which is ahead_ms of what pair() gave, and its flags. */
static void mark_and_read(struct gps_clock *c, int64_t since_ms,
                          int64_t mono_ms, int expected, int ahead_ms,
                          int flags)
{
    struct gps_clock_reading r;

    mark(c, U + since_ms, mono_ms, expected);
    r = read_utc(c, mono_ms, U + mono_ms - 1000 + ahead_ms);
    check_flags(&r, flags);
}


/* The second sentence of each second comes 660 ms after the first. */
static void test_late_sentences(void)
{
    struct gps_clock c;

    pair(&c);

    for (int i = 3; i < 8; i++)
    {
        int64_t ms = 1000 * i;

        mark_and_read(&c, ms, 1000 + ms, GPS_CLOCK_MARK_TAKEN, 0, LOCKED);
        mark_and_read(&c, ms, 1660 + ms, GPS_CLOCK_MARK_IGNORED, 0, LOCKED);
    }
}


/* The first mark is the late one of a second, as with a receiver whose first
 * sentence has no date. The early ones come as a step ahead. */
static void test_late_sentence_first(void)
{
    static const int apart_ms[] = { 501, 660, 860 };

    for (size_t k = 0; k < sizeof(apart_ms) / sizeof(apart_ms[0]); k++)
    {
        struct gps_clock c;
        int apart = apart_ms[k];

        TEST_CASE_("%d ms apart", apart);
        gps_clock_init(&c);
        mark_and_read(&c, 0, 1000 + apart, GPS_CLOCK_MARK_TAKEN, -apart,
                      LOCKED);

        for (int i = 1; i <= 6; i++)
        {
            int64_t ms = 1000 * i;
            int is_before = i < 3;

            mark_and_read(&c, ms, 1000 + ms, is_before ? GPS_CLOCK_MARK_ASIDE
                          : i == 3 ? GPS_CLOCK_MARK_STEP : GPS_CLOCK_MARK_TAKEN,
                          is_before ? -apart : 0,
                          is_before ? HOLDOVER : LOCKED);
            mark_and_read(&c, ms, 1000 + ms + apart, is_before
                          ? GPS_CLOCK_MARK_TAKEN : GPS_CLOCK_MARK_IGNORED,
                          is_before ? -apart : 0,
                          is_before ? HOLDOVER : LOCKED);
        }
    }
}


/* A late mark is passed over for 1500 ms after the last one taken. */
static void test_late_limit(void)
{
    struct gps_clock c;

    pair(&c);
    mark_and_read(&c, 2799, 4499, GPS_CLOCK_MARK_IGNORED, 0, LOCKED);

    pair(&c);
    mark_and_read(&c, 2800, 4500, GPS_CLOCK_MARK_ASIDE, 0, HOLDOVER);
}


static void test_less_late_is_set_aside(void)
{
    struct gps_clock c;

    pair(&c);
    mark_and_read(&c, 3700, 4000, GPS_CLOCK_MARK_ASIDE, 0, HOLDOVER);
}


static void test_step_back(void)
{
    struct gps_clock c;

    pair(&c);
    mark_and_read(&c, 1000, 4000, GPS_CLOCK_MARK_IGNORED, 0, LOCKED);
    mark_and_read(&c, 2000, 5000, GPS_CLOCK_MARK_ASIDE, 0, HOLDOVER);
    mark_and_read(&c, 3000, 6000, GPS_CLOCK_MARK_ASIDE, 0, HOLDOVER);
    mark_and_read(&c, 4000, 7000, GPS_CLOCK_MARK_STEP, -2000, LOCKED);
}


static void test_step_ahead_two_a_second(void)
{
    struct gps_clock c;

    pair(&c);
    mark_and_read(&c, 2000, 3660, GPS_CLOCK_MARK_IGNORED, 0, LOCKED);
    mark_and_read(&c, 5000, 4000, GPS_CLOCK_MARK_ASIDE, 0, HOLDOVER);
    mark_and_read(&c, 5000, 4660, GPS_CLOCK_MARK_IGNORED, 0, HOLDOVER);
    mark_and_read(&c, 6000, 5000, GPS_CLOCK_MARK_ASIDE, 0, HOLDOVER);
    mark_and_read(&c, 6000, 5660, GPS_CLOCK_MARK_IGNORED, 0, HOLDOVER);
    mark_and_read(&c, 7000, 6000, GPS_CLOCK_MARK_STEP, 2000, LOCKED);
    mark_and_read(&c, 7000, 6660, GPS_CLOCK_MARK_IGNORED, 2000, LOCKED);
}


/* The late sentences of the new time agree with the old one and are taken. */
static void test_small_step_ahead_two_a_second(void)
{
    struct gps_clock c;

    pair(&c);
    mark_and_read(&c, 2000, 3660, GPS_CLOCK_MARK_IGNORED, 0, LOCKED);
    mark_and_read(&c, 3900, 4000, GPS_CLOCK_MARK_ASIDE, 0, HOLDOVER);
    mark_and_read(&c, 3900, 4660, GPS_CLOCK_MARK_TAKEN, 240, HOLDOVER);
    mark_and_read(&c, 4900, 5000, GPS_CLOCK_MARK_ASIDE, 240, HOLDOVER);
    mark_and_read(&c, 4900, 5660, GPS_CLOCK_MARK_TAKEN, 240, HOLDOVER);
    mark_and_read(&c, 5900, 6000, GPS_CLOCK_MARK_STEP, 900, LOCKED);
    mark_and_read(&c, 5900, 6660, GPS_CLOCK_MARK_IGNORED, 900, LOCKED);
}


/* It costs 3000 ms of holdover and never moves the time. */
static void test_one_early_mark(void)
{
    struct gps_clock c;

    pair(&c);
    mark_and_read(&c, 5000, 4000, GPS_CLOCK_MARK_ASIDE, 0, HOLDOVER);
    mark_and_read(&c, 4000, 5000, GPS_CLOCK_MARK_TAKEN, 0, HOLDOVER);
    mark_and_read(&c, 5000, 6000, GPS_CLOCK_MARK_TAKEN, 0, HOLDOVER);
    mark_and_read(&c, 5999, 6999, GPS_CLOCK_MARK_TAKEN, 0, HOLDOVER);
    mark_and_read(&c, 6000, 7000, GPS_CLOCK_MARK_TAKEN, 0, LOCKED);
}


/* A mark that is taken and less late than the row ends it. */
static void test_taken_ends_late_row(void)
{
    struct gps_clock c;

    pair(&c);
    mark_and_read(&c, 2800, 4500, GPS_CLOCK_MARK_ASIDE, 0, HOLDOVER);
    mark_and_read(&c, 3800, 5500, GPS_CLOCK_MARK_ASIDE, 0, HOLDOVER);
    mark_and_read(&c, 5000, 6000, GPS_CLOCK_MARK_TAKEN, 0, LOCKED);
}


/* The first mark set aside is a late one. It leaves the row with the first
 * early one, so that those need not come at the same millisecond. */
static void test_step_back_two_a_second(void)
{
    static const int jitter_ms[] = { 0, 10 };

    for (int i = 0; i < 2; i++)
    {
        struct gps_clock c;
        int j = jitter_ms[i];

        TEST_CASE_("%d ms of jitter", j);
        pair(&c);
        mark_and_read(&c, 2000, 3660, GPS_CLOCK_MARK_IGNORED, 0, LOCKED);
        mark_and_read(&c, 1000, 4000, GPS_CLOCK_MARK_IGNORED, 0, LOCKED);
        mark_and_read(&c, 1000, 4660, GPS_CLOCK_MARK_ASIDE, 0, HOLDOVER);
        mark_and_read(&c, 2000, 5000, GPS_CLOCK_MARK_ASIDE, 0, HOLDOVER);
        mark_and_read(&c, 2000, 5660, GPS_CLOCK_MARK_IGNORED, 0, HOLDOVER);
        mark_and_read(&c, 3000, 6000 + j, GPS_CLOCK_MARK_ASIDE, 0, HOLDOVER);
        mark_and_read(&c, 3000, 6660, GPS_CLOCK_MARK_IGNORED, 0, HOLDOVER);
        mark_and_read(&c, 4000, 7000 + j, GPS_CLOCK_MARK_STEP, -2000, LOCKED);
    }
}


static void test_restart_after_silence(void)
{
    struct gps_clock c;

    gps_clock_init(&c);
    mark(&c, U, 1000, GPS_CLOCK_MARK_TAKEN);
    mark(&c, U + 97000, 91000, GPS_CLOCK_MARK_TAKEN);
    read_utc(&c, 91000, U + 97000);
}


static void test_out_of_order(void)
{
    struct gps_clock c;

    gps_clock_init(&c);
    mark(&c, U, 2000, GPS_CLOCK_MARK_TAKEN);
    mark(&c, U - 500, 1500, GPS_CLOCK_MARK_IGNORED);
    read_utc(&c, 2000, U);
}


/* Marks count in the order they arrive, also against steady time: one that is
 * taken is later than the row, until that is 3000 ms old. */
static void test_taken_ends_row(void)
{
    struct gps_clock c;
    struct gps_clock_reading r;

    gps_clock_init(&c);
    mark(&c, U, 1000, GPS_CLOCK_MARK_TAKEN);
    mark(&c, U + 9000, 5000, GPS_CLOCK_MARK_ASIDE);
    mark(&c, U + 2000, 3000, GPS_CLOCK_MARK_TAKEN);
    r = read_utc(&c, 3000, U + 2000);
    check_flags(&r, HOLDOVER);
    mark(&c, U + 7000, 8000, GPS_CLOCK_MARK_TAKEN);
    r = read_utc(&c, 8000, U + 7000);
    check_flags(&r, LOCKED);
}


/* A receiver whose date is one or two times 1024 weeks back. */
static void test_rollover(void)
{
    struct gps_clock c;

    gps_clock_init(&c);
    mark(&c, U - 619315200000LL, 1000, GPS_CLOCK_MARK_TAKEN);
    read_utc(&c, 1000, U);

    gps_clock_init(&c);
    mark(&c, U - 2 * 619315200000LL, 1000, GPS_CLOCK_MARK_TAKEN);
    read_utc(&c, 1000, U);
}


/* A clock that had a mark and was told at steady time 2000 to trust none. */
static void distrust(struct gps_clock *c)
{
    gps_clock_init(c);
    mark(c, U, 1000, GPS_CLOCK_MARK_TAKEN);
    gps_clock_distrust(c, 2000);
}


static void check_no_time(const struct gps_clock *c, int64_t now_ms)
{
    struct gps_clock_reading r;

    TEST_CHECK_(gps_clock_read(c, now_ms, &P, &r) == 0, "a time at %lld",
                (long long) now_ms);
}


/* Three candidates at least 500 ms apart that agree prove the time. */
static void test_distrust(void)
{
    struct gps_clock c;
    struct gps_clock_reading r;

    distrust(&c);
    check_no_time(&c, 2000);
    mark(&c, U + 1000, 2000, GPS_CLOCK_MARK_IGNORED);   /* not later */
    mark(&c, U + 1001, 2001, GPS_CLOCK_MARK_ASIDE);
    mark(&c, U + 1500, 2500, GPS_CLOCK_MARK_ASIDE);     /* 499 ms: no count */
    mark(&c, U + 1501, 2501, GPS_CLOCK_MARK_ASIDE);
    mark(&c, U + 2000, 3000, GPS_CLOCK_MARK_ASIDE);
    check_no_time(&c, 3000);
    mark(&c, U + 2001, 3001, GPS_CLOCK_MARK_STEP);
    r = read_utc(&c, 3001, U + 2001);
    check_flags(&r, LOCKED);

    /* and from there on it is as ever */
    mark(&c, U + 3000, 4000, GPS_CLOCK_MARK_TAKEN);
}


/* The candidates of a row are at most 500 ms apart in what they tell. */
static void test_distrust_disagree(void)
{
    struct gps_clock c;

    distrust(&c);
    mark(&c, U, 3000, GPS_CLOCK_MARK_ASIDE);
    mark(&c, U + 750, 4000, GPS_CLOCK_MARK_ASIDE);
    mark(&c, U + 2251, 5000, GPS_CLOCK_MARK_ASIDE);     /* 501: a new row */
    mark(&c, U + 3251, 6000, GPS_CLOCK_MARK_ASIDE);
    check_no_time(&c, 6000);
    mark(&c, U + 3751, 7000, GPS_CLOCK_MARK_STEP);      /* 500 */
    read_utc(&c, 7000, U + 4251);
}


/* Two sentences of each second from steady time 3000 on, the second of them
 * apart_ms late. The first mark given is the late one if late_first. The time
 * is proven by the early one of second proving_s. */
static void check_two_a_second(int apart_ms, int late_first, int proving_s)
{
    struct gps_clock c;

    TEST_CASE_("%d ms apart, %s first", apart_ms, late_first ? "late" : "early");
    distrust(&c);

    for (int i = 0; i < 5; i++)
    {
        int64_t ms = 1000 * i;

        if (i > 0 || !late_first)
        {
            mark(&c, U + ms, 3000 + ms,
                 i + 1 < proving_s ? GPS_CLOCK_MARK_ASIDE
                 : i + 1 == proving_s ? GPS_CLOCK_MARK_STEP
                 : GPS_CLOCK_MARK_TAKEN);
        }

        mark(&c, U + ms, 3000 + ms + apart_ms, i + 1 < proving_s
             ? GPS_CLOCK_MARK_ASIDE : GPS_CLOCK_MARK_IGNORED);

        if (i + 1 < proving_s)
        {
            check_no_time(&c, 3000 + ms + apart_ms);
        }
        else
        {
            read_utc(&c, 3000 + ms + apart_ms, U + ms + apart_ms);
        }
    }
}


static void test_distrust_two_a_second(void)
{
    static const int apart_ms[] = { 501, 660, 860 };

    for (size_t i = 0; i < sizeof(apart_ms) / sizeof(apart_ms[0]); i++)
    {
        check_two_a_second(apart_ms[i], 0, 3);
        check_two_a_second(apart_ms[i], 1, 4);
    }
}


/* What waited during a sleep of 300 s is later than what comes live. */
static void test_distrust_old_burst(void)
{
    struct gps_clock c;

    distrust(&c);

    for (int i = 0; i < 5; i++)
    {
        mark(&c, U + 1000 * i, 2100 + i, GPS_CLOCK_MARK_ASIDE);
    }

    mark(&c, U + 300000, 3000, GPS_CLOCK_MARK_ASIDE);
    mark(&c, U + 301000, 4000, GPS_CLOCK_MARK_ASIDE);
    check_no_time(&c, 4000);
    mark(&c, U + 302000, 5000, GPS_CLOCK_MARK_STEP);
    read_utc(&c, 5000, U + 302000);
}


/* A row that began 2000 ms early holds the true marks up for 3000 ms only. */
static void test_distrust_early_row(void)
{
    struct gps_clock c;

    distrust(&c);
    mark(&c, U + 2000, 3000, GPS_CLOCK_MARK_ASIDE);
    mark(&c, U + 1000, 4000, GPS_CLOCK_MARK_ASIDE);
    mark(&c, U + 2000, 5000, GPS_CLOCK_MARK_ASIDE);
    mark(&c, U + 2999, 5999, GPS_CLOCK_MARK_ASIDE);     /* passed over */
    mark(&c, U + 3000, 6000, GPS_CLOCK_MARK_ASIDE);     /* a new row */
    mark(&c, U + 4000, 7000, GPS_CLOCK_MARK_ASIDE);
    check_no_time(&c, 7000);
    mark(&c, U + 5000, 8000, GPS_CLOCK_MARK_STEP);
    read_utc(&c, 8000, U + 5000);
}


static void test_distrust_passed_over(void)
{
    struct gps_clock c;

    distrust(&c);
    mark(&c, U, 3000, GPS_CLOCK_MARK_ASIDE);
    mark(&c, U + 1000, 4000, GPS_CLOCK_MARK_ASIDE);
    mark(&c, U + 700, 4300, GPS_CLOCK_MARK_ASIDE);      /* 600 ms later */
    check_no_time(&c, 4300);
    mark(&c, U + 1500, 4500, GPS_CLOCK_MARK_STEP);
    read_utc(&c, 4500, U + 1500);
}


/* To drop every mark is no reason to trust a single one again. */
static void test_distrust_clear(void)
{
    struct gps_clock c;

    distrust(&c);
    mark(&c, U, 3000, GPS_CLOCK_MARK_ASIDE);
    mark(&c, U + 1000, 4000, GPS_CLOCK_MARK_ASIDE);
    gps_clock_clear(&c);
    mark(&c, U - 1000, 2000, GPS_CLOCK_MARK_IGNORED);
    mark(&c, U + 2000, 5000, GPS_CLOCK_MARK_ASIDE);
    mark(&c, U + 3000, 6000, GPS_CLOCK_MARK_ASIDE);
    mark(&c, U + 4000, 7000, GPS_CLOCK_MARK_STEP);

    gps_clock_clear(&c);
    check_no_time(&c, 7000);
    mark(&c, U, 8000, GPS_CLOCK_MARK_TAKEN);
}


static void test_distrust_again(void)
{
    struct gps_clock c;

    distrust(&c);
    mark(&c, U, 3000, GPS_CLOCK_MARK_ASIDE);
    mark(&c, U + 1000, 4000, GPS_CLOCK_MARK_ASIDE);
    gps_clock_distrust(&c, 4500);
    mark(&c, U + 1400, 4400, GPS_CLOCK_MARK_IGNORED);
    mark(&c, U + 2000, 5000, GPS_CLOCK_MARK_ASIDE);
    mark(&c, U + 3000, 6000, GPS_CLOCK_MARK_ASIDE);
    check_no_time(&c, 6000);
    mark(&c, U + 4000, 7000, GPS_CLOCK_MARK_STEP);
}


/* A row has one label, as everything else here. */
static void test_distrust_label(void)
{
    struct gps_clock c;

    distrust(&c);
    mark(&c, U, 3000, GPS_CLOCK_MARK_ASIDE);
    mark(&c, U + 1000, 4000, GPS_CLOCK_MARK_ASIDE);
    mark_as(&c, U + 2000, 5000, RIG_STREAM_TIME_SRC_RADIO, 500,
            GPS_CLOCK_MARK_ASIDE);
    mark(&c, U + 3000, 6000, GPS_CLOCK_MARK_ASIDE);
    check_no_time(&c, 6000);
}


/* Only times of the years 1970 to 9999 are marks. */
static void test_time_limits(void)
{
    static const struct
    {
        int64_t utc_ms;
        int expected;
    } rows[] =
    {
        { INT64_MIN, GPS_CLOCK_MARK_IGNORED },
        { -1, GPS_CLOCK_MARK_IGNORED },
        { 0, GPS_CLOCK_MARK_TAKEN },
        { 253402300799999LL, GPS_CLOCK_MARK_TAKEN },
        { 253402300800000LL, GPS_CLOCK_MARK_IGNORED },
        { INT64_MAX, GPS_CLOCK_MARK_IGNORED },
    };

    for (size_t i = 0; i < sizeof(rows) / sizeof(rows[0]); i++)
    {
        struct gps_clock c;
        struct gps_clock_reading r;

        gps_clock_init(&c);
        TEST_CASE_("%lld", (long long) rows[i].utc_ms);
        mark(&c, rows[i].utc_ms, 1000, rows[i].expected);
        TEST_CHECK(gps_clock_read(&c, 1000, &P, &r)
                   == (rows[i].expected == GPS_CLOCK_MARK_TAKEN));
    }
}


static void test_radio_label(void)
{
    struct gps_clock c;
    struct gps_clock_reading r;

    gps_clock_init(&c);
    TEST_CHECK(gps_clock_mark(&c, U, 1000, RIG_STREAM_TIME_SRC_RADIO, 500)
               == GPS_CLOCK_MARK_TAKEN);
    r = read_utc(&c, 1380, U + 380);
    TEST_CHECK(r.label == RIG_STREAM_TIME_SRC_RADIO);
    check_flags(&r, 0);
    r = read_utc(&c, 6000, U + 5000);
    check_flags(&r, HOLDOVER);
}


/* The limit holds on the early side as on the late one. */
static void test_early_boundary(void)
{
    struct gps_clock c;

    gps_clock_init(&c);
    mark(&c, U, 1000, GPS_CLOCK_MARK_TAKEN);
    mark(&c, U + 1500, 2000, GPS_CLOCK_MARK_TAKEN);
    read_utc(&c, 2000, U + 1500);

    gps_clock_init(&c);
    mark(&c, U, 1000, GPS_CLOCK_MARK_TAKEN);
    mark(&c, U + 1501, 2000, GPS_CLOCK_MARK_ASIDE);
    read_utc(&c, 2000, U + 1000);
}


/* A step needs three marks within 500 ms and starts with all of them. */
static void test_step_spread(void)
{
    struct gps_clock c;

    gps_clock_init(&c);
    mark(&c, U, 1000, GPS_CLOCK_MARK_TAKEN);
    mark(&c, U + 5500, 2000, GPS_CLOCK_MARK_ASIDE);
    mark(&c, U + 6000, 3000, GPS_CLOCK_MARK_ASIDE);
    mark(&c, U + 7200, 4000, GPS_CLOCK_MARK_STEP);
    read_utc(&c, 4000, U + 7500);

    gps_clock_init(&c);
    mark(&c, U, 1000, GPS_CLOCK_MARK_TAKEN);
    mark(&c, U + 5500, 2000, GPS_CLOCK_MARK_ASIDE);
    mark(&c, U + 5999, 3000, GPS_CLOCK_MARK_IGNORED);   /* 501 ms later */
    mark(&c, U + 7200, 4000, GPS_CLOCK_MARK_ASIDE);
    read_utc(&c, 4000, U + 3000);
}


static void test_step_out_of_order(void)
{
    struct gps_clock c;
    struct gps_clock_reading r;

    gps_clock_init(&c);
    mark(&c, U, 1000, GPS_CLOCK_MARK_TAKEN);
    mark(&c, U + 9000, 4000, GPS_CLOCK_MARK_ASIDE);
    mark(&c, U + 11000, 6000, GPS_CLOCK_MARK_ASIDE);
    mark(&c, U + 10000, 5000, GPS_CLOCK_MARK_STEP);
    r = read_utc(&c, 6500, U + 11500);
    TEST_CHECK_(r.age_ms == 500, "%u", (unsigned) r.age_ms);
}


/* The uncertainty is the least late mark's and grows from that mark. */
static void test_uncertainty_of_least_late(void)
{
    struct gps_clock c;
    struct gps_clock_reading r;

    gps_clock_init(&c);
    mark(&c, U, 1000, GPS_CLOCK_MARK_TAKEN);
    mark_as(&c, U + 900, 2000, RIG_STREAM_TIME_SRC_GPS, 20,
            GPS_CLOCK_MARK_TAKEN);
    r = read_utc(&c, 21500, U + 20500);
    TEST_CHECK_(r.uncertainty_ms == 501, "%u", (unsigned) r.uncertainty_ms);

    /* of two that are equally late, the newer */
    gps_clock_init(&c);
    mark(&c, U, 1000, GPS_CLOCK_MARK_TAKEN);
    mark_as(&c, U + 1000, 2000, RIG_STREAM_TIME_SRC_GPS, 20,
            GPS_CLOCK_MARK_TAKEN);
    r = read_utc(&c, 21500, U + 20500);
    TEST_CHECK_(r.uncertainty_ms == 20, "%u", (unsigned) r.uncertainty_ms);
}


static void test_uncertainty_saturates(void)
{
    struct gps_clock c;
    struct gps_clock_reading r;

    gps_clock_init(&c);
    mark_as(&c, U, 1000, RIG_STREAM_TIME_SRC_GPS, UINT32_MAX - 1,
            GPS_CLOCK_MARK_TAKEN);
    r = read_utc(&c, 21000, U + 20000);
    TEST_CHECK(r.uncertainty_ms == UINT32_MAX);
    r = read_utc(&c, 61000, U + 60000);
    TEST_CHECK(r.uncertainty_ms == UINT32_MAX);
}


static void test_read_before_mark(void)
{
    struct gps_clock c;
    struct gps_clock_reading r;

    gps_clock_init(&c);
    mark(&c, U, 30000, GPS_CLOCK_MARK_TAKEN);
    r = read_utc(&c, 1000, U - 29000);
    TEST_CHECK_(r.age_ms == 0, "%u", (unsigned) r.age_ms);
    TEST_CHECK_(r.uncertainty_ms == 500, "%u", (unsigned) r.uncertainty_ms);
    check_flags(&r, LOCKED);
}


static void test_window_edge(void)
{
    struct gps_clock c;

    /* 60000 ms older than the newest: outside */
    gps_clock_init(&c);
    mark(&c, U + 100, 1000, GPS_CLOCK_MARK_TAKEN);
    mark(&c, U + 30000, 31000, GPS_CLOCK_MARK_TAKEN);
    mark(&c, U + 60000, 61000, GPS_CLOCK_MARK_TAKEN);
    read_utc(&c, 61000, U + 60000);

    /* 60000 ms of silence: nothing to compare with */
    gps_clock_init(&c);
    mark(&c, U, 1000, GPS_CLOCK_MARK_TAKEN);
    mark(&c, U + 97000, 60999, GPS_CLOCK_MARK_ASIDE);

    gps_clock_init(&c);
    mark(&c, U, 1000, GPS_CLOCK_MARK_TAKEN);
    mark(&c, U + 97000, 61000, GPS_CLOCK_MARK_TAKEN);
    read_utc(&c, 61000, U + 97000);
}


static void test_ignored_keeps_row(void)
{
    struct gps_clock c;
    struct gps_clock_reading r;

    gps_clock_init(&c);
    mark(&c, U, 2000, GPS_CLOCK_MARK_TAKEN);
    mark(&c, U + 9000, 3000, GPS_CLOCK_MARK_ASIDE);
    mark(&c, U + 10000, 4000, GPS_CLOCK_MARK_ASIDE);
    mark(&c, U - 1000, 1000, GPS_CLOCK_MARK_IGNORED);
    r = read_utc(&c, 4000, U + 2000);
    check_flags(&r, HOLDOVER);
    mark(&c, U + 11000, 5000, GPS_CLOCK_MARK_STEP);
    read_utc(&c, 5000, U + 11000);
}


static void test_negative_steady_time(void)
{
    struct gps_clock c;
    struct gps_clock_reading r;

    gps_clock_init(&c);
    mark(&c, U, -1, GPS_CLOCK_MARK_IGNORED);
    TEST_CHECK(gps_clock_read(&c, 0, &P, &r) == 0);
    mark(&c, U, 0, GPS_CLOCK_MARK_TAKEN);
    read_utc(&c, 0, U);
}


/* Time from a radio is never told as locked GPS time, nor the reverse. */
static void test_label_change(void)
{
    struct gps_clock c;
    struct gps_clock_reading r;

    gps_clock_init(&c);
    mark_as(&c, U + 400, 1000, RIG_STREAM_TIME_SRC_RADIO, 1000,
            GPS_CLOCK_MARK_TAKEN);
    mark_as(&c, U + 1000, 2000, RIG_STREAM_TIME_SRC_GPS, 10,
            GPS_CLOCK_MARK_TAKEN);
    r = read_utc(&c, 2000, U + 1000);
    TEST_CHECK(r.label == RIG_STREAM_TIME_SRC_GPS);
    check_flags(&r, LOCKED);
    TEST_CHECK_(r.uncertainty_ms == 10, "%u", (unsigned) r.uncertainty_ms);
    TEST_CHECK(r.age_ms == 0);

    /* the reverse; an older mark is ignored whatever its label */
    gps_clock_init(&c);
    mark(&c, U, 1000, GPS_CLOCK_MARK_TAKEN);
    mark(&c, U + 1000, 2000, GPS_CLOCK_MARK_TAKEN);
    mark_as(&c, U, 1500, RIG_STREAM_TIME_SRC_RADIO, 1000,
            GPS_CLOCK_MARK_IGNORED);
    mark_as(&c, U + 1700, 3000, RIG_STREAM_TIME_SRC_RADIO, 1000,
            GPS_CLOCK_MARK_TAKEN);
    r = read_utc(&c, 3000, U + 1700);
    TEST_CHECK(r.label == RIG_STREAM_TIME_SRC_RADIO);
    check_flags(&r, 0);
    TEST_CHECK_(r.uncertainty_ms == 1000, "%u", (unsigned) r.uncertainty_ms);
}


static void test_label_change_ends_row(void)
{
    struct gps_clock c;
    struct gps_clock_reading r;

    gps_clock_init(&c);
    mark(&c, U, 1000, GPS_CLOCK_MARK_TAKEN);
    mark(&c, U + 9000, 2000, GPS_CLOCK_MARK_ASIDE);
    mark(&c, U + 10000, 3000, GPS_CLOCK_MARK_ASIDE);
    mark_as(&c, U + 10900, 4000, RIG_STREAM_TIME_SRC_RADIO, 1000,
            GPS_CLOCK_MARK_TAKEN);
    r = read_utc(&c, 4000, U + 10900);      /* not U + 11000, the row's */
    TEST_CHECK(r.label == RIG_STREAM_TIME_SRC_RADIO);
    check_flags(&r, 0);

    /* the row starts at nothing again */
    mark_as(&c, U + 30000, 5000, RIG_STREAM_TIME_SRC_RADIO, 1000,
            GPS_CLOCK_MARK_ASIDE);
}


static void test_many_marks(void)
{
    /* how late each of a second's ten marks is; one is on time */
    static const int late[10] = { 0, 70, 30, 90, 10, 50, 80, 20, 60, 40 };
    struct gps_clock c;

    gps_clock_init(&c);

    for (int i = 0; i < 3000; i++)
    {
        int64_t mono = 1000 + i * 100 + late[i % 10];
        int64_t utc = U + i * 100;
        int64_t truth = U + mono - 1000;
        struct gps_clock_reading r = { 0 };

        mark(&c, utc, mono, GPS_CLOCK_MARK_TAKEN);
        TEST_ASSERT(gps_clock_read(&c, mono, &P, &r) == 1);
        TEST_CHECK_(r.utc_ms >= truth - 1 && r.utc_ms <= truth + 1,
                    "mark %d: off by %lld ms", i,
                    (long long)(r.utc_ms - truth));
    }

    TEST_CHECK_(sizeof(struct gps_clock) <= 2048, "%d bytes",
                (int) sizeof(struct gps_clock));
}


TEST_LIST =
{
    { "no_mark", test_no_mark },
    { "one_mark", test_one_mark },
    { "least_late_wins", test_least_late_wins },
    { "window", test_window },
    { "window_keeps_one_per_second", test_window_keeps_one_per_second },
    { "boundary", test_boundary },
    { "offset", test_offset },
    { "holdover_withdraw", test_holdover_withdraw },
    { "uncertainty", test_uncertainty },
    { "aside_then_step", test_aside_then_step },
    { "single_outlier", test_single_outlier },
    { "outliers_disagree", test_outliers_disagree },
    { "sleep_step", test_sleep_step },
    { "late_sentences", test_late_sentences },
    { "late_sentence_first", test_late_sentence_first },
    { "late_limit", test_late_limit },
    { "small_step_ahead_two_a_second", test_small_step_ahead_two_a_second },
    { "one_early_mark", test_one_early_mark },
    { "taken_ends_late_row", test_taken_ends_late_row },
    { "less_late_is_set_aside", test_less_late_is_set_aside },
    { "step_back", test_step_back },
    { "step_ahead_two_a_second", test_step_ahead_two_a_second },
    { "step_back_two_a_second", test_step_back_two_a_second },
    { "restart_after_silence", test_restart_after_silence },
    { "out_of_order", test_out_of_order },
    { "taken_ends_row", test_taken_ends_row },
    { "rollover", test_rollover },
    { "distrust", test_distrust },
    { "distrust_disagree", test_distrust_disagree },
    { "distrust_two_a_second", test_distrust_two_a_second },
    { "distrust_old_burst", test_distrust_old_burst },
    { "distrust_early_row", test_distrust_early_row },
    { "distrust_passed_over", test_distrust_passed_over },
    { "distrust_clear", test_distrust_clear },
    { "distrust_again", test_distrust_again },
    { "distrust_label", test_distrust_label },
    { "time_limits", test_time_limits },
    { "radio_label", test_radio_label },
    { "early_boundary", test_early_boundary },
    { "step_spread", test_step_spread },
    { "step_out_of_order", test_step_out_of_order },
    { "uncertainty_of_least_late", test_uncertainty_of_least_late },
    { "uncertainty_saturates", test_uncertainty_saturates },
    { "read_before_mark", test_read_before_mark },
    { "window_edge", test_window_edge },
    { "ignored_keeps_row", test_ignored_keeps_row },
    { "negative_steady_time", test_negative_steady_time },
    { "label_change", test_label_change },
    { "label_change_ends_row", test_label_change_ends_row },
    { "many_marks", test_many_marks },
    { NULL, NULL }
};
