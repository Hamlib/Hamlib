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

#include <limits.h>
#include <pthread.h>
#include <stdlib.h>

#define CHECK_RIG_ARG(r) (!(r) || !(r)->caps || !STATE(r)->comm_state)
#define CACHE(r) ((r)->cache_addr)

struct vfo_cache
{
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
    struct vfo_cache main_a, main_b, main_c;
    struct vfo_cache sub_a, sub_b, sub_c;
    struct vfo_cache mem;
    ptt_t ptt;
    split_t split;
    vfo_t split_vfo;
    struct timespec time_vfo;
    struct timespec time_ptt;
    struct timespec time_split;
    int satmode;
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

/* A single bit identifies a cache slot. Multiple bits describe the
 * possible destinations of a write whose exact target is unknown. */
static vfo_t resolve_scope_locked(RIG *rig, vfo_t vfo, vfo_t current)
{
    struct rig_cache *cache = CACHE(rig);
    const vfo_t main_pair = RIG_VFO_MAIN_A | RIG_VFO_MAIN_B;
    const vfo_t sub_pair = RIG_VFO_SUB_A | RIG_VFO_SUB_B;

    if (vfo == RIG_VFO_TX) { vfo = cache->tx_vfo; }

    if (vfo == RIG_VFO_CURR) { vfo = current; }

    /* Only the resolver may construct a mask of possible slots. */
    if (vfo != RIG_VFO_TX && (vfo & (vfo - 1))) { return RIG_VFO_NONE; }

    if (vfo == RIG_VFO_OTHER)
    {
        vfo = rig_other_vfo(rig, current, cache->satmode);
    }

    if (!rig_has_hierarchical_vfos(rig))
    {
        switch (vfo)
        {
        case RIG_VFO_CURR:
        case RIG_VFO_NONE:
        case RIG_VFO_VFO:
        case RIG_VFO_A:
        case RIG_VFO_MAIN:
            return RIG_VFO_MAIN_A;

        case RIG_VFO_SUB:
            return cache->satmode ? RIG_VFO_SUB_A : RIG_VFO_MAIN_B;

        case RIG_VFO_B:
            return RIG_VFO_MAIN_B;

        case RIG_VFO_C:
            return RIG_VFO_MAIN_C;

        case RIG_VFO_TX:
            return RIG_VFO_NONE;

        default:
            return vfo;
        }
    }

    if (vfo == RIG_VFO_MEM || vfo == RIG_VFO_ALL) { return vfo; }

    if (cache->satmode)
    {
        if (vfo == RIG_VFO_MAIN || vfo == RIG_VFO_A) { return RIG_VFO_MAIN_A; }

        if (vfo == RIG_VFO_SUB || vfo == RIG_VFO_B) { return RIG_VFO_SUB_A; }

        return RIG_VFO_MAIN_A | RIG_VFO_SUB_A;
    }

    switch (vfo)
    {
    case RIG_VFO_MAIN:
        return current & main_pair ? current : main_pair;

    case RIG_VFO_SUB:
        return current & sub_pair ? current : sub_pair;

    case RIG_VFO_A:
    case RIG_VFO_B:
        if (current & (main_pair | RIG_VFO_MAIN))
        {
            return rig_vfo_on_receiver(RIG_VFO_MAIN, vfo);
        }

        if (current & (sub_pair | RIG_VFO_SUB))
        {
            return rig_vfo_on_receiver(RIG_VFO_SUB, vfo);
        }

        return vfo == RIG_VFO_A ? RIG_VFO_MAIN_A | RIG_VFO_SUB_A
               : RIG_VFO_MAIN_B | RIG_VFO_SUB_B;

    case RIG_VFO_OTHER:
        if (current == RIG_VFO_MAIN) { return main_pair; }

        if (current == RIG_VFO_SUB) { return sub_pair; }

        return VFO_DUAL;

    case RIG_VFO_CURR:
    case RIG_VFO_NONE:
    case RIG_VFO_VFO:
    case RIG_VFO_TX:
        return VFO_DUAL;

    default:
        return vfo;
    }
}

static vfo_t cache_scope_locked(RIG *rig, vfo_t vfo)
{
    return resolve_scope_locked(rig, vfo, CACHE(rig)->current_vfo);
}

/* A panel change can precede a live write or unsolicited event. The
 * last selected band and letter cannot identify the affected register. */
static vfo_t cache_write_scope_locked(RIG *rig, vfo_t vfo)
{
    vfo_t current = CACHE(rig)->current_vfo;

    if (rig_has_hierarchical_vfos(rig) && current != RIG_VFO_MEM)
    {
        current = RIG_VFO_CURR;
    }

    return resolve_scope_locked(rig, vfo, current);
}

static struct vfo_cache *cache_entry(struct rig_cache *cache, vfo_t slot)
{
    switch (slot)
    {
    case RIG_VFO_MAIN_A: return &cache->main_a;

    case RIG_VFO_MAIN_B: return &cache->main_b;

    case RIG_VFO_MAIN_C: return &cache->main_c;

    case RIG_VFO_SUB_A: return &cache->sub_a;

    case RIG_VFO_SUB_B: return &cache->sub_b;

    case RIG_VFO_SUB_C: return &cache->sub_c;

    case RIG_VFO_MEM: return &cache->mem;

    case RIG_VFO_OTHER: return &cache->other;

    default: return NULL;
    }
}

vfo_t rig_cache_slot(RIG *rig, vfo_t vfo)
{
    rig_cache_lock(rig);
    vfo_t scope = cache_scope_locked(rig, vfo);
    rig_cache_unlock(rig);
    return scope & (scope - 1) ? RIG_VFO_NONE : scope;
}

static void invalidate_scope_locked(RIG *rig, vfo_t scope, bool frequency,
                                    bool mode)
{
    static const vfo_t slots[] =
    {
        RIG_VFO_MAIN_A, RIG_VFO_MAIN_B, RIG_VFO_MAIN_C,
        RIG_VFO_SUB_A, RIG_VFO_SUB_B, RIG_VFO_SUB_C,
        RIG_VFO_MEM, RIG_VFO_CURR, RIG_VFO_OTHER
    };
    struct rig_cache *cache = CACHE(rig);
    bool clear = rig_has_hierarchical_vfos(rig);

    if (scope & cache_scope_locked(rig, RIG_VFO_CURR))
    {
        scope |= RIG_VFO_CURR;
    }

    for (size_t i = 0; i < sizeof(slots) / sizeof(slots[0]); i++)
    {
        vfo_t slot = slots[i];

        if (!(scope & RIG_VFO_ALL) && !(slot & scope)) { continue; }

        struct vfo_cache *entry = slot == RIG_VFO_CURR ? &cache->current
                                  : cache_entry(cache, slot);

        if (frequency)
        {
            if (clear) { entry->freq = 0; }

            elapsed_ms(&entry->time_freq, HAMLIB_ELAPSED_INVALIDATE);
        }

        if (mode)
        {
            if (clear)
            {
                entry->mode = RIG_MODE_NONE;
                entry->width = 0;
            }

            elapsed_ms(&entry->time_mode, HAMLIB_ELAPSED_INVALIDATE);
            elapsed_ms(&entry->time_width, HAMLIB_ELAPSED_INVALIDATE);
        }
    }
}

static void update_mode_cache_entry(struct vfo_cache *entry, rmode_t mode,
                                    pbwidth_t width,
                                    enum cache_width_action width_action)
{
    entry->mode = mode;
    elapsed_ms(&entry->time_mode, HAMLIB_ELAPSED_SET);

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
    struct rig_cache *cache = CACHE(rig);
    int retval = RIG_OK;

    rig_cache_lock(rig);
    vfo_t scope = cache_write_scope_locked(rig, vfo);
    struct vfo_cache *entry = cache_entry(cache, scope);

    if (invalidate_mode || scope == RIG_VFO_ALL || (scope & (scope - 1)))
    {
        invalidate_scope_locked(rig, scope, false, true);
    }
    else if (entry)
    {
        update_mode_cache_entry(entry, mode, width, width_action);

        if (scope == cache_scope_locked(rig, RIG_VFO_CURR))
        {
            update_mode_cache_entry(&cache->current, mode, width, width_action);
        }
    }
    else
    {
        retval = -RIG_EINTERNAL;
    }

    rig_cache_unlock(rig);
    return retval;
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
        if (width == RIG_PASSBAND_NORMAL)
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

int rig_set_cache_freq(RIG *rig, vfo_t vfo, freq_t freq)
{
    struct rig_cache *cache = CACHE(rig);
    int retval = RIG_OK;

    rig_cache_lock(rig);
    /* Flat rigs have never accepted TX as a frequency event source. */
    vfo_t scope = vfo == RIG_VFO_TX && !rig_has_hierarchical_vfos(rig)
                  ? RIG_VFO_NONE : cache_write_scope_locked(rig, vfo);
    struct vfo_cache *entry = cache_entry(cache, scope);

    if (scope == RIG_VFO_ALL)
    {
        invalidate_scope_locked(rig, scope, true, true);
        elapsed_ms(&cache->time_vfo, HAMLIB_ELAPSED_INVALIDATE);
        elapsed_ms(&cache->time_ptt, HAMLIB_ELAPSED_INVALIDATE);
        elapsed_ms(&cache->time_split, HAMLIB_ELAPSED_INVALIDATE);
    }
    else if (scope & (scope - 1))
    {
        invalidate_scope_locked(rig, scope, true, false);
    }
    else if (entry && scope != RIG_VFO_OTHER)
    {
        entry->freq = freq;
        elapsed_ms(&entry->time_freq, freq == 0 ? HAMLIB_ELAPSED_INVALIDATE
                   : HAMLIB_ELAPSED_SET);

        if (scope == cache_scope_locked(rig, RIG_VFO_CURR))
        {
            cache->current.freq = freq;
            cache->current.time_freq = entry->time_freq;
        }
    }
    else if (!entry)
    {
        retval = -RIG_EINVAL;
    }

    rig_cache_unlock(rig);

    if (retval != RIG_OK)
    {
        rig_debug(RIG_DEBUG_WARN, "%s: unknown vfo=%s\n", __func__, rig_strvfo(vfo));
    }

    return retval;
}

void rig_invalidate_cache_current_freq(RIG *rig)
{
    rig_cache_lock(rig);
    invalidate_scope_locked(rig, cache_scope_locked(rig, RIG_VFO_CURR),
                            true, false);
    rig_cache_unlock(rig);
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
    int retval = RIG_OK;

    if (!rig || !CACHE(rig) || !freq || !cache_ms_freq || !mode
            || !cache_ms_mode || !width || !cache_ms_width)
    {
        return -RIG_EINVAL;
    }

    rig_cache_lock(rig);
    vfo_t scope = cache_scope_locked(rig, vfo);
    struct vfo_cache *entry = cache_entry(CACHE(rig), scope);

    if (entry)
    {
        *freq = entry->freq;
        *mode = entry->mode;
        *width = entry->width;
        *cache_ms_freq = elapsed_ms(&entry->time_freq, HAMLIB_ELAPSED_GET);
        *cache_ms_mode = elapsed_ms(&entry->time_mode, HAMLIB_ELAPSED_GET);
        *cache_ms_width = elapsed_ms(&entry->time_width, HAMLIB_ELAPSED_GET);

        if (rig_has_hierarchical_vfos(rig))
        {
            if (!*freq) { *cache_ms_freq = INT_MAX; }

            if (*mode == RIG_MODE_NONE) { *cache_ms_mode = INT_MAX; }

            if (!*width) { *cache_ms_width = INT_MAX; }
        }
    }
    else if (scope & (scope - 1))
    {
        *freq = 0;
        *mode = RIG_MODE_NONE;
        *width = 0;
        *cache_ms_freq = *cache_ms_mode = *cache_ms_width = INT_MAX;
    }
    else
    {
        retval = -RIG_EINVAL;
    }

    rig_cache_unlock(rig);
    return retval;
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

    if (fields & ROUTING_CURRENT)
    {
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

void rig_invalidate_cache_vfo(RIG *rig)
{
    rig_cache_lock(rig);
    elapsed_ms(&CACHE(rig)->time_vfo, HAMLIB_ELAPSED_INVALIDATE);
    rig_cache_unlock(rig);
}

void rig_set_cache_ptt(RIG *rig, ptt_t ptt)
{
    struct rig_cache *cachep = CACHE(rig);

    rig_cache_lock(rig);
    cachep->ptt = ptt;
    elapsed_ms(&cachep->time_ptt, HAMLIB_ELAPSED_SET);
    rig_cache_unlock(rig);
}

void rig_invalidate_cache_ptt(RIG *rig)
{
    struct rig_cache *cachep = CACHE(rig);

    rig_cache_lock(rig);
    elapsed_ms(&cachep->time_ptt, HAMLIB_ELAPSED_INVALIDATE);
    rig_cache_unlock(rig);
}

void rig_invalidate_cache(RIG *rig)
{
    struct rig_cache *cachep = CACHE(rig);

    rig_cache_lock(rig);
    invalidate_scope_locked(rig, RIG_VFO_ALL, true, true);
    elapsed_ms(&cachep->time_vfo, HAMLIB_ELAPSED_INVALIDATE);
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
    *cache_ms = elapsed_ms(&cachep->time_ptt, HAMLIB_ELAPSED_GET);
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

/* A band exchange moves both registers and their A/B selection. */
void rig_cache_band_exchange(RIG *rig)
{
    struct rig_cache_routing_snapshot routing;
    rig_cache_lock(rig);
    struct rig_cache *cache = CACHE(rig);
    rig_get_cache_routing_snapshot_locked(rig, &routing);
    vfo_t current = rig_vfo_receiver(routing.current_vfo);

    if (!current) { current = RIG_VFO_CURR; }

    routing.current_vfo = current;
    routing.rx_vfo = cache->satmode ? RIG_VFO_MAIN : current;
    routing.tx_vfo = cache->satmode ? RIG_VFO_SUB :
                     routing.split ? RIG_VFO_OTHER : current;
    routing.split_vfo = routing.tx_vfo;
    rig_publish_routing_state_locked(rig, ROUTING_CURRENT | ROUTING_RX
                                     | ROUTING_TX | ROUTING_SPLIT, &routing);
    invalidate_scope_locked(rig, VFO_DUAL, true, true);
    elapsed_ms(&cache->time_vfo, HAMLIB_ELAPSED_INVALIDATE);
    elapsed_ms(&cache->time_split, HAMLIB_ELAPSED_INVALIDATE);
    rig_cache_unlock(rig);
}

void rig_set_cache_satmode(RIG *rig, int satmode)
{
    rig_cache_lock(rig);
    struct rig_cache *cache = CACHE(rig);

    if (cache->satmode != satmode && rig_has_hierarchical_vfos(rig))
    {
        invalidate_scope_locked(rig, VFO_DUAL, true, true);
        elapsed_ms(&cache->time_vfo, HAMLIB_ELAPSED_INVALIDATE);
        struct rig_cache_routing_snapshot routing =
        {
            .current_vfo = RIG_VFO_CURR,
            .rx_vfo = satmode ? RIG_VFO_MAIN : RIG_VFO_CURR,
            .tx_vfo = satmode ? RIG_VFO_SUB : RIG_VFO_TX,
            .split = RIG_SPLIT_OFF,
            .split_vfo = satmode ? RIG_VFO_SUB : RIG_VFO_TX
        };
        rig_publish_routing_state_locked(rig, ROUTING_CURRENT | ROUTING_RX
                                         | ROUTING_TX | ROUTING_SPLIT, &routing);
        elapsed_ms(&cache->time_split, HAMLIB_ELAPSED_INVALIDATE);
    }

    cache->satmode = satmode;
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
    snapshot->freqOther = cachep->other.freq;
    snapshot->freqMainA = cachep->main_a.freq;
    snapshot->freqMainB = cachep->main_b.freq;
    snapshot->freqMainC = cachep->main_c.freq;
    snapshot->freqSubA = cachep->sub_a.freq;
    snapshot->freqSubB = cachep->sub_b.freq;
    snapshot->freqSubC = cachep->sub_c.freq;
    snapshot->freqMem = cachep->mem.freq;
    snapshot->modeCurr = cachep->current.mode;
    snapshot->modeOther = cachep->other.mode;
    snapshot->modeMainA = cachep->main_a.mode;
    snapshot->modeMainB = cachep->main_b.mode;
    snapshot->modeMainC = cachep->main_c.mode;
    snapshot->modeSubA = cachep->sub_a.mode;
    snapshot->modeSubB = cachep->sub_b.mode;
    snapshot->modeSubC = cachep->sub_c.mode;
    snapshot->modeMem = cachep->mem.mode;
    snapshot->widthCurr = cachep->current.width;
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
