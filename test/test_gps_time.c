/*
 *  Hamlib GPS time helper tests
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

/* Unit tests for the calendar arithmetic in gps_time.h. */

#include "acutest.h"

#include <stdint.h>
#include <string.h>

#include "gps_time.h"


static void test_date_to_seconds(void)
{
    static const struct
    {
        int year, month, day, hour, minute, second;
        int64_t expected;
    } cases[] =
    {
        { 1970, 1, 1, 0, 0, 0, 0 },
        { 2000, 3, 1, 0, 0, 0, 951868800 },
        { 2027, 1, 1, 13, 6, 41, 1798808801 },
        { 2028, 2, 29, 12, 35, 19, 1835440519 },
        { 2028, 2, 29, 23, 59, 59, 1835481599 },
        /* a leap second counts as the one before it */
        { 2028, 2, 29, 23, 59, 60, 1835481599 },
        { 9999, 12, 31, 23, 59, 59, 253402300799 },
    };

    for (size_t i = 0; i < sizeof(cases) / sizeof(cases[0]); i++)
    {
        int64_t seconds = -1;

        TEST_CHECK(gps_time_from_utc(cases[i].year, cases[i].month,
                                     cases[i].day, cases[i].hour,
                                     cases[i].minute, cases[i].second,
                                     &seconds));
        TEST_CHECK_(seconds == cases[i].expected, "case %d: %lld", (int) i,
                    (long long) seconds);
    }
}


static void test_impossible_dates(void)
{
    static const int cases[][6] =
    {
        { 2027, 2, 31, 0, 0, 0 }, { 2027, 2, 29, 0, 0, 0 },
        { 2100, 2, 29, 0, 0, 0 }, { 2027, 4, 31, 0, 0, 0 },
        { 2027, 1, 32, 0, 0, 0 }, { 2027, 1, 0, 0, 0, 0 },
        { 2027, 0, 1, 0, 0, 0 }, { 2027, 13, 1, 0, 0, 0 },
        { 2027, 1, 1, 24, 0, 0 }, { 2027, 1, 1, -1, 0, 0 },
        { 2027, 1, 1, 0, 60, 0 }, { 2027, 1, 1, 0, 0, 61 },
        { 1969, 12, 31, 23, 59, 59 }, { 10000, 1, 1, 0, 0, 0 },
    };

    for (size_t i = 0; i < sizeof(cases) / sizeof(cases[0]); i++)
    {
        const int *c = cases[i];
        int64_t seconds = 77;

        TEST_CHECK_(!gps_time_from_utc(c[0], c[1], c[2], c[3], c[4], c[5],
                                       &seconds), "case %d", (int) i);
        TEST_CHECK(seconds == 77);
    }
}


static void test_text(void)
{
    static const struct
    {
        const char *text;
        int64_t seconds;
        uint32_t millis;
    } cases[] =
    {
        { "2027-01-01T13:06:41Z", 1798808801, 0 },
        { "2027-01-01T13:06:41.250Z", 1798808801, 250 },
        { "2027-01-01T13:06:41.2Z", 1798808801, 200 },
        { "2027-01-01T13:06:41.999999999Z", 1798808801, 999 },
        { "2028-02-29T12:35:19.0009Z", 1835440519, 0 },
    };

    for (size_t i = 0; i < sizeof(cases) / sizeof(cases[0]); i++)
    {
        int64_t seconds = -1;
        uint32_t millis = 5000;

        TEST_CHECK_(gps_time_parse(cases[i].text, &seconds, &millis), "%s",
                    cases[i].text);
        TEST_CHECK_(seconds == cases[i].seconds && millis == cases[i].millis,
                    "%s: %lld.%03u", cases[i].text, (long long) seconds,
                    (unsigned) millis);
    }
}


static void test_bad_text(void)
{
    static const char *const cases[] =
    {
        "", "Z", "2027-01-01T13:06:41", "2027-01-01T13:06:41.250",
        "2027-01-01T13:06:41.Z", "2027-01-01T13:06:41.1234567890Z",
        "2027-01-01T13:06:41Zx", "2027-01-01T13:06:41.25xZ",
        "2027-01-01T13:06:41,250Z", "2027-01-01 13:06:41Z",
        "2027-1-1T13:06:41Z", "2027-01-01T13:06", "+027-01-01T13:06:41Z",
        "2027-02-29T13:06:41Z", "2027-02-31T13:06:41Z",
    };

    for (size_t i = 0; i < sizeof(cases) / sizeof(cases[0]); i++)
    {
        int64_t seconds = 77;
        uint32_t millis = 78;

        TEST_CHECK_(!gps_time_parse(cases[i], &seconds, &millis), "'%s'",
                    cases[i]);
        TEST_CHECK(seconds == 77 && millis == 78);
    }
}


static void test_format(void)
{
    static const struct
    {
        int64_t seconds;
        uint32_t millis;
        const char *expected;
    } cases[] =
    {
        { 1798808802, 180, "2027-01-01T13:06:42.180Z" },
        { 0, 0, "1970-01-01T00:00:00.000Z" },
        { 951782399, 999, "2000-02-28T23:59:59.999Z" },
        { 951782400, 0, "2000-02-29T00:00:00.000Z" },
        { 253402300799, 0, "9999-12-31T23:59:59.000Z" },
    };

    for (size_t i = 0; i < sizeof(cases) / sizeof(cases[0]); i++)
    {
        char text[25] = "not written";
        int64_t seconds = -1;
        uint32_t millis = 5000;

        TEST_CHECK(gps_time_format(cases[i].seconds, cases[i].millis, text,
                                   sizeof(text)) == 1);
        TEST_CHECK_(strcmp(text, cases[i].expected) == 0,
                    "expected '%s', got '%s'", cases[i].expected, text);
        TEST_CHECK(gps_time_parse(text, &seconds, &millis));
        TEST_CHECK_(seconds == cases[i].seconds && millis == cases[i].millis,
                    "%s: %lld.%03u", text, (long long) seconds,
                    (unsigned) millis);
    }
}


static void test_format_refuses(void)
{
    static const struct
    {
        int64_t seconds;
        uint32_t millis;
        size_t size;
    } cases[] =
    {
        { -1, 0, 25 }, { 253402300800, 0, 25 }, { 0, 1000, 25 }, { 0, 0, 24 },
    };

    for (size_t i = 0; i < sizeof(cases) / sizeof(cases[0]); i++)
    {
        char text[25] = "not written";

        TEST_CHECK_(gps_time_format(cases[i].seconds, cases[i].millis, text,
                                    cases[i].size) == 0, "case %d", (int) i);
        TEST_CHECK(text[0] == '\0');
    }
}


TEST_LIST =
{
    { "date_to_seconds", test_date_to_seconds },
    { "impossible_dates", test_impossible_dates },
    { "text", test_text },
    { "bad_text", test_bad_text },
    { "format", test_format },
    { "format_refuses", test_format_refuses },
    { NULL, NULL }
};
