/*
 *  Hamlib GUOHETEC PMR-171 backend - main file
 *  Copyright (c) 2024 by GUOHETEC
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

#include <stdint.h>
#include <string.h>
#include <stdio.h>
#include <stdlib.h>

#ifdef HAVE_SYS_TIME_H
#include <sys/time.h>
#endif

#include "hamlib/rig.h"
#include "hamlib/port.h"
#include "hamlib/rig_state.h"
#include "iofunc.h"
#include "misc.h"
#include "guohetec.h"
#include "cache.h"
#include "tones.h"
#include "bandplan.h"
#include "cal.h"
#include "idx_builtin.h"
#include "token.h"

typedef struct pmr171_data_s
{
    char ptt;
    char freqA_mode;
    char freqB_mode;
    long freqA;
    long freqB;
    char vfo;
    char NR_NB;
    char RIT;
    char XIT;
    char filterBW;
    char BW;
    char vol;
    char hour;
    char min;
    char sec;
    char stateline; 
    char S_PO;
    char SWR;
    /* The radio reads back neither its TX power nor its tuner state: the
     * driver keeps what it last set (the tuner's also from the config
     * "tuner"), and *_known says whether it has one. */
    int rfpower_known;
    float rfpower;
    int tuner_known;
    int tuner;
    /* The radio answered 0xF0 at open as OpenPMR firmware, layout 1 or
     * later: 0x0B d21 bit 6 is its tuner state. */
    int tuner_bit;
} pmr171_data_t;

static rmode_t pmr171_modes[GUOHE_MODE_TABLE_MAX] = 
{
    RIG_MODE_USB,
    RIG_MODE_LSB,
    RIG_MODE_CWR,
    RIG_MODE_CW,
    RIG_MODE_AM,
    RIG_MODE_WFM,
    RIG_MODE_FM,   // NFM in protocol
   //  RIG_MODE_DIGI,
    RIG_MODE_PKTUSB 
};
 
static int pmr171_init(RIG *rig);
static int pmr171_open(RIG *rig);
static int pmr171_set_conf(RIG *rig, hamlib_token_t token, const char *val);
static int pmr171_get_conf2(RIG *rig, hamlib_token_t token, char *val,
                            int val_len);

#define TOK_PMR171_TUNER TOKEN_BACKEND(1)

/* The radio reports no tuner state and 0x21 toggles it, so the user tells
 * the driver the state the radio shows before TUNER can be set. */
static const struct confparams pmr171_cfg_params[] =
{
    {
        TOK_PMR171_TUNER, "tuner", "Tuner state",
        "The tuner state the radio shows (it reports none, and a TUNER set toggles it)",
        "unknown", RIG_CONF_COMBO, { .c = {{ "unknown", "off", "on", NULL }} }
    },
    { RIG_CONF_END, NULL, }
};
static int pmr171_cleanup(RIG *rig);
static int pmr171_close(RIG *rig);
static int pmr171_set_vfo(RIG *rig, vfo_t vfo);
static int pmr171_get_vfo(RIG *rig, vfo_t *vfo);
static int pmr171_set_freq(RIG *rig, vfo_t vfo, freq_t freq);
static int pmr171_get_freq(RIG *rig, vfo_t vfo, freq_t *freq);
static int pmr171_set_mode(RIG *rig, vfo_t vfo, rmode_t mode, pbwidth_t width);
static int pmr171_get_mode(RIG *rig, vfo_t vfo, rmode_t *mode, pbwidth_t *width);
static int pmr171_set_ptt(RIG *rig, vfo_t vfo, ptt_t ptt);
static int pmr171_get_ptt(RIG *rig, vfo_t vfo, ptt_t *ptt);
static int pmr171_get_split_vfo(RIG *rig, vfo_t vfo, split_t *split,
                                 vfo_t *tx_vfo);
static int pmr171_set_split_vfo(RIG *rig, vfo_t vfo, split_t split,
                                 vfo_t tx_vfo);
static int pmr171_set_powerstat(RIG *rig, powerstat_t status);
static int pmr171_set_level(RIG *rig, vfo_t vfo, setting_t level, value_t val);
static int pmr171_get_level(RIG *rig, vfo_t vfo, setting_t level, value_t *val);
static int pmr171_set_func(RIG *rig, vfo_t vfo, setting_t func, int status);
static int pmr171_get_func(RIG *rig, vfo_t vfo, setting_t func, int *status);
static int pmr171_transact(RIG *rig, unsigned char cmd,
                           const unsigned char *data, int data_len,
                           unsigned char *reply, size_t reply_size,
                           const char *func_name);
#if 0

#endif
 
#define PMR171_ALL_RX_MODES      (RIG_MODE_AM|RIG_MODE_CW|RIG_MODE_CWR|RIG_MODE_PKTFM|\
                                 RIG_MODE_USB|RIG_MODE_LSB|RIG_MODE_RTTY|RIG_MODE_FM|RIG_MODE_PKTUSB|RIG_MODE_PKTLSB|RIG_MODE_PSK|RIG_MODE_PSKR)
#define PMR171_SSB_CW_RX_MODES   (RIG_MODE_CW|RIG_MODE_CWR|RIG_MODE_USB|RIG_MODE_LSB|RIG_MODE_RTTY)
#define PMR171_CWN_RX_MODES      (RIG_MODE_CW|RIG_MODE_CWR|RIG_MODE_RTTY)
#define PMR171_AM_FM_RX_MODES    (RIG_MODE_AM|RIG_MODE_FM|RIG_MODE_PKTFM)
 
#define PMR171_OTHER_TX_MODES    (RIG_MODE_CW|RIG_MODE_CWR|RIG_MODE_USB|\
                                 RIG_MODE_LSB|RIG_MODE_RTTY|RIG_MODE_FM|RIG_MODE_PKTUSB|RIG_MODE_PKTLSB|RIG_MODE_PSK|RIG_MODE_PSKR)
#define PMR171_AM_TX_MODES       (RIG_MODE_AM)
 
#define PMR171_VFO_ALL           (RIG_VFO_A|RIG_VFO_B)
#define PMR171_ANT_FRONT         (RIG_ANT_1)
#define PMR171_ANT_REAR          (RIG_ANT_2)
#define PMR171_ANTS              (PMR171_ANT_FRONT | PMR171_ANT_REAR)
 
/* The S-meter count in 0x2D d0 (and 0x0B d22): UHSDR's table (the radio's
 * S_Meter_Cal_dbm), 1 below S1, then a count per half S-unit to 18 at S9,
 * then 5 dB a count to 33 at S9+75.  Each count reads the bottom of its step. */
#define PMR171_STR_CAL { 5, \
                 { \
                     {  0, -54 }, /* S0 */ \
                     {  1, -54 }, /* below S1 */ \
                     {  2, -48 }, /* S1 */ \
                     { 18,   0 }, /* S9 */ \
                     { 33,  75 }  /* S9+75 */ \
                 } }
 
// Thanks to Olivier Schmitt sc.olivier@gmail.com for these tables
#define PMR171_PWR_CAL { 9, \
                 { \
                     { 0x00, 0 }, \
                     { 0x01, 10 }, \
                     { 0x02, 14 }, \
                     { 0x03, 20 }, \
                     { 0x04, 34 }, \
                     { 0x05, 50 }, \
                     { 0x06, 66 }, \
                     { 0x07, 82 }, \
                     { 0x08, 100 } \
                 } }
 
#define PMR171_ALC_CAL { 6, \
                 { \
                     { 0x00, 0 }, \
                     { 0x01, 20 }, \
                     { 0x02, 40 }, \
                     { 0x03, 60 }, \
                     { 0x04, 80 }, \
                     { 0x05, 100 } \
                 } }
 
#define PMR171_SWR_CAL { 2, \
                 { \
                     { 0, 0 }, \
                     { 15, 100 } \
                 } }
 
 
// With packet header and CRC 
struct rig_caps pmr171_caps =
{
    RIG_MODEL(RIG_MODEL_PMR171),
    .model_name =          "PMR-171",
    .mfg_name =            "GUOHETEC",
    .version =             "20261228.0",
    .copyright =           "LGPL",
    .status =              RIG_STATUS_STABLE,
    .rig_type =            RIG_TYPE_TRANSCEIVER,
    .ptt_type =            RIG_PTT_RIG,
    .dcd_type =            RIG_DCD_RIG,
    .port_type =           RIG_PORT_SERIAL,
    .serial_rate_min =     115200,
    .serial_rate_max =     115200,
    .serial_data_bits =    8,
    .serial_stop_bits =    1,
    .serial_parity =       RIG_PARITY_NONE,
    .serial_handshake =    RIG_HANDSHAKE_NONE,
    .write_delay =         0,
    .post_write_delay =    0,
    .timeout =             200,
    .retry =               2,
    .has_get_func =        RIG_FUNC_TUNER,
    .has_set_func =        RIG_FUNC_TUNER,
    .has_get_level =       RIG_LEVEL_RFPOWER | RIG_LEVEL_RAWSTR |
                           RIG_LEVEL_STRENGTH | RIG_LEVEL_RFPOWER_METER |
                           RIG_LEVEL_SWR,
    .has_set_level =       RIG_LEVEL_RFPOWER,
    .level_gran =
    {
        [LVL_RFPOWER] = { .min = { .f = 0 }, .max = { .f = 1.0f }, .step = { .f = 1.0f / 100 } },
        [LVL_RAWSTR]  = { .min = { .i = 0 }, .max = { .i = 33 }, .step = { .i = 1 } },
    },

    .has_get_parm =        RIG_PARM_NONE,
    .has_set_parm =        RIG_PARM_NONE,

    .parm_gran =           {},
    .ctcss_list =          common_ctcss_list,
    .dcs_list =            common_dcs_list,   /* only 104 out of 106 supported */
    .preamp =              { RIG_DBLST_END, },
    .attenuator =          { RIG_DBLST_END, },
    .max_rit =             Hz(9990),
    .max_xit =             Hz(0),
    .max_ifshift =         Hz(0),
    .vfo_ops =             RIG_OP_TOGGLE,
    .targetable_vfo =      RIG_TARGETABLE_FREQ | RIG_TARGETABLE_MODE,
    .transceive =          RIG_TRN_OFF,
    .bank_qty =            0,
    .chan_desc_sz =        0,
    .chan_list =           { RIG_CHAN_END, },

    .rx_range_list1 =  {
        {kHz(100), MHz(56), PMR171_ALL_RX_MODES,  -1, -1, PMR171_VFO_ALL, PMR171_ANTS},
        {MHz(76), MHz(108), RIG_MODE_WFM,        -1, -1, PMR171_VFO_ALL, PMR171_ANTS},
        {MHz(118), MHz(164), PMR171_ALL_RX_MODES, -1, -1, PMR171_VFO_ALL, PMR171_ANTS},
        {MHz(420), MHz(470), PMR171_ALL_RX_MODES, -1, -1, PMR171_VFO_ALL, PMR171_ANTS},
        RIG_FRNG_END,
    },
    .tx_range_list1 =  {
        FRQ_RNG_HF(1, PMR171_OTHER_TX_MODES, W(0.5), W(5), PMR171_VFO_ALL, PMR171_ANTS),
        FRQ_RNG_HF(1, PMR171_AM_TX_MODES, W(0.5), W(1.5), PMR171_VFO_ALL, PMR171_ANTS),

        FRQ_RNG_6m(1, PMR171_OTHER_TX_MODES, W(0.5), W(5), PMR171_VFO_ALL, PMR171_ANTS),
        FRQ_RNG_6m(1, PMR171_AM_TX_MODES, W(0.5), W(1.5), PMR171_VFO_ALL, PMR171_ANTS),

        FRQ_RNG_2m(1, PMR171_OTHER_TX_MODES, W(0.5), W(5), PMR171_VFO_ALL, PMR171_ANTS),
        FRQ_RNG_2m(1, PMR171_AM_TX_MODES, W(0.5), W(1.5), PMR171_VFO_ALL, PMR171_ANTS),

        FRQ_RNG_70cm(1, PMR171_OTHER_TX_MODES, W(0.5), W(5), PMR171_VFO_ALL, PMR171_ANTS),
        FRQ_RNG_70cm(1, PMR171_AM_TX_MODES, W(0.5), W(1.5), PMR171_VFO_ALL, PMR171_ANTS),

        RIG_FRNG_END,
    },


    .rx_range_list2 =  {
        {kHz(100), MHz(56), PMR171_ALL_RX_MODES,  -1, -1, PMR171_VFO_ALL, PMR171_ANTS},
        {MHz(76), MHz(108), RIG_MODE_WFM,        -1, -1, PMR171_VFO_ALL, PMR171_ANTS},
        {MHz(118), MHz(164), PMR171_ALL_RX_MODES, -1, -1, PMR171_VFO_ALL, PMR171_ANTS},
        {MHz(420), MHz(470), PMR171_ALL_RX_MODES, -1, -1, PMR171_VFO_ALL, PMR171_ANTS},
        RIG_FRNG_END,
    },

    .tx_range_list2 =  {
        FRQ_RNG_HF(2, PMR171_OTHER_TX_MODES, W(0.5), W(5), PMR171_VFO_ALL, PMR171_ANTS),
        FRQ_RNG_HF(2, PMR171_AM_TX_MODES, W(0.5), W(1.5), PMR171_VFO_ALL, PMR171_ANTS),
        /* FIXME: 60 meters in US version */

        FRQ_RNG_6m(2, PMR171_OTHER_TX_MODES, W(0.5), W(5), PMR171_VFO_ALL, PMR171_ANTS),
        FRQ_RNG_6m(2, PMR171_AM_TX_MODES, W(0.5), W(1.5), PMR171_VFO_ALL, PMR171_ANTS),

        FRQ_RNG_2m(2, PMR171_OTHER_TX_MODES, W(0.5), W(5), PMR171_VFO_ALL, PMR171_ANTS),
        FRQ_RNG_2m(2, PMR171_AM_TX_MODES, W(0.5), W(1.5), PMR171_VFO_ALL, PMR171_ANTS),

        FRQ_RNG_70cm(2, PMR171_OTHER_TX_MODES, W(0.5), W(5), PMR171_VFO_ALL, PMR171_ANTS),
        FRQ_RNG_70cm(2, PMR171_AM_TX_MODES, W(0.5), W(1.5), PMR171_VFO_ALL, PMR171_ANTS),

        RIG_FRNG_END,
    },

    .tuning_steps =  {
        {PMR171_SSB_CW_RX_MODES, Hz(10)},
        {PMR171_AM_FM_RX_MODES | RIG_MODE_WFM, Hz(100)},
        RIG_TS_END,
    },

    .filters = {
        {PMR171_SSB_CW_RX_MODES, kHz(2.2)},  /* normal passband */
        {PMR171_CWN_RX_MODES, 500},          /* CW and RTTY narrow */
        {RIG_MODE_AM, kHz(6)},              /* AM normal */
        {RIG_MODE_FM | RIG_MODE_PKTFM, kHz(9)},
        {RIG_MODE_WFM, kHz(15)},
        RIG_FLT_END,
    },

    .str_cal =          PMR171_STR_CAL,
    .swr_cal =          PMR171_SWR_CAL,
    .alc_cal =          PMR171_ALC_CAL,
    .rfpower_meter_cal = PMR171_PWR_CAL,

    .rig_init =         pmr171_init,
    .rig_cleanup =      pmr171_cleanup,
    .rig_open =         pmr171_open,
    .rig_close =        pmr171_close,
    .get_vfo =          pmr171_get_vfo,
    .set_vfo =          pmr171_set_vfo,
    .set_freq =         pmr171_set_freq,
    .get_freq =         pmr171_get_freq, 
    .set_mode =         pmr171_set_mode,
    .get_mode =         pmr171_get_mode, 
    .set_ptt =          pmr171_set_ptt,
    .get_ptt =          pmr171_get_ptt,
    .set_split_vfo =    pmr171_set_split_vfo,
    .get_split_vfo =    pmr171_get_split_vfo, // TBD
    .set_powerstat =    pmr171_set_powerstat,
    .set_level =        pmr171_set_level,
    .get_level =        pmr171_get_level,
    .set_func =         pmr171_set_func,
    .get_func =         pmr171_get_func,
    .cfgparams =        pmr171_cfg_params,
    .set_conf =         pmr171_set_conf,
    .get_conf2 =        pmr171_get_conf2,
    .hamlib_check_rig_caps = HAMLIB_CHECK_RIG_CAPS
};
 
/* ---------------------------------------------------------------------- */
 
static int pmr171_init(RIG *rig)
{
    rig_debug(RIG_DEBUG_VERBOSE, "%s: called, version %s\n", __func__,
        rig->caps->version);

    pmr171_data_t *data = (pmr171_data_t *)calloc(1, sizeof(pmr171_data_t));
    if (data == NULL)
    {
        return -RIG_ENOMEM;
    }
    data->filterBW = RIG_PASSBAND_NORMAL;
    STATE(rig)->priv = data;
    
    return RIG_OK;
}

static int pmr171_cleanup(RIG *rig)
 {
     rig_debug(RIG_DEBUG_VERBOSE, "%s: called\n", __func__);
    
     if (STATE(rig)->priv != NULL) {
         free(STATE(rig)->priv);
         STATE(rig)->priv = NULL;
     }
 
     return RIG_OK;
 }

 
/* 0xF0 has no handler in the stock firmware, which echoes the frame or sends
 * nothing.  OpenPMR firmware (UHSDR-based, for the PMR-171) replies with
 * "OPMR" and a layout version; from version 1, 0x0B d21 bit 6 is the tuner
 * state, which the stock leaves 0.  Neither changes anything on the radio. */
static int pmr171_open(RIG *rig)
{
    pmr171_data_t *p = (pmr171_data_t *)STATE(rig)->priv;
    unsigned char reply[GUOHE_MAX_FRAME_LENGTH];
    int ret;

    rig_debug(RIG_DEBUG_VERBOSE, "%s: called \n", __func__);

    ret = pmr171_transact(rig, 0xf0, NULL, 0, reply, sizeof(reply), __func__);
    p->tuner_bit = ret >= 0 && reply[4] >= 3 + 5
                   && !memcmp(&reply[6], "OPMR", 4) && reply[10] >= 1;

    rig_debug(RIG_DEBUG_VERBOSE, "%s: %s\n", __func__, p->tuner_bit ?
              "OpenPMR firmware: the radio reports its tuner state" :
              "no tuner state from the radio: TUNER needs the config tuner");

    return RIG_OK;
}

 static int pmr171_close(RIG *rig)
 {
     rig_debug(RIG_DEBUG_VERBOSE, "%s: called \n", __func__);

     return RIG_OK;
 }
 
 /* ---------------------------------------------------------------------- */
 
 static int pmr171_send(RIG *rig, const unsigned char* buff, int len, unsigned char *reply, int rlen)
{
    hamlib_port_t *rp = RIGPORT(rig);
    int retry = 5;
    
    while (retry > 0) {
        rig_flush(rp);
        write_block(rp, buff, len);
        
        int r = read_block(rp, reply, rlen);
        if (r > 0) {
            break;
        }
        
        retry--;
        hl_usleep(20 * 1000); 
    }

    return RIG_OK;
}

 /* ---------------------------------------------------------------------- */
 
 static int pmr171_get_freq(RIG *rig, vfo_t vfo, freq_t *freq)
 {
    struct guohetec_status status;

    if (guohetec_get_status(rig, &status, __func__) < 0)
    {
        RETURN_CACHED_FREQ(rig, vfo, freq);
    }

    rig_set_cache_freq(rig, RIG_VFO_A, (freq_t)status.freq_a);
    rig_set_cache_freq(rig, RIG_VFO_B, (freq_t)status.freq_b);
    *freq = vfo == RIG_VFO_A ? (freq_t)status.freq_a : (freq_t)status.freq_b;

    rig_debug(RIG_DEBUG_VERBOSE,
              "%s: Successfully got VFOA=%.0f Hz, VFOB=%.0f Hz\n",
              __func__, (freq_t)status.freq_a, (freq_t)status.freq_b);

    return RIG_OK;
 }
 
static int pmr171_get_mode(RIG *rig, vfo_t vfo, rmode_t *mode, pbwidth_t *width)
{
    const pmr171_data_t *p = (pmr171_data_t *) STATE(rig)->priv;
    struct guohetec_status status;

    if (guohetec_get_status(rig, &status, __func__) < 0)
    {
        RETURN_CACHED_MODE(rig, vfo, mode, width, p);
    }

    if (status.mode_a >= GUOHE_MODE_TABLE_MAX ||
            status.mode_b >= GUOHE_MODE_TABLE_MAX)
    {
        rig_debug(RIG_DEBUG_ERR,
                  "%s: Invalid mode indices %u/%u, using cached values\n",
                  __func__, status.mode_a, status.mode_b);
        RETURN_CACHED_MODE(rig, vfo, mode, width, p);
    }

    rmode_t mode_a = guohe2rmode(status.mode_a, pmr171_modes);
    rmode_t mode_b = guohe2rmode(status.mode_b, pmr171_modes);
    rig_set_cache_mode_only(rig, RIG_VFO_A, mode_a);
    rig_set_cache_mode_only(rig, RIG_VFO_B, mode_b);
    *mode = vfo == RIG_VFO_A ? mode_a : mode_b;
    *width = p->filterBW;

    return RIG_OK;
 }
 
 static int pmr171_get_split_vfo(RIG *rig, vfo_t vfo, split_t *split,
                                 vfo_t *tx_vfo)
 {
     struct rig_cache_routing_snapshot routing;

     rig_get_cache_routing_snapshot(rig, &routing);
     *split = routing.split;
 
     if (*split) { *tx_vfo = RIG_VFO_B; }
     else { *tx_vfo = RIG_VFO_A; }
 
     return RIG_OK;
 }

 static int pmr171_get_vfo(RIG *rig, vfo_t *vfo)
 {
    struct guohetec_status status;

    if (guohetec_get_status(rig, &status, __func__) < 0)
    {
        RETURN_CACHED_VFO(rig, vfo);
    }

    *vfo = status.vfo;

    return RIG_OK;
 }

 
static int pmr171_get_ptt(RIG *rig, vfo_t vfo, ptt_t *ptt)
{
    struct guohetec_status status;

    if (guohetec_get_status(rig, &status, __func__) < 0)
    {
        RETURN_CACHED_PTT(rig, ptt);
    }

    *ptt = status.ptt;
    rig_set_cache_ptt(rig, *ptt);

    return RIG_OK;
 }
 
 
 /* ---------------------------------------------------------------------- */
 
 static int pmr171_read_ack(RIG *rig)
 {
     unsigned char dummy;
     hamlib_port_t *rp = RIGPORT(rig);
     rig_debug(RIG_DEBUG_VERBOSE, "%s: called\n", __func__);
 
     if (rp->post_write_delay == 0)
     {
         if (read_block(rp, &dummy, 1) < 0)
         {
             rig_debug(RIG_DEBUG_ERR, "%s: error reading ack\n", __func__);
             rig_debug(RIG_DEBUG_ERR, "%s: adjusting post_write_delay to avoid ack\n",
                       __func__);
             rp->post_write_delay =
                 10; // arbitrary choice right now of max 100 cmds/sec
             return RIG_OK; // let it continue without checking for ack now
         }
 
         rig_debug(RIG_DEBUG_TRACE, "%s: ack value=0x%x\n", __func__, dummy);
 
     }
 
     return RIG_OK;
 }
 

 static int pmr171_send_cmd2(RIG *rig, unsigned char cmd, unsigned char value,
                             int response)
 {
     unsigned char buf[64] = { 0xa5, 0xa5, 0xa5, 0xa5, 0x04, 0x00, 0x00, 0x00, 0x00 };
     hamlib_port_t *rp = RIGPORT(rig);
     rig_debug(RIG_DEBUG_VERBOSE, "%s: called\n", __func__);
     buf[5] = cmd;
     buf[6] = value;
     unsigned int crc = CRC16Check(&buf[4], 3);
     buf[7] = crc >> 8;
     buf[8] = crc & 0xff;
     rig_flush(rp);
     write_block(rp, buf, 9);
     if (response)
     {
         unsigned char reply[40];
         // Use common response reading function
         if (guohetec_read_response(rig, reply, sizeof(reply), __func__) < 0) {
             return RIG_OK; // Return OK to use cached values
         }
     }
     return pmr171_read_ack(rig);
 }
 

 
 static int pmr171_set_freq(RIG *rig, vfo_t vfo, freq_t freq)
 {
     unsigned char cmd[16] = { 0xa5, 0xa5, 0xa5, 0xa5, 11, 0x09, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00 };
     unsigned char reply[16];
     hamlib_port_t *rp = RIGPORT(rig);
     freq_t other_freq;
     int ret;

     rig_debug(RIG_DEBUG_VERBOSE, "pmr171: requested freq = %"PRIfreq" Hz\n", freq);

    ret = guohetec_get_cached_freq(
              rig, vfo == RIG_VFO_B ? RIG_VFO_A : RIG_VFO_B, &other_freq);

    if (ret != RIG_OK)
    {
        return ret;
    }

    /* Update frequency */
    if (vfo == RIG_VFO_B)
    {
        to_be(&cmd[6], other_freq, 4);
        to_be(&cmd[10], freq, 4);
    }
    else
    {
        to_be(&cmd[6], freq, 4);
        to_be(&cmd[10], other_freq, 4);
    }
 
     unsigned int crc = CRC16Check(&cmd[4], 10);
     cmd[14] = crc >> 8;
     cmd[15] = crc & 0xff;
     rig_flush(rp);
     write_block(rp, cmd, 16);
     
     // Read response and validate length
     ret = read_block(rp, reply, sizeof(reply));
     if (ret < 0) {
         rig_debug(RIG_DEBUG_ERR, "%s: Failed to read response, using cached values\n", __func__);
         // Update cache with requested frequency even if response failed
         rig_set_cache_freq(rig, vfo, freq);
         return RIG_OK;
     }
     
     // Update cache with requested frequency
     rig_set_cache_freq(rig, vfo, freq);

     return RIG_OK;
 }
 
 static int pmr171_set_vfo(RIG *rig, vfo_t vfo)
 {
    unsigned char cmd[9] = { 0xa5, 0xa5, 0xa5, 0xa5, 0x04, 0x1b, 0x00, 0x00, 0x00 };
    
    // Set AB frequency command parameters according to VFO
    cmd[6] = (vfo == RIG_VFO_B) ? 1 : 0;
    
    // Calculate CRC and send command
    uint16_t crc = CRC16Check(&cmd[4], 3);
    cmd[7] = crc >> 8;
    cmd[8] = crc & 0xFF;
    
    rig_flush(RIGPORT(rig));
    write_block(RIGPORT(rig), cmd, sizeof(cmd));
    
    return RIG_OK;
 }

 static int pmr171_set_mode(RIG *rig, vfo_t vfo, rmode_t mode, pbwidth_t width)
 {
     hamlib_port_t *rp = RIGPORT(rig);
     unsigned char cmd[10] = { 0xa5, 0xa5, 0xa5, 0xa5, 5, 0x0a, 0x00, 0x00, 0x00, 0x00 };
     unsigned char reply[10];
     unsigned char i = rmode2guohe(mode, pmr171_modes);
     rmode_t other_mode;
     int cache_status;

     cache_status = guohetec_get_cached_mode(
                        rig, vfo == RIG_VFO_B ? RIG_VFO_A : RIG_VFO_B,
                        &other_mode);

     if (cache_status != RIG_OK)
     {
         return cache_status;
     }

     if (vfo == RIG_VFO_B)
     {
         cmd[6] = rmode2guohe(other_mode, pmr171_modes);
         cmd[7] = i;
     }
     else
     {
         cmd[6] = i;
         cmd[7] = rmode2guohe(other_mode, pmr171_modes);
     }

     int crc = CRC16Check(&cmd[4], 4);
     cmd[8] = crc >> 8;
     cmd[9] = crc & 0xff;
     rig_flush(rp);
     write_block(rp, cmd, 10);
     
     // Use common response reading function
     if (guohetec_read_response(rig, reply, sizeof(reply), __func__) < 0) {
         // Update cache with requested mode even if response failed
         rig_set_cache_mode(rig, vfo, mode, width);
         return RIG_OK;
     }
     
     // Validate mode field index won't overflow
     if (reply[4] < 3) { // Need at least 3 bytes to access reply[6] and reply[7]
         rig_debug(RIG_DEBUG_ERR, "%s: Response too short for mode data, using cached values\n", __func__);
         // Update cache with requested mode even if validation failed
         rig_set_cache_mode(rig, vfo, mode, width);
         return RIG_OK;
     }
     
     // Update cache with response data
     rig_set_cache_mode_only(rig, RIG_VFO_A,
                             guohe2rmode(reply[6], pmr171_modes));
     rig_set_cache_mode_only(rig, RIG_VFO_B,
                             guohe2rmode(reply[7], pmr171_modes));

     return RIG_OK;
 }
 
/* The status command 0x0B until it reads TX on, for PMR171_PTT_WAIT_MS at most:
 * RIG_OK with *ptt the last state read, or the error when none was read.
 * OpenPMR firmware holds an HF key-up while its tuner relays move, for up to
 * 630 ms, before the switch to TX. */
#define PMR171_PTT_WAIT_MS 1000

static int pmr171_wait_ptt_on(RIG *rig, ptt_t *ptt)
{
    struct guohetec_status status;
    struct timespec start;
    int ret, result = -RIG_ETIMEOUT;

    elapsed_ms(&start, HAMLIB_ELAPSED_SET);

    while (1)
    {
        ret = guohetec_get_status(rig, &status, __func__);

        if (ret >= 0)
        {
            *ptt = status.ptt;
            result = RIG_OK;

            if (status.ptt != RIG_PTT_OFF)
            {
                return RIG_OK;
            }
        }
        else if (result != RIG_OK)
        {
            result = ret;
        }

        if (elapsed_ms(&start, HAMLIB_ELAPSED_GET) >= PMR171_PTT_WAIT_MS)
        {
            return result;
        }

        hl_usleep(20 * 1000);
    }
}

/* The radio answers 0x07 with an echo whether it keys or refuses, so the echo
 * proves only that the frame arrived; the status command says whether it is in
 * TX.  A key-up costs one status read once the radio shows TX. */
static int pmr171_set_ptt(RIG *rig, vfo_t vfo, ptt_t ptt)
{
    unsigned char cmd[9] = {
        0xa5, 0xa5, 0xa5, 0xa5,  
        0x04,                    
        0x07,                     
        (unsigned char)(ptt == RIG_PTT_ON ? 0x00 : 0x01), 
        0x00, 0x00                
    };
    
    uint16_t crc = CRC16Check(&cmd[4], 3);
    cmd[7] = crc >> 8;
    cmd[8] = crc & 0xff;

    unsigned char reply[9] = { 0 };
    ptt_t now = RIG_PTT_OFF;
    int ret;

    pmr171_send(rig, cmd, sizeof(cmd), reply, sizeof(reply));

    if (ptt == RIG_PTT_OFF)
    {
        if (reply[0] == 0)
        {
            rig_debug(RIG_DEBUG_ERR, "%s: no answer to PTT off\n", __func__);
            rig_invalidate_cache_ptt(rig);
            return -RIG_ETIMEOUT;
        }

        rig_set_cache_ptt(rig, ptt);
        return RIG_OK;
    }

    ret = pmr171_wait_ptt_on(rig, &now);

    if (ret == RIG_OK && now != RIG_PTT_OFF)
    {
        rig_set_cache_ptt(rig, now);
        return RIG_OK;
    }

    /* Refused, or not known: the caller is told there is no TX, so a key-up
     * that is only late must not stay on. */
    rig_debug(RIG_DEBUG_ERR, "%s: PTT on, but the radio %s: PTT off sent\n",
              __func__, ret == RIG_OK ? "reads receive" : "gives no status");
    cmd[6] = 0x01;
    crc = CRC16Check(&cmd[4], 3);
    cmd[7] = crc >> 8;
    cmd[8] = crc & 0xff;
    pmr171_send(rig, cmd, sizeof(cmd), reply, sizeof(reply));

    if (ret != RIG_OK)
    {
        rig_invalidate_cache_ptt(rig);
        return ret;
    }

    rig_set_cache_ptt(rig, RIG_PTT_OFF);
    return -RIG_ERJCTED;
}
 
 static int pmr171_set_powerstat(RIG *rig, powerstat_t status)
 {
     rig_debug(RIG_DEBUG_VERBOSE, "%s: called\n", __func__);

     switch (status)
     {
     case RIG_POWER_OFF:
         return pmr171_send_cmd2(rig, 0x0c, 0x00, 0);

     case RIG_POWER_ON:
         return pmr171_send_cmd2(rig, 0x0c, 0x01, 0);

     case RIG_POWER_STANDBY:
         /* Treat standby as power off for this rig */
         return pmr171_send_cmd2(rig, 0x0c, 0x00, 0);

     case RIG_POWER_OPERATE:
         /* Treat operate as power on for this rig */
         return pmr171_send_cmd2(rig, 0x0c, 0x01, 0);

     case RIG_POWER_UNKNOWN:
     default:
         rig_debug(RIG_DEBUG_ERR, "%s: unsupported power status %d\n", __func__, status);
         return RIG_OK;
     }
 }
 
 /* FIXME: this function silently ignores the vfo args and just turns
    split ON or OFF.
 */
 static int pmr171_set_split_vfo(RIG *rig, vfo_t vfo, split_t split,
                                 vfo_t tx_vfo)
 {
     rig_debug(RIG_DEBUG_VERBOSE, "%s: called\n", __func__);
 
     /* 0x1C, data 0 off, 1 on; the radio echoes it.  The radio transmits
        on the VFO it is not receiving on, so tx_vfo is not sent. */
     unsigned char on = split == RIG_SPLIT_ON ? 1 : 0;
     unsigned char reply[GUOHE_MAX_FRAME_LENGTH];
     int ret = pmr171_transact(rig, 0x1c, &on, 1, reply, sizeof(reply), __func__);

     if (ret < 0)
     {
         return ret;
     }
 
     rig_set_cache_split(rig, split, tx_vfo);
 
     return RIG_OK;
 
 }
 
 /* ---------------------------------------------------------------------- */

/* One command and its reply: A5 A5 A5 A5, LEN (command + data + CRC), the
 * command, the data, CRC16 over LEN to the last data byte.  The reply must
 * carry the same command and a good CRC.  Returns the reply's length. */
static int pmr171_transact(RIG *rig, unsigned char cmd,
                           const unsigned char *data, int data_len,
                           unsigned char *reply, size_t reply_size,
                           const char *func_name)
{
    unsigned char buf[16] = { 0xa5, 0xa5, 0xa5, 0xa5 };
    hamlib_port_t *rp = RIGPORT(rig);
    uint16_t crc;
    int ret, i;

    if (data_len < 0 || data_len > 8)
    {
        return -RIG_EINVAL;
    }

    buf[4] = (unsigned char)(data_len + 3);
    buf[5] = cmd;

    for (i = 0; i < data_len; i++)
    {
        buf[6 + i] = data[i];
    }

    crc = CRC16Check(&buf[4], data_len + 2);
    buf[6 + data_len] = crc >> 8;
    buf[7 + data_len] = crc & 0xff;

    rig_flush(rp);
    ret = write_block(rp, buf, data_len + 8);

    if (ret != RIG_OK)
    {
        return ret;
    }

    ret = guohetec_read_response(rig, reply, reply_size, func_name);

    if (ret < 0)
    {
        return ret;
    }

    if (reply[4] < 3 || reply[5] != cmd)
    {
        rig_debug(RIG_DEBUG_ERR, "%s: reply 0x%02X, length %d, to command 0x%02X\n",
                  func_name, reply[5], reply[4], cmd);
        return -RIG_EPROTO;
    }

    crc = CRC16Check(&reply[4], reply[4] - 1);

    if (((reply[ret - 2] << 8) | reply[ret - 1]) != crc)
    {
        rig_debug(RIG_DEBUG_ERR, "%s: bad CRC in the reply to 0x%02X\n", func_name, cmd);
        return -RIG_EPROTO;
    }

    return ret;
}

/* The meter command 0x2D: d0 the upper meter (bit 7 set in TX: the power bar,
 * else the S-meter count, 1-33: PMR171_STR_CAL), d1 the lower meter's last TX value (bits 6-7 its
 * kind: 0 SWR, 1 audio, 2 ALC; bits 0-5 the value, SWR x 4). */
static int pmr171_get_meter(RIG *rig, unsigned char m[2])
{
    unsigned char reply[GUOHE_MAX_FRAME_LENGTH];
    int ret = pmr171_transact(rig, 0x2d, NULL, 0, reply, sizeof(reply), __func__);

    if (ret < 0)
    {
        return ret;
    }

    if (reply[4] < 5)
    {
        rig_debug(RIG_DEBUG_ERR, "%s: meter reply too short: %d\n", __func__, reply[4]);
        return -RIG_EPROTO;
    }

    m[0] = reply[6];
    m[1] = reply[7];
    return RIG_OK;
}

/* RFPOWER: 0x28 carries 0-100 (Hamlib's 0-1 x 100, rounded); the radio turns it
 * into its own power step for the power range it is in. */
static int pmr171_set_level(RIG *rig, vfo_t vfo, setting_t level, value_t val)
{
    pmr171_data_t *p = (pmr171_data_t *)STATE(rig)->priv;
    unsigned char reply[GUOHE_MAX_FRAME_LENGTH];
    unsigned char d0;
    float f;
    int ret;

    switch (level)
    {
    case RIG_LEVEL_RFPOWER:
        f = val.f < 0 ? 0 : val.f > 1 ? 1 : val.f;
        d0 = (unsigned char)(f * 100 + 0.5f);
        ret = pmr171_transact(rig, 0x28, &d0, 1, reply, sizeof(reply), __func__);

        if (ret < 0)
        {
            return ret;
        }

        p->rfpower = d0 / 100.0f;
        p->rfpower_known = 1;
        return RIG_OK;

    default:
        rig_debug(RIG_DEBUG_ERR, "%s: unsupported level %s\n", __func__,
                  rig_strlevel(level));
        return -RIG_EINVAL;
    }
}

static int pmr171_get_level(RIG *rig, vfo_t vfo, setting_t level, value_t *val)
{
    pmr171_data_t *p = (pmr171_data_t *)STATE(rig)->priv;
    unsigned char m[2];
    int ret, raw;

    if (level == RIG_LEVEL_RFPOWER)
    {
        /* no command reads the power setting back */
        if (!p->rfpower_known)
        {
            rig_debug(RIG_DEBUG_WARN, "%s: RFPOWER not set through this driver yet\n",
                      __func__);
            return -RIG_ENAVAIL;
        }

        val->f = p->rfpower;
        return RIG_OK;
    }

    switch (level)
    {
    case RIG_LEVEL_RAWSTR:
    case RIG_LEVEL_STRENGTH:
    case RIG_LEVEL_RFPOWER_METER:
    case RIG_LEVEL_SWR:
        break;

    default:
        rig_debug(RIG_DEBUG_ERR, "%s: unsupported level %s\n", __func__,
                  rig_strlevel(level));
        return -RIG_EINVAL;
    }

    ret = pmr171_get_meter(rig, m);

    if (ret < 0)
    {
        return ret;
    }

    switch (level)
    {
    case RIG_LEVEL_RAWSTR:
    case RIG_LEVEL_STRENGTH:
        /* in TX d0 carries the power bar: no S-meter, read as S0 */
        raw = (m[0] & 0x80) ? 0 : (m[0] & 0x7f);

        if (raw > 33)
        {
            raw = 33;
        }

        if (level == RIG_LEVEL_RAWSTR)
        {
            val->i = raw;
        }
        else
        {
            val->i = (int)rig_raw2val(raw, &rig->caps->str_cal);
        }

        return RIG_OK;

    case RIG_LEVEL_RFPOWER_METER:
        /* the power bar's share of its full scale, 127; 0 in receive.  Watts
           are the bar / 16 in power range 0, / 70 in range 1, and the range
           is not on the wire. */
        val->f = (m[0] & 0x80) ? (m[0] & 0x7f) / 127.0f : 0.0f;
        return RIG_OK;

    case RIG_LEVEL_SWR:
        /* the last TX value, held through receive */
        if ((m[1] >> 6) != 0)
        {
            rig_debug(RIG_DEBUG_WARN, "%s: the radio's TX meter shows %s, not SWR\n",
                      __func__, (m[1] >> 6) == 1 ? "audio" : "ALC");
            return -RIG_ENAVAIL;
        }

        val->f = (m[1] & 0x3f) / 4.0f;
        return RIG_OK;
    }

    return -RIG_EINVAL;
}

/* On OpenPMR firmware (tuner_bit), the tuner state from 0x0B d21 bit 6. */
static int pmr171_read_tuner(RIG *rig)
{
    pmr171_data_t *p = (pmr171_data_t *)STATE(rig)->priv;
    unsigned char reply[GUOHE_MAX_FRAME_LENGTH];
    int ret = pmr171_transact(rig, 0x0b, NULL, 0, reply, sizeof(reply), __func__);

    if (ret < 0)
    {
        return ret;
    }

    if (reply[4] < 3 + 22)
    {
        rig_debug(RIG_DEBUG_ERR, "%s: status reply too short: %d\n", __func__, reply[4]);
        return -RIG_EPROTO;
    }

    p->tuner = (reply[6 + 21] >> 6) & 1;
    p->tuner_known = 1;
    return RIG_OK;
}

/* TUNER: 0x21 data 0 or 1.  The radio takes either as a short press of its
 * TUNE key, which turns the tuner on or off, and reports the state in no
 * reply.  A press from an unknown state could invert it, so the driver
 * refuses a set until it knows the state (the config "tuner", or a set),
 * then presses only when the state asked for differs, and reads back its
 * own record.  A press on the radio itself makes that record stale.
 * OpenPMR firmware reports the state (pmr171_open), so there the driver
 * reads it before each set and get, and the config is not needed. */
static int pmr171_set_conf(RIG *rig, hamlib_token_t token, const char *val)
{
    pmr171_data_t *p = (pmr171_data_t *)STATE(rig)->priv;

    if (token != TOK_PMR171_TUNER)
    {
        return -RIG_EINVAL;
    }

    if (!strcmp(val, "on") || !strcmp(val, "1"))
    {
        p->tuner = 1;
        p->tuner_known = 1;
    }
    else if (!strcmp(val, "off") || !strcmp(val, "0"))
    {
        p->tuner = 0;
        p->tuner_known = 1;
    }
    else if (!strcmp(val, "unknown"))
    {
        p->tuner_known = 0;
    }
    else
    {
        return -RIG_EINVAL;
    }

    return RIG_OK;
}

static int pmr171_get_conf2(RIG *rig, hamlib_token_t token, char *val,
                            int val_len)
{
    const pmr171_data_t *p = (const pmr171_data_t *)STATE(rig)->priv;

    if (token != TOK_PMR171_TUNER)
    {
        return -RIG_EINVAL;
    }

    snprintf(val, val_len, "%s",
             !p->tuner_known ? "unknown" : p->tuner ? "on" : "off");
    return RIG_OK;
}

static int pmr171_set_func(RIG *rig, vfo_t vfo, setting_t func, int status)
{
    pmr171_data_t *p = (pmr171_data_t *)STATE(rig)->priv;
    unsigned char reply[GUOHE_MAX_FRAME_LENGTH];
    unsigned char d0 = status ? 1 : 0;
    int ret;

    if (func != RIG_FUNC_TUNER)
    {
        rig_debug(RIG_DEBUG_ERR, "%s: unsupported func %s\n", __func__,
                  rig_strfunc(func));
        return -RIG_EINVAL;
    }

    if (p->tuner_bit && (ret = pmr171_read_tuner(rig)) < 0)
    {
        return ret;
    }

    if (!p->tuner_known)
    {
        rig_debug(RIG_DEBUG_ERR, "%s: the radio reports no tuner state and "
                  "TUNER toggles it: set the config tuner=on or tuner=off "
                  "to the state the radio shows first\n", __func__);
        return -RIG_ENAVAIL;
    }

    if (p->tuner == d0)
    {
        return RIG_OK;
    }

    ret = pmr171_transact(rig, 0x21, &d0, 1, reply, sizeof(reply), __func__);

    if (ret < 0)
    {
        return ret;
    }

    p->tuner = d0;
    p->tuner_known = 1;
    return RIG_OK;
}

static int pmr171_get_func(RIG *rig, vfo_t vfo, setting_t func, int *status)
{
    pmr171_data_t *p = (pmr171_data_t *)STATE(rig)->priv;

    if (func != RIG_FUNC_TUNER)
    {
        rig_debug(RIG_DEBUG_ERR, "%s: unsupported func %s\n", __func__,
                  rig_strfunc(func));
        return -RIG_EINVAL;
    }

    if (p->tuner_bit)
    {
        int ret = pmr171_read_tuner(rig);

        if (ret < 0)
        {
            return ret;
        }
    }

    if (!p->tuner_known)
    {
        rig_debug(RIG_DEBUG_WARN, "%s: tuner state not known: set the config tuner\n",
                  __func__);
        return -RIG_ENAVAIL;
    }

    *status = p->tuner;
    return RIG_OK;
}
