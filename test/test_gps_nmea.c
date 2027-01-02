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

#define CHECK_NEAR(a, b, eps) TEST_CHECK(fabs((a) - (b)) <= (eps))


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


/* Feeds one sentence, given without '$' and checksum, to a new parser. */
static struct rig_position record_of(const char *body)
{
    struct gps_nmea n;
    struct rig_position pos;
    char line[300];

    memset(&pos, 0, sizeof(pos));
    gps_nmea_init(&n);
    TEST_CHECK(gps_nmea_feed_line(&n, sentence(line, sizeof(line), body),
                                  &pos) == 1);
    TEST_MSG("%s", body);
    return pos;
}


void test_rmc(void)
{
    struct gps_nmea n;
    struct rig_position pos;

    gps_nmea_init(&n);
    TEST_ASSERT(gps_nmea_feed_line(&n, RMC1, &pos) == 1);
    CHECK_NEAR(pos.latitude, 48.1173, 1e-6);
    CHECK_NEAR(pos.longitude, 11.516667, 1e-6);
    CHECK_NEAR(pos.speed, 11.5235, 1e-3);
    CHECK_NEAR(pos.course, 84.4, 1e-9);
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
    CHECK_NEAR(pos.altitude, 545.4, 1e-9);
    TEST_CHECK(pos.valid & RIG_POSITION_VALID_ALTITUDE);
    TEST_CHECK(pos.valid & RIG_POSITION_VALID_SATELLITES);
    TEST_CHECK(pos.satellites == 8);
    TEST_CHECK(pos.valid & RIG_POSITION_VALID_HDOP);
    CHECK_NEAR(pos.hdop, 0.9, 1e-6);
    TEST_CHECK(pos.valid & RIG_POSITION_VALID_SPEED);
    CHECK_NEAR(pos.speed, 11.5235, 1e-3);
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
    CHECK_NEAR(pos.latitude, -33.8688, 1e-6);
    CHECK_NEAR(pos.longitude, 151.2093, 1e-6);
    TEST_CHECK(pos.fix_seconds == 1798808801);
    TEST_CHECK(!(pos.valid & RIG_POSITION_VALID_COURSE));
}


void test_north_west(void)
{
    struct gps_nmea n;
    struct rig_position pos;

    gps_nmea_init(&n);
    TEST_ASSERT(gps_nmea_feed_line(&n, RMC_W, &pos) == 1);
    CHECK_NEAR(pos.latitude, 41.406667, 1e-6);
    CHECK_NEAR(pos.longitude, -81.654317, 1e-6);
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


/* Status A without coordinates is no position, above all not 0, 0. */
void test_empty_coordinates(void)
{
    static const char *const bodies[] =
    {
        "GPRMC,123519,A,,,,,022.4,084.4,230394,,",
        "GPRMC,123519,A,4807.038,N,,,022.4,084.4,230394,,",
        "GPRMC,123519,A,,N,,E,022.4,084.4,230394,,,A",
    };

    for (size_t i = 0; i < sizeof(bodies) / sizeof(bodies[0]); i++)
    {
        struct rig_position pos = record_of(bodies[i]);

        TEST_CHECK(pos.fix == RIG_POSITION_FIX_NONE);
        TEST_CHECK(pos.valid == RIG_POSITION_VALID_FIX_TIME);
        TEST_MSG("%s: valid 0x%x", bodies[i], (unsigned) pos.valid);
    }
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
    TEST_CHECK(pos.fix_seconds == 1798848000);      /* 2027-01-02T00:00:00Z */

    /* the two are of the same moment, so the speed is taken over */
    TEST_CHECK(pos.valid & RIG_POSITION_VALID_SPEED);
    TEST_CHECK(pos.valid & RIG_POSITION_VALID_ALTITUDE);

    /* the date moves on once, not with every later sentence */
    TEST_ASSERT(gps_nmea_feed_line(&n, gga, &pos) == 1);
    TEST_CHECK(pos.fix_seconds == before + 1);
}


/* A leap second counts as the second before it. */
void test_leap_second(void)
{
    struct gps_nmea n;
    struct rig_position pos;
    char rmc[100], gga[100];

    sentence(rmc, sizeof(rmc),
             "GPRMC,235960,A,4807.038,N,01131.000,E,022.4,084.4,311227,,");
    sentence(gga, sizeof(gga),
             "GPGGA,000000.00,4807.038,N,01131.000,E,1,08,0.9,545.4,M,46.9,M,,");

    gps_nmea_init(&n);
    TEST_ASSERT(gps_nmea_feed_line(&n, rmc, &pos) == 1);
    TEST_CHECK(pos.valid & RIG_POSITION_VALID_FIX_TIME);
    TEST_CHECK_(pos.fix_seconds == 1830297599, "%lld",
                (long long) pos.fix_seconds);

    /* and the new day begins one second later */
    TEST_ASSERT(gps_nmea_feed_line(&n, gga, &pos) == 1);
    TEST_CHECK(pos.fix_seconds == 1830297600);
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
    CHECK_NEAR(pos.latitude, -33.8688, 1e-6);
    CHECK_NEAR(pos.longitude, 151.2093, 1e-6);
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
        TEST_CHECK(pos.valid == plain.valid);
        TEST_CHECK(pos.fix == plain.fix);
        TEST_CHECK(pos.origin == plain.origin);
        TEST_CHECK(pos.latitude == plain.latitude);
        TEST_CHECK(pos.longitude == plain.longitude);
        TEST_CHECK(pos.speed == plain.speed);
        TEST_CHECK(pos.course == plain.course);
        TEST_CHECK(pos.fix_seconds == plain.fix_seconds);
        TEST_CHECK(pos.fix_millis == plain.fix_millis);
    }
}


void test_other_sentences(void)
{
    struct gps_nmea n;
    struct rig_position pos;

    char pgrmc[100];

    sentence(pgrmc, sizeof(pgrmc),
             "PGRMC,A,218.8,100,6378137.000,298.257223563,0.0,0.0,0.0,A,3,1,1,4,30");

    gps_nmea_init(&n);
    TEST_CHECK(gps_nmea_feed_line(&n, "$GPGSV,1,1,00*79", &pos) == 0);
    TEST_CHECK(gps_nmea_feed_line(&n, "$PMTK001,0,3*30", &pos) == 0);

    /* Garmin's PGRMC is not an RMC */
    TEST_ASSERT(gps_nmea_feed_line(&n, RMC1, &pos) == 1);
    TEST_CHECK(gps_nmea_feed_line(&n, pgrmc, &pos) == 0);
    TEST_ASSERT(gps_nmea_feed_line(&n, GGA1, &pos) == 1);
    TEST_CHECK(pos.valid & RIG_POSITION_VALID_SPEED);
    TEST_CHECK(pos.valid & RIG_POSITION_VALID_COURSE);
    CHECK_NEAR(pos.speed, 11.5235, 1e-3);
    CHECK_NEAR(pos.course, 84.4, 1e-9);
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


#define RMC_ON(date) \
    "GPRMC,123519,A,4807.038,N,01131.000,E,022.4,084.4," date ",,"

void test_impossible_date(void)
{
    struct rig_position pos;

    pos = record_of(RMC_ON("310227"));
    TEST_CHECK(pos.valid & RIG_POSITION_VALID_LATLON);
    TEST_CHECK(!(pos.valid & RIG_POSITION_VALID_FIX_TIME));

    pos = record_of(RMC_ON("290227"));      /* 2027 is no leap year */
    TEST_CHECK(!(pos.valid & RIG_POSITION_VALID_FIX_TIME));

    pos = record_of(RMC_ON("290228"));
    TEST_CHECK(pos.valid & RIG_POSITION_VALID_FIX_TIME);
    TEST_CHECK(pos.fix_seconds == 1835395200 + 45319);
}


void test_zda_date_checked(void)
{
    struct gps_nmea n;
    struct rig_position pos;
    char zda[100];

    gps_nmea_init(&n);
    sentence(zda, sizeof(zda), "GNZDA,123519,29,02,2028,00,00");
    TEST_CHECK(gps_nmea_feed_line(&n, zda, &pos) == 0);
    sentence(zda, sizeof(zda), "GNZDA,123519,31,04,2028,00,00");
    TEST_CHECK(gps_nmea_feed_line(&n, zda, &pos) == 0);

    /* the impossible day is ignored: the parser keeps the date it had */
    TEST_ASSERT(gps_nmea_feed_line(&n, GGA1, &pos) == 1);
    TEST_CHECK(pos.fix_seconds == 1835395200 + 45319);
}


void test_quality_and_mode(void)
{
    static const char *const quality[] = { "0", "6", "7", "8", "", "1x", "x" };
    static const char *const mode[] = { "E", "M", "S", "N" };
    struct gps_nmea n;
    struct rig_position pos;
    char body[120], line[140];
    size_t i;

    for (i = 0; i < sizeof(quality) / sizeof(quality[0]); i++)
    {
        snprintf(body, sizeof(body),
                 "GPGGA,123519,4807.038,N,01131.000,E,%s,08,0.9,545.4,M,,M,,",
                 quality[i]);
        /* with a date, or there would be no time to call GPS time */
        gps_nmea_init(&n);
        TEST_CHECK(gps_nmea_feed_line(&n, ZDA1, &pos) == 0);
        TEST_CHECK(gps_nmea_feed_line(&n, sentence(line, sizeof(line), body),
                                      &pos) == 1);
        TEST_CHECK(pos.fix == RIG_POSITION_FIX_NONE);
        TEST_CHECK(pos.valid == RIG_POSITION_VALID_FIX_TIME);
        TEST_MSG("quality '%s': valid 0x%x", quality[i], (unsigned) pos.valid);
    }

    pos = record_of("GPGGA,123519,4807.038,N,01131.000,E,5,08,0.9,545.4,M,,M,,");
    TEST_CHECK(pos.valid & RIG_POSITION_VALID_LATLON);

    for (i = 0; i < sizeof(mode) / sizeof(mode[0]); i++)
    {
        snprintf(body, sizeof(body), RMC_ON("230394") ",%s", mode[i]);
        pos = record_of(body);
        TEST_CHECK(pos.fix == RIG_POSITION_FIX_NONE);
        TEST_CHECK(!(pos.valid & RIG_POSITION_VALID_LATLON));
        TEST_CHECK(!(pos.valid & RIG_POSITION_VALID_TIME_IS_GPS));
        TEST_MSG("mode %s", mode[i]);
    }

    pos = record_of(RMC_ON("230394") ",D");
    TEST_CHECK(pos.valid & RIG_POSITION_VALID_LATLON);
    pos = record_of(RMC_ON("230394") ",");  /* empty mode: status decides */
    TEST_CHECK(pos.valid & RIG_POSITION_VALID_LATLON);
    pos = record_of(RMC_ON("230394"));      /* no mode field */
    TEST_CHECK(pos.valid & RIG_POSITION_VALID_LATLON);
}


static struct rig_position gga_altitude(const char *altitude)
{
    char body[120];

    snprintf(body, sizeof(body),
             "GPGGA,123519,4807.038,N,01131.000,E,1,08,0.9,%s,M,,M,,", altitude);
    return record_of(body);
}


static struct rig_position rmc_motion(const char *knots, const char *course)
{
    char body[120];

    snprintf(body, sizeof(body),
             "GPRMC,123519,A,4807.038,N,01131.000,E,%s,%s,230394,,",
             knots, course);
    return record_of(body);
}


void test_value_ranges(void)
{
    struct rig_position pos;

    TEST_CHECK(gga_altitude("-1000").valid & RIG_POSITION_VALID_ALTITUDE);
    TEST_CHECK(gga_altitude("100000").valid & RIG_POSITION_VALID_ALTITUDE);
    TEST_CHECK(!(gga_altitude("-1000.1").valid & RIG_POSITION_VALID_ALTITUDE));
    pos = gga_altitude("100000.1");
    TEST_CHECK(!(pos.valid & RIG_POSITION_VALID_ALTITUDE));
    TEST_CHECK(pos.valid & RIG_POSITION_VALID_LATLON);
    TEST_CHECK(pos.valid & RIG_POSITION_VALID_SATELLITES);

    pos = rmc_motion("1000", "084.4");
    TEST_CHECK(!(pos.valid & RIG_POSITION_VALID_SPEED));
    TEST_CHECK(pos.valid & RIG_POSITION_VALID_COURSE);
    TEST_CHECK(pos.valid & RIG_POSITION_VALID_LATLON);
    TEST_CHECK(!(rmc_motion("-0.1", "084.4").valid
                 & RIG_POSITION_VALID_SPEED));

    pos = rmc_motion("022.4", "360.1");
    TEST_CHECK(!(pos.valid & RIG_POSITION_VALID_COURSE));
    TEST_CHECK(pos.valid & RIG_POSITION_VALID_SPEED);
    TEST_CHECK(!(rmc_motion("022.4", "-1").valid & RIG_POSITION_VALID_COURSE));
    pos = rmc_motion("022.4", "360");
    TEST_CHECK(pos.valid & RIG_POSITION_VALID_COURSE);
    TEST_CHECK(pos.course == 360);

    /* a number of more than 15 characters reads as an empty field */
    TEST_CHECK(gga_altitude("545.40000000000").valid
               & RIG_POSITION_VALID_ALTITUDE);
    TEST_CHECK(!(gga_altitude("545.400000000000").valid
                 & RIG_POSITION_VALID_ALTITUDE));
}


void test_length_limit(void)
{
    struct gps_nmea n;
    struct rig_position pos;
    char body[260], line[270];

    gps_nmea_init(&n);
    memset(body, '0', sizeof(body));
    memcpy(body, "GPXXX,", 6);

    body[251] = '\0';
    sentence(line, sizeof(line), body);
    TEST_CHECK(strlen(line) == 255);
    TEST_CHECK(gps_nmea_feed_line(&n, line, &pos) == 0);

    body[251] = '0';
    body[252] = '\0';
    sentence(line, sizeof(line), body);
    TEST_CHECK(strlen(line) == 256);
    TEST_CHECK(gps_nmea_feed_line(&n, line, &pos) == -RIG_EPROTO);
}


void test_gsa_sets_2d(void)
{
    struct gps_nmea n;
    struct rig_position pos;
    char gsa[100];

    sentence(gsa, sizeof(gsa), "GPGSA,A,2,04,05,,,,,,,,,,,2.5,1.3,2.1");
    gps_nmea_init(&n);
    TEST_CHECK(gps_nmea_feed_line(&n, gsa, &pos) == 0);
    TEST_ASSERT(gps_nmea_feed_line(&n, RMC1, &pos) == 1);
    TEST_CHECK(pos.fix == RIG_POSITION_FIX_2D);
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
    { "empty_coordinates", test_empty_coordinates },
    { "zda_gives_date", test_zda_gives_date },
    { "midnight", test_midnight },
    { "leap_second", test_leap_second },
    { "bad_lines", test_bad_lines },
    { "long_sentence", test_long_sentence },
    { "line_end_is_ignored", test_line_end_is_ignored },
    { "other_sentences", test_other_sentences },
    { "lowercase_hex_checksum", test_lowercase_hex_checksum },
    { "old_fields_not_taken_over", test_old_fields_not_taken_over },
    { "impossible_date", test_impossible_date },
    { "zda_date_checked", test_zda_date_checked },
    { "quality_and_mode", test_quality_and_mode },
    { "value_ranges", test_value_ranges },
    { "length_limit", test_length_limit },
    { "gsa_sets_2d", test_gsa_sets_2d },
    { NULL, NULL }
};
