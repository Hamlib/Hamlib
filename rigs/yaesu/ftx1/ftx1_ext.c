/*
 * Hamlib Yaesu backend - FTX-1 Extended Menu and Setup Group
 * Copyright (c) 2025 by Terrell Deppe (KJ5HST)
 *
 * This file implements CAT commands for extended menu access.
 *
 * CAT Commands in this file:
 *   EX P1 P2...;     - Extended Menu Read/Write
 *   MN P1P2P3;       - Menu Number Select (for menu navigation)
 *   QI;              - QMB Store [ACCEPTED but NON-FUNCTIONAL in firmware]
 *
 * Extended Menu Numbers (FTX-1 CAT spec page 10-13):
 *   Format: EX P1 P2 P3 P4; where P1=group, P2=section, P3=item, P4=value
 *
 * Antenna tuner menu (hardware-verified against the rad-con model):
 *   EX030104 GENERAL TUNER SELECT: 0=Option, 1=ATAS (neither needs SPA-1)
 *   EX030701/EX030702 per-antenna type (ANT1/ANT2): 0=INT,1=INT(FAST),2=EXT,3=ATAS
 *            - INT and INT(FAST) require the SPA-1 amplifier
 *   EX030704 HF ANT SELECT: 0=ANT1, 1=ANT2
 *
 * MAX POWER menus:
 *   EX030501, EX030503-09 TX GENERAL (Field head), in tenths of a watt:
 *            - BAT and 70M: 5-60, HF/50M/144M/430M: 5-100, AM: 5-25
 *   EX030705-11 OPTION (SPA-1 only), in watts:
 *            - HF/50M: 5-100, 70M/144M/430M: 5-50, AM: 5-25, AM V/U: 5-13
 *
 * NOTE: Extended menu structure is radio-specific and may vary by firmware.
 *       Refer to CAT manual for exact menu numbers and parameter ranges.
 */

#include <errno.h>
#include <limits.h>
#include <stdlib.h>
#include <string.h>
#include <hamlib/rig.h>
#include "iofunc.h"
#include "misc.h"
#include "yaesu.h"
#include "newcat.h"
#include "ftx1.h"

static const char ftx1_ex_term = ';';

#define FTX1_EX_FRAMES 256      /* replies read before giving up on the last */
#define FTX1_EX_UNREAD 1        /* the setting wasn't refused; its read was */

/*
 * Send an EX setting and check that the radio took it. The exchange is
 * "AI; <setting> EX<address>; ID;", each command in its own write: the port's
 * post-write delay after each one is the gap the radio needs between commands
 * (at 115200 it loses a command sent straight after another). The replies
 * come back in order:
 *   - everything before the AI reply was left from earlier commands and is
 *     skipped, since nothing of this exchange can come before it;
 *   - ?; if the radio refuses the setting;
 *   - the reply to the read: EX<address><value>;, or ?; if the radio won't
 *     read the item;
 *   - ID0840; ends the exchange.
 * The setting took if the radio now holds the value sent: it rounds some
 * values without any reply (an AGC delay down to its 20 ms step), and answers
 * ?; to some values it already holds (FM DIAL STEP 4-6). With auto
 * information on (AI1;) the radio also sends unrequested frames, which are
 * skipped. Without readback the read is left out, and a ?; means the setting
 * was refused.
 *
 * Returns FTX1_EX_UNREAD for one ?; and no value: the radio refused the read
 * and not the setting, or refused the setting and the read's reply was lost.
 */
static int ftx1_ex_exchange(RIG *rig, const char *cmd, int readback)
{
    struct newcat_priv_data *priv = STATE(rig)->priv;
    hamlib_port_t *rp = RIGPORT(rig);
    char reply[NEWCAT_DATA_LEN];
    char query[16];
    const char *const cmds[] = { "AI;", cmd, query, "ID;" };
    char value[NEWCAT_DATA_LEN] = "";
    const char *sent = cmd + 8;
    size_t sent_len = strlen(sent) - 1;     /* without the ';' */
    int fenced = 0;
    int ai_on = 0;
    int refusals = 0;
    int unrequested = 0;
    int ret;

    /* "EXggssii" addresses the item; the value follows it */
    SNPRINTF(query, sizeof(query), "%.8s;", cmd);

    rig_flush(rp);

    /* until its last reply is read, this exchange's replies may come late */
    priv->ftx1_ex_unfinished = 1;

    for (size_t i = 0; i < sizeof(cmds) / sizeof(cmds[0]); i++)
    {
        if (cmds[i] == query && !readback)
        {
            continue;
        }

        rig_debug(RIG_DEBUG_TRACE, "cmd_str = %s\n", cmds[i]);
        ret = write_block(rp, (const unsigned char *) cmds[i], strlen(cmds[i]));

        if (ret != RIG_OK)
        {
            return ret;
        }
    }

    for (int frame = 0;; frame++)
    {
        int is_ai, is_id;
        int n;

        if (frame == FTX1_EX_FRAMES)
        {
            rig_debug(RIG_DEBUG_ERR, "%s: too many replies to %s\n", __func__,
                      cmd);
            rig_flush(rp);
            return -RIG_EPROTO;
        }

        n = read_string(rp, (unsigned char *) reply, sizeof(reply),
                        &ftx1_ex_term, 1, 0, 1);

        if (n <= 0)
        {
            ret = n < 0 ? n : -RIG_ETIMEOUT;
            rig_debug(RIG_DEBUG_ERR, "%s: no reply to %s: %s\n", __func__, cmd,
                      rigerror2(ret));
            rig_flush(rp);
            return ret;
        }

        is_ai = strcmp(reply, "AI0;") == 0 || strcmp(reply, "AI1;") == 0;
        is_id = strcmp(reply, "ID" FTX1_RADIO_ID ";") == 0;

        if (is_ai)
        {
            ai_on = reply[2] == '1';
        }

        if (!fenced)
        {
            if (is_ai)
            {
                fenced = 1;
            }
            else
            {
                rig_debug(RIG_DEBUG_WARN, "%s: skipping '%s'\n", __func__, reply);
            }

            continue;
        }

        if (is_id)
        {
            break;
        }

        if (strcmp(reply, "?;") == 0)
        {
            refusals++;
        }
        else if (readback && strncmp(reply, query, 8) == 0)
        {
            /* the reply to the read; with AI on, an echo of the change too */
            SNPRINTF(value, sizeof(value), "%s", reply + 8);
        }
        else
        {
            rig_debug(RIG_DEBUG_WARN, "%s: unrequested '%s'\n", __func__, reply);
            unrequested = 1;
        }
    }

    /* every reply to this exchange has been read */
    priv->ftx1_ex_unfinished = 0;

    if (unrequested && !ai_on)
    {
        rig_debug(RIG_DEBUG_ERR, "%s: unexpected replies to %s\n", __func__,
                  cmd);
        return -RIG_EPROTO;
    }

    if (!readback || value[0] == '\0')
    {
        /* no value to go on: a ?; for the setting, if any, came first */
        if (refusals > (readback ? 1 : 0))
        {
            rig_debug(RIG_DEBUG_ERR, "%s: %s rejected\n", __func__, cmd);
            return -RIG_ERJCTED;
        }

        if (readback && refusals == 0)
        {
            rig_debug(RIG_DEBUG_ERR, "%s: no %s reply after %s\n", __func__,
                      query, cmd);
            return -RIG_EPROTO;
        }

        return readback ? FTX1_EX_UNREAD : RIG_OK;
    }

    if (strlen(value) != sent_len + 1 || strncmp(value, sent, sent_len) != 0)
    {
        rig_debug(RIG_DEBUG_ERR, "%s: radio kept %.8s%s after %s\n", __func__,
                  query, value, cmd);
        return -RIG_ERJCTED;
    }

    if (refusals > 0)
    {
        rig_debug(RIG_DEBUG_WARN, "%s: %s refused, but the radio holds that "
                  "value\n", __func__, cmd);
    }

    return RIG_OK;
}

/*
 * Menu items read to mark a resync's own reply: any item the radio reads at
 * once will do. A different one each time, so that a resync can't stop at an
 * earlier one's late reply unless all of the last eight stopped early.
 */
static const char *const ftx1_ex_markers[] =
{
    "EX040102;", "EX040103;", "EX040104;", "EX040105;",
    "EX040106;", "EX040107;", "EX040108;", "EX040201;"
};

/*
 * Every checked EX setting (ftx1_ex_exchange()) and every PC setting
 * (ftx1_power_exchange() in ftx1_audio.c) opens with the same AI reply and
 * closes with the same ID reply, so after one that stopped before its last
 * reply, its replies could still come and pass for the next one's. Before
 * the next one, read a marker item and skip everything up to its reply: the
 * radio answers in order, so every late reply to an earlier command comes
 * before it. A marker reply is not an AI, ID or PC reply, so a late one can't
 * open or close an exchange or pass for a PC read-back.
 */
static int ftx1_ex_resync(RIG *rig)
{
    struct newcat_priv_data *priv = STATE(rig)->priv;
    hamlib_port_t *rp = RIGPORT(rig);
    const char *marker = ftx1_ex_markers[priv->ftx1_ex_resyncs++
                                         % (sizeof(ftx1_ex_markers)
                                            / sizeof(ftx1_ex_markers[0]))];
    char reply[NEWCAT_DATA_LEN];
    int ret;

    rig_debug(RIG_DEBUG_TRACE, "cmd_str = %s\n", marker);
    ret = write_block(rp, (const unsigned char *) marker, strlen(marker));

    if (ret != RIG_OK)
    {
        return ret;
    }

    for (int frame = 0; frame < FTX1_EX_FRAMES; frame++)
    {
        int n = read_string(rp, (unsigned char *) reply, sizeof(reply),
                            &ftx1_ex_term, 1, 0, 1);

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
 * If an EX or PC exchange stopped before its last reply, bring the replies
 * back in step before the next command: its late replies would otherwise pass
 * for the next exchange's, and a late EX read-back would answer a read of
 * another menu item.
 */
int ftx1_ex_settle(RIG *rig)
{
    struct newcat_priv_data *priv = STATE(rig)->priv;
    int ret;

    if (!priv->ftx1_ex_unfinished)
    {
        return RIG_OK;
    }

    ret = ftx1_ex_resync(rig);

    if (ret == RIG_OK)
    {
        priv->ftx1_ex_unfinished = 0;
    }

    return ret;
}

/* one exchange, after a resync if the last one stopped early */
static int ftx1_ex_attempt(RIG *rig, const char *cmd, int readback)
{
    int ret = ftx1_ex_settle(rig);

    return ret != RIG_OK ? ret : ftx1_ex_exchange(rig, cmd, readback);
}

/*
 * Send the EX setting in priv->cmd_str and check that the radio took it:
 * newcat_set_cmd() doesn't read anything after an EX setting, so a rejected
 * one was reported as done. With readback the item is read back as well. A
 * set of replies that doesn't fit is tried once more, and so is a read the
 * radio refused: a refused setting whose read reply was lost looks the same
 * once, but not twice.
 */
int ftx1_set_ex_checked(RIG *rig, int readback)
{
    struct newcat_priv_data *priv = STATE(rig)->priv;
    char cmd[sizeof(priv->cmd_str)];
    int first;
    int ret;

    SNPRINTF(cmd, sizeof(cmd), "%s", priv->cmd_str);

    if (strncmp(cmd, "EX", 2) != 0 || strlen(cmd) < 10)
    {
        return -RIG_EINVAL;
    }

    first = ftx1_ex_attempt(rig, cmd, readback);

    if (first != -RIG_EPROTO && first != FTX1_EX_UNREAD)
    {
        return first;
    }

    ret = ftx1_ex_attempt(rig, cmd, readback);

    if (ret == FTX1_EX_UNREAD)
    {
        if (first != FTX1_EX_UNREAD)
        {
            return -RIG_EPROTO;
        }

        rig_debug(RIG_DEBUG_WARN, "%s: the radio won't read back %.8s; it "
                  "didn't refuse %s\n", __func__, cmd, cmd);
        return RIG_OK;
    }

    return ret;
}

/*
 * FTX-1 Specific EX Command Functions
 *
 * The FTX-1 uses 6-digit EX command format: EX P1 P2 P3 P4;
 *   P1 = group (01-07)
 *   P2 = section (01-07)
 *   P3 = item (01-26)
 *   P4 = value (variable digits)
 */

int ftx1_parse_ex_menu_response(const char *response, int group, int section,
                                int item, int *value)
{
    char expected[9];
    char *endptr;
    long parsed_value;

    SNPRINTF(expected, sizeof(expected), "EX%02d%02d%02d",
             group, section, item);

    if (strncmp(response, expected, sizeof(expected) - 1) != 0)
    {
        return -RIG_EPROTO;
    }

    errno = 0;
    parsed_value = strtol(response + sizeof(expected) - 1, &endptr, 10);

    if (endptr == response + sizeof(expected) - 1 || errno == ERANGE
            || parsed_value < INT_MIN || parsed_value > INT_MAX
            || endptr[0] != ';' || endptr[1] != '\0')
    {
        return -RIG_EPROTO;
    }

    *value = (int)parsed_value;
    return RIG_OK;
}

/*
 * ftx1_get_ex_menu - Get FTX-1 extended menu parameter
 */
int ftx1_get_ex_menu(RIG *rig, int group, int section, int item, int *value)
{
    struct newcat_priv_data *priv = STATE(rig)->priv;
    int ret;

    rig_debug(RIG_DEBUG_VERBOSE, "%s: group=%d section=%d item=%d\n",
              __func__, group, section, item);

    ret = ftx1_ex_settle(rig);

    if (ret != RIG_OK)
    {
        return ret;
    }

    /* Query format: EX P1 P2 P3; */
    SNPRINTF(priv->cmd_str, sizeof(priv->cmd_str), "EX%02d%02d%02d;",
             group, section, item);

    ret = newcat_get_cmd(rig);
    if (ret != RIG_OK)
    {
        return ret;
    }

    /* Response: EX P1 P2 P3 P4; */
    if (ftx1_parse_ex_menu_response(priv->ret_data, group, section, item,
                                    value) != RIG_OK)
    {
        rig_debug(RIG_DEBUG_ERR, "%s: invalid EX response '%s'\n",
                  __func__, priv->ret_data);
        return -RIG_EPROTO;
    }

    rig_debug(RIG_DEBUG_VERBOSE, "%s: value=%d\n", __func__, *value);
    return RIG_OK;
}

/*
 * ftx1_get_effective_tuner_type - tuner type of the currently active HF antenna
 *
 * Reads the active antenna (EX030704: 0=ANT1, 1=ANT2), then the per-antenna
 * tuner type (EX030701 for ANT1, EX030702 for ANT2).
 * Returns 0=INT, 1=INT(FAST), 2=EXT, 3=ATAS.
 *
 * Mirrors the hardware-verified rad-con Power.getTuner(): the effective tuner
 * is the per-antenna type of the active antenna, independent of the general
 * TUNER SELECT (EX030104).
 *
 * On a Field head without SPA-1, the general tuner select (EX030104) is used
 * as the effective tuner type. If the head type couldn't be detected, the
 * per-antenna type is used as before.
 */
int ftx1_get_effective_tuner_type(RIG *rig, int *type)
{
    int ret, ant, item;
    int head_type = ftx1_get_head_type(rig);

    if (head_type == FTX1_HEAD_FIELD && !ftx1_has_spa1(rig)) {
        int tuner_select;
        ret = ftx1_get_ex_menu(rig, 3, 1, 4, &tuner_select);
        if (ret != RIG_OK)
        {
            return ret;
        }
        if (tuner_select == 0)
        {
            *type = FTX1_TUNER_TYPE_EXT;
        }
        else if (tuner_select == 1)
        {
            *type = FTX1_TUNER_TYPE_ATAS;
        }
        else
        {
            return -RIG_EPROTO;
        }
        return RIG_OK;
    }

    /* Active HF antenna: EX030704 (0=ANT1, 1=ANT2) */
    ret = ftx1_get_ex_menu(rig, 3, 7, 4, &ant);
    if (ret != RIG_OK)
    {
        return ret;
    }

    /* ANT1 -> EX030701 (item 1), ANT2 -> EX030702 (item 2) */
    item = (ant == 1) ? 2 : 1;

    ret = ftx1_get_ex_menu(rig, 3, 7, item, type);
    if (ret != RIG_OK)
    {
        return ret;
    }

    rig_debug(RIG_DEBUG_VERBOSE, "%s: active ant=%d, tuner type=%d\n",
              __func__, ant, *type);

    return RIG_OK;
}

/* Set Menu Number (MN P1P2P3;) */
int ftx1_set_menu(RIG *rig, int menu_num)
{
    struct newcat_priv_data *priv = STATE(rig)->priv;

    rig_debug(RIG_DEBUG_VERBOSE, "%s: menu_num=%d\n", __func__, menu_num);

    SNPRINTF(priv->cmd_str, sizeof(priv->cmd_str), "MN%03d;", menu_num);
    return newcat_set_cmd(rig);
}

/* Get Menu Number */
int ftx1_get_menu(RIG *rig, int *menu_num)
{
    int ret, val;
    struct newcat_priv_data *priv = STATE(rig)->priv;

    rig_debug(RIG_DEBUG_VERBOSE, "%s\n", __func__);

    SNPRINTF(priv->cmd_str, sizeof(priv->cmd_str), "MN;");

    ret = newcat_get_cmd(rig);
    if (ret != RIG_OK) return ret;

    if (sscanf(priv->ret_data + 2, "%03d", &val) != 1) {
        rig_debug(RIG_DEBUG_ERR, "%s: failed to parse '%s'\n", __func__, priv->ret_data);
        return -RIG_EPROTO;
    }

    *menu_num = val;

    rig_debug(RIG_DEBUG_VERBOSE, "%s: menu_num=%d\n", __func__, *menu_num);

    return RIG_OK;
}

/*
 * QMB Store (QI;)
 * NOTE: This function was originally misnamed "quick_info" but QI; is actually
 * the QMB Store command per the CAT manual. However, QI is ACCEPTED but
 * NON-FUNCTIONAL in firmware v1.08+ - the command is parsed but has no effect.
 * Kept for compatibility in case future firmware fixes this.
 */
int ftx1_quick_info(RIG *rig, char *info, size_t info_len)
{
    struct newcat_priv_data *priv = STATE(rig)->priv;

    rig_debug(RIG_DEBUG_VERBOSE, "%s (NOTE: QI is non-functional in firmware)\n", __func__);

    /* QI; is QMB Store - a set-only command that returns empty, not data */
    SNPRINTF(priv->cmd_str, sizeof(priv->cmd_str), "QI;");

    /* Since QI is non-functional and returns empty, just return empty info */
    if (info && info_len > 0) {
        info[0] = '\0';
    }

    return RIG_OK;
}

/*
 * =============================================================================
 * SS Command: Spectrum Scope Settings
 * =============================================================================
 * CAT format: SS P1 P2 [value];
 *   P1 = 0 (fixed)
 *   P2 = parameter type (0-7)
 *
 * P2 Parameter Types:
 *   0 = SPEED    - Scope update speed
 *   1 = PEAK     - Peak hold
 *   2 = MARKER   - Marker display
 *   3 = COLOR    - Display color
 *   4 = LEVEL    - Reference level (returns format like -05.0)
 *   5 = SPAN     - Frequency span
 *   6 = MODE     - Scope mode
 *   7 = AF-FFT   - Audio FFT display
 *
 * Read: SS0X; returns SS0Xvalue; (value format varies by parameter)
 * Set: SS0Xvalue; (set-only for some parameters)
 *
 * Verified working 2025-12-09 via direct serial testing
 */

/* Spectrum scope parameter types */
#define FTX1_SS_SPEED   0
#define FTX1_SS_PEAK    1
#define FTX1_SS_MARKER  2
#define FTX1_SS_COLOR   3
#define FTX1_SS_LEVEL   4
#define FTX1_SS_SPAN    5
#define FTX1_SS_MODE    6
#define FTX1_SS_AFFFT   7

/*
 * ftx1_get_spectrum_scope - Get spectrum scope parameter
 *
 * Parameters:
 *   param - parameter type (0-7, use FTX1_SS_* constants)
 *   value - pointer to store value (format depends on param type)
 *
 * Returns: RIG_OK on success, negative on error
 */
int ftx1_get_spectrum_scope(RIG *rig, int param, char *value, size_t value_len)
{
    struct newcat_priv_data *priv = STATE(rig)->priv;
    int ret;

    rig_debug(RIG_DEBUG_VERBOSE, "%s: param=%d\n", __func__, param);

    if (param < 0 || param > 7)
    {
        rig_debug(RIG_DEBUG_ERR, "%s: invalid param %d (must be 0-7)\n",
                  __func__, param);
        return -RIG_EINVAL;
    }

    /* Query format: SS0X; where X is param type */
    SNPRINTF(priv->cmd_str, sizeof(priv->cmd_str), "SS0%d;", param);

    ret = newcat_get_cmd(rig);
    if (ret != RIG_OK)
    {
        return ret;
    }

    /*
     * Response format: SS0Xvalue;
     * Value starts at position 3 (after SS0X prefix)
     * Examples:
     *   SS00 -> SS0020000 (SPEED)
     *   SS01 -> SS0100000 (PEAK)
     *   SS04 -> SS04-05.0 (LEVEL, note signed decimal)
     */
    if (strlen(priv->ret_data) > 3)
    {
        const char *val_start = priv->ret_data + 3;
        size_t val_len = strlen(val_start);

        /* Remove trailing semicolon */
        if (val_len > 0 && val_start[val_len - 1] == ';')
        {
            val_len--;
        }

        if (val_len >= value_len)
        {
            val_len = value_len - 1;
        }

        strncpy(value, val_start, val_len);
        value[val_len] = '\0';

        rig_debug(RIG_DEBUG_VERBOSE, "%s: param=%d value='%s'\n",
                  __func__, param, value);
    }
    else
    {
        value[0] = '\0';
        rig_debug(RIG_DEBUG_ERR, "%s: response too short '%s'\n",
                  __func__, priv->ret_data);
        return -RIG_EPROTO;
    }

    return RIG_OK;
}

/*
 * ftx1_set_spectrum_scope - Set spectrum scope parameter
 *
 * Parameters:
 *   param - parameter type (0-7, use FTX1_SS_* constants)
 *   value - value to set (format depends on param type)
 *
 * Returns: RIG_OK on success, negative on error
 */
int ftx1_set_spectrum_scope(RIG *rig, int param, const char *value)
{
    struct newcat_priv_data *priv = STATE(rig)->priv;

    rig_debug(RIG_DEBUG_VERBOSE, "%s: param=%d value='%s'\n",
              __func__, param, value);

    if (param < 0 || param > 7)
    {
        rig_debug(RIG_DEBUG_ERR, "%s: invalid param %d (must be 0-7)\n",
                  __func__, param);
        return -RIG_EINVAL;
    }

    /* Set format: SS0Xvalue; where X is param type */
    SNPRINTF(priv->cmd_str, sizeof(priv->cmd_str), "SS0%d%s;", param, value);

    return newcat_set_cmd(rig);
}

/*
 * ftx1_get_scope_speed - Get spectrum scope update speed
 *
 * Returns speed value (typically 5-digit format like 20000)
 */
int ftx1_get_scope_speed(RIG *rig, int *speed)
{
    char value[16];
    int ret;

    ret = ftx1_get_spectrum_scope(rig, FTX1_SS_SPEED, value, sizeof(value));
    if (ret == RIG_OK)
    {
        *speed = atoi(value);
    }
    return ret;
}

/*
 * ftx1_get_scope_level - Get spectrum scope reference level
 *
 * Returns level value (can be negative, like -5.0 dB)
 */
int ftx1_get_scope_level(RIG *rig, float *level)
{
    char value[16];
    char *endptr;
    int ret;

    ret = ftx1_get_spectrum_scope(rig, FTX1_SS_LEVEL, value, sizeof(value));
    if (ret == RIG_OK)
    {
        *level = strtof(value, &endptr);
        if (endptr == value)
        {
            rig_debug(RIG_DEBUG_ERR, "%s: failed to parse level from '%s'\n",
                      __func__, value);
            return -RIG_EPROTO;
        }
    }
    return ret;
}

/*
 * ftx1_get_scope_span - Get spectrum scope frequency span
 *
 * Returns span value
 */
int ftx1_get_scope_span(RIG *rig, int *span)
{
    char value[16];
    int ret;

    ret = ftx1_get_spectrum_scope(rig, FTX1_SS_SPAN, value, sizeof(value));
    if (ret == RIG_OK)
    {
        *span = atoi(value);
    }
    return ret;
}

/*
 * =============================================================================
 * EO Command: Encoder Offset (Dial Step)
 * =============================================================================
 * CAT format: EO P1 P2 P3 P4 P5;
 *   P1 = VFO (0=MAIN, 1=SUB)
 *   P2 = Encoder (0=MAIN dial, 1=FUNC knob)
 *   P3 = Direction (+/-)
 *   P4 = Unit (0=Hz, 1=kHz, 2=MHz)
 *   P5 = Value (000-999)
 *
 * This is a SET-ONLY command (returns empty on success)
 * Used for programmatic frequency stepping without physical dial rotation
 *
 * Example: EO00+0100; = VFO MAIN, MAIN dial, +, Hz, 100 = step up 100 Hz
 *
 * Verified working 2025-12-09 via direct serial testing
 */

/* Encoder offset VFO selection */
#define FTX1_EO_VFO_MAIN    0
#define FTX1_EO_VFO_SUB     1

/* Encoder offset encoder selection */
#define FTX1_EO_ENC_MAIN    0   /* Main dial (frequency) */
#define FTX1_EO_ENC_FUNC    1   /* Function knob */

/* Encoder offset unit selection */
#define FTX1_EO_UNIT_HZ     0
#define FTX1_EO_UNIT_KHZ    1
#define FTX1_EO_UNIT_MHZ    2

/*
 * ftx1_set_encoder_offset - Send encoder offset command
 *
 * This simulates turning the dial by a specified amount.
 * Useful for programmatic frequency stepping.
 *
 * Parameters:
 *   vfo_select - 0=MAIN, 1=SUB
 *   encoder    - 0=MAIN dial, 1=FUNC knob
 *   direction  - +1 for up, -1 for down
 *   unit       - 0=Hz, 1=kHz, 2=MHz
 *   value      - step amount (0-999)
 *
 * Returns: RIG_OK on success, negative on error
 */
int ftx1_set_encoder_offset(RIG *rig, int vfo_select, int encoder,
                            int direction, int unit, int value)
{
    struct newcat_priv_data *priv = STATE(rig)->priv;
    char dir_char;

    rig_debug(RIG_DEBUG_VERBOSE,
              "%s: vfo=%d encoder=%d dir=%d unit=%d value=%d\n",
              __func__, vfo_select, encoder, direction, unit, value);

    /* Validate parameters */
    if (vfo_select < 0 || vfo_select > 1)
    {
        rig_debug(RIG_DEBUG_ERR, "%s: invalid vfo_select %d\n",
                  __func__, vfo_select);
        return -RIG_EINVAL;
    }

    if (encoder < 0 || encoder > 1)
    {
        rig_debug(RIG_DEBUG_ERR, "%s: invalid encoder %d\n",
                  __func__, encoder);
        return -RIG_EINVAL;
    }

    if (unit < 0 || unit > 2)
    {
        rig_debug(RIG_DEBUG_ERR, "%s: invalid unit %d\n", __func__, unit);
        return -RIG_EINVAL;
    }

    if (value < 0 || value > 999)
    {
        rig_debug(RIG_DEBUG_ERR, "%s: invalid value %d (must be 0-999)\n",
                  __func__, value);
        return -RIG_EINVAL;
    }

    dir_char = (direction >= 0) ? '+' : '-';

    /* Format: EO P1 P2 P3 P4 P5P5P5; */
    SNPRINTF(priv->cmd_str, sizeof(priv->cmd_str), "EO%d%d%c%d%03d;",
             vfo_select, encoder, dir_char, unit, value);

    return newcat_set_cmd(rig);
}

/*
 * ftx1_step_frequency - Step frequency up or down by specified amount
 *
 * Convenience wrapper for ftx1_set_encoder_offset() that steps the
 * main VFO dial by a specified Hz value.
 *
 * Parameters:
 *   vfo   - RIG_VFO_MAIN, RIG_VFO_A, etc. (or RIG_VFO_CURR for main)
 *   hz    - step amount in Hz (positive=up, negative=down)
 *
 * Note: Large steps are automatically converted to kHz or MHz units
 *       for efficiency. Maximum single step is 999 MHz.
 *
 * Returns: RIG_OK on success, negative on error
 */
int ftx1_step_frequency(RIG *rig, vfo_t vfo, int hz)
{
    int vfo_select;
    int direction;
    int unit;
    int value;

    rig_debug(RIG_DEBUG_VERBOSE, "%s: vfo=%s hz=%d\n",
              __func__, rig_strvfo(vfo), hz);

    /* Determine VFO (resolves currVFO properly) */
    vfo_select = ftx1_vfo_to_p1(rig, vfo);

    /* Handle direction */
    direction = (hz >= 0) ? 1 : -1;
    if (hz < 0) hz = -hz;

    /* Determine best unit for the step */
    if (hz >= 1000000 && (hz % 1000000) == 0)
    {
        unit = FTX1_EO_UNIT_MHZ;
        value = hz / 1000000;
    }
    else if (hz >= 1000 && (hz % 1000) == 0)
    {
        unit = FTX1_EO_UNIT_KHZ;
        value = hz / 1000;
    }
    else
    {
        unit = FTX1_EO_UNIT_HZ;
        value = hz;
    }

    /* Clamp to max 999 */
    if (value > 999)
    {
        rig_debug(RIG_DEBUG_WARN,
                  "%s: value %d exceeds max 999, clamping\n",
                  __func__, value);
        value = 999;
    }

    return ftx1_set_encoder_offset(rig, vfo_select, FTX1_EO_ENC_MAIN,
                                   direction, unit, value);
}
