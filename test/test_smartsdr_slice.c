/*
 *  Hamlib SmartSDR slice, VFO and split tests
 *  Copyright (c) 2026 by Mikael Nousiainen OH3BHX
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

/* A slice is a whole receiver, so this radio reaches split by putting a second
 * one on the air rather than by switching a VFO. Which slice each call lands
 * on is the thing worth checking, and it is only visible on the wire, so each
 * case drives the public API against the mock radio and reads back what the
 * radio was told. */

#include "acutest.h"

#include <stdio.h>
#include <string.h>
#include <unistd.h>

#include <hamlib/rig.h>
#include <hamlib/riglist.h>
#include <hamlib/rig_state.h>

#include "smartsdr_mock.h"
#include "smartsdr_priv.h"
#include "smartsdr_props.h"
#include "smartsdr_session.h"
#include "smartsdr_slice.h"

#define MOCK_TIMEOUT_MS   "300"
#define MOCK_LIVENESS_MS  "5000"


static struct smartsdr_priv_data *priv_of(RIG *rig)
{
    struct rig_state *rs = (struct rig_state *)rig_data_pointer(rig, RIG_PTRX_STATE);
    return (struct smartsdr_priv_data *)rs->priv;
}


static RIG *open_model_on_mock(struct smartsdr_mock *m, rig_model_t model)
{
    RIG *rig = rig_init(model);
    char path[64];

    if (!rig)
    {
        TEST_ASSERT(0 && "rig_init failed");
    }

    smartsdr_mock_pathname(m, path, sizeof(path));
    rig_set_conf(rig, rig_token_lookup(rig, "rig_pathname"), path);
    rig_set_conf(rig, rig_token_lookup(rig, "timeout"), MOCK_TIMEOUT_MS);
    rig_set_conf(rig, rig_token_lookup(rig, "retry"), "0");
    rig_set_conf(rig, rig_token_lookup(rig, "timeout_retry"), "0");
    rig_set_conf(rig, rig_token_lookup(rig, "liveness_timeout"),
                 MOCK_LIVENESS_MS);

    if (rig_open(rig) != RIG_OK)
    {
        rig_cleanup(rig);
        smartsdr_mock_stop(m);
        TEST_ASSERT(0 && "rig_open against the mock failed");
    }

    return rig;
}


static RIG *open_on_mock(struct smartsdr_mock *m)
{
    return open_model_on_mock(m, RIG_MODEL_SMARTSDR);
}


static void close_on_mock(RIG *rig, struct smartsdr_mock *m)
{
    rig_close(rig);
    rig_cleanup(rig);
    smartsdr_mock_stop(m);
}


/* ================================================================== */
/* Which VFO names mean the second receiver                            */
/* ================================================================== */

/* The radio letters its slices A-H, so Main and Sub name the two receivers.
 * A and B are accepted as the names an application is most likely to use, and
 * TX means whichever slice holds the transmitter. Anything else is refused
 * rather than silently treated as the first receiver. */
void test_vfo_names_map_to_the_right_receiver(void)
{
    TEST_CHECK(smartsdr_vfo_is_sub(RIG_VFO_MAIN) == 0);
    TEST_CHECK(smartsdr_vfo_is_sub(RIG_VFO_MAIN_A) == 0);
    TEST_CHECK(smartsdr_vfo_is_sub(RIG_VFO_A) == 0);
    TEST_CHECK(smartsdr_vfo_is_sub(RIG_VFO_CURR) == 0);

    TEST_CHECK(smartsdr_vfo_is_sub(RIG_VFO_SUB) == 1);
    TEST_CHECK(smartsdr_vfo_is_sub(RIG_VFO_SUB_A) == 1);
    TEST_CHECK(smartsdr_vfo_is_sub(RIG_VFO_B) == 1);
    TEST_CHECK(smartsdr_vfo_is_sub(RIG_VFO_TX) == 1);

    TEST_CHECK(smartsdr_vfo_is_sub(RIG_VFO_C) < 0);
    TEST_MSG("a VFO this radio has no receiver for must be refused");
}


/* ================================================================== */
/* Selecting a receiver                                                */
/* ================================================================== */

/* The mock radio has one slice, so there is no second receiver to select and
 * saying so beats addressing the first one by accident. */
void test_selecting_sub_without_a_second_slice_is_refused(void)
{
    struct smartsdr_mock m;
    RIG *rig;

    smartsdr_mock_start(&m);
    TEST_ASSERT(m.started);

    rig = open_on_mock(&m);
    smartsdr_mock_forget(&m);

    TEST_CHECK(rig_set_vfo(rig, RIG_VFO_SUB) == -RIG_ENAVAIL);

    close_on_mock(rig, &m);
}


void test_reading_the_vfo_reports_main_with_one_slice(void)
{
    struct smartsdr_mock m;
    RIG *rig;
    vfo_t vfo = RIG_VFO_NONE;

    smartsdr_mock_start(&m);
    TEST_ASSERT(m.started);

    rig = open_on_mock(&m);

    TEST_CHECK(rig_get_vfo(rig, &vfo) == RIG_OK);
    TEST_CHECK(vfo == RIG_VFO_MAIN);
    TEST_MSG("with no active second receiver the answer is Main");

    close_on_mock(rig, &m);
}


/* ================================================================== */
/* Split                                                               */
/* ================================================================== */

/* Turning split on puts a second slice on the air: the radio is asked for one
 * and the transmitter is moved to it. Setting tx=1 anywhere clears it
 * everywhere else, so the first slice needs no separate command. */
void test_split_on_creates_a_slice_and_gives_it_the_transmitter(void)
{
    struct smartsdr_mock m;
    RIG *rig;

    smartsdr_mock_start(&m);
    TEST_ASSERT(m.started);
    smartsdr_mock_reply(&m, "slice create", "1");

    rig = open_on_mock(&m);
    smartsdr_mock_forget(&m);

    TEST_CHECK(rig_set_split_vfo(rig, RIG_VFO_CURR, RIG_SPLIT_ON,
                                 RIG_VFO_SUB) == RIG_OK);

    TEST_CHECK(smartsdr_mock_saw(&m, "slice create"));
    TEST_MSG("split needs a second receiver to transmit on");
    TEST_CHECK(smartsdr_mock_saw(&m, "slice set 1 tx=1"));
    TEST_MSG("the transmitter must move to the slice that was created");

    close_on_mock(rig, &m);
}


/* Asking twice must not leave a second slice behind on the radio. */
void test_split_on_twice_creates_only_one_slice(void)
{
    struct smartsdr_mock m;
    RIG *rig;

    smartsdr_mock_start(&m);
    TEST_ASSERT(m.started);
    smartsdr_mock_reply(&m, "slice create", "1");

    rig = open_on_mock(&m);
    rig_set_split_vfo(rig, RIG_VFO_CURR, RIG_SPLIT_ON, RIG_VFO_SUB);
    smartsdr_mock_forget(&m);

    TEST_CHECK(rig_set_split_vfo(rig, RIG_VFO_CURR, RIG_SPLIT_ON,
                                 RIG_VFO_SUB) == RIG_OK);
    TEST_CHECK(!smartsdr_mock_saw(&m, "slice create"));
    TEST_MSG("already split, so nothing more should be asked of the radio");

    close_on_mock(rig, &m);
}


/* Turning split off brings the transmitter home and hands back the slice this
 * backend borrowed, rather than leaving the operator an extra receiver. */
void test_split_off_returns_the_transmitter_and_the_slice(void)
{
    struct smartsdr_mock m;
    RIG *rig;

    smartsdr_mock_start(&m);
    TEST_ASSERT(m.started);
    smartsdr_mock_reply(&m, "slice create", "1");

    rig = open_on_mock(&m);
    rig_set_split_vfo(rig, RIG_VFO_CURR, RIG_SPLIT_ON, RIG_VFO_SUB);
    smartsdr_mock_forget(&m);

    TEST_CHECK(rig_set_split_vfo(rig, RIG_VFO_CURR, RIG_SPLIT_OFF,
                                 RIG_VFO_CURR) == RIG_OK);

    TEST_CHECK(smartsdr_mock_saw(&m, "slice set 0 tx=1"));
    TEST_MSG("the transmitter belongs back on this rig's own slice");
    TEST_CHECK(smartsdr_mock_saw(&m, "slice remove 1"));
    TEST_MSG("a slice this backend created must be given back");

    close_on_mock(rig, &m);
}


/* A slice the operator already had is not this backend's to remove. */
void test_split_off_leaves_a_slice_it_did_not_create(void)
{
    struct smartsdr_mock m;
    RIG *rig;

    smartsdr_mock_start(&m);
    TEST_ASSERT(m.started);

    rig = open_on_mock(&m);
    smartsdr_mock_forget(&m);

    /* No split was turned on here, so nothing was borrowed. */
    TEST_CHECK(rig_set_split_vfo(rig, RIG_VFO_CURR, RIG_SPLIT_OFF,
                                 RIG_VFO_CURR) == RIG_OK);
    TEST_CHECK(!smartsdr_mock_saw(&m, "slice remove"));

    close_on_mock(rig, &m);
}


/* ================================================================== */
/* Tuning the transmit slice                                           */
/* ================================================================== */

/* The split frequency belongs to whichever slice holds the transmitter, which
 * is the whole point of split; tuning this rig's own slice would move the
 * receiver instead. */
void test_split_freq_tunes_the_transmit_slice(void)
{
    struct smartsdr_mock m;
    RIG *rig;

    smartsdr_mock_start(&m);
    TEST_ASSERT(m.started);
    smartsdr_mock_reply(&m, "slice create", "1");

    rig = open_on_mock(&m);
    rig_set_split_vfo(rig, RIG_VFO_CURR, RIG_SPLIT_ON, RIG_VFO_SUB);
    smartsdr_mock_forget(&m);

    TEST_CHECK(rig_set_split_freq(rig, RIG_VFO_CURR, 14200000.0) == RIG_OK);

    TEST_CHECK(smartsdr_mock_saw(&m, "slice tune 1 14.200000"));
    TEST_MSG("the transmit slice is the one that moves");
    TEST_CHECK(!smartsdr_mock_saw(&m, "slice tune 0"));
    TEST_MSG("the receive slice must stay where it is");

    close_on_mock(rig, &m);
}


/* Setting a mode makes the radio reset that slice's filters to the mode's
 * default, so a width supplied in the same call has to be sent afterwards or it
 * is thrown away. Nothing pinned the order, and both commands are sent either
 * way, so presence alone cannot tell a working sequence from a broken one. */
void test_split_mode_sends_the_width_after_the_mode(void)
{
    struct smartsdr_mock m;
    RIG *rig;

    smartsdr_mock_start(&m);
    TEST_ASSERT(m.started);
    smartsdr_mock_reply(&m, "slice create", "1");

    rig = open_on_mock(&m);
    TEST_CHECK(rig_set_split_vfo(rig, RIG_VFO_CURR, RIG_SPLIT_ON,
                                 RIG_VFO_SUB) == RIG_OK);
    smartsdr_mock_forget(&m);

    TEST_CHECK(rig_set_split_mode(rig, RIG_VFO_SUB, RIG_MODE_LSB,
                                  2400) == RIG_OK);

    TEST_CHECK(smartsdr_mock_saw(&m, "slice set 1 mode=LSB"));
    TEST_MSG("the transmit slice's mode must be set");
    TEST_CHECK(smartsdr_mock_saw(&m, "filt 1 0 2400"));
    TEST_MSG("the width must be sent");
    TEST_CHECK(smartsdr_mock_saw_before(&m, "mode=LSB", "filt 1"));
    TEST_MSG("the width must follow the mode; sent first the radio discards it");

    close_on_mock(rig, &m);
}


/* A width of NOCHANGE must not send a filter command at all -- sending one
 * would overwrite whatever the operator had set. */
void test_split_mode_without_a_width_leaves_the_filters_alone(void)
{
    struct smartsdr_mock m;
    RIG *rig;

    smartsdr_mock_start(&m);
    TEST_ASSERT(m.started);
    smartsdr_mock_reply(&m, "slice create", "1");

    rig = open_on_mock(&m);
    TEST_CHECK(rig_set_split_vfo(rig, RIG_VFO_CURR, RIG_SPLIT_ON,
                                 RIG_VFO_SUB) == RIG_OK);
    smartsdr_mock_forget(&m);

    TEST_CHECK(rig_set_split_mode(rig, RIG_VFO_SUB, RIG_MODE_USB,
                                  RIG_PASSBAND_NOCHANGE) == RIG_OK);

    TEST_CHECK(smartsdr_mock_saw(&m, "slice set 1 mode=USB"));
    TEST_CHECK(!smartsdr_mock_saw(&m, "filt 1"));
    TEST_MSG("no width was asked for, so none should have been sent");

    close_on_mock(rig, &m);
}


static void wait_for_slice_frequency(RIG *rig, int slice, double hz)
{
    struct smartsdr_priv_data *priv = priv_of(rig);
    int64_t deadline = smartsdr_now_ms() + 5000;
    int ready;

    do
    {
        smartsdr_state_lock(priv);
        ready = hz ? priv->slices[slice].in_use && priv->slices[slice].freq_hz == hz
                   : !priv->slices[slice].in_use;
        smartsdr_state_unlock(priv);
        if (ready)
        {
            return;
        }
        usleep(10000);
    }
    while (smartsdr_now_ms() < deadline);
    TEST_ASSERT(ready);
}


static RIG *open_with_login_slice(struct smartsdr_mock *m, rig_model_t model)
{
    RIG *rig;

    smartsdr_mock_start(m);
    TEST_ASSERT(m->started);
    strcpy(m->slice_status, "slice 0 in_use=1 RF_frequency=50.200000 "
           "client_handle=0xDEADBEEF mode=USB tx=1 active=1 txant=XVTA");
    smartsdr_mock_push_status(m, "slice 1 in_use=1 RF_frequency=14.100000 "
                              "client_handle=0x" SMARTSDR_MOCK_HANDLE
                              " mode=USB tx=1 active=1 txant=ANT1");
    rig = open_model_on_mock(m, model);
    TEST_ASSERT(rig_set_cache_timeout_ms(rig, HAMLIB_CACHE_ALL, 0) == RIG_OK);
    wait_for_slice_frequency(rig, 1, 14100000);
    smartsdr_mock_forget(m);
    return rig;
}


static void check_main(RIG *rig, split_t expected, freq_t freq)
{
    split_t split;
    vfo_t vfo, tx;
    freq_t current;

    TEST_ASSERT(rig_get_split_vfo(rig, RIG_VFO_CURR, &split, &tx) == RIG_OK);
    TEST_CHECK(split == expected);
    TEST_CHECK(tx == (expected == RIG_SPLIT_ON ? RIG_VFO_SUB : RIG_VFO_MAIN));
    TEST_ASSERT(rig_get_vfo(rig, &vfo) == RIG_OK);
    TEST_CHECK(vfo == RIG_VFO_MAIN);
    TEST_ASSERT(rig_get_freq(rig, RIG_VFO_CURR, &current) == RIG_OK);
    TEST_CHECK(current == freq);
}


static void test_login_slice_precedes_bound_receiver(void)
{
    struct smartsdr_mock m;
    RIG *rig;

    smartsdr_mock_start(&m);
    TEST_ASSERT(m.started);
    strcpy(m.slice_status, "slice 1 in_use=1 RF_frequency=50.200000 "
           "client_handle=0xDEADBEEF mode=USB tx=1 active=1");
    smartsdr_mock_push_status(&m, smartsdr_mock_default_slice);
    rig = open_model_on_mock(&m, RIG_MODEL_SMARTSDR_B);
    TEST_ASSERT(rig_set_cache_timeout_ms(rig, HAMLIB_CACHE_ALL, 0) == RIG_OK);
    wait_for_slice_frequency(rig, 0, 14100000);
    check_main(rig, RIG_SPLIT_OFF, 50200000);
    smartsdr_mock_forget(&m);
    TEST_ASSERT(rig_set_freq(rig, RIG_VFO_CURR, 50100000) == RIG_OK);
    check_main(rig, RIG_SPLIT_OFF, 50100000);
    TEST_CHECK(smartsdr_mock_saw(&m, "slice tune 1 50.100000"));
    TEST_CHECK(!smartsdr_mock_saw(&m, "slice tune 0"));
    close_on_mock(rig, &m);
}


static void test_login_slice_is_not_a_second_vfo(void)
{
    struct smartsdr_mock m;
    RIG *rig = open_with_login_slice(&m, RIG_MODEL_SMARTSDR_A);

    check_main(rig, RIG_SPLIT_OFF, 50200000.0);
    smartsdr_mock_push_status(&m, "slice 0 tx=0 RF_frequency=50.201000");
    wait_for_slice_frequency(rig, 0, 50201000);
    check_main(rig, RIG_SPLIT_OFF, 50201000);
    TEST_CHECK(rig_vfo_op(rig, RIG_VFO_CURR, RIG_OP_TOGGLE) == -RIG_ENAVAIL);
    TEST_CHECK(!smartsdr_mock_saw(&m, "slice tune"));
    TEST_CHECK(!smartsdr_mock_saw(&m, "slice create"));
    TEST_ASSERT(rig_set_freq(rig, RIG_VFO_A, 50100000.0) == RIG_OK);
    check_main(rig, RIG_SPLIT_OFF, 50100000.0);
    TEST_CHECK(smartsdr_mock_saw(&m, "slice tune 0 50.100000"));
    TEST_CHECK(!smartsdr_mock_saw(&m, "slice tune 1"));
    close_on_mock(rig, &m);
}


static void test_sub_frequency_never_aliases_main(void)
{
    struct smartsdr_mock m;
    RIG *rig;
    freq_t freq;

    smartsdr_mock_start(&m);
    TEST_ASSERT(m.started);
    rig = open_on_mock(&m);
    TEST_ASSERT(rig_set_cache_timeout_ms(rig, HAMLIB_CACHE_ALL, 0) == RIG_OK);
    smartsdr_mock_forget(&m);
    TEST_CHECK(rig_get_freq(rig, RIG_VFO_SUB, &freq) == -RIG_ENAVAIL);
    TEST_CHECK(rig_set_freq(rig, RIG_VFO_SUB, 14230000) == -RIG_ENAVAIL);
    TEST_CHECK(!smartsdr_mock_saw(&m, "slice tune"));
    TEST_CHECK(!smartsdr_mock_saw(&m, "slice create"));
    check_main(rig, RIG_SPLIT_OFF, 14100000);

    smartsdr_mock_reply(&m, "slice create", "1");
    TEST_ASSERT(rig_set_split_freq(rig, RIG_VFO_CURR, 14230000) == RIG_OK);
    TEST_CHECK(smartsdr_mock_saw(&m, "slice tune 1 14.230000"));
    TEST_ASSERT(rig_set_freq(rig, RIG_VFO_SUB, 14240000) == RIG_OK);
    TEST_CHECK(smartsdr_mock_saw(&m, "slice tune 1 14.240000"));
    TEST_CHECK(!smartsdr_mock_saw(&m, "slice tune 0"));
    check_main(rig, RIG_SPLIT_ON, 14100000);
    close_on_mock(rig, &m);
}


static void test_invalid_sub_mode_does_not_create_split(void)
{
    struct smartsdr_mock m;
    RIG *rig = open_with_login_slice(&m, RIG_MODEL_SMARTSDR_A);

    smartsdr_mock_reply(&m, "slice create", "2");
    TEST_CHECK(rig_set_mode(rig, RIG_VFO_SUB, RIG_MODE_WFM,
                            RIG_PASSBAND_NORMAL) == -RIG_EINVAL);
    TEST_CHECK(rig_set_split_mode(rig, RIG_VFO_CURR, RIG_MODE_WFM,
                                  RIG_PASSBAND_NORMAL) == -RIG_EINVAL);
    TEST_CHECK(!smartsdr_mock_saw(&m, "slice create"));
    TEST_CHECK(!smartsdr_mock_saw(&m, "slice set"));
    check_main(rig, RIG_SPLIT_OFF, 50200000.0);
    close_on_mock(rig, &m);
}


static void test_refused_split_mode_preserves_routing(void)
{
    struct smartsdr_mock m;
    RIG *rig;

    smartsdr_mock_start(&m);
    TEST_ASSERT(m.started);
    rig = open_on_mock(&m);
    TEST_ASSERT(rig_set_cache_timeout_ms(rig, HAMLIB_CACHE_ALL, 0) == RIG_OK);
    smartsdr_mock_reply(&m, "slice create", "1");
    smartsdr_mock_fail(&m, "slice set 1 mode=", "5000000D");
    smartsdr_mock_forget(&m);
    TEST_CHECK(rig_set_split_mode(rig, RIG_VFO_SUB, RIG_MODE_LSB,
                                  RIG_PASSBAND_NORMAL) == -RIG_ERJCTED);
    TEST_CHECK(smartsdr_mock_saw(&m, "slice remove 1"));
    TEST_CHECK(!smartsdr_mock_saw(&m, "slice set 1 tx=1"));
    check_main(rig, RIG_SPLIT_OFF, 14100000);

    smartsdr_mock_fail(&m, "filt 1 ", "5000000D");
    smartsdr_mock_forget(&m);
    TEST_CHECK(rig_set_split_freq_mode(rig, RIG_VFO_CURR, 14230000,
                                       RIG_MODE_LSB, 2400) == -RIG_ERJCTED);
    TEST_CHECK(smartsdr_mock_saw(&m, "slice remove 1"));
    TEST_CHECK(!smartsdr_mock_saw(&m, "slice set 1 tx=1"));
    check_main(rig, RIG_SPLIT_OFF, 14100000);

    smartsdr_mock_fail(&m, "slice tune 1 ", "5000000D");
    smartsdr_mock_forget(&m);
    TEST_CHECK(rig_set_split_freq_mode(rig, RIG_VFO_CURR, 14230000,
                                       RIG_MODE_LSB, 2400) == -RIG_ERJCTED);
    TEST_CHECK(smartsdr_mock_saw(&m, "slice remove 1"));
    TEST_CHECK(!smartsdr_mock_saw(&m, "slice set 1 mode="));
    TEST_CHECK(!smartsdr_mock_saw(&m, "slice set 1 tx=1"));
    check_main(rig, RIG_SPLIT_OFF, 14100000);

    smartsdr_mock_fail(&m, NULL, NULL);
    smartsdr_mock_forget(&m);
    TEST_ASSERT(rig_set_split_mode(rig, RIG_VFO_SUB, RIG_MODE_LSB, 2400) == RIG_OK);
    TEST_CHECK(smartsdr_mock_saw_before(&m, "filt 1 0 2400", "slice set 1 tx=1"));
    check_main(rig, RIG_SPLIT_ON, 14100000);

    smartsdr_mock_fail(&m, "slice set 1 mode=", "5000000D");
    smartsdr_mock_forget(&m);
    TEST_CHECK(rig_set_split_mode(rig, RIG_VFO_SUB, RIG_MODE_USB,
                                  RIG_PASSBAND_NORMAL) == -RIG_ERJCTED);
    TEST_CHECK(!smartsdr_mock_saw(&m, "slice remove"));
    TEST_ASSERT(rig_set_split_freq(rig, RIG_VFO_CURR, 14240000) == RIG_OK);
    TEST_CHECK(smartsdr_mock_saw(&m, "slice tune 1 14.240000"));
    close_on_mock(rig, &m);
}


static void test_split_beside_another_station(void)
{
    struct smartsdr_mock m;
    RIG *rig = open_with_login_slice(&m, RIG_MODEL_SMARTSDR);
    vfo_t vfo;

    check_main(rig, RIG_SPLIT_OFF, 50200000.0);
    smartsdr_mock_reply(&m, "slice create", "2");
    TEST_ASSERT(rig_set_split_freq_mode(rig, RIG_VFO_CURR, 50201500.0,
                                         RIG_MODE_PKTUSB, RIG_PASSBAND_NOCHANGE) == RIG_OK);
    TEST_CHECK(smartsdr_mock_saw_before(&m, "slice set 2 txant=XVTA", "slice set 2 tx=1"));
    TEST_CHECK(smartsdr_mock_saw(&m, "slice tune 2 50.201500"));
    TEST_CHECK(smartsdr_mock_saw(&m, "slice set 2 mode=DIGU"));
    check_main(rig, RIG_SPLIT_ON, 50200000.0);

    smartsdr_mock_push_status(&m, "slice 2 active=1 RF_frequency=50.202000");
    wait_for_slice_frequency(rig, 2, 50202000);
    TEST_ASSERT(rig_set_vfo(rig, RIG_VFO_SUB) == RIG_OK);
    TEST_ASSERT(rig_get_vfo(rig, &vfo) == RIG_OK);
    TEST_CHECK(vfo == RIG_VFO_SUB);
    TEST_ASSERT(rig_set_vfo(rig, RIG_VFO_MAIN) == RIG_OK);
    check_main(rig, RIG_SPLIT_ON, 50200000.0);
    TEST_ASSERT(rig_set_split_vfo(rig, RIG_VFO_CURR, RIG_SPLIT_OFF,
                                  RIG_VFO_MAIN) == RIG_OK);
    TEST_CHECK(smartsdr_mock_saw(&m, "slice remove 2"));
    TEST_CHECK(!smartsdr_mock_saw(&m, "slice remove 1"));
    TEST_CHECK(!smartsdr_mock_saw(&m, "slice tune 1"));
    smartsdr_mock_push_status(&m, "slice 1 tx=1 active=1 RF_frequency=14.125");
    wait_for_slice_frequency(rig, 1, 14125000);
    check_main(rig, RIG_SPLIT_OFF, 50200000.0);
    close_on_mock(rig, &m);
}


static void test_configured_split_beside_another_station(void)
{
    struct smartsdr_mock m;
    RIG *rig = open_with_login_slice(&m, RIG_MODEL_SMARTSDR_A);
    vfo_t vfo;

    TEST_ASSERT(rig_set_conf(rig, rig_token_lookup(rig, "split_slice"), "B") == RIG_OK);
    check_main(rig, RIG_SPLIT_ON, 50200000.0);
    TEST_ASSERT(rig_set_vfo(rig, RIG_VFO_SUB) == RIG_OK);
    smartsdr_mock_fail(&m, "slice set 0 active=1", "5000000D");
    TEST_CHECK(rig_set_vfo(rig, RIG_VFO_MAIN) != RIG_OK);
    TEST_ASSERT(rig_get_vfo(rig, &vfo) == RIG_OK);
    TEST_CHECK(vfo == RIG_VFO_SUB);
    smartsdr_mock_fail(&m, NULL, NULL);
    TEST_ASSERT(rig_set_vfo(rig, RIG_VFO_MAIN) == RIG_OK);
    TEST_ASSERT(rig_set_split_vfo(rig, RIG_VFO_CURR, RIG_SPLIT_OFF,
                                  RIG_VFO_MAIN) == RIG_OK);
    check_main(rig, RIG_SPLIT_OFF, 50200000.0);
    TEST_ASSERT(rig_set_split_vfo(rig, RIG_VFO_CURR, RIG_SPLIT_ON,
                                  RIG_VFO_SUB) == RIG_OK);
    TEST_ASSERT(rig_set_split_freq(rig, RIG_VFO_CURR, 50100000.0) == RIG_OK);
    TEST_CHECK(smartsdr_mock_saw(&m, "slice tune 1 50.100000"));
    TEST_CHECK(!smartsdr_mock_saw(&m, "slice create"));
    TEST_CHECK(!smartsdr_mock_saw(&m, "slice remove"));
    TEST_CHECK(!smartsdr_mock_saw(&m, "txant="));
    close_on_mock(rig, &m);
}


static void test_main_slice_loss_discards_split(void)
{
    struct smartsdr_mock m;
    RIG *rig = open_with_login_slice(&m, RIG_MODEL_SMARTSDR_A);
    freq_t freq;
    char ping[] = "ping";

    TEST_ASSERT(rig_set_cache_timeout_ms(rig, HAMLIB_CACHE_ALL, 60000) == RIG_OK);
    smartsdr_mock_reply(&m, "slice create", "2");
    TEST_ASSERT(rig_set_split_vfo(rig, RIG_VFO_CURR, RIG_SPLIT_ON,
                                  RIG_VFO_SUB) == RIG_OK);
    check_main(rig, RIG_SPLIT_ON, 50200000.0);
    TEST_ASSERT(rig_set_vfo(rig, RIG_VFO_SUB) == RIG_OK);
    smartsdr_mock_push_status(&m, "slice 0 in_use=0");
    wait_for_slice_frequency(rig, 0, 0);
    TEST_ASSERT(smartsdr_transaction(rig, ping) == RIG_OK);
    TEST_CHECK(rig_get_freq(rig, RIG_VFO_A, &freq) != RIG_OK);
    TEST_CHECK(rig_get_freq(rig, RIG_VFO_CURR, &freq) != RIG_OK);
    TEST_CHECK(rig_vfo_op(rig, RIG_VFO_CURR, RIG_OP_TOGGLE) == -RIG_ENAVAIL);
    smartsdr_mock_push_status(&m, "slice 0 in_use=1 client_handle=0xCAFECAFE "
                              "RF_frequency=28.074000 tx=1 active=1 mode=USB");
    wait_for_slice_frequency(rig, 0, 28074000);
    check_main(rig, RIG_SPLIT_OFF, 28074000);
    TEST_CHECK(!smartsdr_mock_saw(&m, "slice tune"));
    close_on_mock(rig, &m);
}


void test_multiflex_split_respects_slice_owner(void)
{
    struct smartsdr_mock m;
    split_t split;
    vfo_t tx_vfo;
    RIG *rig;

    smartsdr_mock_start(&m);
    TEST_ASSERT(m.started);
    rig = open_on_mock(&m);
    smartsdr_mock_reply(&m, "slice create", "2");
    smartsdr_mock_push_status(&m, "slice 1 in_use=1 RF_frequency=7.125 "
                              "client_handle=0xDEADBEEF tx=1");
    wait_for_slice_frequency(rig, 1, 7125000);
    TEST_CHECK(rig_get_split_vfo(rig, RIG_VFO_CURR, &split, &tx_vfo) == RIG_OK);
    TEST_CHECK(split == RIG_SPLIT_OFF);
    TEST_ASSERT(rig_set_split_vfo(rig, RIG_VFO_CURR, RIG_SPLIT_ON,
                                  RIG_VFO_SUB) == RIG_OK);
    TEST_CHECK(smartsdr_mock_saw(&m, "slice set 2 tx=1"));
    TEST_CHECK(rig_set_split_freq(rig, RIG_VFO_CURR, 14251000) == RIG_OK);
    TEST_CHECK(smartsdr_mock_saw(&m, "slice tune 2 14.251000"));
    TEST_CHECK(!smartsdr_mock_saw(&m, "slice tune 1"));
    close_on_mock(rig, &m);
}


void test_split_tracks_owner_reported_after_tx(void)
{
    struct smartsdr_mock m;
    RIG *rig;

    smartsdr_mock_start(&m);
    TEST_ASSERT(m.started);
    rig = open_on_mock(&m);
    smartsdr_mock_push_status(&m, "slice 1 in_use=1 tx=1");
    smartsdr_mock_push_status(&m, "slice 2 in_use=1 tx=1");
    smartsdr_mock_push_status(&m, "slice 2 client_handle=0x" SMARTSDR_MOCK_HANDLE);
    smartsdr_mock_push_status(&m, "slice 1 client_handle=0x" SMARTSDR_MOCK_HANDLE
                              " RF_frequency=7.125");
    wait_for_slice_frequency(rig, 1, 7125000);
    smartsdr_mock_forget(&m);
    TEST_ASSERT(rig_set_split_vfo(rig, RIG_VFO_CURR, RIG_SPLIT_ON,
                                  RIG_VFO_SUB) == RIG_OK);
    TEST_CHECK(rig_set_split_freq(rig, RIG_VFO_CURR, 14251000) == RIG_OK);
    TEST_CHECK(smartsdr_mock_saw(&m, "slice tune 2 14.251000"));
    TEST_CHECK(!smartsdr_mock_saw(&m, "slice create"));
    close_on_mock(rig, &m);
}


void test_reopen_discards_previous_split_selection(void)
{
    struct smartsdr_mock m;
    RIG *rig;

    smartsdr_mock_start(&m);
    TEST_ASSERT(m.started);
    rig = open_on_mock(&m);
    smartsdr_mock_push_status(&m, "slice 1 in_use=1 tx=1 RF_frequency=7.125 "
                              "client_handle=0x" SMARTSDR_MOCK_HANDLE);
    wait_for_slice_frequency(rig, 1, 7125000);
    TEST_ASSERT(rig_set_split_vfo(rig, RIG_VFO_CURR, RIG_SPLIT_ON,
                                  RIG_VFO_SUB) == RIG_OK);
    TEST_ASSERT(rig_close(rig) == RIG_OK);
    TEST_ASSERT(rig_open(rig) == RIG_OK);
    smartsdr_mock_reply(&m, "slice create", "2");
    TEST_ASSERT(rig_set_split_vfo(rig, RIG_VFO_CURR, RIG_SPLIT_ON,
                                  RIG_VFO_SUB) == RIG_OK);
    TEST_CHECK(smartsdr_mock_saw(&m, "slice set 2 tx=1"));
    close_on_mock(rig, &m);
}


void test_failed_split_assignment_releases_slice_and_can_retry(void)
{
    struct smartsdr_mock m;
    RIG *rig;

    smartsdr_mock_start(&m);
    TEST_ASSERT(m.started);
    rig = open_on_mock(&m);
    smartsdr_mock_reply(&m, "slice create", "1");
    smartsdr_mock_fail(&m, "slice set 1 tx=1", "5000000D");
    TEST_ASSERT(rig_set_split_vfo(rig, RIG_VFO_CURR, RIG_SPLIT_ON,
                                  RIG_VFO_SUB) != RIG_OK);
    TEST_CHECK(smartsdr_mock_saw(&m, "slice remove 1"));

    smartsdr_mock_reply(&m, "slice create", "2");
    TEST_ASSERT(rig_set_split_vfo(rig, RIG_VFO_CURR, RIG_SPLIT_ON,
                                  RIG_VFO_SUB) == RIG_OK);
    TEST_CHECK(smartsdr_mock_saw(&m, "slice set 2 tx=1"));
    close_on_mock(rig, &m);
}


void test_split_recreates_removed_slice_after_foreign_reuse(void)
{
    struct smartsdr_mock m;
    RIG *rig;

    smartsdr_mock_start(&m);
    TEST_ASSERT(m.started);
    rig = open_on_mock(&m);
    smartsdr_mock_reply(&m, "slice create", "1");
    TEST_ASSERT(rig_set_split_vfo(rig, RIG_VFO_CURR, RIG_SPLIT_ON,
                                  RIG_VFO_SUB) == RIG_OK);
    smartsdr_mock_push_status(&m, "slice 1 in_use=0");
    smartsdr_mock_push_status(&m, "slice 0 tx=1");
    smartsdr_mock_push_status(&m, "slice 1 in_use=1 RF_frequency=7.125 "
                              "client_handle=0xDEADBEEF tx=0");
    wait_for_slice_frequency(rig, 1, 7125000);
    smartsdr_mock_reply(&m, "slice create", "2");
    smartsdr_mock_forget(&m);
    TEST_ASSERT(rig_set_split_vfo(rig, RIG_VFO_CURR, RIG_SPLIT_ON,
                                  RIG_VFO_SUB) == RIG_OK);
    TEST_CHECK(smartsdr_mock_saw(&m, "slice set 2 tx=1"));
    TEST_CHECK(rig_set_split_freq(rig, RIG_VFO_CURR, 14251000) == RIG_OK);
    TEST_CHECK(smartsdr_mock_saw(&m, "slice tune 2 14.251000"));
    TEST_CHECK(rig_set_split_vfo(rig, RIG_VFO_CURR, RIG_SPLIT_OFF,
                                 RIG_VFO_MAIN) == RIG_OK);
    TEST_CHECK(!smartsdr_mock_saw(&m, "slice remove 1"));
    close_on_mock(rig, &m);
}


void test_split_create_skips_txant_when_bound_txant_unknown(void)
{
    struct smartsdr_mock m;
    RIG *rig;

    smartsdr_mock_start(&m);
    TEST_ASSERT(m.started);
    strcpy(m.slice_status, "slice 0 in_use=1 RF_frequency=14.074000 mode=DIGU "
           "client_handle=0x" SMARTSDR_MOCK_HANDLE " tx=1 active=1 rxant=RX_A");
    smartsdr_mock_reply(&m, "slice create", "1");

    rig = open_on_mock(&m);
    smartsdr_mock_forget(&m);

    TEST_ASSERT(rig_set_split_vfo(rig, RIG_VFO_CURR, RIG_SPLIT_ON,
                                  RIG_VFO_SUB) == RIG_OK);
    TEST_CHECK(!smartsdr_mock_saw(&m, "txant="));
    TEST_CHECK(smartsdr_mock_saw_before(&m, "slice set 1 tx=1",
                                        "slice set 0 active=1"));

    close_on_mock(rig, &m);
}


void test_split_create_rolls_back_on_txant_or_active_refusal(void)
{
    struct smartsdr_mock m;
    RIG *rig;
    split_t split = RIG_SPLIT_ON;
    vfo_t tx_vfo = RIG_VFO_SUB;

    smartsdr_mock_start(&m);
    TEST_ASSERT(m.started);
    strcpy(m.slice_status, "slice 0 in_use=1 RF_frequency=14.074000 mode=DIGU "
           "client_handle=0x" SMARTSDR_MOCK_HANDLE " tx=1 active=1 "
           "rxant=RX_A txant=ANT2 tx_ant_list=ANT1,ANT2");
    rig = open_on_mock(&m);

    smartsdr_mock_reply(&m, "slice create", "1");
    smartsdr_mock_fail(&m, "slice set 1 txant=ANT2", "5000000D");
    smartsdr_mock_forget(&m);
    TEST_CHECK(rig_set_split_vfo(rig, RIG_VFO_CURR, RIG_SPLIT_ON,
                                 RIG_VFO_SUB) != RIG_OK);
    TEST_CHECK(!smartsdr_mock_saw(&m, "slice set 1 tx=1"));
    TEST_CHECK(smartsdr_mock_saw(&m, "slice remove 1"));
    TEST_CHECK(rig_get_split_vfo(rig, RIG_VFO_CURR, &split, &tx_vfo) == RIG_OK);
    TEST_CHECK(split == RIG_SPLIT_OFF);

    smartsdr_mock_reply(&m, "slice create", "2");
    smartsdr_mock_fail(&m, "slice set 0 active=1", "5000000D");
    smartsdr_mock_forget(&m);
    TEST_CHECK(rig_set_split_vfo(rig, RIG_VFO_CURR, RIG_SPLIT_ON,
                                 RIG_VFO_SUB) != RIG_OK);
    TEST_CHECK(smartsdr_mock_saw(&m, "slice set 2 txant=ANT2"));
    TEST_CHECK(smartsdr_mock_saw(&m, "slice set 2 tx=1"));
    TEST_CHECK(smartsdr_mock_saw(&m, "slice set 0 tx=1"));
    TEST_CHECK(smartsdr_mock_saw(&m, "slice remove 2"));
    TEST_CHECK(rig_get_split_vfo(rig, RIG_VFO_CURR, &split, &tx_vfo) == RIG_OK);
    TEST_CHECK(split == RIG_SPLIT_OFF);

    close_on_mock(rig, &m);
}


static void test_confirmed_split_keeps_ptt_and_tuning_together(void)
{
    struct smartsdr_mock m;
    RIG *rig;

    smartsdr_mock_start(&m);
    TEST_ASSERT(m.started);
    rig = open_on_mock(&m);
    TEST_ASSERT(rig_set_cache_timeout_ms(rig, HAMLIB_CACHE_ALL, 0) == RIG_OK);
    smartsdr_mock_push_status(&m, "slice 1 in_use=1 tx=1 RF_frequency=14.200000 "
                              "client_handle=0x" SMARTSDR_MOCK_HANDLE);
    wait_for_slice_frequency(rig, 1, 14200000);
    check_main(rig, RIG_SPLIT_ON, 14100000);
    smartsdr_mock_forget(&m);
    TEST_ASSERT(rig_set_split_vfo(rig, RIG_VFO_CURR, RIG_SPLIT_ON,
                                  RIG_VFO_SUB) == RIG_OK);
    TEST_CHECK(!smartsdr_mock_saw(&m, "slice create"));
    TEST_CHECK(!smartsdr_mock_saw(&m, "txant="));

    /* The GUI can move TX after the application has selected its split. */
    smartsdr_mock_push_status(&m, "slice 2 in_use=1 tx=1 RF_frequency=14.300000 "
                              "client_handle=0x" SMARTSDR_MOCK_HANDLE);
    wait_for_slice_frequency(rig, 2, 14300000);
    TEST_ASSERT(rig_set_split_freq(rig, RIG_VFO_CURR, 14240000) == RIG_OK);
    TEST_CHECK(smartsdr_mock_saw(&m, "slice tune 1 14.240000"));
    TEST_ASSERT(rig_set_ptt(rig, RIG_VFO_CURR, RIG_PTT_ON) == RIG_OK);
    TEST_CHECK(smartsdr_mock_saw_before(&m, "slice set 1 tx=1", "xmit 1"));
    TEST_ASSERT(rig_set_ptt(rig, RIG_VFO_CURR, RIG_PTT_OFF) == RIG_OK);
    TEST_ASSERT(rig_set_split_vfo(rig, RIG_VFO_CURR, RIG_SPLIT_OFF,
                                  RIG_VFO_MAIN) == RIG_OK);
    check_main(rig, RIG_SPLIT_OFF, 14100000);
    TEST_CHECK(!smartsdr_mock_saw(&m, "slice remove"));
    close_on_mock(rig, &m);
}


TEST_LIST =
{
    { "split_mode_sends_the_width_after_the_mode", test_split_mode_sends_the_width_after_the_mode },
    { "split_mode_without_a_width_leaves_the_filters_alone", test_split_mode_without_a_width_leaves_the_filters_alone },
    { "vfo_names_map_to_the_right_receiver", test_vfo_names_map_to_the_right_receiver },
    { "selecting_sub_without_a_second_slice_is_refused", test_selecting_sub_without_a_second_slice_is_refused },
    { "reading_the_vfo_reports_main_with_one_slice", test_reading_the_vfo_reports_main_with_one_slice },
    { "split_on_creates_a_slice_and_gives_it_the_transmitter", test_split_on_creates_a_slice_and_gives_it_the_transmitter },
    { "split_on_twice_creates_only_one_slice", test_split_on_twice_creates_only_one_slice },
    { "split_off_returns_the_transmitter_and_the_slice", test_split_off_returns_the_transmitter_and_the_slice },
    { "split_off_leaves_a_slice_it_did_not_create", test_split_off_leaves_a_slice_it_did_not_create },
    { "split_freq_tunes_the_transmit_slice", test_split_freq_tunes_the_transmit_slice },
    { "login_slice_precedes_bound_receiver", test_login_slice_precedes_bound_receiver },
    { "login_slice_is_not_a_second_vfo", test_login_slice_is_not_a_second_vfo },
    { "sub_frequency_never_aliases_main", test_sub_frequency_never_aliases_main },
    { "invalid_sub_mode_does_not_create_split", test_invalid_sub_mode_does_not_create_split },
    { "refused_split_mode_preserves_routing", test_refused_split_mode_preserves_routing },
    { "split_beside_another_station", test_split_beside_another_station },
    { "configured_split_beside_another_station", test_configured_split_beside_another_station },
    { "main_slice_loss_discards_split", test_main_slice_loss_discards_split },
    { "multiflex_split_respects_slice_owner", test_multiflex_split_respects_slice_owner },
    { "split_tracks_owner_reported_after_tx", test_split_tracks_owner_reported_after_tx },
    { "reopen_discards_previous_split_selection", test_reopen_discards_previous_split_selection },
    { "failed_split_assignment_releases_slice_and_can_retry", test_failed_split_assignment_releases_slice_and_can_retry },
    { "split_recreates_removed_slice_after_foreign_reuse", test_split_recreates_removed_slice_after_foreign_reuse },
    { "split_create_skips_txant_when_bound_txant_unknown", test_split_create_skips_txant_when_bound_txant_unknown },
    { "split_create_rolls_back_on_txant_or_active_refusal", test_split_create_rolls_back_on_txant_or_active_refusal },
    { "confirmed_split_keeps_ptt_and_tuning_together", test_confirmed_split_keeps_ptt_and_tuning_together },
    { NULL, NULL }
};
