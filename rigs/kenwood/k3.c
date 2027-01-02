/*
 *  Hamlib Kenwood backend - Elecraft K3 description
 *  Copyright (c) 2002-2009 by Stephane Fillod
 *  Copyright (C) 2010,2011,2012,2013 by Nate Bargmann, n0nb@arrl.net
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
 *  See the file 'COPYING.LIB' in the main Hamlib distribution directory for
 *  the complete text of the GNU Lesser Public License version 2.1.
 *
 */
/* SPDX-License-Identifier: LGPL-2.1-or-later */

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <math.h>
#include <ctype.h>

#include "hamlib/rig.h"
#include "hamlib/port.h"

#include "idx_builtin.h"
#include "cache.h"
#include "kenwood.h"
#include "misc.h"
#include "iofunc.h"
#include "bandplan.h"
#include "elecraft.h"
#include "cal.h"

#define K3_MODES (RIG_MODE_CW|RIG_MODE_CWR|RIG_MODE_SSB|\
    RIG_MODE_RTTY|RIG_MODE_RTTYR|RIG_MODE_FM|RIG_MODE_AM|RIG_MODE_PKTUSB|\
    RIG_MODE_PKTLSB)

#define K3_FUNC_ALL (RIG_FUNC_NB|RIG_FUNC_VOX|RIG_FUNC_APF|\
    RIG_FUNC_DUAL_WATCH|RIG_FUNC_DIVERSITY|\
    RIG_FUNC_LOCK|RIG_FUNC_RIT|RIG_FUNC_XIT|RIG_FUNC_SEND_MORSE)

#define K4_FUNC_ALL (K3_FUNC_ALL|RIG_FUNC_MUTE)

#define K3_LEVEL_ALL (RIG_LEVEL_ATT|RIG_LEVEL_PREAMP|RIG_LEVEL_AGC|RIG_LEVEL_SQL|\
    RIG_LEVEL_STRENGTH|RIG_LEVEL_ALC|RIG_LEVEL_RFPOWER|RIG_LEVEL_KEYSPD|\
    RIG_LEVEL_AF|RIG_LEVEL_RF|RIG_LEVEL_MICGAIN|RIG_LEVEL_COMP|\
    RIG_LEVEL_NR|RIG_LEVEL_MONITOR_GAIN|RIG_LEVEL_RAWSTR|RIG_LEVEL_RFPOWER_METER|\
    RIG_LEVEL_RFPOWER_METER_WATTS|RIG_LEVEL_SWR)

#define K3_VFO (RIG_VFO_A|RIG_VFO_B)
#define K3_VFO_OP (RIG_OP_UP|RIG_OP_DOWN|RIG_OP_TUNE)

#define K3_ANTS (RIG_ANT_1|RIG_ANT_2)
#define K4_ANTS (RIG_ANT_1|RIG_ANT_2|RIG_ANT_3|RIG_ANT_4)
#define K4_QRP_MAX_MW 10000
#define K4_QRO_MAX_MW 110000

#define KX3_FUNC_ALL (RIG_FUNC_NB|RIG_FUNC_VOX|RIG_FUNC_APF|\
    RIG_FUNC_DUAL_WATCH|RIG_FUNC_LOCK|RIG_FUNC_RIT|RIG_FUNC_XIT)

#define KX3_LEVEL_ALL (RIG_LEVEL_ATT|RIG_LEVEL_PREAMP|RIG_LEVEL_AGC|RIG_LEVEL_SQL|\
    RIG_LEVEL_STRENGTH|RIG_LEVEL_RFPOWER|RIG_LEVEL_KEYSPD|\
    RIG_LEVEL_AF|RIG_LEVEL_RF|RIG_LEVEL_MICGAIN|RIG_LEVEL_COMP|\
    RIG_LEVEL_NR|RIG_LEVEL_MONITOR_GAIN|RIG_LEVEL_RAWSTR|RIG_LEVEL_RFPOWER_METER|\
    RIG_LEVEL_RFPOWER_METER_WATTS|RIG_LEVEL_SWR)

/*
 * Elecraft K3/K3S extra level definitions
 *
 * Token definitions for .cfgparams in rig_caps
 * See enum rig_conf_e and struct confparams in rig.h
 */
const struct confparams k3_ext_levels[] =
{
    {
        TOK_IF_FREQ, "ifctr", "IF freq", "IF center frequency",
        NULL, RIG_CONF_NUMERIC, { .n = { 0, 9990, 10 } }
    },
    {
        TOK_TX_STAT, "txst", "TX status", "TX status",
        NULL, RIG_CONF_CHECKBUTTON, { { } },
    },
    {
        TOK_RIT_CLR, "ritclr", "RIT clear", "RIT clear",
        NULL, RIG_CONF_BUTTON, { { } },
    },
    {
        TOK_ESSB, "essb", "ESSB", "Extended SSB frequency response",
        NULL, RIG_CONF_CHECKBUTTON, { { } },
    },
    {
        TOK_RX_ANT, "rx_ant", "RX ANT", "RX antenna",
        NULL, RIG_CONF_CHECKBUTTON, { { } },
    },
    {
        TOK_LINK_VFOS, "link_vfos", "Link VFOs", "Link VFOs",
        NULL, RIG_CONF_CHECKBUTTON, { { } },
    },
    {
        TOK_TX_METER, "tx_meter", "TX meter", "Transmit meter mode",
        NULL, RIG_CONF_COMBO, { .c = { .combostr = { "SWR", "ALC", NULL } } }
    },
    {
        TOK_IF_NB, "if_nb", "IF NB", "IF noise blanker level",
        NULL, RIG_CONF_NUMERIC, { .n = { 0, 21, 1 } },
    },
    { RIG_CONF_END, NULL, }
};

/*
 * Elecraft KX3/KX2 extra level definitions
 *
 * Token definitions for .cfgparams in rig_caps
 * See enum rig_conf_e and struct confparams in rig.h
 */
const struct confparams kx3_ext_levels[] =
{
    {
        TOK_TX_STAT, "txst", "TX status", "TX status",
        NULL, RIG_CONF_CHECKBUTTON, { { } },
    },
    {
        TOK_RIT_CLR, "ritclr", "RIT clear", "RIT clear",
        NULL, RIG_CONF_BUTTON, { { } },
    },
    {
        TOK_ESSB, "essb", "ESSB", "Extended SSB frequency response",
        NULL, RIG_CONF_CHECKBUTTON, { { } },
    },
    { RIG_CONF_END, NULL, }
};

/* kenwood_transaction() will add this to command strings
 * sent to the rig and remove it from strings returned from
 * the rig, so no need to append ';' manually to command strings.
 */
static struct kenwood_priv_caps k3_priv_caps  =
{
    .cmdtrm =  EOM_KEN,
};


/* K3 specific function declarations */
static int k3_set_freq(RIG *rig, vfo_t vfo, freq_t freq);
static int k3_set_data_mode(RIG *rig, vfo_t vfo, char md, char dt);
static int k3_get_split_vfo(RIG *rig, vfo_t vfo, split_t *split, vfo_t *tx_vfo);
static int k3_set_split_vfo(RIG *rig, vfo_t vfo, split_t split, vfo_t tx_vfo);
static int k3_set_split_freq_mode(RIG *rig, vfo_t vfo, freq_t tx_freq,
                                  rmode_t tx_mode, pbwidth_t tx_width);
static int k3_get_mode(RIG *rig, vfo_t vfo, rmode_t *mode, pbwidth_t *width);
static int k3_set_mode(RIG *rig, vfo_t vfo, rmode_t mode, pbwidth_t width);
static int k3_get_vfo(RIG *rig, vfo_t *vfo);
static int k3_get_dcd(RIG *rig, vfo_t vfo, dcd_t *dcd);
static int k3_set_vfo(RIG *rig, vfo_t vfo);
static int k3_set_ext_level(RIG *rig, vfo_t vfo, hamlib_token_t token,
                            value_t val);
static int k3_get_ext_level(RIG *rig, vfo_t vfo, hamlib_token_t token,
                            value_t *val);
static int k3_set_rit(RIG *rig, vfo_t vfo, shortfreq_t rit);
static int k3_set_xit(RIG *rig, vfo_t vfo, shortfreq_t rit);
static int k3_set_split_mode(RIG *rig, vfo_t vfo, rmode_t tx_mode,
                             pbwidth_t tx_width);
static int k3_get_split_mode(RIG *rig, vfo_t vfo, rmode_t *tx_mode,
                             pbwidth_t *tx_width);
static int k3_set_level(RIG *rig, vfo_t vfo, setting_t level, value_t val);
static int k3_get_level(RIG *rig, vfo_t vfo, setting_t level, value_t *val);
static int kx3_set_level(RIG *rig, vfo_t vfo, setting_t level, value_t val);
static int kx3_get_level(RIG *rig, vfo_t vfo, setting_t level, value_t *val);
static int k3_set_func(RIG *rig, vfo_t vfo, setting_t func, int status);
static int k3_get_func(RIG *rig, vfo_t vfo, setting_t func, int *status);
static int k3_vfo_op(RIG *rig, vfo_t vfo, vfo_op_t op);
static int k3_power2mW(RIG *rig, unsigned int *mwpower, float power,
                       freq_t freq,
                       rmode_t mode);
static int kx3_get_bar_graph_level(RIG *rig, float *level);
static int k3_send_voice_mem(RIG *rig, vfo_t vfo, int ch);
static int k3_stop_morse(RIG *rig, vfo_t vfo);

/* Private helper functions */
static int set_rit_xit(RIG *rig, shortfreq_t rit);
static int k3_set_nb_level(RIG *rig, float dsp_nb, float if_nb);
static int k3_get_nb_level(RIG *rig, float *dsp_nb, float *if_nb);
static int k3_get_bar_graph_level(RIG *rig, float *smeter, float *pwr,
                                  float *alc,
                                  int *mode_tx);
static int k4_get_bar_graph_level(RIG *rig, float *swr, int *alc_bars);

/* K4 functions */
static int k4_power2mW(RIG *rig, unsigned int *mwpower, float power,
                       freq_t freq, rmode_t mode);
static int k4_mW2power(RIG *rig, float *power, unsigned int mwpower,
                       freq_t freq, rmode_t mode);
static int k4_set_level(RIG *rig, vfo_t vfo, setting_t level, value_t val);
static int k4_get_level(RIG *rig, vfo_t vfo, setting_t level, value_t *val);
static int k4_set_freq(RIG *rig, vfo_t vfo, freq_t freq);
static int k4_set_split_freq_mode(RIG *rig, vfo_t vfo, freq_t freq,
                                  rmode_t mode, pbwidth_t width);
static int k4_set_split_mode(RIG *rig, vfo_t vfo, rmode_t mode,
                             pbwidth_t width);
static int k3_write_mode(RIG *rig, vfo_t vfo, rmode_t mode, pbwidth_t width,
                         int both_vfos);
static int k4_set_split_vfo(RIG *rig, vfo_t vfo, split_t split, vfo_t txvfo);
static int k4_get_split_vfo(RIG *rig, vfo_t vfo, split_t *split, vfo_t *txvfo);
static int k4_get_ptt(RIG *rig, vfo_t vfo, ptt_t *ptt);
static int k4_set_ptt(RIG *rig, vfo_t vfo, ptt_t ptt);
static int k4_stop_morse(RIG *rig, vfo_t vfo);

/*
 * K3 rig capabilities.
 * This kit can recognize a large subset of TS-570/K2 commands and has many
 * extensions of its own.  Extension backend functions to standard Kenwood
 * command are defined in elecraft.c (shared with K2) and in this file.
 *
 * Part of info comes from http://www.elecraft.com/K2_Manual_Download_Page.htm#K3
 * look for K3 Programmer's Reference PDF
 */
struct rig_caps k3_caps =
{
    RIG_MODEL(RIG_MODEL_K3),
    .model_name =       "K3",
    .mfg_name =     "Elecraft",
    .version =      BACKEND_VER ".31",
    .copyright =        "LGPL",
    .status =       RIG_STATUS_STABLE,
    .rig_type =     RIG_TYPE_TRANSCEIVER,
    .ptt_type =     RIG_PTT_RIG,
    .dcd_type =     RIG_DCD_RIG,
    .port_type =        RIG_PORT_SERIAL,
    .serial_rate_min =  4800,
    .serial_rate_max =  38400,
    .serial_data_bits = 8,
    .serial_stop_bits = 1,
    .serial_parity =    RIG_PARITY_NONE,
    .serial_handshake = RIG_HANDSHAKE_NONE,
    .write_delay =      0,  /* Timing between bytes */
    .post_write_delay = 10,  /* Timing between command strings */
    .timeout =      1000,   /* FA and FB make take up to 500 ms on band change */
    .retry =        5,

    .has_get_func =     K3_FUNC_ALL,
    .has_set_func =     K3_FUNC_ALL,
    .has_get_level =    K3_LEVEL_ALL,
    .has_set_level =    RIG_LEVEL_SET(K3_LEVEL_ALL),
    .has_get_parm =     RIG_PARM_NONE,
    .has_set_parm =     RIG_PARM_NONE,  /* FIXME: parms */
    .level_gran = {
        // cppcheck-suppress *
#include "level_gran_elecraft.h"
    },
    .parm_gran =        {},
    .extlevels =        k3_ext_levels,
    .extparms =     kenwood_cfg_params,
    .preamp =       { 1, RIG_DBLST_END, },
    .attenuator =       { 10, RIG_DBLST_END, },
    .max_rit =      Hz(9990),
    .max_xit =      Hz(9990),
    .max_ifshift =      Hz(0),
    .vfo_ops =      K3_VFO_OP,
    .targetable_vfo =   RIG_TARGETABLE_FREQ | RIG_TARGETABLE_MODE,
    .transceive =       RIG_TRN_RIG,
    .bank_qty =     0,
    .chan_desc_sz =     0,

    .chan_list =    {
        {   1, 4, RIG_MTYPE_VOICE },
        {   1, 4, RIG_MTYPE_MORSE },
        RIG_CHAN_END
    },

    .rx_range_list1 =  {
        {kHz(500), MHz(30), K3_MODES, -1, -1, K3_VFO, K3_ANTS},
        { MHz(48), MHz(54), K3_MODES, -1, - 1, K3_VFO, K3_ANTS},
        RIG_FRNG_END,
    }, /* rx range */
    .tx_range_list1 =  {
        FRQ_RNG_HF(1, K3_MODES, mW(10), W(10), K3_VFO, K3_ANTS),
        FRQ_RNG_6m(1, K3_MODES, mW(10), W(10), K3_VFO, K3_ANTS),
        RIG_FRNG_END,
    }, /* tx range */

    .rx_range_list2 =  {
        {kHz(500), MHz(30), K3_MODES, -1, -1, K3_VFO, K3_ANTS},
        { MHz(48), MHz(54), K3_MODES, -1, -1, K3_VFO, K3_ANTS},
        RIG_FRNG_END,
    }, /* rx range */
    .tx_range_list2 =  {
        FRQ_RNG_HF(2, K3_MODES, mW(10), W(10), K3_VFO, K3_ANTS),
        FRQ_RNG_6m(2, K3_MODES, mW(10), W(10), K3_VFO, K3_ANTS),
        RIG_FRNG_END,
    }, /* tx range */
    .tuning_steps =  {
        {K3_MODES, 1},
        RIG_TS_END,
    },

    /* mode/filter list, remember: order matters! */
    /* Values are arbitrary based on common K3 filter options. */
    .filters =  {
        {RIG_MODE_SSB, kHz(2.7)},
        {RIG_MODE_SSB, kHz(2.8)},
        {RIG_MODE_SSB, kHz(1.8)},
        {RIG_MODE_SSB, kHz(2.4)},
        {RIG_MODE_SSB, RIG_FLT_ANY},
        {RIG_MODE_CW | RIG_MODE_CWR, kHz(1)},
        {RIG_MODE_CW | RIG_MODE_CWR, kHz(2.8)},
        {RIG_MODE_CW | RIG_MODE_CWR, Hz(50)},
        {RIG_MODE_CW | RIG_MODE_CWR, Hz(500)},
        {RIG_MODE_CW | RIG_MODE_CWR, Hz(300)},
        {RIG_MODE_CW | RIG_MODE_CWR, RIG_FLT_ANY},
        {RIG_MODE_RTTY | RIG_MODE_RTTYR, kHz(2)},
        {RIG_MODE_RTTY | RIG_MODE_RTTYR, kHz(2.7)},
        {RIG_MODE_RTTY | RIG_MODE_RTTYR, Hz(500)},
        {RIG_MODE_RTTY | RIG_MODE_RTTYR, Hz(300)},
        {RIG_MODE_RTTY | RIG_MODE_RTTYR, RIG_FLT_ANY},
        {RIG_MODE_PKTUSB | RIG_MODE_PKTLSB, kHz(2.7)},
        {RIG_MODE_PKTUSB | RIG_MODE_PKTLSB, kHz(2.8)},
        {RIG_MODE_PKTUSB | RIG_MODE_PKTLSB, Hz(50)},
        {RIG_MODE_PKTUSB | RIG_MODE_PKTLSB, Hz(2400)},
        {RIG_MODE_PKTUSB | RIG_MODE_PKTLSB, Hz(500)},
        {RIG_MODE_PKTUSB | RIG_MODE_PKTLSB, Hz(300)},
        {RIG_MODE_PKTUSB | RIG_MODE_PKTLSB, RIG_FLT_ANY},
        {RIG_MODE_AM, kHz(6)},
        {RIG_MODE_AM, kHz(13)},
        {RIG_MODE_AM, kHz(2.7)},
        {RIG_MODE_AM, RIG_FLT_ANY},
        {RIG_MODE_FM, kHz(13)}, /* TBC */
        RIG_FLT_END,
    },
    .priv = (void *)& k3_priv_caps,

    .rig_init =     kenwood_init,
    .rig_cleanup =      kenwood_cleanup,
    .rig_open =     elecraft_open,
    .rig_close =        elecraft_close,
    .set_freq =     k3_set_freq,
    .get_freq =     kenwood_get_freq,
    .set_mode =     k3_set_mode,
    .get_mode =     k3_get_mode,
    .set_vfo =      k3_set_vfo,
    .get_vfo =      k3_get_vfo,
    .set_split_mode =   k3_set_split_mode,
    .get_split_mode =   k3_get_split_mode,
    .set_split_freq_mode = k3_set_split_freq_mode,
    .set_split_vfo =    k3_set_split_vfo,
    .get_split_vfo =    k3_get_split_vfo,
    .set_rit =      k3_set_rit,
    .get_rit =      kenwood_get_rit,
    .set_xit =      k3_set_xit,
    .get_xit =      kenwood_get_xit,
    .get_ptt =      k4_get_ptt,
    .set_ptt =      k4_set_ptt,
    .get_dcd =      k3_get_dcd,
    .set_func =     k3_set_func,
    .get_func =     k3_get_func,
    .set_ext_parm =     kenwood_set_ext_parm,
    .get_ext_parm =     kenwood_get_ext_parm,
    .set_level =        k3_set_level,
    .get_level =        k3_get_level,
    .set_ext_level =    k3_set_ext_level,
    .get_ext_level =    k3_get_ext_level,
    .vfo_op =       k3_vfo_op,
    .set_trn =      kenwood_set_trn,
    .get_trn =      kenwood_get_trn,
    .set_powerstat =    kenwood_set_powerstat,
    .get_powerstat =    kenwood_get_powerstat,
    .set_ant =      kenwood_set_ant_no_ack,
    .get_ant =      kenwood_get_ant,
    .send_morse =       kenwood_send_morse,
    .wait_morse =       rig_wait_morse,
    .stop_morse =       k3_stop_morse,
    .send_voice_mem =   k3_send_voice_mem,
    .stop_voice_mem =   kenwood_stop_voice_mem,
    .power2mW =     k3_power2mW,
    .morse_qsize = 24,
    .hamlib_check_rig_caps = HAMLIB_CHECK_RIG_CAPS
};

struct rig_caps k3s_caps =
{
    RIG_MODEL(RIG_MODEL_K3S),
    .model_name =       "K3S",
    .mfg_name =     "Elecraft",
    .version =      BACKEND_VER ".25",
    .copyright =        "LGPL",
    .status =       RIG_STATUS_STABLE,
    .rig_type =     RIG_TYPE_TRANSCEIVER,
    .ptt_type =     RIG_PTT_RIG,
    .dcd_type =     RIG_DCD_RIG,
    .port_type =        RIG_PORT_SERIAL,
    .serial_rate_min =  4800,
    .serial_rate_max =  38400,
    .serial_data_bits = 8,
    .serial_stop_bits = 1,
    .serial_parity =    RIG_PARITY_NONE,
    .serial_handshake = RIG_HANDSHAKE_NONE,
    .write_delay =      0,  /* Timing between bytes */
    .post_write_delay = 10,  /* Timing between command strings */
    .timeout =      1000,   /* FA and FB make take up to 500 ms on band change */
    .retry =        5,

    .has_get_func =     K3_FUNC_ALL,
    .has_set_func =     K3_FUNC_ALL,
    .has_get_level =    K3_LEVEL_ALL,
    .has_set_level =    RIG_LEVEL_SET(K3_LEVEL_ALL),
    .has_get_parm =     RIG_PARM_NONE,
    .has_set_parm =     RIG_PARM_NONE,  /* FIXME: parms */
    .level_gran = {
#define NO_LVL_ATT
#include "level_gran_elecraft.h"
#undef NO_LVL_ATT
        [LVL_ATT] = { .min = { .i = 0 }, .max = { .i = 15 }, .step = { .i = 5 } },
    },
    .parm_gran =        {},
    .extlevels =        k3_ext_levels,
    .extparms =     kenwood_cfg_params,
    .preamp =       { 1, RIG_DBLST_END, },
    .attenuator =       { 5, 10, 15, RIG_DBLST_END, },
    .max_rit =      Hz(9990),
    .max_xit =      Hz(9990),
    .max_ifshift =      Hz(0),
    .vfo_ops =      K3_VFO_OP,
    .targetable_vfo =   RIG_TARGETABLE_FREQ | RIG_TARGETABLE_MODE,
    .transceive =       RIG_TRN_RIG,
    .bank_qty =     0,
    .chan_desc_sz =     0,

    .chan_list =    {
        {   1, 4, RIG_MTYPE_VOICE },
        {   1, 4, RIG_MTYPE_MORSE },
        RIG_CHAN_END
    },

    .rx_range_list1 =  {
        {kHz(500), MHz(30), K3_MODES, -1, -1, K3_VFO, K3_ANTS},
        { MHz(48), MHz(54), K3_MODES, -1, - 1, K3_VFO, K3_ANTS},
        RIG_FRNG_END,
    }, /* rx range */
    .tx_range_list1 =  {
        FRQ_RNG_HF(1, K3_MODES, mW(10), W(10), K3_VFO, K3_ANTS),
        FRQ_RNG_6m(1, K3_MODES, mW(10), W(10), K3_VFO, K3_ANTS),
        RIG_FRNG_END,
    }, /* tx range */

    .rx_range_list2 =  {
        {kHz(500), MHz(30), K3_MODES, -1, -1, K3_VFO, K3_ANTS},
        { MHz(48), MHz(54), K3_MODES, -1, -1, K3_VFO, K3_ANTS},
        RIG_FRNG_END,
    }, /* rx range */
    .tx_range_list2 =  {
        FRQ_RNG_HF(2, K3_MODES, mW(10), W(10), K3_VFO, K3_ANTS),
        FRQ_RNG_6m(2, K3_MODES, mW(10), W(10), K3_VFO, K3_ANTS),
        RIG_FRNG_END,
    }, /* tx range */
    .tuning_steps =  {
        {K3_MODES, 1},
        RIG_TS_END,
    },

    /* mode/filter list, remember: order matters! */
    /* Values are arbitrary based on common K3 filter options. */
    .filters =  {
        {RIG_MODE_SSB, kHz(2.7)},
        {RIG_MODE_SSB, kHz(2.8)},
        {RIG_MODE_SSB, kHz(1.8)},
        {RIG_MODE_SSB, kHz(2.4)},
        {RIG_MODE_SSB, RIG_FLT_ANY},
        {RIG_MODE_CW | RIG_MODE_CWR, kHz(1)},
        {RIG_MODE_CW | RIG_MODE_CWR, kHz(2.8)},
        {RIG_MODE_CW | RIG_MODE_CWR, Hz(50)},
        {RIG_MODE_CW | RIG_MODE_CWR, Hz(500)},
        {RIG_MODE_CW | RIG_MODE_CWR, Hz(300)},
        {RIG_MODE_CW | RIG_MODE_CWR, RIG_FLT_ANY},
        {RIG_MODE_RTTY | RIG_MODE_RTTYR, kHz(2)},
        {RIG_MODE_RTTY | RIG_MODE_RTTYR, kHz(2.7)},
        {RIG_MODE_RTTY | RIG_MODE_RTTYR, Hz(500)},
        {RIG_MODE_RTTY | RIG_MODE_RTTYR, Hz(300)},
        {RIG_MODE_RTTY | RIG_MODE_RTTYR, RIG_FLT_ANY},
        {RIG_MODE_PKTUSB | RIG_MODE_PKTLSB, kHz(2.7)},
        {RIG_MODE_PKTUSB | RIG_MODE_PKTLSB, kHz(2.8)},
        {RIG_MODE_PKTUSB | RIG_MODE_PKTLSB, Hz(50)},
        {RIG_MODE_PKTUSB | RIG_MODE_PKTLSB, Hz(2400)},
        {RIG_MODE_PKTUSB | RIG_MODE_PKTLSB, Hz(500)},
        {RIG_MODE_PKTUSB | RIG_MODE_PKTLSB, Hz(300)},
        {RIG_MODE_PKTUSB | RIG_MODE_PKTLSB, RIG_FLT_ANY},
        {RIG_MODE_AM, kHz(6)},
        {RIG_MODE_AM, kHz(13)},
        {RIG_MODE_AM, kHz(2.7)},
        {RIG_MODE_AM, RIG_FLT_ANY},
        {RIG_MODE_FM, kHz(13)}, /* TBC */
        RIG_FLT_END,
    },
    .priv = (void *)& k3_priv_caps,

    .rig_init =     kenwood_init,
    .rig_cleanup =      kenwood_cleanup,
    .rig_open =     elecraft_open,
    .rig_close =        elecraft_close,
    .set_freq =     k3_set_freq,
    .get_freq =     kenwood_get_freq,
    .set_mode =     k3_set_mode,
    .get_mode =     k3_get_mode,
    .set_vfo =      k3_set_vfo,
    .get_vfo =      k3_get_vfo,
    .set_split_mode =   k3_set_split_mode,
    .get_split_mode =   k3_get_split_mode,
    .set_split_freq_mode = k3_set_split_freq_mode,
    .set_split_vfo =    k3_set_split_vfo,
    .get_split_vfo =    k3_get_split_vfo,
    .set_rit =      k3_set_rit,
    .get_rit =      kenwood_get_rit,
    .set_xit =      k3_set_xit,
    .get_xit =      kenwood_get_xit,
    .get_ptt =      k4_get_ptt,
    .set_ptt =      k4_set_ptt,
    .get_dcd =      k3_get_dcd,
    .set_func =     k3_set_func,
    .get_func =     k3_get_func,
    .set_ext_parm =     kenwood_set_ext_parm,
    .get_ext_parm =     kenwood_get_ext_parm,
    .set_level =        k3_set_level,
    .get_level =        k3_get_level,
    .set_ext_level =    k3_set_ext_level,
    .get_ext_level =    k3_get_ext_level,
    .vfo_op =       k3_vfo_op,
    .set_trn =      kenwood_set_trn,
    .get_trn =      kenwood_get_trn,
    .set_powerstat =    kenwood_set_powerstat,
    .get_powerstat =    kenwood_get_powerstat,
    .set_ant =      kenwood_set_ant_no_ack,
    .get_ant =      kenwood_get_ant,
    .send_morse =       kenwood_send_morse,
    .wait_morse =       rig_wait_morse,
    .stop_morse =       k3_stop_morse,
    .send_voice_mem =   k3_send_voice_mem,
    .stop_voice_mem =   kenwood_stop_voice_mem,
    .power2mW =     k3_power2mW,
    .morse_qsize = 24,
    .hamlib_check_rig_caps = HAMLIB_CHECK_RIG_CAPS
};

// How similar is this to the K3S?
struct rig_caps k4_caps =
{
    RIG_MODEL(RIG_MODEL_K4),
    .model_name =       "K4",
    .mfg_name =     "Elecraft",
    .version =      BACKEND_VER ".32",
    .copyright =        "LGPL",
    .status =       RIG_STATUS_STABLE,
    .rig_type =     RIG_TYPE_TRANSCEIVER,
    .ptt_type =     RIG_PTT_RIG,
    .dcd_type =     RIG_DCD_RIG,
    .port_type =        RIG_PORT_SERIAL,
    .serial_rate_min =  4800,
    .serial_rate_max =  115200,
    .serial_data_bits = 8,
    .serial_stop_bits = 1,
    .serial_parity =    RIG_PARITY_NONE,
    .serial_handshake = RIG_HANDSHAKE_NONE,
    .write_delay =      0, /* Timing between bytes */
    .post_write_delay = 0,  /* Timing between command strings */
    .timeout =      1000,   /* FA and FB make take up to 500 ms on band change */
    .retry =        5,

    .has_get_func =     K4_FUNC_ALL,
    .has_set_func =     K4_FUNC_ALL,
    .has_get_level =    K3_LEVEL_ALL,
    .has_set_level =    RIG_LEVEL_SET(K3_LEVEL_ALL),
    .has_get_parm =     RIG_PARM_NONE,
    .has_set_parm =     RIG_PARM_NONE,  /* FIXME: parms */
    .level_gran = {
#define NO_LVL_ATT
#define NO_LVL_CWPITCH
#define NO_LVL_VOXDELAY
#define NO_LVL_PREAMP
#define NO_LVL_KEYSPD
#include "level_gran_elecraft.h"
#undef NO_LVL_ATT
#undef NO_LVL_CWPITCH
#undef NO_LVL_VOXDELAY
#undef NO_LVL_PREAMP
#undef NO_LVL_KEYSPD
        [LVL_KEYSPD]   = { .min = { .i = 8 },   .max = { .i = 100 }, .step = { .i = 1 } },
        [LVL_CWPITCH]  = { .min = { .i = 250 }, .max = { .i = 950 }, .step = { .i = 10 } },
        [LVL_ATT]      = { .min = { .i = 0 },   .max = { .i = 15 },  .step = { .i = 5 }  },
        [LVL_VOXDELAY] = { .min = { .i = 0 },   .max = { .i = 255 }, .step = { .i = 10 } },
        [LVL_PREAMP]   = { .min = { .i = 0 },   .max = { .i = 30},   .step = { .i = 10 } },
    },
    .parm_gran =        {},
    .extlevels =        k3_ext_levels,
    .extparms =     kenwood_cfg_params,
    .preamp =       { 10, 20, 30, RIG_DBLST_END, },
    .attenuator =       { 5, 10, 15, RIG_DBLST_END, },
    .max_rit =      Hz(9990),
    .max_xit =      Hz(9990),
    .max_ifshift =      Hz(0),
    .vfo_ops =      K3_VFO_OP,
    .targetable_vfo =   RIG_TARGETABLE_FREQ | RIG_TARGETABLE_MODE,
    .transceive =       RIG_TRN_RIG,
    .agc_level_count = 3,
    .agc_levels = { RIG_AGC_OFF, RIG_AGC_SLOW, RIG_AGC_FAST },
    .bank_qty =     0,
    .chan_desc_sz =     0,

    .chan_list =    {
        {   1,  8, RIG_MTYPE_VOICE },
        {   1,  4, RIG_MTYPE_MORSE },
        RIG_CHAN_END
    },

    .rx_range_list1 =  {
        {kHz(500), MHz(30), K3_MODES, -1, -1, K3_VFO, K4_ANTS},
        { MHz(48), MHz(54), K3_MODES, -1, - 1, K3_VFO, K4_ANTS},
        RIG_FRNG_END,
    }, /* rx range */
    .tx_range_list1 =  {
        FRQ_RNG_HF(1, K3_MODES, mW(10), W(100), K3_VFO, K4_ANTS),
        FRQ_RNG_6m(1, K3_MODES, mW(10), W(100), K3_VFO, K4_ANTS),
        RIG_FRNG_END,
    }, /* tx range */

    .rx_range_list2 =  {
        {kHz(500), MHz(30), K3_MODES, -1, -1, K3_VFO, K4_ANTS},
        { MHz(48), MHz(54), K3_MODES, -1, -1, K3_VFO, K4_ANTS},
        RIG_FRNG_END,
    }, /* rx range */
    .tx_range_list2 =  {
        FRQ_RNG_HF(2, K3_MODES, mW(10), W(100), K3_VFO, K4_ANTS),
        FRQ_RNG_6m(2, K3_MODES, mW(10), W(100), K3_VFO, K4_ANTS),
        RIG_FRNG_END,
    }, /* tx range */
    .tuning_steps =  {
        {K3_MODES, 1},
        RIG_TS_END,
    },

    /* mode/filter list, remember: order matters! */
    /* Values are arbitrary based on common K3 filter options. */
    .filters =  {
        {RIG_MODE_SSB, kHz(2.7)},
        {RIG_MODE_SSB, kHz(2.8)},
        {RIG_MODE_SSB, kHz(1.8)},
        {RIG_MODE_SSB, kHz(2.4)},
        {RIG_MODE_SSB, RIG_FLT_ANY},
        {RIG_MODE_CW | RIG_MODE_CWR, kHz(1)},
        {RIG_MODE_CW | RIG_MODE_CWR, kHz(2.8)},
        {RIG_MODE_CW | RIG_MODE_CWR, Hz(50)},
        {RIG_MODE_CW | RIG_MODE_CWR, Hz(500)},
        {RIG_MODE_CW | RIG_MODE_CWR, Hz(300)},
        {RIG_MODE_CW | RIG_MODE_CWR, RIG_FLT_ANY},
        {RIG_MODE_RTTY | RIG_MODE_RTTYR, kHz(2)},
        {RIG_MODE_RTTY | RIG_MODE_RTTYR, kHz(2.7)},
        {RIG_MODE_RTTY | RIG_MODE_RTTYR, Hz(500)},
        {RIG_MODE_RTTY | RIG_MODE_RTTYR, Hz(300)},
        {RIG_MODE_RTTY | RIG_MODE_RTTYR, RIG_FLT_ANY},
        {RIG_MODE_PKTUSB | RIG_MODE_PKTLSB, kHz(2.7)},
        {RIG_MODE_PKTUSB | RIG_MODE_PKTLSB, kHz(2.8)},
        {RIG_MODE_PKTUSB | RIG_MODE_PKTLSB, Hz(50)},
        {RIG_MODE_PKTUSB | RIG_MODE_PKTLSB, Hz(2400)},
        {RIG_MODE_PKTUSB | RIG_MODE_PKTLSB, Hz(500)},
        {RIG_MODE_PKTUSB | RIG_MODE_PKTLSB, Hz(300)},
        {RIG_MODE_PKTUSB | RIG_MODE_PKTLSB, RIG_FLT_ANY},
        {RIG_MODE_AM, kHz(6)},
        {RIG_MODE_AM, kHz(13)},
        {RIG_MODE_AM, kHz(2.7)},
        {RIG_MODE_AM, RIG_FLT_ANY},
        {RIG_MODE_FM, kHz(13)}, /* TBC */
        RIG_FLT_END,
    },
    .priv = (void *)& k3_priv_caps,

    .rig_init =     kenwood_init,
    .rig_cleanup =      kenwood_cleanup,
    .rig_open =     elecraft_open,
    .rig_close =        elecraft_close,
    .set_freq =     k4_set_freq,
    .set_split_freq_mode = k4_set_split_freq_mode,
    .get_freq =     kenwood_get_freq,
    .set_mode =     k3_set_mode,
    .get_mode =     k3_get_mode,
    .set_vfo =      k3_set_vfo,
    .get_vfo =      elecraft_get_vfo_tq,
    .set_split_mode =   k4_set_split_mode,
    .get_split_mode =   k3_get_split_mode,
    .set_split_vfo =    k4_set_split_vfo,
    .get_split_vfo =    k4_get_split_vfo,
    .set_rit =      k3_set_rit,
    .get_rit =      kenwood_get_rit,
    .set_xit =      k3_set_xit,
    .get_xit =      kenwood_get_xit,
    .get_ptt =      k4_get_ptt,
    .set_ptt =      k4_set_ptt,
    .get_dcd =      kenwood_get_dcd,
    .set_func =     k3_set_func,
    .get_func =     k3_get_func,
    .set_ext_parm =     kenwood_set_ext_parm,
    .get_ext_parm =     kenwood_get_ext_parm,
    .set_level =        k4_set_level,
    .get_level =        k4_get_level,
    .set_ext_level =    k3_set_ext_level,
    .get_ext_level =    k3_get_ext_level,
    .vfo_op =       k3_vfo_op,
    .set_trn =      kenwood_set_trn,
    .get_trn =      kenwood_get_trn,
    .set_powerstat =    kenwood_set_powerstat,
    .get_powerstat =    kenwood_get_powerstat,
    .set_ant =      kenwood_set_ant_no_ack,
    .get_ant =      kenwood_get_ant,
    .send_morse =       kenwood_send_morse,
    .wait_morse =       rig_wait_morse,
    .stop_morse =       k4_stop_morse,
    .send_voice_mem =   kenwood_send_voice_mem,
    .stop_voice_mem =   kenwood_stop_voice_mem,
    .power2mW =     k4_power2mW,
    .mW2power =     k4_mW2power,
    .morse_qsize = 24,
    .hamlib_check_rig_caps = HAMLIB_CHECK_RIG_CAPS
};

struct rig_caps kx3_caps =
{
    RIG_MODEL(RIG_MODEL_KX3),
    .model_name =       "KX3",
    .mfg_name =     "Elecraft",
    .version =      BACKEND_VER ".22",
    .copyright =        "LGPL",
    .status =       RIG_STATUS_STABLE,
    .rig_type =     RIG_TYPE_TRANSCEIVER,
    .ptt_type =     RIG_PTT_RIG,
    .dcd_type =     RIG_DCD_RIG,
    .port_type =        RIG_PORT_SERIAL,
    .serial_rate_min =  4800,
    .serial_rate_max =  38400,
    .serial_data_bits = 8,
    .serial_stop_bits = 1,
    .serial_parity =    RIG_PARITY_NONE,
    .serial_handshake = RIG_HANDSHAKE_NONE,
    .write_delay =      0,  /* Timing between bytes */
    .post_write_delay = 0,  /* Timing between command strings */
    .timeout =      1000,   /* FA and FB make take up to 500 ms on band change */
    .retry =        5,

    .has_get_func =     KX3_FUNC_ALL,
    .has_set_func =     KX3_FUNC_ALL,
    .has_get_level =    KX3_LEVEL_ALL,
    .has_set_level =    RIG_LEVEL_SET(KX3_LEVEL_ALL),
    .has_get_parm =     RIG_PARM_NONE,
    .has_set_parm =     RIG_PARM_NONE,  /* FIXME: parms */
    .level_gran = {
#include "level_gran_elecraft.h"
    },
    .parm_gran =        {},
    .extlevels =        kx3_ext_levels,
    .extparms =     kenwood_cfg_params,
    .preamp =       { 1, RIG_DBLST_END, },
    .attenuator =       { 10, RIG_DBLST_END, },
    .max_rit =      Hz(9990),
    .max_xit =      Hz(9990),
    .max_ifshift =      Hz(0),
    .vfo_ops =      K3_VFO_OP,
    .targetable_vfo =   RIG_TARGETABLE_FREQ | RIG_TARGETABLE_MODE,
    .transceive =       RIG_TRN_RIG,
    .bank_qty =     0,
    .chan_desc_sz =     0,

    .chan_list =    {
        {   1, 4, RIG_MTYPE_VOICE },
        {   1, 4, RIG_MTYPE_MORSE },
        RIG_CHAN_END
    },

    .rx_range_list1 =  {
        {kHz(500), MHz(30), K3_MODES, -1, -1, K3_VFO, K3_ANTS},
        { MHz(48), MHz(54), K3_MODES, -1, - 1, K3_VFO, K3_ANTS},
        RIG_FRNG_END,
    }, /* rx range */
    .tx_range_list1 =  {
        FRQ_RNG_HF(1, K3_MODES, mW(10), W(10), K3_VFO, K3_ANTS),
        FRQ_RNG_6m(1, K3_MODES, mW(10), W(10), K3_VFO, K3_ANTS),
        RIG_FRNG_END,
    }, /* tx range */

    .rx_range_list2 =  {
        {kHz(500), MHz(30), K3_MODES, -1, -1, K3_VFO, K3_ANTS},
        { MHz(48), MHz(54), K3_MODES, -1, -1, K3_VFO, K3_ANTS},
        RIG_FRNG_END,
    }, /* rx range */
    .tx_range_list2 =  {
        FRQ_RNG_HF(2, K3_MODES, mW(10), W(10), K3_VFO, K3_ANTS),
        FRQ_RNG_6m(2, K3_MODES, mW(10), W(10), K3_VFO, K3_ANTS),
        RIG_FRNG_END,
    }, /* tx range */
    .tuning_steps =  {
        {K3_MODES, 1},
        RIG_TS_END,
    },

    /* mode/filter list, remember: order matters! */
    /* Values are arbitrary based on common K3 filter options. */
    .filters =  {
        {RIG_MODE_SSB, kHz(2.7)},
        {RIG_MODE_SSB, kHz(2.8)},
        {RIG_MODE_SSB, kHz(1.8)},
        {RIG_MODE_SSB, kHz(2.4)},
        {RIG_MODE_SSB, RIG_FLT_ANY},
        {RIG_MODE_CW | RIG_MODE_CWR, kHz(1)},
        {RIG_MODE_CW | RIG_MODE_CWR, kHz(2.8)},
        {RIG_MODE_CW | RIG_MODE_CWR, Hz(50)},
        {RIG_MODE_CW | RIG_MODE_CWR, Hz(500)},
        {RIG_MODE_CW | RIG_MODE_CWR, Hz(300)},
        {RIG_MODE_CW | RIG_MODE_CWR, RIG_FLT_ANY},
        {RIG_MODE_RTTY | RIG_MODE_RTTYR, kHz(2)},
        {RIG_MODE_RTTY | RIG_MODE_RTTYR, kHz(2.7)},
        {RIG_MODE_RTTY | RIG_MODE_RTTYR, Hz(500)},
        {RIG_MODE_RTTY | RIG_MODE_RTTYR, Hz(300)},
        {RIG_MODE_RTTY | RIG_MODE_RTTYR, RIG_FLT_ANY},
        {RIG_MODE_PKTUSB | RIG_MODE_PKTLSB, kHz(2.7)},
        {RIG_MODE_PKTUSB | RIG_MODE_PKTLSB, kHz(2.8)},
        {RIG_MODE_PKTUSB | RIG_MODE_PKTLSB, Hz(50)},
        {RIG_MODE_PKTUSB | RIG_MODE_PKTLSB, Hz(2400)},
        {RIG_MODE_PKTUSB | RIG_MODE_PKTLSB, Hz(500)},
        {RIG_MODE_PKTUSB | RIG_MODE_PKTLSB, Hz(300)},
        {RIG_MODE_PKTUSB | RIG_MODE_PKTLSB, RIG_FLT_ANY},
        {RIG_MODE_AM, kHz(6)},
        {RIG_MODE_AM, kHz(13)},
        {RIG_MODE_AM, kHz(2.7)},
        {RIG_MODE_AM, RIG_FLT_ANY},
        {RIG_MODE_FM, kHz(13)}, /* TBC */
        RIG_FLT_END,
    },
    .priv = (void *)& k3_priv_caps,

    .rig_init =     kenwood_init,
    .rig_cleanup =      kenwood_cleanup,
    .rig_open =     elecraft_open,
    .rig_close =        elecraft_close,
    .set_freq =     kenwood_set_freq,
    .get_freq =     kenwood_get_freq,
    .set_mode =     k3_set_mode,
    .get_mode =     k3_get_mode,
    .set_vfo =      k3_set_vfo,
    .get_vfo =      k3_get_vfo,
    .set_split_mode =   k3_set_split_mode,
    .get_split_mode =   k3_get_split_mode,
    .set_split_vfo =    kenwood_set_split_vfo,
    .get_split_vfo =    kenwood_get_split_vfo_if,
    .set_rit =      k3_set_rit,
    .get_rit =      kenwood_get_rit,
    .set_xit =      k3_set_xit,
    .get_xit =      kenwood_get_xit,
    .get_ptt =      k4_get_ptt,
    .set_ptt =      k4_set_ptt,
    .get_dcd =      kenwood_get_dcd,
    .set_func =     k3_set_func,
    .get_func =     k3_get_func,
    .set_ext_parm =     kenwood_set_ext_parm,
    .get_ext_parm =     kenwood_get_ext_parm,
    .set_level =        kx3_set_level,
    .get_level =        kx3_get_level,
    .set_ext_level =    k3_set_ext_level,
    .get_ext_level =    k3_get_ext_level,
    .vfo_op =       k3_vfo_op,
    .set_trn =      kenwood_set_trn,
    .get_trn =      kenwood_get_trn,
    .set_powerstat =    kenwood_set_powerstat,
    .get_powerstat =    kenwood_get_powerstat,
    .set_ant =      kenwood_set_ant_no_ack,
    .get_ant =      kenwood_get_ant,
    .send_morse =       kenwood_send_morse,
    .wait_morse =       rig_wait_morse,
    .stop_morse =       k3_stop_morse,
    .send_voice_mem =   k3_send_voice_mem,
    .stop_voice_mem =   kenwood_stop_voice_mem,
    .power2mW =     k3_power2mW,
    .morse_qsize = 24,
    .hamlib_check_rig_caps = HAMLIB_CHECK_RIG_CAPS
};

struct rig_caps kx2_caps =
{
    RIG_MODEL(RIG_MODEL_KX2),
    .model_name =       "KX2",
    .mfg_name =     "Elecraft",
    .version =      BACKEND_VER ".21",
    .copyright =        "LGPL",
    .status =       RIG_STATUS_STABLE,
    .rig_type =     RIG_TYPE_TRANSCEIVER,
    .ptt_type =     RIG_PTT_RIG,
    .dcd_type =     RIG_DCD_RIG,
    .port_type =        RIG_PORT_SERIAL,
    .serial_rate_min =  4800,
    .serial_rate_max =  38400,
    .serial_data_bits = 8,
    .serial_stop_bits = 1,
    .serial_parity =    RIG_PARITY_NONE,
    .serial_handshake = RIG_HANDSHAKE_NONE,
    .write_delay =      0,  /* Timing between bytes */
    .post_write_delay = 0,  /* Timing between command strings */
    .timeout =      1000,   /* FA and FB make take up to 500 ms on band change */
    .retry =        5,

    .has_get_func =     KX3_FUNC_ALL,
    .has_set_func =     KX3_FUNC_ALL,
    .has_get_level =    KX3_LEVEL_ALL,
    .has_set_level =    RIG_LEVEL_SET(KX3_LEVEL_ALL),
    .has_get_parm =     RIG_PARM_NONE,
    .has_set_parm =     RIG_PARM_NONE,  /* FIXME: parms */
    .level_gran = {
#include "level_gran_elecraft.h"
    },
    .parm_gran =        {},
    .extlevels =        kx3_ext_levels,
    .extparms =     kenwood_cfg_params,
    .preamp =       { 1, RIG_DBLST_END, },
    .attenuator =       { 10, RIG_DBLST_END, },
    .max_rit =      Hz(9990),
    .max_xit =      Hz(9990),
    .max_ifshift =      Hz(0),
    .vfo_ops =      K3_VFO_OP,
    .targetable_vfo =   RIG_TARGETABLE_FREQ | RIG_TARGETABLE_MODE,
    .transceive =       RIG_TRN_RIG,
    .bank_qty =     0,
    .chan_desc_sz =     0,

    .chan_list =    {
        {   1, 4, RIG_MTYPE_MORSE },
        RIG_CHAN_END
    },

    .rx_range_list1 =  {
        {kHz(500), MHz(30), K3_MODES, -1, -1, K3_VFO, K3_ANTS},
        { MHz(48), MHz(54), K3_MODES, -1, - 1, K3_VFO, K3_ANTS},
        RIG_FRNG_END,
    }, /* rx range */
    .tx_range_list1 =  {
        FRQ_RNG_HF(1, K3_MODES, mW(10), W(12), K3_VFO, K3_ANTS),
        FRQ_RNG_6m(1, K3_MODES, mW(10), W(12), K3_VFO, K3_ANTS),
        RIG_FRNG_END,
    }, /* tx range */

    .rx_range_list2 =  {
        {kHz(500), MHz(30), K3_MODES, -1, -1, K3_VFO, K3_ANTS},
        { MHz(48), MHz(54), K3_MODES, -1, -1, K3_VFO, K3_ANTS},
        RIG_FRNG_END,
    }, /* rx range */
    .tx_range_list2 =  {
        FRQ_RNG_HF(2, K3_MODES, mW(10), W(12), K3_VFO, K3_ANTS),
        FRQ_RNG_6m(2, K3_MODES, mW(10), W(12), K3_VFO, K3_ANTS),
        RIG_FRNG_END,
    }, /* tx range */
    .tuning_steps =  {
        {K3_MODES, 1},
        RIG_TS_END,
    },

    /* mode/filter list, remember: order matters! */
    /* Values are arbitrary based on common K3 filter options. */
    .filters =  {
        {RIG_MODE_SSB, kHz(2.7)},
        {RIG_MODE_SSB, kHz(2.8)},
        {RIG_MODE_SSB, kHz(1.8)},
        {RIG_MODE_SSB, kHz(2.4)},
        {RIG_MODE_SSB, RIG_FLT_ANY},
        {RIG_MODE_CW | RIG_MODE_CWR, kHz(1)},
        {RIG_MODE_CW | RIG_MODE_CWR, kHz(2.8)},
        {RIG_MODE_CW | RIG_MODE_CWR, Hz(50)},
        {RIG_MODE_CW | RIG_MODE_CWR, Hz(500)},
        {RIG_MODE_CW | RIG_MODE_CWR, Hz(300)},
        {RIG_MODE_CW | RIG_MODE_CWR, RIG_FLT_ANY},
        {RIG_MODE_RTTY | RIG_MODE_RTTYR, kHz(2)},
        {RIG_MODE_RTTY | RIG_MODE_RTTYR, kHz(2.7)},
        {RIG_MODE_RTTY | RIG_MODE_RTTYR, Hz(500)},
        {RIG_MODE_RTTY | RIG_MODE_RTTYR, Hz(300)},
        {RIG_MODE_RTTY | RIG_MODE_RTTYR, RIG_FLT_ANY},
        {RIG_MODE_PKTUSB | RIG_MODE_PKTLSB, kHz(2.7)},
        {RIG_MODE_PKTUSB | RIG_MODE_PKTLSB, kHz(2.8)},
        {RIG_MODE_PKTUSB | RIG_MODE_PKTLSB, Hz(50)},
        {RIG_MODE_PKTUSB | RIG_MODE_PKTLSB, Hz(2400)},
        {RIG_MODE_PKTUSB | RIG_MODE_PKTLSB, Hz(500)},
        {RIG_MODE_PKTUSB | RIG_MODE_PKTLSB, Hz(300)},
        {RIG_MODE_PKTUSB | RIG_MODE_PKTLSB, RIG_FLT_ANY},
        {RIG_MODE_AM, kHz(6)},
        {RIG_MODE_AM, kHz(13)},
        {RIG_MODE_AM, kHz(2.7)},
        {RIG_MODE_AM, RIG_FLT_ANY},
        {RIG_MODE_FM, kHz(13)}, /* TBC */
        RIG_FLT_END,
    },
    .priv = (void *)& k3_priv_caps,

    .rig_init =     kenwood_init,
    .rig_cleanup =      kenwood_cleanup,
    .rig_open =     elecraft_open,
    .rig_close =        elecraft_close,
    .set_freq =     kenwood_set_freq,
    .get_freq =     kenwood_get_freq,
    .set_mode =     k3_set_mode,
    .get_mode =     k3_get_mode,
    .set_vfo =      k3_set_vfo,
    .get_vfo =      k3_get_vfo,
    .set_split_mode =   k3_set_split_mode,
    .get_split_mode =   k3_get_split_mode,
    .set_split_vfo =    kenwood_set_split_vfo,
    .get_split_vfo =    kenwood_get_split_vfo_if,
    .set_rit =      k3_set_rit,
    .get_rit =      kenwood_get_rit,
    .set_xit =      k3_set_xit,
    .get_xit =      kenwood_get_xit,
    .get_ptt =      kenwood_get_ptt,
    .set_ptt =      kenwood_set_ptt,
    .get_dcd =      kenwood_get_dcd,
    .set_func =     k3_set_func,
    .get_func =     k3_get_func,
    .set_ext_parm =     kenwood_set_ext_parm,
    .get_ext_parm =     kenwood_get_ext_parm,
    .set_level =        kx3_set_level,
    .get_level =        kx3_get_level,
    .set_ext_level =    k3_set_ext_level,
    .get_ext_level =    k3_get_ext_level,
    .vfo_op =       k3_vfo_op,
    .set_trn =      kenwood_set_trn,
    .get_trn =      kenwood_get_trn,
    .set_powerstat =    kenwood_set_powerstat,
    .get_powerstat =    kenwood_get_powerstat,
    .set_ant =      kenwood_set_ant_no_ack,
    .get_ant =      kenwood_get_ant,
    .send_morse =       kenwood_send_morse,
    .wait_morse =       rig_wait_morse,
    .stop_morse =       k3_stop_morse,
    .power2mW =     k3_power2mW,
    .hamlib_check_rig_caps = HAMLIB_CHECK_RIG_CAPS
};

/*
 * K3 extension function definitions follow
 */


/* k3_get_mode()
 *
 * The K3 supports a new command, DT, to query the data submode so
 * RIG_MODE_PKTUSB and RIG_MODE_PKTLSB can be supported.
 */

static int k3_get_mode(RIG *rig, vfo_t vfo, rmode_t *mode, pbwidth_t *width)
{
    char buf[KENWOOD_MAX_BUF_LEN];
    int err;
    rmode_t temp_m;
    pbwidth_t temp_w;
    const char *cmd_data = "DT";
    const char *cmd_bw = "BW";
    int cmd_bw_len = 6;
    const struct kenwood_priv_data *priv = STATE(rig)->priv;
    const int reverse_audio_data = RIG_IS_K3 || RIG_IS_K3S
                                   || priv->is_k4 || priv->is_k4d || priv->is_k4hd;

    rig_debug(RIG_DEBUG_VERBOSE, "%s called vfo=%s\n", __func__, rig_strvfo(vfo));

    if ((priv->is_k3 || priv->is_k3s || priv->is_k4 || priv->is_k4d
            || priv->is_k4hd)  && vfo == RIG_VFO_B)
    {
        if (!(priv->is_k3 || priv->is_k3s))
        {
            cmd_data = "DT$";
        }

        cmd_bw = "BW$";
        cmd_bw_len = 7;

    }

    if (!mode || !width)
    {
        return -RIG_EINVAL;
    }

    if (vfo == RIG_VFO_CURR)
    {
        vfo = rig_get_current_vfo_state(rig);
    }

    err = kenwood_get_mode(rig, vfo, &temp_m, &temp_w);

    if (err != RIG_OK)
    {
        return err;
    }

    if (temp_m == RIG_MODE_RTTY)
    {
        err = kenwood_safe_transaction(rig, cmd_data, buf, KENWOOD_MAX_BUF_LEN,
                                       strlen(cmd_data) + 1);

        if (err != RIG_OK)
        {
            rig_debug(RIG_DEBUG_VERBOSE, "%s: Cannot read K3 DT value\n",
                      __func__);
            return err;
        }

        switch (atoi(&buf[strlen(cmd_data)]))
        {
        case K3_MODE_DATA_A:
        case K3_MODE_PSK_D:
            *mode = RIG_MODE_PKTUSB;
            break;

        case K3_MODE_AFSK_A:
            *mode = RIG_MODE_PKTLSB;
            break;

        default:
            *mode = temp_m;
            break;
        }
    }
    else if (temp_m == RIG_MODE_RTTYR)
    {
        err = kenwood_safe_transaction(rig, cmd_data, buf, KENWOOD_MAX_BUF_LEN,
                                       strlen(cmd_data) + 1);

        if (err != RIG_OK)
        {
            rig_debug(RIG_DEBUG_VERBOSE, "%s: Cannot read K3 DT value\n",
                      __func__);
            return err;
        }

        switch (atoi(&buf[strlen(cmd_data)]))
        {
        case K3_MODE_DATA_A:
        case K3_MODE_PSK_D:
            *mode = reverse_audio_data ? RIG_MODE_PKTLSB : RIG_MODE_PKTUSB;
            break;

        case K3_MODE_AFSK_A:
            *mode = reverse_audio_data ? RIG_MODE_PKTUSB : RIG_MODE_PKTLSB;
            break;

        case K3_MODE_FSK_D:
        default:
            *mode = temp_m;
            break;
        }
    }
    else
    {
        *mode = temp_m;
    }

    /* The K3 is not limited to specific filter widths so we can query
     * the actual bandwidth using the BW command
     */
    err = kenwood_safe_transaction(rig, cmd_bw, buf, KENWOOD_MAX_BUF_LEN,
                                   cmd_bw_len);

    if (err != RIG_OK)
    {
        rig_debug(RIG_DEBUG_VERBOSE, "%s: Cannot read K3 BW value\n", __func__);
        return err;
    }

    *width = atoi(&buf[cmd_bw_len - 4]) * 10;

    return RIG_OK;
}


/* k3_set_mode()
 *
 * As with k3_get_mode(), the K3 can also set the data sub-modes which
 * allows use of RIG_MODE_PKTUSB and RIG_MODE_PKTLSB.
 *
 * The K3 supports AFSK & FSK sub-modes and for the D versions it also
 * has an internal RTTY and PSK31 decoder. The decoder sub-modes are
 * reported as FSK (RTTY) and the AFSK sub-modes are reported as
 * PKT(USB & LSB). The Submode determines if MD6 starts off in USB
 * or LSB. To get the reverse of that, you send MD9 and the the submode.
 * On KX3 it's
 *
 * DT0 defaults MD6 to USB
 * DT1 defaults MD6 to LSB
 * DT2 defaults MD6 to LSB
 * DT3 defaults MD6 to USB
 *
 * So to inverse that DT0 for LSB, you'd send MD9 then DT0.
 *
 * For mode set the data sub-modes are set as follows:
 *
 * PKTUSB = sets the rig to DATA mode submode Data A (DT0)
 * PKTLSB = sets the rig to DATA REV mode submode Data A (DT0)
 * RTTY = sets the rig to AFSK A 45 bps rtty (DT1)
 * RTTYR = sets the rig to FSK D 45 bps rtty (DT2)
 * PSK = sets the rig to PSK D (DT3)

 * Not all data sub-mode combinations are possible but the above
 * mapping seems most likely to cover the user requirements.
 */

static int k3_set_mode(RIG *rig, vfo_t vfo, rmode_t mode, pbwidth_t width)
{
    int err, err2;
    struct kenwood_priv_data *priv = STATE(rig)->priv;

    ENTERFUNC;
    rig_debug(RIG_DEBUG_VERBOSE, "%s called vfo=%s mode=%s width=%d\n", __func__,
              rig_strvfo(vfo), rig_strrmode(mode), (int)width);

    if (vfo == RIG_VFO_CURR)
    {
        vfo = rig_get_current_vfo_state(rig);
    }

    if (RIG_IS_K4_FAMILY && vfo == RIG_VFO_B)
    {
        err = k4_set_split_mode(rig, vfo, mode, width);
        RETURNFUNC(err);
    }

    rmode_t tmodeA = RIG_MODE_NONE, tmodeB = RIG_MODE_NONE;
    pbwidth_t twidth = 0;
    err = k3_get_mode(rig, RIG_VFO_A, &tmodeA, &twidth);
    err2 = k3_get_mode(rig, RIG_VFO_B, &tmodeB, &twidth);

    // we keep both vfos in the same mode -- any reason they should ever be different?  If so, fix this
    // if we change mode on one VFO we'll also change the other
    if (err == RIG_OK && err2 == RIG_OK && tmodeA == mode && tmodeB == mode
            && width == RIG_PASSBAND_NOCHANGE)
    {
        rig_debug(RIG_DEBUG_TRACE, "%s(%d): mode/width no change, skipping\n", __FILE__,
                  __LINE__);
        RETURNFUNC(RIG_OK);
    }
    else
    {
        rig_debug(RIG_DEBUG_TRACE,
                  "%s(%d): changing oldmode=A=%s B=%s, to mode=%s, oldwidth=%ld, to width=%ld\n",
                  __FILE__,
                  __LINE__, rig_strrmode(tmodeA), rig_strrmode(tmodeB), rig_strrmode(mode),
                  twidth, width);
    }

    err = k3_write_mode(rig, vfo, mode, width, priv->split);
    RETURNFUNC(err);
}

static int k3_write_mode(RIG *rig, vfo_t vfo, rmode_t mode, pbwidth_t width,
                         int both_vfos)
{
    const int k3_packet = (RIG_IS_K3 || RIG_IS_K3S)
                          && (mode == RIG_MODE_PKTUSB || mode == RIG_MODE_PKTLSB);
    char cmd_m[5];
    char buf[KENWOOD_MAX_BUF_LEN];
    char *dtcmd;
    struct kenwood_priv_caps *caps = kenwood_caps(rig);
    struct kenwood_priv_data *priv = STATE(rig)->priv;
    int err;

    dtcmd = "DT";

    if ((priv->is_k4 || priv->is_k4d || priv->is_k4hd)  && vfo == RIG_VFO_B)
    {
        dtcmd = "DT$";
    }

    switch (mode)
    {
    case RIG_MODE_PKTLSB:
        mode = RIG_MODE_RTTYR; // in "DT0" Subband RIG_MODE_RTTYR = USB and RIG_MODE_RTTY = LSB
        SNPRINTF(cmd_m, sizeof(cmd_m),
                 "%s0", dtcmd); /* DATA A mode - DATA (REV) on LSB optimized for HF Packet, VFO dial is suppressed carrier QRG */
        break;

    case RIG_MODE_PKTUSB:
        mode = RIG_MODE_RTTY; // in "DT0" Subband RIG_MODE_RTTYR = USB and RIG_MODE_RTTY = LSB
        SNPRINTF(cmd_m, sizeof(cmd_m),
                 "%s0", dtcmd); /* DATA A mode - DATA on USB general, VFO dial is suppressed carrier QRG */
        break;

    case RIG_MODE_RTTY:
        mode = RIG_MODE_RTTY; // in "DT1" Subband RIG_MODE_RTTY = LSB and RIG_MODE_RTTYR = USB
        SNPRINTF(cmd_m, sizeof(cmd_m),
                 "%s2", dtcmd); /* FSK D mode - direct FSK on LSB optimized for RTTY, VFO dial is MARK */
        break;

    case RIG_MODE_RTTYR:
        mode = RIG_MODE_RTTYR; // in "DT2" Subband RIG_MODE_RTTY = LSB and RIG_MODE_RTTYR = USB
        SNPRINTF(cmd_m, sizeof(cmd_m),
                 "%s2", dtcmd); /* FSK D mode - direct FSK keying, LSB is "normal", VFO dial is MARK */
        break;

    case RIG_MODE_PSK:
        mode = RIG_MODE_PSK; // in "DT3" subband RIG_MODE_PSK = USB # kenwood.c mode but may need kenwood.c mode table review.
        SNPRINTF(cmd_m, sizeof(cmd_m),
                 "%s3", dtcmd); /* PSK D Mode - direct PSK keying, USB is "normal", VFO dial is MARK */
        break;

    default:
        break;
    }

    int kmode;
    int c;
    kmode = rmode2kenwood(mode, caps->mode_table);

    /* K4 MD accepts decimal digits only. PSK D is a DATA submode. */
    if (kmode < 0 || (RIG_IS_K4_FAMILY && kmode > 9))
    {
        rig_debug(RIG_DEBUG_WARN, "%s: unsupported mode '%s'\n",
                  __func__, rig_strrmode(mode));
        return -RIG_EINVAL;
    }

    if (kmode <= 9)
    {
        c = '0' + kmode;
    }
    else
    {
        c = 'A' + kmode - 10;
    }

    rig_debug(RIG_DEBUG_VERBOSE, "%s: kmode=%d, cmode=%c\n", __func__, kmode, c);

    if (vfo == RIG_VFO_B)
    {
        SNPRINTF(buf, sizeof(buf), "MD$%c", c);
    }
    else
    {
        SNPRINTF(buf, sizeof(buf), "MD%c", c);
    }

    if (both_vfos)
    {
        /* The core updates only the requested side. B can change even
         * if a later bandwidth or DATA command fails. */
        if (RIG_IS_K4_FAMILY) { rig_invalidate_cache_mode(rig, RIG_VFO_B); }
        SNPRINTF(buf, sizeof(buf), "MD%c;MD$%c", c, c);
    }

    if (k3_packet)
    {
        err = k3_set_data_mode(rig, vfo, c, '0');

        if (err == RIG_OK && priv->split)
        {
            /* Preserve the existing same-mode behavior when split is active. */
            vfo_t other = vfo == RIG_VFO_B ? RIG_VFO_A : RIG_VFO_B;
            rig_invalidate_cache_mode(rig, other);
            err = k3_set_data_mode(rig, other, c, '0');
        }
    }
    else
    {
        err = kenwood_transaction(rig, buf, NULL, 0);
    }

    if (err != RIG_OK) { return err; }

    if (width != RIG_PASSBAND_NOCHANGE)
    {
        char cmd_s[64];
        /* and set the requested bandwidth.  On my K3, the bandwidth is rounded
         * down to the nearest 50 Hz, i.e. sending BW0239; will cause the bandwidth
         * to be set to 2.350 kHz.  As the width must be divided by 10, 10 Hz values
         * between 0 and 4 round down to the nearest 100 Hz and values between 5
         * and 9 round down to the nearest 50 Hz.
         *
         * width string value must be padded with leading '0' to equal four
         * characters.
         */

        /* passband widths vary by mode so gather lower and upper limits */
        //pbwidth_t pb_nar = rig_passband_narrow(rig, mode);
        //pbwidth_t pb_wid = rig_passband_wide(rig, mode);

        if (width < 0)
        {
            width = labs(width);
        }

        if (width == RIG_PASSBAND_NORMAL)
        {
            width = rig_passband_normal(rig, mode);
        }

#if 0
        else if (width < pb_nar)
        {
            width = pb_nar;
        }
        else if (width > pb_wid)
        {
            width = pb_wid;
        }

#endif
        width += 9;  // rounds to 10 Hz

        if (width > 99999) { width = 99999; }

        if (vfo == RIG_VFO_B)
        {
            SNPRINTF(cmd_s, sizeof(cmd_s), "BW$%04ld", width / 10);
        }
        else
        {
            SNPRINTF(cmd_s, sizeof(cmd_s), "BW%04ld", width / 10);
        }

        err = kenwood_transaction(rig, cmd_s, NULL, 0);

        if (err != RIG_OK)
        {
            return err;
        }
    }

    /* Now set data sub-mode.  K3 needs to be in a DATA mode before setting
     * the sub-mode.
     */
    if (!k3_packet && (mode == RIG_MODE_PKTLSB || mode == RIG_MODE_PKTUSB
                       || mode == RIG_MODE_RTTY || mode == RIG_MODE_RTTYR))
    {
        err = kenwood_transaction(rig, cmd_m, NULL, 0);

        if (err != RIG_OK)
        {
            return err;
        }
    }

    return RIG_OK;
}

static int k4_valid_frequency(freq_t freq)
{
    return freq >= kHz(100) && freq <= 99999999999.0;
}

static int k4_read_value(RIG *rig, const char *command, freq_t *value,
                         int64_t deadline)
{
    char reply[KENWOOD_MAX_BUF_LEN];
    size_t length = command[1] == 'T' ? 3 : 13;
    size_t i;
    int retval = kenwood_transaction_k4_read_until(rig, command, reply,
                 sizeof(reply), deadline);

    if (retval != RIG_OK) { return retval; }

    if (strlen(reply) != length) { return -RIG_EPROTO; }

    for (i = 2; i < length; i++)
    {
        if (!isdigit((unsigned char)reply[i])) { return -RIG_EPROTO; }
    }

    *value = strtod(reply + 2, NULL);

    if (command[1] == 'T')
    {
        if (*value > 1) { return -RIG_EPROTO; }
    }
    else if (!k4_valid_frequency(*value))
    {
        return -RIG_EPROTO;
    }

    return RIG_OK;
}

static int k4_confirm_value(RIG *rig, const char *command, freq_t requested,
                            freq_t *observed, int *confirmed, int matches)
{
    int64_t deadline = rig_monotonic_ms() + RIGPORT(rig)->timeout;
    const int settle_interval_ms = 50;
    freq_t previous = -1;
    int settle_ms = matches ? settle_interval_ms : 0;
    int retained = 0;

    *confirmed = 0;

    while (deadline - rig_monotonic_ms() > settle_ms)
    {
        freq_t sample;
        int retval;

        if (settle_ms) { hl_usleep(settle_ms * 1000); }
        if (rig_monotonic_ms() >= deadline) { break; }

        retval = k4_read_value(rig, command, &sample, deadline);
        /* K4NET finishes each admitted exchange under its own timeout.
         * A lost reply takes precedence over earlier retained values. */
        if (!RIG_IS_K4NET && retval == -RIG_ETIMEOUT) { break; }
        if (retval != RIG_OK) { return retval; }
        if (!RIG_IS_K4NET && rig_monotonic_ms() >= deadline) { break; }

        *observed = sample;
        matches = *observed == requested ? matches + 1 : 0;

        /* CAT replies are untagged: a matching notification can precede rollback.
         * Confirm with another query after the existing frequency settle interval.
         */
        if (matches == 2)
        {
            *confirmed = 1;
            return RIG_OK;
        }

        retained = *observed != requested && *observed == previous;
        previous = *observed;
        settle_ms = settle_interval_ms;
    }

    if (retained)
    {
        rig_debug(RIG_DEBUG_ERR, "%s: K4 %s requested %.0f, retained %.0f\n",
                  __func__, command, requested, *observed);
        *confirmed = 1;
        return -RIG_ERJCTED;
    }

    return -RIG_ETIMEOUT;
}

static void k4_invalidate_state(RIG *rig)
{
    struct kenwood_priv_data *priv = STATE(rig)->priv;

    priv->cache_start.tv_sec = 0;
    rig_invalidate_cache(rig);
    rig_invalidate_cache_current_freq(rig);
}

static void k4_observe_split(RIG *rig, split_t split)
{
    struct kenwood_priv_data *priv = STATE(rig)->priv;
    vfo_t txvfo = split == RIG_SPLIT_ON ? RIG_VFO_B : RIG_VFO_A;

    priv->split = split;
    priv->tx_vfo = txvfo;
    rig_set_split_routing_state(rig, split, RIG_VFO_A, txvfo);
}

static int k4_set_freq(RIG *rig, vfo_t vfo, freq_t freq)
{
    struct rig_cache_routing_snapshot routing;
    char command[3];
    char setter[16];
    freq_t observed;
    int confirmed = 0;
    int retval;

    rig_get_cache_routing_snapshot(rig, &routing);

    if (vfo == RIG_VFO_CURR || vfo == RIG_VFO_VFO) { vfo = routing.current_vfo; }

    if (vfo == RIG_VFO_RX) { vfo = routing.rx_vfo; }

    if (vfo == RIG_VFO_TX) { vfo = routing.tx_vfo; }

    if (vfo == RIG_VFO_MAIN) { vfo = RIG_VFO_A; }

    if (vfo == RIG_VFO_SUB) { vfo = RIG_VFO_B; }

    if (vfo != RIG_VFO_A && vfo != RIG_VFO_B) { return -RIG_EINVAL; }

    if (!k4_valid_frequency(freq))
    {
        return -RIG_EINVAL;
    }

    freq = trunc(freq);
    SNPRINTF(command, sizeof(command), "F%c", vfo == RIG_VFO_A ? 'A' : 'B');
    rig_set_cache_freq(rig, vfo, 0);
    retval = k4_read_value(rig, command, &observed, 0);

    if (retval != RIG_OK) { return retval; }

    if (observed == freq)
    {
        retval = k4_confirm_value(rig, command, freq, &observed, &confirmed, 1);
    }
    else
    {
        SNPRINTF(setter, sizeof(setter), "%s%011"PRIll, command, (int64_t)freq);
        k4_invalidate_state(rig);
        retval = kenwood_transaction_k4_set_once(rig, setter);

        if (retval == RIG_OK)
        {
            retval = k4_confirm_value(rig, command, freq, &observed, &confirmed, 0);
        }
    }

    /* Error returns bypass the core's conversion from CAT Hz to API units. */
    rig_set_cache_freq(rig, vfo, 0);

    if (confirmed && retval == RIG_OK) { rig_set_cache_freq(rig, vfo, observed); }

    return retval;
}

static int k4_get_split_vfo(RIG *rig, vfo_t vfo, split_t *split, vfo_t *txvfo)
{
    freq_t observed;
    int retval = k4_read_value(rig, "FT", &observed, 0);

    if (retval != RIG_OK)
    {
        k4_invalidate_state(rig);
        return retval;
    }

    *split = observed == 1 ? RIG_SPLIT_ON : RIG_SPLIT_OFF;
    *txvfo = *split == RIG_SPLIT_ON ? RIG_VFO_B : RIG_VFO_A;
    k4_observe_split(rig, *split);
    return RIG_OK;
}

static int k4_set_split_vfo(RIG *rig, vfo_t vfo, split_t split, vfo_t txvfo)
{
    struct rig_cache_routing_snapshot routing;
    freq_t observed;
    int confirmed = 0;
    int retval;

    rig_get_cache_routing_snapshot(rig, &routing);

    if (vfo == RIG_VFO_OTHER)
    {
        vfo = vfo_fixup_from_snapshot(rig, vfo, split, &routing, __func__, __LINE__);
    }

    if (txvfo == RIG_VFO_OTHER)
    {
        txvfo = vfo_fixup_from_snapshot(rig, txvfo, split, &routing, __func__, __LINE__);
    }

    if (vfo == RIG_VFO_CURR || vfo == RIG_VFO_VFO
            || vfo == RIG_VFO_RX || vfo == RIG_VFO_MAIN) { vfo = RIG_VFO_A; }

    if (vfo == RIG_VFO_SUB) { vfo = RIG_VFO_B; }

    if (txvfo == RIG_VFO_CURR || txvfo == RIG_VFO_VFO || txvfo == RIG_VFO_TX)
    { txvfo = split == RIG_SPLIT_ON ? RIG_VFO_B : RIG_VFO_A; }

    if (txvfo == RIG_VFO_MAIN || txvfo == RIG_VFO_RX) { txvfo = RIG_VFO_A; }

    if (txvfo == RIG_VFO_SUB) { txvfo = RIG_VFO_B; }

    if ((split != RIG_SPLIT_OFF && split != RIG_SPLIT_ON)
            || (vfo != RIG_VFO_A && vfo != RIG_VFO_B)
            || (txvfo != RIG_VFO_A && txvfo != RIG_VFO_B)
            || (split == RIG_SPLIT_ON
                && (vfo != RIG_VFO_A || txvfo != RIG_VFO_B)))
    { return -RIG_EINVAL; }

    k4_invalidate_state(rig);
    retval = k4_read_value(rig, "FT", &observed, 0);

    if (retval != RIG_OK) { return retval; }

    k4_observe_split(rig, observed == 1 ? RIG_SPLIT_ON : RIG_SPLIT_OFF);

    if (observed == split)
    {
        retval = k4_confirm_value(rig, "FT", split, &observed, &confirmed, 1);
    }
    else
    {
        /* FR cancels K4 split; FT alone changes routing without retuning VFO B. */
        retval = kenwood_transaction_k4_set_once(rig,
                                              split == RIG_SPLIT_ON ? "FT1" : "FT0");

        if (retval == RIG_OK)
        {
            retval = k4_confirm_value(rig, "FT", split, &observed, &confirmed, 0);
        }
    }

    if (confirmed)
    {
        k4_observe_split(rig, observed == 1 ? RIG_SPLIT_ON : RIG_SPLIT_OFF);
        return retval;
    }

    k4_invalidate_state(rig);
    return retval;
}

static int k4_set_split_freq_mode(RIG *rig, vfo_t vfo, freq_t freq,
                                  rmode_t mode, pbwidth_t width)
{
    rmode_t current;
    pbwidth_t current_width;
    int err = rig_set_freq(rig, RIG_VFO_B, freq);

    if (err != RIG_OK) { return err; }

    if (mode != RIG_MODE_NONE || width != RIG_PASSBAND_NOCHANGE)
    {
        err = k3_get_split_mode(rig, RIG_VFO_B, &current, &current_width);

        if (err != RIG_OK) { return err; }

        if (mode == RIG_MODE_NONE) { mode = current; }

        if (mode != current || width != RIG_PASSBAND_NOCHANGE)
        {
            /* Only B belongs to this request, even if split was already on. */
            err = k3_write_mode(rig, RIG_VFO_B, mode, width, 0);
            k4_invalidate_state(rig);

            if (err != RIG_OK) { return err; }

            err = k3_get_split_mode(rig, RIG_VFO_B, &current, &current_width);

            if (err != RIG_OK) { return err; }

            if (mode != current) { return -RIG_ERJCTED; }
        }
    }

    return rig_set_split_vfo(rig, RIG_VFO_A, RIG_SPLIT_ON, RIG_VFO_B);
}

static int k4_set_split_mode(RIG *rig, vfo_t vfo, rmode_t mode,
                             pbwidth_t width)
{
    split_t initial, observed;
    vfo_t tx_vfo;
    rmode_t actual = RIG_MODE_NONE;
    pbwidth_t actual_width;
    int err, restore;

    if (mode == RIG_MODE_NONE && width == RIG_PASSBAND_NOCHANGE) { return RIG_OK; }

    rig_lock(rig, 1);
    err = k4_get_split_vfo(rig, RIG_VFO_A, &initial, &tx_vfo);

    if (err == RIG_OK && mode == RIG_MODE_NONE)
    {
        err = k3_get_split_mode(rig, RIG_VFO_B, &mode, &actual_width);
    }

    if (err == RIG_OK)
    {
        rig_invalidate_cache_mode(rig, RIG_VFO_B);
        err = k3_write_mode(rig, RIG_VFO_B, mode, width, 0);

        if (err == RIG_OK)
        {
            err = k3_get_split_mode(rig, RIG_VFO_B, &actual, &actual_width);

            if (err == RIG_OK && actual != mode) { err = -RIG_ERJCTED; }
        }

        /* The radio can cancel split while changing a mode. */
        restore = k4_get_split_vfo(rig, RIG_VFO_A, &observed, &tx_vfo);

        if (restore == RIG_OK && observed != initial)
        {
            restore = k4_set_split_vfo(rig, RIG_VFO_A, initial,
                                       initial == RIG_SPLIT_ON ? RIG_VFO_B : RIG_VFO_A);
        }

        if (err == RIG_OK) { err = restore; }

        if (err == RIG_OK) { rig_set_cache_mode(rig, RIG_VFO_B, actual, actual_width); }
    }

    rig_lock(rig, 0);
    return err;
}

/* Elecraft rigs don't really know about swappings vfos.
 * We just emulate them so rigctl can work correctly.
 */

static int k3_set_vfo(RIG *rig, vfo_t vfo)
{
    ENTERFUNC;

    // we emulate vfo selection for Elecraft
    rig_set_current_vfo_state(rig, vfo);

    RETURNFUNC(RIG_OK);
}

static int k3_get_dcd(RIG *rig, vfo_t vfo, dcd_t *dcd)
{
    const struct kenwood_priv_data *priv = STATE(rig)->priv;
    const bool sub = vfo == RIG_VFO_B || vfo == RIG_VFO_SUB;
    char status[9];

    if (!dcd)
    {
        return -RIG_EINVAL;
    }

    if (!priv->has_k3_squelch_status)
    {
        return -RIG_ENAVAIL;
    }

    int retval = kenwood_safe_transaction(rig, "IC", status, sizeof(status), 7);

    if (retval != RIG_OK)
    {
        return retval;
    }

    for (size_t i = 2; i < 7; i++)
    {
        if (!(status[i] & 0x80))
        {
            return -RIG_EPROTO;
        }
    }

    /* BSET can invalidate IC flags. Byte b bit 0 marks sub RX on
     * (Elecraft G5, Table 4). */
    if ((status[2] & 0x40) || (sub && !(status[3] & 0x01)))
    {
        return -RIG_ENAVAIL;
    }

    *dcd = (status[6] & (sub ? 0x08 : 0x10)) ? RIG_DCD_OFF : RIG_DCD_ON;
    return RIG_OK;
}

static int k3_get_vfo(RIG *rig, vfo_t *vfo)
{
    ENTERFUNC;

    *vfo = rig_get_current_vfo_state(rig);

    RETURNFUNC(RIG_OK);
}

/* Support the RC command for clearing RIT/XIT,
 *
 * token    Defined in elecraft.h or this file
 * val      Type depends on token type from confparams structure:
 *      NUMERIC: val.f
 *      COMBO: val.i, starting from 0 Index to a string table.
 *      STRING: val.cs for set, val.s for get
 *      CHECKBUTTON: val.i 0/1
 *
 * See Private Elecraft extra levels definitions in elecraft.c and
 * private token #define in elecraft.h
 */
static int k3_set_ext_level(RIG *rig, vfo_t vfo, hamlib_token_t token,
                            value_t val)
{
    char buf[10];

    rig_debug(RIG_DEBUG_VERBOSE, "%s called\n", __func__);

    if (RIG_IS_K4NET && !rig_ext_lookup_tok(rig, token))
    {
        return -RIG_ENAVAIL;
    }

    switch (token)
    {
    case TOK_RIT_CLR:
        return kenwood_transaction(rig, "RC", NULL, 0);

    case TOK_ESSB:
        SNPRINTF(buf, sizeof(buf), "ES%c", (val.i == 0) ? '0' : '1');
        return kenwood_transaction(rig, buf, NULL, 0);

    case TOK_RX_ANT:
        SNPRINTF(buf, sizeof(buf), "AR%c", (val.i == 0) ? '0' : '1');
        return kenwood_transaction(rig, buf, NULL, 0);

    case TOK_LINK_VFOS:
        SNPRINTF(buf, sizeof(buf), "LN%c", (val.i == 0) ? '0' : '1');
        return kenwood_transaction(rig, buf, NULL, 0);

    case TOK_TX_METER:
        SNPRINTF(buf, sizeof(buf), "TM%c", val.i + '0');
        return kenwood_transaction(rig, buf, NULL, 0);

    case TOK_IF_NB:
        return k3_set_nb_level(rig, -1, val.f / 21.0f);

    default:
        rig_debug(RIG_DEBUG_WARN, "%s: Unsupported set_ext_level %s\n", __func__,
                  rig_strlevel(token));
        return -RIG_EINVAL;
    }
}


/* Support the FI command for reading the IF center frequency,
 * useful for panadapters and such that need to know the IF center.
 * TQ command is a quick transmit status query--K2/K3 only.
 *
 * token    Defined in elecraft.h or this file
 * val      Type depends on token type from confparams structure:
 *      NUMERIC: val.f
 *      COMBO: val.i, starting from 0 Index to a string table.
 *      STRING: val.cs for set, val.s for get
 *      CHECKBUTTON: val.i 0/1
 */
static int k3_get_ext_level(RIG *rig, vfo_t vfo, hamlib_token_t token,
                            value_t *val)
{
    char buf[KENWOOD_MAX_BUF_LEN];
    int err;

    rig_debug(RIG_DEBUG_VERBOSE, "%s called\n", __func__);

    if (!val)
    {
        return -RIG_EINVAL;
    }

    if (RIG_IS_K4NET && !rig_ext_lookup_tok(rig, token))
    {
        return -RIG_ENAVAIL;
    }

    switch (token)
    {
    case TOK_IF_FREQ:
        err = kenwood_safe_transaction(rig, "FI", buf, KENWOOD_MAX_BUF_LEN, 6);

        if (err != RIG_OK)
        {
            return err;
        }

        val->f = 8210000.0 + (float) atoi(&buf[2]);
        break;

    case TOK_TX_STAT:
        return get_kenwood_func(rig, "TQ", &val->i);

    case TOK_ESSB:
        return get_kenwood_func(rig, "ES", &val->i);

    case TOK_RX_ANT:
        return get_kenwood_func(rig, "AR", &val->i);

    case TOK_LINK_VFOS:
        return get_kenwood_func(rig, "LN", &val->i);

    case TOK_TX_METER:
        return get_kenwood_func(rig, "TM", &val->i);

    case TOK_IF_NB:
    {
        float if_nb;
        err = k3_get_nb_level(rig, NULL, &if_nb);

        if (err != RIG_OK)
        {
            return err;
        }

        val->f = (float)((int)(if_nb * 21.0f));
        break;
    }

    default:
        rig_debug(RIG_DEBUG_WARN, "%s: Unsupported get_ext_level %s\n", __func__,
                  rig_strlevel(token));
        return -RIG_EINVAL;
    }

    return RIG_OK;
}


/*
 * k3_set_rit() -- Differs from from generic Kenwood function as K3 can set
 * RIT to an arbitrary offset.  When rit == 0, the RIT offset is cleared.
 */
static int k3_set_rit(RIG *rig, vfo_t vfo, shortfreq_t rit)
{
    int err;

    rig_debug(RIG_DEBUG_VERBOSE, "%s called\n", __func__);

    err = set_rit_xit(rig, rit);

    if (err != RIG_OK)
    {
        return err;
    }

    return RIG_OK;
}


/*
 * k3_set_xit() -- Differs from from generic Kenwood function as K3 can set
 * XIT to an arbitrary offset.  When rit == 0, the XIT offset is cleared.
 */
static int k3_set_xit(RIG *rig, vfo_t vfo, shortfreq_t rit)
{
    int err;

    rig_debug(RIG_DEBUG_VERBOSE, "%s called\n", __func__);

    err = set_rit_xit(rig, rit);

    if (err != RIG_OK)
    {
        return err;
    }

    return RIG_OK;
}


/* VFO A is always the receive VFO. FT reports the applied assignment. */
static int k3_get_split_vfo(RIG *rig, vfo_t vfo, split_t *split, vfo_t *tx_vfo)
{
    char buf[5];
    struct kenwood_priv_data *priv = STATE(rig)->priv;
    int err = kenwood_safe_transaction(rig, "FT", buf, sizeof(buf), 3);

    if (err != RIG_OK) { return err; }

    if (buf[2] != '0' && buf[2] != '1') { return -RIG_EPROTO; }

    *split = buf[2] == '1' ? RIG_SPLIT_ON : RIG_SPLIT_OFF;
    *tx_vfo = *split == RIG_SPLIT_ON ? RIG_VFO_B : RIG_VFO_A;
    priv->split = *split;
    priv->tx_vfo = *tx_vfo;
    rig_set_split_routing_state(rig, *split, RIG_VFO_A, *tx_vfo);
    return RIG_OK;
}

static int k3_set_split_vfo(RIG *rig, vfo_t vfo, split_t split, vfo_t tx_vfo)
{
    split_t actual;
    vfo_t actual_tx_vfo;
    int err;

    if (split != RIG_SPLIT_ON && split != RIG_SPLIT_OFF)
    {
        return -RIG_EINVAL;
    }

    if (split == RIG_SPLIT_ON && tx_vfo != RIG_VFO_B)
    {
        return -RIG_ENAVAIL;
    }

    err = k3_get_split_vfo(rig, vfo, &actual, &actual_tx_vfo);

    if (err != RIG_OK || actual == split) { return err; }

    err = kenwood_transaction(rig, split == RIG_SPLIT_ON ? "FT1" : "FR0",
                              NULL, 0);

    if (err != RIG_OK) { return err; }

    err = k3_get_split_vfo(rig, vfo, &actual, &actual_tx_vfo);

    if (err != RIG_OK) { return err; }

    return actual == split ? RIG_OK : -RIG_ERJCTED;
}

static int k3_set_split_freq_mode(RIG *rig, vfo_t vfo, freq_t tx_freq,
                                  rmode_t tx_mode, pbwidth_t tx_width)
{
    int err = rig_set_freq(rig, RIG_VFO_B, tx_freq);

    if (err != RIG_OK) { return err; }

    if (tx_mode != RIG_MODE_NONE || tx_width != RIG_PASSBAND_NOCHANGE)
    {
        if (tx_mode == RIG_MODE_NONE)
        {
            pbwidth_t width;
            err = k3_get_split_mode(rig, RIG_VFO_B, &tx_mode, &width);

            if (err != RIG_OK) { return err; }
        }

        err = k3_set_split_mode(rig, RIG_VFO_B, tx_mode, tx_width);

        if (err != RIG_OK) { return err; }
    }

    /* Band recall and incompatible modes can both leave split off. */
    return k3_set_split_vfo(rig, RIG_VFO_A, RIG_SPLIT_ON, RIG_VFO_B);
}

static int k3_set_data_mode(RIG *rig, vfo_t vfo, char md, char dt)
{
    char buf[6];
    char mode_cmd[5];
    char data_cmd[] = "DT0";
    const char *query = vfo == RIG_VFO_B ? "MD$" : "MD";
    size_t len = strlen(query);
    int err = kenwood_safe_transaction(rig, query, buf, sizeof(buf), len + 1);

    if (err != RIG_OK) { return err; }

    /* Select DATA before DT. Changing DT can recall its saved orientation. */
    if (buf[len] != '6' && buf[len] != '9')
    {
        SNPRINTF(mode_cmd, sizeof(mode_cmd), "%s6", query);
        err = kenwood_transaction(rig, mode_cmd, NULL, 0);

        if (err != RIG_OK) { return err; }
    }

    err = kenwood_safe_transaction(rig, "DT", buf, sizeof(buf), 3);

    if (err != RIG_OK) { return err; }

    if (buf[2] < '0' || buf[2] > '3') { return -RIG_EPROTO; }

    if (buf[2] != dt)
    {
        data_cmd[2] = dt;
        rig_invalidate_cache_mode(rig, RIG_VFO_A);
        rig_invalidate_cache_mode(rig, RIG_VFO_B);
        err = kenwood_transaction(rig, data_cmd, NULL, 0);

        if (err != RIG_OK) { return err; }

        err = kenwood_safe_transaction(rig, "DT", buf, sizeof(buf), 3);

        if (err != RIG_OK) { return err; }

        if (buf[2] < '0' || buf[2] > '3') { return -RIG_EPROTO; }

        if (buf[2] != dt) { return -RIG_ERJCTED; }
    }

    err = kenwood_safe_transaction(rig, query, buf, sizeof(buf), len + 1);

    if (err != RIG_OK || buf[len] == md) { return err; }

    SNPRINTF(mode_cmd, sizeof(mode_cmd), "%s%c", query, md);
    err = kenwood_transaction(rig, mode_cmd, NULL, 0);

    if (err != RIG_OK) { return err; }

    err = kenwood_safe_transaction(rig, query, buf, sizeof(buf), len + 1);

    if (err != RIG_OK) { return err; }

    return buf[len] == md ? RIG_OK : -RIG_ERJCTED;
}

/*
 * The K3 *always* uses VFOB for TX.
 */
static int k3_set_split_mode(RIG *rig, vfo_t vfo, rmode_t tx_mode,
                             pbwidth_t tx_width)
{
    struct kenwood_priv_caps *caps = kenwood_caps(rig);
    char buf[32];
    int kmode;
    int err;
    char dt = '\0';
    const int is_k3 = RIG_IS_K3 || RIG_IS_K3S;

    rig_debug(RIG_DEBUG_VERBOSE, "%s called\n", __func__);

    switch (tx_mode)
    {
    case RIG_MODE_PKTLSB:
        dt = '0';
        tx_mode = RIG_MODE_RTTYR;
        break;

    case RIG_MODE_PKTUSB:
        dt = '0';
        tx_mode = RIG_MODE_RTTY;
        break;

    case RIG_MODE_RTTY:
    case RIG_MODE_RTTYR:
        dt = '0' + K3_MODE_FSK_D;
        break;

    default:
        break;
    }

    kmode = rmode2kenwood(tx_mode, caps->mode_table);

    if (kmode < 0)
    {
        rig_debug(RIG_DEBUG_WARN, "%s: unsupported mode '%s'\n",
                  __func__, rig_strrmode(tx_mode));
        return -RIG_EINVAL;
    }

    if (is_k3)
    {
        rig_invalidate_cache_mode(rig, RIG_VFO_B);
    }

    if (is_k3 && dt)
    {
        err = k3_set_data_mode(rig, RIG_VFO_B, '0' + kmode, dt);
    }
    else
    {
        SNPRINTF(buf, sizeof(buf), "MD$%c", '0' + kmode);
        err = kenwood_transaction(rig, buf, NULL, 0);

        if (err == RIG_OK && is_k3)
        {
            err = kenwood_safe_transaction(rig, "MD$", buf, sizeof(buf), 4);

            if (err == RIG_OK && buf[3] != '0' + kmode)
            {
                err = -RIG_ERJCTED;
            }
        }
    }

    if (err != RIG_OK) { return err; }

    if (tx_width != RIG_PASSBAND_NOCHANGE)
    {
        char cmd_s[32];
        /* and set the requested bandwidth.  On my K3, the bandwidth is rounded
         * down to the nearest 50 Hz, i.e. sending BW0239; will cause the bandwidth
         * to be set to 2.350 kHz.  As the width must be divided by 10, 10 Hz values
         * between 0 and 4 round down to the nearest 100 Hz and values between 5
         * and 9 round down to the nearest 50 Hz.
         *
         * tx_width string value must be padded with leading '0' to equal four
         * characters.
         */

        /* passband widths vary by mode so gather lower and upper limits */
        //pbwidth_t pb_nar = rig_passband_narrow(rig, tx_mode);
        //pbwidth_t pb_wid = rig_passband_wide(rig, tx_mode);

        if (tx_width < 0)
        {
            tx_width = labs(tx_width);
        }

        if (tx_width == RIG_PASSBAND_NORMAL)
        {
            tx_width = rig_passband_normal(rig, tx_mode);
        }

#if 0
        else if (tx_width < pb_nar)
        {
            tx_width = pb_nar;
        }
        else if (tx_width > pb_wid)
        {
            tx_width = pb_wid;
        }

#endif

        SNPRINTF(cmd_s, sizeof(cmd_s), "BW$%04ld", tx_width / 10);
        err = kenwood_transaction(rig, cmd_s, NULL, 0);

        if (err != RIG_OK)
        {
            return err;
        }
    }

    return RIG_OK;
}


static int split_mode_query(RIG *rig, const char *command, char *reply,
                            size_t expected)
{
    if (!RIG_IS_K4NET)
    {
        return kenwood_safe_transaction(rig, command, reply, KENWOOD_MAX_BUF_LEN,
                                        expected);
    }

    int rc = kenwood_transaction_k4_read(rig, command, reply, KENWOOD_MAX_BUF_LEN);

    if (rc == RIG_OK && strlen(reply) != expected) { return -RIG_EPROTO; }

    return rc;
}

/* The K3 *always* uses VFOB for TX. */
static int k3_get_split_mode(RIG *rig, vfo_t vfo, rmode_t *tx_mode,
                             pbwidth_t *tx_width)
{
    char buf[KENWOOD_MAX_BUF_LEN];
    int err;
    rmode_t temp_m;
    const char *cmd_data = "DT";
    struct kenwood_priv_caps *caps = kenwood_caps(rig);
    const struct kenwood_priv_data *priv = STATE(rig)->priv;
    const int is_k4 = priv->is_k4 || priv->is_k4d || priv->is_k4hd;

    rig_debug(RIG_DEBUG_VERBOSE, "%s called\n", __func__);

    if (!tx_mode || !tx_width)
    {
        return -RIG_EINVAL;
    }

    if (is_k4)
    {
        cmd_data = "DT$";
    }

    err = split_mode_query(rig, "MD$", buf, 4);

    if (err != RIG_OK)
    {
        return err;
    }

    temp_m = kenwood2rmode(buf[3] - '0', caps->mode_table);

    if (temp_m == RIG_MODE_RTTY)
    {
        err = split_mode_query(rig, cmd_data, buf, strlen(cmd_data) + 1);

        if (err != RIG_OK)
        {
            rig_debug(RIG_DEBUG_VERBOSE, "%s: Cannot read K3 DT value\n",
                      __func__);
            return err;
        }

        switch (atoi(&buf[strlen(cmd_data)]))
        {
        case K3_MODE_DATA_A:
        case K3_MODE_PSK_D:
            *tx_mode = RIG_MODE_PKTUSB;
            break;

        case K3_MODE_AFSK_A:
            *tx_mode = RIG_MODE_PKTLSB;
            break;

        default:
            *tx_mode = temp_m;
            break;
        }
    }
    else if (temp_m == RIG_MODE_RTTYR)
    {
        err = split_mode_query(rig, cmd_data, buf, strlen(cmd_data) + 1);

        if (err != RIG_OK)
        {
            rig_debug(RIG_DEBUG_VERBOSE, "%s: Cannot read K3 DT value\n",
                      __func__);
            return err;
        }

        switch (atoi(&buf[strlen(cmd_data)]))
        {
        case K3_MODE_DATA_A:
        case K3_MODE_PSK_D:
            *tx_mode = RIG_MODE_PKTLSB;
            break;

        case K3_MODE_AFSK_A:
            *tx_mode = RIG_MODE_PKTUSB;
            break;

        case K3_MODE_FSK_D:
            if (is_k4 || RIG_IS_K3 || RIG_IS_K3S) { *tx_mode = temp_m; }

            break;

        default:
            *tx_mode = temp_m;
            break;
        }
    }
    else
    {
        *tx_mode = temp_m;
    }

    /* The K3 is not limited to specific filter widths so we can query
     * the actual bandwidth using the BW$ command
     */
    err = split_mode_query(rig, "BW$", buf, 7);

    if (err != RIG_OK)
    {
        rig_debug(RIG_DEBUG_VERBOSE, "%s: Cannot read K3 BW$ value\n", __func__);
        return err;
    }

    *tx_width = atoi(&buf[3]) * 10;

    return RIG_OK;
}

static int k3_get_maxpower(RIG *rig)
{
    //int retval;
    int maxpower = 15; // K3 default power level
    //char levelbuf[KENWOOD_MAX_BUF_LEN];
    const struct kenwood_priv_data *priv = STATE(rig)->priv;

    // default range is 0-15 if there is no KPA3 installed
    if (priv->has_kpa3 || priv->has_kpa100)
    {
        maxpower = 110;
    }
    else if (RIG_IS_KX2 || RIG_IS_KX3)
    {

        int bandnum = -1;
        char levelbuf[KENWOOD_MAX_BUF_LEN];
        int retval = kenwood_safe_transaction(rig, "BN", levelbuf, KENWOOD_MAX_BUF_LEN,
                                              4);

        if (retval != RIG_OK) { return retval; }

        sscanf(levelbuf, "BN%d", &bandnum);

        switch (bandnum)
        {
        case 1:
        case 2:
        case 3:
        case 4:
        case 5:
            maxpower = 15;
            break;

        case 0: // 160M
        case 6: // 17M
        case 7: // 15M
        case 8: // 12M
        case 9: // 10M
            maxpower = 12;
            break;

        case 10: // 6M
            maxpower = 10;
            break;

        default: // are transverters all limited to 3W??
            maxpower = 3;
            break;
        }
    }

    rig_debug(RIG_DEBUG_TRACE, "%s: maxpower=%d\n", __func__, maxpower);
    return maxpower;
}

static int k3_power2mW(RIG *rig,
                       unsigned int *mwpower,
                       float power,
                       freq_t freq,
                       rmode_t mode)
{
    char buf[32];
    snprintf(buf, sizeof(buf), "%.0f", power * k3_get_maxpower(rig) * 1000);
    *mwpower = atoi(buf);
    return RIG_OK;
}

static unsigned int k4_nominal_max_mw(RIG *rig)
{
    const struct kenwood_priv_data *priv = STATE(rig)->priv;
    return priv->has_kpa3 ? K4_QRO_MAX_MW : K4_QRP_MAX_MW;
}

static int k4_power2mW(RIG *rig, unsigned int *mwpower, float power,
                       freq_t freq, rmode_t mode)
{
    if (!isfinite(power) || power < 0.0f || power > 1.0f)
    {
        return -RIG_EINVAL;
    }

    *mwpower = (unsigned int)lround((double)power * k4_nominal_max_mw(rig));
    return RIG_OK;
}

static int k4_mW2power(RIG *rig, float *power, unsigned int mwpower,
                       freq_t freq, rmode_t mode)
{
    unsigned int maximum = k4_nominal_max_mw(rig);
    *power = fminf((float)mwpower / maximum, 1.0f);
    return mwpower > maximum ? RIG_ETRUNC : RIG_OK;
}

static int k4_read_configured_power(RIG *rig, unsigned int *mwpower)
{
    char reply[16];
    int rc = kenwood_transaction(rig, "PCX", reply, sizeof(reply));

    if (rc != RIG_OK) { return rc; }

    unsigned int units;

    if (strlen(reply) != 6 || strspn(reply + 2, "0123456789") != 3
            || sscanf(reply, "PC%3u", &units) != 1 || units == 0)
    {
        return -RIG_EPROTO;
    }

    switch (reply[5])
    {
    case 'L':
        if (units * 100 > K4_QRP_MAX_MW) { return -RIG_EPROTO; }

        *mwpower = units * 100;
        return RIG_OK;

    case 'H':
        if (units * 1000 > k4_nominal_max_mw(rig)) { return -RIG_EPROTO; }

        *mwpower = units * 1000;
        return RIG_OK;

    case 'X':
        return units <= 100 ? -RIG_ENAVAIL : -RIG_EPROTO;

    default:
        return -RIG_EPROTO;
    }
}

static int k4_set_level(RIG *rig, vfo_t vfo, setting_t level, value_t val)
{
    if (level != RIG_LEVEL_RFPOWER) { return k3_set_level(rig, vfo, level, val); }

    unsigned int requested;
    int rc = k4_power2mW(rig, &requested, val.f, 0, RIG_MODE_NONE);

    if (rc != RIG_OK) { return rc; }

    int low = requested <= K4_QRP_MAX_MW;
    unsigned int units = low ? (requested + 50) / 100 : (requested + 500) / 1000;

    if (units == 0) { return -RIG_EINVAL; }

    /* Check the range before setting HF power on a transverter band. */
    unsigned int current;
    rc = k4_read_configured_power(rig, &current);

    if (rc != RIG_OK) { return rc; }

    char command[16];
    SNPRINTF(command, sizeof(command), "PC%03u%c", units, low ? 'L' : 'H');
    return kenwood_transaction_k4_set_once(rig, command);
}

static int k4_get_level(RIG *rig, vfo_t vfo, setting_t level, value_t *val)
{
    if (level != RIG_LEVEL_RFPOWER) { return k3_get_level(rig, vfo, level, val); }

    if (!val) { return -RIG_EINVAL; }

    unsigned int mwpower;
    int rc = k4_read_configured_power(rig, &mwpower);

    if (rc != RIG_OK) { return rc; }

    return k4_mW2power(rig, &val->f, mwpower, 0, RIG_MODE_NONE);
}

static int k3_set_level(RIG *rig, vfo_t vfo, setting_t level, value_t val)
{
    char levelbuf[16];
    int kenwood_val;
    float pwr;
    const struct kenwood_priv_data *priv = STATE(rig)->priv;

    rig_debug(RIG_DEBUG_VERBOSE, "%s called\n", __func__);

    if (RIG_LEVEL_IS_FLOAT(level))
    {
        kenwood_val = val.f * 255;
    }
    else
    {
        kenwood_val = val.i;
    }

    switch (level)
    {
    case RIG_LEVEL_AGC:
        switch (val.i)
        {
        case RIG_AGC_OFF:
            kenwood_val = 0;
            break;

        case RIG_AGC_SUPERFAST:
        case RIG_AGC_FAST:
            kenwood_val = 2;
            break;

        case RIG_AGC_MEDIUM:
        case RIG_AGC_SLOW:
            kenwood_val = 4;
            break;

        case RIG_AGC_USER:
        case RIG_AGC_AUTO:
            return -RIG_EINVAL;
        }

        SNPRINTF(levelbuf, sizeof(levelbuf), "GT%03d", kenwood_val);
        break;

    case RIG_LEVEL_ATT:
        if (priv->is_k3s)
        {
            if (val.i != 0 && val.i != 5 && val.i != 10 && val.i != 15)
            {
                return -RIG_EINVAL;
            }

            /* RA01 preserves the saved per-band ON level (Elecraft G5, RA). */
            int setting = val.i == 10 && priv->has_k3s_ra01 ? 1 : val.i;
            SNPRINTF(levelbuf, sizeof(levelbuf), "RA%02d", setting);
            break;
        }

        if (val.i == 0)
        {
            SNPRINTF(levelbuf, sizeof(levelbuf), "RA00");
        }
        else if (val.i == 10)
        {
            SNPRINTF(levelbuf, sizeof(levelbuf), "RA01");
        }
        else
        {
            int i;
            int foundit = 0;

            for (i = 0; i < HAMLIB_MAXDBLSTSIZ && STATE(rig)->attenuator[i]; i++)
            {
                if (val.i == STATE(rig)->attenuator[i])
                {
                    SNPRINTF(levelbuf, sizeof(levelbuf), "RA%02d", i + 1);
                    foundit = 1;
                    break;
                }
            }

            if (!foundit)
            {
                return -RIG_EINVAL;
            }
        }

        break;

    case RIG_LEVEL_MICGAIN:
        SNPRINTF(levelbuf, sizeof(levelbuf), "MG%03d", (int)(val.f * 60.0f));
        break;

    case RIG_LEVEL_COMP:
        SNPRINTF(levelbuf, sizeof(levelbuf), "CP%03d", (int)(val.f * 40.0f));
        break;

    case RIG_LEVEL_SQL:
        SNPRINTF(levelbuf, sizeof(levelbuf), "SQ%03d", (int)(val.f * 29.0f));
        break;

    case RIG_LEVEL_AF:
        SNPRINTF(levelbuf, sizeof(levelbuf), "AG%03d", (int)(val.f * 250.0f));
        break;

    case RIG_LEVEL_RF:
        SNPRINTF(levelbuf, sizeof(levelbuf), "RG%03d", (int)(val.f * 250.0f));
        break;

    case RIG_LEVEL_NR:
        return k3_set_nb_level(rig, val.f, -1);

    case RIG_LEVEL_MONITOR_GAIN:
        SNPRINTF(levelbuf, sizeof(levelbuf), "ML%03d", (int)(val.f * 60.0f));
        break;

    case RIG_LEVEL_RFPOWER:
        pwr = val.f * k3_get_maxpower(rig);
        SNPRINTF(levelbuf, sizeof(levelbuf), "PC%03.f%c", pwr > 15.0 ? pwr : 10.0 * pwr,
                 pwr > 15.0 ? '1' : '0');
        break;

    default:
        return kenwood_set_level(rig, vfo, level, val);
    }

    return kenwood_transaction(rig, levelbuf, NULL, 0);
}

/*
 * Handle S-meter (SM, SMH) level locally and pass rest to kenwood_get_level()
 */
static int k3_get_level(RIG *rig, vfo_t vfo, setting_t level, value_t *val)
{
    char levelbuf[16];
    int retval;
    int lvl;
    size_t len;
    const struct kenwood_priv_data *priv = STATE(rig)->priv;

    rig_debug(RIG_DEBUG_VERBOSE, "%s called\n", __func__);

    if (!val)
    {
        return -RIG_EINVAL;
    }

    switch (level)
    {
    case RIG_LEVEL_STRENGTH:
        /* As of FW rev 4.37 the K3 supports an 'SMH' command that
         * offers a higher resolution, 0-100 (mine went to 106),
         * rawstr value for more precise S-meter reporting.
         * The K4 answers RVM with its FP revision and SMH in dBm, so it is
         * read with SM in the K3 compatible format.
         */
        if (RIG_IS_K4 || priv->fw_rev_uint < 437)
        {
            cal_table_t str_cal = K3_SM_CAL;

            retval = kenwood_safe_transaction(rig, "SM", levelbuf, sizeof(levelbuf), 6);

            if (retval != RIG_OK)
            {
                return retval;
            }

            sscanf(levelbuf + 2, "%d", &val->i);  /* rawstr */

            val->i = (int) rig_raw2val(val->i, &str_cal);
        }
        else
        {
            cal_table_t str_cal = K3_SMH_CAL;

            retval = kenwood_safe_transaction(rig, "SMH", levelbuf, sizeof(levelbuf), 6);

            if (retval != RIG_OK)
            {
                return retval;
            }

            sscanf(levelbuf + 3, "%d", &val->i);  /* rawstr */

            val->i = (int) rig_raw2val(val->i, &str_cal);
        }

        break;

    case RIG_LEVEL_ALC:
    {
        int tx_mode;
        float alc;

        if (RIG_IS_K4_FAMILY)
        {
            int bars;
            retval = k4_get_bar_graph_level(rig, NULL, &bars);

            if (retval == RIG_OK) { val->f = bars; }

            return retval;
        }

        retval = k3_get_bar_graph_level(rig, NULL, NULL, &alc, &tx_mode);

        if (retval != RIG_OK)
        {
            return retval;
        }

        if (!tx_mode)
        {
            val->f = 0.0f;
            return RIG_OK;
        }

        if (alc < 0)
        {
            return -RIG_EINVAL;
        }

        val->f = alc;
        break;
    }

    case RIG_LEVEL_RFPOWER_METER:
    case RIG_LEVEL_RFPOWER_METER_WATTS:
    {
        int tx_mode;
        float pwr;

        if (RIG_IS_K4_FAMILY)
        {
            retval = kenwood_safe_transaction(rig, "PO", levelbuf,
                                              sizeof(levelbuf), 6);

            if (retval != RIG_OK)
            {
                return retval;
            }

            if (strspn(levelbuf + 2, "0123456789") != 4)
            {
                return -RIG_EPROTO;
            }

            unsigned int mwpower = atoi(levelbuf + 2) * 100;

            if (level == RIG_LEVEL_RFPOWER_METER_WATTS)
            {
                val->f = mwpower / 1000.0f;
            }
            else
            {
                /* A relative reading saturates at nominal full scale. */
                k4_mW2power(rig, &val->f, mwpower, 0, RIG_MODE_NONE);
            }

            return RIG_OK;
        }

        retval = k3_get_bar_graph_level(rig, NULL, &pwr, NULL, &tx_mode);

        if (retval != RIG_OK)
        {
            return retval;
        }

        if (!tx_mode)
        {
            val->f = 0.0f;
            return RIG_OK;
        }

        if (pwr < 0)
        {
            return -RIG_EINVAL;
        }

        val->f = pwr;

        if (level == RIG_LEVEL_RFPOWER_METER_WATTS)
        {
            val->f *= 100;
        }

        break;
    }

    case RIG_LEVEL_AGC:
        if (RIG_IS_K3 || RIG_IS_K3S || RIG_IS_K4NET)
        {
            retval = kenwood_transaction(rig, "GT", levelbuf, sizeof(levelbuf));

            if (retval != RIG_OK)
            {
                return retval;
            }

            len = strlen(levelbuf);

            if ((len != 5 && len != 6) || levelbuf[2] != '0'
                    || levelbuf[3] != '0')
            {
                return -RIG_EPROTO;
            }

            lvl = levelbuf[4] - '0';

            if (len == 6)
            {
                if ((lvl != 2 && lvl != 4)
                        || (levelbuf[5] != '0' && levelbuf[5] != '1'))
                {
                    return -RIG_EPROTO;
                }

                if (levelbuf[5] == '0')
                {
                    lvl = 0;
                }
            }
        }
        else
        {
            retval = kenwood_safe_transaction(rig, "GT", levelbuf, sizeof(levelbuf), 5);

            if (retval != RIG_OK)
            {
                return retval;
            }

            sscanf(levelbuf + 2, "%d", &lvl);
        }

        if (lvl == 0)
        {
            val->i = RIG_AGC_OFF;
        }
        else if (lvl == 2)
        {
            val->i = RIG_AGC_FAST;
        }
        else if (lvl == 4)
        {
            val->i = RIG_AGC_SLOW;
        }
        else
        {
            return -RIG_EPROTO;
        }

        break;

    case RIG_LEVEL_ATT:
        retval = kenwood_safe_transaction(rig, "RA", levelbuf, sizeof(levelbuf), 4);

        if (retval != RIG_OK)
        {
            return retval;
        }

        if (priv->is_k3s)
        {
            if (strspn(levelbuf + 2, "0123456789") != 2)
            {
                return -RIG_EPROTO;
            }

            lvl = atoi(levelbuf + 2);

            if (lvl != 0 && lvl != 1 && lvl != 5 && lvl != 10 && lvl != 15)
            {
                return -RIG_EPROTO;
            }

            val->i = lvl == 1 ? 10 : lvl;
            return RIG_OK;
        }

        sscanf(levelbuf + 2, "%d", &lvl);

        if (lvl == 0)
        {
            val->i = 0;
        }
        else if (lvl == 1)
        {
            val->i = 10;
        }
        else
        {
            int i;

            for (i = 0; i < lvl && i < HAMLIB_MAXDBLSTSIZ; i++)
            {
                if (STATE(rig)->attenuator[i] == 0)
                {
                    rig_debug(RIG_DEBUG_ERR, "%s: unexpected att level %d\n", __func__, lvl);
                    return -RIG_EPROTO;
                }
            }

            if (i != lvl)
            {
                return -RIG_EINTERNAL;
            }

            val->i = STATE(rig)->attenuator[i - 1];
        }

        break;

    case RIG_LEVEL_MICGAIN:
        retval = kenwood_safe_transaction(rig, "MG", levelbuf, sizeof(levelbuf), 5);

        if (retval != RIG_OK)
        {
            return retval;
        }

        sscanf(levelbuf + 2, "%d", &lvl);
        val->f = (float) lvl / 60.0f;
        break;

    case RIG_LEVEL_COMP:
        retval = kenwood_safe_transaction(rig, "CP", levelbuf, sizeof(levelbuf), 5);

        if (retval != RIG_OK)
        {
            return retval;
        }

        sscanf(levelbuf + 2, "%d", &lvl);
        val->f = (float) lvl / 40.0f;
        break;

    case RIG_LEVEL_SQL:
        retval = kenwood_safe_transaction(rig, "SQ", levelbuf, sizeof(levelbuf), 5);

        if (retval != RIG_OK)
        {
            return retval;
        }

        sscanf(levelbuf + 2, "%d", &lvl);
        val->f = (float) lvl / 29.0f;
        break;

    case RIG_LEVEL_RF:
        retval = kenwood_safe_transaction(rig, "RG", levelbuf, sizeof(levelbuf), 5);

        if (retval != RIG_OK)
        {
            return retval;
        }

        sscanf(levelbuf + 2, "%d", &lvl);
        val->f = (float) lvl / 250.0f;
        break;

    case RIG_LEVEL_AF:
        retval = kenwood_safe_transaction(rig, "AG", levelbuf, sizeof(levelbuf), 5);

        if (retval != RIG_OK)
        {
            return retval;
        }

        sscanf(levelbuf + 2, "%d", &lvl);
        val->f = (float) lvl / 250.0f;
        break;

    case RIG_LEVEL_NR:
        return k3_get_nb_level(rig, &val->f, NULL);

    case RIG_LEVEL_MONITOR_GAIN:
        retval = kenwood_safe_transaction(rig, "ML", levelbuf, sizeof(levelbuf), 5);

        if (retval != RIG_OK)
        {
            return retval;
        }

        sscanf(levelbuf + 2, "%d", &lvl);
        val->f = (float) lvl / 60.0f;
        break;

    case RIG_LEVEL_RFPOWER:
        retval = kenwood_transaction(rig, "PC", levelbuf, sizeof(levelbuf));

        if (retval != RIG_OK)
        {
            return retval;
        }

        len = strlen(levelbuf);

        if (len == 5 || len == 6)
        {
            sscanf(levelbuf + 2, "%3d", &lvl);
        }
        else
        {
            return -RIG_EPROTO;
        }

        // extended K22 format PCnnnx where 0=.1W units and 1=1W units
        if (len == 6 && levelbuf[5] == '0')
        {
            val->f = (float) lvl / 10.0 / k3_get_maxpower(rig);
        }
        else
        {
            val->f = (float) lvl / k3_get_maxpower(rig);
        }

        break;

    case RIG_LEVEL_SWR:
        if (RIG_IS_K4_FAMILY)
        {
            return k4_get_bar_graph_level(rig, &val->f, NULL);
        }
        else
        {
            /* SW came with K3/K3S 5.66, KX2 2.92 and KX3 2.93 (K3 Programmer's
             * Reference G4).  A K3 on 5.62 left it unanswered. */
            if (priv->fw_rev_uint < (RIG_IS_KX2 ? 292 : RIG_IS_KX3 ? 293 : 566))
            {
                return -RIG_ENAVAIL;
            }

            retval = kenwood_safe_transaction(rig, "SW", levelbuf, sizeof(levelbuf), 5);

            if (retval != RIG_OK)
            {
                return retval;
            }

            if (sscanf(levelbuf + 2, "%d", &lvl) != 1)
            {
                return -RIG_EPROTO;
            }
        }

        val->f = (float) lvl / 10.0f;
        break;

    default:
        return kenwood_get_level(rig, vfo, level, val);
    }

    return RIG_OK;
}

static int kx3_set_level(RIG *rig, vfo_t vfo, setting_t level, value_t val)
{
    int ival;
    char cmdbuf[32];

    rig_debug(RIG_DEBUG_VERBOSE, "%s called\n", __func__);

    if (val.f > 1.0 || val.f < 0) { return -RIG_EINVAL; }

    switch (level)
    {
    case RIG_LEVEL_RF:
        ival = val.f * (250.0 - 190.0) + 190.0;
        SNPRINTF(cmdbuf, sizeof(cmdbuf) - 1, "RG%03d", ival);
        return kenwood_transaction(rig, cmdbuf, NULL, 0);

    case RIG_LEVEL_AF:
        // manual says 0-255 as of Rev G5 but experiment says 0-60
        SNPRINTF(cmdbuf, sizeof(cmdbuf), "AG%03d", (int)(val.f * 60.0f));
        return kenwood_transaction(rig, cmdbuf, NULL, 0);

    case RIG_LEVEL_MICGAIN:
        // manual says 0-255 as of Rev G5 but experiment says 0-80
        SNPRINTF(cmdbuf, sizeof(cmdbuf), "MG%03d", (int)(val.f * 80.0f));
        return kenwood_transaction(rig, cmdbuf, NULL, 0);
    }

    return k3_set_level(rig, vfo, level, val);
}

static int kx3_get_level(RIG *rig, vfo_t vfo, setting_t level, value_t *val)
{
    int retval;
    float f;

    rig_debug(RIG_DEBUG_VERBOSE, "%s called\n", __func__);

    switch (level)
    {
    case RIG_LEVEL_AF:
        retval = get_kenwood_level(rig, "AG", NULL, &val->i);

        if (retval != RIG_OK) { return retval; }

        // manual says 0-255 as of Rev G5 but experiment says 0-60
        f = val->i / 60.0;
        val->f = f;
        return retval;

    case RIG_LEVEL_RF:
        retval = get_kenwood_level(rig, "RG", NULL, &val->i);

        if (retval != RIG_OK) { return retval; }

        f = (val->i - 190.0) / (250.0 - 190.0);
        val->f = f;
        return retval;

    case RIG_LEVEL_MICGAIN:
        retval = get_kenwood_level(rig, "MG", NULL, &val->i);

        if (retval != RIG_OK) { return retval; }

        f = val->i / 80.0;
        val->f = f;
        return retval;

    case RIG_LEVEL_RFPOWER_METER:
    {
        int tx_status = 0;
        float pwr;

        // Return zero RF power when not in TX mode
        retval = get_kenwood_func(rig, "TQ", &tx_status);

        if (retval != RIG_OK)
        {
            return retval;
        }

        if (!tx_status)
        {
            val->f = 0.0f;
            return RIG_OK;
        }

        retval = kx3_get_bar_graph_level(rig, &pwr);

        if (retval != RIG_OK)
        {
            return retval;
        }

        val->f = pwr;
        return retval;
    }

    case RIG_LEVEL_RFPOWER_METER_WATTS:
    {
        struct kenwood_priv_data *priv = STATE(rig)->priv;
        char levelbuf[KENWOOD_MAX_BUF_LEN];
        int pwr;

        retval = kenwood_safe_transaction(rig, "PO", levelbuf, sizeof(levelbuf), 5);

        if (retval != RIG_OK)
        {
            return retval;
        }

        sscanf(levelbuf + 2, "%d", &pwr);
        val->f = priv->has_kpa100 ? pwr : pwr / 10.0;
        return retval;
    }
    }

    return k3_get_level(rig, vfo, level, val);
}


vfo_t k4_receiver_vfo(RIG *rig, vfo_t vfo)
{
    if (vfo == RIG_VFO_CURR || vfo == RIG_VFO_VFO)
    {
        vfo = rig_get_current_vfo_state(rig);

        if (vfo == RIG_VFO_CURR || vfo == RIG_VFO_NONE) { vfo = RIG_VFO_A; }
    }

    if (vfo == RIG_VFO_MAIN) { return RIG_VFO_A; }

    if (vfo == RIG_VFO_SUB) { return RIG_VFO_B; }

    return vfo;
}

static int k4_read_gain(RIG *rig, const char *query, int *value)
{
    char reply[16];
    int err = kenwood_transaction_k4_read(rig, query, reply, sizeof(reply));

    if (err != RIG_OK) { return err; }

    size_t prefix = strlen(query);

    if (strlen(reply) != prefix + 3 || memcmp(reply, query, prefix)
            || strspn(reply + prefix, "0123456789") != 3)
    {
        return -RIG_EPROTO;
    }

    *value = atoi(reply + prefix);
    return *value <= 60 ? RIG_OK : -RIG_EPROTO;
}

static int k4_set_mute(RIG *rig, vfo_t vfo, int status)
{
    const char *query;
    char command[5];
    int gain, err = RIG_OK;

    if (RIGPORT(rig)->type.rig != RIG_PORT_SERIAL
            && RIGPORT(rig)->type.rig != RIG_PORT_NETWORK)
    {
        return -RIG_ENAVAIL;
    }

    rig_lock(rig, 1);
    vfo = k4_receiver_vfo(rig, vfo);
    query = vfo == RIG_VFO_B ? "AG$" : "AG";

    if (vfo == RIG_VFO_B)
    {
        char reply[16];
        err = kenwood_transaction_k4_read(rig, "BL", reply, sizeof(reply));

        if (err == RIG_OK)
        {
            if (strlen(reply) != 6 || strncmp(reply, "BL", 2)
                    || (reply[2] != '0' && reply[2] != '1')
                    || (reply[3] != '+' && reply[3] != '-')
                    || strspn(reply + 4, "0123456789") != 2
                    || atoi(reply + 4) > 50)
            {
                err = -RIG_EPROTO;
            }
            else if (reply[2] == '1') { err = -RIG_ENAVAIL; }
        }
    }
    else if (vfo != RIG_VFO_A) { err = -RIG_ENTARGET; }

    if (err == RIG_OK) { err = k4_read_gain(rig, query, &gain); }

    if (err == RIG_OK && ((gain == 0) != !!status))
    {
        SNPRINTF(command, sizeof(command), "%s%c", query, status ? '0' : '/');
        err = kenwood_transaction_k4_set_once(rig, command);

        if (err == RIG_OK) { err = k4_read_gain(rig, query, &gain); }

        if (err == RIG_OK && ((gain == 0) != !!status)) { err = -RIG_ERJCTED; }
    }

    rig_lock(rig, 0);
    return err;
}

static int k3_set_func(RIG *rig, vfo_t vfo, setting_t func, int status)
{
    char buf[10];

    rig_debug(RIG_DEBUG_VERBOSE, "%s called\n", __func__);

    switch (func)
    {
    case RIG_FUNC_APF:
        SNPRINTF(buf, sizeof(buf), "AP%c", (status == 0) ? '0' : '1');
        break;

    case RIG_FUNC_DUAL_WATCH:
        SNPRINTF(buf, sizeof(buf), "SB%c", (status == 0) ? '0' : '1');
        break;

    case RIG_FUNC_DIVERSITY:
        SNPRINTF(buf, sizeof(buf), "DV%c", (status == 0) ? '0' : '1');
        break;

    case RIG_FUNC_SEND_MORSE:
        // Transmit a CW character - K3 does not return any response
        snprintf(buf, sizeof(buf), "KYW%c", status);
        break;

    case RIG_FUNC_MUTE:
        return RIG_IS_K4 ? k4_set_mute(rig, vfo, status) : -RIG_ENAVAIL;

    case RIG_FUNC_NB:
        if (RIG_IS_K4_FAMILY)
        {
            vfo = k4_receiver_vfo(rig, vfo);

            if (vfo != RIG_VFO_A && vfo != RIG_VFO_B) { return -RIG_ENTARGET; }

            SNPRINTF(buf, sizeof(buf), "%s%d", vfo == RIG_VFO_B ? "NB$" : "NB",
                     !!status);
            break;
        }

        return kenwood_set_func(rig, vfo, func, status);

    case RIG_FUNC_TUNER: // K2 KX2 K3 K3S KX3 K4
        SNPRINTF(buf, sizeof(buf), "SWT16");
        break;

    default:
        return kenwood_set_func(rig, vfo, func, status);
    }

    return kenwood_transaction(rig, buf, NULL, 0);
}

static int k3_vfo_op(RIG *rig, vfo_t vfo, vfo_op_t op)
{
    char buf[32];
    ENTERFUNC;

    switch (op)
    {
    case RIG_OP_UP:
    case RIG_OP_DOWN:
        if (RIG_IS_K3 || RIG_IS_K3S || RIG_IS_K4_FAMILY)
        {
            if (vfo == RIG_VFO_CURR || vfo == RIG_VFO_VFO)
            {
                vfo = rig_get_current_vfo_state(rig);
            }

            const char *command;

            switch (vfo)
            {
            case RIG_VFO_A:
            case RIG_VFO_MAIN:
            case RIG_VFO_CURR:
            case RIG_VFO_NONE:
                command = op == RIG_OP_UP ? "UP" : "DN";
                break;

            case RIG_VFO_B:
            case RIG_VFO_SUB:
                command = op == RIG_OP_UP ? "UPB" : "DNB";
                break;

            default:
                RETURNFUNC(-RIG_ENTARGET);
            }

            int retval = kenwood_transaction(rig, command, NULL, 0);

            // VFO linking can move both frequencies with a single step.
            rig_set_cache_freq(rig, RIG_VFO_A, 0);
            rig_set_cache_freq(rig, RIG_VFO_B, 0);
            RETURNFUNC(retval);
        }

        RETURNFUNC(kenwood_vfo_op(rig, vfo, op));

    case RIG_OP_TUNE: // KX2 K3 K3S KX3 K4 -- K2 needs SWH20 to it's in k2.c
        switch (rig->caps->rig_model)
        {
        case RIG_MODEL_KX2: SNPRINTF(buf, sizeof(buf), "SWT20"); break;

        case RIG_MODEL_K3S:
        case RIG_MODEL_K3:  SNPRINTF(buf, sizeof(buf), "SWT19"); break;

        case RIG_MODEL_KX3: SNPRINTF(buf, sizeof(buf), "SWT44"); break;

        case RIG_MODEL_K4NET:
        case RIG_MODEL_K4:  SNPRINTF(buf, sizeof(buf), "SW40"); break;

        default:
            rig_debug(RIG_DEBUG_ERR, "%s: unknown rig=%d\n", __func__,
                      rig->caps->rig_model);
            RETURNFUNC(-RIG_EINVAL);
        }

        break;

    default: RETURNFUNC(kenwood_vfo_op(rig, vfo, op));
    }

    RETURNFUNC(kenwood_transaction(rig, buf, NULL, 0));
}

static int k4_vox_group(RIG *rig, char *group)
{
    char reply[16];
    int err = kenwood_transaction_k4_read(rig, "MD", reply, sizeof(reply));

    if (err != RIG_OK) { return err; }

    if (strlen(reply) != 3 || strncmp(reply, "MD", 2)) { return -RIG_EPROTO; }

    switch (reply[2])
    {
    case '3':
    case '7':
        *group = 'C';
        return RIG_OK;

    case '1':
    case '2':
    case '4':
    case '5':
        *group = 'V';
        return RIG_OK;

    case '6':
    case '9':
        err = kenwood_transaction_k4_read(rig, "DT", reply, sizeof(reply));

        if (err != RIG_OK) { return err; }

        if (strlen(reply) != 3 || strncmp(reply, "DT", 2)
                || reply[2] < '0' || reply[2] > '3')
        {
            return -RIG_EPROTO;
        }

        *group = reply[2] >= '0' + K3_MODE_FSK_D ? 'C' : 'D';
        return RIG_OK;

    default:
        return -RIG_EPROTO;
    }
}

static int k4_get_nb(RIG *rig, vfo_t vfo, int *status)
{
    vfo = k4_receiver_vfo(rig, vfo);

    if (vfo != RIG_VFO_A && vfo != RIG_VFO_B) { return -RIG_ENTARGET; }

    const char *command = vfo == RIG_VFO_B ? "NB$" : "NB";
    char reply[16];
    int err = kenwood_transaction_k4_read(rig, command, reply, sizeof(reply));

    if (err != RIG_OK) { return err; }

    size_t prefix = strlen(command);

    if (strncmp(reply, command, prefix) != 0) { return -RIG_EPROTO; }

    const char *fields = reply + prefix;
    size_t len = strlen(fields);
    char enabled;

    switch (len)
    {
    case 1:
    case 2:
        if (len == 2 && fields[1] != '0') { return -RIG_EPROTO; }

        enabled = fields[0];
        break;

    case 3:
    case 4:
        if (strspn(fields, "0123456789") != len
                || (fields[0] - '0') * 10 + fields[1] - '0' > 15
                || (len == 4 && fields[3] > '2'))
        {
            return -RIG_EPROTO;
        }

        enabled = fields[2];
        break;

    default:
        return -RIG_EPROTO;
    }

    if (enabled != '0' && enabled != '1') { return -RIG_EPROTO; }

    *status = enabled - '0';
    return RIG_OK;
}

static int k4_get_vox(RIG *rig, vfo_t vfo, int *status)
{
    char group, reply[16];
    int err;

    rig_lock(rig, 1);

    /* VX has no VFO selector. Check its group against the main mode. */
    if (k4_receiver_vfo(rig, vfo) != RIG_VFO_A) { err = -RIG_ENAVAIL; }
    else { err = k4_vox_group(rig, &group); }

    if (err == RIG_OK)
    {
        err = kenwood_transaction_k4_read(rig, "VX", reply, sizeof(reply));

        if (err == RIG_OK)
        {
            if (strlen(reply) != 4 || strncmp(reply, "VX", 2)
                    || reply[2] != group || (reply[3] != '0' && reply[3] != '1'))
            {
                err = -RIG_EPROTO;
            }
            else { *status = reply[3] - '0'; }
        }
    }

    rig_lock(rig, 0);
    return err;
}

/*
 * The K3/K3S/KX3 answer AP; only in CW and only with CONFIG:DUAL PB set
 * to APF (K3 Programmer's Reference); otherwise the radio may not answer.
 * Through the normal retries a silent AP; cost six timeouts, and rigctld
 * then closed and reopened the rig.  Send ID; right behind it, which is
 * always answered: an ID reply first means there is no APF reading now.
 */
static int k3_get_apf(RIG *rig, int *status)
{
    static const char query[] = "AP;ID;";
    struct rig_state *rs = STATE(rig);
    hamlib_port_t *rp = RIGPORT(rig);
    char buf[KENWOOD_MAX_BUF_LEN];
    int retval;

    rig_set_transaction_flag(rs, 1);
    rig_flush(rp);
    retval = write_block(rp, (const unsigned char *) query, strlen(query));

    if (retval == RIG_OK)
    {
        retval = read_string(rp, (unsigned char *) buf, sizeof(buf), ";", 1, 0,
                             1);
    }

    if (retval < 0) { goto done; }

    if (strncmp(buf, "ID", 2) == 0)
    {
        rig_debug(RIG_DEBUG_VERBOSE,
                  "%s: no answer to AP; (APF needs CW and DUAL PB = APF)\n", __func__);
        retval = -RIG_ENAVAIL;
        goto done;
    }

    if (retval == 4 && buf[0] == 'A' && buf[1] == 'P'
            && (buf[2] == '0' || buf[2] == '1'))
    {
        *status = buf[2] - '0';
        retval = RIG_OK;
    }
    else if (strncmp(buf, "?;", 2) == 0)
    {
        retval = -RIG_ERJCTED;
    }
    else
    {
        rig_debug(RIG_DEBUG_ERR, "%s: unexpected reply '%s'\n", __func__, buf);
        retval = -RIG_EPROTO;
    }

    /* the reply to ID; is still on its way */
    if (read_string(rp, (unsigned char *) buf, sizeof(buf), ";", 1, 0, 1) < 0
            && retval == RIG_OK)
    {
        retval = -RIG_EPROTO;
    }

done:
    rig_set_transaction_flag(rs, 0);
    return retval;
}

/*
 * Some functions, notably RIT and XIT On/Off status, can be queried
 * on the K3.  Those functions are handled here and others are passed
 * through to kenwood_get_func().
 */
static int k3_get_func(RIG *rig, vfo_t vfo, setting_t func, int *status)
{
    rig_debug(RIG_DEBUG_VERBOSE, "%s called\n", __func__);

    if (!status)
    {
        return -RIG_EINVAL;
    }

    switch (func)
    {
    case RIG_FUNC_NB:
        if (RIG_IS_K4_FAMILY) { return k4_get_nb(rig, vfo, status); }

        if (RIG_IS_K3 || RIG_IS_K3S)
        {
            char buf[16];
            int retval = kenwood_transaction(rig, "NB", buf, sizeof(buf));

            if (retval != RIG_OK)
            {
                return retval;
            }

            size_t len = strlen(buf);

            if ((len != 3 && len != 4) || (buf[2] != '0' && buf[2] != '1')
                    || (len == 4 && buf[3] != '0'))
            {
                return -RIG_EPROTO;
            }

            *status = buf[2] - '0';
            return RIG_OK;
        }

        return kenwood_get_func(rig, vfo, func, status);

    case RIG_FUNC_VOX:
        return RIG_IS_K4_FAMILY ? k4_get_vox(rig, vfo, status)
               : kenwood_get_func(rig, vfo, func, status);

    case RIG_FUNC_RIT:
        return get_kenwood_func(rig, "RT", status);

    case RIG_FUNC_XIT:
        return get_kenwood_func(rig, "XT", status);

    case RIG_FUNC_APF:
        if (!RIG_IS_K4_FAMILY) { return k3_get_apf(rig, status); }

        return get_kenwood_func(rig, "AP", status);

    case RIG_FUNC_DUAL_WATCH:
        return get_kenwood_func(rig, "SB", status);

    case RIG_FUNC_DIVERSITY:
        return get_kenwood_func(rig, "DV", status);

    default:
        return kenwood_get_func(rig, vfo, func, status);
    }
}

/* Private K3 helper functions */

/*
 * set_rit_xit() -- Differs from from generic Kenwood function as K3 can set
 * RIT/XIT to an arbitrary offset.  When rit == 0, the RIT/XIT offset is
 * cleared.
 */
static int set_rit_xit(RIG *rig, shortfreq_t rit)
{
    int err;

    rig_debug(RIG_DEBUG_VERBOSE, "%s called\n", __func__);

    if (rit == 0)
    {
        /* Clear offset and return */
        err = kenwood_transaction(rig, "RC", NULL, 0);

        if (err != RIG_OK)
        {
            return err;
        }

        return RIG_OK;
    }

    /* Set offset */
    if (rit <= 9999 && rit >= -9999)
    {
        char cmd[16];
        char offs;
        offs = (rit < 0) ? '-' : '+';
        SNPRINTF(cmd, 8, "RO%c%04d", offs, abs((int)rit));

        err = kenwood_transaction(rig, cmd, NULL, 0);

        if (err != RIG_OK)
        {
            return err;
        }

    }
    else
    {
        return -RIG_EINVAL;
    }

    return RIG_OK;
}

static int k3_set_nb_level(RIG *rig, float dsp_nb, float if_nb)
{
    char levelbuf[16];
    int dsp_nb_raw = 0;
    int if_nb_raw = 0;

    rig_debug(RIG_DEBUG_VERBOSE, "%s called\n", __func__);

    if (dsp_nb >= 0)
    {
        dsp_nb_raw = (int)(dsp_nb * 21.0f);
    }

    if (if_nb >= 0)
    {
        if_nb_raw = (int)(if_nb * 21.0f);
    }

    if (dsp_nb < 0 || if_nb < 0)
    {
        int current_dsp_nb_raw;
        int current_if_nb_raw;

        int retval = kenwood_safe_transaction(rig, "NL", levelbuf, sizeof(levelbuf), 6);

        if (retval != RIG_OK)
        {
            return retval;
        }

        sscanf(levelbuf + 2, "%02d%02d", &current_dsp_nb_raw, &current_if_nb_raw);

        if (dsp_nb < 0)
        {
            dsp_nb_raw = current_dsp_nb_raw;
        }

        if (if_nb < 0)
        {
            if_nb_raw = current_if_nb_raw;
        }
    }

    SNPRINTF(levelbuf, sizeof(levelbuf), "NL%02d%02d", dsp_nb_raw, if_nb_raw);

    return kenwood_transaction(rig, levelbuf, NULL, 0);
}

static int k3_get_nb_level(RIG *rig, float *dsp_nb, float *if_nb)
{
    char levelbuf[16];
    int retval;
    int dsp_nb_raw;
    int if_nb_raw;

    rig_debug(RIG_DEBUG_VERBOSE, "%s called\n", __func__);

    retval = kenwood_safe_transaction(rig, "NL", levelbuf, sizeof(levelbuf), 6);

    if (retval != RIG_OK)
    {
        return retval;
    }

    sscanf(levelbuf + 2, "%02d%02d", &dsp_nb_raw, &if_nb_raw);

    if (dsp_nb != NULL)
    {
        *dsp_nb = (float) dsp_nb_raw / 21.0f;
    }

    if (if_nb != NULL)
    {
        *if_nb = (float) if_nb_raw / 21.0f;
    }

    return RIG_OK;
}

static int k4_get_bar_graph_level(RIG *rig, float *swr, int *alc_bars)
{
    int retval;
    int ialc, iswr;
    char levelbuf[16];

    rig_debug(RIG_DEBUG_VERBOSE, "%s called\n", __func__);

    retval = kenwood_safe_transaction(rig, "TM", levelbuf, sizeof(levelbuf), 14);

    if (retval != RIG_OK)
    {
        return retval;
    }

    if (strspn(levelbuf + 2, "0123456789") != 12
            || sscanf(levelbuf, "TM%3d%*3d%*3d%3d", &ialc, &iswr) != 2)
    {
        return -RIG_EPROTO;
    }

    if (swr) { *swr = iswr / 10.0; }

    if (alc_bars) { *alc_bars = ialc; }

    return RIG_OK;
}

static int k3_get_bar_graph_level(RIG *rig, float *smeter, float *pwr,
                                  float *alc,
                                  int *mode_tx)
{
    char levelbuf[16];
    char pwr_buf[16];
    int retval;
    int tm_raw;
    int bg_raw;
    char mode;

    rig_debug(RIG_DEBUG_VERBOSE, "%s called\n", __func__);

// Determine transmit metering mode: 0 = RF POWER, 1 = ALC
    retval = get_kenwood_func(rig, "TM", &tm_raw);

    if (retval != RIG_OK)
    {
        return retval;
    }

    retval = kenwood_safe_transaction(rig, "BG", levelbuf, sizeof(levelbuf), 5);

    if (retval != RIG_OK)
    {
        return retval;
    }

    sscanf(levelbuf + 2, "%02d%c", &bg_raw, &mode);

    if (mode == 'R')
    {
        // S-meter: nn is 00 - 21 (CWT off) or 00 - 09 (CWT on)
        if (smeter != NULL)
        {
            *smeter = (float) bg_raw / 21.0f;
        }

        if (pwr != NULL)
        {
            *pwr = -1;
        }

        if (alc != NULL)
        {
            *alc = -1;
        }
    }
    else if (mode == 'T')
    {
        if (tm_raw)
        {
            // ALC: nn is 00 - 07
            if (alc != NULL)
            {
                *alc = (float) bg_raw / 7.0f;
            }

            if (pwr != NULL)
            {
                *pwr = -1;
            }

            if (smeter != NULL)
            {
                *smeter = -1;
            }
        }
        else
        {
            // PWR: nn is 00 - 12
            if (pwr != NULL)
            {
                retval = kenwood_transaction(rig, "PC", pwr_buf, sizeof(pwr_buf));

                if (retval != RIG_OK)
                {
                    return retval;
                }

                // extended K22 format PCnnnx where x == 0=.1W units and 1=1W units
                if (6 == strlen(pwr_buf) && '0' == pwr_buf[5])
                {
                    *pwr = (float) bg_raw / 100.0f;
                }
                else
                {
                    *pwr = (float) bg_raw / 10.0f;
                }
            }

            if (alc != NULL)
            {
                *alc = -1;
            }

            if (smeter != NULL)
            {
                *smeter = -1;
            }
        }
    }
    else
    {
        return -RIG_EPROTO;
    }

    if (mode_tx != NULL)
    {
        *mode_tx = (mode == 'T');
    }

    return RIG_OK;
}

static int kx3_get_bar_graph_level(RIG *rig, float *level)
{
    char levelbuf[16];
    int retval;
    int bg_raw;

    rig_debug(RIG_DEBUG_VERBOSE, "%s called\n", __func__);

    retval = kenwood_safe_transaction(rig, "BG", levelbuf, sizeof(levelbuf), 4);

    if (retval != RIG_OK)
    {
        return retval;
    }

    sscanf(levelbuf + 2, "%02d", &bg_raw);

    if (bg_raw >= 0 && bg_raw <= 10)
    {
        if (level != NULL)
        {
            *level = (float) bg_raw / 10.0f;
        }
    }
    else if (bg_raw >= 12 && bg_raw <= 22)
    {
        if (level != NULL)
        {
            *level = (float)(bg_raw - 12) / 10.0f;
        }
    }
    else
    {
        return -RIG_EPROTO;
    }

    return RIG_OK;
}

static int read_ptt(RIG *rig, ptt_t *ptt, int64_t deadline)
{
    char pttbuf[6];
    int retval;

    rig_debug(RIG_DEBUG_VERBOSE, "%s called\n", __func__);

    if (!ptt)
    {
        return -RIG_EINVAL;
    }

    retval = deadline
             ? kenwood_transaction_k4_read_until(rig, "TQ", pttbuf,
                                                 sizeof(pttbuf), deadline)
             : kenwood_safe_transaction(rig, "TQ", pttbuf, sizeof(pttbuf), 3);

    if (retval != RIG_OK)
    {
        return retval;
    }

    if (RIG_IS_K4)
    {
        int keyed;
        retval = elecraft_parse_binary_response(pttbuf, "TQ", &keyed);
        if (retval != RIG_OK) { return retval; }
        *ptt = keyed ? RIG_PTT_ON : RIG_PTT_OFF;
    }
    else
    {
        *ptt = pttbuf[2] == '1' ? RIG_PTT_ON : RIG_PTT_OFF;
    }

    return RIG_OK;
}


int k4_get_ptt(RIG *rig, vfo_t vfo, ptt_t *ptt)
{
    return read_ptt(rig, ptt, 0);
}

static int k4_confirm_ptt(RIG *rig, ptt_t requested)
{
    const int interval_ms = 100;
    int64_t deadline = rig_monotonic_ms() + RIGPORT(rig)->timeout;

    while (rig_monotonic_ms() < deadline)
    {
        ptt_t observed;
        int retval = read_ptt(rig, &observed, deadline);

        if (retval != RIG_OK) { return retval; }
        if (observed == requested) { return RIG_OK; }
        int64_t remaining = deadline - rig_monotonic_ms();
        if (remaining <= interval_ms) { break; }
        hl_usleep(interval_ms * 1000);
    }

    return -RIG_ETIMEOUT;
}

// The K4 has a problem in Fake It mode where the FA command is ignored
// We will use its special TQ command to try and ensure PTT is really off
int k4_set_ptt(RIG *rig, vfo_t vfo, ptt_t ptt)
{
    int i;
    int retval;
    ptt_t ptt2 = -1;
    char cmd[4];

    rig_debug(RIG_DEBUG_VERBOSE, "%s called\n", __func__);

    SNPRINTF(cmd, sizeof(cmd), "RX");

    if (ptt) { cmd[0] = 'T'; }

    if (RIG_IS_K4)
    {
        rig_invalidate_cache_ptt(rig);
        rig_invalidate_cache_vfo(rig);
    }

    retval = kenwood_transaction(rig, cmd, NULL, 0);

    if (retval != RIG_OK)
    {
        return retval;
    }

    if (RIG_IS_K4)
    {
        retval = k4_confirm_ptt(rig, ptt);
        if (retval != RIG_OK) { return retval; }
    }
    else
    {
        for (i = 0; i < 5 && ptt2 != ptt; ++i)
        {
            retval = k4_get_ptt(rig, vfo, &ptt2);

            if (retval != RIG_OK)
            {
                return retval;
            }

            if (ptt2 != ptt)
            {
                hl_usleep(100 * 1000);
                rig_debug(RIG_DEBUG_TRACE, "%s: ptt=%d, expected=%d\n", __func__, ptt2, ptt);
            }
        }
    }

    // had one report of Fake It not returning to RX freq after TX -- so a little more time for the K4
    if (ptt == RIG_PTT_OFF) { hl_usleep(100 * 1000); }

    return RIG_OK;
}

// K3S band memory needs some time to do its thing after freq change
// K3 probably does too
// But what about the K4?
static int k3_set_freq(RIG *rig, vfo_t vfo, freq_t freq)
{
    int retval;
    freq_t tfreq = 0;

    if (!isfinite(freq) || freq <= 0 || freq > 99999999999.0)
    {
        return -RIG_EINVAL;
    }

    retval = kenwood_get_freq(rig, vfo, &tfreq);

    if (retval != RIG_OK) { return retval; }

    if (vfo == RIG_VFO_A || vfo == RIG_VFO_B)
    {
        char command[16];
        int64_t requested = (int64_t)freq;
        freq_t applied = 0;

        if (tfreq == requested) { return RIG_OK; }

        SNPRINTF(command, sizeof(command), "F%c%011"PRIll,
                 vfo == RIG_VFO_A ? 'A' : 'B', requested);
        retval = kenwood_transaction(rig, command, NULL, 0);

        if (retval != RIG_OK) { return retval; }

        if (fabs(tfreq - freq) > 1e6)
        {
            hl_usleep(200 * 1000);    /* Allow band-memory recall to finish. */
        }

        retval = kenwood_get_freq(rig, vfo, &applied);

        if (retval != RIG_OK) { return retval; }

        /* The K3 can discard the units digit when FINE is disabled. */
        return applied == requested || applied == requested / 10 * 10
               ? RIG_OK : -RIG_ERJCTED;
    }

    retval = kenwood_set_freq(rig, vfo, freq);

    // if more than 1MHz probably a band change so give it some time
    // before continuing
    if (fabs(tfreq - freq) > 1e6)
    {
        hl_usleep(200 * 1000);    // give 200ms for rig to do band switch if needed
    }

    return retval;
}

static int k3_send_voice_mem(RIG *rig, vfo_t vfo, int ch)
{
    const char *cmd;
    int retval;

    switch (ch)
    {
    case 1: cmd = "SWT21;"; break;

    case 2: cmd = "SWT31;"; break;

    case 3: cmd = "SWT35;"; break;

    case 4: cmd = "SWT39;"; break;

    default:
        rig_debug(RIG_DEBUG_ERR, "%s: expected 1<=ch<=4, got %d\n", __func__, ch);
        return (-RIG_EINVAL);
    }

    retval = kenwood_transaction(rig, cmd, NULL, 0);
    return retval;
}

int k4_stop_morse(RIG *rig, vfo_t vfo)
{
    int retval;
    retval = kenwood_transaction(rig, "KY @;", NULL, 0);
    return retval;
}

static int k3_stop_morse(RIG *rig, vfo_t vfo)
{
    int retval;
    char cmd[32];
    SNPRINTF(cmd, sizeof(cmd), "KY %c;", 0x04);
    retval = kenwood_transaction(rig, cmd, NULL, 0);
    return retval;
}
