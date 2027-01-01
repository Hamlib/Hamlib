/*
 *  Hamlib GPS position service tests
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

/* Unit tests for rig_get_position(), the GPS service and its options. */
/* No device is opened: the tests publish the records themselves, and the */
/* pathname they use does not exist. */

#include "acutest.h"
#include "test_debug.h"

#include <stdint.h>
#include <string.h>

#include "gps.h"
#include "misc.h"
#include "rig_internal.h"

#define NO_SUCH_GPS "/nonexistent/gps"

static const struct rig_position FIX =
{
    .valid = RIG_POSITION_VALID_LATLON | RIG_POSITION_VALID_ALTITUDE,
    .fix = RIG_POSITION_FIX_3D, .origin = RIG_POSITION_ORIGIN_EXTERNAL,
    .latitude = 41.406667, .longitude = -81.654317, .altitude = 312.0,
};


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


static void test_null_args(void)
{
    RIG *rig = new_rig();
    struct rig_position pos;

    TEST_CHECK(rig_get_position(NULL, &pos) == -RIG_EINVAL);
    TEST_CHECK(rig_get_position(rig, NULL) == -RIG_EINVAL);
    TEST_CHECK(rig_cleanup(rig) == RIG_OK);
}


static void test_no_source(void)
{
    RIG *rig = new_rig();
    struct rig_position pos;

    TEST_CHECK(rig_get_position(rig, &pos) == -RIG_ENAVAIL);
    TEST_ASSERT(rig_open(rig) == RIG_OK);
    TEST_CHECK(rig_get_position(rig, &pos) == -RIG_ENAVAIL);
    TEST_CHECK(rig_close(rig) == RIG_OK);
    TEST_CHECK(rig_cleanup(rig) == RIG_OK);
}


static void test_conf_roundtrip(void)
{
    static const char *const values[][2] =
    {
        { "gps_pathname", NO_SUCH_GPS },
        { "gps_serial_speed", "4800" },
        { "gps_rts_state", "ON" },
        { "gps_dtr_state", "Unset" },
        { "gps_source", "feed" },
        { "gps_stale_ms", "200" },
    };
    RIG *rig = new_rig();

    for (size_t i = 0; i < sizeof(values) / sizeof(values[0]); i++)
    {
        TEST_CHECK_(set_conf(rig, values[i][0], values[i][1]) == RIG_OK,
                    "set %s", values[i][0]);
    }

    for (size_t i = 0; i < sizeof(values) / sizeof(values[0]); i++)
    {
        check_conf(rig, values[i][0], values[i][1]);
    }

    TEST_CHECK(rig_cleanup(rig) == RIG_OK);
}


static void test_conf_defaults(void)
{
    RIG *rig = new_rig();

    check_conf(rig, "gps_pathname", "");
    check_conf(rig, "gps_serial_speed", "9600");
    check_conf(rig, "gps_rts_state", "OFF");
    check_conf(rig, "gps_dtr_state", "OFF");
    check_conf(rig, "gps_source", "auto");
    check_conf(rig, "gps_stale_ms", "10000");
    TEST_CHECK(rig_cleanup(rig) == RIG_OK);
}


static void test_conf_rejects(void)
{
    char too_long[HAMLIB_FILPATHLEN + 1];
    RIG *rig = new_rig();

    memset(too_long, 'x', sizeof(too_long) - 1);
    too_long[sizeof(too_long) - 1] = '\0';

    TEST_CHECK(set_conf(rig, "gps_serial_speed", "12") == -RIG_EINVAL);
    TEST_CHECK(set_conf(rig, "gps_serial_speed", "9600x") == -RIG_EINVAL);
    TEST_CHECK(set_conf(rig, "gps_serial_speed", "") == -RIG_EINVAL);
    TEST_CHECK(set_conf(rig, "gps_source", "maybe") == -RIG_EINVAL);
    TEST_CHECK(set_conf(rig, "gps_rts_state", "high") == -RIG_EINVAL);
    TEST_CHECK(set_conf(rig, "gps_dtr_state", "high") == -RIG_EINVAL);
    TEST_CHECK(set_conf(rig, "gps_stale_ms", "5") == -RIG_EINVAL);
    TEST_CHECK(set_conf(rig, "gps_stale_ms", "3600001") == -RIG_EINVAL);
    TEST_CHECK(set_conf(rig, "gps_pathname", too_long) == -RIG_EINVAL);

    check_conf(rig, "gps_serial_speed", "9600");
    check_conf(rig, "gps_source", "auto");
    check_conf(rig, "gps_rts_state", "OFF");
    check_conf(rig, "gps_dtr_state", "OFF");
    check_conf(rig, "gps_stale_ms", "10000");
    check_conf(rig, "gps_pathname", "");
    TEST_CHECK(rig_cleanup(rig) == RIG_OK);
}


static void test_feed_without_fix(void)
{
    RIG *rig = new_rig();
    struct rig_position pos;

    memset(&pos, 0xff, sizeof(pos));
    TEST_ASSERT(set_conf(rig, "gps_pathname", NO_SUCH_GPS) == RIG_OK);
    TEST_ASSERT(rig_open(rig) == RIG_OK);
    TEST_CHECK(rig_get_position(rig, &pos) == RIG_OK);
    TEST_CHECK(pos.fix == RIG_POSITION_FIX_NONE);
    TEST_CHECK(pos.valid == 0);
    TEST_CHECK(pos.flags == 0);
    TEST_CHECK(pos.age_ms == 0);
    TEST_CHECK(pos.origin == RIG_POSITION_ORIGIN_EXTERNAL);
    TEST_CHECK(rig_close(rig) == RIG_OK);
    TEST_CHECK(rig_cleanup(rig) == RIG_OK);
}


static void test_publish_and_read(void)
{
    static const uint64_t zeros[4];
    RIG *rig = new_rig();
    struct rig_position pos;
    struct rig_position dirty = FIX;

    /* Whatever a source leaves in the tail and the flags stays out */
    memset(dirty._reserved, 0xff, sizeof(dirty._reserved));
    dirty.flags = RIG_POSITION_FLAG_STALE;
    memset(&pos, 0xff, sizeof(pos));

    TEST_ASSERT(set_conf(rig, "gps_pathname", NO_SUCH_GPS) == RIG_OK);
    gps_service_publish(rig_gps_service(rig), &dirty, rig_monotonic_ms());

    /* The rig is not open: the service answers all the same */
    TEST_CHECK(rig_get_position(rig, &pos) == RIG_OK);
    TEST_CHECK(pos.valid == FIX.valid);
    TEST_CHECK(pos.latitude == 41.406667);
    TEST_CHECK(pos.longitude == -81.654317);
    TEST_CHECK(pos.altitude == 312.0);
    TEST_CHECK(pos.fix == RIG_POSITION_FIX_3D);
    TEST_CHECK(pos.origin == RIG_POSITION_ORIGIN_EXTERNAL);
    TEST_CHECK(pos.age_ms < 1000);
    TEST_CHECK((pos.flags & RIG_POSITION_FLAG_STALE) == 0);
    TEST_CHECK(memcmp(pos._reserved, zeros, sizeof(zeros)) == 0);
    TEST_CHECK(rig_cleanup(rig) == RIG_OK);
}


static void test_stale(void)
{
    RIG *rig = new_rig();
    struct rig_position pos;

    TEST_ASSERT(set_conf(rig, "gps_pathname", NO_SUCH_GPS) == RIG_OK);
    TEST_ASSERT(set_conf(rig, "gps_stale_ms", "200") == RIG_OK);
    gps_service_publish(rig_gps_service(rig), &FIX, rig_monotonic_ms());
    hl_usleep(350 * 1000);

    TEST_CHECK(rig_get_position(rig, &pos) == RIG_OK);
    TEST_CHECK(pos.flags & RIG_POSITION_FLAG_STALE);
    TEST_CHECK_(pos.age_ms >= 300, "age_ms %u", (unsigned) pos.age_ms);
    TEST_CHECK(pos.latitude == 41.406667);
    TEST_CHECK(rig_cleanup(rig) == RIG_OK);
}


static void test_source_none(void)
{
    RIG *rig = new_rig();
    struct rig_position pos;

    TEST_ASSERT(set_conf(rig, "gps_pathname", NO_SUCH_GPS) == RIG_OK);
    TEST_ASSERT(set_conf(rig, "gps_source", "none") == RIG_OK);
    TEST_CHECK(rig_get_position(rig, &pos) == -RIG_ENAVAIL);

    /* The dummy rig has no position command of its own */
    TEST_ASSERT(set_conf(rig, "gps_source", "rig") == RIG_OK);
    TEST_CHECK(rig_get_position(rig, &pos) == -RIG_ENAVAIL);
    TEST_CHECK(rig_cleanup(rig) == RIG_OK);
}


static void test_new_source_clears_record(void)
{
    static const char *const changes[][2] =
    {
        { "gps_pathname", "/nonexistent/other" },
        { "gps_source", "feed" },
    };
    struct rig_position pos;

    for (size_t i = 0; i < sizeof(changes) / sizeof(changes[0]); i++)
    {
        RIG *rig = new_rig();

        TEST_CASE(changes[i][0]);
        TEST_ASSERT(set_conf(rig, "gps_pathname", NO_SUCH_GPS) == RIG_OK);
        gps_service_publish(rig_gps_service(rig), &FIX, rig_monotonic_ms());

        /* The same value again, a refused one and other options change nothing */
        TEST_CHECK(set_conf(rig, "gps_pathname", NO_SUCH_GPS) == RIG_OK);
        TEST_CHECK(set_conf(rig, "gps_source", "auto") == RIG_OK);
        TEST_CHECK(set_conf(rig, "gps_source", "maybe") == -RIG_EINVAL);
        TEST_CHECK(set_conf(rig, "gps_stale_ms", "5000") == RIG_OK);
        TEST_CHECK(rig_get_position(rig, &pos) == RIG_OK);
        TEST_CHECK(pos.fix == RIG_POSITION_FIX_3D);

        TEST_CHECK(set_conf(rig, changes[i][0], changes[i][1]) == RIG_OK);
        TEST_CHECK(rig_get_position(rig, &pos) == RIG_OK);
        TEST_CHECK(pos.fix == RIG_POSITION_FIX_NONE);
        TEST_CHECK(pos.valid == 0);
        TEST_CHECK(rig_cleanup(rig) == RIG_OK);
    }
}


static int fake_get_position(RIG *rig, struct rig_position *pos)
{
    (void) rig;
    *pos = FIX;
    return RIG_OK;
}


static void check_has_source(const char *source, const char *pathname,
                             int has_command, int expected)
{
    RIG *rig = new_rig();
    struct rig_caps *caps = rig->caps;
    struct rig_caps caps_with_command = *caps;

    caps_with_command.get_position = fake_get_position;

    if (has_command)
    {
        rig->caps = &caps_with_command;
    }

    TEST_ASSERT(set_conf(rig, "gps_source", source) == RIG_OK);
    TEST_ASSERT(set_conf(rig, "gps_pathname", pathname) == RIG_OK);
    TEST_CHECK_(gps_service_has_source(rig) == expected,
                "gps_source %s, gps_pathname '%s', %s position command: %d",
                source, pathname, has_command ? "a" : "no", expected);
    rig->caps = caps;
    TEST_CHECK(rig_cleanup(rig) == RIG_OK);
}


static void test_has_source_auto(void)
{
    check_has_source("auto", "", 0, 0);
    check_has_source("auto", NO_SUCH_GPS, 0, 1);
    check_has_source("auto", "", 1, 1);
    check_has_source("auto", NO_SUCH_GPS, 1, 1);
}


static void test_has_source_feed(void)
{
    check_has_source("feed", "", 0, 0);
    check_has_source("feed", NO_SUCH_GPS, 0, 1);
    check_has_source("feed", "", 1, 0);
    check_has_source("feed", NO_SUCH_GPS, 1, 1);
}


static void test_has_source_rig(void)
{
    check_has_source("rig", "", 0, 0);
    check_has_source("rig", NO_SUCH_GPS, 0, 0);
    check_has_source("rig", "", 1, 1);
    check_has_source("rig", NO_SUCH_GPS, 1, 1);
}


static void test_has_source_none(void)
{
    check_has_source("none", "", 0, 0);
    check_has_source("none", NO_SUCH_GPS, 0, 0);
    check_has_source("none", "", 1, 0);
    check_has_source("none", NO_SUCH_GPS, 1, 0);
}


static void test_close_and_reopen(void)
{
    RIG *rig = new_rig();

    TEST_ASSERT(set_conf(rig, "gps_pathname", NO_SUCH_GPS) == RIG_OK);
    TEST_ASSERT(rig_open(rig) == RIG_OK);
    TEST_CHECK(rig_close(rig) == RIG_OK);
    TEST_ASSERT(rig_open(rig) == RIG_OK);
    TEST_CHECK(rig_close(rig) == RIG_OK);
    TEST_CHECK(rig_cleanup(rig) == RIG_OK);
}


TEST_LIST =
{
    { "null_args", test_null_args },
    { "no_source", test_no_source },
    { "conf_roundtrip", test_conf_roundtrip },
    { "conf_defaults", test_conf_defaults },
    { "conf_rejects", test_conf_rejects },
    { "feed_without_fix", test_feed_without_fix },
    { "publish_and_read", test_publish_and_read },
    { "stale", test_stale },
    { "source_none", test_source_none },
    { "new_source_clears_record", test_new_source_clears_record },
    { "has_source_auto", test_has_source_auto },
    { "has_source_feed", test_has_source_feed },
    { "has_source_rig", test_has_source_rig },
    { "has_source_none", test_has_source_none },
    { "close_and_reopen", test_close_and_reopen },
    { NULL, NULL }
};
