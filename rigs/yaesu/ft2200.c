/*
 * hamlib - (C) Frank Singleton 2000-2003
 *          (C) Stephane Fillod 2000-2010
 *
 * ft2200.c - Yaesu FT-2200 CAT backend
 *
 * This shared library provides an API for communicating
 * via serial interface to an FT-2200 using the "CAT" interface.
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
#include <string.h>     /* String function definitions */

#include "hamlib/rig.h"
#include "hamlib/rig_state.h"
#include "iofunc.h"
#include "yaesu.h"
#include "ft2200.h"
#include "misc.h"

enum ft2200_native_cmd_e
{
    FT2200_NATIVE_CAT_LOCK_ON = 0,
    FT2200_NATIVE_CAT_LOCK_OFF,
    FT2200_NATIVE_CAT_PTT_ON,
    FT2200_NATIVE_CAT_PTT_OFF,
    FT2200_NATIVE_CAT_SET_FREQ,
    FT2200_NATIVE_CAT_POWER_LOW,
    FT2200_NATIVE_CAT_POWER_MID,
    FT2200_NATIVE_CAT_POWER_HIGH,
    FT2200_NATIVE_CAT_SET_ENC_ON,
    FT2200_NATIVE_CAT_SET_ENC_DEC_ON,
    FT2200_NATIVE_CAT_SET_ENC_OFF,
    FT2200_NATIVE_CAT_SET_CTCSS_TONE,
    FT2200_NATIVE_SIZE     /* end marker */
};

static int ft2200_init(RIG *rig);
static int ft2200_open(RIG *rig);
static int ft2200_cleanup(RIG *rig);
static int ft2200_close(RIG *rig);
static int ft2200_set_freq(RIG *rig, vfo_t vfo, freq_t freq);
static int ft2200_set_ptt(RIG *rig, vfo_t vfo, ptt_t ptt);
static int ft2200_set_func(RIG *rig, vfo_t vfo, setting_t func, int status);
static int ft2200_set_level(RIG *rig, vfo_t vfo, setting_t level, value_t val);
static int ft2200_set_ctcss_tone(RIG *rig, vfo_t vfo, tone_t tone);

static int ft2200_send_cmd(RIG *rig, int cmd_index);
static int ft2200_send_icmd(RIG *rig, int index, const unsigned char *data);

struct ft2200_priv_data
{
    freq_t freq;
    ptt_t ptt;
    float rfpower;
    setting_t funcs;
    tone_t ctcss_tone;
};

/*
 * Native ft2200 cmd set prototypes. These are READ ONLY as each
 * rig instance will copy from these and modify if required.
 * Complete sequences (1) can be read and used directly as a cmd sequence.
 * Incomplete sequences (0) must be completed with extra parameters
 * (e.g. frequency).
 */
static const yaesu_cmd_set_t ncmd[] =
{
    { 1, { 0x00, 0x00, 0x00, 0x00, 0x80 } }, /* LOCK_ON */
    { 1, { 0x00, 0x00, 0x00, 0x00, 0xF1 } }, /* LOCK_OFF */
    { 1, { 0x00, 0x00, 0x00, 0x01, 0x08 } }, /* PTT_ON */
    { 1, { 0x00, 0x00, 0x00, 0x00, 0x88 } }, /* PTT_OFF */
    { 0, { 0x00, 0x00, 0x00, 0x00, 0x01 } }, /* SET_FREQ */
    { 1, { 0x00, 0x00, 0x00, 0x00, 0x18 } }, /* CMD_POWER_LOW */
    { 1, { 0x00, 0x00, 0x00, 0x00, 0x28 } }, /* CMD_POWER_MID */
    { 1, { 0x00, 0x00, 0x00, 0x00, 0x48 } }, /* CMD_POWER_HIGH */
    { 1, { 0x00, 0x00, 0x00, 0x00, 0x4A } }, /* CMD_SET_ENC_ON */
    { 1, { 0x00, 0x00, 0x00, 0x00, 0x0A } }, /* CMD_SET_ENC_DEC_ON */
    { 1, { 0x00, 0x00, 0x00, 0x00, 0x8A } }, /* CMD_SET_ENC_OFF */
    { 0, { 0x00, 0x00, 0x00, 0x00, 0xFA } }, /* CMD_SET_CTCSS_TONE */
};

static tone_t ft2200_ctcss_list[] =
{
    670, 693, 719, 744, 770, 797, 825, 854, 885, 915, 948, 974, 1000,
    1035, 1072, 1109, 1148, 1188, 1230, 1273, 1318, 1365, 1413, 1462, 1514, 1567,
    1622, 1679, 1738, 1799, 1862, 1928, 2035, 2107, 2181, 2257, 2336, 2418, 2503,
    0,
};

static const unsigned char ft2200_ctcss_codes[] =
{
    0x3F, 0x39, 0x1F, 0x3E, 0x0F, 0x3D, 0x1E, 0x3C, 0x0E, 0x3B, 0x1D, 0x3A, 0x0D,
    0x1C, 0x0C, 0x1B, 0x0B, 0x1A, 0x0A, 0x19, 0x09, 0x18, 0x08, 0x17, 0x07, 0x16,
    0x06, 0x15, 0x05, 0x14, 0x04, 0x13, 0x03, 0x12, 0x02, 0x11, 0x01, 0x10, 0x00,
};

#define FT2200_RX_MODES (RIG_MODE_FM)
#define FT2200_TX_MODES (RIG_MODE_FM)
#define FT2200_FUNC_ALL (RIG_FUNC_TONE | RIG_FUNC_TSQL | RIG_FUNC_LOCK)
#define FT2200_LEVEL_ALL (RIG_LEVEL_RFPOWER)

#define FT2200_VFO (RIG_VFO_MAIN)
#define FT2200_ANT (RIG_ANT_1)

struct rig_caps ft2200_caps =
{
    RIG_MODEL(RIG_MODEL_FT2200),
    .model_name         = "FT-2200",
    .mfg_name           = "Yaesu",
    .version            = "20261224.0",
    .copyright          = "LGPL",
    .status             = RIG_STATUS_STABLE,
    .rig_type           = RIG_TYPE_TRANSCEIVER,
    .ptt_type           = RIG_PTT_RIG,
    .dcd_type           = RIG_DCD_NONE,
    .port_type          = RIG_PORT_SERIAL,
    .serial_rate_min    = 4800,
    .serial_rate_max    = 4800,
    .serial_data_bits   = 8,
    .serial_stop_bits   = 2,
    .serial_parity      = RIG_PARITY_NONE,
    .serial_handshake   = RIG_HANDSHAKE_NONE,
    .write_delay        = FT2200_WRITE_DELAY,
    .post_write_delay   = FT2200_POST_WRITE_DELAY,
    .timeout            = 100,
    .retry              = 0,
    .has_get_func       = RIG_FUNC_NONE,
    .has_set_func       = FT2200_FUNC_ALL,
    .has_get_level      = RIG_LEVEL_NONE,
    .has_set_level      = FT2200_LEVEL_ALL,
    .has_get_parm       = RIG_PARM_NONE,
    .has_set_parm       = RIG_PARM_NONE,
    .level_gran         = {
#define NO_LVL_RFPOWER
#include "level_gran_yaesu.h"
#undef NO_LVL_RFPOWER
        [LVL_RFPOWER] = { .min = { .f = 0.0f }, .max = { .f = 1.0f }, .step = { .f = 0.0f } },
    },
    .parm_gran          = {},
    .ctcss_list         = ft2200_ctcss_list,
    .dcs_list           = NULL,
    .preamp             = { RIG_DBLST_END, },
    .attenuator         = { RIG_DBLST_END, },
    .max_rit            = Hz(0),
    .max_xit            = Hz(0),
    .max_ifshift        = Hz(0),
    .targetable_vfo     = RIG_TARGETABLE_NONE,
    .transceive         = RIG_TRN_OFF,
    .bank_qty           = 0,
    .chan_desc_sz       = 0,
    .chan_list          = { RIG_CHAN_END, },
    .rx_range_list1     = {
        { MHz(110), MHz(180), FT2200_RX_MODES, -1, -1, FT2200_VFO, FT2200_ANT },
        RIG_FRNG_END,
    },
    .tx_range_list1     = {
        { MHz(140), MHz(175), FT2200_TX_MODES, W(5), W(50), FT2200_VFO, FT2200_ANT },
        RIG_FRNG_END,
    },
    .rx_range_list2     = {
        { MHz(110), MHz(180), FT2200_RX_MODES, -1, -1, FT2200_VFO, FT2200_ANT },
        RIG_FRNG_END,
    },
    .tx_range_list2     = {
        { MHz(140), MHz(175), FT2200_TX_MODES, W(5), W(50), FT2200_VFO, FT2200_ANT },
        RIG_FRNG_END,
    },
    .tuning_steps       = {
        { FT2200_RX_MODES, Hz(10) },
        { FT2200_RX_MODES, kHz(5) },
        { FT2200_RX_MODES, kHz(10) },
        { FT2200_RX_MODES, kHz(12.5) },
        { FT2200_RX_MODES, kHz(15) },
        { FT2200_RX_MODES, kHz(20) },
        { FT2200_RX_MODES, kHz(25) },
        { FT2200_RX_MODES, kHz(50) },
        RIG_TS_END,
    },
    .filters            = {
        { FT2200_RX_MODES, kHz(12) },
        RIG_FLT_END,
    },
    .priv               = NULL,
    .rig_init           = ft2200_init,
    .rig_cleanup        = ft2200_cleanup,
    .rig_open           = ft2200_open,
    .rig_close          = ft2200_close,
    .set_freq           = ft2200_set_freq,
    .set_ptt            = ft2200_set_ptt,
    .set_level          = ft2200_set_level,
    .set_func           = ft2200_set_func,
    .set_ctcss_tone     = ft2200_set_ctcss_tone,
    .hamlib_check_rig_caps = HAMLIB_CHECK_RIG_CAPS
};

static int ft2200_init(RIG *rig)
{
    rig_debug(RIG_DEBUG_VERBOSE, "%s called\n", __func__);

    if (!rig)
    {
        return -RIG_EINVAL;
    }

    STATE(rig)->priv = (struct ft2200_priv_data *) calloc(1,
                       sizeof(struct ft2200_priv_data));

    if (!STATE(rig)->priv)
    {
        return -RIG_ENOMEM;
    }

    return RIG_OK;
}

static int ft2200_cleanup(RIG *rig)
{
    rig_debug(RIG_DEBUG_VERBOSE, "%s: called\n", __func__);

    if (!rig)
    {
        return -RIG_EINVAL;
    }

    if (STATE(rig)->priv)
    {
        free(STATE(rig)->priv);
        STATE(rig)->priv = NULL;
    }

    return RIG_OK;
}

static int ft2200_open(RIG *rig)
{
    rig_debug(RIG_DEBUG_VERBOSE, "%s: called\n", __func__);

    if (!rig)
    {
        return -RIG_EINVAL;
    }

    /* Good time to set CAT ON */
    return ft2200_send_cmd(rig, FT2200_NATIVE_CAT_LOCK_OFF);
}

static int ft2200_close(RIG *rig)
{
    rig_debug(RIG_DEBUG_VERBOSE, "%s: called\n", __func__);

    if (!rig)
    {
        return -RIG_EINVAL;
    }

    /* Good time to set CAT OFF */
    return ft2200_send_cmd(rig, FT2200_NATIVE_CAT_LOCK_ON);
}

static int ft2200_set_freq(RIG *rig, vfo_t vfo, freq_t freq)
{
    unsigned char data[YAESU_CMD_LENGTH - 1];
    struct ft2200_priv_data *priv;
    int ret;

    if (!rig || freq < 0)
    {
        return -RIG_EINVAL;
    }

    rig_debug(RIG_DEBUG_VERBOSE, "%s: requested freq = %"PRIfreq" Hz, vfo = %s\n",
              __func__, freq, rig_strvfo(vfo));

    to_bcd_be(data, (unsigned long long)(freq / 10), 8);
    ret = ft2200_send_icmd(rig, FT2200_NATIVE_CAT_SET_FREQ, data);

    if (ret == RIG_OK && STATE(rig)->priv)
    {
        priv = (struct ft2200_priv_data *) STATE(rig)->priv;
        priv->freq = freq;
    }

    return ret;
}

static int ft2200_set_ptt(RIG *rig, vfo_t vfo, ptt_t ptt)
{
    int cmd_index;
    int ret;

    if (!rig)
    {
        return -RIG_EINVAL;
    }

    rig_debug(RIG_DEBUG_VERBOSE, "%s: ptt = %d, vfo = %s\n",
              __func__, ptt, rig_strvfo(vfo));

    switch (ptt)
    {
    case RIG_PTT_ON:
        cmd_index = FT2200_NATIVE_CAT_PTT_ON;
        break;

    case RIG_PTT_OFF:
        cmd_index = FT2200_NATIVE_CAT_PTT_OFF;
        break;

    default:
        return -RIG_EINVAL;
    }

    ret = ft2200_send_cmd(rig, cmd_index);

    if (ret == RIG_OK)
    {
        if (ptt == RIG_PTT_OFF)
        {
            /* Give PTT time to settle before subsequent CAT commands */
            hl_usleep(100 * 1000);
        }

        if (STATE(rig)->priv)
        {
            struct ft2200_priv_data *priv = (struct ft2200_priv_data *) STATE(rig)->priv;
            priv->ptt = ptt;
        }
    }

    return ret;
}

static int ft2200_set_func(RIG *rig, vfo_t vfo, setting_t func, int status)
{
    int cmd_index;
    int ret;

    if (!rig)
    {
        return -RIG_EINVAL;
    }

    rig_debug(RIG_DEBUG_VERBOSE, "%s: func = %s, status = %d, vfo = %s\n",
              __func__, rig_strfunc(func), status, rig_strvfo(vfo));

    switch (func)
    {
    case RIG_FUNC_TONE:
        cmd_index = status ? FT2200_NATIVE_CAT_SET_ENC_ON
                    : FT2200_NATIVE_CAT_SET_ENC_OFF;
        break;

    case RIG_FUNC_TSQL:
        cmd_index = status ? FT2200_NATIVE_CAT_SET_ENC_DEC_ON
                    : FT2200_NATIVE_CAT_SET_ENC_OFF;
        break;

    case RIG_FUNC_LOCK:
        cmd_index = status ? FT2200_NATIVE_CAT_LOCK_ON
                    : FT2200_NATIVE_CAT_LOCK_OFF;
        break;

    default:
        return -RIG_EINVAL;
    }

    ret = ft2200_send_cmd(rig, cmd_index);

    if (ret == RIG_OK && STATE(rig)->priv)
    {
        struct ft2200_priv_data *priv = (struct ft2200_priv_data *) STATE(rig)->priv;

        if (func == RIG_FUNC_TONE || func == RIG_FUNC_TSQL)
        {
            priv->funcs &= ~(RIG_FUNC_TONE | RIG_FUNC_TSQL);
        }

        if (status)
        {
            priv->funcs |= func;
        }
        else
        {
            priv->funcs &= ~func;
        }
    }

    return ret;
}

static int ft2200_set_level(RIG *rig, vfo_t vfo, setting_t level, value_t val)
{
    int cmd_index;
    int ret;

    if (!rig)
    {
        return -RIG_EINVAL;
    }

    rig_debug(RIG_DEBUG_VERBOSE, "%s: level = %s, vfo = %s\n",
              __func__, rig_strlevel(level), rig_strvfo(vfo));

    switch (level)
    {
    case RIG_LEVEL_RFPOWER:
        if (val.f < 0.0f || val.f > 1.0f)
        {
            return -RIG_EINVAL;
        }

        /*
         * FT-2200 has 3 discrete power steps:
         *   Low  (~5 W,  <= 0.15)
         *   Mid  (~10 W, <= 0.60)
         *   High (~50 W, >  0.60)
         */
        if (val.f <= 0.15f)
        {
            cmd_index = FT2200_NATIVE_CAT_POWER_LOW;
        }
        else if (val.f <= 0.60f)
        {
            cmd_index = FT2200_NATIVE_CAT_POWER_MID;
        }
        else
        {
            cmd_index = FT2200_NATIVE_CAT_POWER_HIGH;
        }

        break;

    default:
        return -RIG_EINVAL;
    }

    ret = ft2200_send_cmd(rig, cmd_index);

    if (ret == RIG_OK && STATE(rig)->priv)
    {
        struct ft2200_priv_data *priv = (struct ft2200_priv_data *) STATE(rig)->priv;
        priv->rfpower = val.f;
    }

    return ret;
}

static int ft2200_set_ctcss_tone(RIG *rig, vfo_t vfo, tone_t tone)
{
    unsigned char data[YAESU_CMD_LENGTH - 1] = { 0x00, 0x00, 0x00, 0x00 };
    int i;
    int ret;

    if (!rig)
    {
        return -RIG_EINVAL;
    }

    rig_debug(RIG_DEBUG_VERBOSE, "%s: tone = %u.%u Hz, vfo = %s\n",
              __func__, tone / 10, tone % 10, rig_strvfo(vfo));

    for (i = 0; ft2200_ctcss_list[i] != 0; i++)
    {
        if (ft2200_ctcss_list[i] == tone)
        {
            data[0] = ft2200_ctcss_codes[i];
            ret = ft2200_send_icmd(rig, FT2200_NATIVE_CAT_SET_CTCSS_TONE, data);

            if (ret == RIG_OK && STATE(rig)->priv)
            {
                struct ft2200_priv_data *priv = (struct ft2200_priv_data *) STATE(rig)->priv;
                priv->ctcss_tone = tone;
            }

            return ret;
        }
    }

    return -RIG_EINVAL;
}

/* Send complete 5-byte command sequences */
static int ft2200_send_cmd(RIG *rig, int cmd_index)
{
    if (!rig || cmd_index < 0 || cmd_index >= FT2200_NATIVE_SIZE)
    {
        return -RIG_EINVAL;
    }

    if (!ncmd[cmd_index].ncomp)
    {
        rig_debug(RIG_DEBUG_VERBOSE, "%s: attempt to send incomplete sequence\n",
                  __func__);
        return -RIG_EINVAL;
    }

    return write_block(RIGPORT(rig), ncmd[cmd_index].nseq, YAESU_CMD_LENGTH);
}

/* Send incomplete 5-byte command sequences with 4-byte payload data */
static int ft2200_send_icmd(RIG *rig, int index, const unsigned char *data)
{
    unsigned char cmd[YAESU_CMD_LENGTH];

    rig_debug(RIG_DEBUG_VERBOSE, "%s: called\n", __func__);

    if (!rig || !data || index < 0 || index >= FT2200_NATIVE_SIZE)
    {
        return -RIG_EINVAL;
    }

    if (ncmd[index].ncomp == 1)
    {
        rig_debug(RIG_DEBUG_VERBOSE, "%s: Complete sequence\n", __func__);
        return -RIG_EINTERNAL;
    }

    memcpy(cmd, data, YAESU_CMD_LENGTH - 1);
    cmd[YAESU_CMD_LENGTH - 1] = ncmd[index].nseq[YAESU_CMD_LENGTH - 1];

    return write_block(RIGPORT(rig), cmd, YAESU_CMD_LENGTH);
}
