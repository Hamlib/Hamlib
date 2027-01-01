/*
 *  Hamlib NMEA 0183 parser tests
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

/* Unit tests for the NMEA 0183 parser of the GPS service. */
/* The sentences are strings: no device is opened. */

#include "acutest.h"
#include "test_debug.h"

#include <math.h>
#include <stdio.h>
#include <string.h>

#include "gps_nmea.h"

#define GGA1 "$GPGGA,123519,4807.038,N,01131.000,E,1,08,0.9,545.4,M,46.9,M,,*47"
#define RMC1 "$GPRMC,123519,A,4807.038,N,01131.000,E,022.4,084.4,230394,003.1,W*6A"
#define GSA1 "$GPGSA,A,3,04,05,,09,12,,,24,,,,,2.5,1.3,2.1*39"
#define RMC_S "$GNRMC,130641.00,A,3352.128,S,15112.558,E,0.05,,010127,,,A*40"
#define GGA_S "$GNGGA,130641.00,3352.128,S,15112.558,E,1,09,1.1,58.2,M,22.1,M,,*5B"
#define RMC_W "$GPRMC,130641.00,A,4124.400,N,08139.259,W,0.00,,010127,,,A*5C"
#define RMC_V "$GPRMC,130642.00,V,,,,,,,010127,,,N*7A"
#define GGA_0 "$GPGGA,130642.00,,,,,0,00,99.9,,,,,,*5D"
#define ZDA1  "$GNZDA,130641.00,01,01,2027,00,00*7E"

#define NEAR(a, b, eps) TEST_CHECK(fabs((a) - (b)) <= (eps))


/* "$" + body + "*XX", XX being the XOR of the body's characters. */
static const char *sentence(char *buf, size_t size, const char *body)
{
    unsigned char sum = 0;
    const char *p;

    for (p = body; *p; p++)
    {
        sum ^= (unsigned char) * p;
    }

    snprintf(buf, size, "$%s*%02X", body, sum);
    return buf;
}


void test_rmc(void)
{
    struct gps_nmea n;
    struct rig_position pos;

    gps_nmea_init(&n);
    TEST_ASSERT(gps_nmea_feed_line(&n, RMC1, &pos) == 1);
    NEAR(pos.latitude, 48.1173, 1e-6);
    NEAR(pos.longitude, 11.516667, 1e-6);
    NEAR(pos.speed, 11.5235, 1e-3);
    NEAR(pos.course, 84.4, 1e-9);
    TEST_CHECK(pos.fix == RIG_POSITION_FIX_UNKNOWN);
    TEST_CHECK(pos.valid == (RIG_POSITION_VALID_LATLON
                             | RIG_POSITION_VALID_SPEED
                             | RIG_POSITION_VALID_COURSE
                             | RIG_POSITION_VALID_FIX_TIME
                             | RIG_POSITION_VALID_TIME_IS_GPS));
    TEST_CHECK(pos.fix_seconds == 764426119);
    TEST_CHECK(pos.fix_millis == 0);
    TEST_CHECK(pos.origin == RIG_POSITION_ORIGIN_EXTERNAL);
}


void test_gga_after_rmc(void)
{
    struct gps_nmea n;
    struct rig_position pos;

    gps_nmea_init(&n);
    TEST_ASSERT(gps_nmea_feed_line(&n, RMC1, &pos) == 1);
    TEST_ASSERT(gps_nmea_feed_line(&n, GGA1, &pos) == 1);
    NEAR(pos.altitude, 545.4, 1e-9);
    TEST_CHECK(pos.valid & RIG_POSITION_VALID_ALTITUDE);
    TEST_CHECK(pos.valid & RIG_POSITION_VALID_SATELLITES);
    TEST_CHECK(pos.satellites == 8);
    TEST_CHECK(pos.valid & RIG_POSITION_VALID_HDOP);
    NEAR(pos.hdop, 0.9, 1e-6);
    TEST_CHECK(pos.valid & RIG_POSITION_VALID_SPEED);
    NEAR(pos.speed, 11.5235, 1e-3);
    TEST_CHECK(pos.fix_seconds == 764426119);
}


void test_gga_alone_has_no_time(void)
{
    struct gps_nmea n;
    struct rig_position pos;

    gps_nmea_init(&n);
    TEST_ASSERT(gps_nmea_feed_line(&n, GGA1, &pos) == 1);
    TEST_CHECK(pos.valid & RIG_POSITION_VALID_LATLON);
    TEST_CHECK(pos.valid & RIG_POSITION_VALID_ALTITUDE);
    TEST_CHECK(!(pos.valid & RIG_POSITION_VALID_FIX_TIME));
    TEST_CHECK(!(pos.valid & RIG_POSITION_VALID_TIME_IS_GPS));
}


void test_gsa_sets_3d(void)
{
    struct gps_nmea n;
    struct rig_position pos;

    gps_nmea_init(&n);
    TEST_CHECK(gps_nmea_feed_line(&n, GSA1, &pos) == 0);
    TEST_ASSERT(gps_nmea_feed_line(&n, RMC1, &pos) == 1);
    TEST_CHECK(pos.fix == RIG_POSITION_FIX_3D);
}


void test_south_east(void)
{
    struct gps_nmea n;
    struct rig_position pos;

    gps_nmea_init(&n);
    TEST_ASSERT(gps_nmea_feed_line(&n, RMC_S, &pos) == 1);
    NEAR(pos.latitude, -33.8688, 1e-6);
    NEAR(pos.longitude, 151.2093, 1e-6);
    TEST_CHECK(pos.fix_seconds == 1798808801);
    TEST_CHECK(!(pos.valid & RIG_POSITION_VALID_COURSE));
}


void test_north_west(void)
{
    struct gps_nmea n;
    struct rig_position pos;

    gps_nmea_init(&n);
    TEST_ASSERT(gps_nmea_feed_line(&n, RMC_W, &pos) == 1);
    NEAR(pos.latitude, 41.406667, 1e-6);
    NEAR(pos.longitude, -81.654317, 1e-6);
}


void test_no_fix(void)
{
    struct gps_nmea n;
    struct rig_position pos;

    gps_nmea_init(&n);
    TEST_ASSERT(gps_nmea_feed_line(&n, RMC_V, &pos) == 1);
    TEST_CHECK(pos.fix == RIG_POSITION_FIX_NONE);
    TEST_CHECK(!(pos.valid & RIG_POSITION_VALID_LATLON));
    TEST_CHECK(pos.valid & RIG_POSITION_VALID_FIX_TIME);
    TEST_CHECK(pos.fix_seconds == 1798808802);
    TEST_CHECK(!(pos.valid & RIG_POSITION_VALID_TIME_IS_GPS));

    TEST_ASSERT(gps_nmea_feed_line(&n, GGA_0, &pos) == 1);
    TEST_CHECK(pos.fix == RIG_POSITION_FIX_NONE);
    TEST_CHECK(!(pos.valid & RIG_POSITION_VALID_LATLON));
}


void test_zda_gives_date(void)
{
    struct gps_nmea n;
    struct rig_position pos;

    gps_nmea_init(&n);
    TEST_CHECK(gps_nmea_feed_line(&n, ZDA1, &pos) == 0);
    TEST_ASSERT(gps_nmea_feed_line(&n, GGA_S, &pos) == 1);
    TEST_CHECK(pos.valid & RIG_POSITION_VALID_FIX_TIME);
    TEST_CHECK(pos.fix_seconds == 1798808801);
}


void test_midnight(void)
{
    struct gps_nmea n;
    struct rig_position pos;
    char rmc[100], gga[100];
    int64_t before;

    sentence(rmc, sizeof(rmc),
             "GPRMC,235959,A,4807.038,N,01131.000,E,022.4,084.4,010127,,");
    sentence(gga, sizeof(gga),
             "GPGGA,000000.00,4807.038,N,01131.000,E,1,08,0.9,545.4,M,46.9,M,,");

    gps_nmea_init(&n);
    TEST_ASSERT(gps_nmea_feed_line(&n, rmc, &pos) == 1);
    before = pos.fix_seconds;
    TEST_ASSERT(gps_nmea_feed_line(&n, gga, &pos) == 1);
    TEST_CHECK(pos.valid & RIG_POSITION_VALID_FIX_TIME);
    TEST_CHECK(pos.fix_seconds == before + 1);

    /* the date moves on once, not with every later sentence */
    TEST_ASSERT(gps_nmea_feed_line(&n, gga, &pos) == 1);
    TEST_CHECK(pos.fix_seconds == before + 1);
}


void test_bad_lines(void)
{
    struct gps_nmea n;
    struct rig_position pos;
    char wrong_sum[] = RMC1;
    char cut[] = RMC1;
    char body[300], longline[310], noise[65];
    const char *bad[6];
    size_t i;

    wrong_sum[strlen(wrong_sum) - 1] = 'B';
    *strchr(cut, '*') = '\0';

    /* 300 characters with a right checksum: only the length is wrong */
    memset(body, '0', 296);
    memcpy(body, "GPXXX,", 6);
    body[296] = '\0';
    sentence(longline, sizeof(longline), body);
    TEST_CHECK(strlen(longline) == 300);

    memset(noise, 0xff, 64);
    noise[64] = '\0';

    bad[0] = wrong_sum;
    bad[1] = &RMC1[1];         /* no '$' */
    bad[2] = cut;
    bad[3] = longline;
    bad[4] = "";
    bad[5] = noise;

    gps_nmea_init(&n);

    for (i = 0; i < sizeof(bad) / sizeof(bad[0]); i++)
    {
        TEST_CHECK(gps_nmea_feed_line(&n, bad[i], &pos) == -RIG_EPROTO);
        TEST_MSG("bad line %d", (int) i);
        TEST_CHECK(gps_nmea_feed_line(&n, RMC1, &pos) == 1);
    }
}


/* High-precision receivers send more than the standard's 82 characters. */
void test_long_sentence(void)
{
    struct gps_nmea n;
    struct rig_position pos;
    char gga[120];

    sentence(gga, sizeof(gga),
             "GNGGA,130641.000,3352.12800000,S,15112.55800000,E,1,09,1.10,"
             "58.2000000000,M,22.1000000000,M,,");
    TEST_ASSERT(strlen(gga) >= 90);

    gps_nmea_init(&n);
    TEST_ASSERT(gps_nmea_feed_line(&n, gga, &pos) == 1);
    NEAR(pos.latitude, -33.8688, 1e-6);
    NEAR(pos.longitude, 151.2093, 1e-6);
}


void test_line_end_is_ignored(void)
{
    static const char *const line[] = { RMC1 "\r", RMC1 "\n", RMC1 "\r\n" };
    struct gps_nmea n;
    struct rig_position plain, pos;
    size_t i;

    gps_nmea_init(&n);
    TEST_ASSERT(gps_nmea_feed_line(&n, RMC1, &plain) == 1);

    for (i = 0; i < sizeof(line) / sizeof(line[0]); i++)
    {
        gps_nmea_init(&n);
        TEST_CHECK(gps_nmea_feed_line(&n, line[i], &pos) == 1);
        TEST_MSG("line end %d", (int) i);
        TEST_CHECK(memcmp(&pos, &plain, sizeof(pos)) == 0);
    }
}


void test_other_sentences(void)
{
    struct gps_nmea n;
    struct rig_position pos;

    gps_nmea_init(&n);
    TEST_CHECK(gps_nmea_feed_line(&n, "$GPGSV,1,1,00*79", &pos) == 0);
    TEST_CHECK(gps_nmea_feed_line(&n, "$PMTK001,0,3*30", &pos) == 0);
}


void test_lowercase_hex_checksum(void)
{
    struct gps_nmea n;
    struct rig_position pos;
    char lower[] = RMC1;

    lower[strlen(lower) - 1] = 'a';
    gps_nmea_init(&n);
    TEST_CHECK(gps_nmea_feed_line(&n, lower, &pos) == 1);
}


/* Altitude is taken over from a GGA of the same time, not from an old one. */
void test_old_fields_not_taken_over(void)
{
    struct gps_nmea n;
    struct rig_position pos;
    char rmc[100];

    gps_nmea_init(&n);
    TEST_ASSERT(gps_nmea_feed_line(&n, GGA1, &pos) == 1);

    sentence(rmc, sizeof(rmc),
             "GPRMC,123521,A,4807.038,N,01131.000,E,022.4,084.4,230394,,");
    TEST_ASSERT(gps_nmea_feed_line(&n, rmc, &pos) == 1);
    TEST_CHECK(pos.valid & RIG_POSITION_VALID_ALTITUDE);

    sentence(rmc, sizeof(rmc),
             "GPRMC,123522,A,4807.038,N,01131.000,E,022.4,084.4,230394,,");
    TEST_ASSERT(gps_nmea_feed_line(&n, rmc, &pos) == 1);
    TEST_CHECK(!(pos.valid & RIG_POSITION_VALID_ALTITUDE));
}


TEST_LIST =
{
    { "rmc", test_rmc },
    { "gga_after_rmc", test_gga_after_rmc },
    { "gga_alone_has_no_time", test_gga_alone_has_no_time },
    { "gsa_sets_3d", test_gsa_sets_3d },
    { "south_east", test_south_east },
    { "north_west", test_north_west },
    { "no_fix", test_no_fix },
    { "zda_gives_date", test_zda_gives_date },
    { "midnight", test_midnight },
    { "bad_lines", test_bad_lines },
    { "long_sentence", test_long_sentence },
    { "line_end_is_ignored", test_line_end_is_ignored },
    { "other_sentences", test_other_sentences },
    { "lowercase_hex_checksum", test_lowercase_hex_checksum },
    { "old_fields_not_taken_over", test_old_fields_not_taken_over },
    { NULL, NULL }
};
