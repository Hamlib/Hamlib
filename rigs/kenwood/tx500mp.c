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
 */
#define TX500MP_MODES (RIG_MODE_SSB|RIG_MODE_CW|RIG_MODE_CWR|RIG_MODE_FM|\
                       RIG_MODE_AM|RIG_MODE_PKTUSB)
#define TX500MP_VFO (RIG_VFO_A)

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
 * TX-500MP rig capabilities.
 *
 * Frequency, mode and PTT only.  Levels and functions are left out until
 * they are checked against the radio: the document's ranges differ from the
 * TS-2000's (PC is 010 to 100, for one).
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
    .dcd_type =  RIG_DCD_NONE,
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

    .has_get_func =  RIG_FUNC_NONE,
    .has_set_func =  RIG_FUNC_NONE,
    .has_get_level =  RIG_LEVEL_NONE,
    .has_set_level =  RIG_LEVEL_NONE,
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
    .hamlib_check_rig_caps = HAMLIB_CHECK_RIG_CAPS
};
