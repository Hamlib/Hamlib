/*
 *  Hamlib Interface - rig state cache routines
 *  Copyright (c) 2000-2012 by Stephane Fillod
 *  Copyright (c) 2000-2003 by Frank Singleton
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
/* SPDX-License-Identifier: LGPL-2.1-or-later */

#include "cache.h"
#include "hamlib/rig_state.h"
#include "misc.h"
#include "rig_internal.h"

#include <limits.h>
#include <pthread.h>
#include <stdlib.h>

#define CHECK_RIG_ARG(r) (!(r) || !(r)->caps || !STATE(r)->comm_state)
#define CACHE(r) ((r)->cache_addr)

enum cache_field
{
    VALID_FREQ = 1,
    VALID_MODE = 2,
    VALID_WIDTH = 4,
    VALID_ALL = VALID_FREQ | VALID_MODE | VALID_WIDTH
};

struct vfo_cache
{
    unsigned int valid;
    freq_t freq;
    rmode_t mode;
    pbwidth_t width;
    struct timespec time_freq;
    struct timespec time_mode;
    struct timespec time_width;
};

struct rig_cache
{
    pthread_mutex_t mutex;
    int timeout_ms;
    vfo_t current_vfo;
    vfo_t observed_vfo;
    vfo_t rx_vfo;
    vfo_t tx_vfo;
    struct vfo_cache current, other;
    struct vfo_cache main_selected, sub_selected;
    struct vfo_cache main_a, main_b, main_c;
    struct vfo_cache sub_a, sub_b, sub_c;
    struct vfo_cache mem;
    ptt_t ptt;
    split_t split;
    vfo_t split_vfo;
    struct timespec time_vfo;
    bool ptt_pending;
    struct timespec time_ptt;
    struct timespec time_split;
    int satmode;
    vfo_t current_receiver;
    struct rig_passive_status passive;
    struct timespec time_passive;
    bool passive_valid;
};

struct rig_cache *rig_cache_create(void)
{
    struct rig_cache *cache = calloc(1, sizeof(*cache));

    if (!cache)
    {
        return NULL;
    }

    if (pthread_mutex_init(&cache->mutex, NULL) != 0)
    {
        free(cache);
        return NULL;
    }

    cache->timeout_ms = 1000;
    cache->current_vfo = RIG_VFO_CURR;
    cache->rx_vfo = RIG_VFO_CURR;
    cache->tx_vfo = RIG_VFO_CURR;
    return cache;
}

void rig_cache_destroy(struct rig_cache *cache)
{
    if (!cache)
    {
        return;
    }

    pthread_mutex_destroy(&cache->mutex);
    free(cache);
}

/*
 * A cancelled thread keeps the locks it holds, and a thread can be cancelled
 * in a log call.  So nothing logs between lock and unlock: what is to be
 * logged is copied there and logged after the unlock.
 */
static void rig_cache_lock(RIG *rig)
{
    pthread_mutex_lock(&CACHE(rig)->mutex);
}

static void rig_cache_unlock(RIG *rig)
{
    pthread_mutex_unlock(&CACHE(rig)->mutex);
}

static void rig_get_cache_snapshot_locked(RIG *rig,
        struct rig_cache_snapshot *snapshot);
static void rig_cache_show_snapshot(RIG *rig,
                                    const struct rig_cache_snapshot *snapshot,
                                    const char *func, int line);

static void rig_get_cache_routing_snapshot_locked(
    RIG *rig, struct rig_cache_routing_snapshot *snapshot)
{
    struct rig_cache *cachep = CACHE(rig);

    snapshot->current_vfo = cachep->current_vfo;
    snapshot->rx_vfo = cachep->rx_vfo;
    snapshot->tx_vfo = cachep->tx_vfo;
    snapshot->split = cachep->split;
    snapshot->split_vfo = cachep->split_vfo;
    snapshot->satmode = cachep->satmode;
    snapshot->ptt = cachep->ptt;
    snapshot->ptt_pending = cachep->ptt_pending;
}

/**
 * \file cache.c
 * \addtogroup rig
 * @{
 */

enum cache_width_action
{
    CACHE_WIDTH_KEEP,
    CACHE_WIDTH_SET,
    CACHE_WIDTH_INVALIDATE
};

static void invalidate_fields(struct vfo_cache *entry, unsigned int fields)
{
    entry->valid &= ~fields;

    if (fields & VALID_FREQ) { entry->freq = 0; }

    if (fields & VALID_MODE) { entry->mode = RIG_MODE_NONE; }

    if (fields & VALID_WIDTH) { entry->width = 0; }
}

/* The cache mutex protects both the routing assumption and the entries.
 * A nonzero field mask invalidates overlapping observations on an update. */
static int route_independent_cache(struct rig_cache *cache, vfo_t vfo,
                                   unsigned int fields, struct vfo_cache **target)
{
    const vfo_t main_pair = RIG_VFO_MAIN_A | RIG_VFO_MAIN_B;
    const vfo_t sub_pair = RIG_VFO_SUB_A | RIG_VFO_SUB_B;
    /* Use the receiver bits for their independently selected memories. */
    const vfo_t memories = RIG_VFO_MAIN | RIG_VFO_SUB;
    const vfo_t all = main_pair | sub_pair | memories;
    const struct
    {
        vfo_t name;
        vfo_t registers;
        struct vfo_cache *entry;
    } slots[] =
    {
        { RIG_VFO_MAIN_A, RIG_VFO_MAIN_A, &cache->main_a },
        { RIG_VFO_MAIN_B, RIG_VFO_MAIN_B, &cache->main_b },
        { RIG_VFO_SUB_A, RIG_VFO_SUB_A, &cache->sub_a },
        { RIG_VFO_SUB_B, RIG_VFO_SUB_B, &cache->sub_b },
        { RIG_VFO_MAIN, main_pair | RIG_VFO_MAIN, &cache->main_selected },
        { RIG_VFO_SUB, sub_pair | RIG_VFO_SUB, &cache->sub_selected },
        { RIG_VFO_CURR, all, &cache->current },
        { RIG_VFO_MEM, memories, &cache->mem }
    };
    struct vfo_cache *entry = NULL;
    vfo_t affected = 0;
    size_t i;

    if (vfo == RIG_VFO_TX) { vfo = cache->tx_vfo; }

    if (cache->satmode)
    {
        if (vfo == RIG_VFO_A) { vfo = RIG_VFO_MAIN; }

        if (vfo == RIG_VFO_B) { vfo = RIG_VFO_SUB; }
    }

    /* A cached lookup can use the last receiver. A live result for a bare
     * letter cannot establish which receiver supplied it. */
    if (vfo == RIG_VFO_A || vfo == RIG_VFO_B)
    {
        affected = vfo == RIG_VFO_A ? RIG_VFO_MAIN_A | RIG_VFO_SUB_A
                   : RIG_VFO_MAIN_B | RIG_VFO_SUB_B;

        if (!fields && (cache->current_vfo & (RIG_VFO_MAIN | main_pair)))
        {
            vfo = affected & main_pair;
        }
        else if (!fields && (cache->current_vfo & (RIG_VFO_SUB | sub_pair)))
        {
            vfo = affected & sub_pair;
        }
    }
    else if ((fields && vfo == RIG_VFO_ALL) || vfo == RIG_VFO_OTHER)
    {
        affected = all;
    }

    for (i = 0; i < sizeof(slots) / sizeof(slots[0]); i++)
    {
        if (slots[i].name == vfo)
        {
            entry = slots[i].entry;
            affected = slots[i].registers;
            break;
        }
    }

    if (fields)
    {
        cache->passive_valid = false;
        cache->current_receiver = RIG_VFO_NONE;

        for (i = 0; i < sizeof(slots) / sizeof(slots[0]); i++)
        {
            if ((!target || slots[i].entry != entry)
                    && (slots[i].registers & affected))
            {
                invalidate_fields(slots[i].entry, fields);
            }
        }
    }

    if (target) { *target = entry; }

    return affected ? RIG_OK : -RIG_EINVAL;
}

static void update_mode_cache_entry(struct vfo_cache *entry,
                                    rmode_t mode, pbwidth_t width,
                                    enum cache_width_action width_action,
                                    bool invalidate_mode)
{
    if (invalidate_mode)
    {
        elapsed_ms(&entry->time_mode, HAMLIB_ELAPSED_INVALIDATE);
    }
    else
    {
        entry->mode = mode;
        elapsed_ms(&entry->time_mode, HAMLIB_ELAPSED_SET);
    }

    if (width_action == CACHE_WIDTH_SET)
    {
        entry->width = width;
        elapsed_ms(&entry->time_width, HAMLIB_ELAPSED_SET);
    }
    else if (width_action == CACHE_WIDTH_INVALIDATE)
    {
        elapsed_ms(&entry->time_width, HAMLIB_ELAPSED_INVALIDATE);
    }
}

static int rig_set_cache_mode_worker(RIG *rig, vfo_t vfo, rmode_t mode,
                                     pbwidth_t width,
                                     enum cache_width_action width_action,
                                     bool invalidate_mode)
{
    struct rig_cache *cachep = CACHE(rig);
    struct vfo_cache *entry;
    struct rig_cache_routing_snapshot routing;
    struct rig_cache_snapshot before, after;
    const char *routed = NULL;
    vfo_t routed_vfo = RIG_VFO_NONE;
    bool other = false;
    int retval = RIG_OK;

    ENTERFUNC;

    rig_cache_lock(rig);
    rig_get_cache_snapshot_locked(rig, &before);

    if (rig_has_independent_main_sub_vfos(rig))
    {
        retval = route_independent_cache(cachep, vfo, VALID_MODE | VALID_WIDTH,
                                         &entry);

        if (entry)
        {
            if (invalidate_mode || mode == RIG_MODE_NONE || entry->mode != mode
                    || width_action == CACHE_WIDTH_INVALIDATE)
            {
                invalidate_fields(entry, VALID_MODE | VALID_WIDTH);
            }

            if (!invalidate_mode && mode != RIG_MODE_NONE)
            {
                update_mode_cache_entry(entry, mode, width, width_action, false);
                entry->valid |= VALID_MODE;

                if (width_action == CACHE_WIDTH_SET) { entry->valid |= VALID_WIDTH; }
            }
        }

        goto done;
    }

    if (vfo == RIG_VFO_CURR)
    {
        // if CURR then update this before we figure out the real VFO
        vfo = cachep->current_vfo;
    }
    else if (vfo == RIG_VFO_TX)
    {
        vfo = routed_vfo = cachep->tx_vfo;
        routed = "TX";
    }
    else if (vfo == RIG_VFO_RX)
    {
        vfo = routed_vfo = cachep->rx_vfo;
        routed = "RX";
    }

    // pick a sane default
    if (vfo == RIG_VFO_NONE || vfo == RIG_VFO_CURR) { vfo = RIG_VFO_A; }

    if (vfo == RIG_VFO_SUB && cachep->satmode) { vfo = RIG_VFO_SUB_A; };

    if (vfo == RIG_VFO_OTHER)
    {
        rig_get_cache_routing_snapshot_locked(rig, &routing);
        vfo = vfo_fixup_from_snapshot_quiet(rig, vfo, routing.split, &routing);
        other = true;
    }

    if (vfo == RIG_VFO_ALL)
    {
        elapsed_ms(&cachep->current.time_mode, HAMLIB_ELAPSED_INVALIDATE);
        elapsed_ms(&cachep->other.time_mode, HAMLIB_ELAPSED_INVALIDATE);
        elapsed_ms(&cachep->main_a.time_mode, HAMLIB_ELAPSED_INVALIDATE);
        elapsed_ms(&cachep->main_b.time_mode, HAMLIB_ELAPSED_INVALIDATE);
        elapsed_ms(&cachep->main_c.time_mode, HAMLIB_ELAPSED_INVALIDATE);
        elapsed_ms(&cachep->sub_a.time_mode, HAMLIB_ELAPSED_INVALIDATE);
        elapsed_ms(&cachep->sub_b.time_mode, HAMLIB_ELAPSED_INVALIDATE);
        elapsed_ms(&cachep->sub_c.time_mode, HAMLIB_ELAPSED_INVALIDATE);
        elapsed_ms(&cachep->mem.time_mode, HAMLIB_ELAPSED_INVALIDATE);
        elapsed_ms(&cachep->current.time_width, HAMLIB_ELAPSED_INVALIDATE);
        elapsed_ms(&cachep->other.time_width, HAMLIB_ELAPSED_INVALIDATE);
        elapsed_ms(&cachep->main_a.time_width, HAMLIB_ELAPSED_INVALIDATE);
        elapsed_ms(&cachep->main_b.time_width, HAMLIB_ELAPSED_INVALIDATE);
        elapsed_ms(&cachep->main_c.time_width, HAMLIB_ELAPSED_INVALIDATE);
        elapsed_ms(&cachep->sub_a.time_width, HAMLIB_ELAPSED_INVALIDATE);
        elapsed_ms(&cachep->sub_b.time_width, HAMLIB_ELAPSED_INVALIDATE);
        elapsed_ms(&cachep->sub_c.time_width, HAMLIB_ELAPSED_INVALIDATE);
        elapsed_ms(&cachep->mem.time_width, HAMLIB_ELAPSED_INVALIDATE);
        goto done;
    }

    switch (vfo)
    {
    case RIG_VFO_A:
    case RIG_VFO_VFO:
    case RIG_VFO_MAIN:
    case RIG_VFO_MAIN_A:
        entry = &cachep->main_a;
        break;

    case RIG_VFO_B:
    case RIG_VFO_SUB:
    case RIG_VFO_MAIN_B:
        entry = &cachep->main_b;
        break;

    case RIG_VFO_C:
    case RIG_VFO_MAIN_C:
        entry = &cachep->main_c;
        break;

    case RIG_VFO_SUB_A:
        entry = &cachep->sub_a;
        break;

    case RIG_VFO_SUB_B:
        entry = &cachep->sub_b;
        break;

    case RIG_VFO_SUB_C:
        entry = &cachep->sub_c;
        break;

    case RIG_VFO_MEM:
        entry = &cachep->mem;
        break;

    default:
        retval = -RIG_EINTERNAL;
        goto done;
    }

    if (vfo == cachep->current_vfo)
    {
        update_mode_cache_entry(&cachep->current, mode, width, width_action,
                                invalidate_mode);
    }

    update_mode_cache_entry(entry, mode, width, width_action, invalidate_mode);

done:
    rig_get_cache_snapshot_locked(rig, &after);
    rig_cache_unlock(rig);

    rig_cache_show_snapshot(rig, &before, __func__, __LINE__);

    if (routed != NULL)
    {
        rig_debug(RIG_DEBUG_VERBOSE, "%s: %s VFO = %s\n", __func__, routed,
                  rig_strvfo(routed_vfo));
    }

    if (other)
    {
        // once more from the same snapshot, for the messages it logs
        vfo_fixup_from_snapshot(rig, RIG_VFO_OTHER, routing.split, &routing,
                                __func__, __LINE__);
    }

    if (retval != RIG_OK)
    {
        rig_debug(RIG_DEBUG_WARN, "%s(%d): unknown vfo=%s\n", __func__, __LINE__,
                  rig_strvfo(vfo));
    }
    else
    {
        rig_cache_show_snapshot(rig, &after, __func__, __LINE__);
    }

    RETURNFUNC(retval);
}

int rig_set_cache_mode(RIG *rig, vfo_t vfo, rmode_t mode, pbwidth_t width)
{
    enum cache_width_action width_action;

    if (width == RIG_PASSBAND_NOCHANGE)
    {
        width_action = CACHE_WIDTH_KEEP;
    }
    else
    {
        if (width == RIG_PASSBAND_NORMAL && !rig_has_independent_main_sub_vfos(rig))
        {
            width = rig_passband_normal(rig, mode);
        }

        width_action = width > 0 ? CACHE_WIDTH_SET : CACHE_WIDTH_INVALIDATE;
    }

    return rig_set_cache_mode_worker(rig, vfo, mode, width, width_action,
                                     false);
}

int rig_set_cache_mode_only(RIG *rig, vfo_t vfo, rmode_t mode)
{
    return rig_set_cache_mode_worker(rig, vfo, mode, 0, CACHE_WIDTH_KEEP,
                                     false);
}

int rig_invalidate_cache_mode(RIG *rig, vfo_t vfo)
{
    return rig_set_cache_mode_worker(rig, vfo, RIG_MODE_NONE, 0,
                                     CACHE_WIDTH_INVALIDATE, true);
}

static void update_freq_cache_entry(struct vfo_cache *entry, freq_t freq)
{
    entry->freq = freq;
    elapsed_ms(&entry->time_freq,
               freq == 0 ? HAMLIB_ELAPSED_INVALIDATE : HAMLIB_ELAPSED_SET);
}

int rig_set_cache_freq(RIG *rig, vfo_t vfo, freq_t freq)
{
    struct rig_cache *cachep = CACHE(rig);
    struct rig_cache_snapshot before, after;
    bool show = rig_need_debug(RIG_DEBUG_CACHE);
    vfo_t asked_vfo = vfo;
    vfo_t current_vfo;
    int retval = RIG_OK;

    rig_cache_lock(rig);

    if (show)
    {
        rig_get_cache_snapshot_locked(rig, &before);
    }

    current_vfo = cachep->current_vfo;

    if (rig_has_independent_main_sub_vfos(rig))
    {
        struct vfo_cache *entry;
        unsigned int fields = vfo == RIG_VFO_ALL ? VALID_ALL : VALID_FREQ;
        retval = route_independent_cache(cachep, vfo, fields, &entry);

        if (vfo == RIG_VFO_ALL)
        {
            elapsed_ms(&cachep->time_vfo, HAMLIB_ELAPSED_INVALIDATE);
            elapsed_ms(&cachep->time_ptt, HAMLIB_ELAPSED_INVALIDATE);
            elapsed_ms(&cachep->time_split, HAMLIB_ELAPSED_INVALIDATE);
        }
        else if (entry)
        {
            update_freq_cache_entry(entry, freq);

            if (freq) { entry->valid |= VALID_FREQ; }
            else { invalidate_fields(entry, VALID_FREQ); }
        }

        goto done;
    }

    if (vfo == RIG_VFO_CURR)
    {
        // if CURR then update this before we figure out the real VFO
        vfo = cachep->current_vfo;
    }

    // pick a sane default
    if (vfo == RIG_VFO_NONE || vfo == RIG_VFO_CURR) { vfo = RIG_VFO_A; }

    if (vfo == RIG_VFO_SUB && cachep->satmode) { vfo = RIG_VFO_SUB_A; };

    if (vfo == cachep->current_vfo)
    {
        update_freq_cache_entry(&cachep->current, freq);
    }

    switch (vfo)
    {
    case RIG_VFO_ALL: // we'll use NONE to reset all VFO caches
        elapsed_ms(&cachep->main_a.time_freq, HAMLIB_ELAPSED_INVALIDATE);
        elapsed_ms(&cachep->main_b.time_freq, HAMLIB_ELAPSED_INVALIDATE);
        elapsed_ms(&cachep->main_c.time_freq, HAMLIB_ELAPSED_INVALIDATE);
        elapsed_ms(&cachep->sub_a.time_freq, HAMLIB_ELAPSED_INVALIDATE);
        elapsed_ms(&cachep->sub_b.time_freq, HAMLIB_ELAPSED_INVALIDATE);
        elapsed_ms(&cachep->sub_c.time_freq, HAMLIB_ELAPSED_INVALIDATE);
        elapsed_ms(&cachep->mem.time_freq, HAMLIB_ELAPSED_INVALIDATE);
        elapsed_ms(&cachep->time_vfo, HAMLIB_ELAPSED_INVALIDATE);
        elapsed_ms(&cachep->main_a.time_mode, HAMLIB_ELAPSED_INVALIDATE);
        elapsed_ms(&cachep->main_b.time_mode, HAMLIB_ELAPSED_INVALIDATE);
        elapsed_ms(&cachep->main_c.time_mode, HAMLIB_ELAPSED_INVALIDATE);
        elapsed_ms(&cachep->sub_a.time_mode, HAMLIB_ELAPSED_INVALIDATE);
        elapsed_ms(&cachep->sub_b.time_mode, HAMLIB_ELAPSED_INVALIDATE);
        elapsed_ms(&cachep->sub_c.time_mode, HAMLIB_ELAPSED_INVALIDATE);
        elapsed_ms(&cachep->main_a.time_width, HAMLIB_ELAPSED_INVALIDATE);
        elapsed_ms(&cachep->main_b.time_width, HAMLIB_ELAPSED_INVALIDATE);
        elapsed_ms(&cachep->main_c.time_width, HAMLIB_ELAPSED_INVALIDATE);
        elapsed_ms(&cachep->sub_a.time_width, HAMLIB_ELAPSED_INVALIDATE);
        elapsed_ms(&cachep->sub_b.time_width, HAMLIB_ELAPSED_INVALIDATE);
        elapsed_ms(&cachep->sub_c.time_width, HAMLIB_ELAPSED_INVALIDATE);
        elapsed_ms(&cachep->time_ptt, HAMLIB_ELAPSED_INVALIDATE);
        elapsed_ms(&cachep->time_split, HAMLIB_ELAPSED_INVALIDATE);
        break;

    case RIG_VFO_A:
    case RIG_VFO_VFO:
    case RIG_VFO_MAIN:
    case RIG_VFO_MAIN_A:
        update_freq_cache_entry(&cachep->main_a, freq);
        break;

    case RIG_VFO_B:
    case RIG_VFO_MAIN_B:
    case RIG_VFO_SUB:
        update_freq_cache_entry(&cachep->main_b, freq);
        break;

    case RIG_VFO_C:
    case RIG_VFO_MAIN_C:
        update_freq_cache_entry(&cachep->main_c, freq);
        break;

    case RIG_VFO_SUB_A:
        update_freq_cache_entry(&cachep->sub_a, freq);
        break;

    case RIG_VFO_SUB_B:
        update_freq_cache_entry(&cachep->sub_b, freq);
        break;

    case RIG_VFO_SUB_C:
        update_freq_cache_entry(&cachep->sub_c, freq);
        break;

    case RIG_VFO_MEM:
        update_freq_cache_entry(&cachep->mem, freq);
        break;

    case RIG_VFO_OTHER:
        break;

    default:
        retval = -RIG_EINVAL;
        break;
    }

done:

    if (show)
    {
        rig_get_cache_snapshot_locked(rig, &after);
    }

    rig_cache_unlock(rig);

    if (show)
    {
        rig_cache_show_snapshot(rig, &before, __func__, __LINE__);
    }

    rig_debug(RIG_DEBUG_CACHE, "%s(%d):  vfo=%s, current_vfo=%s\n", __func__,
              __LINE__,
              rig_strvfo(asked_vfo), rig_strvfo(current_vfo));

    if (show)
    {
        rig_debug(RIG_DEBUG_CACHE, "%s(%d): set vfo=%s to freq=%.0f\n", __func__,
                  __LINE__,
                  rig_strvfo(vfo), freq);
    }

    if (vfo == RIG_VFO_OTHER)
    {
        rig_debug(RIG_DEBUG_VERBOSE, "%s(%d): ignoring VFO_OTHER\n", __func__,
                  __LINE__);
    }

    if (retval != RIG_OK)
    {
        rig_debug(RIG_DEBUG_WARN, "%s(%d): unknown vfo?, vfo=%s\n", __func__, __LINE__,
                  rig_strvfo(vfo));
    }
    else if (show)
    {
        rig_cache_show_snapshot(rig, &after, __func__, __LINE__);
    }

    return (retval);
}

void rig_invalidate_cache_current_freq(RIG *rig)
{
    struct rig_cache *cachep = CACHE(rig);
    bool known = true;
    vfo_t vfo;

    rig_cache_lock(rig);
    vfo = cachep->current_vfo;

    if (rig_has_independent_main_sub_vfos(rig))
    {
        route_independent_cache(cachep, RIG_VFO_CURR, VALID_FREQ, NULL);
        rig_cache_unlock(rig);
        return;
    }

    elapsed_ms(&cachep->current.time_freq, HAMLIB_ELAPSED_INVALIDATE);

    if (vfo == RIG_VFO_SUB && cachep->satmode)
    {
        vfo = RIG_VFO_SUB_A;
    }

    switch (vfo)
    {
    case RIG_VFO_NONE:
    case RIG_VFO_CURR:
    case RIG_VFO_A:
    case RIG_VFO_VFO:
    case RIG_VFO_MAIN:
    case RIG_VFO_MAIN_A:
        elapsed_ms(&cachep->main_a.time_freq, HAMLIB_ELAPSED_INVALIDATE);
        break;

    case RIG_VFO_B:
    case RIG_VFO_SUB:
    case RIG_VFO_MAIN_B:
        elapsed_ms(&cachep->main_b.time_freq, HAMLIB_ELAPSED_INVALIDATE);
        break;

    case RIG_VFO_C:
    case RIG_VFO_MAIN_C:
        elapsed_ms(&cachep->main_c.time_freq, HAMLIB_ELAPSED_INVALIDATE);
        break;

    case RIG_VFO_SUB_A:
        elapsed_ms(&cachep->sub_a.time_freq, HAMLIB_ELAPSED_INVALIDATE);
        break;

    case RIG_VFO_SUB_B:
        elapsed_ms(&cachep->sub_b.time_freq, HAMLIB_ELAPSED_INVALIDATE);
        break;

    case RIG_VFO_SUB_C:
        elapsed_ms(&cachep->sub_c.time_freq, HAMLIB_ELAPSED_INVALIDATE);
        break;

    case RIG_VFO_MEM:
        elapsed_ms(&cachep->mem.time_freq, HAMLIB_ELAPSED_INVALIDATE);
        break;

    case RIG_VFO_OTHER:
        break;

    default:
        known = false;
        break;
    }

    rig_cache_unlock(rig);

    if (!known)
    {
        rig_debug(RIG_DEBUG_WARN, "%s: unknown current VFO %s\n", __func__,
                  rig_strvfo(vfo));
    }
}

/**
 * \brief get cached values for a VFO
 * \param rig           The rig handle
 * \param vfo           The VFO to get information from
 * \param freq          The frequency is stored here
 * \param cache_ms_freq The age of the last frequency update in ms
 * \param mode          The mode is stored here
 * \param cache_ms_mode The age of the last mode update in ms
 * \param width         The width is stored here
 * \param cache_ms_width The age of the last width update in ms
 *
 * Use this to query the cache and then determine to actually fetch data from
 * the rig.
 *
 * \note All pointers must be given. No pointer can be left at NULL
 *
 * \return RIG_OK if the operation has been successful, otherwise
 * a negative value if an error occurred (in which case, cause is
 * set appropriately).
 *
 */
int rig_get_cache(RIG *rig, vfo_t vfo, freq_t *freq, int *cache_ms_freq,
                  rmode_t *mode, int *cache_ms_mode, pbwidth_t *width, int *cache_ms_width)
{
    if (CHECK_RIG_ARG(rig) || !freq || !cache_ms_freq ||
            !mode || !cache_ms_mode || !width || !cache_ms_width)
    {
        return -RIG_EINVAL;
    }

    return rig_get_cache_internal(rig, vfo, freq, cache_ms_freq, mode,
                                  cache_ms_mode, width, cache_ms_width);
}

int rig_get_cache_internal(RIG *rig, vfo_t vfo, freq_t *freq,
                           int *cache_ms_freq, rmode_t *mode,
                           int *cache_ms_mode, pbwidth_t *width,
                           int *cache_ms_width)
{
    struct rig_cache *cachep;
    struct vfo_cache *entry;
    vfo_t asked_vfo = vfo;
    vfo_t current_vfo;
    const char *routed = NULL;
    vfo_t routed_vfo = RIG_VFO_NONE;
    bool other_known = true;
    int retval = RIG_OK;

    if (!rig || !CACHE(rig) || !freq || !cache_ms_freq || !mode
            || !cache_ms_mode || !width || !cache_ms_width)
    {
        return -RIG_EINVAL;
    }

    if (rig_need_debug(RIG_DEBUG_CACHE))
    {
        ENTERFUNC2;
    }

    cachep = CACHE(rig);
    rig_cache_lock(rig);
    current_vfo = cachep->current_vfo;

    if (rig_has_independent_main_sub_vfos(rig))
    {
        retval = route_independent_cache(cachep, vfo, 0, &entry);
        unsigned int valid = entry ? entry->valid : 0;
        *freq = valid & VALID_FREQ ? entry->freq : 0;
        *mode = valid & VALID_MODE ? entry->mode : RIG_MODE_NONE;
        *width = valid & VALID_WIDTH ? entry->width : 0;
        *cache_ms_freq = valid & VALID_FREQ ?
                         elapsed_ms(&entry->time_freq, HAMLIB_ELAPSED_GET) : INT_MAX;
        *cache_ms_mode = valid & VALID_MODE ?
                         elapsed_ms(&entry->time_mode, HAMLIB_ELAPSED_GET) : INT_MAX;
        *cache_ms_width = valid & VALID_WIDTH ?
                          elapsed_ms(&entry->time_width, HAMLIB_ELAPSED_GET) : INT_MAX;
        goto done;
    }

    if (vfo == RIG_VFO_CURR)
    {
        vfo = cachep->current_vfo;
    }
    else if (vfo == RIG_VFO_TX)
    {
        vfo = routed_vfo = cachep->tx_vfo;
        routed = "TX";
    }
    else if (vfo == RIG_VFO_RX)
    {
        vfo = routed_vfo = cachep->rx_vfo;
        routed = "RX";
    }
    else if (vfo == RIG_VFO_OTHER)
    {
        switch (cachep->current_vfo)
        {
        case RIG_VFO_CURR:
            break;  // no change

        case RIG_VFO_OTHER:
            vfo = RIG_VFO_OTHER;
            break;

        case RIG_VFO_A:
            vfo = RIG_VFO_B;
            break;

        case RIG_VFO_MAIN_A:
            vfo = RIG_VFO_MAIN_B;
            break;

        case RIG_VFO_MAIN:
            vfo = RIG_VFO_SUB;
            break;

        case RIG_VFO_B:
            vfo = RIG_VFO_A;
            break;

        case RIG_VFO_MAIN_B:
            vfo = RIG_VFO_MAIN_A;
            break;

        case RIG_VFO_SUB_A:
            vfo = RIG_VFO_SUB_B;
            break;

        case RIG_VFO_SUB_B:
            vfo = RIG_VFO_SUB_A;
            break;

        case RIG_VFO_NONE:
            break;

        default:
            other_known = false;
        }
    }

    // pick a sane default
    if (vfo == RIG_VFO_CURR || vfo == RIG_VFO_NONE) { vfo = RIG_VFO_A; }

    // If we're in satmode we map SUB to SUB_A
    if (vfo == RIG_VFO_SUB && cachep->satmode) { vfo = RIG_VFO_SUB_A; };

    switch (vfo)
    {
    case RIG_VFO_CURR:
        entry = &cachep->current;
        break;

    case RIG_VFO_OTHER:
        entry = &cachep->other;
        break;

    case RIG_VFO_A:
    case RIG_VFO_VFO:
    case RIG_VFO_MAIN:
    case RIG_VFO_MAIN_A:
        entry = &cachep->main_a;
        break;

    case RIG_VFO_B:
    case RIG_VFO_SUB:
    case RIG_VFO_MAIN_B:
        entry = &cachep->main_b;
        break;

    case RIG_VFO_SUB_A:
        entry = &cachep->sub_a;
        break;

    case RIG_VFO_SUB_B:
        entry = &cachep->sub_b;
        break;

    case RIG_VFO_C:
        //case RIG_VFO_MAINC: // not used by any rig yet
        entry = &cachep->main_c;
        break;

    case RIG_VFO_SUB_C:
        entry = &cachep->sub_c;
        break;

    case RIG_VFO_MEM:
        entry = &cachep->mem;
        break;

    default:
        entry = NULL;
        break;
    }

    if (entry)
    {
        *freq = entry->freq;
        *mode = entry->mode;
        *width = entry->width;
        *cache_ms_freq = elapsed_ms(&entry->time_freq, HAMLIB_ELAPSED_GET);
        *cache_ms_mode = elapsed_ms(&entry->time_mode, HAMLIB_ELAPSED_GET);
        *cache_ms_width = elapsed_ms(&entry->time_width, HAMLIB_ELAPSED_GET);
    }
    else
    {
        retval = -RIG_EINVAL;
    }

done:
    rig_cache_unlock(rig);

    rig_debug(RIG_DEBUG_CACHE, "%s(%d):  vfo=%s, current_vfo=%s\n", __func__,
              __LINE__,
              rig_strvfo(asked_vfo), rig_strvfo(current_vfo));

    if (routed != NULL)
    {
        rig_debug(RIG_DEBUG_VERBOSE, "%s: %s VFO = %s\n", __func__, routed,
                  rig_strvfo(routed_vfo));
    }

    if (asked_vfo == RIG_VFO_OTHER && current_vfo == RIG_VFO_NONE)
    {
        rig_debug(RIG_DEBUG_VERBOSE, "%s(%d): ignoring VFO_NONE\n", __func__,
                  __LINE__);
    }

    if (!other_known)
    {
        rig_debug(RIG_DEBUG_WARN, "%s(%d): unknown vfo=%s, curr_vfo=%s\n", __func__,
                  __LINE__,
                  rig_strvfo(asked_vfo), rig_strvfo(current_vfo));
    }

    if (retval != RIG_OK)
    {
        rig_debug(RIG_DEBUG_WARN, "%s(%d): unknown vfo?, vfo=%s\n", __func__, __LINE__,
                  rig_strvfo(vfo));
        RETURNFUNC2(retval);
    }

    rig_debug(RIG_DEBUG_CACHE, "%s(%d): vfo=%s, freq=%.0f, mode=%s, width=%d\n",
              __func__, __LINE__, rig_strvfo(vfo),
              (double)*freq, rig_strrmode(*mode), (int)*width);

    if (rig_need_debug(RIG_DEBUG_CACHE))
    {
        RETURNFUNC2(RIG_OK);
    }

    return RIG_OK;
}

/**
 * \brief get cached values for a VFO
 * \param rig           The rig handle
 * \param vfo           The VFO to get information from
 * \param freq          The frequency is stored here
 * \param cache_ms_freq The age of the last frequency update in ms -- NULL if you don't want it

 * Use this to query the frequency cache and then determine to actually fetch data from
 * the rig.
 *
 * \return RIG_OK if the operation has been successful, otherwise
 * a negative value if an error occurred (in which case, cause is
 * set appropriately).
 *
 */
int rig_get_cache_freq(RIG *rig, vfo_t vfo, freq_t *freq, int *cache_ms_freq_p)
{
    rmode_t mode;
    int cache_ms_freq;
    int cache_ms_mode;
    pbwidth_t width;
    int cache_ms_width;
    int retval;
    retval = rig_get_cache(rig, vfo, freq, &cache_ms_freq, &mode, &cache_ms_mode,
                           &width, &cache_ms_width);

    if (retval == RIG_OK)
    {
        if (cache_ms_freq_p) { *cache_ms_freq_p = cache_ms_freq; }
    }

    return retval;
}

/* Get cache timeout period
 * Returns value in msec, -1 if error
 */
int HAMLIB_API rig_get_cache_timeout_ms(RIG *rig, hamlib_cache_t selection)
{
    int timeout_ms;

    rig_debug(RIG_DEBUG_TRACE, "%s: called selection=%d\n", __func__, selection);

    if (!rig) {return -1;}

    rig_cache_lock(rig);
    timeout_ms = CACHE(rig)->timeout_ms;
    rig_cache_unlock(rig);
    return timeout_ms;
}

int HAMLIB_API rig_set_cache_timeout_ms(RIG *rig, hamlib_cache_t selection,
                                        int ms)
{
    rig_debug(RIG_DEBUG_TRACE, "%s: called selection=%d, ms=%d\n", __func__,
              selection, ms);

    if (!rig) {return -RIG_EINVAL;}

    rig_cache_lock(rig);
    CACHE(rig)->timeout_ms = ms;
    rig_cache_unlock(rig);
    return RIG_OK;
}

enum routing_state_field
{
    ROUTING_CURRENT = 1u << 0,
    ROUTING_RX = 1u << 1,
    ROUTING_TX = 1u << 2,
    ROUTING_SPLIT = 1u << 3,
    ROUTING_OBSERVED = 1u << 4
};

static void rig_publish_routing_state_locked(
    RIG *rig, unsigned int fields,
    const struct rig_cache_routing_snapshot *routing)
{
    struct rig_cache *cachep = CACHE(rig);

    if (fields & (ROUTING_CURRENT | ROUTING_SPLIT))
    {
        cachep->passive_valid = false;
    }

    if (fields & ROUTING_CURRENT)
    {
        if (rig_has_independent_main_sub_vfos(rig))
        {
            invalidate_fields(&cachep->current, VALID_ALL);
            invalidate_fields(&cachep->main_selected, VALID_ALL);
            invalidate_fields(&cachep->sub_selected, VALID_ALL);
            invalidate_fields(&cachep->mem, VALID_ALL);
        }

        STATE(rig)->current_vfo = routing->current_vfo;
        cachep->current_vfo = routing->current_vfo;
    }

    if (fields & ROUTING_RX)
    {
        STATE(rig)->rx_vfo = routing->rx_vfo;
        cachep->rx_vfo = routing->rx_vfo;
    }

    if (fields & ROUTING_TX)
    {
        STATE(rig)->tx_vfo = routing->tx_vfo;
        cachep->tx_vfo = routing->tx_vfo;
    }

    if (fields & ROUTING_SPLIT)
    {
        cachep->split = routing->split;
        cachep->split_vfo = routing->split_vfo;
        elapsed_ms(&cachep->time_split, HAMLIB_ELAPSED_SET);
    }

    if (fields & ROUTING_OBSERVED)
    {
        cachep->observed_vfo = routing->current_vfo;
        elapsed_ms(&cachep->time_vfo, HAMLIB_ELAPSED_SET);
    }
}

void rig_set_current_vfo_state(RIG *rig, vfo_t vfo)
{
    struct rig_cache_routing_snapshot routing = { .current_vfo = vfo };

    rig_cache_lock(rig);
    rig_publish_routing_state_locked(rig, ROUTING_CURRENT, &routing);
    rig_cache_unlock(rig);
}

vfo_t rig_get_current_vfo_state(RIG *rig)
{
    vfo_t vfo;

    rig_cache_lock(rig);
    vfo = CACHE(rig)->current_vfo;
    rig_cache_unlock(rig);
    return vfo;
}

void rig_set_rx_vfo_state(RIG *rig, vfo_t rx_vfo)
{
    struct rig_cache_routing_snapshot routing = { .rx_vfo = rx_vfo };

    rig_cache_lock(rig);
    rig_publish_routing_state_locked(rig, ROUTING_RX, &routing);
    rig_cache_unlock(rig);
}

void rig_set_tx_vfo_state(RIG *rig, vfo_t tx_vfo)
{
    struct rig_cache_routing_snapshot routing = { .tx_vfo = tx_vfo };

    rig_cache_lock(rig);
    rig_publish_routing_state_locked(rig, ROUTING_TX, &routing);
    rig_cache_unlock(rig);
}

void rig_set_vfo_state(RIG *rig, vfo_t current_vfo, vfo_t tx_vfo)
{
    struct rig_cache_routing_snapshot routing =
    {
        .current_vfo = current_vfo,
        .tx_vfo = tx_vfo
    };

    rig_cache_lock(rig);
    rig_publish_routing_state_locked(rig, ROUTING_CURRENT | ROUTING_TX,
                                     &routing);
    rig_cache_unlock(rig);
}

void rig_observe_current_vfo(RIG *rig, vfo_t vfo)
{
    struct rig_cache_routing_snapshot routing = { .current_vfo = vfo };

    rig_cache_lock(rig);
    rig_publish_routing_state_locked(
        rig, ROUTING_CURRENT | ROUTING_OBSERVED, &routing);
    rig_cache_unlock(rig);
}

void rig_get_cached_vfo(RIG *rig, vfo_t *vfo, int *cache_ms,
                        int *timeout_ms)
{
    struct rig_cache *cachep = CACHE(rig);

    rig_cache_lock(rig);
    *vfo = cachep->observed_vfo;
    *cache_ms = elapsed_ms(&cachep->time_vfo, HAMLIB_ELAPSED_GET);
    *timeout_ms = cachep->timeout_ms;
    rig_cache_unlock(rig);
}

/* A passive alternate is meaningful only alongside the current observation.
 * It cannot satisfy a targeted read of a named register or receiver. */
int rig_get_cached_status(RIG *rig, struct rig_passive_status *status)
{
    struct rig_cache *cache = CACHE(rig);
    rig_cache_lock(rig);
    int timeout = cache->timeout_ms;
    bool fresh = cache->passive_valid
                 && (timeout == HAMLIB_CACHE_ALWAYS
                     || (elapsed_ms(&cache->time_passive, HAMLIB_ELAPSED_GET) < timeout
                         && elapsed_ms(&cache->current.time_freq, HAMLIB_ELAPSED_GET) < timeout
                         && elapsed_ms(&cache->current.time_mode, HAMLIB_ELAPSED_GET) < timeout));

    if (fresh) { *status = cache->passive; }

    rig_cache_unlock(rig);
    return fresh;
}

/* A current read outside a validated poll has no receiver identity. */
void rig_prepare_current_poll(RIG *rig, vfo_t active, bool refresh)
{
    struct rig_cache *cache = CACHE(rig);
    rig_cache_lock(rig);

    if (refresh || active != cache->current_receiver)
    {
        invalidate_fields(&cache->current, VALID_ALL);
        cache->passive_valid = false;
    }

    rig_cache_unlock(rig);
}

void rig_set_cached_status(RIG *rig, const struct rig_passive_status *status,
                           bool include_other)
{
    struct rig_cache *cache = CACHE(rig);
    rig_cache_lock(rig);
    cache->current_receiver = status->active;

    if (include_other)
    {
        cache->passive = *status;
        cache->passive_valid = cache->current.valid == VALID_ALL;
        elapsed_ms(&cache->time_passive, HAMLIB_ELAPSED_SET);
    }

    rig_cache_unlock(rig);
}

void rig_invalidate_cache_vfo(RIG *rig)
{
    rig_cache_lock(rig);

    if (rig_has_independent_main_sub_vfos(rig))
    {
        route_independent_cache(CACHE(rig), RIG_VFO_ALL, VALID_ALL, NULL);
    }

    if (rig_is_k4_family(rig))
    {
        CACHE(rig)->observed_vfo = RIG_VFO_NONE;
    }

    elapsed_ms(&CACHE(rig)->time_vfo, HAMLIB_ELAPSED_INVALIDATE);
    rig_cache_unlock(rig);
}

void rig_set_cache_ptt(RIG *rig, ptt_t ptt)
{
    struct rig_cache *cachep = CACHE(rig);

    rig_cache_lock(rig);
    cachep->ptt = ptt;
    cachep->ptt_pending = false;
    elapsed_ms(&cachep->time_ptt, HAMLIB_ELAPSED_SET);
    rig_cache_unlock(rig);
}

void rig_invalidate_cache_ptt(RIG *rig)
{
    struct rig_cache *cachep = CACHE(rig);

    rig_cache_lock(rig);
    cachep->ptt_pending = rig_is_k4_family(rig);
    elapsed_ms(&cachep->time_ptt, HAMLIB_ELAPSED_INVALIDATE);
    rig_cache_unlock(rig);
}

void rig_invalidate_cache(RIG *rig)
{
    struct rig_cache *cachep = CACHE(rig);

    rig_cache_lock(rig);

    if (rig_has_independent_main_sub_vfos(rig))
    {
        route_independent_cache(cachep, RIG_VFO_ALL, VALID_ALL, NULL);
    }

    elapsed_ms(&cachep->main_a.time_freq, HAMLIB_ELAPSED_INVALIDATE);
    elapsed_ms(&cachep->main_b.time_freq, HAMLIB_ELAPSED_INVALIDATE);
    elapsed_ms(&cachep->sub_a.time_freq, HAMLIB_ELAPSED_INVALIDATE);
    elapsed_ms(&cachep->sub_b.time_freq, HAMLIB_ELAPSED_INVALIDATE);
    elapsed_ms(&cachep->time_vfo, HAMLIB_ELAPSED_INVALIDATE);
    elapsed_ms(&cachep->main_a.time_mode, HAMLIB_ELAPSED_INVALIDATE);
    elapsed_ms(&cachep->main_b.time_mode, HAMLIB_ELAPSED_INVALIDATE);
    elapsed_ms(&cachep->main_c.time_mode, HAMLIB_ELAPSED_INVALIDATE);
    elapsed_ms(&cachep->sub_a.time_mode, HAMLIB_ELAPSED_INVALIDATE);
    elapsed_ms(&cachep->sub_b.time_mode, HAMLIB_ELAPSED_INVALIDATE);
    elapsed_ms(&cachep->sub_c.time_mode, HAMLIB_ELAPSED_INVALIDATE);
    elapsed_ms(&cachep->main_a.time_width, HAMLIB_ELAPSED_INVALIDATE);
    elapsed_ms(&cachep->main_b.time_width, HAMLIB_ELAPSED_INVALIDATE);
    elapsed_ms(&cachep->main_c.time_width, HAMLIB_ELAPSED_INVALIDATE);
    elapsed_ms(&cachep->sub_a.time_width, HAMLIB_ELAPSED_INVALIDATE);
    elapsed_ms(&cachep->sub_b.time_width, HAMLIB_ELAPSED_INVALIDATE);
    elapsed_ms(&cachep->sub_c.time_width, HAMLIB_ELAPSED_INVALIDATE);
    elapsed_ms(&cachep->time_ptt, HAMLIB_ELAPSED_INVALIDATE);
    elapsed_ms(&cachep->time_split, HAMLIB_ELAPSED_INVALIDATE);
    rig_cache_unlock(rig);
}

void rig_get_cache_ptt(RIG *rig, ptt_t *ptt, int *cache_ms,
                       int *timeout_ms)
{
    struct rig_cache *cachep = CACHE(rig);

    rig_cache_lock(rig);
    *ptt = cachep->ptt;
    *cache_ms = cachep->ptt_pending ? INT_MAX
                : elapsed_ms(&cachep->time_ptt, HAMLIB_ELAPSED_GET);
    *timeout_ms = cachep->timeout_ms;
    rig_cache_unlock(rig);
}

void rig_set_cache_split(RIG *rig, split_t split, vfo_t split_vfo)
{
    struct rig_cache_routing_snapshot routing;

    rig_cache_lock(rig);
    rig_get_cache_routing_snapshot_locked(rig, &routing);
    routing.tx_vfo = split_vfo;
    routing.split = split;
    routing.split_vfo = split_vfo;
    rig_publish_routing_state_locked(rig, ROUTING_TX | ROUTING_SPLIT,
                                     &routing);
    rig_cache_unlock(rig);
}

void rig_set_split_routing_state(RIG *rig, split_t split, vfo_t rx_vfo,
                                 vfo_t tx_vfo)
{
    struct rig_cache_routing_snapshot routing =
    {
        .rx_vfo = rx_vfo,
        .tx_vfo = tx_vfo,
        .split = split,
        .split_vfo = tx_vfo
    };

    rig_cache_lock(rig);
    rig_publish_routing_state_locked(
        rig, ROUTING_RX | ROUTING_TX | ROUTING_SPLIT, &routing);
    rig_cache_unlock(rig);
}

void rig_get_cache_split(RIG *rig, split_t *split, vfo_t *split_vfo,
                         int *cache_ms, int *timeout_ms)
{
    struct rig_cache *cachep = CACHE(rig);

    rig_cache_lock(rig);
    *split = cachep->split;
    *split_vfo = cachep->split_vfo;
    *cache_ms = elapsed_ms(&cachep->time_split, HAMLIB_ELAPSED_GET);
    *timeout_ms = cachep->timeout_ms;
    rig_cache_unlock(rig);
}

void rig_set_cache_satmode(RIG *rig, int satmode)
{
    rig_cache_lock(rig);

    if (rig_has_independent_main_sub_vfos(rig) && CACHE(rig)->satmode != satmode)
    {
        route_independent_cache(CACHE(rig), RIG_VFO_ALL, VALID_ALL, NULL);
    }

    CACHE(rig)->satmode = satmode;
    rig_cache_unlock(rig);
}

int rig_get_cache_satmode(RIG *rig)
{
    int satmode;

    rig_cache_lock(rig);
    satmode = CACHE(rig)->satmode;
    rig_cache_unlock(rig);
    return satmode;
}

void rig_get_cache_routing_snapshot(
    RIG *rig, struct rig_cache_routing_snapshot *snapshot)
{
    rig_cache_lock(rig);
    rig_get_cache_routing_snapshot_locked(rig, snapshot);
    rig_cache_unlock(rig);
}

static void rig_get_cache_snapshot_locked(RIG *rig,
        struct rig_cache_snapshot *snapshot)
{
    struct rig_cache *cachep = CACHE(rig);

    snapshot->current_vfo = cachep->current_vfo;
    snapshot->observed_vfo = cachep->observed_vfo;
    snapshot->rx_vfo = cachep->rx_vfo;
    snapshot->tx_vfo = cachep->tx_vfo;
    snapshot->freqCurr = cachep->current.freq;
    snapshot->freqMain = cachep->main_selected.freq;
    snapshot->freqSub = cachep->sub_selected.freq;
    snapshot->freqOther = cachep->other.freq;
    snapshot->freqMainA = cachep->main_a.freq;
    snapshot->freqMainB = cachep->main_b.freq;
    snapshot->freqMainC = cachep->main_c.freq;
    snapshot->freqSubA = cachep->sub_a.freq;
    snapshot->freqSubB = cachep->sub_b.freq;
    snapshot->freqSubC = cachep->sub_c.freq;
    snapshot->freqMem = cachep->mem.freq;
    snapshot->modeCurr = cachep->current.mode;
    snapshot->modeMain = cachep->main_selected.mode;
    snapshot->modeSub = cachep->sub_selected.mode;
    snapshot->modeOther = cachep->other.mode;
    snapshot->modeMainA = cachep->main_a.mode;
    snapshot->modeMainB = cachep->main_b.mode;
    snapshot->modeMainC = cachep->main_c.mode;
    snapshot->modeSubA = cachep->sub_a.mode;
    snapshot->modeSubB = cachep->sub_b.mode;
    snapshot->modeSubC = cachep->sub_c.mode;
    snapshot->modeMem = cachep->mem.mode;
    snapshot->widthCurr = cachep->current.width;
    snapshot->widthMain = cachep->main_selected.width;
    snapshot->widthSub = cachep->sub_selected.width;
    snapshot->widthOther = cachep->other.width;
    snapshot->widthMainA = cachep->main_a.width;
    snapshot->widthMainB = cachep->main_b.width;
    snapshot->widthMainC = cachep->main_c.width;
    snapshot->widthSubA = cachep->sub_a.width;
    snapshot->widthSubB = cachep->sub_b.width;
    snapshot->widthSubC = cachep->sub_c.width;
    snapshot->widthMem = cachep->mem.width;
    snapshot->ptt = cachep->ptt;
    snapshot->split = cachep->split;
    snapshot->split_vfo = cachep->split_vfo;
    snapshot->satmode = cachep->satmode;
}

void rig_get_cache_snapshot(RIG *rig, struct rig_cache_snapshot *snapshot)
{
    rig_cache_lock(rig);
    rig_get_cache_snapshot_locked(rig, snapshot);
    rig_cache_unlock(rig);
}

static void rig_cache_show_snapshot(RIG *rig,
                                    const struct rig_cache_snapshot *cachep,
                                    const char *func, int line)
{
    rig_debug(RIG_DEBUG_CACHE,
              "%s(%d): freqMainA=%.0f, modeMainA=%s, widthMainA=%d\n", func, line,
              cachep->freqMainA, rig_strrmode(cachep->modeMainA),
              (int)cachep->widthMainA);
    rig_debug(RIG_DEBUG_CACHE,
              "%s(%d): freqMainB=%.0f, modeMainB=%s, widthMainB=%d\n", func, line,
              cachep->freqMainB, rig_strrmode(cachep->modeMainB),
              (int)cachep->widthMainB);

    if (STATE(rig)->vfo_list & RIG_VFO_SUB_A)
    {
        rig_debug(RIG_DEBUG_CACHE,
                  "%s(%d): freqSubA=%.0f, modeSubA=%s, widthSubA=%d\n", func, line,
                  cachep->freqSubA, rig_strrmode(cachep->modeSubA),
                  (int)cachep->widthSubA);
        rig_debug(RIG_DEBUG_CACHE,
                  "%s(%d): freqSubB=%.0f, modeSubB=%s, widthSubB=%d\n", func, line,
                  cachep->freqSubB, rig_strrmode(cachep->modeSubB),
                  (int)cachep->widthSubB);
    }
}

void rig_cache_show(RIG *rig, const char *func, int line)
{
    struct rig_cache_snapshot snapshot;

    rig_get_cache_snapshot(rig, &snapshot);
    rig_cache_show_snapshot(rig, &snapshot, func, line);
}

/*! @} */
