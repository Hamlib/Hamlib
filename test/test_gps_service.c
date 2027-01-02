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

#include <pthread.h>
#include <stdint.h>
#include <string.h>

#include "gps.h"
#include "misc.h"
#include "rig_internal.h"

#define NO_SUCH_GPS "/nonexistent/gps"

/* A ceiling for slow machines, not the design */
#define WAIT_MS 8000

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


static int fake_get_time(RIG *rig, struct rig_time *t)
{
    (void) rig;
    (void) t;
    return -RIG_ENAVAIL;
}


/* The model always has a position command, which is no source of time. */
static void check_has_time_source(const char *source, const char *pathname,
                                  int has_entry, int expected)
{
    RIG *rig = new_rig();
    struct rig_caps *caps = rig->caps;
    struct rig_caps caps_with_commands = *caps;

    caps_with_commands.get_position = fake_get_position;
    caps_with_commands.get_time = has_entry ? fake_get_time : NULL;
    rig->caps = &caps_with_commands;

    TEST_ASSERT(set_conf(rig, "gps_source", source) == RIG_OK);
    TEST_ASSERT(set_conf(rig, "gps_pathname", pathname) == RIG_OK);
    TEST_CHECK_(gps_service_has_time_source(rig) == expected,
                "gps_source %s, gps_pathname '%s', %s get_time entry: %d",
                source, pathname, has_entry ? "a" : "no", expected);
    rig->caps = caps;
    TEST_CHECK(rig_cleanup(rig) == RIG_OK);
}


static void test_has_time_source(void)
{
    check_has_time_source("auto", "", 0, 0);
    check_has_time_source("auto", NO_SUCH_GPS, 0, 1);
    check_has_time_source("auto", "", 1, 1);
    check_has_time_source("feed", "", 1, 0);
    check_has_time_source("feed", NO_SUCH_GPS, 0, 1);
    check_has_time_source("rig", NO_SUCH_GPS, 0, 0);
    check_has_time_source("rig", "", 1, 1);
    check_has_time_source("none", NO_SUCH_GPS, 1, 0);
}


/* --- The radio's own position command ------------------------------------ */

/* What the fake command answers, and how often it was asked */
static struct
{
    struct rig_position pos;
    int ret;
    int delay_ms;
    int asked;
} command;


static int asked(void)
{
    return __atomic_load_n(&command.asked, __ATOMIC_SEQ_CST);
}


static int answer_position(RIG *rig, struct rig_position *pos)
{
    (void) rig;
    __atomic_add_fetch(&command.asked, 1, __ATOMIC_SEQ_CST);

    if (command.delay_ms > 0)
    {
        hl_usleep(command.delay_ms * 1000);
    }

    *pos = command.pos;
    return command.ret;
}


/* An open dummy rig whose model has the fake command. */
static RIG *open_rig_with_command(struct rig_caps *caps)
{
    RIG *rig = new_rig();

    *caps = *rig->caps;
    caps->get_position = answer_position;
    rig->caps = caps;
    memset(&command, 0, sizeof(command));
    command.pos = FIX;
    command.pos.origin = RIG_POSITION_ORIGIN_UNKNOWN;
    TEST_ASSERT(rig_open(rig) == RIG_OK);
    return rig;
}


static void test_command_is_cached(void)
{
    struct rig_caps caps;
    struct rig_position pos;
    RIG *rig = open_rig_with_command(&caps);

    TEST_CHECK(asked() == 0);
    TEST_CHECK(rig_get_position(rig, &pos) == RIG_OK);
    TEST_CHECK(pos.latitude == 41.406667);
    TEST_CHECK(pos.origin == RIG_POSITION_ORIGIN_RIG);
    TEST_CHECK(pos.age_ms == 0);

    hl_usleep(150 * 1000);      /* the clock may tick in 16 ms steps */
    memset(&pos, 0xff, sizeof(pos));
    TEST_CHECK(rig_get_position(rig, &pos) == RIG_OK);
    TEST_CHECK(pos.latitude == 41.406667);
    TEST_CHECK(pos.origin == RIG_POSITION_ORIGIN_RIG);
    TEST_CHECK_(pos.age_ms >= 100 && pos.age_ms < 1000, "age_ms %u",
                (unsigned) pos.age_ms);
    TEST_CHECK(pos.flags == 0);
    TEST_CHECK(asked() == 1);

    hl_usleep(1000 * 1000);
    TEST_CHECK(rig_get_position(rig, &pos) == RIG_OK);
    TEST_CHECK(pos.age_ms == 0);
    TEST_CHECK(asked() == 2);
    TEST_CHECK(rig_cleanup(rig) == RIG_OK);
}


/* The age that the radio gives grows from its answer on, for the caller that
 * asked and for those after it. The time the question took does not count. */
static void test_command_age_and_stale(void)
{
    struct rig_caps caps;
    struct rig_position pos;
    RIG *rig = open_rig_with_command(&caps);

    command.pos.age_ms = 5000;
    command.delay_ms = 700;
    TEST_ASSERT(set_conf(rig, "gps_stale_ms", "4000") == RIG_OK);
    TEST_CHECK(rig_get_position(rig, &pos) == RIG_OK);
    TEST_CHECK_(pos.age_ms == 5000, "age_ms %u", (unsigned) pos.age_ms);
    TEST_CHECK_(pos.flags == RIG_POSITION_FLAG_STALE, "the first caller too");
    TEST_CHECK(pos.latitude == 41.406667);

    hl_usleep(150 * 1000);
    TEST_CHECK(rig_get_position(rig, &pos) == RIG_OK);
    TEST_CHECK_(pos.age_ms >= 5100 && pos.age_ms < 5700, "age_ms %u",
                (unsigned) pos.age_ms);
    TEST_CHECK(pos.flags == RIG_POSITION_FLAG_STALE);
    TEST_CHECK(asked() == 1);

    /* below the limit, from the kept answer or from a new one */
    TEST_ASSERT(set_conf(rig, "gps_stale_ms", "60000") == RIG_OK);
    TEST_CHECK(rig_get_position(rig, &pos) == RIG_OK);
    TEST_CHECK(pos.flags == 0);
    TEST_CHECK(rig_cleanup(rig) == RIG_OK);
}


/* A position that the radio or a server calls stale is stale. */
static void test_command_says_stale(void)
{
    struct rig_caps caps;
    struct rig_position pos;
    RIG *rig = open_rig_with_command(&caps);

    command.pos.flags = RIG_POSITION_FLAG_STALE;

    for (int i = 0; i < 2; i++)
    {
        TEST_CHECK(rig_get_position(rig, &pos) == RIG_OK);
        TEST_CHECK(pos.flags == RIG_POSITION_FLAG_STALE);
        TEST_CHECK(pos.latitude == 41.406667);
    }

    TEST_CHECK(rig_cleanup(rig) == RIG_OK);
}


static void test_command_error_is_remembered(void)
{
    static const int codes[][2] =
    {
        { -RIG_ETIMEOUT, -RIG_ETIMEOUT },
        { -RIG_EPROTO, -RIG_EPROTO },
        { -RIG_ENIMPL, -RIG_ENAVAIL },
        { -RIG_ENAVAIL, -RIG_ENAVAIL },
    };

    for (size_t i = 0; i < sizeof(codes) / sizeof(codes[0]); i++)
    {
        struct rig_caps caps;
        struct rig_position pos;
        RIG *rig = open_rig_with_command(&caps);

        command.ret = codes[i][0];
        TEST_CHECK(rig_get_position(rig, &pos) == codes[i][1]);
        TEST_CHECK(rig_get_position(rig, &pos) == codes[i][1]);
        TEST_CHECK_(asked() == 1, "%s: asked %d times",
                    rigerror2(codes[i][0]), asked());
        TEST_CHECK(rig_cleanup(rig) == RIG_OK);
    }
}


/* A radio that takes longer than the second to fail is not asked at once
 * again: the second counts from its answer. */
static void test_command_slow_error(void)
{
    struct rig_caps caps;
    struct rig_position pos;
    RIG *rig = open_rig_with_command(&caps);

    command.ret = -RIG_ETIMEOUT;
    command.delay_ms = 1200;
    TEST_CHECK(rig_get_position(rig, &pos) == -RIG_ETIMEOUT);
    TEST_CHECK(rig_get_position(rig, &pos) == -RIG_ETIMEOUT);
    TEST_CHECK(asked() == 1);

    /* and after it, a radio that is back is read */
    hl_usleep(1100 * 1000);
    command.ret = RIG_OK;
    command.delay_ms = 0;
    TEST_CHECK(rig_get_position(rig, &pos) == RIG_OK);
    TEST_CHECK(asked() == 2);
    TEST_CHECK(rig_cleanup(rig) == RIG_OK);
}


static void test_command_cache_is_cleared(void)
{
    struct rig_caps caps;
    struct rig_position pos;
    RIG *rig = open_rig_with_command(&caps);

    TEST_CHECK(rig_get_position(rig, &pos) == RIG_OK);
    TEST_CHECK(rig_close(rig) == RIG_OK);
    TEST_CHECK(rig_get_position(rig, &pos) == -RIG_ENAVAIL);
    TEST_ASSERT(rig_open(rig) == RIG_OK);
    TEST_CHECK(rig_get_position(rig, &pos) == RIG_OK);
    TEST_CHECK(asked() == 2);

    TEST_CHECK(set_conf(rig, "gps_source", "rig") == RIG_OK);
    TEST_CHECK(rig_get_position(rig, &pos) == RIG_OK);
    TEST_CHECK(asked() == 3);

    TEST_CHECK(set_conf(rig, "gps_pathname", NO_SUCH_GPS) == RIG_OK);
    TEST_CHECK(rig_get_position(rig, &pos) == RIG_OK);
    TEST_CHECK(asked() == 4);

    /* other options and the same value again change nothing */
    TEST_CHECK(set_conf(rig, "gps_source", "rig") == RIG_OK);
    TEST_CHECK(set_conf(rig, "gps_stale_ms", "5000") == RIG_OK);
    TEST_CHECK(rig_get_position(rig, &pos) == RIG_OK);
    TEST_CHECK(asked() == 4);
    TEST_CHECK(rig_cleanup(rig) == RIG_OK);
}


struct caller
{
    RIG *rig;
    struct rig_position pos;
    int ret;
};


static void *call_get_position(void *arg)
{
    struct caller *c = arg;

    c->ret = rig_get_position(c->rig, &c->pos);
    return NULL;
}


static void test_command_two_threads(void)
{
    struct rig_caps caps;
    struct caller callers[2];
    pthread_t threads[2];
    RIG *rig = open_rig_with_command(&caps);

    command.delay_ms = 300;

    for (int i = 0; i < 2; i++)
    {
        callers[i].rig = rig;
        TEST_ASSERT(pthread_create(&threads[i], NULL, call_get_position,
                                   &callers[i]) == 0);
    }

    for (int i = 0; i < 2; i++)
    {
        TEST_ASSERT(pthread_join(threads[i], NULL) == 0);
        TEST_CHECK(callers[i].ret == RIG_OK);
        TEST_CHECK(callers[i].pos.latitude == 41.406667);
    }

    TEST_CHECK_(asked() == 1, "asked %d times", asked());
    TEST_CHECK(rig_cleanup(rig) == RIG_OK);
}


/* rig_close() waits for the answer under way, and the answer does not live on
 * into the next opening. */
static void test_command_during_close(void)
{
    struct rig_caps caps;
    struct caller caller;
    struct rig_position pos;
    pthread_t thread;
    RIG *rig = open_rig_with_command(&caps);

    command.delay_ms = 300;
    caller.rig = rig;
    TEST_ASSERT(pthread_create(&thread, NULL, call_get_position, &caller) == 0);

    for (int64_t end = rig_monotonic_ms() + WAIT_MS;
            asked() == 0 && rig_monotonic_ms() < end;)
    {
        hl_usleep(1000);
    }

    TEST_CHECK_(asked() == 1, "the thread asks the radio");
    TEST_CHECK(rig_close(rig) == RIG_OK);
    TEST_ASSERT(pthread_join(thread, NULL) == 0);
    TEST_CHECK(caller.ret == RIG_OK);
    TEST_ASSERT(rig_open(rig) == RIG_OK);
    TEST_CHECK(rig_get_position(rig, &pos) == RIG_OK);
    TEST_CHECK(asked() == 2);
    TEST_CHECK(rig_cleanup(rig) == RIG_OK);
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


/* Names only: none of these devices exists, and none is looked for. */
static void test_cu_tty_pair(void)
{
    static const struct
    {
        const char *a, *b;
        int expected;
    } cases[] =
    {
        { "/dev/cu.usbserial-TEST1", "/dev/tty.usbserial-TEST1", 1 },
        { "/dev/cu.usbserial-TEST1", "/dev/tty.usbserial-TEST2", 0 },
        { "/dev/cu.usbserial-TEST1", "/dev/tty.usbserial-TEST", 0 },
        { "/dev/cu.usbserial-TEST1", "/dev/cu.usbserial-TEST2", 0 },
        { "/dev/cu.", "/dev/tty.", 0 },
        { "/dev/cuTEST1", "/dev/ttyTEST1", 0 },
        { "cu.usbserial-TEST1", "tty.usbserial-TEST1", 0 },
        { "", "", 0 },
    };

    for (size_t i = 0; i < sizeof(cases) / sizeof(cases[0]); i++)
    {
        TEST_CASE_("%s, %s", cases[i].a, cases[i].b);
        TEST_CHECK(gps_is_cu_tty_pair(cases[i].a, cases[i].b)
                   == cases[i].expected);
        TEST_CHECK(gps_is_cu_tty_pair(cases[i].b, cases[i].a)
                   == cases[i].expected);
    }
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
    { "has_time_source", test_has_time_source },
    { "command_is_cached", test_command_is_cached },
    { "command_age_and_stale", test_command_age_and_stale },
    { "command_says_stale", test_command_says_stale },
    { "command_error_is_remembered", test_command_error_is_remembered },
    { "command_slow_error", test_command_slow_error },
    { "command_cache_is_cleared", test_command_cache_is_cleared },
    { "command_two_threads", test_command_two_threads },
    { "command_during_close", test_command_during_close },
    { "close_and_reopen", test_close_and_reopen },
    { "cu_tty_pair", test_cu_tty_pair },
    { NULL, NULL }
};
