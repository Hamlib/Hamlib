/*
 *  Hamlib SmartSDR slices: split, VFO selection and VFO operations
 *  Copyright (c) 2026 by Mikael Nousiainen OH3BHX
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
/* SPDX-License-Identifier: LGPL-2.1-or-later */

/* A SmartSDR slice is a complete receiver with one frequency, and the radio */
/* owns as many as eight of them independently of any client. Hamlib expects */
/* two VFOs and one rig. This file reconciles the two: which slice this rig  */
/* drives, which one holds the transmitter, and how to make one appear when  */
/* Hamlib asks for something the radio has no slice for.                     */

#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "hamlib/rig.h"
#include "hamlib/rig_state.h"
#include "misc.h"
#include "cache.h"
#include "smartsdr_priv.h"
#include "smartsdr_props.h"
#include "smartsdr_rig.h"
#include "smartsdr_session.h"
#include "smartsdr_slice.h"


static void forget_slice(struct smartsdr_priv_data *priv, int slice)
{
    uint64_t next = priv->slices[slice].incarnation + 1;
    memset(&priv->slices[slice], 0, sizeof(priv->slices[slice]));
    priv->slices[slice].incarnation = next;
    if (priv->split_created_slice == slice)
    {
        priv->split_created_slice = -1;
    }
    if (priv->selected_sub == slice || priv->slicenum == slice)
    {
        priv->selected_sub = -1;
    }
    if (priv->split_tx_slice == slice || priv->slicenum == slice)
    {
        priv->split_tx_slice = -1;
    }
    if (priv->slicenum == slice)
    {
        smartsdr_props_clear_slice(priv);
        priv->slice_pan_id = 0;
        priv->slice_waterfall_id = 0;
    }
    if (priv->opened_slice == slice)
    {
        priv->opened_slice = -1;
    }
}

/* The TX flag and its owner may arrive in separate status lines. The last
 * selection for that station wins regardless of when each owner is learned. */
static void reconcile_tx_owner(struct smartsdr_priv_data *priv, int slice)
{
    uint32_t owner = priv->slices[slice].client_handle;
    int i, newest = slice;

    if (owner)
    {
        for (i = 0; i < SMARTSDR_MAX_SLICES; i++)
        {
            if (i != slice && priv->slices[i].client_handle == owner)
            {
                if (priv->slices[i].tx_order > priv->slices[newest].tx_order)
                {
                    priv->slices[newest].tx_order = 0;
                    newest = i;
                }
                else
                {
                    priv->slices[i].tx_order = 0;
                }
            }
        }
    }
    if (smartsdr_main_slice_bound(priv)
            && (newest == priv->slicenum
                || (owner && priv->slices[priv->slicenum].client_handle == owner)))
    {
        priv->props[SMARTSDR_P_TX].ival = (newest == priv->slicenum);
        priv->props[SMARTSDR_P_TX].seen = 1;
    }
}

static void note_tx_slice(struct smartsdr_priv_data *priv, int slice)
{
    priv->slices[slice].tx_order = ++priv->tx_order;
    reconcile_tx_owner(priv, slice);
}


void smartsdr_slice_info_absorb(struct smartsdr_priv_data *priv, int slicenum,
                                const char *line)
{
    const char *v;
    long l;
    double d;
    int owner_changed = 0;

    if (priv == NULL || line == NULL
            || slicenum < 0 || slicenum >= SMARTSDR_MAX_SLICES)
    {
        return;
    }

    v = smartsdr_status_find(line, "client_handle");
    if (v)
    {
        char *end;
        unsigned long long handle = strtoull(v, &end, 0);
        if (end != v && handle <= UINT32_MAX
                && (*end == ' ' || *end == '\0' || *end == '\r' || *end == '\n'))
        {
            if (priv->slices[slicenum].client_handle
                    && priv->slices[slicenum].client_handle != (uint32_t)handle)
            {
                forget_slice(priv, slicenum);
            }
            if (!priv->slices[slicenum].client_handle && handle)
            {
                priv->slices[slicenum].client_handle = (uint32_t)handle;
                owner_changed = 1;
            }
        }
    }

    if (smartsdr_status_as_long(smartsdr_status_find(line, "in_use"), &l))
    {
        if (!l)
        {
            forget_slice(priv, slicenum);
            return;
        }
        priv->slices[slicenum].in_use = 1;
    }

    if (smartsdr_status_as_long(smartsdr_status_find(line, "tx"), &l))
    {
        if (l)
        {
            note_tx_slice(priv, slicenum);
        }
        else
        {
            priv->slices[slicenum].tx_order = 0;
        }
    }
    else if (owner_changed && priv->slices[slicenum].tx_order)
    {
        reconcile_tx_owner(priv, slicenum);
    }

    if (smartsdr_status_as_double(smartsdr_status_find(line, "RF_frequency"), &d))
    {
        priv->slices[slicenum].freq_hz = d * 1e6;
    }

    if (smartsdr_status_as_long(smartsdr_status_find(line, "active"), &l))
    {
        priv->slices[slicenum].active = (uint8_t)(l != 0);
    }

    if (smartsdr_status_as_long(smartsdr_status_find(line, "filter_lo"), &l))
    {
        priv->slices[slicenum].filter_lo = (int)l;
    }

    if (smartsdr_status_as_long(smartsdr_status_find(line, "filter_hi"), &l))
    {
        priv->slices[slicenum].filter_hi = (int)l;
    }

    v = smartsdr_status_find(line, "mode");

    if (v != NULL)
    {
        char name[24];
        size_t n = 0;
        rmode_t m;

        while (v[n] != '\0' && v[n] != ' ' && v[n] != '\n'
                && n + 1 < sizeof(name))
        {
            name[n] = v[n];
            n++;
        }

        name[n] = '\0';

        if (smartsdr_parse_mode_status_value(name, &m) == 0)
        {
            priv->slices[slicenum].mode = m;
            priv->slices[slicenum].mode_seen = 1;
        }
    }
}


static int main_owned_by_client(const struct smartsdr_priv_data *priv)
{
    return smartsdr_main_slice_bound(priv) && priv->client_handle
           && priv->slices[priv->slicenum].client_handle == priv->client_handle;
}


int smartsdr_tx_slice(const struct smartsdr_priv_data *priv)
{
    int i;

    /* Each GUI client can have its own active TX slice at login. It only
     * implies split when this client also owns the receive slice. */
    if (!main_owned_by_client(priv))
    {
        return -1;
    }

    for (i = 0; i < SMARTSDR_MAX_SLICES; i++)
    {
        if (priv->slices[i].in_use && priv->slices[i].tx_order
                && priv->slices[i].client_handle == priv->client_handle)
        {
            return i;
        }
    }

    return -1;
}


int smartsdr_effective_tx_slice(const struct smartsdr_priv_data *priv)
{
    int own = smartsdr_own_split_slice(priv);
    return own >= 0 ? own : smartsdr_tx_slice(priv);
}


/* Hamlib addresses two VFOs; this radio has one receiver per slice. Main is
 * the slice this rig is bound to, Sub is the transmit slice. A/B are accepted
 * as aliases because vfo_fixup rewrites them into the Main family only when
 * the current VFO is already Main-ish, so the backend cannot rely on it. */
int smartsdr_vfo_is_sub(vfo_t vfo)
{
    switch (vfo)
    {
    case RIG_VFO_SUB:
    case RIG_VFO_SUB_A:
    case RIG_VFO_B:
    case RIG_VFO_MAIN_B:
    case RIG_VFO_TX:
        return 1;

    case RIG_VFO_MAIN:
    case RIG_VFO_MAIN_A:
    case RIG_VFO_A:
    case RIG_VFO_CURR:
    case RIG_VFO_NONE:
        return 0;

    default:
        return -1;
    }
}


/* The slice behind the Sub VFO. With create, one is made when neither the
 * override nor tx=1 gives a usable slice; without it, an absent slice is
 * reported unavailable rather than quietly conjured by a read. */
int smartsdr_sub_slice(RIG *rig, int create)
{
    struct smartsdr_priv_data *priv = (struct smartsdr_priv_data *)STATE(rig)->priv;
    int slice;

    smartsdr_state_lock(priv);
    slice = smartsdr_effective_tx_slice(priv);

    if (slice == priv->slicenum)
    {
        slice = -1;
    }

    smartsdr_state_unlock(priv);

    if (slice >= 0 || !create)
    {
        return slice;
    }

    if (smartsdr_create_split_slice(rig) != RIG_OK)
    {
        return -1;
    }

    smartsdr_state_lock(priv);
    slice = smartsdr_effective_tx_slice(priv);
    smartsdr_state_unlock(priv);

    return slice;
}


/* The classic operating values, derived from the tracked properties so there
 * is one place where radio status becomes rig state. */
freq_t smartsdr_slice_freq(const struct smartsdr_priv_data *priv)
{
    /* The radio reports RF_frequency in MHz. */
    return (freq_t)(priv->props[SMARTSDR_P_RF_FREQUENCY].dval * 1e6);
}


void smartsdr_slice_set_freq(struct smartsdr_priv_data *priv, freq_t hz)
{
    priv->props[SMARTSDR_P_RF_FREQUENCY].dval = (double)hz / 1e6;
    priv->props[SMARTSDR_P_RF_FREQUENCY].ival = (int)((double)hz / 1e6);
    priv->props[SMARTSDR_P_RF_FREQUENCY].seen = 1;
    priv->props[SMARTSDR_P_RF_FREQUENCY].stamp_ms = smartsdr_now_ms();
}


rmode_t smartsdr_slice_mode(const struct smartsdr_priv_data *priv)
{
    rmode_t mode = RIG_MODE_NONE;

    if (priv->props[SMARTSDR_P_MODE].seen
            && smartsdr_parse_mode_status_value(priv->props[SMARTSDR_P_MODE].sval,
                                                &mode) == 0)
    {
        return mode;
    }

    return RIG_MODE_NONE;
}


pbwidth_t smartsdr_slice_width(const struct smartsdr_priv_data *priv)
{
    /* The radio reports the passband as filter edges relative to the carrier,
     * and both are negative for the lower-sideband modes, so the width is the
     * span rather than the upper edge. */
    return (pbwidth_t)(priv->props[SMARTSDR_P_FILTER_HI].ival
                       - priv->props[SMARTSDR_P_FILTER_LO].ival);
}


int smartsdr_own_split_slice(const struct smartsdr_priv_data *priv)
{
    if (priv->split_tx_slice >= 0
            && priv->split_tx_slice < SMARTSDR_MAX_SLICES
            && priv->split_tx_slice != priv->slicenum
            && (priv->split_tx_slice == priv->split_slice_override
                || priv->slices[priv->split_tx_slice].in_use))
    {
        return priv->split_tx_slice;
    }

    return -1;
}


int smartsdr_main_slice_bound(const struct smartsdr_priv_data *priv)
{
    if (priv->slicenum < 0 || priv->slicenum >= SMARTSDR_MAX_SLICES)
    {
        return 0;
    }

    return priv->slices[priv->slicenum].in_use;
}


int smartsdr_ptt_slice(const struct smartsdr_priv_data *priv)
{
    int split = smartsdr_own_split_slice(priv);

    if (split >= 0)
    {
        return split;
    }

    return smartsdr_main_slice_bound(priv) ? priv->slicenum : -1;
}


/* Transmitting counts for this rig when its own or selected split slice holds TX. */
int smartsdr_slice_ptt(const struct smartsdr_priv_data *priv)
{
    int split_slice = smartsdr_own_split_slice(priv);
    int ours = priv->props[SMARTSDR_P_TX].seen
               && priv->props[SMARTSDR_P_TX].ival != 0;

    if (!ours && split_slice >= 0 && split_slice < SMARTSDR_MAX_SLICES)
    {
        ours = priv->slices[split_slice].tx_order != 0;
    }

    if (!ours)
    {
        return 0;
    }

    return strcmp(priv->props[SMARTSDR_P_STATE].sval, "TRANSMITTING") == 0;
}


int smartsdr_slice_holds_tx(const struct smartsdr_priv_data *priv, int slice)
{
    if (slice < 0 || slice >= SMARTSDR_MAX_SLICES)
    {
        return 0;
    }

    /* This rig's own slice is tracked in its properties; the others only in
     * the slice table. */
    if (slice == priv->slicenum && smartsdr_main_slice_bound(priv)
            && priv->props[SMARTSDR_P_TX].seen)
    {
        return priv->props[SMARTSDR_P_TX].ival != 0;
    }

    return priv->slices[slice].tx_order != 0;
}


/* ------------------------------------------------------------------ */
/* Split                                                               */
/* ------------------------------------------------------------------ */

/* SmartSDR has no second VFO. A slice is a complete receiver with one
 * frequency, and each station selects one slice for TX. Split is therefore
 * "the transmit slice is not the one I am receiving on", and setting it up
 * can mean creating a second slice -- which is what the radio's own SPLIT button
 * does. */


/* Ask the radio for a new slice and return its number, or negative on failure.
 * A frequency has to be supplied: a bare "slice create" reports success with an
 * empty body and no slice number, which is useless and, read naively, would
 * name slice 0. The radio picks the index itself -- it cannot be requested. */
int smartsdr_slice_create(RIG *rig, double freq_hz, const char *ant,
                          const char *mode)
{
    char cmd[128];
    char resp[SMARTSDR_RESP_LEN];
    const char *body;
    char *end = NULL;
    long created = -1;
    int retval;

    snprintf(cmd, sizeof(cmd), "slice create freq=%.6f ant=%s mode=%s",
             freq_hz / 1e6, ant, mode);
    retval = smartsdr_transaction_resp(rig, cmd, resp, sizeof(resp));

    if (retval != RIG_OK)
    {
        return retval;
    }

    /* The R-line body is the new slice number. An empty body must not be read
     * as slice 0, or turning split off would remove the operator's own slice. */
    body = strrchr(resp, '|');

    if (body != NULL)
    {
        created = strtol(body + 1, &end, 10);

        if (end == body + 1)
        {
            created = -1;
        }
    }

    if (created < 0 || created >= SMARTSDR_MAX_SLICES)
    {
        rig_debug(RIG_DEBUG_ERR,
                  "%s: slice create gave no usable id (resp=\"%s\")\n",
                  __func__, resp);
        return -RIG_EPROTO;
    }

    return (int)created;
}


static int remove_owned_slice(RIG *rig, int *owned)
{
    struct smartsdr_priv_data *priv = (struct smartsdr_priv_data *)STATE(rig)->priv;
    char cmd[64];
    int slice, retval;

    smartsdr_state_lock(priv);
    slice = *owned;
    smartsdr_state_unlock(priv);
    if (slice < 0)
    {
        return RIG_OK;
    }

    snprintf(cmd, sizeof(cmd), "slice remove %d", slice);
    retval = smartsdr_transaction_resp(rig, cmd, NULL, 0);
    smartsdr_state_lock(priv);
    if (retval == RIG_OK && *owned == slice)
    {
        forget_slice(priv, slice);
    }
    smartsdr_state_unlock(priv);
    return retval;
}


struct split_settings
{
    freq_t freq;
    rmode_t mode;
    pbwidth_t width;
};

static int configure_split_slice(RIG *rig, int slice, const struct split_settings *settings);


static int create_split_slice(RIG *rig, const struct split_settings *settings)
{
    struct smartsdr_priv_data *priv = (struct smartsdr_priv_data *)STATE(rig)->priv;
    char cmd[128];
    char ant[sizeof(priv->props[0].sval)];
    char txant[sizeof(priv->props[0].sval)] = "";
    char mode[sizeof(priv->props[0].sval)];
    freq_t freq;
    int created, main_slice;
    int have_txant = 0, newly_created = 0, valid;
    uint64_t created_incarnation = 0, main_incarnation;
    int retval;

    smartsdr_state_lock(priv);
    if (!smartsdr_main_slice_bound(priv))
    {
        smartsdr_state_unlock(priv);
        return -RIG_ENAVAIL;
    }
    created = priv->split_created_slice;
    main_slice = priv->slicenum;
    main_incarnation = priv->slices[main_slice].incarnation;
    if (created >= 0)
    {
        created_incarnation = priv->slices[created].incarnation;
    }
    freq = smartsdr_slice_freq(priv);
    snprintf(ant, sizeof(ant), "%s", priv->props[SMARTSDR_P_RXANT].seen
             ? priv->props[SMARTSDR_P_RXANT].sval : "ANT1");
    if (smartsdr_prop_valid(priv, SMARTSDR_P_TXANT)
            && priv->props[SMARTSDR_P_TXANT].sval[0] != '\0')
    {
        snprintf(txant, sizeof(txant), "%s", priv->props[SMARTSDR_P_TXANT].sval);
        have_txant = 1;
    }
    snprintf(mode, sizeof(mode), "%s", priv->props[SMARTSDR_P_MODE].seen
             ? priv->props[SMARTSDR_P_MODE].sval : "USB");
    smartsdr_state_unlock(priv);

    if (created < 0)
    {
        created = smartsdr_slice_create(rig, (double)freq, ant, mode);
        if (created < 0)
        {
            return created;
        }
        if (created == main_slice)
        {
            return -RIG_EPROTO;
        }

        smartsdr_state_lock(priv);
        priv->split_created_slice = created;
        priv->slices[created].in_use = 1;
        priv->slices[created].client_handle = priv->client_handle;
        priv->slices[created].freq_hz = (double)freq;
        created_incarnation = priv->slices[created].incarnation;
        smartsdr_state_unlock(priv);
        newly_created = 1;
    }

    if (newly_created && have_txant)
    {
        if (smartsdr_prop_build_set_cmd(SMARTSDR_P_TXANT, created, txant,
                                        cmd, sizeof(cmd)) < 0)
        {
            (void)remove_owned_slice(rig, &priv->split_created_slice);
            return -RIG_EINVAL;
        }

        retval = smartsdr_transaction_resp(rig, cmd, NULL, 0);
        if (retval != RIG_OK)
        {
            (void)remove_owned_slice(rig, &priv->split_created_slice);
            return retval;
        }
    }

    /* Keep the original transmitter until the radio accepts the request. */
    if (settings)
    {
        retval = configure_split_slice(rig, created, settings);
        if (retval != RIG_OK)
        {
            if (newly_created)
            {
                (void)remove_owned_slice(rig, &priv->split_created_slice);
            }
            return retval;
        }
    }

    smartsdr_state_lock(priv);
    valid = priv->split_created_slice == created
            && priv->slices[created].incarnation == created_incarnation
            && priv->slices[main_slice].incarnation == main_incarnation;
    smartsdr_state_unlock(priv);
    if (!valid)
    {
        (void)remove_owned_slice(rig, &priv->split_created_slice);
        return -RIG_ENAVAIL;
    }

    snprintf(cmd, sizeof(cmd), "slice set %d tx=1", created);
    retval = smartsdr_transaction_resp(rig, cmd, NULL, 0);
    if (retval != RIG_OK)
    {
        (void)remove_owned_slice(rig, &priv->split_created_slice);
        return retval;
    }

    /* Creating a slice can make it active. Keep current-frequency reads on Main. */
    snprintf(cmd, sizeof(cmd), "slice set %d active=1", main_slice);
    retval = smartsdr_transaction_resp(rig, cmd, NULL, 0);
    smartsdr_state_lock(priv);
    if (priv->split_created_slice != created
            || priv->slices[created].incarnation != created_incarnation
            || priv->slices[main_slice].incarnation != main_incarnation)
    {
        retval = -RIG_ENAVAIL;
    }
    if (retval == RIG_OK)
    {
        priv->slices[created].active = 0;
        priv->slices[main_slice].active = 1;
        note_tx_slice(priv, created);
        priv->split_tx_slice = created;
        priv->selected_sub = -1;
    }
    smartsdr_state_unlock(priv);

    if (retval != RIG_OK)
    {
        if (retval != -RIG_ENAVAIL)
        {
            snprintf(cmd, sizeof(cmd), "slice set %d tx=1", main_slice);
            (void)smartsdr_transaction_resp(rig, cmd, NULL, 0);
        }
        (void)remove_owned_slice(rig, &priv->split_created_slice);
    }
    return retval;
}


int smartsdr_create_split_slice(RIG *rig)
{
    struct smartsdr_priv_data *priv = (struct smartsdr_priv_data *)STATE(rig)->priv;
    int retval;

    pthread_mutex_lock(&priv->split_mutex);
    retval = priv->session_lost ? -RIG_EIO : create_split_slice(rig, NULL);
    pthread_mutex_unlock(&priv->split_mutex);
    return retval;
}


/* Default state for a slice created because the configured one was absent.
 * A frequency is required (see smartsdr_slice_create), and nothing is known
 * about the operator's setup at this point, so these are plain defaults the
 * application is expected to change immediately. */
#define SMARTSDR_NEW_SLICE_HZ    14100000.0
#define SMARTSDR_NEW_SLICE_ANT   "ANT1"
#define SMARTSDR_NEW_SLICE_MODE  "USB"

/* Make sure the slice this rig is bound to actually exists. Slices come and go
 * on the radio, and a rig addressing one that is not there accepts every
 * command and does nothing, which is the failure this guards against. */
int smartsdr_ensure_slice(RIG *rig)
{
    struct smartsdr_priv_data *priv = (struct smartsdr_priv_data *)STATE(rig)->priv;
    int created;
    int in_use;

    smartsdr_state_lock(priv);
    in_use = priv->slices[priv->slicenum].in_use;
    smartsdr_state_unlock(priv);

    if (in_use)
    {
        return RIG_OK;
    }

    if (priv->slice_missing_fails)
    {
        rig_debug(RIG_DEBUG_ERR, "%s: slice %c does not exist on the radio\n",
                  __func__, 'A' + priv->slicenum);
        return -RIG_ENAVAIL;
    }

    created = smartsdr_slice_create(rig, SMARTSDR_NEW_SLICE_HZ,
                                    SMARTSDR_NEW_SLICE_ANT,
                                    SMARTSDR_NEW_SLICE_MODE);

    if (created < 0)
    {
        /* The radio limits how many slices may exist, so being refused here is
         * an ordinary outcome rather than a protocol error. */
        rig_debug(RIG_DEBUG_ERR, "%s: could not create a slice for %c\n",
                  __func__, 'A' + priv->slicenum);
        return -RIG_ENAVAIL;
    }

    smartsdr_state_lock(priv);
    priv->slices[created].in_use = 1;
    priv->slices[created].client_handle = priv->client_handle;
    priv->opened_slice = created;
    if (created == priv->slicenum)
    {
        smartsdr_state_unlock(priv);
        return RIG_OK;
    }

    /* Never substitute another receiver for a named slice. */
    if (priv->slice_explicit)
    {
        smartsdr_state_unlock(priv);
        (void)remove_owned_slice(rig, &priv->opened_slice);
        rig_debug(RIG_DEBUG_ERR,
                  "%s: slice %c does not exist and the radio gave %c instead\n",
                  __func__, 'A' + priv->slicenum, 'A' + created);
        return -RIG_ENAVAIL;
    }

    rig_debug(RIG_DEBUG_WARN, "%s: no slice was named, using %c\n", __func__,
              'A' + created);
    priv->slicenum = created;
    smartsdr_state_unlock(priv);
    return RIG_OK;
}


/* Remove a slice created because the configured one was absent. One that was
 * already on the radio is left alone. */
void smartsdr_release_opened_slice(RIG *rig)
{
    struct smartsdr_priv_data *priv = (struct smartsdr_priv_data *)STATE(rig)->priv;
    pthread_mutex_lock(&priv->split_mutex);
    if (!priv->session_lost)
    {
        (void)remove_owned_slice(rig, &priv->split_created_slice);
        (void)remove_owned_slice(rig, &priv->opened_slice);
    }
    pthread_mutex_unlock(&priv->split_mutex);
}


int smartsdr_get_split_vfo(RIG *rig, vfo_t vfo, split_t *split, vfo_t *tx_vfo)
{
    struct smartsdr_priv_data *priv = (struct smartsdr_priv_data *)STATE(rig)->priv;
    int tx_slice;

    ENTERFUNC;

    smartsdr_state_lock(priv);
    tx_slice = smartsdr_effective_tx_slice(priv);
    *split = (tx_slice >= 0 && tx_slice != priv->slicenum)
             ? RIG_SPLIT_ON : RIG_SPLIT_OFF;
    smartsdr_state_unlock(priv);

    *tx_vfo = (*split == RIG_SPLIT_ON) ? RIG_VFO_SUB : RIG_VFO_MAIN;

    RETURNFUNC(RIG_OK);
}


int smartsdr_get_split_freq(RIG *rig, vfo_t vfo, freq_t *tx_freq)
{
    struct smartsdr_priv_data *priv = (struct smartsdr_priv_data *)STATE(rig)->priv;
    int tx_slice;

    ENTERFUNC;

    smartsdr_state_lock(priv);
    tx_slice = smartsdr_effective_tx_slice(priv);

    if (tx_slice < 0 || tx_slice == priv->slicenum)
    {
        smartsdr_state_unlock(priv);
        RETURNFUNC(-RIG_ENAVAIL);
    }

    *tx_freq = (freq_t)priv->slices[tx_slice].freq_hz;
    smartsdr_state_unlock(priv);

    RETURNFUNC(RIG_OK);
}


/* A frequency the rig can receive. The radio refuses one it cannot tune, but
 * not before acting on it: "slice tune 0 0.000000" is refused as malformed
 * and still moves the slice. */
int smartsdr_freq_in_range(RIG *rig, freq_t freq)
{
    return rig_get_range(rig->caps->rx_range_list1, freq, RIG_MODE_ALL)
           != NULL;
}


static int tune_slice(RIG *rig, int tx_slice, freq_t tx_freq, uint64_t incarnation)
{
    struct smartsdr_priv_data *priv = (struct smartsdr_priv_data *)STATE(rig)->priv;
    char cmd[96];
    int retval;

    snprintf(cmd, sizeof(cmd), "slice tune %d %.6f autopan=1", tx_slice,
             (double)tx_freq / 1e6);
    retval = smartsdr_transaction_resp(rig, cmd, NULL, 0);

    if (retval == RIG_OK)
    {
        smartsdr_state_lock(priv);
        if (priv->slices[tx_slice].incarnation == incarnation)
        {
            priv->slices[tx_slice].freq_hz = (double)tx_freq;
        }
        else
        {
            retval = -RIG_ENAVAIL;
        }
        smartsdr_state_unlock(priv);
    }

    return retval;
}


int smartsdr_set_split_freq(RIG *rig, vfo_t vfo, freq_t tx_freq)
{
    struct smartsdr_priv_data *priv = (struct smartsdr_priv_data *)STATE(rig)->priv;
    int slice;
    uint64_t incarnation;

    ENTERFUNC;
    if (!smartsdr_freq_in_range(rig, tx_freq))
    {
        RETURNFUNC(-RIG_EINVAL);
    }
    smartsdr_state_lock(priv);
    slice = smartsdr_effective_tx_slice(priv);
    if (slice < 0 || slice == priv->slicenum)
    {
        smartsdr_state_unlock(priv);
        RETURNFUNC(-RIG_ENAVAIL);
    }
    incarnation = priv->slices[slice].incarnation;
    smartsdr_state_unlock(priv);
    RETURNFUNC(tune_slice(rig, slice, tx_freq, incarnation));
}


static int set_split(RIG *rig, split_t split)
{
    struct smartsdr_priv_data *priv = (struct smartsdr_priv_data *)STATE(rig)->priv;
    char cmd[64];
    int tx_slice, retval;

    if (split == RIG_SPLIT_OFF)
    {
        int main_slice;

        smartsdr_state_lock(priv);
        if (!smartsdr_main_slice_bound(priv))
        {
            smartsdr_state_unlock(priv);
            return -RIG_ENAVAIL;
        }
        main_slice = priv->slicenum;
        smartsdr_state_unlock(priv);

        snprintf(cmd, sizeof(cmd), "slice set %d tx=1", main_slice);
        retval = smartsdr_transaction_resp(rig, cmd, NULL, 0);
        if (retval != RIG_OK)
        {
            return retval;
        }
        smartsdr_state_lock(priv);
        if (smartsdr_main_slice_bound(priv) && priv->slicenum == main_slice)
        {
            note_tx_slice(priv, main_slice);
        }
        priv->split_tx_slice = -1;
        priv->selected_sub = -1;
        smartsdr_state_unlock(priv);
        return remove_owned_slice(rig, &priv->split_created_slice);
    }

    smartsdr_state_lock(priv);
    tx_slice = priv->split_slice_override >= 0
               ? priv->split_slice_override : smartsdr_effective_tx_slice(priv);
    if (tx_slice >= 0 && tx_slice != priv->slicenum)
    {
        priv->split_tx_slice = tx_slice;
        smartsdr_state_unlock(priv);
        return RIG_OK;
    }
    smartsdr_state_unlock(priv);
    return create_split_slice(rig, NULL);
}


int smartsdr_set_split_vfo(RIG *rig, vfo_t vfo, split_t split, vfo_t tx_vfo)
{
    struct smartsdr_priv_data *priv = (struct smartsdr_priv_data *)STATE(rig)->priv;
    int retval;
    ENTERFUNC;

    pthread_mutex_lock(&priv->split_mutex);
    retval = priv->session_lost ? -RIG_EIO : set_split(rig, split);
    pthread_mutex_unlock(&priv->split_mutex);
    RETURNFUNC(retval);
}


/* ------------------------------------------------------------------ */
/* VFO selection                                                        */
/* ------------------------------------------------------------------ */

int smartsdr_set_vfo(RIG *rig, vfo_t vfo)
{
    struct smartsdr_priv_data *priv = (struct smartsdr_priv_data *)STATE(rig)->priv;
    int is_sub = smartsdr_vfo_is_sub(vfo);
    char cmd[64];
    int slice, main_slice, retval;
    uint64_t incarnation, main_incarnation;

    ENTERFUNC;

    if (is_sub < 0)
    {
        RETURNFUNC(-RIG_EINVAL);
    }

    slice = is_sub ? smartsdr_sub_slice(rig, 1) : -1;
    smartsdr_state_lock(priv);
    main_slice = priv->slicenum;
    if (!is_sub)
    {
        slice = main_slice;
    }
    if (!smartsdr_main_slice_bound(priv) || slice < 0
            || (is_sub && slice != smartsdr_effective_tx_slice(priv)))
    {
        smartsdr_state_unlock(priv);
        RETURNFUNC(-RIG_ENAVAIL);
    }
    incarnation = priv->slices[slice].incarnation;
    main_incarnation = priv->slices[main_slice].incarnation;
    smartsdr_state_unlock(priv);
    snprintf(cmd, sizeof(cmd), "slice set %d active=1", slice);
    retval = smartsdr_transaction_resp(rig, cmd, NULL, 0);
    if (retval == RIG_OK)
    {
        smartsdr_state_lock(priv);
        if (priv->slicenum == main_slice && priv->slices[slice].incarnation == incarnation
                && priv->slices[main_slice].incarnation == main_incarnation)
        {
            priv->selected_sub = is_sub ? slice : -1;
        }
        else
        {
            retval = -RIG_ENAVAIL;
        }
        smartsdr_state_unlock(priv);
    }
    RETURNFUNC(retval);
}


int smartsdr_get_vfo(RIG *rig, vfo_t *vfo)
{
    struct smartsdr_priv_data *priv = (struct smartsdr_priv_data *)STATE(rig)->priv;
    int sub;

    ENTERFUNC;

    smartsdr_state_lock(priv);
    sub = smartsdr_effective_tx_slice(priv);
    /* Both stations can report active=1 simultaneously. */
    *vfo = (sub >= 0 && sub != priv->slicenum
            && (main_owned_by_client(priv) ? priv->slices[sub].active
                : priv->selected_sub == sub)) ? RIG_VFO_SUB : RIG_VFO_MAIN;
    smartsdr_state_unlock(priv);

    RETURNFUNC(RIG_OK);
}


/* ------------------------------------------------------------------ */
/* Split mode                                                          */
/* ------------------------------------------------------------------ */

static int configure_split_slice(RIG *rig, int slice, const struct split_settings *settings)
{
    struct smartsdr_priv_data *priv = (struct smartsdr_priv_data *)STATE(rig)->priv;
    char cmd[96];
    rmode_t mode = settings->mode;
    pbwidth_t width = settings->width;
    const char *name = smartsdr_mode_name(mode);
    int retval;
    uint64_t incarnation;

    smartsdr_state_lock(priv);
    incarnation = priv->slices[slice].incarnation;
    smartsdr_state_unlock(priv);

    if (settings->freq)
    {
        retval = tune_slice(rig, slice, settings->freq, incarnation);
        if (retval != RIG_OK)
        {
            return retval;
        }
    }

    snprintf(cmd, sizeof(cmd), "slice set %d mode=%s", slice, name);
    retval = smartsdr_transaction_resp(rig, cmd, NULL, 0);

    if (retval != RIG_OK)
    {
        return retval;
    }

    /* Only this rig's own slice has its properties tracked from status, so
     * record what the transmit slice accepted, as prop_set does for ours. */
    smartsdr_state_lock(priv);
    if (priv->slices[slice].incarnation != incarnation)
    {
        smartsdr_state_unlock(priv);
        return -RIG_ENAVAIL;
    }
    priv->slices[slice].mode = mode;
    priv->slices[slice].mode_seen = 1;
    smartsdr_state_unlock(priv);

    if (width != RIG_PASSBAND_NOCHANGE && width != RIG_PASSBAND_NORMAL)
    {
        snprintf(cmd, sizeof(cmd), "filt %d 0 %ld", slice, (long)width);
        retval = smartsdr_transaction_resp(rig, cmd, NULL, 0);

        if (retval == RIG_OK)
        {
            smartsdr_state_lock(priv);
            if (priv->slices[slice].incarnation != incarnation)
            {
                smartsdr_state_unlock(priv);
                return -RIG_ENAVAIL;
            }
            priv->slices[slice].filter_lo = 0;
            priv->slices[slice].filter_hi = (int)width;
            smartsdr_state_unlock(priv);
        }
    }

    return retval;
}


static int prepare_split(RIG *rig, const struct split_settings *settings)
{
    struct smartsdr_priv_data *priv = (struct smartsdr_priv_data *)STATE(rig)->priv;
    int slice, retval;

    if (!smartsdr_mode_name(settings->mode))
    {
        return -RIG_EINVAL;
    }

    pthread_mutex_lock(&priv->split_mutex);
    smartsdr_state_lock(priv);
    slice = priv->split_slice_override >= 0
            ? priv->split_slice_override : smartsdr_effective_tx_slice(priv);
    if (slice == priv->slicenum)
    {
        slice = -1;
    }
    smartsdr_state_unlock(priv);
    if (priv->session_lost)
    {
        retval = -RIG_EIO;
    }
    else if (slice < 0)
    {
        retval = create_split_slice(rig, settings);
    }
    else
    {
        retval = configure_split_slice(rig, slice, settings);
    }
    pthread_mutex_unlock(&priv->split_mutex);
    return retval;
}


int smartsdr_set_split_mode(RIG *rig, vfo_t vfo, rmode_t mode, pbwidth_t width)
{
    const struct split_settings settings = {0, mode, width};
    return prepare_split(rig, &settings);
}


int smartsdr_set_split_freq_mode(RIG *rig, vfo_t vfo, freq_t freq, rmode_t mode,
                                 pbwidth_t width)
{
    const struct split_settings settings = {freq, mode, width};
    return smartsdr_freq_in_range(rig, freq) ? prepare_split(rig, &settings) : -RIG_EINVAL;
}


int smartsdr_get_split_mode(RIG *rig, vfo_t vfo, rmode_t *mode, pbwidth_t *width)
{
    struct smartsdr_priv_data *priv = (struct smartsdr_priv_data *)STATE(rig)->priv;
    int slice = smartsdr_sub_slice(rig, 0);

    ENTERFUNC;

    if (slice < 0)
    {
        RETURNFUNC(-RIG_ENAVAIL);
    }

    smartsdr_state_lock(priv);

    /* Only this rig's own slice has its properties tracked in full, so the
     * transmit slice's mode is reported from the per-slice table. */
    if (!priv->slices[slice].mode_seen)
    {
        smartsdr_state_unlock(priv);
        RETURNFUNC(-RIG_ENAVAIL);
    }

    *mode = priv->slices[slice].mode;
    *width = (pbwidth_t)(priv->slices[slice].filter_hi
                         - priv->slices[slice].filter_lo);
    smartsdr_state_unlock(priv);

    RETURNFUNC(RIG_OK);
}


/* ------------------------------------------------------------------ */
/* VFO operations                                                      */
/* ------------------------------------------------------------------ */

int smartsdr_vfo_op(RIG *rig, vfo_t vfo, vfo_op_t op)
{
    struct smartsdr_priv_data *priv = (struct smartsdr_priv_data *)STATE(rig)->priv;
    char cmd[96];
    int slice;
    freq_t mine;
    int retval;

    ENTERFUNC;

    slice = smartsdr_sub_slice(rig, op == RIG_OP_CPY);

    if (slice < 0)
    {
        RETURNFUNC(-RIG_ENAVAIL);
    }

    smartsdr_state_lock(priv);
    if (!smartsdr_main_slice_bound(priv))
    {
        smartsdr_state_unlock(priv);
        RETURNFUNC(-RIG_ENAVAIL);
    }
    mine = smartsdr_slice_freq(priv);
    smartsdr_state_unlock(priv);

    switch (op)
    {
    case RIG_OP_CPY:
        /* Main -> Sub */
        snprintf(cmd, sizeof(cmd), "slice tune %d %.6f autopan=1", slice,
                 (double)mine / 1e6);
        retval = smartsdr_transaction_resp(rig, cmd, NULL, 0);

        if (retval == RIG_OK)
        {
            smartsdr_state_lock(priv);
            priv->slices[slice].freq_hz = (double)mine;
            smartsdr_state_unlock(priv);
        }

        RETURNFUNC(retval);

    case RIG_OP_TOGGLE:
    {
        /* Exchange the two slices' frequencies. */
        freq_t theirs;

        smartsdr_state_lock(priv);
        theirs = (freq_t)priv->slices[slice].freq_hz;
        smartsdr_state_unlock(priv);

        snprintf(cmd, sizeof(cmd), "slice tune %d %.6f autopan=1", slice,
                 (double)mine / 1e6);
        retval = smartsdr_transaction_resp(rig, cmd, NULL, 0);

        if (retval != RIG_OK)
        {
            RETURNFUNC(retval);
        }

        smartsdr_state_lock(priv);
        priv->slices[slice].freq_hz = (double)mine;
        smartsdr_state_unlock(priv);

        snprintf(cmd, sizeof(cmd), "slice tune %d %.6f autopan=1",
                 priv->slicenum, (double)theirs / 1e6);
        retval = smartsdr_transaction_resp(rig, cmd, NULL, 0);

        if (retval == RIG_OK)
        {
            smartsdr_state_lock(priv);
            smartsdr_slice_set_freq(priv, theirs);
            smartsdr_state_unlock(priv);
            rig_set_cache_freq(rig, RIG_VFO_A, theirs);
        }

        RETURNFUNC(retval);
    }

    default:
        RETURNFUNC(-RIG_ENIMPL);
    }
}
