/*
 *  Hamlib Lab599 backend - TX-500MP description
 *  Copyright (c) 2026 by Sardar Azari AC8L
 *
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

#include <stdlib.h>
#include <stdio.h>
#include <string.h>

#include "hamlib/rig.h"
#include "kenwood.h"
#include "cal.h"

/*
 * Lab599 TX-500MP
 *
 * Lab599 CAT Protocol: https://downloads.lab599.com/Lab599-CAT-protocol.pdf
 *
 * The radio speaks one of two protocols, chosen in its menu "CAT Protocol":
 * TS2000 (the default, it answers ID019;) or LAB599 (ID505;).
 *
 * MD, page 5 of the document:
 *   1 LSB, 2 USB, 3 CW, 4 FM, 5 AM, 6 DIG, 7 CW-R
 * DIG is the radio's mode for sound card digital modes (FT8, JS8, Winlink):
 * upper sideband, with the audio through the DATA connector.  It is
 * RIG_MODE_PKTUSB here.  On a TS-2000 mode 6 is FSK, so with the TS-2000 and
 * TX-500 entries RIG_MODE_RTTY was the only way to DIG; their PKTUSB is
 * written as MDD;, which the document does not have and the radio ignores.
 *
 * In the TS2000 protocol the radio answers MD2; while it is in DIG, and its
 * IF; says mode 2 as well (seen on a TX-500MP): DIG can be set but reads
 * back as USB.  So tx500mp_set_mode always writes MD.  kenwood_set_mode
 * reads the mode first and writes only when it differs, which leaves the
 * radio in DIG when USB is asked for.  In the LAB599 protocol the radio
 * answers MD6; in DIG, so there DIG reads back as PKTUSB.
 *
 * The radio has one VFO.  It answers FB; and SP; with the bare command, and
 * FR1; and FT1; change nothing (seen on a TX-500MP), so there is no VFO B
 * and no split here.
 *
 * Levels and functions.  Each was set, read back and put back on a TX-500MP
 * before it was added here, in both protocols, and the radio answered the
 * same in both.  The numbers are the radio's own and differ
 * from the TS-2000's, and the shared Kenwood code finds some ranges by
 * writing outside them (PC000; PC255; MG000; MG255;), so all of them are
 * written and read in this file.
 *   PC  010 to 100  output power, percent of the maximum   RIG_LEVEL_RFPOWER
 *   MG  000 to 100  microphone gain                        RIG_LEVEL_MICGAIN
 *   MA  000 to 100  DIG gain: the level of the audio from  RIG_LEVEL_USB_AF_INPUT
 *                   the DATA connector in DIG
 *   AG0 000 to 250  volume                                 RIG_LEVEL_AF
 *   RG  000 to 100  RF gain                                RIG_LEVEL_RF
 *   VG  000 to 100  VOX gain                               RIG_LEVEL_VOXGAIN
 *   PL  001 to 100  speech compressor level                RIG_LEVEL_COMP
 *   NL  030 to 100  noise blanker level                    RIG_LEVEL_NB
 *   RL  001 to 100  noise reduction level                  RIG_LEVEL_NR
 *   ML  000 to 250  transmit monitor level                 RIG_LEVEL_MONITOR_GAIN
 *   VD  0000 to 5000 ms in steps of 100, VOX delay         RIG_LEVEL_VOXDELAY
 *   PA  0, 1        preamplifier, 18 dB                    RIG_LEVEL_PREAMP
 *   RA  00, 01      attenuator, 20 dB                      RIG_LEVEL_ATT
 *   VL              supply voltage, read only              RIG_LEVEL_VD_METER
 *   SM0 0000 to 0030  S-meter in dots, read only           RIG_LEVEL_RAWSTR,
 *                                                          RIG_LEVEL_STRENGTH
 *   SM0 while the radio transmits: the output power in dots, read only
 *                   RIG_LEVEL_RFPOWER_METER, RIG_LEVEL_RFPOWER_METER_WATTS
 *   RM1, RM         the SWR in dots, read only             RIG_LEVEL_SWR
 *   NB, NR, NT, PR  0, 1: noise blanker, noise reduction, automatic notch,
 *                   speech compressor       RIG_FUNC_NB, _NR, _ANF, _COMP
 *   LK  00, 10      lock                                   RIG_FUNC_LOCK
 *   MO  1 mutes the transmit monitor, 0 lets it through    RIG_FUNC_MON
 *   BY              squelch open                           get_dcd
 *
 * Where the radio differs from the document, or from what one would expect
 * (seen on a TX-500MP, the same in both protocols):
 *   RG  The radio keeps fewer steps than 101, so a value reads back up to
 *       four counts from what was written (010 as 006, 050 as 049, 091 as
 *       092).
 *   RA  Switching the attenuator on switches the preamplifier off, and it
 *       stays off when the attenuator is switched off again.
 *   VL  The answer is the voltage as text, VL13.6 ; with a space before the
 *       terminator.
 *   SM0 The S-meter in receive.  Only even numbers were seen.  Two dots are
 *       one S-unit and 18 dots are S9: there the bar on the radio's display
 *       ends at its 9.  The preamplifier (18 dB) moved the reading of a
 *       broadcast carrier by 6 dots and the attenuator (20 dB) by 6 to 8,
 *       so a dot is about 3 dB.  Above S9 the table follows the display's
 *       scale, whose "20" ends 6 dots after the 9.  No signal that strong
 *       was there to check it, and the last point, 30 dots as 40 dB over
 *       S9, only continues that scale.  While the radio transmits SM0 is
 *       the power (next point), so RIG_LEVEL_STRENGTH is for receive.
 *   SM0 The power in dots, against a wattmeter and a dummy load on 14 MHz,
 *       in FM: 3 dots 2 W, 9 dots 6 W, 13 dots 10 W.  The table below is
 *       these three points.  By the power setting the dots go 1, 3, 5, 7, 9,
 *       11 for 10 to 60 percent and stay at 12 or 13 from 70 percent up, so
 *       near full power the reading is coarse.  RM0 gives the same number
 *       but keeps it after the transmission, so SM0 is read, and only while
 *       PT says transmit.
 *   RM1 The SWR in dots, against the number on the radio's display, with
 *       1 W into an antenna tuned on and off the frequency: 0 dots at 1.0
 *       to 1.2, 1 dot at 1.3, 2 dots at 1.7 and at 1.9, 11 to 12 dots at
 *       4.9.  That is a dot for each third of SWR, the first just under
 *       1.3, and the table below is that line through the middle of each
 *       dot.  13 dots were the most seen; the table goes on to 30.  RM1
 *       chooses the meter that RM answers with and the choice stays, so
 *       the one found is put back after the reading.  The meter keeps its
 *       last value after the transmission, so it is read only while PT
 *       says transmit, and in receive the level is 1.0.
 *   SQ  Left out.  The radio reads the squelch with SQ; and not with SQ0;
 *       as the document has it, and it answers a set with a bare ; that the
 *       shared code takes for a wrong reply.
 *   GT, KS  Left out.  GT answers three digits where the document has two,
 *       and KS answered 100, outside the document's 004 to 060.
 *   VX  Left out until it is tried: switching VOX on can key the radio.
 */
#define TX500MP_MODES (RIG_MODE_SSB|RIG_MODE_CW|RIG_MODE_CWR|RIG_MODE_FM|\
                       RIG_MODE_AM|RIG_MODE_PKTUSB)
#define TX500MP_VFO (RIG_VFO_A)

#define TX500MP_FUNC (RIG_FUNC_NB|RIG_FUNC_NR|RIG_FUNC_ANF|RIG_FUNC_COMP|\
                      RIG_FUNC_LOCK|RIG_FUNC_MON)

#define TX500MP_LEVEL_SET (RIG_LEVEL_RFPOWER|RIG_LEVEL_MICGAIN|\
                           RIG_LEVEL_USB_AF_INPUT|RIG_LEVEL_AF|RIG_LEVEL_RF|\
                           RIG_LEVEL_VOXGAIN|RIG_LEVEL_COMP|RIG_LEVEL_NB|\
                           RIG_LEVEL_NR|RIG_LEVEL_MONITOR_GAIN|\
                           RIG_LEVEL_VOXDELAY|RIG_LEVEL_PREAMP|RIG_LEVEL_ATT)
#define TX500MP_LEVEL_GET (TX500MP_LEVEL_SET|RIG_LEVEL_VD_METER|\
                           RIG_LEVEL_RAWSTR|RIG_LEVEL_STRENGTH|\
                           RIG_LEVEL_RFPOWER_METER|RIG_LEVEL_SWR|\
                           RIG_LEVEL_RFPOWER_METER_WATTS)

#define TX500MP_PREAMP 18 /* dB, from the user manual */
#define TX500MP_ATT 20    /* dB, from the user manual */

/* the S-meter: dots to dB over S9, see the top of this file */
#define TX500MP_STR_CAL { 4, \
    { \
        {  0, -54 }, \
        { 18,   0 }, \
        { 24,  20 }, \
        { 30,  40 }, \
    } }

/* the power meter: dots to watts, see the top of this file */
#define TX500MP_RFPOWER_METER_CAL { 4, \
    { \
        {  0,  0.0f }, \
        {  3,  2.0f }, \
        {  9,  6.0f }, \
        { 13, 10.0f }, \
    } }

/* the SWR meter: dots to SWR, see the top of this file */
#define TX500MP_SWR_CAL { 3, \
    { \
        {  0,  1.0f }, \
        {  1,  1.4f }, \
        { 30, 11.1f }, \
    } }

static rmode_t tx500mp_mode_table[KENWOOD_MODE_TABLE_MAX] =
{
    [0] = RIG_MODE_NONE,
    [1] = RIG_MODE_LSB,
    [2] = RIG_MODE_USB,
    [3] = RIG_MODE_CW,
    [4] = RIG_MODE_FM,
    [5] = RIG_MODE_AM,
    [6] = RIG_MODE_PKTUSB, /* DIG */
    [7] = RIG_MODE_CWR,
};

static struct kenwood_priv_caps tx500mp_priv_caps =
{
    .cmdtrm = EOM_KEN,
    .mode_table = tx500mp_mode_table,
};

static int tx500mp_set_mode(RIG *rig, vfo_t vfo, rmode_t mode, pbwidth_t width)
{
    char buf[8];
    int kmode = rmode2kenwood(mode, tx500mp_mode_table);

    (void)vfo;
    (void)width; /* the filters are chosen by number (FL), not by width */

    if (kmode < 0)
    {
        rig_debug(RIG_DEBUG_WARN, "%s: unsupported mode '%s'\n", __func__,
                  rig_strrmode(mode));
        return -RIG_EINVAL;
    }

    SNPRINTF(buf, sizeof(buf), "MD%d", kmode);

    return kenwood_transaction(rig, buf, NULL, 0);
}

/*
 * The levels that Hamlib has as 0.0 to 1.0 and the radio as a number of
 * three digits: the command, and the lowest and highest number it takes.
 * 1.0 is the highest number; what would fall below the lowest is written as
 * the lowest.
 */
static const struct tx500mp_level
{
    setting_t level;
    const char *cmd;
    int min;
    int max;
} tx500mp_levels[] =
{
    { RIG_LEVEL_RFPOWER,      "PC",  10, 100 },
    { RIG_LEVEL_MICGAIN,      "MG",   0, 100 },
    { RIG_LEVEL_USB_AF_INPUT, "MA",   0, 100 },
    { RIG_LEVEL_AF,           "AG0",  0, 250 },
    { RIG_LEVEL_RF,           "RG",   0, 100 },
    { RIG_LEVEL_VOXGAIN,      "VG",   0, 100 },
    { RIG_LEVEL_COMP,         "PL",   1, 100 },
    { RIG_LEVEL_NB,           "NL",  30, 100 },
    { RIG_LEVEL_NR,           "RL",   1, 100 },
    { RIG_LEVEL_MONITOR_GAIN, "ML",   0, 250 },
};

static const struct tx500mp_level *tx500mp_find_level(setting_t level)
{
    size_t i;

    for (i = 0; i < sizeof(tx500mp_levels) / sizeof(tx500mp_levels[0]); i++)
    {
        if (tx500mp_levels[i].level == level)
        {
            return &tx500mp_levels[i];
        }
    }

    return NULL;
}

/* Read the number of an answer: PC; gives PC100;, SM0; gives SM00000;. */
static int tx500mp_get_number(RIG *rig, const char *cmd, int digits,
                              int *number)
{
    char buf[16];
    size_t len = strlen(cmd);
    int retval = kenwood_safe_transaction(rig, cmd, buf, sizeof(buf),
                                          len + digits);

    if (retval != RIG_OK)
    {
        return retval;
    }

    if (sscanf(buf + len, "%d", number) != 1)
    {
        rig_debug(RIG_DEBUG_ERR, "%s: no number in '%s'\n", __func__, buf);
        return -RIG_EPROTO;
    }

    return RIG_OK;
}

static int tx500mp_set_level(RIG *rig, vfo_t vfo, setting_t level, value_t val)
{
    char buf[12];
    const struct tx500mp_level *l = tx500mp_find_level(level);

    (void)vfo;

    if (l)
    {
        int n = (int)(val.f * l->max + 0.5f);

        if (n < l->min) { n = l->min; }

        if (n > l->max) { n = l->max; }

        SNPRINTF(buf, sizeof(buf), "%s%03d", l->cmd, n);
        return kenwood_transaction(rig, buf, NULL, 0);
    }

    switch (level)
    {
    case RIG_LEVEL_VOXDELAY: /* Hamlib: tenths of a second; the radio: ms */
        if (val.i < 0 || val.i > 50)
        {
            return -RIG_EINVAL;
        }

        SNPRINTF(buf, sizeof(buf), "VD%04d", val.i * 100);
        break;

    case RIG_LEVEL_PREAMP:
        if (val.i != 0 && val.i != TX500MP_PREAMP)
        {
            return -RIG_EINVAL;
        }

        SNPRINTF(buf, sizeof(buf), "PA%d", val.i ? 1 : 0);
        break;

    case RIG_LEVEL_ATT:
        if (val.i != 0 && val.i != TX500MP_ATT)
        {
            return -RIG_EINVAL;
        }

        SNPRINTF(buf, sizeof(buf), "RA%02d", val.i ? 1 : 0);
        break;

    default:
        rig_debug(RIG_DEBUG_ERR, "%s: unsupported level %s\n", __func__,
                  rig_strlevel(level));
        return -RIG_EINVAL;
    }

    return kenwood_transaction(rig, buf, NULL, 0);
}

static int tx500mp_get_level(RIG *rig, vfo_t vfo, setting_t level,
                             value_t *val)
{
    char buf[16];
    int retval;
    int number = 0;
    float volts;
    const struct tx500mp_level *l = tx500mp_find_level(level);

    (void)vfo;

    if (l)
    {
        retval = tx500mp_get_number(rig, l->cmd, 3, &number);
        val->f = (float)number / l->max;
        return retval;
    }

    switch (level)
    {
    case RIG_LEVEL_VOXDELAY:
        retval = tx500mp_get_number(rig, "VD", 4, &number);
        val->i = number / 100;
        break;

    case RIG_LEVEL_PREAMP: /* PA10; is on, PA00; off */
        retval = tx500mp_get_number(rig, "PA", 2, &number);
        val->i = number >= 10 ? TX500MP_PREAMP : 0;
        break;

    case RIG_LEVEL_ATT: /* RA0100; is on, RA0000; off */
        retval = tx500mp_get_number(rig, "RA", 4, &number);
        val->i = number >= 100 ? TX500MP_ATT : 0;
        break;

    case RIG_LEVEL_VD_METER: /* VL13.6 ; */
        retval = kenwood_transaction(rig, "VL", buf, sizeof(buf));

        if (retval != RIG_OK)
        {
            return retval;
        }

        if (sscanf(buf + 2, "%f", &volts) != 1)
        {
            rig_debug(RIG_DEBUG_ERR, "%s: no voltage in '%s'\n", __func__, buf);
            return -RIG_EPROTO;
        }

        val->f = volts;
        break;

    case RIG_LEVEL_RAWSTR:
    case RIG_LEVEL_STRENGTH:
        retval = tx500mp_get_number(rig, "SM0", 4, &number);
        val->i = level == RIG_LEVEL_RAWSTR ? number :
                 (int) rig_raw2val(number, &rig->caps->str_cal);
        break;

    case RIG_LEVEL_SWR:
    {
        int meter;

        /* the meter keeps its last value, so only while the radio transmits */
        retval = tx500mp_get_number(rig, "PT", 1, &number);

        if (retval != RIG_OK)
        {
            return retval;
        }

        val->f = 1.0f;

        if (number == 0)
        {
            break;
        }

        /* RM; answers RM and five digits: the meter chosen and its dots */
        retval = tx500mp_get_number(rig, "RM", 5, &number);

        if (retval != RIG_OK)
        {
            return retval;
        }

        meter = number / 10000;

        if (meter != 1)
        {
            retval = kenwood_transaction(rig, "RM1", NULL, 0);

            if (retval != RIG_OK)
            {
                return retval;
            }

            retval = tx500mp_get_number(rig, "RM", 5, &number);

            /* back to the meter that was chosen, whatever was read */
            SNPRINTF(buf, sizeof(buf), "RM%d", meter);
            kenwood_transaction(rig, buf, NULL, 0);

            if (retval != RIG_OK)
            {
                return retval;
            }
        }

        val->f = rig_raw2val_float(number % 10000, &rig->caps->swr_cal);
        break;
    }

    case RIG_LEVEL_RFPOWER_METER:
    case RIG_LEVEL_RFPOWER_METER_WATTS:
        /* SM0 is the power only while the radio transmits */
        retval = tx500mp_get_number(rig, "PT", 1, &number);

        if (retval != RIG_OK)
        {
            return retval;
        }

        val->f = 0;

        if (number == 0)
        {
            break;
        }

        retval = tx500mp_get_number(rig, "SM0", 4, &number);

        if (retval != RIG_OK)
        {
            return retval;
        }

        val->f = rig_raw2val_float(number, &rig->caps->rfpower_meter_cal);

        if (level == RIG_LEVEL_RFPOWER_METER)
        {
            /* a part of the band's maximum: 7 W on 6 m, 10 W below */
            val->f /= STATE(rig)->current_freq >= MHz(45) ? 7.0f : 10.0f;

            if (val->f > 1.0f) { val->f = 1.0f; }
        }

        break;

    default:
        rig_debug(RIG_DEBUG_ERR, "%s: unsupported level %s\n", __func__,
                  rig_strlevel(level));
        return -RIG_EINVAL;
    }

    return retval;
}

/*
 * The functions, each one digit that is 0 or 1.  LK has a second digit
 * that is always 0.  MO is the other way round: 1 mutes the monitor.
 */
static const char *tx500mp_func_cmd(setting_t func)
{
    switch (func)
    {
    case RIG_FUNC_NB: return "NB";

    case RIG_FUNC_NR: return "NR";

    case RIG_FUNC_ANF: return "NT";

    case RIG_FUNC_COMP: return "PR";

    case RIG_FUNC_LOCK: return "LK";

    case RIG_FUNC_MON: return "MO";

    default: return NULL;
    }
}

static int tx500mp_set_func(RIG *rig, vfo_t vfo, setting_t func, int status)
{
    char buf[8];
    const char *cmd = tx500mp_func_cmd(func);
    int on = status ? 1 : 0;

    (void)vfo;

    if (!cmd)
    {
        rig_debug(RIG_DEBUG_ERR, "%s: unsupported function %s\n", __func__,
                  rig_strfunc(func));
        return -RIG_EINVAL;
    }

    if (func == RIG_FUNC_MON)
    {
        on = !on;
    }

    SNPRINTF(buf, sizeof(buf), "%s%d%s", cmd, on,
             func == RIG_FUNC_LOCK ? "0" : "");

    return kenwood_transaction(rig, buf, NULL, 0);
}

static int tx500mp_get_func(RIG *rig, vfo_t vfo, setting_t func, int *status)
{
    const char *cmd = tx500mp_func_cmd(func);
    int retval;
    int number = 0;

    (void)vfo;

    if (!cmd)
    {
        rig_debug(RIG_DEBUG_ERR, "%s: unsupported function %s\n", __func__,
                  rig_strfunc(func));
        return -RIG_EINVAL;
    }

    if (func == RIG_FUNC_LOCK) /* LK10; is locked */
    {
        retval = tx500mp_get_number(rig, cmd, 2, &number);
        *status = number >= 10;
    }
    else
    {
        retval = tx500mp_get_number(rig, cmd, 1, &number);
        *status = func == RIG_FUNC_MON ? number == 0 : number != 0;
    }

    return retval;
}

/* BY10; while the squelch is open, BY00; while it is closed. */
static int tx500mp_get_dcd(RIG *rig, vfo_t vfo, dcd_t *dcd)
{
    int number = 0;
    int retval = tx500mp_get_number(rig, "BY", 2, &number);

    (void)vfo;

    *dcd = number >= 10 ? RIG_DCD_ON : RIG_DCD_OFF;

    return retval;
}

/*
 * TX-500MP rig capabilities.
 *
 * Frequency, mode, PTT, and the levels and functions listed at the top of
 * this file.  What the radio has beyond them is left out until it is
 * checked against the radio.
 */
struct rig_caps tx500mp_caps =
{
    RIG_MODEL(RIG_MODEL_LAB599_TX500MP),
    .model_name = "TX-500MP",
    .mfg_name =  "Lab599",
    .version =  BACKEND_VER ".0",
    .copyright =  "LGPL",
    .status =  RIG_STATUS_BETA,
    .rig_type =  RIG_TYPE_TRANSCEIVER,
    .ptt_type =  RIG_PTT_RIG,
    .dcd_type =  RIG_DCD_RIG,
    .port_type =  RIG_PORT_SERIAL,
    .serial_rate_min =  9600,
    .serial_rate_max =  9600,
    .serial_data_bits =  8,
    .serial_stop_bits =  1,
    .serial_parity =  RIG_PARITY_NONE,
    .serial_handshake =  RIG_HANDSHAKE_NONE,
    .write_delay =  0,
    .post_write_delay =  0, /* ms */
    .timeout =  500,
    .retry =  3,

    .has_get_func =  TX500MP_FUNC,
    .has_set_func =  TX500MP_FUNC,
    .has_get_level =  TX500MP_LEVEL_GET,
    .has_set_level =  RIG_LEVEL_SET(TX500MP_LEVEL_SET),
    .level_gran =  {
        [LVL_RAWSTR] = { .min = { .i = 0 }, .max = { .i = 30 } },
        [LVL_STRENGTH] = { .min = { .i = -54 }, .max = { .i = 40 } },
        [LVL_SWR] = { .min = { .f = 1.0f }, .max = { .f = 11.1f }, .step = { .f = 1.0f / 3.0f } },
        [LVL_PREAMP] = { .min = { .i = 0 }, .max = { .i = TX500MP_PREAMP }, .step = { .i = TX500MP_PREAMP } },
        [LVL_ATT] = { .min = { .i = 0 }, .max = { .i = TX500MP_ATT }, .step = { .i = TX500MP_ATT } },
        [LVL_VOXDELAY] = { .min = { .i = 0 }, .max = { .i = 50 }, .step = { .i = 1 } },
        [LVL_RFPOWER] = { .min = { .f = 0.1f }, .max = { .f = 1.0f }, .step = { .f = 1.0f / 100.0f } },
        [LVL_MICGAIN] = { .min = { .f = 0 }, .max = { .f = 1.0f }, .step = { .f = 1.0f / 100.0f } },
        [LVL_USB_AF_INPUT] = { .min = { .f = 0 }, .max = { .f = 1.0f }, .step = { .f = 1.0f / 100.0f } },
        [LVL_AF] = { .min = { .f = 0 }, .max = { .f = 1.0f }, .step = { .f = 1.0f / 250.0f } },
        [LVL_RF] = { .min = { .f = 0 }, .max = { .f = 1.0f }, .step = { .f = 1.0f / 100.0f } },
        [LVL_VOXGAIN] = { .min = { .f = 0 }, .max = { .f = 1.0f }, .step = { .f = 1.0f / 100.0f } },
        [LVL_COMP] = { .min = { .f = 0.01f }, .max = { .f = 1.0f }, .step = { .f = 1.0f / 100.0f } },
        [LVL_NB] = { .min = { .f = 0.3f }, .max = { .f = 1.0f }, .step = { .f = 1.0f / 100.0f } },
        [LVL_NR] = { .min = { .f = 0.01f }, .max = { .f = 1.0f }, .step = { .f = 1.0f / 100.0f } },
        [LVL_MONITOR_GAIN] = { .min = { .f = 0 }, .max = { .f = 1.0f }, .step = { .f = 1.0f / 250.0f } },
        [LVL_VD_METER] = { .min = { .f = 0 }, .max = { .f = 15.0f }, .step = { .f = 0.1f } },
        [LVL_RFPOWER_METER] = { .min = { .f = 0 }, .max = { .f = 1.0f }, .step = { .f = 1.0f / 13.0f } },
        [LVL_RFPOWER_METER_WATTS] = { .min = { .f = 0 }, .max = { .f = 10.0f }, .step = { .f = 2.0f / 3.0f } },
    },
    .preamp =  { TX500MP_PREAMP, RIG_DBLST_END, },
    .attenuator =  { TX500MP_ATT, RIG_DBLST_END, },
    .has_get_parm =  RIG_PARM_NONE,
    .has_set_parm =  RIG_PARM_NONE,
    .targetable_vfo =  0,
    .transceive =  RIG_TRN_OFF,

    /* from the user manual: receive 0.5 to 56 MHz; transmit 1 to 30 MHz,
       1 to 10 W, and 45 to 56 MHz, 1 to 7 W */
    .rx_range_list1 =  {
        {kHz(500), MHz(56), TX500MP_MODES, -1, -1, TX500MP_VFO},
        RIG_FRNG_END,
    }, /* rx range */
    .tx_range_list1 =  {
        {MHz(1), MHz(30), TX500MP_MODES, W(1), W(10), TX500MP_VFO},
        {MHz(45), MHz(56), TX500MP_MODES, W(1), W(7), TX500MP_VFO},
        RIG_FRNG_END,
    }, /* tx range */

    .rx_range_list2 =  {
        {kHz(500), MHz(56), TX500MP_MODES, -1, -1, TX500MP_VFO},
        RIG_FRNG_END,
    }, /* rx range */
    .tx_range_list2 =  {
        {MHz(1), MHz(30), TX500MP_MODES, W(1), W(10), TX500MP_VFO},
        {MHz(45), MHz(56), TX500MP_MODES, W(1), W(7), TX500MP_VFO},
        RIG_FRNG_END,
    }, /* tx range */

    .tuning_steps =  {
        {TX500MP_MODES, 1},
        {TX500MP_MODES, 0}, /* any tuning step */
        RIG_TS_END,
    },

    /* mode/filter list, remember: order matters! */
    /* nominal widths, as the TX-500 entry has them */
    .filters =  {
        {RIG_MODE_SSB | RIG_MODE_PKTUSB, kHz(2.2)},
        {RIG_MODE_CW | RIG_MODE_CWR, Hz(600)},
        {RIG_MODE_AM, kHz(6)},
        {RIG_MODE_FM, kHz(12)},
        RIG_FLT_END,
    },

    .str_cal = TX500MP_STR_CAL,
    .swr_cal = TX500MP_SWR_CAL,
    .rfpower_meter_cal = TX500MP_RFPOWER_METER_CAL,

    .priv = (void *)& tx500mp_priv_caps,

    .rig_init = kenwood_init,
    .rig_open = kenwood_open,
    .rig_close = kenwood_close,
    .rig_cleanup = kenwood_cleanup,
    .set_freq =  kenwood_set_freq,
    .get_freq =  kenwood_get_freq,
    .set_mode =  tx500mp_set_mode,
    .get_mode =  kenwood_get_mode,
    .get_vfo =  kenwood_get_vfo_if,
    .get_ptt =  kenwood_get_ptt,
    .set_ptt =  kenwood_set_ptt,
    .get_dcd =  tx500mp_get_dcd,
    .set_func =  tx500mp_set_func,
    .get_func =  tx500mp_get_func,
    .set_level =  tx500mp_set_level,
    .get_level =  tx500mp_get_level,
    .hamlib_check_rig_caps = HAMLIB_CHECK_RIG_CAPS
};
