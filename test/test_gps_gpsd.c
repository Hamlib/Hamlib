/*
 *  Hamlib gpsd parser tests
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


/* Unit tests for the gpsd line parser of the GPS service. */
/* The lines are strings: no gpsd and no socket. */

#include "acutest.h"
#include "test_debug.h"

#include <locale.h>
#include <math.h>
#include <stdio.h>
#include <string.h>

#include "gps_gpsd.h"

#define TPV3 "{\"class\":\"TPV\",\"device\":\"/dev/ttyGPS0\",\"mode\":3,\"time\":\"2027-01-01T13:06:41.000Z\"," \
             "\"lat\":41.406667,\"lon\":-81.654317,\"altMSL\":312.0,\"alt\":278.1,\"speed\":0.051,\"track\":84.4}"
#define TPV1 "{\"class\":\"TPV\",\"device\":\"/dev/ttyGPS0\",\"mode\":1,\"time\":\"2027-01-01T13:06:42.000Z\"}"
#define TPV2_OLD "{\"class\":\"TPV\",\"mode\":2,\"lat\":-33.8688,\"lon\":151.2093,\"alt\":58.2}"
#define SKY_U "{\"class\":\"SKY\",\"hdop\":1.1,\"uSat\":9,\"nSat\":14}"
#define SKY_L "{\"class\":\"SKY\",\"hdop\":2.0,\"satellites\":[{\"PRN\":1,\"used\":true},{\"PRN\":2,\"used\":false},{\"PRN\":3,\"used\":true}]}"

#define CHECK_NEAR(a, b, eps) TEST_CHECK(fabs((a) - (b)) <= (eps))

#define TIME_BITS (RIG_POSITION_VALID_FIX_TIME | RIG_POSITION_VALID_TIME_IS_GPS)


/* One line through a new parser. */
static int parse_one(const char *line, struct rig_position *pos)
{
    struct gps_gpsd g;

    gps_gpsd_init(&g);
    return gps_gpsd_feed_line(&g, line, pos);
}


/* A 3D TPV with the given time string. */
static int parse_time_of(const char *time, struct rig_position *pos)
{
    char line[200];

    snprintf(line, sizeof(line),
             "{\"class\":\"TPV\",\"mode\":3,\"lat\":1,\"lon\":2,\"time\":\"%s\"}",
             time);
    return parse_one(line, pos);
}


void test_tpv_3d(void)
{
    struct rig_position pos;

    memset(&pos, 0xff, sizeof(pos));
    TEST_ASSERT(parse_one(TPV3, &pos) == 1);
    CHECK_NEAR(pos.latitude, 41.406667, 1e-9);
    CHECK_NEAR(pos.longitude, -81.654317, 1e-9);
    CHECK_NEAR(pos.altitude, 312.0, 1e-9);
    CHECK_NEAR(pos.speed, 0.051, 1e-9);
    CHECK_NEAR(pos.course, 84.4, 1e-9);
    TEST_CHECK(pos.fix == RIG_POSITION_FIX_3D);
    TEST_CHECK(pos.fix_seconds == 1798808801);
    TEST_CHECK(pos.fix_millis == 0);
    TEST_CHECK(pos.valid == (RIG_POSITION_VALID_LATLON
                             | RIG_POSITION_VALID_ALTITUDE
                             | RIG_POSITION_VALID_SPEED
                             | RIG_POSITION_VALID_COURSE | TIME_BITS));
    TEST_CHECK(pos.origin == RIG_POSITION_ORIGIN_EXTERNAL);
    TEST_CHECK(pos.age_ms == 0);
    TEST_CHECK(pos.flags == 0);
    TEST_CHECK(pos._reserved[0] == 0 && pos._reserved[3] == 0);
}


void test_tpv_no_fix(void)
{
    struct rig_position pos;

    TEST_ASSERT(parse_one(TPV1, &pos) == 1);
    TEST_CHECK(pos.fix == RIG_POSITION_FIX_NONE);
    TEST_CHECK(pos.valid == RIG_POSITION_VALID_FIX_TIME);
}


void test_tpv_2d_alt(void)
{
    struct rig_position pos;

    TEST_ASSERT(parse_one(TPV2_OLD, &pos) == 1);
    TEST_CHECK(pos.fix == RIG_POSITION_FIX_2D);
    CHECK_NEAR(pos.latitude, -33.8688, 1e-9);
    CHECK_NEAR(pos.altitude, 58.2, 1e-9);
    TEST_CHECK(pos.valid == (RIG_POSITION_VALID_LATLON
                             | RIG_POSITION_VALID_ALTITUDE));
}


void test_sky_then_tpv(void)
{
    struct gps_gpsd g;
    struct rig_position pos;

    gps_gpsd_init(&g);
    TEST_CHECK(gps_gpsd_feed_line(&g, SKY_U, &pos) == 0);
    TEST_ASSERT(gps_gpsd_feed_line(&g, TPV3, &pos) == 1);
    TEST_CHECK(pos.valid & RIG_POSITION_VALID_SATELLITES);
    TEST_CHECK(pos.satellites == 9);
    TEST_CHECK(pos.valid & RIG_POSITION_VALID_HDOP);
    CHECK_NEAR(pos.hdop, 1.1, 1e-6);

    gps_gpsd_init(&g);
    TEST_CHECK(gps_gpsd_feed_line(&g, SKY_L, &pos) == 0);
    TEST_ASSERT(gps_gpsd_feed_line(&g, TPV3, &pos) == 1);
    TEST_CHECK(pos.satellites == 2);
    CHECK_NEAR(pos.hdop, 2.0, 1e-6);

    /* a record without a fix carries the fix time and nothing else */
    TEST_ASSERT(gps_gpsd_feed_line(&g, TPV1, &pos) == 1);
    TEST_CHECK(pos.valid == RIG_POSITION_VALID_FIX_TIME);
}


void test_sky_bad_values(void)
{
    static const char *const ignored[] =
    {
        "{\"class\":\"SKY\"}",
        "{\"class\":\"SKY\",\"uSat\":-1,\"hdop\":-1}",
        "{\"class\":\"SKY\",\"uSat\":256,\"hdop\":\"1.0\"}",
        "{\"class\":\"SKY\",\"uSat\":\"7\",\"hdop\":1e999}",
        "{\"class\":\"SKY\",\"uSat\":1e300,\"hdop\":null}",
        "{\"class\":\"SKY\",\"satellites\":{\"used\":true}}",
        "{\"class\":\"SKY\",\"satellites\":\"many\"}",
    };
    struct gps_gpsd g;
    struct rig_position pos;
    size_t i;

    for (i = 0; i < sizeof(ignored) / sizeof(ignored[0]); i++)
    {
        TEST_CASE(ignored[i]);

        gps_gpsd_init(&g);
        TEST_CHECK(gps_gpsd_feed_line(&g, ignored[i], &pos) == 0);
        TEST_ASSERT(gps_gpsd_feed_line(&g, TPV3, &pos) == 1);
        TEST_CHECK(!(pos.valid & (RIG_POSITION_VALID_SATELLITES
                                  | RIG_POSITION_VALID_HDOP)));

        /* and what an earlier SKY said stays */
        TEST_CHECK(gps_gpsd_feed_line(&g, SKY_U, &pos) == 0);
        TEST_CHECK(gps_gpsd_feed_line(&g, ignored[i], &pos) == 0);
        TEST_ASSERT(gps_gpsd_feed_line(&g, TPV3, &pos) == 1);
        TEST_CHECK(pos.satellites == 9);
        CHECK_NEAR(pos.hdop, 1.1, 1e-6);
    }

    /* junk in the list counts as not used */
    gps_gpsd_init(&g);
    TEST_CHECK(gps_gpsd_feed_line(&g,
                                  "{\"class\":\"SKY\",\"satellites\":[1,null,[],"
                                  "{\"used\":\"true\"},{\"used\":true}]}",
                                  &pos) == 0);
    TEST_ASSERT(gps_gpsd_feed_line(&g, TPV3, &pos) == 1);
    TEST_CHECK(pos.satellites == 1);
    TEST_CHECK(!(pos.valid & RIG_POSITION_VALID_HDOP));
}


void test_bad_position(void)
{
    static const char *const lines[] =
    {
        "{\"class\":\"TPV\",\"mode\":3,\"lon\":2}",
        "{\"class\":\"TPV\",\"mode\":2,\"lat\":1}",
        "{\"class\":\"TPV\",\"mode\":3,\"lat\":\"1\",\"lon\":2}",
        "{\"class\":\"TPV\",\"mode\":3,\"lat\":90.5,\"lon\":2}",
        "{\"class\":\"TPV\",\"mode\":3,\"lat\":1,\"lon\":-180.5}",
        "{\"class\":\"TPV\",\"mode\":3,\"lat\":1e999,\"lon\":2}",
        "{\"class\":\"TPV\",\"lat\":1,\"lon\":2}",
        "{\"class\":\"TPV\",\"mode\":\"3\",\"lat\":1,\"lon\":2}",
        "{\"class\":\"TPV\",\"mode\":7,\"lat\":1,\"lon\":2}",
    };
    struct rig_position pos;
    size_t i;

    for (i = 0; i < sizeof(lines) / sizeof(lines[0]); i++)
    {
        TEST_CASE(lines[i]);
        TEST_ASSERT(parse_one(lines[i], &pos) == 1);
        TEST_CHECK(pos.fix == RIG_POSITION_FIX_NONE);
        TEST_CHECK(pos.valid == 0);
        TEST_CHECK(pos.origin == RIG_POSITION_ORIGIN_EXTERNAL);
    }
}


void test_bad_values(void)
{
#define FIX "{\"class\":\"TPV\",\"mode\":3,\"lat\":1,\"lon\":2,"
    static const char *const lines[] =
    {
        FIX "\"altMSL\":100001,\"speed\":515,\"track\":360.5}",
        FIX "\"altMSL\":-1001,\"speed\":-0.1,\"track\":-1}",
        FIX "\"alt\":\"5\",\"speed\":\"5\",\"track\":\"5\"}",
        FIX "\"alt\":{},\"speed\":[1],\"track\":true,\"time\":12}",
    };
    struct rig_position pos;
    size_t i;

    for (i = 0; i < sizeof(lines) / sizeof(lines[0]); i++)
    {
        TEST_CASE(lines[i]);
        TEST_ASSERT(parse_one(lines[i], &pos) == 1);
        TEST_CHECK(pos.fix == RIG_POSITION_FIX_3D);
        TEST_CHECK(pos.valid == RIG_POSITION_VALID_LATLON);
    }
}


void test_other_classes(void)
{
    struct rig_position pos;

    TEST_CHECK(parse_one("{\"class\":\"VERSION\",\"release\":\"3.25\"}", &pos) == 0);
    TEST_CHECK(parse_one("{\"class\":\"WATCH\",\"enable\":true}\r\n", &pos) == 0);
}


void test_bad(void)
{
    static const char *const lines[] =
    {
        "hello", "{\"mode\":3}", "", "\r\n", "[]", "[{\"class\":\"TPV\"}]",
        "\"TPV\"", "42", "null", "{\"class\":3}", "{\"class\":null}",
        "{\"class\":\"TPV\"", "{\"class\":\"TPV\"} junk",
    };
    struct gps_gpsd g;
    struct rig_position pos;
    char deep[5001];
    size_t i;

    gps_gpsd_init(&g);

    for (i = 0; i < sizeof(lines) / sizeof(lines[0]); i++)
    {
        TEST_CASE(lines[i]);
        TEST_CHECK(gps_gpsd_feed_line(&g, lines[i], &pos) == -RIG_EPROTO);
    }

    TEST_CASE("deep nesting");
    memset(deep, '[', sizeof(deep) - 1);
    deep[sizeof(deep) - 1] = '\0';
    TEST_CHECK(gps_gpsd_feed_line(&g, deep, &pos) == -RIG_EPROTO);

    TEST_CHECK(gps_gpsd_feed_line(&g, TPV3 "\r\n", &pos) == 1);
}


void test_fraction(void)
{
    struct rig_position pos;

    TEST_ASSERT(parse_time_of("2027-01-01T13:06:41.250Z", &pos) == 1);
    TEST_CHECK(pos.fix_millis == 250);
    TEST_ASSERT(parse_time_of("2027-01-01T13:06:41.2Z", &pos) == 1);
    TEST_CHECK(pos.fix_millis == 200);
    TEST_ASSERT(parse_time_of("2027-01-01T13:06:41.123999999Z", &pos) == 1);
    TEST_CHECK(pos.fix_millis == 123);
    TEST_ASSERT(parse_time_of("2027-01-01T13:06:41Z", &pos) == 1);
    TEST_CHECK(pos.fix_seconds == 1798808801);
    TEST_CHECK(pos.fix_millis == 0);
    TEST_CHECK(pos.valid & RIG_POSITION_VALID_TIME_IS_GPS);
    TEST_ASSERT(parse_time_of("2028-02-29T12:35:19Z", &pos) == 1);
    TEST_CHECK(pos.fix_seconds == 1835440519);

    /* a leap second counts as the second before it */
    TEST_ASSERT(parse_time_of("2027-12-31T23:59:60Z", &pos) == 1);
    TEST_CHECK(pos.valid & RIG_POSITION_VALID_FIX_TIME);
    TEST_CHECK_(pos.fix_seconds == 1830297599, "%lld",
                (long long) pos.fix_seconds);
}


void test_bad_time(void)
{
    static const char *const times[] =
    {
        "2027-02-31T12:00:00Z", "2027-02-29T12:00:00Z", "2027-13-01T12:00:00Z",
        "2027-00-01T12:00:00Z", "2027-01-00T12:00:00Z", "1969-12-31T23:59:59Z",
        "2027-01-01T24:00:00Z", "2027-01-01T12:60:00Z", "2027-01-01T12:00:61Z",
        "2027-01-01T12:00:00", "2027-01-01T12:00:00+01:00",
        "2027-01-01T12:00:00.Z", "2027-01-01T12:00:00.1234567890Z",
        "2027-01-01T12:00:00Zx", "2027-01-01 12:00:00Z", "2027-1-1T12:00:00Z",
        "2027-01-01T12:00", "",
    };
    struct rig_position pos;
    size_t i;

    for (i = 0; i < sizeof(times) / sizeof(times[0]); i++)
    {
        TEST_CASE(times[i]);
        TEST_ASSERT(parse_time_of(times[i], &pos) == 1);
        TEST_CHECK(pos.fix == RIG_POSITION_FIX_3D);
        TEST_CHECK(pos.valid == RIG_POSITION_VALID_LATLON);
        TEST_CHECK(pos.fix_seconds == 0);
    }
}


void test_comma_locale(void)
{
    static const char *const names[] = { "de_DE.UTF-8", "de_DE", "fr_FR.UTF-8" };
    struct rig_position c, comma;
    char saved[200];
    const char *name = NULL;
    size_t i;

    snprintf(saved, sizeof(saved), "%s", setlocale(LC_NUMERIC, NULL));
    setlocale(LC_NUMERIC, "C");
    TEST_CHECK(parse_one(TPV3, &c) == 1);

    for (i = 0; i < sizeof(names) / sizeof(names[0]) && name == NULL; i++)
    {
        if (setlocale(LC_NUMERIC, names[i]) != NULL
                && strcmp(localeconv()->decimal_point, ",") == 0)
        {
            name = names[i];
        }
    }

    if (name == NULL)
    {
        printf("skipped: no decimal-comma locale on this machine\n");
    }
    else
    {
        memset(&comma, 0, sizeof(comma));
        TEST_CHECK(parse_one(TPV3, &comma) == 1);
        TEST_CHECK(comma.valid == c.valid);
        TEST_CHECK(comma.latitude == c.latitude);
        TEST_CHECK(comma.longitude == c.longitude);
        TEST_CHECK(comma.altitude == c.altitude);
        TEST_CHECK(comma.speed == c.speed);
        TEST_CHECK(comma.course == c.course);
    }

    setlocale(LC_NUMERIC, saved);
}


void test_number_forms(void)
{
    struct rig_position pos;

    TEST_ASSERT(parse_one("{\"class\":\"TPV\",\"mode\":3,\"lat\":4.1406667e1,"
                          "\"lon\":-816.54317E-1}", &pos) == 1);
    CHECK_NEAR(pos.latitude, 41.406667, 1e-9);
    CHECK_NEAR(pos.longitude, -81.654317, 1e-9);

    TEST_ASSERT(parse_one("{\"class\":\"TPV\",\"mode\":3,\"lat\":0.000,"
                          "\"lon\":-0.5,\"alt\":1.5e3,\"speed\":2.5E-3,"
                          "\"track\":0.051e+1}", &pos) == 1);
    TEST_CHECK(pos.latitude == 0);
    CHECK_NEAR(pos.longitude, -0.5, 1e-12);
    CHECK_NEAR(pos.altitude, 1500, 1e-9);
    CHECK_NEAR(pos.speed, 0.0025, 1e-12);
    CHECK_NEAR(pos.course, 0.51, 1e-12);

    TEST_ASSERT(parse_one("{\"class\":\"TPV\",\"mode\":3,\"lat\":41.40666712345678,"
                          "\"lon\":1.1234567890123456789012345678901234567890}",
                          &pos) == 1);
    CHECK_NEAR(pos.latitude, 41.40666712345678, 1e-12);
    CHECK_NEAR(pos.longitude, 1.1234567890123457, 1e-12);
}


void test_strings_untouched(void)
{
    struct rig_position pos;

    TEST_ASSERT(parse_one("{\"class\":\"TPV\",\"device\":\"/dev/tty\\\"1.5\\\\\","
                          "\"mode\":3,\"lat\":1.5,\"lon\":2.25,"
                          "\"time\":\"2027-01-01T13:06:41.250Z\"}", &pos) == 1);
    CHECK_NEAR(pos.latitude, 1.5, 1e-12);
    CHECK_NEAR(pos.longitude, 2.25, 1e-12);
    TEST_CHECK(pos.fix_millis == 250);
}


void test_numbers_refused(void)
{
    static const char *const lines[] =
    {
        "{\"class\":\"TPV\",\"lat\":.5}", "{\"class\":\"TPV\",\"lat\":--1.0}",
        "{\"class\":\"TPV\",\"lat\":1.5.5}", "{\"class\":\"TPV\",\"lat\":1.5e}",
        "{\"class\":\"TPV\",\"lat\":1.5e00001}",
        "{\"class\":\"TPV\",\"device\":\"1.5",
        "{\"class\":\"TPV\",\"device\":\"1.5\\",
    };
    static char longline[20000];
    struct rig_position pos;
    size_t i;

    for (i = 0; i < sizeof(lines) / sizeof(lines[0]); i++)
    {
        TEST_CASE(lines[i]);
        TEST_CHECK(parse_one(lines[i], &pos) == -RIG_EPROTO);
    }

    TEST_CASE("longer than the buffer");
    memset(longline, ' ', sizeof(longline) - 1);
    memcpy(longline, "{\"class\":\"SKY\"}", 15);
    TEST_CHECK(parse_one(longline, &pos) == -RIG_EPROTO);
}


/* gpsd nests three deep; the JSON parser calls itself for each level. */
void test_nesting_limit(void)
{
    struct rig_position pos;

    TEST_CHECK(parse_one("{\"class\":\"SKY\",\"x\":[[[{\"y\":[[[1]]]}]]]}",
                         &pos) == 0);
    TEST_CHECK(parse_one("{\"class\":\"SKY\",\"x\":[[[{\"y\":[[[[1]]]]}]]]}",
                         &pos) == -RIG_EPROTO);

    /* neighbours and brackets in strings do not add up */
    TEST_CHECK(parse_one("{\"class\":\"SKY\",\"x\":[[],[],[],[],[],[],[],[],[]],"
                         "\"y\":\"[[[[{{{{[[[[\"}", &pos) == 0);
}


void test_many_fractions(void)
{
    char line[256];
    struct rig_position pos;
    size_t n;
    int result;

    n = snprintf(line, sizeof(line), "{\"class\":\"SKY\",\"x\":[0.1");

    while (n + 4 + 2 < sizeof(line))
    {
        n += snprintf(line + n, sizeof(line) - n, ",0.1");
    }

    snprintf(line + n, sizeof(line) - n, "]}");
    result = parse_one(line, &pos);
    TEST_CHECK(result == 0);
}


TEST_LIST =
{
    { "tpv_3d", test_tpv_3d },
    { "tpv_no_fix", test_tpv_no_fix },
    { "tpv_2d_alt", test_tpv_2d_alt },
    { "sky_then_tpv", test_sky_then_tpv },
    { "sky_bad_values", test_sky_bad_values },
    { "bad_position", test_bad_position },
    { "bad_values", test_bad_values },
    { "other_classes", test_other_classes },
    { "bad", test_bad },
    { "fraction", test_fraction },
    { "bad_time", test_bad_time },
    { "comma_locale", test_comma_locale },
    { "number_forms", test_number_forms },
    { "strings_untouched", test_strings_untouched },
    { "numbers_refused", test_numbers_refused },
    { "nesting_limit", test_nesting_limit },
    { "many_fractions", test_many_fractions },
    { NULL, NULL }
};
