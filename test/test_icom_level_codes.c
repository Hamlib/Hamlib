/*
 *  Hamlib Icom level code tests
 *  Copyright (c) 2026 by Hamlib Team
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

/* An Icom rig keeps a 0..1 level or parameter as a code, 0000 to 0255 for
 * most of them. Hamlib reads it as code / 255, and rigctl prints that value
 * with six digits. These tests check that a value read from the rig, printed
 * that way and set again is sent as the code it was read from, for every code
 * and on each path that makes the conversion, and that a value between two
 * codes is sent as the nearer one. A value whose nearest code is off the
 * codes is refused before a frame is sent, and a level in a unit of its
 * own, which is not such a value, is still sent. */

#ifdef HAVE_CONFIG_H
#include "hamlib/config.h"
#endif

#include "testicomsock.h"

#include "acutest.h"
#include "test_debug.h"

#include <math.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "hamlib/rig.h"
#include "hamlib/port.h"
#include "hamlib/rig_state.h"
#include "icom.h"
#include "icom_defs.h"
#include "frame.h"
#include "misc.h"

#define CODE_NOT_SET (-1)
/* For a value set directly: -RIG_EINVAL and no frame, in place of a code */
#define REFUSED (-2)

/* rigctl prints a float level with %g and a float parameter with %f */
#define LEVEL_FORMAT "%g"
#define PARM_FORMAT "%f"

/* Just below the middle of codes 128 and 129: 128.49999994 when times 255 */
#define BELOW_HALF_OF_255 0.503921568f
/* Just below the middle of codes 8 and 9: 8.49999994 when times 240 */
#define BELOW_HALF_OF_240 0.0354166664f

/* The fake rig: one setting, addressed by the bytes that follow the CI-V
 * addresses, holding its data bytes as one BCD number */
struct fake_rig
{
    int fd;
    const unsigned char *setting;
    size_t setting_len;
    size_t code_len;
    pthread_mutex_t lock;
    int code;
    unsigned frames;
};

enum access
{
    BY_LEVEL,
    BY_PARM,
    BY_RAW_LEVEL
};

struct code_case
{
    struct rig_caps *caps;
    enum access access;
    setting_t id;
    unsigned char setting[4];
    size_t setting_len;
    /* The last code read, printed and set again; -1 for none */
    int max_code;
    const char *format;
    /* Values set directly and the code each must be sent as, or REFUSED */
    struct
    {
        float value;
        int code;
    } direct[10];
    /* The data bytes of a setting that is not a code in two bytes */
    size_t data_len;
    /* The setting is an integer, not a 0..1 value */
    int integer;
    /* The rig declares the level as 0..1 in steps of a code, and each value
     * of that range is set too */
    int declared;
};

/* Answers a read of the setting with its code, stores a write and
 * acknowledges it, and refuses every other frame */
static void *run_fake_rig(void *arg)
{
    struct fake_rig *fake = arg;
    unsigned char frame[MAXFRAMELEN];
    size_t length;

    while (read_frame(fake->fd, frame, sizeof(frame), &length) == 0)
    {
        unsigned char reply[MAXFRAMELEN] = { 0xfe, 0xfe };
        size_t reply_len = 4;
        size_t data_len;
        int known;

        if (length < 6) { continue; }

        reply[2] = frame[3];
        reply[3] = frame[2];
        data_len = length - 5 - fake->setting_len;
        known = length >= 5 + fake->setting_len
                && memcmp(frame + 4, fake->setting, fake->setting_len) == 0;

        pthread_mutex_lock(&fake->lock);
        fake->frames++;

        if (known && data_len == 0)
        {
            memcpy(reply + reply_len, fake->setting, fake->setting_len);
            reply_len += fake->setting_len;
            to_bcd_be(reply + reply_len, fake->code, fake->code_len * 2);
            reply_len += fake->code_len;
        }
        else if (known && data_len == fake->code_len)
        {
            fake->code = (int) from_bcd_be(frame + 4 + fake->setting_len,
                                           fake->code_len * 2);
            reply[reply_len++] = ACK;
        }
        else
        {
            reply[reply_len++] = NAK;
        }

        pthread_mutex_unlock(&fake->lock);
        reply[reply_len++] = 0xfd;

        if (write_all(fake->fd, reply, reply_len) != 0) { break; }
    }

    return NULL;
}

static int get_value(RIG *rig, const struct code_case *test, value_t *val)
{
    switch (test->access)
    {
    case BY_LEVEL:
        return rig_get_level(rig, RIG_VFO_CURR, test->id, val);

    case BY_PARM:
        return rig_get_parm(rig, test->id, val);

    default:
        return icom_get_level_raw(rig, test->id, test->setting[0],
                                  test->setting[1], 0, NULL, val);
    }
}

static int set_value(RIG *rig, const struct code_case *test, value_t val)
{
    switch (test->access)
    {
    case BY_LEVEL:
        return rig_set_level(rig, RIG_VFO_CURR, test->id, val);

    case BY_PARM:
        return rig_set_parm(rig, test->id, val);

    default:
        return icom_set_level_raw(rig, test->id, test->setting[0],
                                  test->setting[1], 0, NULL, 2, val);
    }
}

static void check_codes_sent(const struct code_case *test)
{
    struct fake_rig fake = { .fd = -1, .code = CODE_NOT_SET };
    struct icom_priv_data *priv;
    int sockets[2];
    pthread_t thread;
    RIG *rig;
    int code;
    size_t i;
    int changed = 0;
    int first_code = 0;
    int first_sent = 0;
    char first_text[32] = "";

#ifdef _WIN32
    WSADATA wsa_data;

    TEST_ASSERT(WSAStartup(MAKEWORD(2, 2), &wsa_data) == 0);
#endif

    rig_register(test->caps);
    rig = rig_init(test->caps->rig_model);
    TEST_ASSERT(rig != NULL);
    TEST_ASSERT(open_test_connection(sockets) == 0);

    fake.fd = sockets[1];
    fake.setting = test->setting;
    fake.setting_len = test->setting_len;
    fake.code_len = test->data_len ? test->data_len : 2;
    pthread_mutex_init(&fake.lock, NULL);
    TEST_ASSERT(pthread_create(&thread, NULL, run_fake_rig, &fake) == 0);

    RIGPORT(rig)->fd = sockets[0];
    RIGPORT(rig)->type.rig = RIG_PORT_NETWORK;
    RIGPORT(rig)->timeout = 250;
    RIGPORT(rig)->retry = 0;
    priv = (struct icom_priv_data *) STATE(rig)->priv;
    priv->serial_USB_echo_off = 1;
    STATE(rig)->comm_state = 1;
    rig_set_current_vfo_state(rig, RIG_VFO_A);

    for (code = 0; code <= test->max_code; code++)
    {
        char text[32];
        value_t val;
        int sent;
        int retval;

        pthread_mutex_lock(&fake.lock);
        fake.code = code;
        pthread_mutex_unlock(&fake.lock);

        retval = get_value(rig, test, &val);

        if (!TEST_CHECK_(retval == RIG_OK, "code %d: get returned %d", code,
                         retval))
        {
            break;
        }

        if (test->integer)
        {
            snprintf(text, sizeof(text), "%d", val.i);
        }
        else
        {
            snprintf(text, sizeof(text), test->format, val.f);
            val.f = strtof(text, NULL);
        }

        pthread_mutex_lock(&fake.lock);
        fake.code = CODE_NOT_SET;
        pthread_mutex_unlock(&fake.lock);

        retval = set_value(rig, test, val);

        pthread_mutex_lock(&fake.lock);
        sent = fake.code;
        pthread_mutex_unlock(&fake.lock);

        if (!TEST_CHECK_(retval == RIG_OK, "code %d: set returned %d", code,
                         retval))
        {
            break;
        }

        if (sent != code && changed++ == 0)
        {
            first_code = code;
            first_sent = sent;
            snprintf(first_text, sizeof(first_text), "%s", text);
        }
    }

    TEST_CHECK_(changed == 0,
                "%d of %d codes changed, the first: %d read as %s, set as %d",
                changed, test->max_code + 1, first_code, first_text,
                first_sent);

    /* Nothing more is sent to a rig that failed a read or a set above */
    for (i = 0; code > test->max_code
            && i < sizeof(test->direct) / sizeof(test->direct[0]); i++)
    {
        value_t val = { .f = test->direct[i].value };
        unsigned frames;
        int sent;
        int retval;

        if (val.f == 0) { continue; }

        pthread_mutex_lock(&fake.lock);
        fake.code = CODE_NOT_SET;
        frames = fake.frames;
        pthread_mutex_unlock(&fake.lock);

        retval = set_value(rig, test, val);

        pthread_mutex_lock(&fake.lock);
        sent = fake.code;
        frames = fake.frames - frames;
        pthread_mutex_unlock(&fake.lock);

        if (test->direct[i].code == REFUSED)
        {
            TEST_CHECK_(retval == -RIG_EINVAL && frames == 0,
                        "%.9g returned %d with %u frames sent, not refused",
                        val.f, retval, frames);
        }
        else
        {
            TEST_CHECK_(retval == RIG_OK && sent == test->direct[i].code,
                        "%.9g set as %d (returned %d), not as %d",
                        val.f, sent, retval, test->direct[i].code);
        }
    }

    if (test->declared && code > test->max_code)
    {
        const gran_t *gran = &rig->caps->level_gran[rig_setting2idx(test->id)];
        /* a float object: the constant alone may keep more precision (x87) */
        float code_step = 1.0f / 255.0f;
        int steps = 0;
        int step;

        TEST_CHECK_(gran->min.f == 0, "declared minimum %g, not 0",
                    gran->min.f);
        TEST_CHECK_(gran->max.f == 1, "declared maximum %g, not 1",
                    gran->max.f);

        if (TEST_CHECK_(gran->step.f == code_step,
                        "declared step %g, not 1/255", gran->step.f))
        {
            steps = (int) lround((gran->max.f - gran->min.f) / gran->step.f);
        }

        for (step = 0; step <= steps; step++)
        {
            value_t val = { .f = gran->min.f + step * gran->step.f };
            int retval = set_value(rig, test, val);

            if (!TEST_CHECK_(retval == RIG_OK,
                             "declared value %.9g: set returned %d",
                             val.f, retval))
            {
                break;
            }
        }
    }

    stop_test_peer(sockets, thread);
    pthread_mutex_destroy(&fake.lock);
    STATE(rig)->comm_state = 0;
    RIGPORT(rig)->fd = -1;
    rig_cleanup(rig);
    /* so that the next test run in this process can register the model */
    TEST_CHECK(rig_unregister(test->caps->rig_model) == RIG_OK);

#ifdef _WIN32
    WSACleanup();
#endif
}

/* icom_set_level(), the path of most levels: RF power is 14 0A. 0.1f added
 * ten times is 1.00000012, still nearest to the last code; 50 is a percent
 * given for a fraction */
void test_level_code_survives(void)
{
    static const struct code_case test =
    {
        &ic7600_caps, BY_LEVEL, RIG_LEVEL_RFPOWER,
        { C_CTL_LVL, S_LVL_RFPOWER }, 2, 255, LEVEL_FORMAT,
        {
            { BELOW_HALF_OF_255, 128 }, { 0.5f, 128 },
            { -0.001f, 0 }, { 1.00000012f, 255 },
            { -0.003f, REFUSED }, { 1.003f, REFUSED }, { 50.0f, REFUSED },
            { NAN, REFUSED }, { INFINITY, REFUSED }, { -INFINITY, REFUSED }
        }
    };

    check_codes_sent(&test);
}

/* icom_set_cmd(), the path of the settings a rig lists as extra commands:
 * the IC-7600's backlight is 1A 05 00 38 */
void test_extra_command_code_survives(void)
{
    static const struct code_case test =
    {
        &ic7600_caps, BY_PARM, RIG_PARM_BACKLIGHT,
        { C_CTL_MEM, S_MEM_PARM, 0x00, 0x38 }, 4, 255,
        PARM_FORMAT,
        { { BELOW_HALF_OF_255, 128 }, { 0.5f, 128 }, { 1.003f, REFUSED } }
    };

    check_codes_sent(&test);
}

/* icom_set_level_raw(), offered to the rig files for a level of their own */
void test_raw_level_code_survives(void)
{
    static const struct code_case test =
    {
        &ic7600_caps, BY_RAW_LEVEL, RIG_LEVEL_AF, { C_CTL_LVL, S_LVL_AF }, 2,
        255, LEVEL_FORMAT,
        { { BELOW_HALF_OF_255, 128 }, { 0.5f, 128 }, { 1.003f, REFUSED } }
    };

    check_codes_sent(&test);
}

/* The IC-R75's noise reduction, 14 06, reads 1.0 at code 240 and takes
 * the codes up to 255 as the other levels do: 1.0625 is the last one */
void test_icr75_nr_code_survives(void)
{
    static const struct code_case test =
    {
        &icr75_caps, BY_LEVEL, RIG_LEVEL_NR, { C_CTL_LVL, S_LVL_NR }, 2, 255,
        LEVEL_FORMAT,
        {
            { BELOW_HALF_OF_240, 8 }, { 1.0625f, 255 },
            { -0.003f, REFUSED }, { 1.07f, REFUSED }
        }
    };

    check_codes_sent(&test);
}

/* The IC-R75 sets its backlight, 1A 02 21, in its own rig file */
void test_icr75_backlight_code_survives(void)
{
    static const struct code_case test =
    {
        &icr75_caps, BY_PARM, RIG_PARM_BACKLIGHT,
        { C_CTL_MEM, S_MEM_MODE_SLCT, S_PRM_BACKLT }, 3, 255,
        PARM_FORMAT,
        { { BELOW_HALF_OF_255, 128 }, { 0.5f, 128 }, { 1.003f, REFUSED } }
    };

    check_codes_sent(&test);
}

/* The levels below are of float type too, but in a unit of their own, so
 * a value outside 0..1 is theirs to take. The IC-R75's passband tuning,
 * 14 07, is in Hz around code 128, ten to a code */
void test_icr75_pbt_in_hz_is_sent(void)
{
    static const struct code_case test =
    {
        &icr75_caps, BY_LEVEL, RIG_LEVEL_PBT_IN, { C_CTL_LVL, S_LVL_PBTIN },
        2, -1, LEVEL_FORMAT, { { -500.0f, 78 } }
    };

    check_codes_sent(&test);
}

/* The AGC time, 1A 04, is in seconds and sent as its place in a table:
 * 2 s is the ninth entry */
void test_agc_time_in_seconds_is_sent(void)
{
    static const struct code_case test =
    {
        &ic7600_caps, BY_LEVEL, RIG_LEVEL_AGC_TIME, { C_CTL_MEM, 0x04 }, 2,
        -1, LEVEL_FORMAT, { { 2.0f, 8 } }, .data_len = 1
    };

    check_codes_sent(&test);
}

/* The scope's reference level, 27 19 00, is in dB: -10 dB is sent as
 * 10 00 and the sign 01 */
void test_spectrum_ref_in_db_is_sent(void)
{
    static const struct code_case test =
    {
        &ic7300_caps, BY_LEVEL, RIG_LEVEL_SPECTRUM_REF,
        { C_CTL_SCP, S_SCP_REF, 0x00 }, 3, -1, LEVEL_FORMAT,
        { { -10.0f, 100001 } }, .data_len = 3
    };

    check_codes_sent(&test);
}

/* The IC-746PRO sets its backlight, 1A 05 02, in its own rig file */
void test_ic746pro_backlight_code_survives(void)
{
    static const struct code_case test =
    {
        &ic746pro_caps, BY_PARM, RIG_PARM_BACKLIGHT,
        { C_CTL_MEM, S_MEM_PARM, 0x02 }, 3, 255,
        PARM_FORMAT,
        { { BELOW_HALF_OF_255, 128 }, { 0.5f, 128 }, { 1.003f, REFUSED } }
    };

    check_codes_sent(&test);
}

/* Its confirmation beep, 1A 05 06, is one byte: 00 for off, 01 for on */
void test_ic746pro_beep_code_survives(void)
{
    static const struct code_case test =
    {
        &ic746pro_caps, BY_PARM, RIG_PARM_BEEP,
        { C_CTL_MEM, S_MEM_PARM, 0x06 }, 3, 1, .data_len = 1, .integer = 1
    };

    check_codes_sent(&test);
}

/* The noise blanker level is 14 12: a rig that takes the shared range table
 * must declare the range of the codes for it and accept each of its values */
void test_nb_declared_values_are_sent(void)
{
    static const struct code_case test =
    {
        &ic7600_caps, BY_LEVEL, RIG_LEVEL_NB,
        { C_CTL_LVL, S_LVL_NB }, 2, 255, LEVEL_FORMAT,
        .declared = 1
    };

    check_codes_sent(&test);
}

TEST_LIST =
{
    { "level_code_survives", test_level_code_survives },
    { "extra_command_code_survives", test_extra_command_code_survives },
    { "raw_level_code_survives", test_raw_level_code_survives },
    { "icr75_nr_code_survives", test_icr75_nr_code_survives },
    { "icr75_backlight_code_survives", test_icr75_backlight_code_survives },
    { "icr75_pbt_in_hz_is_sent", test_icr75_pbt_in_hz_is_sent },
    { "agc_time_in_seconds_is_sent", test_agc_time_in_seconds_is_sent },
    { "spectrum_ref_in_db_is_sent", test_spectrum_ref_in_db_is_sent },
    {
        "ic746pro_backlight_code_survives",
        test_ic746pro_backlight_code_survives
    },
    { "ic746pro_beep_code_survives", test_ic746pro_beep_code_survives },
    { "nb_declared_values_are_sent", test_nb_declared_values_are_sent },
    { NULL, NULL }
};
