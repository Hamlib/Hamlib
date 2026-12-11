/*
 * Hamlib FTX-1 response parser tests
 * Copyright (c) 2026 by Hamlib Team
 *
 * This library is free software; you can redistribute it and/or
 * modify it under the terms of the GNU Lesser General Public
 * License as published by the Free Software Foundation; either
 * version 2.1 of the License, or (at your option) any later version.
 */

#include <limits.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "ftx1.h"
#include "ftx1_menu.h"

extern struct rig_caps ftx1_caps;

static const struct confparams *find_caps_parm(const char *name)
{
    for (const struct confparams *cfp = ftx1_caps.extparms; cfp && cfp->name;
            cfp++)
    {
        if (strcmp(cfp->name, name) == 0)
        {
            return cfp;
        }
    }

    return NULL;
}

/*
 * The ext parms shown to users (caps.extparms) must match the menu table that
 * ftx1_menu_set_token() validates and formats with: same range and step, a
 * range and default on the step, a tooltip that states the range, and a
 * maximum that fits the item's digit count. Every plain numeric menu item is exposed,
 * except the two that hang the radio when read.
 */
static int check_ext_parm_tables(void)
{
    static const char *const hidden[] =
    {
        "DIAL_SSB_CW_STEP", "DISP_LED_DIMMER"
    };
    static const struct
    {
        const char *name;
        int min, max;
        const char *dflt;
    } expected[] =
    {
        /* Field head MAX POWER menus, tenths of a watt */
        { "TXGEN_MAX_PWR_BAT", 5, 60, "60" },
        { "TXGEN_HF_MAX_PWR", 5, 100, "100" },
        { "TXGEN_50M_MAX_PWR", 5, 100, "100" },
        { "TXGEN_70M_MAX_PWR", 5, 60, "60" },
        { "TXGEN_144M_MAX_PWR", 5, 100, "100" },
        { "TXGEN_430M_MAX_PWR", 5, 100, "100" },
        { "TXGEN_AM_HF_MAX", 5, 25, "25" },
        { "TXGEN_AM_VU_MAX", 5, 25, "25" },
        /* repeater shifts: kHz on 28/50 MHz, 50 kHz steps on 144/430 MHz */
        { "FM_RPT_SHIFT_28", 0, 1000, "100" },
        { "FM_RPT_SHIFT_50", 0, 4000, "500" },
        { "FM_RPT_SHIFT_144", 0, 2000, "12" },
        { "FM_RPT_SHIFT_430", 0, 2000, "100" },
        /* a sample of the manuals' defaults, as raw menu values */
        { "SSB_AGC_FAST", 20, 4000, "300" },
        { "FM_RPT_SHIFT", 0, 3, "3" },
        { "FM_TONE_FREQ", 0, 49, "12" },
        { "KEYER_TYPE", 0, 5, "3" },
        { "GEN_CAT1_RATE", 0, 4, "3" },
        { "GEN_BEEP_LEVEL", 0, 100, "30" },
        { "DISP_SCREEN_SAVER", 0, 6, "6" },
        { "APRS_TX_DELAY", 0, 6, "2" },
        { "RING_MY_PACKET", 0, 1, "1" },
    };
    const struct confparams *menu = ftx1_get_ext_parms();
    int failed = 0;

    for (const struct confparams *cfp = ftx1_caps.extparms; cfp && cfp->name;
            cfp++)
    {
        const struct ftx1_menu_item *item = ftx1_menu_find_token(cfp->token);
        char range[32], last[16];
        char *end;
        long dflt;

        if (cfp->type != RIG_CONF_NUMERIC)
        {
            continue;
        }

        dflt = strtol(cfp->dflt, &end, 10);
        snprintf(range, sizeof(range), "%g-%g", cfp->u.n.min, cfp->u.n.max);
        snprintf(last, sizeof(last), "%g=", cfp->u.n.max);

        if (cfp->u.n.step < 1 || end == cfp->dflt || *end != '\0'
                || dflt < cfp->u.n.min || dflt > cfp->u.n.max
                || (long)(cfp->u.n.max - cfp->u.n.min) % (long)cfp->u.n.step != 0
                || (dflt - (long)cfp->u.n.min) % (long)cfp->u.n.step != 0
                || (!strstr(cfp->tooltip, range) && !strstr(cfp->tooltip, last)))
        {
            fprintf(stderr, "FTX-1 %s: step %g, default '%s', tooltip '%s' "
                    "for range %s\n", cfp->name, cfp->u.n.step, cfp->dflt,
                    cfp->tooltip, range);
            failed = 1;
        }

        /* tokens outside the EX menu table (e.g. ATAS control) */
        if (item == NULL)
        {
            continue;
        }

        if (cfp->u.n.min != item->min_val || cfp->u.n.max != item->max_val
                || cfp->u.n.step != ftx1_menu_step(cfp->token))
        {
            fprintf(stderr, "FTX-1 %s: shown as %g-%g step %g, accepted %d-%d "
                    "step %d\n", cfp->name, cfp->u.n.min, cfp->u.n.max,
                    cfp->u.n.step, item->min_val, item->max_val,
                    ftx1_menu_step(cfp->token));
            failed = 1;
        }

        if (!(item->flags & (FTX1_MENU_FLAG_STRING | FTX1_MENU_FLAG_SIGNED)))
        {
            long limit = 1;

            for (int d = 0; d < item->digits; d++)
            {
                limit *= 10;
            }

            if (item->max_val >= limit)
            {
                fprintf(stderr, "FTX-1 %s: maximum %d needs more than %d "
                        "digits\n", cfp->name, item->max_val, item->digits);
                failed = 1;
            }
        }
    }

    /* every plain numeric menu item is exposed */
    for (const struct confparams *m = menu; m && m->name; m++)
    {
        const struct ftx1_menu_item *item = ftx1_menu_find_token(m->token);
        int is_hidden = 0;

        for (size_t i = 0; i < sizeof(hidden) / sizeof(hidden[0]); i++)
        {
            is_hidden |= strcmp(m->name, hidden[i]) == 0;
        }

        if (item && !(item->flags & (FTX1_MENU_FLAG_STRING
                                     | FTX1_MENU_FLAG_SIGNED))
                && !is_hidden && find_caps_parm(m->name) == NULL)
        {
            fprintf(stderr, "FTX-1 %s: not exposed as an ext parm\n", m->name);
            failed = 1;
        }
    }

    for (size_t i = 0; i < sizeof(expected) / sizeof(expected[0]); i++)
    {
        const struct confparams *cfp = find_caps_parm(expected[i].name);

        if (cfp == NULL || cfp->u.n.min != expected[i].min
                || cfp->u.n.max != expected[i].max
                || strcmp(cfp->dflt, expected[i].dflt) != 0)
        {
            fprintf(stderr, "FTX-1 %s: expected %d-%d, default %s; got %g-%g, "
                    "default %s\n", expected[i].name, expected[i].min,
                    expected[i].max, expected[i].dflt, cfp ? cfp->u.n.min : -1,
                    cfp ? cfp->u.n.max : -1, cfp ? cfp->dflt : "(missing)");
            failed = 1;
        }
    }

    return failed;
}

static int expect_clar_state(const char *response, char vfo, int expected,
                             char expected_rx, char expected_tx)
{
    char rx = 'x';
    char tx = 'y';
    int ret = ftx1_parse_clar_state(response, vfo, &rx, &tx);

    if (ret != expected)
    {
        fprintf(stderr, "CF state '%s': expected %d, got %d\n",
                response, expected, ret);
        return 1;
    }

    if (ret == RIG_OK && (rx != expected_rx || tx != expected_tx))
    {
        fprintf(stderr, "CF state '%s': expected %c/%c, got %c/%c\n",
                response, expected_rx, expected_tx, rx, tx);
        return 1;
    }

    if (ret != RIG_OK && (rx != 'x' || tx != 'y'))
    {
        fprintf(stderr, "CF state '%s' changed output on failure\n", response);
        return 1;
    }

    return 0;
}

static int expect_clar_offset(const char *response, char vfo, int expected,
                              shortfreq_t expected_offset)
{
    shortfreq_t offset = 42;
    int ret = ftx1_parse_clar_offset(response, vfo, &offset);

    if (ret != expected)
    {
        fprintf(stderr, "CF offset '%s': expected %d, got %d\n",
                response, expected, ret);
        return 1;
    }

    if (ret == RIG_OK && offset != expected_offset)
    {
        fprintf(stderr, "CF offset '%s': expected %ld, got %ld\n",
                response, (long)expected_offset, (long)offset);
        return 1;
    }

    if (ret != RIG_OK && offset != 42)
    {
        fprintf(stderr, "CF offset '%s' changed output on failure\n", response);
        return 1;
    }

    return 0;
}

static int expect_ex(const char *response, int expected, int expected_value)
{
    int value = 42;
    int ret = ftx1_parse_ex_menu_response(response, 3, 1, 4, &value);

    if (ret != expected)
    {
        fprintf(stderr, "EX response '%s': expected %d, got %d\n",
                response, expected, ret);
        return 1;
    }

    if (ret == RIG_OK && value != expected_value)
    {
        fprintf(stderr, "EX response '%s': expected %d, got %d\n",
                response, expected_value, value);
        return 1;
    }

    if (ret != RIG_OK && value != 42)
    {
        fprintf(stderr, "EX response '%s' changed output on failure\n", response);
        return 1;
    }

    return 0;
}

static int expect_smeter(const char *response, int p1, int expected,
                         int expected_value)
{
    int value = 42;
    int ret = ftx1_parse_smeter_response(response, p1, &value);

    if (ret != expected)
    {
        fprintf(stderr, "SM response '%s': expected %d, got %d\n",
                response, expected, ret);
        return 1;
    }

    if (ret == RIG_OK && value != expected_value)
    {
        fprintf(stderr, "SM response '%s': expected %d, got %d\n",
                response, expected_value, value);
        return 1;
    }

    if (ret != RIG_OK && value != 42)
    {
        fprintf(stderr, "SM response '%s' changed output on failure\n", response);
        return 1;
    }

    return 0;
}

static int expect_monitor(const char *response, int selector, int expected,
                          int expected_level)
{
    int level = 42;
    int ret = ftx1_parse_monitor_response(response, selector, &level);

    if (ret != expected)
    {
        fprintf(stderr, "ML response '%s': expected %d, got %d\n",
                response, expected, ret);
        return 1;
    }

    if (ret == RIG_OK && level != expected_level)
    {
        fprintf(stderr, "ML response '%s': expected %d, got %d\n",
                response, expected_level, level);
        return 1;
    }

    if (ret != RIG_OK && level != 42)
    {
        fprintf(stderr, "ML response '%s' changed output on failure\n",
                response);
        return 1;
    }

    return 0;
}

/*
 * The menu items sent without checking the radio's replies, because they set
 * a CAT port: these and no others.
 */
static int check_link_items(void)
{
    static const char *const ports[] =
    {
        "GEN_TUN_LIN_PORT", "GEN_CAT1_RATE", "GEN_CAT1_STOP_BIT", "GEN_CAT2_RATE",
        "GEN_CAT3_RATE", "PRE1_CAT1_RATE", "PRE1_STOP_BIT", "PRE2_CAT1_RATE",
        "PRE2_STOP_BIT", "PRE3_CAT1_RATE", "PRE3_STOP_BIT", "PRE4_CAT1_RATE",
        "PRE4_STOP_BIT", "PRE5_CAT1_RATE", "PRE5_STOP_BIT"
    };
    int failed = 0;

    for (const struct confparams *m = ftx1_get_ext_parms(); m && m->name; m++)
    {
        const struct ftx1_menu_item *item = ftx1_menu_find_token(m->token);
        int port = 0;

        for (size_t i = 0; i < sizeof(ports) / sizeof(ports[0]); i++)
        {
            port |= strcmp(m->name, ports[i]) == 0;
        }

        if (item && !(item->flags & FTX1_MENU_FLAG_LINK) != !port)
        {
            fprintf(stderr, "FTX-1 %s: %s marked as a CAT port setting\n",
                    m->name, port ? "not" : "wrongly");
            failed = 1;
        }
    }

    return failed;
}

int main(void)
{
    static const char *invalid_states[] =
    {
        "CF10010000;", "CF00020000;", "CF0001000;", "CF000100000;"
    };
    static const char *invalid_offsets[] =
    {
        "CF00101234;", "CF001+12x4;", "CF001+12345;"
    };
    static const char *invalid_ex[] =
    {
        "EX0301051;", "EX030104;", "EX0301041junk;",
        "EX0301042147483648;"
    };
    static const char *invalid_monitor[] =
    {
        "ML0002;", "ML2000;", "ML0000"
    };

    if (expect_clar_state("CF00000000;", '0', RIG_OK, '0', '0') != 0
            || expect_clar_state("CF00010000;", '0', RIG_OK, '1', '0') != 0
            || expect_clar_state("CF10010000;", '1', RIG_OK, '1', '0') != 0
            || expect_clar_offset("CF001+1234;", '0', RIG_OK, 1234) != 0
            || expect_clar_offset("CF101-9999;", '1', RIG_OK, -9999) != 0)
    {
        return 1;
    }

    for (size_t i = 0; i < sizeof(invalid_states) / sizeof(invalid_states[0]); i++)
    {
        if (expect_clar_state(invalid_states[i], '0', -RIG_EPROTO, 0, 0) != 0)
        {
            return 1;
        }
    }

    for (size_t i = 0; i < sizeof(invalid_offsets) / sizeof(invalid_offsets[0]);
            i++)
    {
        if (expect_clar_offset(invalid_offsets[i], '0', -RIG_EPROTO, 0) != 0)
        {
            return 1;
        }
    }

    if (expect_ex("EX0301041;", RIG_OK, 1) != 0
            || expect_ex("EX030104-1;", RIG_OK, -1) != 0
            || expect_ex("EX030104-2147483648;", RIG_OK, INT_MIN) != 0)
    {
        return 1;
    }

    for (size_t i = 0; i < sizeof(invalid_ex) / sizeof(invalid_ex[0]); i++)
    {
        if (expect_ex(invalid_ex[i], -RIG_EPROTO, 0) != 0)
        {
            return 1;
        }
    }

    if (expect_monitor("ML0000;", 0, RIG_OK, 0) != 0
            || expect_monitor("ML0001;", 0, RIG_OK, 1) != 0
            || expect_monitor("ML1000;", 1, RIG_OK, 0) != 0
            || expect_monitor("ML1100;", 1, RIG_OK, 100) != 0
            || expect_monitor("ML1101;", 1, -RIG_EPROTO, 0) != 0)
    {
        return 1;
    }

    for (size_t i = 0; i < sizeof(invalid_monitor)
            / sizeof(invalid_monitor[0]); i++)
    {
        if (expect_monitor(invalid_monitor[i], 0, -RIG_EPROTO, 0) != 0)
        {
            return 1;
        }
    }

    if (expect_smeter("SM0000;", 0, RIG_OK, 0) != 0
            || expect_smeter("SM1255;", 1, RIG_OK, 255) != 0
            || expect_smeter("RM0123;", 0, -RIG_EPROTO, 0) != 0
            || expect_smeter("SM1123;", 0, -RIG_EPROTO, 0) != 0
            || expect_smeter("SM2123;", 2, -RIG_EPROTO, 0) != 0
            || expect_smeter("SM0123", 0, -RIG_EPROTO, 0) != 0
            || expect_smeter("SM0123;x", 0, -RIG_EPROTO, 0) != 0
            || expect_smeter("SM0-01;", 0, -RIG_EPROTO, 0) != 0
            || expect_smeter("SM0+01;", 0, -RIG_EPROTO, 0) != 0
            || expect_smeter("SM0256;", 0, -RIG_EPROTO, 0) != 0
            || expect_smeter("SM0999;", 0, -RIG_EPROTO, 0) != 0)
    {
        return 1;
    }

    return check_ext_parm_tables() || check_link_items();
}
