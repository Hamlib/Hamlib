/*
 * Hamlib Yaesu backend - FTX-1 Audio and Levels Group
 * Copyright (c) 2025 by Terrell Deppe (KJ5HST)
 *
 * This file implements CAT commands for audio gain, RF gain, meters, and AGC.
 *
 * CAT Commands in this file:
 *   AG P1 P2P3P4;    - AF Gain (P1=VFO 0/1, P2-P4=000-255)
 *   RG P1 P2P3P4;    - RF Gain (P1=VFO 0/1, P2-P4=000-255)
 *   MG P1P2P3;       - Mic Gain (000-100)
 *   GT P1P2P3P4;     - AGC Time Constant (0000-6000ms or code)
 *   ML P1P2P3;       - Monitor on/off or level (selector-dependent)
 *   SM P1;           - S-Meter Read (P1=0 main, returns 0000-0255)
 *   RM P1;           - Meter Read (1=Main S, 2=Sub S, 3=COMP, 4=ALC, 5=PO, 6=SWR, 7=ID, 8=VDD)
 *   PC P1 P2P2P2;    - Power Control (P1=1 field head, P1=2 SPA-1)
 *                      Field head: 0.5-10W (can return decimal: PC10.5, PC11.5)
 *                      SPA-1: 5-100W (PC2005 to PC2100)
 *   VG P1P2P3;       - VOX Gain (000-100)
 *   VD P1P2P3P4;     - VOX Delay (0030-3000ms)
 *   SD P1P2P3P4;     - CW Break-in Delay (0030-3000ms)
 */

#include <ctype.h>
#include <math.h>
#include <stdlib.h>
#include <string.h>
#include <hamlib/rig.h>
#include "cal.h"
#include "iofunc.h"
#include "misc.h"
#include "yaesu.h"
#include "newcat.h"
#include "ftx1.h"

/* Level ranges */
#define FTX1_AF_GAIN_MIN 0
#define FTX1_AF_GAIN_MAX 255
#define FTX1_RF_GAIN_MIN 0
#define FTX1_RF_GAIN_MAX 255
#define FTX1_MIC_GAIN_MIN 0
#define FTX1_MIC_GAIN_MAX 100
#define FTX1_SMETER_MAX 255

/* Set AF Gain (AG P1 P2P3P4;) */
int ftx1_set_af_gain(RIG *rig, vfo_t vfo, float val)
{
    struct newcat_priv_data *priv = STATE(rig)->priv;
    int p1 = ftx1_vfo_to_p1(rig, vfo);
    int level = (int)(val * FTX1_AF_GAIN_MAX);

    rig_debug(RIG_DEBUG_VERBOSE, "%s: vfo=%s p1=%d val=%f\n", __func__,
              rig_strvfo(vfo), p1, val);

    if (level < FTX1_AF_GAIN_MIN) level = FTX1_AF_GAIN_MIN;
    if (level > FTX1_AF_GAIN_MAX) level = FTX1_AF_GAIN_MAX;

    SNPRINTF(priv->cmd_str, sizeof(priv->cmd_str), "AG%d%03d;", p1, level);
    return newcat_set_cmd(rig);
}

/* Get AF Gain */
int ftx1_get_af_gain(RIG *rig, vfo_t vfo, float *val)
{
    struct newcat_priv_data *priv = STATE(rig)->priv;
    int ret;
    int p1 = ftx1_vfo_to_p1(rig, vfo);
    int p1_resp, level;

    rig_debug(RIG_DEBUG_VERBOSE, "%s: vfo=%s p1=%d\n", __func__,
              rig_strvfo(vfo), p1);

    SNPRINTF(priv->cmd_str, sizeof(priv->cmd_str), "AG%d;", p1);

    ret = newcat_get_cmd(rig);
    if (ret != RIG_OK) return ret;

    if (sscanf(priv->ret_data + 2, "%1d%3d", &p1_resp, &level) != 2)
    {
        rig_debug(RIG_DEBUG_ERR, "%s: failed to parse '%s'\n", __func__,
                  priv->ret_data);
        return -RIG_EPROTO;
    }

    *val = (float)level / FTX1_AF_GAIN_MAX;
    return RIG_OK;
}

/* Set RF Gain (RG P1 P2P3P4;) */
int ftx1_set_rf_gain(RIG *rig, vfo_t vfo, float val)
{
    struct newcat_priv_data *priv = STATE(rig)->priv;
    int p1 = ftx1_vfo_to_p1(rig, vfo);
    int level = (int)(val * FTX1_RF_GAIN_MAX);

    rig_debug(RIG_DEBUG_VERBOSE, "%s: vfo=%s p1=%d val=%f\n", __func__,
              rig_strvfo(vfo), p1, val);

    if (level < FTX1_RF_GAIN_MIN) level = FTX1_RF_GAIN_MIN;
    if (level > FTX1_RF_GAIN_MAX) level = FTX1_RF_GAIN_MAX;

    SNPRINTF(priv->cmd_str, sizeof(priv->cmd_str), "RG%d%03d;", p1, level);
    return newcat_set_cmd(rig);
}

/* Get RF Gain */
int ftx1_get_rf_gain(RIG *rig, vfo_t vfo, float *val)
{
    struct newcat_priv_data *priv = STATE(rig)->priv;
    int ret;
    int p1 = ftx1_vfo_to_p1(rig, vfo);
    int p1_resp, level;

    rig_debug(RIG_DEBUG_VERBOSE, "%s: vfo=%s p1=%d\n", __func__,
              rig_strvfo(vfo), p1);

    SNPRINTF(priv->cmd_str, sizeof(priv->cmd_str), "RG%d;", p1);

    ret = newcat_get_cmd(rig);
    if (ret != RIG_OK) return ret;

    if (sscanf(priv->ret_data + 2, "%1d%3d", &p1_resp, &level) != 2)
    {
        rig_debug(RIG_DEBUG_ERR, "%s: failed to parse '%s'\n", __func__,
                  priv->ret_data);
        return -RIG_EPROTO;
    }

    *val = (float)level / FTX1_RF_GAIN_MAX;
    return RIG_OK;
}

/* Set Mic Gain (MG P1P2P3;) */
int ftx1_set_mic_gain(RIG *rig, float val)
{
    struct newcat_priv_data *priv = STATE(rig)->priv;
    int level = (int)(val * FTX1_MIC_GAIN_MAX);

    rig_debug(RIG_DEBUG_VERBOSE, "%s: val=%f\n", __func__, val);

    if (level < FTX1_MIC_GAIN_MIN) level = FTX1_MIC_GAIN_MIN;
    if (level > FTX1_MIC_GAIN_MAX) level = FTX1_MIC_GAIN_MAX;

    SNPRINTF(priv->cmd_str, sizeof(priv->cmd_str), "MG%03d;", level);
    return newcat_set_cmd(rig);
}

/* Get Mic Gain */
int ftx1_get_mic_gain(RIG *rig, float *val)
{
    struct newcat_priv_data *priv = STATE(rig)->priv;
    int ret;
    int level;

    rig_debug(RIG_DEBUG_VERBOSE, "%s\n", __func__);

    SNPRINTF(priv->cmd_str, sizeof(priv->cmd_str), "MG;");

    ret = newcat_get_cmd(rig);
    if (ret != RIG_OK) return ret;

    if (sscanf(priv->ret_data + 2, "%3d", &level) != 1)
    {
        rig_debug(RIG_DEBUG_ERR, "%s: failed to parse '%s'\n", __func__,
                  priv->ret_data);
        return -RIG_EPROTO;
    }

    *val = (float)level / FTX1_MIC_GAIN_MAX;
    return RIG_OK;
}

int ftx1_parse_monitor_response(const char *response, int selector, int *level)
{
    int parsed_level;

    if (selector < 0 || selector > 1 || strlen(response) != 7
            || response[0] != 'M' || response[1] != 'L'
            || response[2] != '0' + selector
            || response[3] < '0' || response[3] > '9'
            || response[4] < '0' || response[4] > '9'
            || response[5] < '0' || response[5] > '9'
            || response[6] != ';')
    {
        return -RIG_EPROTO;
    }

    parsed_level = (response[3] - '0') * 100 + (response[4] - '0') * 10
                   + response[5] - '0';

    if ((selector == 0 && parsed_level > 1) || parsed_level > 100)
    {
        return -RIG_EPROTO;
    }

    *level = parsed_level;
    return RIG_OK;
}

int ftx1_parse_smeter_response(const char *response, int p1, int *val)
{
    int level;

    /* Response: SM P1 P2P3P4; (P2-P4 is 3 digits 000-255 per spec) */
    if (p1 < 0 || p1 > 1 || strlen(response) != 7
            || response[0] != 'S' || response[1] != 'M'
            || response[2] != '0' + p1
            || response[3] < '0' || response[3] > '9'
            || response[4] < '0' || response[4] > '9'
            || response[5] < '0' || response[5] > '9'
            || response[6] != ';')
    {
        return -RIG_EPROTO;
    }

    level = (response[3] - '0') * 100 + (response[4] - '0') * 10
            + response[5] - '0';

    if (level > FTX1_SMETER_MAX)
    {
        return -RIG_EPROTO;
    }

    *val = level;
    return RIG_OK;
}

static int ftx1_is_digit(char c)
{
    return isdigit((unsigned char) c);
}

/*
 * Parse a PC reply. The radio sends exactly these forms:
 *   PC1ddd;  Field head, whole watts (PC1005;)
 *   PC1d.d;  Field head, tenths below 10 W (PC10.5;, PC17.1;)
 *   PC2ddd;  SPA-1, whole watts (PC2050;)
 * Anything else is a protocol error. The power is returned in tenths of a
 * watt and the head as the P1 digit (1 or 2).
 */
int ftx1_parse_power(const char *reply, int *p1, int *tenths)
{
    if (strlen(reply) != 7 || reply[0] != 'P' || reply[1] != 'C'
            || reply[6] != ';')
    {
        return -RIG_EPROTO;
    }

    if (reply[2] == '1' && ftx1_is_digit(reply[3]) && reply[4] == '.'
            && ftx1_is_digit(reply[5]))
    {
        *p1 = 1;
        *tenths = (reply[3] - '0') * 10 + (reply[5] - '0');
        return RIG_OK;
    }

    if ((reply[2] == '1' || reply[2] == '2') && ftx1_is_digit(reply[3])
            && ftx1_is_digit(reply[4]) && ftx1_is_digit(reply[5]))
    {
        *p1 = reply[2] - '0';
        *tenths = ((reply[3] - '0') * 100 + (reply[4] - '0') * 10
                   + (reply[5] - '0')) * 10;
        return RIG_OK;
    }

    return -RIG_EPROTO;
}

static int ftx1_read_power(RIG *rig, int *head_type, float *watts)
{
    struct newcat_priv_data *priv = STATE(rig)->priv;
    int detected_head = ftx1_get_head_type(rig);
    int reply_head;
    int ret;
    int p1;
    int tenths;

    SNPRINTF(priv->cmd_str, sizeof(priv->cmd_str), "PC;");
    ret = newcat_get_cmd(rig);

    if (ret != RIG_OK)
    {
        return ret;
    }

    if (ftx1_parse_power(priv->ret_data, &p1, &tenths) != RIG_OK)
    {
        rig_debug(RIG_DEBUG_ERR, "%s: malformed PC reply '%s'\n", __func__,
                  priv->ret_data);
        return -RIG_EPROTO;
    }

    reply_head = p1 == 1 ? FTX1_HEAD_FIELD : FTX1_HEAD_SPA1;

    if (detected_head == FTX1_HEAD_UNKNOWN)
    {
        ftx1_set_head_type(rig, reply_head);
    }

    *head_type = reply_head;

    if (watts)
    {
        *watts = tenths / 10.0f;
    }

    return RIG_OK;
}

/* Get S-Meter (SM P1;) */
int ftx1_get_smeter(RIG *rig, vfo_t vfo, int *val)
{
    struct newcat_priv_data *priv = STATE(rig)->priv;
    int ret;
    int p1 = ftx1_vfo_to_p1(rig, vfo);

    rig_debug(RIG_DEBUG_VERBOSE, "%s: vfo=%s p1=%d\n", __func__,
              rig_strvfo(vfo), p1);

    SNPRINTF(priv->cmd_str, sizeof(priv->cmd_str), "SM%d;", p1);

    ret = newcat_get_cmd(rig);
    if (ret != RIG_OK) return ret;

    ret = ftx1_parse_smeter_response(priv->ret_data, p1, val);

    if (ret != RIG_OK)
    {
        rig_debug(RIG_DEBUG_ERR, "%s: failed to parse '%s'\n", __func__,
                  priv->ret_data);
    }

    return ret;
}

/* Get Meter (RM P1;) - various meters */
int ftx1_get_meter(RIG *rig, int meter_type, int *val)
{
    struct newcat_priv_data *priv = STATE(rig)->priv;
    int ret;
    int p1_resp, level;

    rig_debug(RIG_DEBUG_VERBOSE, "%s: meter_type=%d\n", __func__, meter_type);

    /* meter_type per CAT manual p.23: 1=Main S, 2=Sub S, 3=COMP, 4=ALC, 5=PO, 6=SWR, 7=ID, 8=VDD */
    if (meter_type < 1 || meter_type > 8)
    {
        return -RIG_EINVAL;
    }

    SNPRINTF(priv->cmd_str, sizeof(priv->cmd_str), "RM%d;", meter_type);

    ret = newcat_get_cmd(rig);
    if (ret != RIG_OK) return ret;

    /* Response: RM P1 P2P3P4; */
    if (sscanf(priv->ret_data + 2, "%1d%3d", &p1_resp, &level) != 2)
    {
        rig_debug(RIG_DEBUG_ERR, "%s: failed to parse '%s'\n", __func__,
                  priv->ret_data);
        return -RIG_EPROTO;
    }

    *val = level;
    return RIG_OK;
}

static const char ftx1_cat_term = ';';

#define FTX1_PC_FRAMES 256      /* replies read before giving up on the last */
#define FTX1_RESYNC_FRAMES 256  /* replies a resync reads before giving up */

/*
 * Menu items read to mark a resync's own reply: any item the radio reads at
 * once will do. A different one each time, so that a resync can't stop at an
 * earlier one's late reply unless all of the last eight stopped early.
 */
static const char *const ftx1_resync_markers[] =
{
    "EX040102;", "EX040103;", "EX040104;", "EX040105;",
    "EX040106;", "EX040107;", "EX040108;", "EX040201;"
};

/*
 * Every PC exchange ends with the same ID reply, so after one that stopped
 * before it, its replies could still come and pass for the next one's. Before
 * the next one, read a marker item and skip everything up to its reply: the
 * radio answers in order, so every late reply to an earlier command comes
 * before it. A marker reply holds no PC or ID reply, so a late one can't pass
 * for part of an exchange.
 */
static int ftx1_power_resync(RIG *rig)
{
    struct newcat_priv_data *priv = STATE(rig)->priv;
    hamlib_port_t *rp = RIGPORT(rig);
    const char *marker = ftx1_resync_markers[priv->ftx1_ex_resyncs++
                                             % (sizeof(ftx1_resync_markers)
                                                / sizeof(ftx1_resync_markers[0]))];
    char reply[NEWCAT_DATA_LEN];
    int ret;

    rig_debug(RIG_DEBUG_TRACE, "cmd_str = %s\n", marker);
    ret = write_block(rp, (const unsigned char *) marker, strlen(marker));

    if (ret != RIG_OK)
    {
        return ret;
    }

    for (int frame = 0; frame < FTX1_RESYNC_FRAMES; frame++)
    {
        int n = read_string(rp, (unsigned char *) reply, sizeof(reply),
                            &ftx1_cat_term, 1, 0, 1);

        if (n <= 0)
        {
            ret = n < 0 ? n : -RIG_ETIMEOUT;
            rig_debug(RIG_DEBUG_ERR, "%s: no reply to %s: %s\n", __func__,
                      marker, rigerror2(ret));
            rig_flush(rp);
            return ret;
        }

        if (strncmp(reply, marker, 8) == 0)
        {
            return RIG_OK;
        }

        rig_debug(RIG_DEBUG_WARN, "%s: skipping '%s'\n", __func__, reply);
    }

    rig_debug(RIG_DEBUG_ERR, "%s: too many replies before %s's\n", __func__,
              marker);
    rig_flush(rp);
    return -RIG_EPROTO;
}

/*
 * Send AI;, a PC setting, PC; and ID;, each in its own write (the port's
 * post-write delay is the gap the radio needs between commands), and read
 * every reply up to the one to ID;, so that nothing is left to answer a later
 * command. Replies before the AI reply were left from earlier commands and
 * are skipped. After it come ?; if the radio refused the setting, the PC;
 * reply, and the ID reply. With auto information on (AI1;) the radio also
 * sends unrequested frames, and echoes a change of power as a PC frame before
 * the PC; reply: those are skipped, and the last PC frame is the read-back.
 *
 * Returns RIG_OK with the PC readback in *reply_tenths, -RIG_ERJCTED if the
 * radio rejected the setting, -RIG_EPROTO for any other set of replies, or
 * the port error if the ID reply doesn't arrive.
 */
static int ftx1_power_exchange(RIG *rig, const char *cmd, int p1,
                               int *reply_tenths)
{
    struct newcat_priv_data *priv = STATE(rig)->priv;
    hamlib_port_t *rp = RIGPORT(rig);
    const char *const cmds[] = { "AI;", cmd, "PC;", "ID;" };
    char reply[NEWCAT_DATA_LEN];
    char power[NEWCAT_DATA_LEN] = "";
    int fenced = 0;
    int ai_on = 0;
    int refusals = 0;
    int powers = 0;
    int unrequested = 0;
    int out_of_order = 0;
    int reply_p1;
    int ret;

    rig_flush(rp);

    /* until its ID reply is read, this exchange's replies may come late */
    priv->ftx1_ex_unfinished = 1;

    for (size_t i = 0; i < sizeof(cmds) / sizeof(cmds[0]); i++)
    {
        rig_debug(RIG_DEBUG_TRACE, "cmd_str = %s\n", cmds[i]);
        ret = write_block(rp, (const unsigned char *) cmds[i], strlen(cmds[i]));

        if (ret != RIG_OK)
        {
            return ret;
        }
    }

    for (int frame = 0;; frame++)
    {
        int n;

        if (frame == FTX1_PC_FRAMES)
        {
            rig_debug(RIG_DEBUG_ERR, "%s: too many replies to %s\n", __func__,
                      cmd);
            rig_flush(rp);
            return -RIG_EPROTO;
        }

        n = read_string(rp, (unsigned char *) reply, sizeof(reply),
                        &ftx1_cat_term, 1, 0, 1);

        if (n <= 0)
        {
            ret = n < 0 ? n : -RIG_ETIMEOUT;
            rig_debug(RIG_DEBUG_ERR, "%s: no ID reply after %s: %s\n", __func__,
                      cmd, rigerror2(ret));
            rig_flush(rp);
            return ret;
        }

        if (!fenced)
        {
            if (strcmp(reply, "AI0;") == 0 || strcmp(reply, "AI1;") == 0)
            {
                fenced = 1;
                ai_on = reply[2] == '1';
            }
            else
            {
                rig_debug(RIG_DEBUG_WARN, "%s: skipping '%s'\n", __func__, reply);
            }

            continue;
        }

        if (strcmp(reply, "ID" FTX1_RADIO_ID ";") == 0)
        {
            break;
        }

        if (strcmp(reply, "?;") == 0)
        {
            /* the setting's ?; comes before the PC; reply */
            out_of_order |= powers > 0;
            refusals++;
        }
        else if (strncmp(reply, "PC", 2) == 0)
        {
            SNPRINTF(power, sizeof(power), "%s", reply);
            powers++;
        }
        else
        {
            rig_debug(RIG_DEBUG_WARN, "%s: unrequested '%s'\n", __func__, reply);
            unrequested = 1;
        }
    }

    /* every reply to this exchange has been read */
    priv->ftx1_ex_unfinished = 0;

    if (out_of_order || refusals > 1 || powers == 0
            || (!ai_on && (unrequested || powers > 1))
            || ftx1_parse_power(power, &reply_p1, reply_tenths) != RIG_OK
            || reply_p1 != p1)
    {
        rig_debug(RIG_DEBUG_ERR, "%s: unexpected replies to %s: %d PC, %d ?;, "
                  "last '%s'\n", __func__, cmd, powers, refusals, power);
        return -RIG_EPROTO;
    }

    if (refusals > 0)
    {
        rig_debug(RIG_DEBUG_ERR, "%s: %s rejected\n", __func__, cmd);
        return -RIG_ERJCTED;
    }

    return RIG_OK;
}

/*
 * Format a PC setting: tenths of a watt for the Field head (P1 1), whole
 * watts for the SPA-1.
 */
static void ftx1_format_power(char *cmd, size_t size, int p1, int tenths)
{
    if (p1 == 2)
    {
        SNPRINTF(cmd, size, "PC2%03d;", tenths / 10);
    }
    else if (tenths % 10 == 0)
    {
        SNPRINTF(cmd, size, "PC1%03d;", tenths / 10);
    }
    else
    {
        SNPRINTF(cmd, size, "PC1%d.%d;", tenths / 10, tenths % 10);
    }
}

/* one exchange, after a resync if the last one stopped early */
static int ftx1_power_attempt(RIG *rig, const char *cmd, int p1,
                              int *reply_tenths)
{
    struct newcat_priv_data *priv = STATE(rig)->priv;

    if (priv->ftx1_ex_unfinished)
    {
        int ret = ftx1_power_resync(rig);

        if (ret != RIG_OK)
        {
            return ret;
        }
    }

    return ftx1_power_exchange(rig, cmd, p1, reply_tenths);
}

/* Run the exchange, trying a reply that doesn't fit it once more. */
static int ftx1_power_exchange_retry(RIG *rig, const char *cmd, int p1,
                                     int *reply_tenths)
{
    int ret = ftx1_power_attempt(rig, cmd, p1, reply_tenths);

    return ret == -RIG_EPROTO ? ftx1_power_attempt(rig, cmd, p1, reply_tenths)
           : ret;
}

/* Read EX03<section><item>; whose value is exactly ndigits digits. */
static int ftx1_read_power_menu(RIG *rig, int section, int item, int ndigits,
                                int *value)
{
    struct newcat_priv_data *priv = STATE(rig)->priv;
    const char *data = priv->ret_data;
    int ret;

    SNPRINTF(priv->cmd_str, sizeof(priv->cmd_str), "EX03%02d%02d;", section,
             item);
    ret = newcat_get_cmd(rig);

    if (ret != RIG_OK)
    {
        return ret;
    }

    if (strlen(data) != (size_t)(8 + ndigits + 1)
            || strncmp(data, priv->cmd_str, 8) != 0 || data[8 + ndigits] != ';')
    {
        rig_debug(RIG_DEBUG_ERR, "%s: malformed reply '%s'\n", __func__, data);
        return -RIG_EPROTO;
    }

    *value = 0;

    for (int i = 0; i < ndigits; i++)
    {
        if (!ftx1_is_digit(data[8 + i]))
        {
            rig_debug(RIG_DEBUG_ERR, "%s: malformed reply '%s'\n", __func__,
                      data);
            return -RIG_EPROTO;
        }

        *value = *value * 10 + (data[8 + i] - '0');
    }

    return RIG_OK;
}

/* Read the transmitting VFO's frequency and whether it is in AM or AM-N. */
static int ftx1_read_tx_state(RIG *rig, freq_t *freq, int *is_am)
{
    struct newcat_priv_data *priv = STATE(rig)->priv;
    const char *data = priv->ret_data;
    int side;
    int ret;

    SNPRINTF(priv->cmd_str, sizeof(priv->cmd_str), "FT;");
    ret = newcat_get_cmd(rig);

    if (ret != RIG_OK)
    {
        return ret;
    }

    if (strcmp(data, "FT0;") != 0 && strcmp(data, "FT1;") != 0)
    {
        rig_debug(RIG_DEBUG_ERR, "%s: malformed reply '%s'\n", __func__, data);
        return -RIG_EPROTO;
    }

    side = data[2] - '0';
    SNPRINTF(priv->cmd_str, sizeof(priv->cmd_str), side ? "FB;" : "FA;");
    ret = newcat_get_cmd(rig);

    if (ret != RIG_OK)
    {
        return ret;
    }

    if (strlen(data) != 12 || strncmp(data, priv->cmd_str, 2) != 0
            || data[11] != ';')
    {
        rig_debug(RIG_DEBUG_ERR, "%s: malformed reply '%s'\n", __func__, data);
        return -RIG_EPROTO;
    }

    *freq = 0;

    for (int i = 2; i < 11; i++)
    {
        if (!ftx1_is_digit(data[i]))
        {
            rig_debug(RIG_DEBUG_ERR, "%s: malformed reply '%s'\n", __func__,
                      data);
            return -RIG_EPROTO;
        }

        *freq = *freq * 10 + (data[i] - '0');
    }

    SNPRINTF(priv->cmd_str, sizeof(priv->cmd_str), "MD%d;", side);
    ret = newcat_get_cmd(rig);

    if (ret != RIG_OK)
    {
        return ret;
    }

    if (strlen(data) != 5 || strncmp(data, priv->cmd_str, 3) != 0
            || data[4] != ';')
    {
        rig_debug(RIG_DEBUG_ERR, "%s: malformed reply '%s'\n", __func__, data);
        return -RIG_EPROTO;
    }

    /* 5 = AM, D = AM-N */
    *is_am = data[3] == '5' || data[3] == 'D';
    return RIG_OK;
}

#define FTX1_BAND_HF   0
#define FTX1_BAND_50   1
#define FTX1_BAND_70   2
#define FTX1_BAND_144  3
#define FTX1_BAND_430  4

/* The band whose MAX POWER menu covers freq, or -1. */
static int ftx1_power_band(freq_t freq)
{
    if (freq >= kHz(1800) && freq < MHz(30)) { return FTX1_BAND_HF; }

    if (freq >= MHz(50) && freq < MHz(54)) { return FTX1_BAND_50; }

    if (freq >= MHz(69.9) && freq < MHz(70.5)) { return FTX1_BAND_70; }

    if (freq >= MHz(144) && freq < MHz(148)) { return FTX1_BAND_144; }

    if (freq >= MHz(420) && freq < MHz(450)) { return FTX1_BAND_430; }

    return -1;
}

/*
 * A PC readback came back below the setting. The FTX-1 limits a setting to
 * the MAX POWER menu for the transmitting VFO's band (EX0305xx on the Field
 * head, in tenths of a watt; EX0307xx with the SPA-1, in watts), or in AM
 * and AM-N to the AM MAX POWER menu for that band instead; to 5 W with QRP
 * MODE on; and on battery to the battery MAX POWER menu as well. Read
 * those, and return RIG_OK only if the readback is that limit, -RIG_ERJCTED
 * if it isn't, or the error of a failed read.
 *
 * Hamlib can't tell battery from external DC, and the supply can change at
 * any time. A readback at the battery limit is checked by setting one step
 * above it: on battery the radio holds the battery limit, and on external DC
 * it takes the step, which shows the first setting was lost, so that is sent
 * again. The step never exceeds the setting asked for.
 */
static int ftx1_check_power_limit(RIG *rig, const char *cmd, int p1,
                                  int tenths, int reply_tenths)
{
    static const int field_band_item[] = { 3, 4, 5, 6, 7 };
    static const int spa1_band_item[] = { 5, 6, 7, 8, 9 };
    char probe[16];
    freq_t freq;
    int is_am;
    int band;
    int limit;
    int battery;
    int value;
    int ret = ftx1_read_tx_state(rig, &freq, &is_am);

    if (ret != RIG_OK)
    {
        return ret;
    }

    band = ftx1_power_band(freq);

    /* AM on 70 MHz follows neither AM menu */
    if (band < 0 || (is_am && band == FTX1_BAND_70))
    {
        rig_debug(RIG_DEBUG_ERR, "%s: %s read back as %d.%d W, no known limit "
                  "at %.0f Hz%s\n", __func__, cmd, reply_tenths / 10,
                  reply_tenths % 10, freq, is_am ? " in AM" : "");
        return -RIG_ERJCTED;
    }

    if (p1 == 1)
    {
        ret = ftx1_read_power_menu(rig, 5,
                                   is_am ? (band <= FTX1_BAND_50 ? 8 : 9)
                                   : field_band_item[band], 3, &limit);
    }
    else
    {
        ret = ftx1_read_power_menu(rig, 7,
                                   is_am ? (band <= FTX1_BAND_50 ? 10 : 11)
                                   : spa1_band_item[band], 3, &limit);

        if (ret == RIG_OK)
        {
            limit *= 10;
        }
    }

    /* QRP MODE limits either head to 5 W */
    if (ret == RIG_OK)
    {
        ret = ftx1_read_power_menu(rig, 5, 2, 1, &value);
    }

    if (ret == RIG_OK && value == 1 && limit > 50)
    {
        limit = 50;
    }

    if (ret != RIG_OK)
    {
        return ret;
    }

    rig_debug(RIG_DEBUG_VERBOSE, "%s: limit %d.%d W at %.0f Hz%s\n", __func__,
              limit / 10, limit % 10, freq, is_am ? " in AM" : "");

    if (reply_tenths == limit)
    {
        return RIG_OK;
    }

    if (p1 != 1)
    {
        rig_debug(RIG_DEBUG_ERR, "%s: %s read back as %d W\n", __func__, cmd,
                  reply_tenths / 10);
        return -RIG_ERJCTED;
    }

    ret = ftx1_read_power_menu(rig, 5, 1, 3, &battery);

    if (ret != RIG_OK)
    {
        return ret;
    }

    if (battery >= limit || reply_tenths != battery)
    {
        rig_debug(RIG_DEBUG_ERR, "%s: %s read back as %d.%d W\n", __func__, cmd,
                  reply_tenths / 10, reply_tenths % 10);
        return -RIG_ERJCTED;
    }

    ftx1_format_power(probe, sizeof(probe), p1, battery + 1);
    ret = ftx1_power_exchange_retry(rig, probe, p1, &value);

    if (ret != RIG_OK)
    {
        return ret;
    }

    if (value == battery)
    {
        rig_debug(RIG_DEBUG_VERBOSE, "%s: battery limit %d.%d W\n", __func__,
                  battery / 10, battery % 10);
        return RIG_OK;
    }

    rig_debug(RIG_DEBUG_WARN, "%s: %s took %s, sending %s again\n", __func__,
              cmd, probe, cmd);
    ret = ftx1_power_exchange_retry(rig, cmd, p1, &value);

    if (ret == RIG_OK && value != tenths && value != limit)
    {
        rig_debug(RIG_DEBUG_ERR, "%s: %s read back as %d.%d W\n", __func__, cmd,
                  value / 10, value % 10);
        ret = -RIG_ERJCTED;
    }

    return ret;
}

/*
 * Set the power with the PC command in cmd and check the radio holds it, or
 * holds the limit its MAX POWER menus set.
 */
static int ftx1_send_power(RIG *rig, const char *cmd, int p1, int tenths)
{
    int reply_tenths;
    int ret = ftx1_power_exchange_retry(rig, cmd, p1, &reply_tenths);

    if (ret != RIG_OK || reply_tenths == tenths)
    {
        return ret;
    }

    if (reply_tenths < tenths)
    {
        ret = ftx1_check_power_limit(rig, cmd, p1, tenths, reply_tenths);

        if (ret == RIG_OK)
        {
            rig_debug(RIG_DEBUG_VERBOSE,
                      "%s: %s limited by the radio to %d.%d W\n", __func__, cmd,
                      reply_tenths / 10, reply_tenths % 10);
        }

        return ret;
    }

    rig_debug(RIG_DEBUG_ERR, "%s: %s read back as %d.%d W\n", __func__, cmd,
              reply_tenths / 10, reply_tenths % 10);
    return -RIG_ERJCTED;
}

/*
 * ftx1_set_power - Set Power Control
 *
 * CAT command: PC P1 P2...;
 *   P1 = 1 for field head (0.5-6W on battery, 0.5-10W on 12V)
 *   P1 = 2 for SPA-1 (5-100W)
 *
 * PC1 (field head) format:
 *   - Fractional watts: PC10.5; PC11.1; PC11.5; etc. (decimal, NOT zero-padded)
 *   - Whole watts: PC1001; PC1002; ... PC1010; (3-digit zero-padded)
 *
 * PC2 (SPA-1) format:
 *   - Always whole watts: PC2005; PC2010; ... PC2100; (3-digit zero-padded)
 *   - Never uses decimal format
 *
 * Uses pre-detected head type from ftx1_open() for efficiency and safety.
 * Falls back to PC query if detection hasn't been done yet.
 */
int ftx1_set_power(RIG *rig, float val)
{
    char cmd[16];
    int head_type;
    int watts_int;

    rig_debug(RIG_DEBUG_VERBOSE, "%s: val=%f\n", __func__, val);

    if (!isfinite(val))
    {
        return -RIG_EINVAL;
    }

    /*
     * Use pre-detected head type from ftx1_open() for better performance
     * and to ensure consistency with SPA-1 guardrails.
     */
    head_type = ftx1_get_head_type(rig);

    if (head_type == FTX1_HEAD_UNKNOWN)
    {
        /* without the head the setting's format and scale aren't known */
        int ret = ftx1_read_power(rig, &head_type, NULL);

        if (ret != RIG_OK)
        {
            return ret;
        }

        /* Small delay after query */
        hl_usleep(50 * 1000);
    }

    rig_debug(RIG_DEBUG_VERBOSE, "%s: using head_type=%d\n", __func__, head_type);

    if (head_type == FTX1_HEAD_SPA1)
    {
        /* Optima/SPA-1: 5-100W, always 3-digit zero-padded whole watts */
        watts_int = (int)lroundf(ftx1_normalized_to_watts(val, FTX1_HEAD_SPA1));
        if (watts_int < FTX1_POWER_MIN_SPA1) watts_int = FTX1_POWER_MIN_SPA1;
        ftx1_format_power(cmd, sizeof(cmd), 2, watts_int * 10);
        return ftx1_send_power(rig, cmd, 2, watts_int * 10);
    }
    else
    {
        /* Field head: 0.1 W steps; round first so 2.9999 W is sent as 3 W */
        int tenths = (int)lroundf(ftx1_normalized_to_watts(val, head_type) * 10.0f);
        if (tenths < (int)(FTX1_POWER_MIN_FIELD * 10.0f)) tenths = (int)(FTX1_POWER_MIN_FIELD * 10.0f);

        ftx1_format_power(cmd, sizeof(cmd), 1, tenths);
        return ftx1_send_power(rig, cmd, 1, tenths);
    }
}

/*
 * ftx1_get_power - Get Power Control
 *
 * Response formats:
 *   PC1 (field head):
 *     - Battery (0.5-6W): PC10.5; PC1001; ... PC1006;
 *     - 12V (0.5-10W): PC10.5; PC1001; ... PC1010;
 *     - Fractional: decimal format (PC10.5, PC11.5, etc.)
 *     - Whole watts: 3-digit zero-padded (PC1001, PC1006, PC1010)
 *   PC2 (SPA-1, 5-100W):
 *     - Always whole watts: PC2005; PC2010; ... PC2100; (3-digit zero-padded)
 *
 * Returns power as 0.0-1.0 normalized value based on detected head type.
 */
int ftx1_get_power(RIG *rig, float *val)
{
    int detected_head = ftx1_get_head_type(rig);
    int head_type;
    float watts;
    int ret = ftx1_read_power(rig, &head_type, &watts);

    if (ret != RIG_OK)
    {
        return ret;
    }

    /* the conversions use the detected head; don't mix two heads' scales */
    if (detected_head != FTX1_HEAD_UNKNOWN && head_type != detected_head)
    {
        rig_debug(RIG_DEBUG_ERR,
                  "%s: PC reply is from another head (%d, not %d)\n", __func__,
                  head_type, detected_head);
        return -RIG_EPROTO;
    }

    *val = ftx1_watts_to_normalized(watts, head_type);
    return RIG_OK;
}

int ftx1_get_rfpower_meter(RIG *rig, bool in_watts, float *val)
{
    int head_type = ftx1_has_spa1(rig) ? FTX1_HEAD_SPA1 : ftx1_get_head_type(rig);
    int raw;
    int ret;
    float watts;

    if (head_type == FTX1_HEAD_UNKNOWN)
    {
        ret = ftx1_read_power(rig, &head_type, NULL);

        if (ret != RIG_OK)
        {
            return ret;
        }
    }

    ret = ftx1_get_meter(rig, 5, &raw);

    if (ret != RIG_OK)
    {
        return ret;
    }

    watts = rig_raw2val_float(raw, &rig->caps->rfpower_meter_cal);

    if (head_type != FTX1_HEAD_SPA1)
    {
        watts /= 10;
    }

    *val = in_watts ? watts : ftx1_watts_to_normalized(watts, head_type);
    return RIG_OK;
}

/* Set VOX Gain (VG P1P2P3;) */
int ftx1_set_vox_gain(RIG *rig, float val)
{
    struct newcat_priv_data *priv = STATE(rig)->priv;
    int level = (int)(val * 100);

    rig_debug(RIG_DEBUG_VERBOSE, "%s: val=%f\n", __func__, val);

    if (level < 0) level = 0;
    if (level > 100) level = 100;

    SNPRINTF(priv->cmd_str, sizeof(priv->cmd_str), "VG%03d;", level);
    return newcat_set_cmd(rig);
}

/* Get VOX Gain */
int ftx1_get_vox_gain(RIG *rig, float *val)
{
    struct newcat_priv_data *priv = STATE(rig)->priv;
    int ret;
    int level;

    rig_debug(RIG_DEBUG_VERBOSE, "%s\n", __func__);

    SNPRINTF(priv->cmd_str, sizeof(priv->cmd_str), "VG;");

    ret = newcat_get_cmd(rig);
    if (ret != RIG_OK) return ret;

    if (sscanf(priv->ret_data + 2, "%3d", &level) != 1)
    {
        rig_debug(RIG_DEBUG_ERR, "%s: failed to parse '%s'\n", __func__,
                  priv->ret_data);
        return -RIG_EPROTO;
    }

    *val = (float)level / 100.0f;
    return RIG_OK;
}

/*
 * VD code to milliseconds lookup table (FTX-1 CAT manual / Java Audio.java:204-209)
 *
 * Codes 00-05 are non-linear: 30, 50, 100, 150, 200, 250 ms
 * Codes 06-33 are linear: (code - 6) * 100 + 300 ms
 */
static const int ftx1_vd_code_to_ms[] = {
    30, 50, 100, 150, 200, 250,                          /* 00-05 */
    300, 400, 500, 600, 700, 800, 900, 1000,              /* 06-13 */
    1100, 1200, 1300, 1400, 1500, 1600, 1700, 1800,       /* 14-21 */
    1900, 2000, 2100, 2200, 2300, 2400, 2500, 2600,       /* 22-29 */
    2700, 2800, 2900, 3000                                 /* 30-33 */
};
#define FTX1_VD_CODE_COUNT (sizeof(ftx1_vd_code_to_ms) / sizeof(ftx1_vd_code_to_ms[0]))

/*
 * ftx1_ms_to_vd_code - Find the closest VD code for a given millisecond value
 */
static int ftx1_ms_to_vd_code(int ms)
{
    int best = 0;
    int best_diff = abs(ms - ftx1_vd_code_to_ms[0]);

    for (int i = 1; i < (int)FTX1_VD_CODE_COUNT; i++)
    {
        int diff = abs(ms - ftx1_vd_code_to_ms[i]);

        if (diff < best_diff)
        {
            best = i;
            best_diff = diff;
        }
    }

    return best;
}

/*
 * ftx1_set_vox_delay - Set VOX Delay
 * CAT command: VD P1P2; (2 digits, 00-33)
 *
 * Hamlib VOXDELAY is in tenths of seconds. Convert to ms, find closest VD code.
 */
int ftx1_set_vox_delay(RIG *rig, int tenths)
{
    struct newcat_priv_data *priv = STATE(rig)->priv;
    int ms = tenths * 100;
    int code;

    rig_debug(RIG_DEBUG_VERBOSE, "%s: tenths=%d ms=%d\n", __func__, tenths, ms);

    code = ftx1_ms_to_vd_code(ms);

    SNPRINTF(priv->cmd_str, sizeof(priv->cmd_str), "VD%02d;", code);
    return newcat_set_cmd(rig);
}

/* Get VOX Delay — returns tenths of seconds */
int ftx1_get_vox_delay(RIG *rig, int *tenths)
{
    struct newcat_priv_data *priv = STATE(rig)->priv;
    int ret;
    int code;

    rig_debug(RIG_DEBUG_VERBOSE, "%s\n", __func__);

    SNPRINTF(priv->cmd_str, sizeof(priv->cmd_str), "VD;");

    ret = newcat_get_cmd(rig);
    if (ret != RIG_OK) return ret;

    if (sscanf(priv->ret_data + 2, "%2d", &code) != 1)
    {
        rig_debug(RIG_DEBUG_ERR, "%s: failed to parse '%s'\n", __func__,
                  priv->ret_data);
        return -RIG_EPROTO;
    }

    if (code < 0 || code >= (int)FTX1_VD_CODE_COUNT)
    {
        rig_debug(RIG_DEBUG_ERR, "%s: VD code %d out of range\n", __func__, code);
        return -RIG_EPROTO;
    }

    /* Convert ms to tenths of seconds (integer division rounds down) */
    *tenths = ftx1_vd_code_to_ms[code] / 100;
    return RIG_OK;
}

/*
 * ftx1_set_monitor_level - Set Monitor Level (ML 1 P2P3P4;)
 * The FTX-1's ML selector 1 controls the global monitor level; it is not a
 * VFO selector.
 */
int ftx1_set_monitor_level(RIG *rig, vfo_t vfo, float val)
{
    struct newcat_priv_data *priv = STATE(rig)->priv;
    int level = (int)(val * 100);

    (void)vfo;

    rig_debug(RIG_DEBUG_VERBOSE, "%s: val=%f\n", __func__, val);

    if (level < 0) level = 0;
    if (level > 100) level = 100;

    SNPRINTF(priv->cmd_str, sizeof(priv->cmd_str), "ML1%03d;", level);
    return newcat_set_cmd(rig);
}

/*
 * ftx1_get_monitor_level - Get Monitor Level
 * Response: ML P1 P2P3P4; (P1=1, P2-P4=level)
 */
int ftx1_get_monitor_level(RIG *rig, vfo_t vfo, float *val)
{
    struct newcat_priv_data *priv = STATE(rig)->priv;
    int ret;
    int level;

    (void)vfo;

    rig_debug(RIG_DEBUG_VERBOSE, "%s\n", __func__);

    SNPRINTF(priv->cmd_str, sizeof(priv->cmd_str), "ML1;");

    ret = newcat_get_cmd(rig);
    if (ret != RIG_OK) return ret;

    if (ftx1_parse_monitor_response(priv->ret_data, 1, &level) != RIG_OK)
    {
        rig_debug(RIG_DEBUG_ERR, "%s: failed to parse '%s'\n", __func__,
                  priv->ret_data);
        return -RIG_EPROTO;
    }

    *val = (float)level / 100.0f;
    return RIG_OK;
}

/*
 * ftx1_set_agc - Set AGC Time Constant
 * CAT command: GT P1 P2; (P1=VFO 0/1, P2=mode 0-4)
 *
 * FTX-1 AGC values (P2):
 *   0 = OFF
 *   1 = FAST
 *   2 = MID
 *   3 = SLOW
 *   4 = AUTO
 */
int ftx1_set_agc(RIG *rig, vfo_t vfo, int val)
{
    struct newcat_priv_data *priv = STATE(rig)->priv;
    int p1 = ftx1_vfo_to_p1(rig, vfo);

    rig_debug(RIG_DEBUG_VERBOSE, "%s: vfo=%s p1=%d val=%d\n", __func__,
              rig_strvfo(vfo), p1, val);

    /* val is AGC setting code (0-4 for FTX-1) */
    SNPRINTF(priv->cmd_str, sizeof(priv->cmd_str), "GT%d%d;", p1, val);
    return newcat_set_cmd(rig);
}

/* Get AGC */
int ftx1_get_agc(RIG *rig, vfo_t vfo, int *val)
{
    struct newcat_priv_data *priv = STATE(rig)->priv;
    int ret;
    int p1 = ftx1_vfo_to_p1(rig, vfo);
    int p1_resp, agc;

    rig_debug(RIG_DEBUG_VERBOSE, "%s: vfo=%s p1=%d\n", __func__,
              rig_strvfo(vfo), p1);

    SNPRINTF(priv->cmd_str, sizeof(priv->cmd_str), "GT%d;", p1);

    ret = newcat_get_cmd(rig);
    if (ret != RIG_OK) return ret;

    /* Response: GT0X where X is AGC mode (0-6, 4-6 are AUTO variants) */
    if (sscanf(priv->ret_data + 2, "%1d%1d", &p1_resp, &agc) != 2)
    {
        rig_debug(RIG_DEBUG_ERR, "%s: failed to parse '%s'\n", __func__,
                  priv->ret_data);
        return -RIG_EPROTO;
    }

    *val = agc;
    return RIG_OK;
}

/*
 * ftx1_set_amc_output - Set AMC Output Level (AO command)
 * CAT command: AO P1P2P3; (000-100)
 */
int ftx1_set_amc_output(RIG *rig, float val)
{
    struct newcat_priv_data *priv = STATE(rig)->priv;
    int level = (int)(val * 100);

    rig_debug(RIG_DEBUG_VERBOSE, "%s: val=%f\n", __func__, val);

    if (level < 0) level = 0;
    if (level > 100) level = 100;

    SNPRINTF(priv->cmd_str, sizeof(priv->cmd_str), "AO%03d;", level);
    return newcat_set_cmd(rig);
}

/* Get AMC Output Level */
int ftx1_get_amc_output(RIG *rig, float *val)
{
    struct newcat_priv_data *priv = STATE(rig)->priv;
    int ret;
    int level;

    rig_debug(RIG_DEBUG_VERBOSE, "%s\n", __func__);

    SNPRINTF(priv->cmd_str, sizeof(priv->cmd_str), "AO;");

    ret = newcat_get_cmd(rig);
    if (ret != RIG_OK) return ret;

    /* Response: AO P1P2P3; (3 digits 000-100) */
    if (sscanf(priv->ret_data + 2, "%3d", &level) != 1)
    {
        rig_debug(RIG_DEBUG_ERR, "%s: failed to parse '%s'\n", __func__,
                  priv->ret_data);
        return -RIG_EPROTO;
    }

    *val = (float)level / 100.0f;
    return RIG_OK;
}

/*
 * ftx1_set_width - Set Filter Width (SH command)
 * CAT command: SH P1 P2 P3P4; (P1=VFO, P2=0, P3P4=00-23)
 *
 * Width codes 00-23, Hz mapping is mode-dependent (see CAT manual Table 5):
 *   LSB/USB: 00=Default, 01=300..23=4000 Hz
 *   CW/DATA/RTTY/PSK: 00=Default, 01=50..21=4000 Hz
 *   AM-N: 02=6000 Hz (fixed), FM/DATA-FM: 03=16000 Hz (fixed)
 */
int ftx1_set_width(RIG *rig, vfo_t vfo, int width_code)
{
    struct newcat_priv_data *priv = STATE(rig)->priv;
    int p1 = ftx1_vfo_to_p1(rig, vfo);

    rig_debug(RIG_DEBUG_VERBOSE, "%s: vfo=%s width_code=%d\n", __func__,
              rig_strvfo(vfo), width_code);

    if (width_code < 0) width_code = 0;
    if (width_code > 23) width_code = 23;

    SNPRINTF(priv->cmd_str, sizeof(priv->cmd_str), "SH%d0%02d;", p1, width_code);
    return newcat_set_cmd(rig);
}

/* Get Filter Width */
int ftx1_get_width(RIG *rig, vfo_t vfo, int *width_code)
{
    struct newcat_priv_data *priv = STATE(rig)->priv;
    int ret;
    int p1 = ftx1_vfo_to_p1(rig, vfo);
    int p1_resp, p2, width;

    rig_debug(RIG_DEBUG_VERBOSE, "%s: vfo=%s\n", __func__, rig_strvfo(vfo));

    SNPRINTF(priv->cmd_str, sizeof(priv->cmd_str), "SH%d;", p1);

    ret = newcat_get_cmd(rig);
    if (ret != RIG_OK) return ret;

    /* Response: SH P1 P2 P3P4; (P1=VFO, P2=0, P3P4=width code) */
    if (sscanf(priv->ret_data + 2, "%1d%1d%2d", &p1_resp, &p2, &width) != 3)
    {
        rig_debug(RIG_DEBUG_ERR, "%s: failed to parse '%s'\n", __func__,
                  priv->ret_data);
        return -RIG_EPROTO;
    }

    *width_code = width;
    return RIG_OK;
}

/*
 * FTX-1 MS (Meter Switch) code mapping (CAT manual p.20):
 *   0 = PO    1 = COMP   2 = ALC   3 = VDD   4 = ID   5 = SWR
 *
 * Note: differs from other Yaesu radios (FT-891/991 use 0=COMP,1=ALC,2=PO,
 * 3=SWR,4=IC,5=VDD). The FTX-1 has its own unique ordering.
 */
static int ftx1_meter_to_cat(int hamlib_meter)
{
    switch (hamlib_meter)
    {
    case RIG_METER_PO:   return 0;
    case RIG_METER_COMP: return 1;
    case RIG_METER_ALC:  return 2;
    case RIG_METER_VDD:  return 3;
    case RIG_METER_IC:   return 4;
    case RIG_METER_SWR:  return 5;
    default:             return 0;  /* default to PO */
    }
}

static int ftx1_cat_to_meter(int cat_code)
{
    switch (cat_code)
    {
    case 0: return RIG_METER_PO;
    case 1: return RIG_METER_COMP;
    case 2: return RIG_METER_ALC;
    case 3: return RIG_METER_VDD;
    case 4: return RIG_METER_IC;
    case 5: return RIG_METER_SWR;
    default: return RIG_METER_NONE;
    }
}

/*
 * ftx1_set_meter_switch - Set Meter Switch (MS command)
 * CAT command: MS P1 P2; (P1=MAIN meter, P2=SUB meter)
 *
 * Takes a RIG_METER_* value, converts to FTX-1 CAT code, and sets the
 * meter for the specified VFO while preserving the other VFO's setting.
 */
int ftx1_set_meter_switch(RIG *rig, vfo_t vfo, int meter_type)
{
    struct newcat_priv_data *priv = STATE(rig)->priv;
    int ret;
    int main_meter, sub_meter;
    int cat_code;

    rig_debug(RIG_DEBUG_VERBOSE, "%s: vfo=%s meter_type=%d\n", __func__,
              rig_strvfo(vfo), meter_type);

    cat_code = ftx1_meter_to_cat(meter_type);

    /* Read current settings to preserve the other VFO's meter */
    SNPRINTF(priv->cmd_str, sizeof(priv->cmd_str), "MS;");
    ret = newcat_get_cmd(rig);
    if (ret != RIG_OK)
    {
        /* If read fails, set both to the same value */
        main_meter = cat_code;
        sub_meter = cat_code;
    }
    else
    {
        if (sscanf(priv->ret_data + 2, "%1d%1d", &main_meter, &sub_meter) != 2)
        {
            main_meter = cat_code;
            sub_meter = cat_code;
        }
    }

    /* Update the appropriate meter based on VFO (with currVFO resolution) */
    if (ftx1_vfo_to_p1(rig, vfo) == 1)
    {
        sub_meter = cat_code;
    }
    else
    {
        main_meter = cat_code;
    }

    SNPRINTF(priv->cmd_str, sizeof(priv->cmd_str), "MS%d%d;", main_meter,
             sub_meter);
    return newcat_set_cmd(rig);
}

/*
 * ftx1_get_meter_switch - Get Meter Switch
 * Response: MS P1 P2; (P1=MAIN meter, P2=SUB meter)
 *
 * Returns the RIG_METER_* value for the specified VFO.
 */
int ftx1_get_meter_switch(RIG *rig, vfo_t vfo, int *meter_type)
{
    struct newcat_priv_data *priv = STATE(rig)->priv;
    int ret;
    int p1, p2;
    int cat_code;

    rig_debug(RIG_DEBUG_VERBOSE, "%s: vfo=%s\n", __func__, rig_strvfo(vfo));

    SNPRINTF(priv->cmd_str, sizeof(priv->cmd_str), "MS;");

    ret = newcat_get_cmd(rig);
    if (ret != RIG_OK) return ret;

    if (sscanf(priv->ret_data + 2, "%1d%1d", &p1, &p2) != 2)
    {
        rig_debug(RIG_DEBUG_ERR, "%s: failed to parse '%s'\n", __func__,
                  priv->ret_data);
        return -RIG_EPROTO;
    }

    /* Select the CAT code for the requested VFO, then translate */
    cat_code = (ftx1_vfo_to_p1(rig, vfo) == 1) ? p2 : p1;
    *meter_type = ftx1_cat_to_meter(cat_code);

    return RIG_OK;
}

/*
 * =============================================================================
 * PB Command: Play Back (DVS Voice Message)
 * =============================================================================
 * CAT format: PB P1 P2;
 *   P1 = 0 (always 0 for FTX-1)
 *   P2 = Voice message channel:
 *        0 = Stop playback/recording
 *        1 = Voice message channel 1
 *        2 = Voice message channel 2
 *        3 = Voice message channel 3
 *        4 = Voice message channel 4
 *        5 = Voice message channel 5
 *
 * Read response: PB0n where n is current channel (0 if not playing)
 * Set command: PB0n;
 *
 * WARNING: Playing TX voice messages causes transmission!
 */

/* Voice message channel values */
#define FTX1_PB_STOP      0   /* Stop playback */
#define FTX1_PB_CHANNEL_1 1   /* Channel 1 */
#define FTX1_PB_CHANNEL_2 2   /* Channel 2 */
#define FTX1_PB_CHANNEL_3 3   /* Channel 3 */
#define FTX1_PB_CHANNEL_4 4   /* Channel 4 */
#define FTX1_PB_CHANNEL_5 5   /* Channel 5 */

/*
 * ftx1_play_voice_msg - Play or stop voice message
 *
 * channel: 0=stop, 1-5=play channel
 * WARNING: This may cause transmission when playing TX messages!
 */
int ftx1_play_voice_msg(RIG *rig, int channel)
{
    struct newcat_priv_data *priv = STATE(rig)->priv;

    rig_debug(RIG_DEBUG_VERBOSE, "%s: channel=%d\n", __func__, channel);

    if (channel < 0 || channel > 5)
    {
        rig_debug(RIG_DEBUG_ERR, "%s: invalid channel %d (must be 0-5)\n",
                  __func__, channel);
        return -RIG_EINVAL;
    }

    SNPRINTF(priv->cmd_str, sizeof(priv->cmd_str), "PB0%d;", channel);

    return newcat_set_cmd(rig);
}

/*
 * ftx1_get_voice_msg_status - Get current voice message playback status
 *
 * Returns: channel number (0 if not playing, 1-5 if playing)
 */
int ftx1_get_voice_msg_status(RIG *rig, int *channel)
{
    struct newcat_priv_data *priv = STATE(rig)->priv;
    int ret;
    int p1, p2;

    rig_debug(RIG_DEBUG_VERBOSE, "%s\n", __func__);

    SNPRINTF(priv->cmd_str, sizeof(priv->cmd_str), "PB0;");

    ret = newcat_get_cmd(rig);
    if (ret != RIG_OK)
    {
        return ret;
    }

    /* Response: PB0n where n is channel (0-5) */
    if (sscanf(priv->ret_data + 2, "%1d%1d", &p1, &p2) != 2)
    {
        rig_debug(RIG_DEBUG_ERR, "%s: failed to parse '%s'\n",
                  __func__, priv->ret_data);
        return -RIG_EPROTO;
    }

    *channel = p2;

    rig_debug(RIG_DEBUG_VERBOSE, "%s: channel=%d\n", __func__, *channel);

    return RIG_OK;
}

/*
 * ftx1_stop_voice_msg - Stop voice message playback
 */
int ftx1_stop_voice_msg(RIG *rig)
{
    return ftx1_play_voice_msg(rig, FTX1_PB_STOP);
}

int ftx1_power2mW(RIG *rig, unsigned int *mwpower, float power, freq_t freq,
                    rmode_t mode)
{
    /* one read of the head picks the scale; it may run outside the rig lock */
    int head_type = ftx1_get_head_type(rig);

    (void) freq;
    (void) mode;

    ENTERFUNC2;

    if (head_type == FTX1_HEAD_UNKNOWN)
    {
        RETURNFUNC2(-RIG_ENAVAIL);
    }

    *mwpower = (unsigned int)(ftx1_normalized_to_watts(power, head_type) * 1000.0 + 0.5);

    RETURNFUNC2(RIG_OK);
}


int ftx1_mW2power(RIG *rig, float *power, unsigned int mwpower, freq_t freq,
                    rmode_t mode)
{
    /* one read of the head picks the scale; it may run outside the rig lock */
    int head_type = ftx1_get_head_type(rig);

    (void) freq;
    (void) mode;

    ENTERFUNC2;

    if (head_type == FTX1_HEAD_UNKNOWN)
    {
        RETURNFUNC2(-RIG_ENAVAIL);
    }

    *power = ftx1_watts_to_normalized(mwpower / 1000.0, head_type);

    RETURNFUNC2(RIG_OK);
}
