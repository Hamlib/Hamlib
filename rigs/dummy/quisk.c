/*
 *  Hamlib Quisk backend - main file
 *  Copyright (c) 2023 by Michael Black W9MDB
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

#include "hamlib/config.h"
#include <errno.h>
#include <limits.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>  /* String function definitions */
#include <unistd.h>  /* UNIX standard function definitions */

#include "hamlib/rig.h"
#include "hamlib/port.h"
#include "hamlib/rig_state.h"
#include "iofunc.h"
#include "misc.h"
#include "rigctl_protocol.h"

#include "dummy.h"
#include "dummy_common.h"

#define CMD_MAX 64
#define BUF_MAX 1024

static int quisk_parse_unsigned_int(const char *token, unsigned int *value)
{
    char *end;
    unsigned long parsed;

    if (token == NULL || value == NULL || token[0] == '-')
    {
        return -RIG_EPROTO;
    }

    errno = 0;
    parsed = strtoul(token, &end, 10);

    if (errno == ERANGE || end == token || parsed > UINT_MAX)
    {
        return -RIG_EPROTO;
    }

    while (*end == ' ' || *end == '\t' || *end == '\r' || *end == '\n'
            || *end == '\f' || *end == '\v')
    {
        ++end;
    }

    if (*end != '\0')
    {
        return -RIG_EPROTO;
    }

    *value = (unsigned int)parsed;
    return RIG_OK;
}

static int quisk_parse_gran_list(const char *value, int parm,
                                  const gran_t source[RIG_SETTING_MAX],
                                  gran_t parsed[RIG_SETTING_MAX])
{
    const char *entry = value;
    int seen[RIG_SETTING_MAX] = { 0 };

    if (value == NULL || value[0] == '\0')
    {
        return -RIG_EPROTO;
    }

    memcpy(parsed, source, sizeof(gran_t) * RIG_SETTING_MAX);

    while (*entry != '\0')
    {
        const char *separator = strchr(entry, ';');
        size_t length = separator == NULL ? strlen(entry) : (size_t)(separator - entry);
        char record[BUF_MAX];
        gran_t gran;
        setting_t setting;
        char *index_end;
        long parsed_index;
        int index;
        int floating;

        if (length == 0 || length >= sizeof(record))
        {
            return -RIG_EPROTO;
        }

        memcpy(record, entry, length);
        record[length] = '\0';

        errno = 0;
        parsed_index = strtol(record, &index_end, 10);

        if (errno == ERANGE || index_end == record || *index_end != '='
                || parsed_index < 0 || parsed_index >= RIG_SETTING_MAX)
        {
            return -RIG_EPROTO;
        }

        index = (int)parsed_index;

        if (seen[index])
        {
            return -RIG_EPROTO;
        }

        setting = rig_idx2setting(index);
        floating = parm ? RIG_PARM_IS_FLOAT(setting) : RIG_LEVEL_IS_FLOAT(setting);

        if ((parm && RIG_PARM_IS_STRING(setting))
                || dummy_parse_rigctl_gran(record, floating, &index, &gran) != RIG_OK)
        {
            return -RIG_EPROTO;
        }

        seen[index] = 1;
        parsed[index] = gran;

        if (separator == NULL)
        {
            break;
        }

        entry = separator + 1;
    }

    return RIG_OK;
}

struct quisk_priv_data
{
    vfo_t vfo_curr;
    int rigctld_vfo_mode;
    vfo_t rx_vfo;
    vfo_t tx_vfo;
    /* This handle's view of the caps: the model's caps with the tone lists
     * the server advertised.  rig->caps points here while the handle lives;
     * the model's caps are shared between handles and never written. */
    struct rig_caps caps;
    struct rig_caps *model_caps;
    /* The server rig's tones, with room for the 0 terminator. */
    tone_t ctcss_list[CTCSS_LIST_SIZE + 1];
    tone_t dcs_list[DCS_LIST_SIZE + 1];
};

static int parse_rprt_status(const char *response)
{
    const char *token = response + strlen(NETRIGCTL_RET);
    char *end;
    long status;

    errno = 0;
    status = strtol(token, &end, 10);

    while (*end == ' ' || *end == '\t' || *end == '\r' || *end == '\n')
    {
        ++end;
    }

    if (errno == ERANGE || end == token || *end != '\0'
            || status > 0 || status < INT_MIN || status > INT_MAX)
    {
        return -RIG_EPROTO;
    }

    return (int)status;
}


#if 0
int quisk_get_vfo_mode(RIG *rig)
{
    struct quisk_priv_data *priv;
    priv = (struct quisk_priv_data *)STATE(rig)->priv;
    return priv->rigctld_vfo_mode;
}
#endif

/*
 * Helper function with protocol return code parsing
 */
static int quisk_transaction_internal(RIG *rig, char *cmd, int len, char *buf,
                                      int sensitive)
{
    int ret;
    hamlib_port_t *rp = RIGPORT(rig);

    rig_debug(RIG_DEBUG_VERBOSE, "%s: called len=%d\n", __func__, len);

    /* flush anything in the read buffer before command is sent */
    rig_flush(rp);

    ret = sensitive ? write_block_sensitive(rp, (unsigned char *) cmd, len)
          : write_block(rp, (unsigned char *) cmd, len);

    if (ret != RIG_OK)
    {
        return ret;
    }

    ret = read_string(rp, (unsigned char *) buf, BUF_MAX, "\n", 1,
                      0, 1);

    if (ret < 0)
    {
        return ret;
    }

    if (strncmp(buf, NETRIGCTL_RET, strlen(NETRIGCTL_RET)) == 0)
    {
        return parse_rprt_status(buf);
    }

    return ret;
}

static int quisk_transaction(RIG *rig, char *cmd, int len, char *buf)
{
    return quisk_transaction_internal(rig, cmd, len, buf, 0);
}

/* this will fill vfostr with the vfo value if the vfo mode is enabled
 * otherwise string will be null terminated
 * this allows us to use the string in snprintf in either mode
 */
static int quisk_vfostr(RIG *rig, char *vfostr, int len, vfo_t vfo)
{
    struct quisk_priv_data *priv;

    rig_debug(RIG_DEBUG_TRACE, "%s: called vfo=%s\n", __func__, rig_strvfo(vfo));

    if (len < 5)
    {
        rig_debug(RIG_DEBUG_ERR, "%s: len must be >=5, len=%d\n", __func__, len);
        return -RIG_EPROTO;
    }

    vfostr[0] = 0;

    priv = (struct quisk_priv_data *)STATE(rig)->priv;

    if (vfo == RIG_VFO_CURR)
    {
        rig_debug(RIG_DEBUG_TRACE, "%s: vfo==RIG_VFO_CURR, curr=%s\n", __func__,
                  rig_strvfo(priv->vfo_curr));
        vfo = priv->vfo_curr;

        if (vfo == RIG_VFO_NONE) { vfo = RIG_VFO_A; }
    }
    else if (vfo == RIG_VFO_RX) { vfo = priv->rx_vfo; }
    else if (vfo == RIG_VFO_TX) { vfo = priv->tx_vfo; }

    rig_debug(RIG_DEBUG_TRACE, "%s: vfo_opt=%d\n", __func__, STATE(rig)->vfo_opt);

    if (STATE(rig)->vfo_opt || priv->rigctld_vfo_mode)
    {
        rig_debug(RIG_DEBUG_TRACE, "%s: vfo_opt vfo=%u\n", __func__, vfo);
        char *myvfo;

        switch (vfo)
        {
        case RIG_VFO_B: myvfo = "VFOB"; break;

        case RIG_VFO_C: myvfo = "VFOC"; break;

        case RIG_VFO_MAIN: myvfo = "Main"; break;

        case RIG_VFO_MAIN_A: myvfo = "MainA"; break;

        case RIG_VFO_MAIN_B: myvfo = "MainB"; break;

        case RIG_VFO_SUB: myvfo = "Sub"; break;

        case RIG_VFO_SUB_A: myvfo = "SubA"; break;

        case RIG_VFO_SUB_B: myvfo = "SubB"; break;

        case RIG_VFO_MEM: myvfo = "MEM"; break;

        default: myvfo = "VFOA";
        }

        SNPRINTF(vfostr, len, " %s", myvfo);
    }

    return RIG_OK;
}

static int quisk_init(RIG *rig)
{
    // cppcheck says leak here but it's freed in cleanup
    struct quisk_priv_data *priv;

    if (!rig || !rig->caps)
    {
        return -RIG_EINVAL;
    }

    STATE(rig)->priv = (struct quisk_priv_data *)calloc(1, sizeof(
                           struct quisk_priv_data));

    if (!STATE(rig)->priv)
    {
        return -RIG_ENOMEM;
    }

    priv = STATE(rig)->priv;
    memset(priv, 0, sizeof(struct quisk_priv_data));

    rig_debug(RIG_DEBUG_TRACE, "%s version %s\n", __func__, rig->caps->version);

    /*
     * set arbitrary initial status
     * VFO will be updated in open call
     */
    priv->vfo_curr = RIG_VFO_A;
    priv->rigctld_vfo_mode = 0;

    priv->model_caps = rig->caps;
    priv->caps = *rig->caps;
    rig->caps = &priv->caps;

    return RIG_OK;
}

static int quisk_cleanup(RIG *rig)
{
    struct quisk_priv_data *priv = STATE(rig)->priv;

    if (priv)
    {
        rig->caps = priv->model_caps;
        free(priv);
    }

    STATE(rig)->priv = NULL;
    return RIG_OK;
}

// these are in netrigctl.c
extern int parse_array_int(const char *s, const char *delim, int *array,
                           int array_len);

static int quisk_open(RIG *rig)
{
    int ret, i;
    struct rig_state *rs = STATE(rig);
    int prot_ver;
    char cmd[CMD_MAX];
    char buf[BUF_MAX];
    struct quisk_priv_data *priv;
    hamlib_port_t *rp = RIGPORT(rig);


    ENTERFUNC;

    priv = (struct quisk_priv_data *)rs->priv;
    priv->rx_vfo = RIG_VFO_A;
    priv->tx_vfo = RIG_VFO_A;
    /* Start from the model's caps: dump_state below takes out what the
     * server lacks, and a reopen must not keep what an earlier server
     * took out. */
    priv->caps = *priv->model_caps;
    rs->ctcss_list = priv->caps.ctcss_list;
    rs->dcs_list = priv->caps.dcs_list;

    SNPRINTF(cmd, sizeof(cmd), "\\dump_state\n");

    ret = quisk_transaction(rig, cmd, strlen(cmd), buf);

    if (ret <= 0)
    {
        RETURNFUNC((ret < 0) ? ret : -RIG_EPROTO);
    }

    prot_ver = atoi(buf);
#define RIGCTLD_PROT_VER 0

    if (prot_ver < RIGCTLD_PROT_VER)
    {
        RETURNFUNC(-RIG_EPROTO);
    }

    ret = read_string(rp, (unsigned char *) buf, BUF_MAX, "\n", 1, 0, 1);

    if (ret <= 0)
    {
        RETURNFUNC((ret < 0) ? ret : -RIG_EPROTO);
    }

    ret = read_string(rp, (unsigned char *) buf, BUF_MAX, "\n", 1, 0, 1);

    if (ret <= 0)
    {
        RETURNFUNC((ret < 0) ? ret : -RIG_EPROTO);
    }

    rs->deprecated_itu_region = atoi(buf);

    for (i = 0; i < HAMLIB_FRQRANGESIZ; i++)
    {
        freq_range_t range;

        ret = read_string(rp, (unsigned char *) buf, BUF_MAX, "\n", 1, 0, 1);

        if (ret <= 0)
        {
            RETURNFUNC((ret < 0) ? ret : -RIG_EPROTO);
        }

        ret = dummy_parse_rigctl_range(buf, &range);

        if (ret != RIG_OK)
        {
            RETURNFUNC(-RIG_EPROTO);
        }

        rs->rx_range_list[i] = range;

        if (RIG_IS_FRNG_END(rs->rx_range_list[i]))
        {
            break;
        }
    }

    for (i = 0; i < HAMLIB_FRQRANGESIZ; i++)
    {
        freq_range_t range;

        ret = read_string(rp, (unsigned char *) buf, BUF_MAX, "\n", 1, 0, 1);

        if (ret <= 0)
        {
            RETURNFUNC((ret < 0) ? ret : -RIG_EPROTO);
        }

        ret = dummy_parse_rigctl_range(buf, &range);

        if (ret != RIG_OK)
        {
            RETURNFUNC(-RIG_EPROTO);
        }

        rs->tx_range_list[i] = range;

        if (RIG_IS_FRNG_END(rs->tx_range_list[i]))
        {
            break;
        }

        switch (i)
        {
        }

        rig->caps->tx_range_list1->startf = rs->tx_range_list[i].startf;
        rig->caps->tx_range_list1->endf = rs->tx_range_list[i].endf;
        rig->caps->tx_range_list1->modes = rs->tx_range_list[i].modes;
        rig->caps->tx_range_list1->low_power = rs->tx_range_list[i].low_power;
        rig->caps->tx_range_list1->high_power = rs->tx_range_list[i].high_power;
        rig->caps->tx_range_list1->vfo = rs->tx_range_list[i].vfo;
        rig->caps->tx_range_list1->ant = rs->tx_range_list[i].ant;
    }

    for (i = 0; i < HAMLIB_TSLSTSIZ; i++)
    {
        ret = read_string(rp, (unsigned char *) buf, BUF_MAX, "\n", 1, 0, 1);

        if (ret <= 0)
        {
            RETURNFUNC((ret < 0) ? ret : -RIG_EPROTO);
        }

        ret = sscanf(buf, "%"SCNXll"%ld",
                     &rs->tuning_steps[i].modes,
                     &rs->tuning_steps[i].ts);

        if (ret != 2)
        {
            RETURNFUNC(-RIG_EPROTO);
        }

        if (RIG_IS_TS_END(rs->tuning_steps[i]))
        {
            break;
        }
    }

    for (i = 0; i < HAMLIB_FLTLSTSIZ; i++)
    {
        ret = read_string(rp, (unsigned char *) buf, BUF_MAX, "\n", 1, 0, 1);

        if (ret <= 0)
        {
            RETURNFUNC((ret < 0) ? ret : -RIG_EPROTO);
        }

        ret = sscanf(buf, "%"SCNXll"%ld",
                     &rs->filters[i].modes,
                     &rs->filters[i].width);

        if (ret != 2)
        {
            RETURNFUNC(-RIG_EPROTO);
        }

        if (RIG_IS_FLT_END(rs->filters[i]))
        {
            break;
        }
    }

#if 0
    /* TODO */
    chan_t chan_list[HAMLIB_CHANLSTSIZ]; /*!< Channel list, zero ended */
#endif

    ret = read_string(rp, (unsigned char *) buf, BUF_MAX, "\n", 1, 0, 1);

    if (ret <= 0)
    {
        RETURNFUNC((ret < 0) ? ret : -RIG_EPROTO);
    }

    rig->caps->max_rit = rs->max_rit = atol(buf);

    ret = read_string(rp, (unsigned char *) buf, BUF_MAX, "\n", 1, 0, 1);

    if (ret <= 0)
    {
        RETURNFUNC((ret < 0) ? ret : -RIG_EPROTO);
    }

    rig->caps->max_xit = rs->max_xit = atol(buf);

    ret = read_string(rp, (unsigned char *) buf, BUF_MAX, "\n", 1, 0, 1);

    if (ret <= 0)
    {
        RETURNFUNC((ret < 0) ? ret : -RIG_EPROTO);
    }

    rig->caps->max_ifshift = rs->max_ifshift = atol(buf);

    ret = read_string(rp, (unsigned char *) buf, BUF_MAX, "\n", 1, 0, 1);

    if (ret <= 0)
    {
        RETURNFUNC((ret < 0) ? ret : -RIG_EPROTO);
    }

    rs->announces = atoi(buf);

    ret = read_string(rp, (unsigned char *) buf, BUF_MAX, "\n", 1, 0, 1);

    if (ret <= 0)
    {
        RETURNFUNC((ret < 0) ? ret : -RIG_EPROTO);
    }

    ret = sscanf(buf, "%d%d%d%d%d%d%d",
                 &rs->preamp[0], &rs->preamp[1],
                 &rs->preamp[2], &rs->preamp[3],
                 &rs->preamp[4], &rs->preamp[5],
                 &rs->preamp[6]);
    rig->caps->preamp[0] = rs->preamp[0];
    rig->caps->preamp[1] = rs->preamp[1];
    rig->caps->preamp[2] = rs->preamp[2];
    rig->caps->preamp[3] = rs->preamp[3];
    rig->caps->preamp[4] = rs->preamp[4];
    rig->caps->preamp[5] = rs->preamp[5];
    rig->caps->preamp[6] = rs->preamp[6];

    if (ret < 0 || ret >= HAMLIB_MAXDBLSTSIZ)
    {
        ret = 0;
    }

    rig->caps->preamp[ret] = rs->preamp[ret] = RIG_DBLST_END;

    ret = read_string(rp, (unsigned char *) buf, BUF_MAX, "\n", 1, 0, 1);

    if (ret <= 0)
    {
        RETURNFUNC((ret < 0) ? ret : -RIG_EPROTO);
    }

    ret = sscanf(buf, "%d%d%d%d%d%d%d",
                 &rs->attenuator[0], &rs->attenuator[1],
                 &rs->attenuator[2], &rs->attenuator[3],
                 &rs->attenuator[4], &rs->attenuator[5],
                 &rs->attenuator[6]);
    rig->caps->attenuator[0] = rs->attenuator[0];
    rig->caps->attenuator[1] = rs->attenuator[1];
    rig->caps->attenuator[2] = rs->attenuator[2];
    rig->caps->attenuator[3] = rs->attenuator[3];
    rig->caps->attenuator[4] = rs->attenuator[4];
    rig->caps->attenuator[5] = rs->attenuator[5];
    rig->caps->attenuator[6] = rs->attenuator[6];

    if (ret < 0 || ret >= HAMLIB_MAXDBLSTSIZ)
    {
        ret = 0;
    }

    rig->caps->attenuator[ret] = rs->attenuator[ret] = RIG_DBLST_END;

    ret = read_string(rp, (unsigned char *) buf, BUF_MAX, "\n", 1, 0, 1);

    if (ret <= 0)
    {
        RETURNFUNC((ret < 0) ? ret : -RIG_EPROTO);
    }

    rig->caps->has_get_func = rs->has_get_func = strtoll(buf, NULL, 0);

    HAMLIB_TRACE;
    ret = read_string(rp, (unsigned char *) buf, BUF_MAX, "\n", 1, 0, 1);

    if (ret <= 0)
    {
        RETURNFUNC((ret < 0) ? ret : -RIG_EPROTO);
    }

    rig->caps->has_set_func = rs->has_set_func = strtoll(buf, NULL, 0);

    HAMLIB_TRACE;
    ret = read_string(rp, (unsigned char *) buf, BUF_MAX, "\n", 1, 0, 1);

    if (ret <= 0)
    {
        RETURNFUNC((ret < 0) ? ret : -RIG_EPROTO);
    }

    rig->caps->has_get_level = rs->has_get_level = strtoll(buf, NULL, 0);

#if 0 // don't think we need this anymore

    if (rs->has_get_level & RIG_LEVEL_RAWSTR)
    {
        /* include STRENGTH because the remote rig may be able to
           provide a front end emulation, if it can't then an
           -RIG_EINVAL will be returned */
        rs->has_get_level |= RIG_LEVEL_STRENGTH;
        rig->caps->has_get_level |= RIG_LEVEL_STRENGTH;
    }

#endif

    HAMLIB_TRACE;
    ret = read_string(rp, (unsigned char *) buf, BUF_MAX, "\n", 1, 0, 1);

    if (ret <= 0)
    {
        RETURNFUNC((ret < 0) ? ret : -RIG_EPROTO);
    }

    rig->caps->has_set_level = rs->has_set_level = strtoll(buf, NULL, 0);

    HAMLIB_TRACE;
    ret = read_string(rp, (unsigned char *) buf, BUF_MAX, "\n", 1, 0, 1);

    if (ret <= 0)
    {
        RETURNFUNC((ret < 0) ? ret : -RIG_EPROTO);
    }

    rs->has_get_parm = strtoll(buf, NULL, 0);

#if 0
    HAMLIB_TRACE;
    ret = read_string(rp, (unsigned char *) buf, BUF_MAX, "\n", 1, 0, 1);

    if (ret <= 0)
    {
        RETURNFUNC((ret < 0) ? ret : -RIG_EPROTO);
    }

    HAMLIB_TRACE;

    rig->caps->has_set_parm = rs->has_set_parm = strtoll(buf, NULL, 0);

    for (i = 0; i < HAMLIB_FRQRANGESIZ
            && !RIG_IS_FRNG_END(rs->rx_range_list[i]); i++)
    {
        rs->mode_list |= rs->rx_range_list[i].modes;
        rs->vfo_list |= rs->rx_range_list[i].vfo;
    }

    HAMLIB_TRACE;

    for (i = 0; i < HAMLIB_FRQRANGESIZ
            && !RIG_IS_FRNG_END(rs->tx_range_list[i]); i++)
    {
        rs->mode_list |= rs->tx_range_list[i].modes;
        rs->vfo_list |= rs->tx_range_list[i].vfo;
    }

    HAMLIB_TRACE;

    if (rs->vfo_list == 0)
    {
        rig_debug(RIG_DEBUG_VERBOSE, "%s: vfo_list empty, defaulting to A/B\n",
                  __func__);
        rs->vfo_list = RIG_VFO_A | RIG_VFO_B;
    }

    HAMLIB_TRACE;
#endif

    dummy_reset_agc_levels(rig->caps->agc_levels,
                           &rig->caps->agc_level_count);
    dummy_reset_agc_levels(rs->agc_levels, &rs->agc_level_count);

    if (prot_ver == 0) { RETURNFUNC(RIG_OK); }

    HAMLIB_TRACE;

    // otherwise we continue reading protocol 1 fields


    do
    {
        char line_buf[4096];
        char setting[32], value[4096];
        hamlib_port_t *pttp = PTTPORT(rig);
        ret = read_string(rp, (unsigned char *) line_buf, sizeof(line_buf), "\n", 1, 0,
                          1);
        strtok(line_buf, "\r\n"); // chop the EOL

        if (ret <= 0)
        {
            RETURNFUNC((ret < 0) ? ret : -RIG_EPROTO);
        }

        if (strncmp(line_buf, "done", 4) == 0) { RETURNFUNC(RIG_OK); }

        if (sscanf(line_buf, "%31[^=]=%4095[^\t\n]", setting, value) == 2)
        {
            if (strcmp(setting, "vfo_ops") == 0)
            {
                rig->caps->vfo_ops = strtoll(value, NULL, 0);
                rig_debug(RIG_DEBUG_TRACE, "%s: %s set to %d\n", __func__, setting,
                          rig->caps->vfo_ops);
            }
            else if (strcmp(setting, "ptt_type") == 0)
            {
                ptt_type_t temp = (ptt_type_t)strtol(value, NULL, 0);
                rig_debug(RIG_DEBUG_VERBOSE, "%s: ptt_type='%s'(%d)\n", __func__, value, temp);

                if (RIG_PTT_RIG_MICDATA == pttp->type.ptt
                        || temp == RIG_PTT_RIG_MICDATA)
                {
                    /*
                     * remote PTT must always be RIG_PTT_RIG_MICDATA
                     * if there is any PTT capability and we have not
                     * locally overridden it
                     */
                    pttp->type.ptt = RIG_PTT_RIG_MICDATA;
                    rig->caps->ptt_type = RIG_PTT_RIG_MICDATA;
                    rig_debug(RIG_DEBUG_TRACE, "%s: %s set to %d\n", __func__, setting,
                              pttp->type.ptt);
                }
                else
                {
                    rig_debug(RIG_DEBUG_VERBOSE, "%s: ptt_type= %d\n", __func__, temp);
                    pttp->type.ptt = temp;
                    rig->caps->ptt_type = temp;
                }
            }

            else if (strcmp(setting, "targetable_vfo") == 0)
            {
                rig->caps->targetable_vfo = strtol(value, NULL, 0);
                rig_debug(RIG_DEBUG_VERBOSE, "%s: targetable_vfo=0x%2x\n", __func__,
                          rig->caps->targetable_vfo);
            }

            else if (strcmp(setting, "has_set_vfo") == 0)
            {
                int has = strtol(value, NULL, 0);

                if (!has) { rig->caps->set_vfo = NULL; }
            }
            else if (strcmp(setting, "has_get_vfo") == 0)
            {
                int has = strtol(value, NULL, 0);

                if (!has) { rig->caps->get_vfo = NULL; }
            }
            else if (strcmp(setting, "has_set_freq") == 0)
            {
                int has = strtol(value, NULL, 0);

                if (!has) { rig->caps->set_freq = NULL; }
            }
            else if (strcmp(setting, "has_get_freq") == 0)
            {
                int has = strtol(value, NULL, 0);

                if (!has) { rig->caps->get_freq = NULL; }
            }
            else if (strcmp(setting, "has_set_conf") == 0)
            {
                int has = strtol(value, NULL, 0);

                if (!has) { rig->caps->set_conf = NULL; }
            }
            else if (strcmp(setting, "has_get_conf") == 0)
            {
                int has = strtol(value, NULL, 0);

                if (!has) { rig->caps->get_conf = NULL; }
            }

#if 0 // for the future
            else if (strcmp(setting, "has_set_trn") == 0)
            {
                int has = strtol(value, NULL, 0);

                if (!has) { rig->caps->set_trn = NULL; }
            }
            else if (strcmp(setting, "has_get_trn") == 0)
            {
                int has = strtol(value, NULL, 0);

                if (!has) { rig->caps->get_trn = NULL; }
            }

#endif
            else if (strcmp(setting, "has_power2mW") == 0)
            {
                int has = strtol(value, NULL, 0);

                if (!has) { rig->caps->power2mW = NULL; }
            }
            else if (strcmp(setting, "has_mW2power") == 0)
            {
                int has = strtol(value, NULL, 0);

                if (!has) { rig->caps->mW2power = NULL; }
            }
            else if (strcmp(setting, "timeout") == 0)
            {
                // use the rig's timeout value plus 500ms for potential network delays
                rig->caps->timeout = strtol(value, NULL, 0) + 500;
                rig_debug(RIG_DEBUG_TRACE, "%s: timeout value = '%s', final timeout=%d\n",
                          __func__, value, rig->caps->timeout);
            }
            else if (strcmp(setting, "rig_model") == 0)
            {
                rig_debug(RIG_DEBUG_TRACE, "%s: rig_model=%s\n", __func__, value);
            }
            else if (strcmp(setting, "rigctld_version") == 0)
            {
                rig_debug(RIG_DEBUG_TRACE, "%s: rigctld_version=%s\n", __func__, value);
            }
            else if (strcmp(setting, "ctcss_list") == 0)
            {
                tone_t parsed_tones[CTCSS_LIST_SIZE + 1] = { 0 };
                double ctcss[CTCSS_LIST_SIZE];
                int n;

                n = dummy_parse_rigctl_double_list(value, " \t\n\r", ctcss,
                                                   CTCSS_LIST_SIZE);

                if (n < 0)
                {
                    rig_debug(RIG_DEBUG_ERR,
                              "%s: ignoring invalid ctcss_list field '%s'\n",
                              __func__, line_buf);
                    continue;
                }

                for (i = 0; i < n; ++i)
                {
                    if (ctcss[i] < 0.0 || ctcss[i] > UINT_MAX / 10.0)
                    {
                        break;
                    }

                    parsed_tones[i] = (tone_t)(ctcss[i] * 10.0);
                }

                if (i != n)
                {
                    rig_debug(RIG_DEBUG_ERR,
                              "%s: ignoring out-of-range ctcss_list field '%s'\n",
                              __func__, line_buf);
                    continue;
                }

                memcpy(priv->ctcss_list, parsed_tones, sizeof(priv->ctcss_list));
                priv->caps.ctcss_list = priv->ctcss_list;
                rs->ctcss_list = priv->ctcss_list;
            }
            else if (strcmp(setting, "dcs_list") == 0)
            {
                int n;
                int dcs[DCS_LIST_SIZE];

                n = parse_array_int(value, " \n\r", dcs, DCS_LIST_SIZE);

                if (n < 0)
                {
                    RETURNFUNC(-RIG_EPROTO);
                }

                for (i = 0; i < n && dcs[i] != 0; i++) { priv->dcs_list[i] = dcs[i]; }

                priv->dcs_list[i] = 0;
                priv->caps.dcs_list = priv->dcs_list;
                rs->dcs_list = priv->dcs_list;
            }
            else if (strcmp(setting, "agc_levels") == 0)
            {
                enum agc_level_e agc_levels[HAMLIB_MAX_AGC_LEVELS];
                int agc_level_count;

                ret = dummy_parse_agc_levels(value, agc_levels, &agc_level_count);

                if (ret != RIG_OK)
                {
                    rig_debug(RIG_DEBUG_ERR,
                              "%s: ignoring invalid agc_levels field '%s'\n",
                              __func__, line_buf);
                    dummy_reset_agc_levels(rig->caps->agc_levels,
                                           &rig->caps->agc_level_count);
                    dummy_reset_agc_levels(rs->agc_levels,
                                           &rs->agc_level_count);
                    continue;
                }

                memcpy(rig->caps->agc_levels, agc_levels, sizeof(agc_levels));
                memcpy(rs->agc_levels, agc_levels, sizeof(agc_levels));
                rig->caps->agc_level_count = rs->agc_level_count = agc_level_count;
            }
            else if (strcmp(setting, "level_gran") == 0)
            {
                gran_t parsed[RIG_SETTING_MAX];

                ret = quisk_parse_gran_list(value, 0, rs->level_gran, parsed);

                if (ret != RIG_OK)
                {
                    rig_debug(RIG_DEBUG_ERR,
                              "%s: ignoring invalid level_gran field '%s'\n",
                              __func__, line_buf);
                    continue;
                }

                memcpy(rs->level_gran, parsed, sizeof(parsed));
                memcpy(rig->caps->level_gran, parsed, sizeof(parsed));
            }
            else if (strcmp(setting, "parm_gran") == 0)
            {
                gran_t parsed[RIG_SETTING_MAX];

                ret = quisk_parse_gran_list(value, 1, rs->parm_gran, parsed);

                if (ret != RIG_OK)
                {
                    rig_debug(RIG_DEBUG_ERR,
                              "%s: ignoring invalid parm_gran field '%s'\n",
                              __func__, line_buf);
                    continue;
                }

                memcpy(rs->parm_gran, parsed, sizeof(parsed));
                memcpy(rig->caps->parm_gran, parsed, sizeof(parsed));
            }

            else
            {
                // not an error -- just a warning for backward compatibility
                rig_debug(RIG_DEBUG_ERR, "%s: unknown setting='%s'\n", __func__, line_buf);
            }
        }
        else
        {
            rig_debug(RIG_DEBUG_ERR,
                      "%s: invalid dumpcaps line, expected 'setting=value', got '%s'\n", __func__,
                      line_buf);
        }


    }
    while (1);

    if (rs->auto_power_on)
    {
        rig_set_powerstat(rig, 1);
    }

    RETURNFUNC(RIG_OK);
}

static int quisk_close(RIG *rig)
{
    const struct rig_state *rs = STATE(rig);
    int ret;
    char buf[BUF_MAX];

    rig_debug(RIG_DEBUG_VERBOSE, "%s called\n", __func__);

    if (rs->auto_power_off && rs->comm_state)
    {
        rig_set_powerstat(rig, 0);
    }

    ret = quisk_transaction(rig, "q\n", 2, buf);

    if (ret != RIG_OK)
    {
        rig_debug(RIG_DEBUG_ERR, "%s: close error %s\n", __func__, rigerror(ret));
        return ret;
    }

    rig_debug(RIG_DEBUG_ERR, "%s: done\n", __func__);
    usleep(10 * 1000);

    return RIG_OK;
}

static int quisk_set_freq(RIG *rig, vfo_t vfo, freq_t freq)
{
    int ret;
    char cmd[CMD_MAX];
    char buf[BUF_MAX];
    char freqstr[32];
    char vfostr[16] = "";

    rig_debug(RIG_DEBUG_VERBOSE, "%s called\n", __func__);

#if 1 // implement set_freq VFO later if it can be detected
    ret = quisk_vfostr(rig, vfostr, sizeof(vfostr), vfo);

    if (ret != RIG_OK) { return ret; }

    ret = rigctl_format_decimal(freqstr, sizeof(freqstr), "%"FREQFMT, freq);

    if (ret != RIG_OK) { return ret; }

    SNPRINTF(cmd, sizeof(cmd), "F%s %s\n", vfostr, freqstr);
#else
    ret = rigctl_format_decimal(freqstr, sizeof(freqstr), "%"FREQFMT, freq);

    if (ret != RIG_OK) { return ret; }

    SNPRINTF(cmd, sizeof(cmd), "F %s\n", freqstr);
#endif

    ret = quisk_transaction(rig, cmd, strlen(cmd), buf);
    rig_debug(RIG_DEBUG_TRACE, "%s: cmd=%s\n", __func__, strtok(cmd, "\r\n"));

    if (ret > 0)
    {
        return -RIG_EPROTO;
    }
    else
    {
        return ret;
    }
}

static int quisk_get_freq(RIG *rig, vfo_t vfo, freq_t *freq)
{
    int ret;
    char cmd[CMD_MAX];
    char buf[BUF_MAX];
    char vfostr[16] = "";
#if 0 // disable until we figure out if we can do this without breaking backwards compatibility
    char vfotmp[16];
#endif

    rig_debug(RIG_DEBUG_VERBOSE, "%s called, vfo=%s\n", __func__,
              rig_strvfo(vfo));

    ret = quisk_vfostr(rig, vfostr, sizeof(vfostr), vfo);

    if (ret != RIG_OK) { return ret; }

    SNPRINTF(cmd, sizeof(cmd), "f%s\n", vfostr);

    ret = quisk_transaction(rig, cmd, strlen(cmd), buf);

    rig_debug(RIG_DEBUG_TRACE, "%s: cmd=%s, reply=%s\n", __func__, strtok(cmd,
              "\r\n"), buf);

    if (ret <= 0)
    {
        return (ret < 0) ? ret : -RIG_EPROTO;
    }

    ret = rigctl_parse_double(buf, RIGCTL_DECIMAL_DOT_ONLY, freq);

    if (ret != RIG_OK)
    {
        return -RIG_EPROTO;
    }

#if 0 // implement set_freq VFO later if it can be detected
    ret = read_string(RIGPORT(rig), buf, BUF_MAX, "\n", 1, 0, 1);

    if (ret <= 0)
    {
        return (ret < 0) ? ret : -RIG_EPROTO;
    }

    *vfotmp = rig_parse_vfo(buf);
#endif

    return RIG_OK;
}


static int quisk_set_mode(RIG *rig, vfo_t vfo, rmode_t mode,
                          pbwidth_t width)
{
    int ret;
    char cmd[CMD_MAX];
    char buf[BUF_MAX];
    char vfostr[16] = "";

    rig_debug(RIG_DEBUG_VERBOSE, "%s called, vfo=%s\n", __func__, rig_strvfo(vfo));

    ret = quisk_vfostr(rig, vfostr, sizeof(vfostr), vfo);

    if (ret != RIG_OK) { return ret; }

    SNPRINTF(cmd, sizeof(cmd), "M%s %s %li\n",
             vfostr, rig_strrmode(mode), width);

    ret = quisk_transaction(rig, cmd, strlen(cmd), buf);

    if (ret > 0)
    {
        return -RIG_EPROTO;
    }
    else
    {
        return ret;
    }
}


static int quisk_get_mode(RIG *rig, vfo_t vfo, rmode_t *mode,
                          pbwidth_t *width)
{
    int ret;
    char cmd[CMD_MAX];
    char buf[BUF_MAX];
    char vfostr[16] = "";

    rig_debug(RIG_DEBUG_VERBOSE, "%s called, vfo=%s\n", __func__, rig_strvfo(vfo));

    ret = quisk_vfostr(rig, vfostr, sizeof(vfostr), vfo);

    if (ret != RIG_OK) { return ret; }

    SNPRINTF(cmd, sizeof(cmd), "m%s\n", vfostr);

    ret = quisk_transaction(rig, cmd, strlen(cmd), buf);

    if (ret <= 0)
    {
        return (ret < 0) ? ret : -RIG_EPROTO;
    }

    if (buf[ret - 1] == '\n') { buf[ret - 1] = '\0'; } /* chomp */

    *mode = rig_parse_mode(buf);

    ret = read_string(RIGPORT(rig), (unsigned char *) buf, BUF_MAX, "\n", 1,
                      0, 1);

    if (ret <= 0)
    {
        return (ret < 0) ? ret : -RIG_EPROTO;
    }

    *width = atoi(buf);

    return RIG_OK;
}


#if 0
static int quisk_set_vfo(RIG *rig, vfo_t vfo)
{
    int ret;
    char cmd[CMD_MAX];
    char buf[BUF_MAX];
    char vfostr[16] = "";
    struct quisk_priv_data *priv;

    rig_debug(RIG_DEBUG_VERBOSE, "%s called\n", __func__);

    priv = (struct quisk_priv_data *)STATE(rig)->priv;

    SNPRINTF(cmd, sizeof(cmd), "V%s %s\n", vfostr, rig_strvfo(vfo));
    rig_debug(RIG_DEBUG_VERBOSE, "%s: cmd='%s'\n", __func__, cmd);
    ret = quisk_transaction(rig, cmd, strlen(cmd), buf);

    if (ret > 0)
    {
        return -RIG_EPROTO;
    }

    priv->vfo_curr = vfo; // remember our vfo
    rig_set_current_vfo_state(rig, vfo);
    return ret;
}


static int quisk_get_vfo(RIG *rig, vfo_t *vfo)
{
    int ret;
    char cmd[CMD_MAX];
    char buf[BUF_MAX];
    struct quisk_priv_data *priv;

    rig_debug(RIG_DEBUG_VERBOSE, "%s called\n", __func__);

    priv = (struct quisk_priv_data *)STATE(rig)->priv;

    SNPRINTF(cmd, sizeof(cmd), "v\n");

    ret = quisk_transaction(rig, cmd, strlen(cmd), buf);

    if (ret == -RIG_ENAVAIL || ret == -RIG_ENIMPL)
    {
        // for rigs without get_vfo we'll use our saved vfo
        *vfo = priv->vfo_curr;
        return RIG_OK;
    }

    if (ret <= 0)
    {
        return (ret < 0) ? ret : -RIG_EPROTO;
    }

    if (buf[ret - 1] == '\n') { buf[ret - 1] = '\0'; } /* chomp */

    *vfo = rig_parse_vfo(buf);

    priv->vfo_curr = *vfo;

    return RIG_OK;
}
#endif

static int quisk_set_ptt(RIG *rig, vfo_t vfo, ptt_t ptt)
{
    int ret;
    char cmd[CMD_MAX];
    char buf[BUF_MAX];
    char vfostr[16] = "";

    rig_debug(RIG_DEBUG_VERBOSE, "%s called vfo=%s, ptt=%d, ptt_type=%d\n",
              __func__,
              rig_strvfo(vfo), ptt, PTTPORT(rig)->type.ptt);

    if (PTTPORT(rig)->type.ptt == RIG_PTT_NONE) { return RIG_OK; }

    ret = quisk_vfostr(rig, vfostr, sizeof(vfostr), RIG_VFO_A);

    if (ret != RIG_OK) { return ret; }

    SNPRINTF(cmd, sizeof(cmd), "T%s %d\n", vfostr, ptt);

    rig_debug(RIG_DEBUG_TRACE, "%s: cmd=%s", __func__, cmd);

    ret = quisk_transaction(rig, cmd, strlen(cmd), buf);

    if (ret > 0)
    {
        return -RIG_EPROTO;
    }
    else
    {
        return ret;
    }
}


static int quisk_get_ptt(RIG *rig, vfo_t vfo, ptt_t *ptt)
{
    int ret;
    char cmd[CMD_MAX];
    char buf[BUF_MAX];
    char vfostr[16] = "";

    rig_debug(RIG_DEBUG_VERBOSE, "%s called\n", __func__);

    ret = quisk_vfostr(rig, vfostr, sizeof(vfostr), RIG_VFO_A);

    if (ret != RIG_OK) { return ret; }

    SNPRINTF(cmd, sizeof(cmd), "t%s\n", vfostr);

    ret = quisk_transaction(rig, cmd, strlen(cmd), buf);

    if (ret <= 0)
    {
        return (ret < 0) ? ret : -RIG_EPROTO;
    }

    *ptt = atoi(buf);

    return RIG_OK;
}

static int quisk_get_dcd(RIG *rig, vfo_t vfo, dcd_t *dcd)
{
    int ret;
    char cmd[CMD_MAX];
    char buf[BUF_MAX];
    char vfostr[16] = "";

    rig_debug(RIG_DEBUG_VERBOSE, "%s called\n", __func__);

    ret = quisk_vfostr(rig, vfostr, sizeof(vfostr), RIG_VFO_A);

    if (ret != RIG_OK) { return ret; }

    SNPRINTF(cmd, sizeof(cmd), "\\get_dcd%s\n", vfostr);  /* FIXME */

    ret = quisk_transaction(rig, cmd, strlen(cmd), buf);

    if (ret <= 0)
    {
        return (ret < 0) ? ret : -RIG_EPROTO;
    }

    *dcd = atoi(buf);

    return RIG_OK;
}


static int quisk_set_rptr_shift(RIG *rig, vfo_t vfo,
                                rptr_shift_t rptr_shift)
{
    int ret;
    char cmd[CMD_MAX];
    char buf[BUF_MAX];
    char vfostr[16] = "";

    rig_debug(RIG_DEBUG_VERBOSE, "%s called\n", __func__);

    ret = quisk_vfostr(rig, vfostr, sizeof(vfostr), RIG_VFO_A);

    if (ret != RIG_OK) { return ret; }

    SNPRINTF(cmd, sizeof(cmd), "R%s %s\n", vfostr, rig_strptrshift(rptr_shift));

    ret = quisk_transaction(rig, cmd, strlen(cmd), buf);

    if (ret > 0)
    {
        return -RIG_EPROTO;
    }
    else
    {
        return ret;
    }
}


static int quisk_get_rptr_shift(RIG *rig, vfo_t vfo,
                                rptr_shift_t *rptr_shift)
{
    int ret;
    char cmd[CMD_MAX];
    char buf[BUF_MAX];
    char vfostr[16] = "";

    rig_debug(RIG_DEBUG_VERBOSE, "%s called\n", __func__);

    ret = quisk_vfostr(rig, vfostr, sizeof(vfostr), RIG_VFO_A);

    if (ret != RIG_OK) { return ret; }

    SNPRINTF(cmd, sizeof(cmd), "r%s\n", vfostr);

    ret = quisk_transaction(rig, cmd, strlen(cmd), buf);

    if (ret <= 0)
    {
        return (ret < 0) ? ret : -RIG_EPROTO;
    }

    if (buf[ret - 1] == '\n') { buf[ret - 1] = '\0'; } /* chomp */

    *rptr_shift = rig_parse_rptr_shift(buf);

    return RIG_OK;
}


static int quisk_set_rptr_offs(RIG *rig, vfo_t vfo, shortfreq_t rptr_offs)
{
    int ret;
    char cmd[CMD_MAX];
    char buf[BUF_MAX];
    char vfostr[16] = "";

    rig_debug(RIG_DEBUG_VERBOSE, "%s called\n", __func__);

    ret = quisk_vfostr(rig, vfostr, sizeof(vfostr), RIG_VFO_A);

    if (ret != RIG_OK) { return ret; }

    SNPRINTF(cmd, sizeof(cmd), "O%s %ld\n", vfostr, rptr_offs);

    ret = quisk_transaction(rig, cmd, strlen(cmd), buf);

    if (ret > 0)
    {
        return -RIG_EPROTO;
    }
    else
    {
        return ret;
    }
}


static int quisk_get_rptr_offs(RIG *rig, vfo_t vfo, shortfreq_t *rptr_offs)
{
    int ret;
    char cmd[CMD_MAX];
    char buf[BUF_MAX];
    char vfostr[16] = "";

    rig_debug(RIG_DEBUG_VERBOSE, "%s called\n", __func__);

    ret = quisk_vfostr(rig, vfostr, sizeof(vfostr), RIG_VFO_A);

    if (ret != RIG_OK) { return ret; }

    SNPRINTF(cmd, sizeof(cmd), "o%s\n", vfostr);

    ret = quisk_transaction(rig, cmd, strlen(cmd), buf);

    if (ret <= 0)
    {
        return (ret < 0) ? ret : -RIG_EPROTO;
    }

    *rptr_offs = atoi(buf);

    return RIG_OK;
}


static int quisk_set_ctcss_tone(RIG *rig, vfo_t vfo, tone_t tone)
{
    int ret;
    char cmd[CMD_MAX];
    char buf[BUF_MAX];
    char vfostr[16] = "";

    rig_debug(RIG_DEBUG_VERBOSE, "%s called\n", __func__);

    ret = quisk_vfostr(rig, vfostr, sizeof(vfostr), RIG_VFO_A);

    if (ret != RIG_OK) { return ret; }

    SNPRINTF(cmd, sizeof(cmd), "C%s %u\n", vfostr, tone);

    ret = quisk_transaction(rig, cmd, strlen(cmd), buf);

    if (ret > 0)
    {
        return -RIG_EPROTO;
    }
    else
    {
        return ret;
    }
}


static int quisk_get_ctcss_tone(RIG *rig, vfo_t vfo, tone_t *tone)
{
    int ret;
    char cmd[CMD_MAX];
    char buf[BUF_MAX];
    char vfostr[16] = "";

    rig_debug(RIG_DEBUG_VERBOSE, "%s called\n", __func__);

    ret = quisk_vfostr(rig, vfostr, sizeof(vfostr), RIG_VFO_A);

    if (ret != RIG_OK) { return ret; }

    SNPRINTF(cmd, sizeof(cmd), "c%s\n", vfostr);

    ret = quisk_transaction(rig, cmd, strlen(cmd), buf);

    if (ret <= 0)
    {
        return (ret < 0) ? ret : -RIG_EPROTO;
    }

    *tone = atoi(buf);

    return RIG_OK;
}


static int quisk_set_dcs_code(RIG *rig, vfo_t vfo, tone_t code)
{
    int ret;
    char cmd[CMD_MAX];
    char buf[BUF_MAX];
    char vfostr[16] = "";

    rig_debug(RIG_DEBUG_VERBOSE, "%s called\n", __func__);

    ret = quisk_vfostr(rig, vfostr, sizeof(vfostr), RIG_VFO_A);

    if (ret != RIG_OK) { return ret; }

    SNPRINTF(cmd, sizeof(cmd), "D%s %u\n", vfostr, code);

    ret = quisk_transaction(rig, cmd, strlen(cmd), buf);

    if (ret > 0)
    {
        return -RIG_EPROTO;
    }
    else
    {
        return ret;
    }
}


static int quisk_get_dcs_code(RIG *rig, vfo_t vfo, tone_t *code)
{
    int ret;
    char cmd[CMD_MAX];
    char buf[BUF_MAX];
    char vfostr[16] = "";

    rig_debug(RIG_DEBUG_VERBOSE, "%s called\n", __func__);

    ret = quisk_vfostr(rig, vfostr, sizeof(vfostr), RIG_VFO_A);

    if (ret != RIG_OK) { return ret; }

    SNPRINTF(cmd, sizeof(cmd), "d%s\n", vfostr);

    ret = quisk_transaction(rig, cmd, strlen(cmd), buf);

    if (ret <= 0)
    {
        return (ret < 0) ? ret : -RIG_EPROTO;
    }

    *code = atoi(buf);

    return RIG_OK;
}


static int quisk_set_ctcss_sql(RIG *rig, vfo_t vfo, tone_t tone)
{
    int ret;
    char cmd[CMD_MAX];
    char buf[BUF_MAX];
    char vfostr[16] = "";

    rig_debug(RIG_DEBUG_VERBOSE, "%s called\n", __func__);

    ret = quisk_vfostr(rig, vfostr, sizeof(vfostr), RIG_VFO_A);

    if (ret != RIG_OK) { return ret; }

    SNPRINTF(cmd, sizeof(cmd), "\\set_ctcss_sql%s %u\n", vfostr, tone);

    ret = quisk_transaction(rig, cmd, strlen(cmd), buf);

    if (ret > 0)
    {
        return -RIG_EPROTO;
    }
    else
    {
        return ret;
    }
}


static int quisk_get_ctcss_sql(RIG *rig, vfo_t vfo, tone_t *tone)
{
    int ret;
    char cmd[CMD_MAX];
    char buf[BUF_MAX];
    char vfostr[16] = "";

    rig_debug(RIG_DEBUG_VERBOSE, "%s called\n", __func__);

    ret = quisk_vfostr(rig, vfostr, sizeof(vfostr), RIG_VFO_A);

    if (ret != RIG_OK) { return ret; }

    SNPRINTF(cmd, sizeof(cmd), "\\get_ctcss_sql%s\n", vfostr);

    ret = quisk_transaction(rig, cmd, strlen(cmd), buf);

    if (ret <= 0)
    {
        return (ret < 0) ? ret : -RIG_EPROTO;
    }

    *tone = atoi(buf);

    return RIG_OK;
}


static int quisk_set_dcs_sql(RIG *rig, vfo_t vfo, unsigned int code)
{
    int ret;
    char cmd[CMD_MAX];
    char buf[BUF_MAX];
    char vfostr[16] = "";

    rig_debug(RIG_DEBUG_VERBOSE, "%s called\n", __func__);

    ret = quisk_vfostr(rig, vfostr, sizeof(vfostr), RIG_VFO_A);

    if (ret != RIG_OK) { return ret; }

    SNPRINTF(cmd, sizeof(cmd), "\\set_dcs_sql%s %u\n", vfostr, code);

    ret = quisk_transaction(rig, cmd, strlen(cmd), buf);

    if (ret > 0)
    {
        return -RIG_EPROTO;
    }
    else
    {
        return ret;
    }
}

static int quisk_get_dcs_sql(RIG *rig, vfo_t vfo, unsigned int *code)
{
    int ret;
    char cmd[CMD_MAX];
    char buf[BUF_MAX];
    char vfostr[16] = "";

    rig_debug(RIG_DEBUG_VERBOSE, "%s called\n", __func__);

    ret = quisk_vfostr(rig, vfostr, sizeof(vfostr), RIG_VFO_A);

    if (ret != RIG_OK) { return ret; }

    SNPRINTF(cmd, sizeof(cmd), "\\get_dcs_sql%s\n", vfostr);

    ret = quisk_transaction(rig, cmd, strlen(cmd), buf);

    if (ret <= 0)
    {
        return (ret < 0) ? ret : -RIG_EPROTO;
    }

    *code = atoi(buf);

    return RIG_OK;
}


#if 0
static int quisk_set_split_freq(RIG *rig, vfo_t vfo, freq_t tx_freq)
{
    int ret;
    char cmd[CMD_MAX];
    char buf[BUF_MAX];
    char freqstr[32];
    char vfostr[16] = "";

    rig_debug(RIG_DEBUG_VERBOSE, "%s called\n", __func__);

    ret = quisk_vfostr(rig, vfostr, sizeof(vfostr), RIG_VFO_A);

    if (ret != RIG_OK) { return ret; }

    ret = rigctl_format_decimal(freqstr, sizeof(freqstr), "%"FREQFMT, tx_freq);

    if (ret != RIG_OK) { return ret; }

    SNPRINTF(cmd, sizeof(cmd), "I%s %s\n", vfostr, freqstr);

    ret = quisk_transaction(rig, cmd, strlen(cmd), buf);

    if (ret > 0)
    {
        return -RIG_EPROTO;
    }
    else
    {
        return ret;
    }
}


static int quisk_get_split_freq(RIG *rig, vfo_t vfo, freq_t *tx_freq)
{
    int ret;
    char cmd[CMD_MAX];
    char buf[BUF_MAX];
    char vfostr[16] = "";

    rig_debug(RIG_DEBUG_VERBOSE, "%s called\n", __func__);

    ret = quisk_vfostr(rig, vfostr, sizeof(vfostr), RIG_VFO_A);

    if (ret != RIG_OK) { return ret; }

    SNPRINTF(cmd, sizeof(cmd), "i%s\n", vfostr);

    ret = quisk_transaction(rig, cmd, strlen(cmd), buf);

    if (ret <= 0)
    {
        return (ret < 0) ? ret : -RIG_EPROTO;
    }

    ret = rigctl_parse_double(buf, RIGCTL_DECIMAL_DOT_ONLY, tx_freq);

    if (ret != RIG_OK)
    {
        return -RIG_EPROTO;
    }

    return RIG_OK;
}

static int quisk_set_split_mode(RIG *rig, vfo_t vfo, rmode_t tx_mode,
                                pbwidth_t tx_width)
{
    int ret;
    char cmd[CMD_MAX];
    char buf[BUF_MAX];
    char vfostr[16] = "";

    rig_debug(RIG_DEBUG_VERBOSE, "%s called\n", __func__);

    ret = quisk_vfostr(rig, vfostr, sizeof(vfostr), RIG_VFO_A);

    if (ret != RIG_OK) { return ret; }

    SNPRINTF(cmd, sizeof(cmd), "X%s %s %li\n",
             vfostr, rig_strrmode(tx_mode), tx_width);

    ret = quisk_transaction(rig, cmd, strlen(cmd), buf);

    if (ret > 0)
    {
        return -RIG_EPROTO;
    }
    else
    {
        return ret;
    }
}

static int quisk_get_split_mode(RIG *rig, vfo_t vfo, rmode_t *tx_mode,
                                pbwidth_t *tx_width)
{
    int ret;
    char cmd[CMD_MAX];
    char buf[BUF_MAX];
    char vfostr[16] = "";

    rig_debug(RIG_DEBUG_VERBOSE, "%s called\n", __func__);

    ret = quisk_vfostr(rig, vfostr, sizeof(vfostr), RIG_VFO_A);

    if (ret != RIG_OK) { return ret; }

    SNPRINTF(cmd, sizeof(cmd), "x%s\n", vfostr);

    ret = quisk_transaction(rig, cmd, strlen(cmd), buf);

    if (ret <= 0)
    {
        return (ret < 0) ? ret : -RIG_EPROTO;
    }

    if (buf[ret - 1] == '\n') { buf[ret - 1] = '\0'; } /* chomp */

    *tx_mode = rig_parse_mode(buf);

    ret = read_string(RIGPORT(rig), (unsigned char *) buf, BUF_MAX, "\n", 1, 0, 1);

    if (ret <= 0)
    {
        return (ret < 0) ? ret : -RIG_EPROTO;
    }

    *tx_width = atoi(buf);

    return RIG_OK;
}

static int quisk_set_split_vfo(RIG *rig, vfo_t vfo, split_t split,
                               vfo_t tx_vfo)
{
    int ret;
    char cmd[CMD_MAX];
    char buf[BUF_MAX];
    char vfostr[16] = "";

    rig_debug(RIG_DEBUG_VERBOSE, "%s called vfo=%s, vfotx=%s, split=%d\n", __func__,
              rig_strvfo(vfo), rig_strvfo(tx_vfo), split);

    ret = quisk_vfostr(rig, vfostr, sizeof(vfostr), RIG_VFO_A);

    if (ret != RIG_OK) { return ret; }

    SNPRINTF(cmd, sizeof(cmd), "S%s %d %s\n", vfostr, split, rig_strvfo(tx_vfo));

    ret = quisk_transaction(rig, cmd, strlen(cmd), buf);

    if (ret > 0)
    {
        return -RIG_EPROTO;
    }
    else
    {
        return ret;
    }
}


static int quisk_get_split_vfo(RIG *rig, vfo_t vfo, split_t *split,
                               vfo_t *tx_vfo)
{
    int ret;
    char cmd[CMD_MAX];
    char buf[BUF_MAX];
    char vfostr[16] = "";

    rig_debug(RIG_DEBUG_VERBOSE, "%s called\n", __func__);

    ret = quisk_vfostr(rig, vfostr, sizeof(vfostr), RIG_VFO_A);

    if (ret != RIG_OK) { return ret; }

    SNPRINTF(cmd, sizeof(cmd), "s%s\n", vfostr);

    ret = quisk_transaction(rig, cmd, strlen(cmd), buf);

    if (ret <= 0)
    {
        return (ret < 0) ? ret : -RIG_EPROTO;
    }

    *split = atoi(buf);

    ret = read_string(RIGPORT(rig), (unsigned char *) buf, BUF_MAX, "\n", 1, 0, 1);

    if (ret <= 0)
    {
        return (ret < 0) ? ret : -RIG_EPROTO;
    }


    if (buf[ret - 1] == '\n') { buf[ret - 1] = '\0'; } /* chomp */

    *tx_vfo = rig_parse_vfo(buf);

    return RIG_OK;
}
#endif

static int quisk_set_rit(RIG *rig, vfo_t vfo, shortfreq_t rit)
{
    int ret;
    char cmd[CMD_MAX];
    char buf[BUF_MAX];
    char vfostr[16] = "";

    rig_debug(RIG_DEBUG_VERBOSE, "%s called\n", __func__);

    ret = quisk_vfostr(rig, vfostr, sizeof(vfostr), vfo);

    if (ret != RIG_OK) { return ret; }

    SNPRINTF(cmd, sizeof(cmd), "J%s %ld\n", vfostr, rit);

    ret = quisk_transaction(rig, cmd, strlen(cmd), buf);

    if (ret > 0)
    {
        return -RIG_EPROTO;
    }
    else
    {
        return ret;
    }
}


static int quisk_get_rit(RIG *rig, vfo_t vfo, shortfreq_t *rit)
{
    int ret;
    char cmd[CMD_MAX];
    char buf[BUF_MAX];
    char vfostr[16] = "";

    rig_debug(RIG_DEBUG_VERBOSE, "%s called\n", __func__);

    ret = quisk_vfostr(rig, vfostr, sizeof(vfostr), vfo);

    if (ret != RIG_OK) { return ret; }

    SNPRINTF(cmd, sizeof(cmd), "j%s\n", vfostr);

    ret = quisk_transaction(rig, cmd, strlen(cmd), buf);

    if (ret <= 0)
    {
        return (ret < 0) ? ret : -RIG_EPROTO;
    }

    *rit = atoi(buf);

    return RIG_OK;
}


#if 0
static int quisk_set_xit(RIG *rig, vfo_t vfo, shortfreq_t xit)
{
    int ret;
    char cmd[CMD_MAX];
    char buf[BUF_MAX];
    char vfostr[16] = "";

    rig_debug(RIG_DEBUG_VERBOSE, "%s called\n", __func__);

    ret = quisk_vfostr(rig, vfostr, sizeof(vfostr), vfo);

    if (ret != RIG_OK) { return ret; }

    SNPRINTF(cmd, sizeof(cmd), "Z%s %ld\n", vfostr, xit);

    ret = quisk_transaction(rig, cmd, strlen(cmd), buf);

    if (ret > 0)
    {
        return -RIG_EPROTO;
    }
    else
    {
        return ret;
    }
}


static int quisk_get_xit(RIG *rig, vfo_t vfo, shortfreq_t *xit)
{
    int ret;
    char cmd[CMD_MAX];
    char buf[BUF_MAX];
    char vfostr[16] = "";

    rig_debug(RIG_DEBUG_VERBOSE, "%s called\n", __func__);

    ret = quisk_vfostr(rig, vfostr, sizeof(vfostr), vfo);

    if (ret != RIG_OK) { return ret; }

    SNPRINTF(cmd, sizeof(cmd), "z%s\n", vfostr);

    ret = quisk_transaction(rig, cmd, strlen(cmd), buf);

    if (ret <= 0)
    {
        return (ret < 0) ? ret : -RIG_EPROTO;
    }

    *xit = atoi(buf);

    return RIG_OK;
}
#endif


#if 0
static int quisk_set_ts(RIG *rig, vfo_t vfo, shortfreq_t ts)
{
    int ret;
    char cmd[CMD_MAX];
    char buf[BUF_MAX];
    char vfostr[16] = "";

    rig_debug(RIG_DEBUG_VERBOSE, "%s called\n", __func__);

    ret = quisk_vfostr(rig, vfostr, sizeof(vfostr), RIG_VFO_A);

    if (ret != RIG_OK) { return ret; }

    SNPRINTF(cmd, sizeof(cmd), "N%s %ld\n", vfostr, ts);

    ret = quisk_transaction(rig, cmd, strlen(cmd), buf);

    if (ret > 0)
    {
        return -RIG_EPROTO;
    }
    else
    {
        return ret;
    }
}


static int quisk_get_ts(RIG *rig, vfo_t vfo, shortfreq_t *ts)
{
    int ret;
    char cmd[CMD_MAX];
    char buf[BUF_MAX];
    char vfostr[16] = "";

    rig_debug(RIG_DEBUG_VERBOSE, "%s called\n", __func__);

    ret = quisk_vfostr(rig, vfostr, sizeof(vfostr), RIG_VFO_A);

    if (ret != RIG_OK) { return ret; }

    SNPRINTF(cmd, sizeof(cmd), "n%s\n", vfostr);

    ret = quisk_transaction(rig, cmd, strlen(cmd), buf);

    if (ret <= 0)
    {
        return (ret < 0) ? ret : -RIG_EPROTO;
    }

    *ts = atoi(buf);

    return RIG_OK;
}
#endif


static int quisk_set_func(RIG *rig, vfo_t vfo, setting_t func, int status)
{
    int ret;
    char cmd[CMD_MAX];
    char buf[BUF_MAX];
    char vfostr[16] = "";

    rig_debug(RIG_DEBUG_VERBOSE, "%s called\n", __func__);

    ret = quisk_vfostr(rig, vfostr, sizeof(vfostr), vfo);

    if (ret != RIG_OK) { return ret; }

    SNPRINTF(cmd, sizeof(cmd), "U%s %s %i\n", vfostr, rig_strfunc(func), status);

    ret = quisk_transaction(rig, cmd, strlen(cmd), buf);

    if (ret > 0)
    {
        return -RIG_EPROTO;
    }
    else
    {
        return ret;
    }
}


static int quisk_get_func(RIG *rig, vfo_t vfo, setting_t func, int *status)
{
    int ret;
    char cmd[CMD_MAX];
    char buf[BUF_MAX];
    char vfostr[16] = "";

    rig_debug(RIG_DEBUG_VERBOSE, "%s called\n", __func__);

    ret = quisk_vfostr(rig, vfostr, sizeof(vfostr), vfo);

    if (ret != RIG_OK) { return ret; }

    if (strlen(rig_strfunc(func)) == 0) { return -RIG_ENAVAIL; }

    SNPRINTF(cmd, sizeof(cmd), "u%s %s\n", vfostr, rig_strfunc(func));

    ret = quisk_transaction(rig, cmd, strlen(cmd), buf);

    if (ret <= 0)
    {
        return (ret < 0) ? ret : -RIG_EPROTO;
    }

    *status = atoi(buf);

    return RIG_OK;
}


static int quisk_set_level(RIG *rig, vfo_t vfo, setting_t level,
                           value_t val)
{
    int ret;
    char cmd[CMD_MAX];
    char buf[BUF_MAX];
    char lstr[32];
    char vfostr[16] = "";

    rig_debug(RIG_DEBUG_VERBOSE, "%s called\n", __func__);

    if (RIG_LEVEL_IS_FLOAT(level))
    {
        ret = rigctl_format_decimal(lstr, sizeof(lstr), "%f", val.f);

        if (ret != RIG_OK) { return ret; }
    }
    else
    {
        SNPRINTF(lstr, sizeof(lstr), "%d", val.i);
    }

    ret = quisk_vfostr(rig, vfostr, sizeof(vfostr), vfo);

    if (ret != RIG_OK) { return ret; }

    SNPRINTF(cmd, sizeof(cmd), "L%s %s %s\n", vfostr, rig_strlevel(level),
             lstr);

    ret = quisk_transaction(rig, cmd, strlen(cmd), buf);

    if (ret > 0)
    {
        return -RIG_EPROTO;
    }
    else
    {
        return ret;
    }

}


static int quisk_get_level(RIG *rig, vfo_t vfo, setting_t level,
                           value_t *val)
{
    int ret;
    char cmd[CMD_MAX];
    char buf[BUF_MAX];
    char vfostr[16] = "";

    rig_debug(RIG_DEBUG_VERBOSE, "%s called\n", __func__);

    ret = quisk_vfostr(rig, vfostr, sizeof(vfostr), vfo);

    if (ret != RIG_OK) { return ret; }

    SNPRINTF(cmd, sizeof(cmd), "l%s %s\n", vfostr, rig_strlevel(level));

    ret = quisk_transaction(rig, cmd, strlen(cmd), buf);

    if (ret <= 0)
    {
        return (ret < 0) ? ret : -RIG_EPROTO;
    }

    if (RIG_LEVEL_IS_FLOAT(level))
    {
        ret = rigctl_parse_float(buf, RIGCTL_DECIMAL_DOT_ONLY, &val->f);

        if (ret != RIG_OK)
        {
            return -RIG_EPROTO;
        }
    }
    else
    {
        val->i = atoi(buf);
    }

    return RIG_OK;
}


#if 0
static int quisk_set_powerstat(RIG *rig, powerstat_t status)
{
    int ret;
    char cmd[CMD_MAX];
    char buf[BUF_MAX];

    rig_debug(RIG_DEBUG_VERBOSE, "%s called\n", __func__);

    SNPRINTF(cmd, sizeof(cmd), "\\set_powerstat %d\n", status);

    ret = quisk_transaction(rig, cmd, strlen(cmd), buf);

    if (ret > 0)
    {
        return -RIG_EPROTO;
    }
    else
    {
        return ret;
    }
}


static int quisk_get_powerstat(RIG *rig, powerstat_t *status)
{
    int ret;
    char cmd[CMD_MAX];
    char buf[BUF_MAX];

    rig_debug(RIG_DEBUG_VERBOSE, "%s called\n", __func__);

    SNPRINTF(cmd, sizeof(cmd), "\\get_powerstat\n");

    ret = quisk_transaction(rig, cmd, strlen(cmd), buf);

    if (ret > 0)
    {
        int offset = 0;

        // see if there is a RPRT answer to make SDR++ happy
        if (strstr(buf, "RPRT")) { offset = 4; }

        *status = atoi(&buf[offset]);
    }
    else
    {
        // was causing problems with sdr++ since it does not have PS command
        // a return of 1 should indicate there is no powerstat command available
        // so we fake the ON status
        // also a problem with Flex 6xxx and Log4OM not working due to lack of PS command
        if (ret != -RIG_ETIMEOUT)
        {
            rig_debug(RIG_DEBUG_VERBOSE,
                      "%s: PS command failed (ret=%d) so returning RIG_POWER_ON\n", __func__, ret);
            *status = RIG_POWER_ON;
        }
        else
        {
            rig_debug(RIG_DEBUG_VERBOSE,
                      "%s: PS command failed (ret=%d) so returning RIG_POWER_OFF\n", __func__, ret);
            *status = RIG_POWER_OFF;
        }
    }

    return RIG_OK; // always return RIG_OK
}
#endif


static int quisk_set_parm(RIG *rig, setting_t parm, value_t val)
{
    int ret;
    char cmd[CMD_MAX];
    char buf[BUF_MAX];
    char pstr[32];

    rig_debug(RIG_DEBUG_VERBOSE, "%s called\n", __func__);

    if (RIG_PARM_IS_FLOAT(parm))
    {
        ret = rigctl_format_decimal(pstr, sizeof(pstr), "%f", val.f);

        if (ret != RIG_OK) { return ret; }
    }
    else
    {
        SNPRINTF(pstr, sizeof(pstr), "%d", val.i);
    }

    SNPRINTF(cmd, sizeof(cmd), "P %s %s\n", rig_strparm(parm), pstr);

    ret = quisk_transaction(rig, cmd, strlen(cmd), buf);

    if (ret > 0)
    {
        return -RIG_EPROTO;
    }
    else
    {
        return ret;
    }
}


static int quisk_get_parm(RIG *rig, setting_t parm, value_t *val)
{
    int ret;
    char cmd[CMD_MAX];
    char buf[BUF_MAX];

    rig_debug(RIG_DEBUG_VERBOSE, "%s called\n", __func__);

    SNPRINTF(cmd, sizeof(cmd), "p %s\n", rig_strparm(parm));

    ret = quisk_transaction(rig, cmd, strlen(cmd), buf);

    if (ret <= 0)
    {
        return (ret < 0) ? ret : -RIG_EPROTO;
    }

    if (RIG_PARM_IS_FLOAT(parm))
    {
        ret = rigctl_parse_float(buf, RIGCTL_DECIMAL_DOT_ONLY, &val->f);

        if (ret != RIG_OK)
        {
            return -RIG_EPROTO;
        }
    }
    else
    {
        val->i = atoi(buf);
    }

    return RIG_OK;
}


#if 0
static int quisk_set_ant(RIG *rig, vfo_t vfo, ant_t ant, value_t option)
{
    int ret;
    char cmd[CMD_MAX];
    char buf[BUF_MAX];
    char vfostr[16] = "";
    int i_ant = 0;

    rig_debug(RIG_DEBUG_VERBOSE, "%s called, ant=0x%02x, option=%d\n", __func__,
              ant, option.i);

    switch (ant)
    {
    case RIG_ANT_1: i_ant = 0; break;

    case RIG_ANT_2: i_ant = 1; break;

    case RIG_ANT_3: i_ant = 2; break;

    case RIG_ANT_4: i_ant = 3; break;

    default:
        rig_debug(RIG_DEBUG_ERR, "%s: more than 4 antennas? ant=0x%02x\n", __func__,
                  ant);
    }

    ret = quisk_vfostr(rig, vfostr, sizeof(vfostr), vfo);

    if (ret != RIG_OK) { return ret; }

    SNPRINTF(cmd, sizeof(cmd), "Y%s %d %d\n", vfostr, i_ant, option.i);

    ret = quisk_transaction(rig, cmd, strlen(cmd), buf);

    if (ret > 0)
    {
        return -RIG_EPROTO;
    }
    else
    {
        return ret;
    }
}


static int quisk_get_ant(RIG *rig, vfo_t vfo, ant_t ant, value_t *option,
                         ant_t *ant_curr, ant_t *ant_tx, ant_t *ant_rx)
{
    int ret;
    char cmd[CMD_MAX];
    char buf[BUF_MAX];
    char vfostr[16] = "";

    rig_debug(RIG_DEBUG_VERBOSE, "%s called\n", __func__);

    ret = quisk_vfostr(rig, vfostr, sizeof(vfostr), vfo);

    if (ret != RIG_OK) { return ret; }

    if (ant == RIG_ANT_CURR)
    {
        SNPRINTF(cmd, sizeof(cmd), "y%s\n", vfostr);
    }
    else
    {
        SNPRINTF(cmd, sizeof(cmd), "y%s %u\n", vfostr, ant);
    }

    ret = quisk_transaction(rig, cmd, strlen(cmd), buf);

    if (ret <= 0)
    {
        return (ret < 0) ? ret : -RIG_EPROTO;
    }

    rig_debug(RIG_DEBUG_TRACE, "%s: buf='%s'\n", __func__, buf);
    ret = sscanf(buf, "%u\n", ant_curr);

    if (ret != 1)
    {
        rig_debug(RIG_DEBUG_ERR, "%s: expected 1 ant integer in '%s', got %d\n",
                  __func__, buf,
                  ret);
    }

    if (ant != RIG_ANT_CURR)
    {
        ret = sscanf(buf, "%d\n", &option->i);
    }

    if (ret != 1)
    {
        rig_debug(RIG_DEBUG_ERR, "%s: expected 1 option integer in '%s', got %d\n",
                  __func__, buf,
                  ret);
    }

    ret = read_string(RIGPORT(rig), (unsigned char *) buf, BUF_MAX, "\n", 1, 0, 1);

    if (ret <= 0)
    {
        return (ret < 0) ? ret : -RIG_EPROTO;
    }

    ret = sscanf(buf, "%d\n", &(option->i));

    if (ret != 1)
    {
        rig_debug(RIG_DEBUG_ERR, "%s: expected 1 option integer in '%s', got %d\n",
                  __func__, buf,
                  ret);
    }


    return RIG_OK;
}


static int quisk_set_bank(RIG *rig, vfo_t vfo, int bank)
{
    int ret;
    char cmd[CMD_MAX];
    char buf[BUF_MAX];

    rig_debug(RIG_DEBUG_VERBOSE, "%s called\n", __func__);

    SNPRINTF(cmd, sizeof(cmd), "B %d\n", bank);

    ret = quisk_transaction(rig, cmd, strlen(cmd), buf);

    if (ret > 0)
    {
        return -RIG_EPROTO;
    }
    else
    {
        return ret;
    }
}


static int quisk_set_mem(RIG *rig, vfo_t vfo, int ch)
{
    int ret;
    char cmd[CMD_MAX];
    char buf[BUF_MAX];
    char vfostr[16] = "";

    rig_debug(RIG_DEBUG_VERBOSE, "%s called\n", __func__);

    ret = quisk_vfostr(rig, vfostr, sizeof(vfostr), vfo);

    if (ret != RIG_OK) { return ret; }

    SNPRINTF(cmd, sizeof(cmd), "E%s %d\n", vfostr, ch);

    ret = quisk_transaction(rig, cmd, strlen(cmd), buf);

    if (ret > 0)
    {
        return -RIG_EPROTO;
    }
    else
    {
        return ret;
    }
}


static int quisk_get_mem(RIG *rig, vfo_t vfo, int *ch)
{
    int ret;
    char cmd[CMD_MAX];
    char buf[BUF_MAX];
    char vfostr[16] = "";

    rig_debug(RIG_DEBUG_VERBOSE, "%s called\n", __func__);

    ret = quisk_vfostr(rig, vfostr, sizeof(vfostr), vfo);

    if (ret != RIG_OK) { return ret; }

    SNPRINTF(cmd, sizeof(cmd), "e %s\n", vfostr);

    ret = quisk_transaction(rig, cmd, strlen(cmd), buf);

    if (ret <= 0)
    {
        return (ret < 0) ? ret : -RIG_EPROTO;
    }

    *ch = atoi(buf);

    return RIG_OK;
}

static int quisk_scan(RIG *rig, vfo_t vfo, scan_t scan, int ch)
{
    int ret;
    char cmd[CMD_MAX];
    char buf[BUF_MAX];

    rig_debug(RIG_DEBUG_VERBOSE, "%s called\n", __func__);

    SNPRINTF(cmd, sizeof(cmd), "g %s %d\n", rig_strscan(scan), ch);

    ret = quisk_transaction(rig, cmd, strlen(cmd), buf);

    if (ret > 0)
    {
        return -RIG_EPROTO;
    }
    else
    {
        return ret;
    }
}
#endif

#if 0
static int quisk_vfo_op(RIG *rig, vfo_t vfo, vfo_op_t op)
{
    int ret;
    char cmd[CMD_MAX];
    char buf[BUF_MAX];
    char vfostr[16] = "";

    rig_debug(RIG_DEBUG_VERBOSE, "%s called\n", __func__);

    ret = quisk_vfostr(rig, vfostr, sizeof(vfostr), vfo);

    if (ret != RIG_OK) { return ret; }

    SNPRINTF(cmd, sizeof(cmd), "G%s %s\n", vfostr, rig_strvfop(op));

    ret = quisk_transaction(rig, cmd, strlen(cmd), buf);

    if (ret > 0)
    {
        return -RIG_EPROTO;
    }
    else
    {
        return ret;
    }
}
#endif

static const char *quisk_get_info(RIG *rig)
{
    int ret;
    char cmd[CMD_MAX];
    static char buf[BUF_MAX];

    rig_debug(RIG_DEBUG_VERBOSE, "%s called\n", __func__);

    SNPRINTF(cmd, sizeof(cmd), "_\n");

    ret = quisk_transaction(rig, cmd, strlen(cmd), buf);

    if (ret < 0)
    {
        return NULL;
    }

    buf [ret] = '\0';

    return buf;
}



#if 0
static int quisk_send_dtmf(RIG *rig, vfo_t vfo, const char *digits)
{
    int ret, len;
    char *cmdp, cmd[] = "\\send_dtmf ";
    char buf[BUF_MAX];

    rig_debug(RIG_DEBUG_VERBOSE, "%s called\n", __func__);

    // allocate memory for size of (cmd + digits + \n + \0)
    len = strlen(cmd) + strlen(digits) + 2;
    cmdp = calloc(1, len);

    if (cmdp == NULL)
    {
        return -RIG_ENOMEM;
    }

    SNPRINTF(cmdp, len, "%s%s\n", cmd, digits);

    ret = quisk_transaction(rig, cmdp, strlen(cmdp), buf);
    free(cmdp);

    if (ret > 0)
    {
        return -RIG_EPROTO;
    }
    else
    {
        return ret;
    }
}
#endif

#if 0
static int quisk_recv_dtmf(RIG *rig, vfo_t vfo, char *digits, int *length)
{
    int ret;
    char cmd[CMD_MAX];
    static char buf[BUF_MAX];

    rig_debug(RIG_DEBUG_VERBOSE, "%s called\n", __func__);

    SNPRINTF(cmd, sizeof(cmd), "\\recv_dtmf\n");

    ret = quisk_transaction(rig, cmd, strlen(cmd), buf);

    if (ret <= 0)
    {
        return (ret < 0) ? ret : -RIG_EPROTO;
    }

    if (ret > *length)
    {
        ret = *length;
    }

    strncpy(digits, buf, ret);
    *length = ret;
    digits [ret] = '\0';

    return RIG_OK;
}
#endif

#if 0
static int quisk_send_voice_mem(RIG *rig, vfo_t vfo, int ch)
{
    int ret;
    char cmd[CMD_MAX];
    char buf[BUF_MAX];

    rig_debug(RIG_DEBUG_VERBOSE, "%s called\n", __func__);

    SNPRINTF(cmd, sizeof(cmd), "\\send_voice_mem %d\n", ch);

    ret = quisk_transaction(rig, cmd, strlen(cmd), buf);

    if (ret > 0)
    {
        return -RIG_EPROTO;
    }
    else
    {
        return ret;
    }
}
#endif

#if 0
static int quisk_send_morse(RIG *rig, vfo_t vfo, const char *msg)
{
    int ret, len;
    char *cmdp, cmd[] = "\\send_morse ";
    char buf[BUF_MAX];

    rig_debug(RIG_DEBUG_VERBOSE, "%s called\n", __func__);

    // allocate memory for size of (cmd + msg + \n + \0)
    len = strlen(cmd) + strlen(msg) + 2;
    cmdp = calloc(1, len);

    if (cmdp == NULL)
    {
        return -RIG_ENOMEM;
    }

    SNPRINTF(cmdp, len, "%s%s\n", cmd, msg);

    ret = quisk_transaction(rig, cmdp, strlen(cmdp), buf);
    free(cmdp);

    if (ret > 0)
    {
        return -RIG_EPROTO;
    }
    else
    {
        return ret;
    }
}

static int quisk_stop_morse(RIG *rig, vfo_t vfo)
{
    int ret;
    char cmd[] = "\\stop_morse\n";
    char buf[BUF_MAX];

    rig_debug(RIG_DEBUG_VERBOSE, "%s called\n", __func__);

    ret = quisk_transaction(rig, cmd, strlen(cmd), buf);

    if (ret > 0)
    {
        return -RIG_EPROTO;
    }
    else
    {
        return ret;
    }
}
#endif

static int quisk_set_vfo_opt(RIG *rig, int status)
{
    char cmdbuf[32];
    char buf[BUF_MAX];
    int ret;

    SNPRINTF(cmdbuf, sizeof(cmdbuf), "\\set_vfo_opt %d\n", status);
    ret = quisk_transaction(rig, cmdbuf, strlen(cmdbuf), buf);

    if (ret > 0)
    {
        return -RIG_EPROTO;
    }

    STATE(rig)->vfo_opt = status;
    return RIG_OK;
}

#if 0 // for the futurem -- would have to poll to get the pushed data
static int quisk_set_trn(RIG *rig, int trn)
{
    char cmdbuf[32];
    char buf[BUF_MAX];
    int ret;

    SNPRINTF(cmdbuf, sizeof(cmdbuf), "\\set_trn %s\n", trn ? "ON" : "OFF");
    ret = quisk_transaction(rig, cmdbuf, strlen(cmdbuf), buf);

    if (ret < 0)
    {
        return -RIG_EPROTO;
    }

    return RIG_OK;
}


static int quisk_get_trn(RIG *rig, int *trn)
{
    char cmdbuf[32];
    char buf[BUF_MAX];
    int ret;

    ENTERFUNC;
    SNPRINTF(cmdbuf, sizeof(cmdbuf), "\\get_trn\n");
    ret = quisk_transaction(rig, cmdbuf, strlen(cmdbuf), buf);

    if (ret <= 0)
    {
        RETURNFUNC(-RIG_EPROTO);
    }

    if (strstr(buf, "OFF")) { *trn = RIG_TRN_OFF; }
    else if (strstr(buf, "RIG")) { *trn = RIG_TRN_RIG; }
    else if (strstr(buf, "POLL")) { *trn = RIG_TRN_POLL; }
    else
    {
        rig_debug(RIG_DEBUG_ERR, "%s: Expected OFF, RIG, or POLL, got '%s'\n", __func__,
                  buf);
        ret = -RIG_EINVAL;
    }

    RETURNFUNC(ret);
}
#endif

static int quisk_mW2power(RIG *rig, float *power, unsigned int mwpower,
                          freq_t freq, rmode_t mode)
{
    char cmdbuf[CMD_MAX];
    char buf[BUF_MAX];
    char freqstr[32];
    int ret;

    ENTERFUNC;

    ret = rigctl_format_decimal(freqstr, sizeof(freqstr), "%.0f", freq);

    if (ret != RIG_OK)
    {
        RETURNFUNC(ret);
    }

    SNPRINTF(cmdbuf, sizeof(cmdbuf), "\\mW2power %u %s %s\n", mwpower, freqstr,
             rig_strrmode(mode));
    ret = quisk_transaction(rig, cmdbuf, strlen(cmdbuf), buf);

    if (ret <= 0)
    {
        RETURNFUNC(-RIG_EPROTO);
    }

    ret = rigctl_parse_float(buf, RIGCTL_DECIMAL_DOT_ONLY, power);

    if (ret != RIG_OK)
    {
        RETURNFUNC(-RIG_EPROTO);
    }

    RETURNFUNC(RIG_OK);
}


static int quisk_power2mW(RIG *rig, unsigned int *mwpower, float power,
                          freq_t freq, rmode_t mode)
{
    char cmdbuf[64];
    char buf[BUF_MAX];
    char powerstr[32];
    char freqstr[32];
    int ret;

    ENTERFUNC;

    ret = rigctl_format_decimal(powerstr, sizeof(powerstr), "%.3f", power);

    if (ret != RIG_OK)
    {
        RETURNFUNC(ret);
    }

    ret = rigctl_format_decimal(freqstr, sizeof(freqstr), "%.0f", freq);

    if (ret != RIG_OK)
    {
        RETURNFUNC(ret);
    }

    SNPRINTF(cmdbuf, sizeof(cmdbuf), "\\power2mW %s %s %s\n", powerstr, freqstr,
             rig_strrmode(mode));
    ret = quisk_transaction(rig, cmdbuf, strlen(cmdbuf), buf);

    if (ret <= 0)
    {
        RETURNFUNC(-RIG_EPROTO);
    }

    ret = quisk_parse_unsigned_int(buf, mwpower);

    if (ret != RIG_OK)
    {
        RETURNFUNC(-RIG_EPROTO);
    }

    RETURNFUNC(RIG_OK);
}

int quisk_password(RIG *rig, const char *key1)
{
    char cmdbuf[256];
    char buf[BUF_MAX];
    int retval;

    ENTERFUNC;
    rig_debug(RIG_DEBUG_VERBOSE, "%s: submitting password\n", __func__);
    SNPRINTF(cmdbuf, sizeof(cmdbuf), "\\password %s\n", key1);
    retval = quisk_transaction_internal(rig, cmdbuf, strlen(cmdbuf), buf, 1);

    if (retval > RIG_OK) { retval = -RIG_EPROTO; }

    RETURNFUNC(retval);
}

#if 0
int quisk_set_lock_mode(RIG *rig, int lock)
{
    char cmdbuf[256];
    char buf[BUF_MAX];
    int ret;

    SNPRINTF(cmdbuf, sizeof(cmdbuf), "\\set_lock_mode %d\n", lock);

    ret = quisk_transaction(rig, cmdbuf, strlen(cmdbuf), buf);

    if (ret > 0)
    {
        return -RIG_EPROTO;
    }

    return (RIG_OK);
}
#endif

#if 0
int quisk_get_lock_mode(RIG *rig, int *lock)
{
    char cmdbuf[256];
    char buf[BUF_MAX];
    int ret;
    SNPRINTF(cmdbuf, sizeof(cmdbuf), "\\get_lock_mode\n");
    ret = quisk_transaction(rig, cmdbuf, strlen(cmdbuf), buf);

    if (ret == 0)
    {
        return -RIG_EPROTO;
    }

    sscanf(buf, "%d", lock);
    return (RIG_OK);
}
#endif

#if 0
int quisk_send_raw(RIG *rig, char *s)
{
    int ret;
    char buf[BUF_MAX];
    ret = quisk_transaction(rig, s, strlen(s), buf);
    return ret;
}
#endif

/*
 * Netrigctl rig capabilities.
 */

struct rig_caps quisk_caps =
{
    RIG_MODEL(RIG_MODEL_QUISK),
    .model_name =     "Quisk",
    .mfg_name =       "N2ADR James Ahlstrom",
    .version =        "20230709.0",
    .copyright =      "LGPL",
    .status =         RIG_STATUS_STABLE,
    .rig_type =       RIG_TYPE_OTHER,
    .targetable_vfo =      0,
    .ptt_type =       RIG_PTT_RIG,
    .dcd_type =       RIG_DCD_RIG,
    .port_type =      RIG_PORT_NETWORK,
    .timeout = 10000,  /* enough for the worst rig we have */
    .retry =   5,

    /* following fields updated in rig_state at opening time */
    .has_get_func =   RIG_FUNC_NONE,
    .has_set_func =   RIG_FUNC_NONE,
    .has_get_level =  RIG_LEVEL_NONE,
    .has_set_level =  RIG_LEVEL_NONE,
    .has_get_parm =    RIG_PARM_NONE,
    .has_set_parm =    RIG_PARM_NONE,

    .level_gran =      { },
    .ctcss_list =      NULL,
    .dcs_list =        NULL,
    .chan_list =   { },
    .transceive =     RIG_TRN_OFF,
    .attenuator =     { },
    .preamp =          { },
    .rx_range_list2 =  { RIG_FRNG_END, },
    .tx_range_list2 =  { RIG_FRNG_END, },
    .tuning_steps =  { },
    .filters =  { RIG_FLT_END, },
    .max_rit = 0,
    .max_xit = 0,
    .max_ifshift = 0,
    .priv =  NULL,

    .rig_init =     quisk_init,
    .rig_cleanup =  quisk_cleanup,
    .rig_open =     quisk_open,
    .rig_close =    quisk_close,

    .set_freq =     quisk_set_freq,
    .get_freq =     quisk_get_freq,
    .set_mode =     quisk_set_mode,
    .get_mode =     quisk_get_mode,
//    .set_vfo =      quisk_set_vfo,
//    .get_vfo =      quisk_get_vfo,

//    .set_powerstat =  quisk_set_powerstat,
//    .get_powerstat =  quisk_get_powerstat,
    .set_level =     quisk_set_level,
    .get_level =     quisk_get_level,
    .set_func =      quisk_set_func,
    .get_func =      quisk_get_func,
    .set_parm =      quisk_set_parm,
    .get_parm =      quisk_get_parm,

    .get_info =      quisk_get_info,


    .set_ptt =    quisk_set_ptt,
    .get_ptt =    quisk_get_ptt,
    .get_dcd =    quisk_get_dcd,
    .set_rptr_shift =     quisk_set_rptr_shift,
    .get_rptr_shift =     quisk_get_rptr_shift,
    .set_rptr_offs =  quisk_set_rptr_offs,
    .get_rptr_offs =  quisk_get_rptr_offs,
    .set_ctcss_tone =     quisk_set_ctcss_tone,
    .get_ctcss_tone =     quisk_get_ctcss_tone,
    .set_dcs_code =   quisk_set_dcs_code,
    .get_dcs_code =   quisk_get_dcs_code,
    .set_ctcss_sql =  quisk_set_ctcss_sql,
    .get_ctcss_sql =  quisk_get_ctcss_sql,
    .set_dcs_sql =    quisk_set_dcs_sql,
    .get_dcs_sql =    quisk_get_dcs_sql,
//    .set_split_freq =     quisk_set_split_freq,
//    .get_split_freq =     quisk_get_split_freq,
//    .set_split_mode =     quisk_set_split_mode,
//    .get_split_mode =     quisk_get_split_mode,
//    .set_split_vfo =  quisk_set_split_vfo,
//    .get_split_vfo =  quisk_get_split_vfo,
    .set_rit =    quisk_set_rit,
    .get_rit =    quisk_get_rit,
//    .set_xit =    quisk_set_xit,
//    .get_xit =    quisk_get_xit,
//    .set_ts =     quisk_set_ts,
//    .get_ts =     quisk_get_ts,
//    .set_ant =    quisk_set_ant,
//    .get_ant =    quisk_get_ant,
//    .set_bank =   quisk_set_bank,
//    .set_mem =    quisk_set_mem,
//    .get_mem =    quisk_get_mem,
//    .vfo_op =     quisk_vfo_op,
//    .scan =       quisk_scan,
//    .send_dtmf =  quisk_send_dtmf,
//    .recv_dtmf =  quisk_recv_dtmf,
//    .send_morse =  quisk_send_morse,
//    .send_voice_mem =  quisk_send_voice_mem,
//    .stop_morse =  quisk_stop_morse,
//    .set_channel =    quisk_set_channel,
//    .get_channel =    quisk_get_channel,
    .set_vfo_opt = quisk_set_vfo_opt,
    //.set_trn =    quisk_set_trn,
    //.get_trn =    quisk_get_trn,
    .power2mW =   quisk_power2mW,
    .mW2power =   quisk_mW2power,
    .password =   quisk_password,
//    .set_lock_mode = quisk_set_lock_mode,
//    .get_lock_mode = quisk_get_lock_mode,

    .hamlib_check_rig_caps = HAMLIB_CHECK_RIG_CAPS
};
