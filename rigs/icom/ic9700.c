/*
 *  Hamlib CI-V backend - description of IC-9700
 *  Adapted by J.Watson from IC-7000 code (c) 2004 by Stephane Fillod
 *  Adapted from IC-7200 (c) 2016 by Michael Black W9MDB
 *  Split into its own file, and network model added,
 *  (c) 2026 by Mikael Nousiainen OH3BHX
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
#include <math.h>

#include "hamlib/rig.h"
#include "idx_builtin.h"

#include "token.h"
#include "frame.h"
#include "icom.h"
#include "icom_defs.h"
#include "misc.h"
#include "cache.h"
#include "rig_internal.h"
#include "bandplan.h"
#include "tones.h"

int ic9700_set_vfo(RIG *rig, vfo_t vfo);
static int ic9700_select_vfo(RIG *rig, vfo_t vfo);
static int read_poll_routing(RIG *rig, struct rig_passive_status *status,
                             bool include_other);
static int ic9700_set_split_freq(RIG *rig, vfo_t vfo, freq_t freq);
static int ic9700_set_split_mode(RIG *rig, vfo_t vfo, rmode_t mode,
                                 pbwidth_t width);
static int ic9700_set_split_vfo(RIG *rig, vfo_t rx, split_t split, vfo_t tx);
static int ic9700_set_split_freq_mode(RIG *rig, vfo_t vfo, freq_t freq,
                                      rmode_t mode, pbwidth_t width);
static int ic9700_get_split_freq(RIG *rig, vfo_t vfo, freq_t *freq);
static int ic9700_get_split_mode(RIG *rig, vfo_t vfo, rmode_t *mode,
                                 pbwidth_t *width);

/*
 * IC9700 items that differ from IC7300
 */
#define IC9700_VFOS (RIG_VFO_A|RIG_VFO_B|RIG_VFO_MAIN|RIG_VFO_SUB|RIG_VFO_MEM|RIG_VFO_MAIN_A|RIG_VFO_MAIN_B|RIG_VFO_SUB_A|RIG_VFO_SUB_B)
// RIG_PARM_BANDSELECT disabled until Icom can describe the return from 0x1a 0x01
//#define IC9700_PARMS (RIG_PARM_ANN|RIG_PARM_BACKLIGHT|RIG_PARM_TIME|RIG_PARM_BEEP|RIG_PARM_SCREENSAVER|RIG_PARM_BANDSELECT)
#define IC9700_PARMS (RIG_PARM_ANN|RIG_PARM_BACKLIGHT|RIG_PARM_TIME|RIG_PARM_BEEP|RIG_PARM_SCREENSAVER|RIG_PARM_KEYERTYPE|RIG_PARM_AFIF|RIG_PARM_AFIF_LAN|RIG_PARM_AFIF_ACC)
#define IC9700_FUNCS (RIG_FUNC_NB|RIG_FUNC_COMP|RIG_FUNC_VOX|RIG_FUNC_TONE|RIG_FUNC_TSQL|RIG_FUNC_SBKIN|RIG_FUNC_FBKIN|RIG_FUNC_NR|RIG_FUNC_MON|RIG_FUNC_MN|RIG_FUNC_ANF|RIG_FUNC_LOCK|RIG_FUNC_RIT|RIG_FUNC_SCOPE|RIG_FUNC_SATMODE|RIG_FUNC_DUAL_WATCH|RIG_FUNC_AFC|RIG_FUNC_TRANSCEIVE|RIG_FUNC_SPECTRUM|RIG_FUNC_SPECTRUM_HOLD|RIG_FUNC_SEND_MORSE|RIG_FUNC_SEND_VOICE_MEM|RIG_FUNC_OVF_STATUS)
#define IC9700_LEVELS (RIG_LEVEL_PREAMP|RIG_LEVEL_ATT|RIG_LEVEL_AGC|RIG_LEVEL_COMP|RIG_LEVEL_BKINDL|RIG_LEVEL_NR|RIG_LEVEL_PBT_IN|RIG_LEVEL_PBT_OUT|RIG_LEVEL_CWPITCH|RIG_LEVEL_RFPOWER|RIG_LEVEL_MICGAIN|RIG_LEVEL_KEYSPD|RIG_LEVEL_NOTCHF_RAW|RIG_LEVEL_SQL|RIG_LEVEL_RAWSTR|RIG_LEVEL_STRENGTH|RIG_LEVEL_AF|RIG_LEVEL_RF|RIG_LEVEL_VOXGAIN|RIG_LEVEL_ANTIVOX|RIG_LEVEL_VOXDELAY|RIG_LEVEL_SWR|RIG_LEVEL_ALC|RIG_LEVEL_RFPOWER_METER|RIG_LEVEL_RFPOWER_METER_WATTS|RIG_LEVEL_COMP_METER|RIG_LEVEL_VD_METER|RIG_LEVEL_ID_METER|RIG_LEVEL_MONITOR_GAIN|RIG_LEVEL_NB|RIG_LEVEL_SPECTRUM_MODE|RIG_LEVEL_SPECTRUM_SPAN|RIG_LEVEL_SPECTRUM_SPEED|RIG_LEVEL_SPECTRUM_REF|RIG_LEVEL_SPECTRUM_AVG|RIG_LEVEL_SPECTRUM_EDGE_LOW|RIG_LEVEL_SPECTRUM_EDGE_HIGH|RIG_LEVEL_USB_AF|RIG_LEVEL_AGC_TIME)
#define IC9700_VFO_OPS (RIG_OP_CPY|RIG_OP_XCHG|RIG_OP_FROM_VFO|RIG_OP_TO_VFO|RIG_OP_MCL)
#define IC9700_SCAN_OPS (RIG_SCAN_STOP|RIG_SCAN_MEM|RIG_SCAN_PROG|RIG_SCAN_SLCT)
#define IC9700_ALL_TX_MODES (RIG_MODE_FM|RIG_MODE_AM|RIG_MODE_CW|RIG_MODE_CWR|RIG_MODE_SSB|RIG_MODE_RTTY|RIG_MODE_RTTYR|RIG_MODE_DSTAR|RIG_MODE_DD)
#define IC9700_ALL_RX_MODES (RIG_MODE_FM|RIG_MODE_AM|RIG_MODE_CW|RIG_MODE_CWR|RIG_MODE_SSB|RIG_MODE_RTTY|RIG_MODE_RTTYR|RIG_MODE_DSTAR|RIG_MODE_DD)

#define IC9700_STR_CAL { 7, \
    { \
        {   0, -54 }, \
        {  10, -48 }, \
        {  30, -36 }, \
        {  60, -24 }, \
        {  90, -12 }, \
        { 120,  0 }, \
        { 241,  64 } \
    } }

#define IC9700_SWR_CAL { 5, \
    { \
         { 0, 1.0f }, \
         { 48, 1.5f }, \
         { 80, 2.0f }, \
         { 120, 3.0f }, \
         { 240, 6.0f } \
    } }

#define IC9700_ALC_CAL { 2, \
    { \
         { 0, 0.0f }, \
         { 120, 1.0f } \
    } }

#define IC9700_RFPOWER_METER_CAL { 13, \
    { \
         { 0, 0.0f }, \
         { 21, 5.0f }, \
         { 43, 10.0f }, \
         { 65, 15.0f }, \
         { 83, 20.0f }, \
         { 95, 25.0f }, \
         { 105, 30.0f }, \
         { 114, 35.0f }, \
         { 124, 40.0f }, \
         { 143, 50.0f }, \
         { 183, 75.0f }, \
         { 213, 100.0f }, \
         { 255, 120.0f } \
    } }

#define IC9700_COMP_METER_CAL { 3, \
    { \
         { 0, 0.0f }, \
         { 130, 15.0f }, \
         { 210, 25.5f } \
    } }

#define IC9700_VD_METER_CAL { 3, \
    { \
         { 0, 0.0f }, \
         { 13, 10.0f }, \
         { 241, 16.0f } \
    } }

#define IC9700_ID_METER_CAL { 3, \
    { \
         { 0, 0.0f }, \
         { 121, 10.0f }, \
         { 241, 20.0f } \
    } }

static const struct ts_sc_list ic9700_ts_sc_list[] =
{
    {10, 0x00},
    {100, 0x01},
    {500, 0x02},
    {kHz(1), 0x03},
    {kHz(5), 0x04},
    {kHz(6.25), 0x05},
    {kHz(10), 0x06},
    {kHz(12.5), 0x07},
    {kHz(20), 0x08},
    {kHz(25), 0x09},
    {kHz(50), 0x10},
    {kHz(100), 0x11},
    {0, 0},
};
static const struct cmdparams ic9700_extcmds[] =
{
    { {.s = RIG_PARM_ANN}, CMD_PARAM_TYPE_PARM, C_CTL_ANN, 0, SC_MOD_WR, 0, {0x00}, CMD_DAT_INT, 1 },
    { {.s = RIG_PARM_BEEP}, CMD_PARAM_TYPE_PARM, C_CTL_MEM, S_MEM_PARM, SC_MOD_RW, 2, {0x00, 0x29}, CMD_DAT_BOL, 1 },
    { {.s = RIG_PARM_BACKLIGHT}, CMD_PARAM_TYPE_PARM, C_CTL_MEM, S_MEM_PARM, SC_MOD_RW, 2, {0x01, 0x52}, CMD_DAT_LVL, 2 },
    { {.s = RIG_PARM_SCREENSAVER}, CMD_PARAM_TYPE_PARM, C_CTL_MEM, S_MEM_PARM, SC_MOD_RW, 2, {0x01, 0x67}, CMD_DAT_INT, 1 },
    { {.s = RIG_PARM_TIME}, CMD_PARAM_TYPE_PARM, C_CTL_MEM, S_MEM_PARM, SC_MOD_RW, 2, {0x01, 0x80}, CMD_DAT_TIM, 2 },
    { {.s = RIG_PARM_AFIF}, CMD_PARAM_TYPE_PARM, C_CTL_MEM, S_MEM_PARM, SC_MOD_RW, 2, {0x01, 0x05}, CMD_DAT_BOL, 1 },
    { {.s = RIG_PARM_AFIF_ACC}, CMD_PARAM_TYPE_PARM, C_CTL_MEM, S_MEM_PARM, SC_MOD_RW, 2, {0x01, 0x00}, CMD_DAT_BOL, 1 },
    { {.s = RIG_PARM_AFIF_LAN}, CMD_PARAM_TYPE_PARM, C_CTL_MEM, S_MEM_PARM, SC_MOD_RW, 2, {0x01, 0x10}, CMD_DAT_BOL, 1 },
    { {.s = RIG_LEVEL_VOXDELAY}, CMD_PARAM_TYPE_LEVEL, C_CTL_MEM, S_MEM_PARM, SC_MOD_RW, 2, {0x03, 0x30}, CMD_DAT_INT, 1 },
    { {.s = RIG_FUNC_TRANSCEIVE}, CMD_PARAM_TYPE_FUNC, C_CTL_MEM, S_MEM_PARM, SC_MOD_RW, 2, {0x01, 0x27}, CMD_DAT_BOL, 1 },
    { {.s = RIG_LEVEL_SPECTRUM_AVG}, CMD_PARAM_TYPE_LEVEL, C_CTL_MEM, S_MEM_PARM, SC_MOD_RW, 2, {0x01, 0x92}, CMD_DAT_INT, 1 },
    { {.s = RIG_LEVEL_USB_AF}, CMD_PARAM_TYPE_LEVEL, C_CTL_MEM, S_MEM_PARM, SC_MOD_RW, 2, {0x01, 0x06}, CMD_DAT_LVL, 2 },
    { {.s = RIG_PARM_KEYERTYPE}, CMD_PARAM_TYPE_PARM, C_CTL_MEM, S_MEM_PARM, SC_MOD_RW, 2, {0x02, 0x27}, CMD_DAT_INT, 1 },
    { {.s = RIG_PARM_NONE} }
};
static int ic9700_ext_tokens[] =
{
    TOK_SCOPE_MSS, TOK_SCOPE_SDS, TOK_SCOPE_STX, TOK_SCOPE_CFQ, TOK_SCOPE_EDG, TOK_SCOPE_VBW, TOK_SCOPE_MKP, TOK_BACKEND_NONE,
};
static const struct icom_clock_cmds ic9700_clock_cmds = {
  .date_cmds = { 0x01, 0x79 }, .time_cmds = { 0x01, 0x80 }, .offset_cmds = { 0x01, 0x84 }
};

static const struct icom_priv_caps IC9700_priv_caps =
{
    0xA2,   /* default address */
    0,      /* 731 mode */
    1,      /* no XCHG to avoid display flickering */
    ic9700_ts_sc_list,
    .serial_USB_echo_check = 1,  /* USB CI-V may not echo */
    .agc_levels_present = 1,
    .agc_levels = {
        { .level = RIG_AGC_OFF, .icom_level = 0 }, // note this is handled by AGC time constant instead
        { .level = RIG_AGC_FAST, .icom_level = 1 },
        { .level = RIG_AGC_MEDIUM, .icom_level = 2 },
        { .level = RIG_AGC_SLOW, .icom_level = 3 },
        { .level = RIG_AGC_LAST, .icom_level = -1 },
    },
    .spectrum_scope_caps = {
        .spectrum_line_length = 475,
        .single_frame_data_length = 50,
        .data_level_min = 0,
        .data_level_max = 160,
        .signal_strength_min = -80, // TODO: signal strength to be confirmed
        .signal_strength_max = 0,
    },
    .spectrum_edge_frequency_ranges = {
        {
            .range_id = 1,
            .low_freq = 144000000,
            .high_freq = 148000000,
        },
        {
            .range_id = 2,
            .low_freq = 430000000,
            .high_freq = 450000000,
        },
        {
            .range_id = 3,
            .low_freq = 1240000000,
            .high_freq = 1300000000,
        },
        {
            .range_id = 0,
            .low_freq = 0,
            .high_freq = 0,
        },
    },
    .extcmds = ic9700_extcmds,   /* Custom op parameters */
    .x25x26_always = 1,
    .x25x26_possibly = 1,
    .x1cx03_always = 1,
    .x1cx03_possibly = 1,
    .x1ax03_supported = 1,
    .mode_with_filter = 1,
    .data_mode_supported = 1,
    .clock_cmds = &ic9700_clock_cmds,
    .power_status_read_not_supported = 1
};

struct rig_caps ic9700_caps =
{
    RIG_MODEL(RIG_MODEL_IC9700),
    .model_name = "IC-9700",
    .mfg_name =  "Icom",
    .version =  BACKEND_VER ".21",
    .copyright =  "LGPL",
    .status =  RIG_STATUS_STABLE,
    .rig_type =  RIG_TYPE_TRANSCEIVER,
    .ptt_type =  RIG_PTT_RIG,
    .dcd_type =  RIG_DCD_RIG,
    .port_type =  RIG_PORT_SERIAL,
    .serial_rate_min =  4800,
    .serial_rate_max =  38400,
    .serial_data_bits =  8,
    .serial_stop_bits =  1,
    .serial_parity =  RIG_PARITY_NONE,
    .serial_handshake =  RIG_HANDSHAKE_NONE,
    .write_delay =  0,
    .post_write_delay =  0,
    .timeout =  1000,
    .retry =  3,
    .has_get_func =  IC9700_FUNCS,
    .has_set_func =  IC9700_FUNCS,
    .has_get_level =  IC9700_LEVELS,
    .has_set_level =  RIG_LEVEL_SET(IC9700_LEVELS),
    .has_get_parm =  IC9700_PARMS,
    .has_set_parm =  RIG_PARM_SET(IC9700_PARMS),
    .level_gran = {
#define NO_LVL_KEYSPD
#define NO_LVL_CWPITCH
#define NO_LVL_USB_AF
#include "level_gran_icom.h"
#undef NO_LVL_KEYSPD
#undef NO_LVL_CWPITCH
#undef NO_LVL_USB_AF
        [LVL_KEYSPD] = {.min = {.i = 6}, .max = {.i = 48}, .step = {.i = 1}},
        [LVL_CWPITCH] = {.min = {.i = 300}, .max = {.i = 900}, .step = {.i = 1}},
        [LVL_SPECTRUM_SPEED] = {.min = {.i = 0}, .max = {.i = 2}, .step = {.i = 1}},
        [LVL_SPECTRUM_REF] = {.min = {.f = -20.0f}, .max = {.f = 20.0f}, .step = {.f = 0.5f}},
        [LVL_SPECTRUM_AVG] = {.min = {.i = 0}, .max = {.i = 3}, .step = {.i = 1}},
        [LVL_USB_AF] = {.min = {.f = 0.0f}, .max = {.f = 1.0f}, .step = {.f = 1.0f / 255.0f }},
    },
    .parm_gran =  {
        [PARM_BACKLIGHT] = {.min = {.f = 0.0f}, .max = {.f = 1.0f}, .step = {.f = 1.0f / 255.0f}},
        [PARM_BANDSELECT] = {.step = {.s = "BANDUNUSED,BAND70CM,BAND33CM,BAND23CM"}},
        [PARM_BEEP] = {.min = {.i = 0}, .max = {.i = 1}},
        [PARM_SCREENSAVER] = {.min = {.i = 0}, .max = {.i = 3}, .step = {.i = 1}},
        [PARM_KEYERTYPE] = {.step = {.s = "STRAIGHT,BUG,PADDLE"}},
    },
    .ext_tokens = ic9700_ext_tokens,
    .extlevels = icom_ext_levels,
    .ctcss_list =  full_ctcss_list,
    .dcs_list =  NULL,
    .preamp =   { 1, 2, RIG_DBLST_END, },
    .attenuator =   { 10, RIG_DBLST_END, },
    .max_rit =  Hz(9999),
    .max_xit =  Hz(9999),
    .max_ifshift =  Hz(0),
    .agc_level_count = 3,
    .agc_levels = { RIG_AGC_OFF, RIG_AGC_FAST, RIG_AGC_MEDIUM, RIG_AGC_SLOW },
    .targetable_vfo = RIG_TARGETABLE_FREQ | RIG_TARGETABLE_MODE | RIG_TARGETABLE_SPECTRUM,
    .vfo_ops =  IC9700_VFO_OPS,
    .scan_ops =  IC9700_SCAN_OPS,
    .transceive =  RIG_TRN_RIG,
    .bank_qty =   3,
    .chan_desc_sz =  0,

    .chan_list =  {
        {   1,  99, RIG_MTYPE_MEM  },
        {   1,  8,  RIG_MTYPE_VOICE },
        {   1,  8,  RIG_MTYPE_MORSE },
        RIG_CHAN_END,
    },

    // Hopefully any future changes in bandplans can be fixed with firmware updates
    // So we use the global REGION2 macros in here
    .rx_range_list1 =   { // USA Version -- United States
        {MHz(144), MHz(148), IC9700_ALL_RX_MODES, -1, -1, IC9700_VFOS, RIG_ANT_CURR, "USA"},
        {MHz(430), MHz(450), IC9700_ALL_RX_MODES, -1, -1, IC9700_VFOS, RIG_ANT_CURR, "USA"},
        {MHz(1240), MHz(1300), IC9700_ALL_RX_MODES, -1, -1, IC9700_VFOS, RIG_ANT_CURR, "USA"},
        RIG_FRNG_END,
    },
    .tx_range_list1 =  {
        {MHz(144), MHz(148), IC9700_ALL_TX_MODES ^ RIG_MODE_AM, W(0.5), W(100), IC9700_VFOS, RIG_ANT_CURR, "USA"},
        {MHz(430), MHz(450), IC9700_ALL_TX_MODES ^ RIG_MODE_AM, W(0.5), W(75), IC9700_VFOS, RIG_ANT_CURR, "USA"},
        {MHz(1240), MHz(1300), IC9700_ALL_TX_MODES ^ RIG_MODE_AM, W(0.1), W(10), IC9700_VFOS, RIG_ANT_CURR, "USA"},
        {MHz(144), MHz(148), RIG_MODE_AM, W(0.125), W(25), IC9700_VFOS, RIG_ANT_CURR, "USA"},
        {MHz(430), MHz(450), RIG_MODE_AM, W(0.125), W(18.75), IC9700_VFOS, RIG_ANT_CURR, "USA"},
        {MHz(1240), MHz(1300), RIG_MODE_AM, W(0.025), W(2.5), IC9700_VFOS, RIG_ANT_CURR, "USA"},
        RIG_FRNG_END,
    },

    .rx_range_list2 =   { // EUR Version -- Europe
        {MHz(144), MHz(146), IC9700_ALL_RX_MODES, -1, -1, IC9700_VFOS, RIG_ANT_CURR, "EUR"},
        {MHz(430), MHz(440), IC9700_ALL_RX_MODES, -1, -1, IC9700_VFOS, RIG_ANT_CURR, "EUR"},
        {MHz(1240), MHz(1300), IC9700_ALL_RX_MODES, -1, -1, IC9700_VFOS, RIG_ANT_CURR, "EUR"},
        RIG_FRNG_END,
    },
    .tx_range_list2 =   {
        {MHz(144), MHz(146), IC9700_ALL_TX_MODES ^ RIG_MODE_AM, W(0.5), W(100), IC9700_VFOS, RIG_ANT_CURR, "EUR"},
        {MHz(430), MHz(440), IC9700_ALL_TX_MODES ^ RIG_MODE_AM, W(0.5), W(75), IC9700_VFOS, RIG_ANT_CURR, "EUR"},
        {MHz(1240), MHz(1300), IC9700_ALL_TX_MODES ^ RIG_MODE_AM, W(0.1), W(10), IC9700_VFOS, RIG_ANT_CURR, "EUR"},
        {MHz(144), MHz(146), RIG_MODE_AM, W(0.125), W(25), IC9700_VFOS, RIG_ANT_CURR, "EUR"},
        {MHz(430), MHz(440), RIG_MODE_AM, W(0.125), W(18.75), IC9700_VFOS, RIG_ANT_CURR, "EUR"},
        {MHz(1240), MHz(1300), RIG_MODE_AM, W(0.025), W(2.5), IC9700_VFOS, RIG_ANT_CURR, "EUR"},
        RIG_FRNG_END,
    },

    .rx_range_list3 =   { // ITR Version -- Italy
        {MHz(144), MHz(146), IC9700_ALL_RX_MODES, -1, -1, IC9700_VFOS, RIG_ANT_CURR, "ITR"},
        {MHz(430), MHz(434), IC9700_ALL_RX_MODES, -1, -1, IC9700_VFOS, RIG_ANT_CURR, "ITR"},
        {MHz(435), MHz(438), IC9700_ALL_RX_MODES, -1, -1, IC9700_VFOS, RIG_ANT_CURR, "ITR"},
        {MHz(1240), MHz(1245), IC9700_ALL_RX_MODES, -1, -1, IC9700_VFOS, RIG_ANT_CURR, "ITR"},
        {MHz(1270), MHz(1298), IC9700_ALL_RX_MODES, -1, -1, IC9700_VFOS, RIG_ANT_CURR, "ITR"},
        RIG_FRNG_END,
    },
    .tx_range_list3 =  {
        {MHz(144), MHz(146), IC9700_ALL_TX_MODES ^ RIG_MODE_AM, W(0.5), W(100), IC9700_VFOS, RIG_ANT_CURR, "ITR"},
        {MHz(430), MHz(434), IC9700_ALL_TX_MODES ^ RIG_MODE_AM, W(0.5), W(75), IC9700_VFOS, RIG_ANT_CURR, "ITR"},
        {MHz(435), MHz(438), IC9700_ALL_TX_MODES ^ RIG_MODE_AM, W(0.5), W(75), IC9700_VFOS, RIG_ANT_CURR, "ITR"},
        {MHz(1240), MHz(1245), IC9700_ALL_TX_MODES ^ RIG_MODE_AM, W(0.1), W(10), IC9700_VFOS, RIG_ANT_CURR, "ITR"},
        {MHz(1270), MHz(1298), IC9700_ALL_TX_MODES ^ RIG_MODE_AM, W(0.1), W(10), IC9700_VFOS, RIG_ANT_CURR, "ITR"},
        {MHz(144), MHz(146), RIG_MODE_AM, W(0.125), W(25), IC9700_VFOS, RIG_ANT_CURR, "ITR"},
        {MHz(430), MHz(434), RIG_MODE_AM, W(0.125), W(18.75), IC9700_VFOS, RIG_ANT_CURR, "ITR"},
        {MHz(435), MHz(438), RIG_MODE_AM, W(0.125), W(18.75), IC9700_VFOS, RIG_ANT_CURR, "ITR"},
        {MHz(1240), MHz(1245), RIG_MODE_AM, W(0.025), W(2.5), IC9700_VFOS, RIG_ANT_CURR, "ITR"},
        {MHz(1270), MHz(1298), RIG_MODE_AM, W(0.025), W(2.5), IC9700_VFOS, RIG_ANT_CURR, "ITR"},
        RIG_FRNG_END,
    },

    .rx_range_list4 =   { // TPE Version -- Taiwan ??
        {MHz(144), MHz(146), IC9700_ALL_RX_MODES, -1, -1, IC9700_VFOS, RIG_ANT_CURR, "TPE"},
        {MHz(430), MHz(432), IC9700_ALL_RX_MODES, -1, -1, IC9700_VFOS, RIG_ANT_CURR, "TPE"},
        {MHz(1260), MHz(1265), IC9700_ALL_RX_MODES, -1, -1, IC9700_VFOS, RIG_ANT_CURR, "TPE"},
        RIG_FRNG_END,
    },
    .tx_range_list4 =  {
        {MHz(144), MHz(146), IC9700_ALL_TX_MODES ^ RIG_MODE_AM, W(0.5), W(100), IC9700_VFOS, RIG_ANT_CURR, "TPE"},
        {MHz(430), MHz(432), IC9700_ALL_TX_MODES ^ RIG_MODE_AM, W(0.5), W(75), IC9700_VFOS, RIG_ANT_CURR, "TPE"},
        {MHz(1260), MHz(1265), IC9700_ALL_TX_MODES ^ RIG_MODE_AM, W(0.1), W(10), IC9700_VFOS, RIG_ANT_CURR, "TPE"},
        {MHz(144), MHz(146), RIG_MODE_AM, W(0.125), W(25), IC9700_VFOS, RIG_ANT_CURR, "TPE"},
        {MHz(430), MHz(432), RIG_MODE_AM, W(0.125), W(18.75), IC9700_VFOS, RIG_ANT_CURR, "TPE"},
        {MHz(1260), MHz(1265), RIG_MODE_AM, W(0.025), W(2.5), IC9700_VFOS, RIG_ANT_CURR, "TPE"},
        RIG_FRNG_END,
    },

    .rx_range_list5 =   { // KOR Version -- Republic of Korea
        {MHz(144), MHz(146), IC9700_ALL_RX_MODES, -1, -1, IC9700_VFOS, RIG_ANT_CURR, "KOR"},
        {MHz(430), MHz(440), IC9700_ALL_RX_MODES, -1, -1, IC9700_VFOS, RIG_ANT_CURR, "KOR"},
        {MHz(1260), MHz(1300), IC9700_ALL_RX_MODES, -1, -1, IC9700_VFOS, RIG_ANT_CURR, "KOR"},
        RIG_FRNG_END,
    },
    .tx_range_list5 =  {
        {MHz(144), MHz(146), IC9700_ALL_TX_MODES ^ RIG_MODE_AM, W(0.5), W(100), IC9700_VFOS, RIG_ANT_CURR, "KOR"},
        {MHz(430), MHz(440), IC9700_ALL_TX_MODES ^ RIG_MODE_AM, W(0.5), W(75), IC9700_VFOS, RIG_ANT_CURR, "KOR"},
        {MHz(1260), MHz(1300), IC9700_ALL_TX_MODES ^ RIG_MODE_AM, W(0.1), W(10), IC9700_VFOS, RIG_ANT_CURR, "KOR"},
        {MHz(144), MHz(146), RIG_MODE_AM, W(0.125), W(25), IC9700_VFOS, RIG_ANT_CURR, "KOR"},
        {MHz(430), MHz(440), RIG_MODE_AM, W(0.125), W(18.75), IC9700_VFOS, RIG_ANT_CURR, "KOR"},
        {MHz(1260), MHz(1300), RIG_MODE_AM, W(0.025), W(2.5), IC9700_VFOS, RIG_ANT_CURR, "KOR"},
        RIG_FRNG_END,
    },

    .tuning_steps = {
        {IC9700_ALL_RX_MODES, Hz(1)},
        {IC9700_ALL_RX_MODES, Hz(10)},
        {IC9700_ALL_RX_MODES, Hz(100)},
        {IC9700_ALL_RX_MODES, Hz(500)},
        {IC9700_ALL_RX_MODES, kHz(1)},
        {IC9700_ALL_RX_MODES, kHz(5)},
        {IC9700_ALL_RX_MODES, kHz(6.25)},
        {IC9700_ALL_RX_MODES, kHz(10)},
        {IC9700_ALL_RX_MODES, kHz(12.5)},
        {IC9700_ALL_RX_MODES, kHz(20)},
        {IC9700_ALL_RX_MODES, kHz(25)},
        {IC9700_ALL_RX_MODES, kHz(50)},
        {IC9700_ALL_RX_MODES, kHz(100)},
        RIG_TS_END,
    },

    /* mode/filter list, remember: order matters! But duplication may speed up search.  Put the most commonly used modes first!  Remember these are defaults, with dsp rigs you can change them to anything you want except FM and WFM which are fixed */
    .filters =  {
        {RIG_MODE_SSB, kHz(2.4)},
        {RIG_MODE_SSB, kHz(1.8)},
        {RIG_MODE_SSB, kHz(3)},
        {RIG_MODE_CW | RIG_MODE_CWR | RIG_MODE_RTTY | RIG_MODE_RTTYR, Hz(500)},
        {RIG_MODE_CW | RIG_MODE_CWR | RIG_MODE_RTTY | RIG_MODE_RTTYR, Hz(250)},
        {RIG_MODE_CW | RIG_MODE_CWR, kHz(1.2)},
        {RIG_MODE_RTTY | RIG_MODE_RTTYR, kHz(2.4)},
        {RIG_MODE_AM | RIG_MODE_PKTAM, kHz(6)},
        {RIG_MODE_AM | RIG_MODE_PKTAM, kHz(3)},
        {RIG_MODE_AM | RIG_MODE_PKTAM, kHz(9)},
        {RIG_MODE_FM | RIG_MODE_PKTFM, kHz(15)},
        {RIG_MODE_FM | RIG_MODE_PKTFM, kHz(7)},
        {RIG_MODE_FM | RIG_MODE_PKTFM, kHz(10)},
        RIG_FLT_END,
    },

    .str_cal = IC9700_STR_CAL,
    .swr_cal = IC9700_SWR_CAL,
    .alc_cal = IC9700_ALC_CAL,
    .rfpower_meter_cal = IC9700_RFPOWER_METER_CAL,
    .comp_meter_cal = IC9700_COMP_METER_CAL,
    .vd_meter_cal = IC9700_VD_METER_CAL,
    .id_meter_cal = IC9700_ID_METER_CAL,

    .spectrum_scopes = {
        {
            .id = 0,
            .name = "Main",
        },
        {
            .id = 1,
            .name = "Sub",
        },
        {
            .id = -1,
            .name = NULL,
        },
    },
    .spectrum_modes = {
        RIG_SPECTRUM_MODE_CENTER,
        RIG_SPECTRUM_MODE_FIXED,
        RIG_SPECTRUM_MODE_CENTER_SCROLL,
        RIG_SPECTRUM_MODE_FIXED_SCROLL,
        RIG_SPECTRUM_MODE_NONE,
    },
    .spectrum_spans = {
        5000,
        10000,
        20000,
        50000,
        100000,
        200000,
        500000,
        1000000,
        0,
    },
    .spectrum_avg_modes = {
        {
            .id = 0,
            .name = "OFF",
        },
        {
            .id = 1,
            .name = "2",
        },
        {
            .id = 2,
            .name = "3",
        },
        {
            .id = 3,
            .name = "4",
        },
    },

    .async_data_supported = 1,
    .read_frame_direct = icom_read_frame_direct,
    .is_async_frame = icom_is_async_frame,
    .process_async_frame = icom_process_async_frame,

    .cfgparams =  icom_cfg_params,
    .set_conf =  icom_set_conf,
    .get_conf =  icom_get_conf,

    .priv = (void *)& IC9700_priv_caps,
    .rig_init =   icom_init,
    .rig_cleanup =   icom_cleanup,
    .rig_open =  icom_rig_open,
    .rig_close =  icom_rig_close,

    .set_freq =  icom_set_freq,
    .get_freq =  icom_get_freq,
    .set_mode =  icom_set_mode,
    .get_mode =  icom_get_mode,
    // IC-9700 can indicate Main/Sub band selection, but not VFO A/B, so leave get_vfo not implemented
//    .get_vfo =  icom_get_vfo,
    .set_vfo =  ic9700_select_vfo,
    .set_ant =  NULL,
    .get_ant =  NULL,

    .set_rit =  icom_set_rit_new,
    .get_rit =  icom_get_rit_new,

    .decode_event =  icom_decode_event,
    .set_level =  icom_set_level,
    .get_level =  icom_get_level,
    .set_ext_level =  icom_set_ext_level,
    .get_ext_level =  icom_get_ext_level,
    .set_func =  icom_set_func,
    .get_func =  icom_get_func,
    .set_parm =  icom_set_parm,
    .get_parm =  icom_get_parm,
    .set_mem =  icom_set_mem,
    .vfo_op =  icom_vfo_op,
    .scan =  icom_scan,
    .set_ptt =  icom_set_ptt,
    .get_ptt =  icom_get_ptt,
    .get_dcd =  icom_get_dcd,
    .set_ts =  icom_set_ts,
    .get_ts =  icom_get_ts,
    .set_rptr_shift =  icom_set_rptr_shift,
    .get_rptr_shift =  icom_get_rptr_shift,
    .set_rptr_offs =  icom_set_rptr_offs,
    .get_rptr_offs =  icom_get_rptr_offs,
    .set_ctcss_tone =  icom_set_ctcss_tone,
    .get_ctcss_tone =  icom_get_ctcss_tone,
    .set_ctcss_sql =  icom_set_ctcss_sql,
    .get_ctcss_sql =  icom_get_ctcss_sql,
    .set_split_freq_mode = ic9700_set_split_freq_mode,
    .set_split_freq = ic9700_set_split_freq,
    .set_split_mode = ic9700_set_split_mode,
    .get_split_freq = ic9700_get_split_freq,
    .get_split_mode = ic9700_get_split_mode,
    .set_split_vfo = ic9700_set_split_vfo,
    .get_split_vfo =  icom_get_split_vfo,
    .get_powerstat = icom_get_powerstat,
    .set_powerstat = icom_set_powerstat,
    .power2mW = icom_power2mW,
    .mW2power = icom_mW2power,
    .send_morse = icom_send_morse,
    .stop_morse = icom_stop_morse,
    .wait_morse = rig_wait_morse,
    .send_voice_mem = icom_send_voice_mem,
    .stop_voice_mem = icom_stop_voice_mem,
    .set_clock = icom_set_clock,
    .get_clock = icom_get_clock,
    .hamlib_check_rig_caps = HAMLIB_CHECK_RIG_CAPS
};

/* The IC-910 and IC-9100 share this selector. */
int ic9700_set_vfo(RIG *rig, vfo_t vfo)
{
    unsigned char ackbuf[MAXFRAMELEN];
    int ack_len = sizeof(ackbuf);
    int retval;
    int vfo_is_main_or_sub = (vfo == RIG_VFO_MAIN) || (vfo == RIG_VFO_SUB);
    struct rig_cache_routing_snapshot routing;

    ENTERFUNC;
    rig_get_cache_routing_snapshot(rig, &routing);

    rig_debug(RIG_DEBUG_VERBOSE, "%s: vfo=%s\n", __func__, rig_strvfo(vfo));

    if (routing.satmode && !vfo_is_main_or_sub)
    {
        // Translate VFO A/B to Main/Sub in satellite mode
        if (vfo == RIG_VFO_A)
        {
            vfo = RIG_VFO_MAIN;
        }
        else if (vfo == RIG_VFO_B)
        {
            vfo = RIG_VFO_SUB;
        }
        else
        {
            rig_debug(RIG_DEBUG_ERR, "%s: Invalid VFO %s in satellite mode\n", __func__,
                      rig_strvfo(vfo));
            RETURNFUNC(-RIG_EINVAL);
        }
    }

    if (vfo == RIG_VFO_A)
    {
        retval = icom_transaction(rig, C_SET_VFO, S_VFOA, NULL, 0, ackbuf, &ack_len);
    }
    else if (vfo == RIG_VFO_B)
    {
        if (routing.satmode)
        {
            rig_debug(RIG_DEBUG_WARN, "%s: cannot switch to VFOB when in satmode\n",
                      __func__);
            // we return RIG_OK anyways as this should just be a bad request
            RETURNFUNC(RIG_OK);
        }

        retval = icom_transaction(rig, C_SET_VFO, S_VFOB, NULL, 0, ackbuf, &ack_len);
    }
    else if (vfo == RIG_VFO_MAIN || vfo == RIG_VFO_MAIN_A || vfo == RIG_VFO_MAIN_B)
    {
        // First switch to Main receiver
        retval = icom_transaction(rig, C_SET_VFO, S_MAIN, NULL, 0, ackbuf, &ack_len);

        if (retval != RIG_OK)
        {
            rig_debug(RIG_DEBUG_ERR, "%s: %s\n", __func__, rigerror(retval));
            RETURNFUNC(retval);
        }

        if (routing.satmode && vfo == RIG_VFO_MAIN_B)
        {
            rig_debug(RIG_DEBUG_WARN, "%s: cannot switch to VFOB when in satmode\n",
                      __func__);
            // we return RIG_OK anyways as this should just be a bad request
            RETURNFUNC(RIG_OK);
        }

        if (vfo == RIG_VFO_MAIN_A || vfo == RIG_VFO_MAIN_B)
        {
            int subcmd = vfo == RIG_VFO_MAIN_A ? S_VFOA : S_VFOB;
            retval = icom_transaction(rig, C_SET_VFO, subcmd, NULL, 0, ackbuf, &ack_len);
        }
    }
    else if (vfo == RIG_VFO_SUB || vfo == RIG_VFO_SUB_A || vfo == RIG_VFO_SUB_B)
    {
        // First switch to Sub receiver
        retval = icom_transaction(rig, C_SET_VFO, S_SUB, NULL, 0, ackbuf, &ack_len);

        if (retval != RIG_OK)
        {
            rig_debug(RIG_DEBUG_ERR, "%s: %s\n", __func__, rigerror(retval));
            RETURNFUNC(retval);
        }

        if (routing.satmode && vfo == RIG_VFO_SUB_B)
        {
            rig_debug(RIG_DEBUG_WARN, "%s: cannot switch to VFOB when in satmode\n",
                      __func__);
            // we return RIG_OK anyways as this should just be a bad request
            RETURNFUNC(RIG_OK);
        }

        if (vfo == RIG_VFO_SUB_A || vfo == RIG_VFO_SUB_B)
        {
            HAMLIB_TRACE;
            int subcmd = vfo == RIG_VFO_SUB_A ? S_VFOA : S_VFOB;
            retval = icom_transaction(rig, C_SET_VFO, subcmd, NULL, 0, ackbuf, &ack_len);
        }
    }
    else if (vfo == RIG_VFO_MEM)
    {
        RETURNFUNC(icom_set_vfo(rig, vfo));
    }
    else
    {
        // Unsupported VFO
        RETURNFUNC(-RIG_EINVAL);
    }

    if (retval != RIG_OK)
    {
        rig_debug(RIG_DEBUG_ERR, "%s: %s\n", __func__, rigerror(retval));
        RETURNFUNC(retval);
    }

    RETURNFUNC(retval);
}

static vfo_t receiver_of(vfo_t vfo)
{
    if (vfo & (RIG_VFO_MAIN | RIG_VFO_MAIN_A | RIG_VFO_MAIN_B))
    {
        return RIG_VFO_MAIN;
    }

    if (vfo & (RIG_VFO_SUB | RIG_VFO_SUB_A | RIG_VFO_SUB_B))
    {
        return RIG_VFO_SUB;
    }

    return RIG_VFO_NONE;
}

static vfo_t letter_of(vfo_t vfo)
{
    if (vfo & (RIG_VFO_A | RIG_VFO_MAIN_A | RIG_VFO_SUB_A))
    {
        return RIG_VFO_A;
    }

    if (vfo & (RIG_VFO_B | RIG_VFO_MAIN_B | RIG_VFO_SUB_B))
    {
        return RIG_VFO_B;
    }

    return RIG_VFO_NONE;
}

static int send_command(RIG *rig, int cmd, int subcmd,
                        const unsigned char *data, int size)
{
    unsigned char reply[MAXFRAMELEN];
    int len = sizeof(reply);
    int status = icom_transaction(rig, cmd, subcmd, data, size, reply, &len);

    if (status != RIG_OK) { return status; }

    return len == 1 && reply[0] == ACK ? RIG_OK : -RIG_EPROTO;
}

static int select_register(RIG *rig, vfo_t vfo)
{
    int subcmd;

    switch (vfo)
    {
    case RIG_VFO_MAIN: subcmd = S_MAIN; break;

    case RIG_VFO_SUB: subcmd = S_SUB; break;

    case RIG_VFO_A: subcmd = S_VFOA; break;

    case RIG_VFO_B: subcmd = S_VFOB; break;

    default: return -RIG_EINVAL;
    }

    return send_command(rig, C_SET_VFO, subcmd, NULL, 0);
}

void ic9700_invalidate_routing(RIG *rig)
{
    struct icom_priv_data *priv = STATE(rig)->priv;
    priv->memory_receiver = RIG_VFO_NONE;
    rig_set_current_vfo_state(rig, RIG_VFO_CURR);
    rig_set_split_routing_state(rig, RIG_SPLIT_OFF, RIG_VFO_CURR, RIG_VFO_CURR);
    rig_invalidate_cache(rig);
}

void ic9700_forget_selection(RIG *rig)
{
    struct icom_priv_data *priv = STATE(rig)->priv;
    priv->selection[0].letter = priv->selection[1].letter = RIG_VFO_NONE;
    ic9700_invalidate_routing(rig);
}

static void check_session(RIG *rig)
{
    struct icom_priv_data *priv = STATE(rig)->priv;

    if (__atomic_exchange_n(&priv->selection_lost, 0, __ATOMIC_ACQ_REL))
    {
        ic9700_forget_selection(rig);
    }
}

int ic9700_exchange(RIG *rig)
{
    struct icom_priv_data *priv = STATE(rig)->priv;
    struct ic9700_selection *band = priv->selection;
    check_session(rig);
    int ret = send_command(rig, C_SET_VFO, S_XCHNG, NULL, 0);

    if (ret == -RIG_ERJCTED) { return ret; }

    /* A/B travels with the band. A lost reply leaves both assignments
     * uncertain, and a memory selection is not an A/B recovery hint. */
    if (ret == RIG_OK)
    {
        struct ic9700_selection main = band[0];
        band[0] = band[1];
        band[1] = main;

        if (band[0].letter != RIG_VFO_MEM && band[1].letter != RIG_VFO_MEM)
        {
            ic9700_invalidate_routing(rig);
            return RIG_OK;
        }
    }
    else if (band[0].rx_uncertain || band[1].rx_uncertain)
    {
        band[0].rx_uncertain = band[1].rx_uncertain = true;
    }

    ic9700_forget_selection(rig);
    return ret;
}

static int check_receiver(RIG *rig, vfo_t receiver)
{
    vfo_t active;
    int ret = icom_get_vfo(rig, &active);

    if (ret != RIG_OK) { return ret; }

    return active == receiver ? RIG_OK : -RIG_EPROTO;
}

static int ic9700_select_vfo(RIG *rig, vfo_t vfo)
{
    struct icom_priv_data *priv = STATE(rig)->priv;
    vfo_t receiver, letter;
    int satmode = 0;
    int ret = RIG_OK;

    check_session(rig);

    if (vfo & (vfo - 1)) { return -RIG_EINVAL; }

    if (vfo != RIG_VFO_MAIN && vfo != RIG_VFO_SUB)
    {
        ret = icom_get_func(rig, RIG_VFO_CURR, RIG_FUNC_SATMODE, &satmode);

        if (ret != RIG_OK) { return ret; }
    }

    if (satmode)
    {
        if (vfo == RIG_VFO_A) { vfo = RIG_VFO_MAIN; }

        if (vfo == RIG_VFO_B) { vfo = RIG_VFO_SUB; }

        if (vfo != RIG_VFO_MAIN && vfo != RIG_VFO_SUB) { return -RIG_EINVAL; }
    }

    receiver = receiver_of(vfo);
    letter = letter_of(vfo);

    if (receiver)
    {
        ret = select_register(rig, receiver);

        if (ret != RIG_OK)
        {
            ic9700_invalidate_routing(rig);
            return ret;
        }
    }

    if (vfo == RIG_VFO_MEM || vfo == RIG_VFO_VFO)
    {
        ret = icom_get_vfo(rig, &receiver);

        if (ret != RIG_OK) { return ret; }

        ret = send_command(rig, vfo == RIG_VFO_MEM ? C_SET_MEM : C_SET_VFO,
                           -1, NULL, 0);

        if (ret == RIG_OK)
        {
            priv->selection[receiver == RIG_VFO_SUB].letter =
                vfo == RIG_VFO_MEM ? RIG_VFO_MEM : RIG_VFO_NONE;
        }
    }
    else if (letter)
    {
        if (receiver)
        {
            ret = check_receiver(rig, receiver);

            if (ret != RIG_OK)
            {
                ic9700_invalidate_routing(rig);
                return ret;
            }
        }

        ret = select_register(rig, letter);

        /* Keep the public A/B name relative. A later operation must
         * still query the receiver before using this recovery hint. */
        if (ret == RIG_OK)
        {
            ret = receiver ? check_receiver(rig, receiver)
                  : icom_get_vfo(rig, &receiver);

            if (ret != RIG_OK)
            {
                ic9700_forget_selection(rig);
                return ret;
            }
        }

        if (ret == RIG_OK)
        {
            struct ic9700_selection *band = &priv->selection[receiver == RIG_VFO_SUB];
            band->letter = letter;
            band->rx_uncertain = false;
        }
    }
    else if (!receiver) { return -RIG_EINVAL; }

    if (ret != RIG_OK)
    {
        if (!receiver && ret != -RIG_ERJCTED)
        {
            ic9700_forget_selection(rig);
            return ret;
        }

        if (ret != -RIG_ERJCTED)
        {
            priv->selection[receiver == RIG_VFO_SUB].letter = RIG_VFO_NONE;
        }

        ic9700_invalidate_routing(rig);
        return ret;
    }

    priv->memory_receiver = vfo == RIG_VFO_MEM ? receiver : RIG_VFO_NONE;
    rig_set_current_vfo_state(rig, vfo);

    if (receiver == RIG_VFO_MAIN && letter)
    {
        struct rig_cache_routing_snapshot routing;
        rig_get_cache_routing_snapshot(rig, &routing);

        if (routing.split && !routing.satmode)
        {
            rig_set_split_routing_state(rig, RIG_SPLIT_ON,
                                        letter == RIG_VFO_A ? RIG_VFO_MAIN_A : RIG_VFO_MAIN_B,
                                        letter == RIG_VFO_A ? RIG_VFO_MAIN_B : RIG_VFO_MAIN_A);
        }
    }

    return ret;
}

static int read_frequency(RIG *rig, int cmd, int subcmd, freq_t *freq)
{
    unsigned char reply[MAXFRAMELEN];
    int len = sizeof(reply);
    int offset = subcmd < 0 ? 1 : 2;
    int ret = icom_transaction(rig, cmd, subcmd, NULL, 0, reply, &len);

    if (ret != RIG_OK) { return ret; }

    if (cmd == C_RD_FREQ && len == 2 && reply[0] == cmd && reply[1] == 0xff)
    {
        *freq = RIG_FREQ_NONE;
        return RIG_OK;
    }

    if (len != offset + 5 || reply[0] != cmd
            || (subcmd >= 0 && reply[1] != subcmd))
    {
        return -RIG_EPROTO;
    }

    for (int i = offset; i < len; i++)
    {
        if ((reply[i] & 15) > 9 || reply[i] > 0x99) { return -RIG_EPROTO; }
    }

    *freq = from_bcd(reply + offset, 10);
    return RIG_OK;
}

int ic9700_check_memory_receiver(RIG *rig, vfo_t *active)
{
    struct icom_priv_data *priv = STATE(rig)->priv;
    check_session(rig);

    if (!priv->memory_receiver || rig_get_current_vfo_state(rig) != RIG_VFO_MEM)
    {
        return -RIG_ENAVAIL;
    }

    int ret = icom_get_vfo(rig, active);

    if (ret != RIG_OK) { return ret; }

    if (*active != priv->memory_receiver)
    {
        ic9700_invalidate_routing(rig);
        return -RIG_ENAVAIL;
    }

    return RIG_OK;
}

static int check_target_routing(RIG *rig, const struct rig_vfo_scope *target)
{
    if (!target->target_receiver) { return RIG_OK; }

    if (target->check_satmode)
    {
        int satmode;
        int ret = icom_get_func(rig, RIG_VFO_CURR, RIG_FUNC_SATMODE, &satmode);

        if (ret != RIG_OK) { return ret; }

        if (satmode != target->satmode) { return -RIG_EPROTO; }
    }

    return check_receiver(rig, target->target_receiver);
}

static int require_receive(RIG *rig)
{
    ptt_t ptt;
    int ret = icom_get_ptt(rig, RIG_VFO_CURR, &ptt);

    if (ret != RIG_OK) { return ret; }

    return ptt == RIG_PTT_OFF ? RIG_OK : -RIG_ENAVAIL;
}

/* CI-V 25/26 take a Main-relative index. Active-receiver commands
 * omit the subcommand entirely. */
enum ic9700_register
{
    ACTIVE_REGISTER = -1,
    MAIN_SELECTED = 0,
    MAIN_OTHER = 1
};

struct ic9700_transfer
{
    struct rig_vfo_scope scope;
    enum ic9700_register reg;
    vfo_t letter;
    freq_t initial_freq;
    freq_t alternate_freq;
};

/* 07 D2 identifies a receiver only. 25 and 26 address the selected and
 * unselected Main registers even when the active receiver is Sub. */
static int prepare_target(RIG *rig, vfo_t vfo, enum ic9700_register *reg,
                          struct rig_vfo_scope *target)
{
    struct icom_priv_data *priv = STATE(rig)->priv;
    struct rig_cache_routing_snapshot routing;
    vfo_t active, receiver, letter, previous;
    int ret;

    *target = (struct rig_vfo_scope) { 0 };

    if (reg) { *reg = ACTIVE_REGISTER; }

    check_session(rig);

    if (vfo == RIG_VFO_CURR) { return RIG_OK; }

    /* In satellite mode A/B name receivers. Recheck before interpreting
     * letters and before using a previous satellite observation for reads. */
    if ((vfo != RIG_VFO_MAIN && vfo != RIG_VFO_SUB)
            || (reg && rig_get_cache_satmode(rig)))
    {
        int satmode;
        ret = icom_get_func(rig, RIG_VFO_CURR, RIG_FUNC_SATMODE, &satmode);

        if (ret != RIG_OK) { return ret; }
    }

    rig_get_cache_routing_snapshot(rig, &routing);

    if (vfo == RIG_VFO_MEM)
    {
        freq_t unused;

        ret = ic9700_check_memory_receiver(rig, &active);

        if (ret != RIG_OK) { return ret; }

        /* Only Main has a passive VFO exit check. A NAK is also possible
         * in Call or DR, so it cannot authorize a write or a setting. */
        if (!reg || active != RIG_VFO_MAIN) { return -RIG_ENAVAIL; }

        ret = read_frequency(rig, C_SEND_SEL_FREQ, 1, &unused);

        if (ret == -RIG_ERJCTED) { return RIG_OK; }

        priv->selection[0].letter = RIG_VFO_NONE;
        ic9700_invalidate_routing(rig);
        return ret == RIG_OK ? -RIG_ENAVAIL : ret;
    }

    if (vfo & (vfo - 1)) { return -RIG_EINVAL; }

    target->check_satmode = letter_of(vfo) || vfo == RIG_VFO_OTHER;
    target->satmode = routing.satmode;

    if (routing.satmode)
    {
        if (vfo == RIG_VFO_A) { vfo = RIG_VFO_MAIN; }

        if (vfo == RIG_VFO_B) { vfo = RIG_VFO_SUB; }

        if (vfo & VFO_DUAL) { return -RIG_EINVAL; }
    }
    else if (reg && vfo == RIG_VFO_MAIN)
    {
        *reg = MAIN_SELECTED;
        return RIG_OK;
    }

    ret = icom_get_vfo(rig, &active);

    if (ret != RIG_OK) { return ret; }

    if (priv->memory_receiver && active != priv->memory_receiver)
    {
        priv->memory_receiver = RIG_VFO_NONE;
        routing.current_vfo = active;
        rig_set_current_vfo_state(rig, active);
    }

    if (receiver_of(routing.current_vfo)
            && receiver_of(routing.current_vfo) != active)
    {
        routing.current_vfo = active;
        rig_set_current_vfo_state(rig, active);
    }

    if (vfo == RIG_VFO_OTHER)
    {
        if (routing.satmode)
        {
            vfo = active == RIG_VFO_MAIN ? RIG_VFO_SUB : RIG_VFO_MAIN;
        }
        else if (reg && active == RIG_VFO_MAIN)
        {
            *reg = MAIN_OTHER;
            return RIG_OK;
        }
        else { return -RIG_ENAVAIL; }
    }

    receiver = receiver_of(vfo);
    letter = letter_of(vfo);

    if (!receiver && !letter) { return -RIG_EINVAL; }

    if (!receiver) { receiver = active; }

    bool selecting = receiver != active || letter;

    /* Passive polling verifies the whole sample and can retry a change. */
    if (rig_is_passive_vfo_poll(rig))
    {
        return selecting ? -RIG_ENTARGET : RIG_OK;
    }

    if (selecting)
    {
        if (routing.ptt) { return -RIG_ENAVAIL; }

        ret = require_receive(rig);

        if (ret != RIG_OK) { return ret; }
    }

    struct ic9700_selection *band = &priv->selection[receiver == RIG_VFO_SUB];

    previous = band->letter;

    if (letter && receiver == RIG_VFO_MAIN)
    {
        /* Main Memory, Call and DR can reject 25 01. Do not select a
         * letter on any inconclusive reply: doing so exits those modes. */
        ret = read_frequency(rig, C_SEND_SEL_FREQ, MAIN_OTHER,
                             &target->main_before);

        if (ret != RIG_OK) { return ret == -RIG_ERJCTED ? -RIG_ENAVAIL : ret; }

        if (previous == RIG_VFO_MEM)
        {
            previous = RIG_VFO_NONE;

            if (priv->memory_receiver == receiver)
            {
                priv->memory_receiver = RIG_VFO_NONE;
                routing.current_vfo = active;
            }
        }
    }
    else if (letter && previous == RIG_VFO_MEM) { return -RIG_ENAVAIL; }
    else if (letter)
    {
        /* Main memory can hide the band without preventing Sub access. */
        ret = read_frequency(rig, C_SEND_SEL_FREQ, MAIN_OTHER,
                             &target->main_before);

        if (ret != RIG_OK && ret != -RIG_ERJCTED) { return ret; }
    }

    target->target_receiver = receiver;
    __atomic_add_fetch(&priv->selecting_vfo, 1, __ATOMIC_ACQ_REL);

    if (receiver != active)
    {
        /* A lost acknowledgement can still mean the selection changed. */
        target->saved_vfo = active;
        ret = select_register(rig, receiver);

        if (ret != RIG_OK) { return ret; }
    }

    if (letter)
    {
        ret = check_target_routing(rig, target);

        if (ret != RIG_OK) { return ret; }

        if (previous != letter) { target->saved_letter = previous; }

        /* Selecting a letter can change the observed mode as well as the
         * frequency. Invalidate contextual observations even on a read. */
        rig_set_current_vfo_state(rig, routing.current_vfo);
        ret = select_register(rig, letter);
        band->letter = ret == RIG_OK ? letter : RIG_VFO_NONE;

        /* With no history the first letter selection can move RX without
         * leaving us a way to put it back. */
        if (!previous && ret != -RIG_ERJCTED)
        {
            band->rx_uncertain = true;
        }
    }

    return ret;
}

static bool same_band(freq_t a, freq_t b)
{
    /* Use the full receiver bands. Regional limits can split a band. */
    const freq_range_t *band = rig_get_range(ic9700_caps.rx_range_list1, a,
        RIG_MODE_ALL);
    return band && b >= band->startf && b <= band->endf;
}

static void forget_band_assignment(RIG *rig)
{
    struct icom_priv_data *priv = STATE(rig)->priv;
    priv->selection[0].rx_uncertain = priv->selection[1].rx_uncertain = true;
    ic9700_forget_selection(rig);
}

static int finish_target(RIG *rig, const struct rig_vfo_scope *target,
                         int result)
{
    struct icom_priv_data *priv = STATE(rig)->priv;
    int restore = RIG_OK;
    bool restoring_letter = target->saved_letter != RIG_VFO_NONE;
    struct ic9700_selection *band =
            &priv->selection[target->target_receiver == RIG_VFO_SUB];

    if (!target->target_receiver) { return result; }

    /* A keyer command can start transmission before the ACK arrives. */
    if (target->saved_vfo || target->saved_letter)
    {
        restore = require_receive(rig);

        if (restore != RIG_OK)
        {
            ic9700_forget_selection(rig);
            goto done;
        }
    }

    /* A panel change can mislabel a successful read and redirect the
     * restore itself. Never restore a letter on an unverified receiver. */
    if (result == RIG_OK || target->saved_letter)
    {
        restore = check_target_routing(rig, target);

        if (restore != RIG_OK) { ic9700_forget_selection(rig); }
    }

    if (restore == RIG_OK && target->saved_letter)
    {
        restore = select_register(rig, target->saved_letter);

        /* The ACK does not identify which receiver accepted the letter. */
        if (restore == RIG_OK) { restore = check_target_routing(rig, target); }

        if (restore != RIG_OK) { ic9700_forget_selection(rig); }

        if (restore == RIG_OK) { restoring_letter = false; }

        band->letter = restore == RIG_OK ? target->saved_letter : RIG_VFO_NONE;
    }

    if (target->saved_vfo)
    {
        int status = select_register(rig, target->saved_vfo);

        if (restore == RIG_OK) { restore = status; }
    }

done:

    /* 07 D2 stays unchanged across an exchange. A temporary letter
     * can travel with the band even if every selection was ACKed. */
    if (target->main_before)
    {
        freq_t after;
        int status = read_frequency(rig, C_SEND_SEL_FREQ, MAIN_OTHER, &after);

        if (status != RIG_OK || !same_band(target->main_before, after))
        {
            forget_band_assignment(rig);

            if (restore == RIG_OK)
            {
                restore = status == RIG_OK ? -RIG_EPROTO : status;
            }
        }
    }

    /* 07 D2 cannot tell a later split write which letter was left on RX. */
    if (restoring_letter) { band->rx_uncertain = true; }

    if (restore != RIG_OK)
    {
        rig_debug(target->message_accepted ? RIG_DEBUG_WARN : RIG_DEBUG_ERR,
                  "%s: transfer status %d, restore failed %d\n",
                  __func__, result, restore);

        if (target->message_accepted) { ic9700_forget_selection(rig); }
        else { ic9700_invalidate_routing(rig); }
    }

    __atomic_sub_fetch(&priv->selecting_vfo, 1, __ATOMIC_ACQ_REL);

    /* A cleanup failure must not invite resubmission of an accepted message. */
    if (target->message_accepted) { return result; }

    return result == RIG_OK ? restore : result;
}

static int prepare_setting(RIG *rig, vfo_t vfo, struct rig_vfo_scope *scope)
{
    int ret = prepare_target(rig, vfo, NULL, scope);

    if (ret == RIG_OK) { ret = check_target_routing(rig, scope); }

    return ret == RIG_OK ? ret : finish_target(rig, scope, ret);
}

void ic9700_init_vfos(RIG *rig)
{
    rig_set_independent_main_sub_vfos(rig);
    rig_set_passive_status_hook(rig, read_poll_routing);
    rig_set_vfo_hooks(rig, prepare_setting, finish_target, RIG_FUNC_SATMODE);
}

/* A NAK alone cannot distinguish satellite mode from a memory restriction. */
static int prepare_satellite_main(RIG *rig, struct rig_vfo_scope *target)
{
    int satmode;
    int ret = icom_get_func(rig, RIG_VFO_CURR, RIG_FUNC_SATMODE, &satmode);

    if (ret != RIG_OK) { return ret; }

    if (!satmode) { return -RIG_ERJCTED; }

    return prepare_target(rig, RIG_VFO_MAIN, NULL, target);
}

static int prepare_transfer(RIG *rig, vfo_t vfo, bool writing,
                            struct ic9700_transfer *transfer)
{
    struct rig_vfo_scope *scope = &transfer->scope;
    bool allow_passive = !writing || vfo == RIG_VFO_OTHER;
    transfer->reg = ACTIVE_REGISTER;
    int ret = prepare_target(rig, vfo, allow_passive ? &transfer->reg : NULL,
                             scope);

    transfer->letter = scope->satmode ? RIG_VFO_NONE : letter_of(vfo);

    if (ret != RIG_OK || !writing || scope->target_receiver != RIG_VFO_MAIN)
    {
        return ret;
    }

    /* 25/26 00 stay on Main across receiver changes. Satellite mode
     * rejects both commands and requires the active receiver instead. */
    int satmode = rig_get_cache_satmode(rig);

    if (vfo == RIG_VFO_MAIN)
    {
        ret = icom_get_func(rig, RIG_VFO_CURR, RIG_FUNC_SATMODE, &satmode);
    }

    if (!satmode) { transfer->reg = MAIN_SELECTED; }

    return ret;
}

static int discard_letter(RIG *rig, struct ic9700_transfer *transfer, int error)
{
    struct icom_priv_data *priv = STATE(rig)->priv;

    /* A band exchange can move the saved letter to the other receiver. */
    bool sub = transfer->scope.target_receiver == RIG_VFO_SUB;
    priv->selection[sub].rx_uncertain = true;

    transfer->scope.saved_letter = RIG_VFO_NONE;
    ic9700_forget_selection(rig);
    return error;
}

/* Two observations after a single selection can agree on the wrong VFO. */
static int reselect_letter(RIG *rig, struct ic9700_transfer *transfer)
{
    struct rig_vfo_scope *scope = &transfer->scope;
    int ret = check_target_routing(rig, scope);

    if (ret == RIG_OK && scope->target_receiver == RIG_VFO_MAIN)
    {
        ret = read_frequency(rig, C_SEND_SEL_FREQ, MAIN_OTHER,
                             &transfer->alternate_freq);
    }

    if (ret == RIG_OK)
    {
        ret = require_receive(rig);

        /* An operator keying the already selected letter did not move RX. */
        if (ret == -RIG_ENAVAIL && !scope->saved_letter) { return ret; }
    }

    if (ret == RIG_OK) { ret = check_target_routing(rig, scope); }

    if (ret == RIG_OK) { ret = select_register(rig, transfer->letter); }

    if (ret == RIG_OK) { ret = check_target_routing(rig, scope); }

    return ret == RIG_OK ? ret : discard_letter(rig, transfer, ret);
}

/* A conflicting sample invalidates both letters' values. Only a change
 * of band prevents the usual guarded restoration of the RX letter. */
static int reject_sample(RIG *rig, struct ic9700_transfer *transfer,
                         freq_t before, freq_t after)
{
    if (!same_band(before, after))
    {
        transfer->scope.saved_letter = RIG_VFO_NONE;
        forget_band_assignment(rig);
        return -RIG_EPROTO;
    }

    rig_invalidate_cache(rig);

    if (!transfer->scope.saved_letter)
    {
        transfer->scope.saved_letter = transfer->letter;
    }

    return -RIG_EPROTO;
}

/* If the dial moved, the other Main frequency stays distinct and fixed.
 * A/B switches can instead put that frequency in either sample. */
static bool main_dial_moved(RIG *rig, const struct ic9700_transfer *transfer,
                            freq_t first, freq_t second)
{
    freq_t other;

    return transfer->scope.target_receiver == RIG_VFO_MAIN
           && first != transfer->alternate_freq
           && second != transfer->alternate_freq
           && same_band(first, second)
           && read_frequency(rig, C_SEND_SEL_FREQ, MAIN_OTHER, &other) == RIG_OK
           && other == transfer->alternate_freq;
}

int ic9700_get_freq(RIG *rig, vfo_t vfo, freq_t *freq)
{
    struct ic9700_transfer transfer;
    freq_t first;
    int ret;

    if (vfo == RIG_VFO_TX)
    {
        return read_frequency(rig, C_CTL_PTT, S_RD_TX_FREQ, freq);
    }

    ret = prepare_transfer(rig, vfo, false, &transfer);

    if (ret == RIG_OK)
    {
        ret = read_frequency(rig,
                             transfer.reg == ACTIVE_REGISTER ? C_RD_FREQ : C_SEND_SEL_FREQ,
                             transfer.reg, &first);

        if (ret == -RIG_ERJCTED && transfer.reg == MAIN_SELECTED)
        {
            ret = prepare_satellite_main(rig, &transfer.scope);

            if (ret == RIG_OK) { ret = read_frequency(rig, C_RD_FREQ, -1, &first); }
        }

        if (ret == RIG_OK && transfer.letter)
        {
            freq_t verify;
            ret = reselect_letter(rig, &transfer);

            if (ret == RIG_OK) { ret = read_frequency(rig, C_RD_FREQ, -1, &verify); }

            if (ret == RIG_OK && verify != first)
            {
                if (main_dial_moved(rig, &transfer, first, verify))
                {
                    first = verify;
                }
                else { ret = reject_sample(rig, &transfer, first, verify); }
            }
        }
    }

    ret = finish_target(rig, &transfer.scope, ret);

    if (ret == RIG_OK) { *freq = first; }

    return ret;
}

/* 25 01 and 26 01 change register contents without selecting a letter.
 * Keep the last explicit selection for recovery, never for targeting. */
static void invalidate_other_contents(RIG *rig)
{
    struct rig_cache_routing_snapshot routing;
    rig_get_cache_routing_snapshot(rig, &routing);
    rig_invalidate_cache_vfo(rig);

    if (routing.split && !routing.satmode)
    {
        rig_set_split_routing_state(rig, RIG_SPLIT_ON, RIG_VFO_MAIN, RIG_VFO_OTHER);
    }
}

static int write_frequency(RIG *rig, enum ic9700_register reg, freq_t freq)
{
    unsigned char data[5];
    to_bcd(data, freq, 10);

    if (reg != ACTIVE_REGISTER)
    {
        if (reg == MAIN_OTHER) { invalidate_other_contents(rig); }

        return send_command(rig, C_SEND_SEL_FREQ, reg, data, sizeof(data));
    }

    return send_command(rig, C_SET_FREQ, -1, data, sizeof(data));
}

/* A frequency change between mode, DATA and DSP commands is evidence
 * of a moved dial or register, even if the receiver still matches. */
static int check_write_target(RIG *rig, struct ic9700_transfer *transfer)
{
    int ret = check_target_routing(rig, &transfer->scope);

    if (ret == RIG_OK && transfer->letter)
    {
        freq_t current;
        ret = read_frequency(rig, C_RD_FREQ, -1, &current);

        if (ret == RIG_OK && current != transfer->initial_freq)
        {
            if (!main_dial_moved(rig, transfer, transfer->initial_freq, current))
            {
                return reject_sample(rig, transfer, transfer->initial_freq, current);
            }

            rig_set_cache_freq(rig, RIG_VFO_MAIN, 0);
        }
    }

    return ret;
}

static int write_named_frequency(RIG *rig, struct ic9700_transfer *transfer,
                                 freq_t freq)
{
    freq_t actual, other = 0, alternate;
    bool main = transfer->reg == MAIN_SELECTED;
    int ret = read_frequency(rig, C_RD_FREQ, -1, &transfer->initial_freq);

    if (ret == RIG_OK && main)
    {
        ret = read_frequency(rig, C_SEND_SEL_FREQ, MAIN_OTHER, &other);
    }

    if (ret != RIG_OK) { return ret; }

    ret = reselect_letter(rig, transfer);

    if (ret != RIG_OK) { return ret; }

    /* CI-V encodes whole Hz. A redundant write could change the other
     * letter and still pass a readback of the requested one. */
    freq = trunc(freq);

    if (transfer->initial_freq != freq)
    {
        ret = check_write_target(rig, transfer);

        if (ret != RIG_OK) { return ret; }

        rig_set_cache_freq(rig, transfer->scope.target_receiver, 0);
        ret = write_frequency(rig, transfer->reg, freq);

        if (ret != RIG_OK) { return ret; }

        ret = reselect_letter(rig, transfer);

        if (ret != RIG_OK) { return ret; }
    }

    ret = read_frequency(rig, C_RD_FREQ, -1, &actual);

    if (ret == RIG_OK && actual != freq)
    {
        return reject_sample(rig, transfer, transfer->initial_freq, actual);
    }

    if (ret == RIG_OK && main)
    {
        ret = read_frequency(rig, C_SEND_SEL_FREQ, MAIN_OTHER, &alternate);

        if (ret == RIG_OK && other != alternate)
        {
            return reject_sample(rig, transfer, other, alternate);
        }
    }

    return ret == RIG_OK ? ret : discard_letter(rig, transfer, ret);
}

int ic9700_set_freq(RIG *rig, vfo_t vfo, freq_t freq)
{
    struct ic9700_transfer transfer;
    int ret = prepare_transfer(rig, vfo, true, &transfer);

    if (ret == RIG_OK) { ret = check_target_routing(rig, &transfer.scope); }

    if (ret == RIG_OK && transfer.letter)
    {
        ret = write_named_frequency(rig, &transfer, freq);
    }
    else if (ret == RIG_OK)
    {
        ret = write_frequency(rig, transfer.reg, freq);

        if (ret == -RIG_ERJCTED && vfo == RIG_VFO_CURR)
        {
            freq_t current;
            int satmode;
            struct rig_cache_routing_snapshot routing;
            rig_get_cache_routing_snapshot(rig, &routing);

            if (!routing.ptt && !routing.satmode && routing.current_vfo != RIG_VFO_MEM
                    && rig_get_range(STATE(rig)->rx_range_list, freq, RIG_MODE_ALL)
                    && read_frequency(rig, C_RD_FREQ, -1, &current) == RIG_OK
                    && current != RIG_FREQ_NONE
                    && (int)(current / 1e8) != (int)(freq / 1e8)
                    && icom_get_func(rig, RIG_VFO_CURR, RIG_FUNC_SATMODE,
                                     &satmode) == RIG_OK && !satmode)
            {
                ret = icom_vfo_op(rig, RIG_VFO_CURR, RIG_OP_XCHG);

                if (ret == RIG_OK)
                {
                    ret = write_frequency(rig, ACTIVE_REGISTER, freq);

                    if (ret != RIG_OK)
                    {
                        int restore = icom_vfo_op(rig, RIG_VFO_CURR, RIG_OP_XCHG);

                        if (restore != RIG_OK)
                        {
                            rig_debug(RIG_DEBUG_ERR, "%s: band restore failed %d\n",
                                      __func__, restore);
                        }
                    }
                }
            }
        }
    }

    return finish_target(rig, &transfer.scope, ret);
}

static int read_mode(RIG *rig, enum ic9700_register reg, rmode_t *mode,
                     pbwidth_t *width,
                     unsigned char *filter)
{
    unsigned char reply[MAXFRAMELEN];
    int len = sizeof(reply);
    int cmd = reg == ACTIVE_REGISTER ? C_RD_MODE : C_SEND_SEL_MODE;
    int ret = icom_transaction(rig, cmd, reg, NULL, 0, reply, &len);
    int data = 0;

    if (ret != RIG_OK) { return ret; }

    if (len != (reg == ACTIVE_REGISTER ? 3 : 5) || reply[0] != cmd
            || (reg != ACTIVE_REGISTER && reply[1] != reg))
    {
        return -RIG_EPROTO;
    }

    *filter = reply[len - 1];

    if (*filter < 1 || *filter > 3) { return -RIG_EPROTO; }

    *width = *filter;
    icom2rig_mode(rig, reply[reg == ACTIVE_REGISTER ? 1 : 2], *filter, mode, width);

    if (*mode == RIG_MODE_NONE) { return -RIG_EPROTO; }

    if (*mode == RIG_MODE_DSTAR || *mode == RIG_MODE_DD)
    {
        *width = RIG_PASSBAND_NORMAL;
    }
    else if (*mode != RIG_MODE_FM && *mode != RIG_MODE_WFM)
    {
        /* The preset in 26 does not identify a programmable DSP width. */
        *width = reg == ACTIVE_REGISTER ? icom_get_dsp_flt(rig, *mode) : 0;

        if (*width <= 0) { *width = RIG_PASSBAND_NORMAL; }
    }

    if (!(*mode & (RIG_MODE_USB | RIG_MODE_LSB | RIG_MODE_AM | RIG_MODE_FM)))
    {
        return RIG_OK;
    }

    if (reg != ACTIVE_REGISTER) { data = reply[3]; }
    else
    {
        len = sizeof(reply);
        ret = icom_transaction(rig, C_CTL_MEM, S_MEM_DATA_MODE, NULL, 0,
                               reply, &len);

        if (ret != RIG_OK) { return ret; }

        if ((len != 3 && len != 4) || reply[0] != C_CTL_MEM
                || reply[1] != S_MEM_DATA_MODE) { return -RIG_EPROTO; }

        data = reply[2];
    }

    if (data > 1) { return -RIG_EPROTO; }

    if (data)
    {
        switch (*mode)
        {
        case RIG_MODE_USB: *mode = RIG_MODE_PKTUSB; break;

        case RIG_MODE_LSB: *mode = RIG_MODE_PKTLSB; break;

        case RIG_MODE_AM: *mode = RIG_MODE_PKTAM; break;

        case RIG_MODE_FM: *mode = RIG_MODE_PKTFM; break;
        }
    }

    return RIG_OK;
}

static int read_poll_routing(RIG *rig, struct rig_passive_status *status,
                             bool include_other)
{
    vfo_t active, tx = RIG_VFO_NONE;
    split_t split;
    unsigned char filter;
    int ret = ic9700_read_split(rig, &active, &split, &tx, NULL);

    if (tx == RIG_VFO_SUB)
    {
        status->satmode = 1;
        status->split = RIG_SPLIT_ON;
    }

    if (ret != RIG_OK) { return ret; }

    status->active = active;
    status->split = split;

    if (!include_other) { return RIG_OK; }

    if (status->satmode)
    {
        status->rx = active == RIG_VFO_MAIN ? RIG_VFO_CURR : RIG_VFO_OTHER;
        status->tx = active == RIG_VFO_SUB ? RIG_VFO_CURR : RIG_VFO_OTHER;
        return RIG_OK;
    }

    /* With Sub active, 25/26 still report Main and cannot describe Sub's
     * alternate register. Neither row identifies the Main split pair. */
    if (active != RIG_VFO_MAIN) { return RIG_OK; }

    status->rx = RIG_VFO_CURR;
    status->tx = split ? RIG_VFO_OTHER : RIG_VFO_CURR;
    ret = read_frequency(rig, C_SEND_SEL_FREQ, 1, &status->other_freq);

    int mode_ret = read_mode(rig, MAIN_OTHER, &status->other_mode,
                             &status->other_width,
                             &filter);

    if (mode_ret != RIG_OK)
    {
        status->other_mode = RIG_MODE_NONE;
        status->other_width = 0;
    }

    /* In memory mode there is no alternate VFO to observe. */
    if (ret == -RIG_ERJCTED && mode_ret == -RIG_ERJCTED) { return RIG_OK; }

    return ret == RIG_OK ? mode_ret : ret;
}

struct mode_sample
{
    rmode_t mode;
    pbwidth_t width;
    unsigned char filter;
};

static int sample_mode(RIG *rig, enum ic9700_register reg,
                       struct mode_sample *sample)
{
    return read_mode(rig, reg, &sample->mode, &sample->width, &sample->filter);
}

static bool same_mode(const struct mode_sample *a, const struct mode_sample *b)
{
    return a->mode == b->mode && a->width == b->width && a->filter == b->filter;
}

static int reject_mode_sample(RIG *rig, struct ic9700_transfer *transfer)
{
    freq_t current;
    int ret = read_frequency(rig, C_RD_FREQ, -1, &current);

    if (ret != RIG_OK) { return discard_letter(rig, transfer, ret); }

    return reject_sample(rig, transfer, transfer->initial_freq, current);
}

int ic9700_get_mode(RIG *rig, vfo_t vfo, rmode_t *mode, pbwidth_t *width)
{
    struct ic9700_transfer transfer;
    struct mode_sample first, second;
    int ret = prepare_transfer(rig, vfo, false, &transfer);

    if (ret == RIG_OK && transfer.letter)
    {
        ret = read_frequency(rig, C_RD_FREQ, -1, &transfer.initial_freq);
    }

    if (ret == RIG_OK)
    {
        ret = sample_mode(rig, transfer.reg, &first);

        if (ret == -RIG_ERJCTED && transfer.reg == MAIN_SELECTED)
        {
            ret = prepare_satellite_main(rig, &transfer.scope);

            if (ret == RIG_OK) { ret = sample_mode(rig, ACTIVE_REGISTER, &first); }
        }
    }

    if (ret == RIG_OK && transfer.letter)
    {
        ret = reselect_letter(rig, &transfer);

        if (ret == RIG_OK) { ret = sample_mode(rig, ACTIVE_REGISTER, &second); }

        if (ret == RIG_OK && !same_mode(&first, &second))
        {
            ret = reject_mode_sample(rig, &transfer);
        }
    }

    ret = finish_target(rig, &transfer.scope, ret);

    if (ret == RIG_OK)
    {
        *mode = first.mode;
        *width = first.width;
    }

    return ret;
}

static int encode_mode(RIG *rig, enum ic9700_register reg, rmode_t *requested,
                       pbwidth_t width, unsigned char buf[3],
                       const struct mode_sample *sample)
{
    const struct icom_priv_data *priv = STATE(rig)->priv;
    unsigned char *filter = &buf[2];
    signed char ignored;
    int ret;
    rmode_t current, mode = *requested;
    pbwidth_t current_width;

    /* Stay on the selected target for all filter and data operations. A
     * frontend get_mode here could hit a different cached current VFO. */
    if (sample)
    {
        current = sample->mode;
        *filter = sample->filter;
    }
    else
    {
        ret = read_mode(rig, reg, &current, &current_width, filter);

        if (ret != RIG_OK) { return ret; }
    }

    if (mode == RIG_MODE_NONE) { *requested = mode = current; }

    if (reg != MAIN_OTHER && mode == current && width == RIG_PASSBAND_NOCHANGE)
    {
        *filter = 0;
        return RIG_OK;
    }

    if (width < RIG_PASSBAND_NOCHANGE) { return -RIG_EINVAL; }

    /* 1A 03 encodes AM widths as 00 through 49 in 200 Hz steps. */
    if (width > 3 && (mode == RIG_MODE_AM || mode == RIG_MODE_PKTAM)
            && (width < 200 || width > 10000)) { return -RIG_ENAVAIL; }

    if (width > 3 && ((mode == RIG_MODE_FM || mode == RIG_MODE_PKTFM)
                      ? width != 15000 && width != 10000 && width != 7000
                      : reg == MAIN_OTHER || mode == RIG_MODE_DSTAR || mode == RIG_MODE_DD))
    {
        return -RIG_ENAVAIL;
    }

    if (!(mode & (IC9700_ALL_RX_MODES | RIG_MODE_PKTUSB | RIG_MODE_PKTLSB
                  | RIG_MODE_PKTAM | RIG_MODE_PKTFM))) { return -RIG_EINVAL; }

    ret = rig2icom_mode(rig, RIG_VFO_CURR, mode, RIG_PASSBAND_NORMAL,
                        &buf[0], &ignored);

    if (ret != RIG_OK) { return ret; }

    buf[1] = !!(mode & (RIG_MODE_PKTUSB | RIG_MODE_PKTLSB
                        | RIG_MODE_PKTAM | RIG_MODE_PKTFM));

    if (width != RIG_PASSBAND_NOCHANGE)
    {
        if (width >= 1 && width <= 3) { *filter = width; }
        else if (priv->filter_usb && (mode & (RIG_MODE_USB | RIG_MODE_LSB)))
        {
            *filter = priv->filter_usb;
        }
        else if (priv->filter_usbd && (mode & (RIG_MODE_PKTUSB | RIG_MODE_PKTLSB)))
        {
            *filter = priv->filter_usbd;
        }
        else if (priv->filter_cw && (mode & (RIG_MODE_CW | RIG_MODE_CWR)))
        {
            *filter = priv->filter_cw;
        }
        else if (mode & (RIG_MODE_FM | RIG_MODE_PKTFM))
        {
            *filter = width == RIG_PASSBAND_NORMAL
                      || width > 10000 ? 1 : width > 7000 ? 2 : 3;
        }
    }

    return *filter >= 1 && *filter <= 3 ? RIG_OK : -RIG_EINVAL;
}

static int write_other_mode(RIG *rig, const unsigned char buf[3])
{
    invalidate_other_contents(rig);
    return send_command(rig, C_SEND_SEL_MODE, 1, buf, 3);
}

static int write_mode(RIG *rig, struct ic9700_transfer *transfer,
                      rmode_t mode, pbwidth_t width, unsigned char buf[3])
{
    enum ic9700_register reg = transfer->reg;
    unsigned char *filter = &buf[2];
    int ret;

    if (!*filter) { return RIG_OK; }

    if (reg == MAIN_OTHER) { return write_other_mode(rig, buf); }

    ret = check_write_target(rig, transfer);

    if (ret != RIG_OK) { return ret; }

    ret = reg == MAIN_SELECTED ? send_command(rig, C_SEND_SEL_MODE, 0, buf, 3)
          : send_command(rig, C_SET_MODE, buf[0], filter, 1);

    if (ret != RIG_OK) { return ret; }

    if (reg == ACTIVE_REGISTER && (buf[0] == S_USB || buf[0] == S_LSB
                                   || buf[0] == S_AM || buf[0] == S_FM))
    {
        ret = check_write_target(rig, transfer);

        if (ret != RIG_OK) { return ret; }

        unsigned char data[] = { buf[1], buf[1] ? *filter : 0 };
        ret = send_command(rig, C_CTL_MEM, S_MEM_DATA_MODE, data, 2);

        if (ret != RIG_OK) { return ret; }
    }

    if (width <= 3 || mode == RIG_MODE_FM || mode == RIG_MODE_PKTFM)
    {
        return RIG_OK;
    }

    ret = check_write_target(rig, transfer);

    if (ret != RIG_OK) { return ret; }

    return icom_set_dsp_flt(rig, RIG_VFO_CURR,
                            mode == RIG_MODE_PKTAM ? RIG_MODE_AM : mode, width);
}

static bool mode_matches(const struct mode_sample *sample, rmode_t mode,
                         pbwidth_t width, unsigned char filter)
{
    if (sample->mode != mode || sample->filter != filter) { return false; }

    if (width <= 3 || mode == RIG_MODE_FM || mode == RIG_MODE_PKTFM)
    {
        return true;
    }

    pbwidth_t expected = icom_quantize_dsp_width(mode, width);
    return !expected || sample->width == expected;
}

static int write_named_mode(RIG *rig, struct ic9700_transfer *transfer,
                            rmode_t mode, pbwidth_t width)
{
    struct mode_sample initial, actual, other, alternate;
    bool main = transfer->reg == MAIN_SELECTED;
    unsigned char buf[3];
    int ret = read_frequency(rig, C_RD_FREQ, -1, &transfer->initial_freq);

    if (ret == RIG_OK) { ret = sample_mode(rig, ACTIVE_REGISTER, &initial); }

    if (ret == RIG_OK)
    {
        ret = encode_mode(rig, transfer->reg, &mode, width, buf, &initial);
    }

    if (ret == RIG_OK && main) { ret = sample_mode(rig, MAIN_OTHER, &other); }

    if (ret != RIG_OK) { return ret; }

    ret = reselect_letter(rig, transfer);

    if (ret != RIG_OK) { return ret; }

    if (buf[2] && !mode_matches(&initial, mode, width, buf[2]))
    {
        rig_invalidate_cache_mode(rig, transfer->scope.target_receiver);
        ret = write_mode(rig, transfer, mode, width, buf);

        if (ret != RIG_OK) { return ret; }

        ret = reselect_letter(rig, transfer);

        if (ret != RIG_OK) { return ret; }
    }

    ret = sample_mode(rig, ACTIVE_REGISTER, &actual);

    if (ret != RIG_OK) { return discard_letter(rig, transfer, ret); }

    if (!mode_matches(&actual, mode, width, buf[2] ? buf[2] : initial.filter))
    {
        return reject_mode_sample(rig, transfer);
    }

    ret = check_write_target(rig, transfer);

    if (ret != RIG_OK || !main) { return ret; }

    ret = sample_mode(rig, MAIN_OTHER, &alternate);

    if (ret != RIG_OK) { return discard_letter(rig, transfer, ret); }

    if (!same_mode(&other, &alternate)) { return reject_mode_sample(rig, transfer); }

    return RIG_OK;
}

int ic9700_set_mode(RIG *rig, vfo_t vfo, rmode_t mode, pbwidth_t width)
{
    struct ic9700_transfer transfer;
    int ret = prepare_transfer(rig, vfo, true, &transfer);

    if (ret == RIG_OK && transfer.letter)
    {
        ret = write_named_mode(rig, &transfer, mode, width);
    }
    else if (ret == RIG_OK)
    {
        unsigned char buf[3];
        ret = encode_mode(rig, transfer.reg, &mode, width, buf, NULL);

        if (ret == RIG_OK)
        {
            ret = write_mode(rig, &transfer, mode, width, buf);
        }
    }

    return finish_target(rig, &transfer.scope, ret);
}

/* Ordinary split uses the unselected Main register, even when the knobs
 * control Sub. Satellite mode instead uses the selected Sub register. */
static int ic9700_set_split_freq(RIG *rig, vfo_t vfo, freq_t freq)
{
    return ic9700_set_split_freq_mode(rig, vfo, freq, RIG_MODE_NONE,
                                      RIG_PASSBAND_NOCHANGE);
}

static int ic9700_set_split_mode(RIG *rig, vfo_t vfo, rmode_t mode,
                                 pbwidth_t width)
{
    return ic9700_set_split_freq_mode(rig, vfo, RIG_FREQ_NONE, mode, width);
}

static int ic9700_get_split_freq(RIG *rig, vfo_t vfo, freq_t *freq)
{
    struct rig_cache_routing_snapshot routing;
    rig_get_cache_routing_snapshot(rig, &routing);

    if (routing.ptt) { return ic9700_get_freq(rig, RIG_VFO_TX, freq); }

    if (routing.satmode) { return ic9700_get_freq(rig, RIG_VFO_SUB, freq); }

    return read_frequency(rig, C_SEND_SEL_FREQ, 1, freq);
}

static int ic9700_get_split_mode(RIG *rig, vfo_t vfo, rmode_t *mode,
                                 pbwidth_t *width)
{
    unsigned char filter;
    struct rig_cache_routing_snapshot routing;
    rig_get_cache_routing_snapshot(rig, &routing);

    if (routing.ptt) { return -RIG_ENAVAIL; }

    if (routing.satmode) { return ic9700_get_mode(rig, RIG_VFO_SUB, mode, width); }

    return read_mode(rig, MAIN_OTHER, mode, width, &filter);
}

static int ic9700_set_split_vfo(RIG *rig, vfo_t rx, split_t split, vfo_t tx)
{
    struct rig_cache_routing_snapshot routing;
    struct rig_vfo_scope target = { 0 };
    int satmode, ret;
    int satellite = split == RIG_SPLIT_ON && tx == RIG_VFO_SUB;
    check_session(rig);
    rig_get_cache_routing_snapshot(rig, &routing);

    if (routing.ptt) { return -RIG_ENAVAIL; }

    if (split != RIG_SPLIT_ON && split != RIG_SPLIT_OFF) { return -RIG_EINVAL; }

    if (satellite)
    {
        if (rx != RIG_VFO_CURR && rx != RIG_VFO_MAIN) { return -RIG_EINVAL; }
    }
    else if (split == RIG_SPLIT_ON)
    {
        if ((rx | tx) & (RIG_VFO_A | RIG_VFO_B))
        {
            vfo_t active;
            ret = icom_get_vfo(rig, &active);

            if (ret != RIG_OK) { return ret; }

            if (active != RIG_VFO_MAIN) { return -RIG_ENAVAIL; }
        }

        if (tx == RIG_VFO_A) { tx = RIG_VFO_MAIN_A; }

        if (tx == RIG_VFO_B) { tx = RIG_VFO_MAIN_B; }

        if (tx != RIG_VFO_MAIN_A && tx != RIG_VFO_MAIN_B) { return -RIG_EINVAL; }

        vfo_t opposite = tx == RIG_VFO_MAIN_A ? RIG_VFO_MAIN_B : RIG_VFO_MAIN_A;

        if (rx != RIG_VFO_CURR && rx != RIG_VFO_MAIN && rx != opposite
                && rx != letter_of(opposite)) { return -RIG_EINVAL; }

        rx = opposite;
    }

    ret = icom_get_func(rig, RIG_VFO_CURR, RIG_FUNC_SATMODE, &satmode);

    if (ret != RIG_OK) { return ret; }

    ret = require_receive(rig);

    if (ret != RIG_OK) { return ret; }

    if (satellite != satmode)
    {
        ret = icom_set_func(rig, RIG_VFO_CURR, RIG_FUNC_SATMODE, satellite);

        if (ret != RIG_OK) { return ret; }
    }

    if (satellite)
    {
        rig_set_split_routing_state(rig, split, RIG_VFO_MAIN, RIG_VFO_SUB);
        return RIG_OK;
    }

    if (split == RIG_SPLIT_ON)
    {
        freq_t unused;
        ret = read_frequency(rig, C_SEND_SEL_FREQ, 1, &unused);

        if (ret != RIG_OK) { return ret; }

        /* 0F enables split but cannot select which letter receives. */
        ret = ic9700_select_vfo(rig, rx);

        if (ret != RIG_OK) { return ret; }

        rig_observe_current_vfo(rig, rx);
    }
    else
    {
        /* Sub acknowledges 0F 00 but leaves Main split enabled. */
        rx = tx = RIG_VFO_MAIN;
        ret = prepare_setting(rig, rx, &target);

        if (ret != RIG_OK) { return ret; }
    }

    ret = send_command(rig, C_CTL_SPLT, split == RIG_SPLIT_ON ? S_SPLT_ON
                       : S_SPLT_OFF, NULL, 0);

    if (ret == RIG_OK) { rig_set_split_routing_state(rig, split, rx, tx); }
    else if (ret != -RIG_ERJCTED) { ic9700_invalidate_routing(rig); }

    return finish_target(rig, &target, ret);
}

int ic9700_read_split(RIG *rig, vfo_t *active, split_t *split, vfo_t *tx,
                      freq_t *write_target)
{
    bool writing = write_target != NULL;
    int satmode, ret;
    check_session(rig);
    ret = icom_get_func(rig, RIG_VFO_CURR, RIG_FUNC_SATMODE, &satmode);

    if (ret != RIG_OK) { return ret; }

    if (satmode)
    {
        *split = RIG_SPLIT_ON;
        *tx = RIG_VFO_SUB;
    }

    ret = icom_get_vfo(rig, active);

    if (ret != RIG_OK) { return ret; }

    struct icom_priv_data *priv = STATE(rig)->priv;

    if (priv->memory_receiver && *active != priv->memory_receiver)
    {
        priv->memory_receiver = RIG_VFO_NONE;
        rig_set_current_vfo_state(rig, *active);
    }

    if (!satmode)
    {
        /* A band exchange can leave focus unchanged while moving the
         * split flag. Observe Main before interpreting 0F for a write. */
        if (writing)
        {
            ret = read_frequency(rig, C_SEND_SEL_FREQ, MAIN_OTHER, write_target);

            if (ret != RIG_OK) { return ret; }
        }

        if (*active == RIG_VFO_MAIN)
        {
            ret = icom_read_split(rig, split, writing);

            if (ret != RIG_OK) { return ret; }
        }
        else
        {
            /* 0F on Sub reports Sub's split flag, even with Main split on.
             * Keep only a previously established Main split role. */
            struct rig_cache_routing_snapshot routing;
            rig_get_cache_routing_snapshot(rig, &routing);
            *split = routing.split && routing.tx_vfo != RIG_VFO_SUB
                     ? RIG_SPLIT_ON : RIG_SPLIT_OFF;

            /* Sub cannot confirm that the operator left Main split on.
             * Verify it on Main before allowing a relative write. */
            if (writing && *split)
            {
                struct rig_vfo_scope target;
                ret = prepare_setting(rig, RIG_VFO_MAIN, &target);

                if (ret != RIG_OK) { return ret; }

                ret = icom_read_split(rig, split, writing);
                ret = finish_target(rig, &target, ret);

                if (ret != RIG_OK) { return ret; }
            }
        }

        *tx = *split ? RIG_VFO_OTHER : RIG_VFO_MAIN;
    }

    rig_set_split_routing_state(rig, *split, RIG_VFO_MAIN, *tx);
    return RIG_OK;
}

static int write_satellite_split(RIG *rig, freq_t freq, rmode_t mode,
                                 pbwidth_t width)
{
    struct ic9700_transfer transfer = { .reg = ACTIVE_REGISTER };
    struct mode_sample initial, actual;
    unsigned char buf[3];
    bool set_mode = mode != RIG_MODE_NONE || width != RIG_PASSBAND_NOCHANGE;
    int ret = prepare_target(rig, RIG_VFO_SUB, NULL, &transfer.scope);

    /* Ordinary Sub accepts the same active-receiver commands. Check
     * satellite mode as well as focus before each mutation. */
    transfer.scope.check_satmode = true;
    transfer.scope.satmode = true;

    if (ret == RIG_OK && set_mode)
    {
        ret = sample_mode(rig, ACTIVE_REGISTER, &initial);

        if (ret == RIG_OK)
        {
            ret = encode_mode(rig, ACTIVE_REGISTER, &mode, width, buf, &initial);
        }
    }

    if (ret == RIG_OK && freq != RIG_FREQ_NONE)
    {
        ret = check_target_routing(rig, &transfer.scope);

        if (ret == RIG_OK)
        {
            rig_set_cache_freq(rig, RIG_VFO_SUB, 0);
            ret = write_frequency(rig, ACTIVE_REGISTER, freq);
        }
    }

    if (ret == RIG_OK && set_mode)
    {
        rig_invalidate_cache_mode(rig, RIG_VFO_SUB);
        ret = write_mode(rig, &transfer, mode, width, buf);

        if (ret == RIG_OK) { ret = sample_mode(rig, ACTIVE_REGISTER, &actual); }

        if (ret == RIG_OK && !mode_matches(&actual, mode, width,
                                           buf[2] ? buf[2] : initial.filter))
        {
            ret = -RIG_EPROTO;
        }

        if (ret == RIG_OK && freq != RIG_FREQ_NONE)
        {
            freq_t after;
            ret = read_frequency(rig, C_RD_FREQ, -1, &after);

            if (ret == RIG_OK && after != trunc(freq)) { ret = -RIG_EPROTO; }
        }
    }

    return finish_target(rig, &transfer.scope, ret);
}

static int check_split_frequency(RIG *rig, enum ic9700_register reg,
                                 freq_t expected)
{
    freq_t actual;
    int ret = read_frequency(rig, C_SEND_SEL_FREQ, reg, &actual);

    if (ret != RIG_OK) { return ret; }

    return actual == expected ? RIG_OK : -RIG_EPROTO;
}

/* 25 and 26 both address the register unselected at execution time.
 * Check the first change before making the second, then verify the pair. */
static int write_split_pair(RIG *rig, freq_t before, freq_t freq,
                            const struct mode_sample *initial, rmode_t mode,
                            const unsigned char buf[3])
{
    struct mode_sample actual;
    bool change_mode = initial->mode != mode || initial->filter != buf[2];
    bool mode_first = false;
    int ret = RIG_OK;

    if (change_mode && freq != before)
    {
        freq_t rx;
        ret = read_frequency(rig, C_SEND_SEL_FREQ, MAIN_SELECTED, &rx);

        if (ret != RIG_OK) { return ret; }

        /* If RX already has this frequency, writing it first can erase
         * the only distinction between the registers. Keep the old TX
         * frequency observable until the mode has been set. */
        mode_first = rx == freq && same_band(before, freq);
    }

    if (mode_first) { ret = write_other_mode(rig, buf); }
    else if (freq != before) { ret = write_frequency(rig, MAIN_OTHER, freq); }

    if (ret == RIG_OK && change_mode)
    {
        ret = check_split_frequency(rig, MAIN_OTHER, mode_first ? before : freq);

        if (ret != RIG_OK) { return ret; }

        ret = mode_first ? write_frequency(rig, MAIN_OTHER, freq)
              : write_other_mode(rig, buf);
    }

    if (ret == RIG_OK) { ret = check_split_frequency(rig, MAIN_OTHER, freq); }

    if (ret == RIG_OK) { ret = sample_mode(rig, MAIN_OTHER, &actual); }

    if (ret != RIG_OK) { return ret; }

    if (actual.mode != mode || actual.filter != buf[2]) { return -RIG_EPROTO; }

    if (mode_first)
    {
        /* A late switch puts the old TX frequency on RX. Allow an
         * unrelated dial step. */
        freq_t rx;
        ret = read_frequency(rig, C_SEND_SEL_FREQ, MAIN_SELECTED, &rx);

        if (ret == RIG_OK && rx == before) { return -RIG_EPROTO; }
    }

    return ret;
}

static int check_split_band(RIG *rig, freq_t before)
{
    struct icom_priv_data *priv = STATE(rig)->priv;
    freq_t after;
    int ret = read_frequency(rig, C_SEND_SEL_FREQ, MAIN_OTHER, &after);

    if (ret == RIG_OK && same_band(before, after)) { return RIG_OK; }

    /* Relative commands never select a letter. Only an existing
     * uncertainty on Sub can move to Main with an exchange. */
    if (priv->selection[1].rx_uncertain) { forget_band_assignment(rig); }
    else { ic9700_forget_selection(rig); }

    return ret == RIG_OK ? -RIG_EPROTO : ret;
}

static void recover_split(RIG *rig, split_t was_split, freq_t before)
{
    /* Even an enable whose ACK was lost can have taken effect. Never
     * send split-off to a different band or over a repeater shift. */
    if (check_split_band(rig, before) != RIG_OK || was_split) { return; }

    split_t split;

    if (require_receive(rig) == RIG_OK
            && check_receiver(rig, RIG_VFO_MAIN) == RIG_OK
            && icom_read_split(rig, &split, 1) == RIG_OK
            && check_split_band(rig, before) == RIG_OK
            && (!split || send_command(rig, C_CTL_SPLT, S_SPLT_OFF, NULL, 0) == RIG_OK))
    {
        rig_set_split_routing_state(rig, RIG_SPLIT_OFF, RIG_VFO_MAIN, RIG_VFO_MAIN);
    }
    else { ic9700_invalidate_routing(rig); }
}

static int ic9700_set_split_freq_mode(RIG *rig, vfo_t vfo, freq_t freq,
                                      rmode_t mode, pbwidth_t width)
{
    struct rig_cache_routing_snapshot routing;
    struct mode_sample initial;
    unsigned char buf[3];
    freq_t before = RIG_FREQ_NONE;
    split_t split;
    vfo_t active, tx;
    int ret;
    bool set_mode = mode != RIG_MODE_NONE || width != RIG_PASSBAND_NOCHANGE;

    rig_get_cache_routing_snapshot(rig, &routing);

    if (routing.ptt) { return -RIG_ENAVAIL; }

    if (!isfinite(freq) || freq < 0 || freq > 9999999999.0
            || (!freq && !set_mode)) { return -RIG_EINVAL; }

    ret = require_receive(rig);

    if (ret != RIG_OK) { return ret; }

    ret = ic9700_read_split(rig, &active, &split, &tx, &before);

    if (ret != RIG_OK) { return ret; }

    if (!split && active != RIG_VFO_MAIN) { return -RIG_ENAVAIL; }

    struct icom_priv_data *priv = STATE(rig)->priv;

    if (tx == RIG_VFO_SUB) { return write_satellite_split(rig, freq, mode, width); }

    if (priv->selection[0].rx_uncertain) { return -RIG_ENAVAIL; }

    if (set_mode)
    {
        ret = sample_mode(rig, MAIN_OTHER, &initial);

        if (ret != RIG_OK) { return ret; }

        ret = encode_mode(rig, MAIN_OTHER, &mode, width, buf, &initial);

        if (ret != RIG_OK) { return ret; }
    }

    if (!split)
    {
        ret = check_split_band(rig, before);

        if (ret != RIG_OK) { return ret; }

        ret = send_command(rig, C_CTL_SPLT, S_SPLT_ON, NULL, 0);

        if (ret == -RIG_ERJCTED) { return ret; }

        if (ret == RIG_OK)
        {
            rig_set_split_routing_state(rig, RIG_SPLIT_ON,
                                        RIG_VFO_MAIN, RIG_VFO_OTHER);
        }
    }

    if (ret == RIG_OK && set_mode && freq != RIG_FREQ_NONE)
    {
        ret = write_split_pair(rig, before, trunc(freq), &initial, mode, buf);
    }
    else if (ret == RIG_OK && set_mode)
    {
        /* A mode alone has no frequency to constrain its destination. */
        ret = check_split_band(rig, before);

        if (ret == RIG_OK) { ret = write_other_mode(rig, buf); }

        if (ret == RIG_OK) { ret = check_split_band(rig, before); }
    }
    else if (ret == RIG_OK) { ret = write_frequency(rig, MAIN_OTHER, freq); }

    if (ret != RIG_OK) { recover_split(rig, split, before); }

    return ret;
}
