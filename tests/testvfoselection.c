/*
 * Temporary VFO selection in the rig frontend
 * Copyright (c) 2026 by Hamlib Team
 * SPDX-License-Identifier: LGPL-2.1-or-later
 */

#include <stdio.h>
#include <string.h>

#include "hamlib/rig.h"
#include "hamlib/riglist.h"

static struct rig_caps *dummy_caps;
static int select_error, operation_error, restore_error;
static char calls[64];

static void record_call(const char *name)
{
    size_t used = strlen(calls);
    snprintf(calls + used, sizeof(calls) - used, "%s%s", used ? " " : "", name);
}

static int fixture_set_vfo(RIG *rig, vfo_t vfo)
{
    int error = vfo == RIG_VFO_B ? select_error : restore_error;

    record_call(rig_strvfo(vfo));
    return error ? error : dummy_caps->set_vfo(rig, vfo);
}

static int fixture_get_rit(RIG *rig, vfo_t vfo, shortfreq_t *rit)
{
    (void)rig;
    record_call(vfo == RIG_VFO_B ? "rit" : "wrong VFO");
    *rit = 0;
    return operation_error;
}

static int fixture_get_level(RIG *rig, vfo_t vfo, setting_t level, value_t *val)
{
    (void)rig;
    (void)level;
    record_call(vfo == RIG_VFO_B ? "level" : "wrong VFO");
    val->f = 0;
    return operation_error;
}

static int fixture_set_tone(RIG *rig, vfo_t vfo, tone_t tone)
{
    (void)rig;
    (void)tone;
    record_call(vfo == RIG_VFO_B ? "tone" : "wrong VFO");
    return operation_error;
}

static int check(RIG *rig, int result, int expected_result,
                 const char *expected_calls, vfo_t expected_vfo)
{
    vfo_t selected = RIG_VFO_NONE;

    if (dummy_caps->get_vfo(rig, &selected) != RIG_OK
            || strcmp(calls, expected_calls) != 0 || result != expected_result
            || selected != expected_vfo)
    {
        fprintf(stderr, "calls '%s', result %d, selected %s"
                        " (expected '%s', %d, %s)\n", calls, result,
                rig_strvfo(selected), expected_calls, expected_result,
                rig_strvfo(expected_vfo));
        return 1;
    }

    calls[0] = '\0';
    return dummy_caps->set_vfo(rig, RIG_VFO_A) != RIG_OK;
}

static int test_selection(RIG *rig)
{
    shortfreq_t rit;
    value_t val;

    rig->caps->targetable_vfo = RIG_TARGETABLE_RITXIT;

    if (dummy_caps->set_vfo(rig, RIG_VFO_A) != RIG_OK
            || check(rig, rig_get_rit(rig, RIG_VFO_B, &rit),
                     RIG_OK, "rit", RIG_VFO_A))
    {
        return 1;
    }

    rig->caps->targetable_vfo = 0;
    rig->caps->set_vfo = NULL;

    if (check(rig, rig_get_rit(rig, RIG_VFO_B, &rit),
              -RIG_ENAVAIL, "", RIG_VFO_A)
            || check(rig, rig_set_ctcss_tone(rig, RIG_VFO_B, 885),
                     -RIG_ENTARGET, "", RIG_VFO_A))
    {
        return 1;
    }

    rig->caps->set_vfo = fixture_set_vfo;
    select_error = -RIG_EIO;

    if (check(rig, rig_get_rit(rig, RIG_VFO_B, &rit),
              -RIG_EIO, "VFOB", RIG_VFO_A))
    {
        return 1;
    }

    select_error = 0;
    operation_error = -RIG_ERJCTED;

    if (check(rig, rig_get_rit(rig, RIG_VFO_B, &rit),
              -RIG_ERJCTED, "VFOB rit VFOA", RIG_VFO_A))
    {
        return 1;
    }

    restore_error = -RIG_ETIMEOUT;

    if (check(rig, rig_get_rit(rig, RIG_VFO_B, &rit),
              -RIG_ERJCTED, "VFOB rit VFOA", RIG_VFO_B))
    {
        return 1;
    }

    operation_error = 0;

    return check(rig, rig_get_rit(rig, RIG_VFO_B, &rit),
                 -RIG_ETIMEOUT, "VFOB rit VFOA", RIG_VFO_B)
           || check(rig, rig_get_level(rig, RIG_VFO_B, RIG_LEVEL_AF, &val),
                    RIG_OK, "VFOB level VFOA", RIG_VFO_B)
           || check(rig, rig_set_ctcss_tone(rig, RIG_VFO_B, 885),
                    RIG_OK, "VFOB tone VFOA", RIG_VFO_B);
}

int main(void)
{
    RIG *rig = rig_init(RIG_MODEL_DUMMY);
    struct rig_caps caps;
    int failed;

    if (!rig)
    {
        return 1;
    }

    if (rig_open(rig) != RIG_OK)
    {
        rig_cleanup(rig);
        return 1;
    }

    dummy_caps = rig->caps;
    caps = *dummy_caps;
    caps.set_vfo = fixture_set_vfo;
    caps.get_rit = fixture_get_rit;
    caps.get_level = fixture_get_level;
    caps.set_ctcss_tone = fixture_set_tone;
    rig->caps = &caps;
    failed = test_selection(rig);
    rig->caps = dummy_caps;
    rig_close(rig);
    rig_cleanup(rig);
    return failed;
}
