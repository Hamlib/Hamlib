/*
 * Hamlib VFO cache semantics tests
 * Copyright (c) 2026 by Hamlib Team
 *
 * This library is free software; you can redistribute it and/or
 * modify it under the terms of the GNU Lesser General Public
 * License as published by the Free Software Foundation; either
 * version 2.1 of the License, or (at your option) any later version.
 */

#include <stdio.h>
#include <pthread.h>
#include <errno.h>
#include <time.h>

#include "hamlib/rig.h"
#include "hamlib/riglist.h"
#include "hamlib/rig_state.h"
#include "cache.h"

static int (*dummy_get_vfo)(RIG *, vfo_t *);
static int get_vfo_calls;
static int set_vfo_calls;

static int failing_get_vfo(RIG *rig, vfo_t *vfo)
{
    (void)rig;
    *vfo = RIG_VFO_B;
    return -RIG_EIO;
}

static int counting_get_vfo(RIG *rig, vfo_t *vfo)
{
    get_vfo_calls++;
    return dummy_get_vfo(rig, vfo);
}

static int counting_set_vfo(RIG *rig, vfo_t vfo)
{
    (void)rig;
    (void)vfo;
    set_vfo_calls++;
    return RIG_OK;
}

static int check_status(const char *operation, int status)
{
    if (status == RIG_OK)
    {
        return 0;
    }

    fprintf(stderr, "%s failed: %s\n", operation, rigerror(status));
    return 1;
}

static int check_info(RIG *rig, vfo_t vfo, freq_t frequency, rmode_t mode,
                      pbwidth_t width)
{
    freq_t actual_freq = 0;
    rmode_t actual_mode = RIG_MODE_NONE;
    pbwidth_t actual_width = 0;
    split_t split = RIG_SPLIT_OFF;
    int satmode = -1;
    int ret = rig_get_vfo_info(rig, vfo, &actual_freq, &actual_mode,
                               &actual_width, &split, &satmode);

    if (ret != RIG_OK || actual_freq != frequency || actual_mode != mode
            || actual_width != width || split != RIG_SPLIT_ON || satmode != 0
            || set_vfo_calls != 0)
    {
        fprintf(stderr, "%s poll returned %d, %.0f Hz, %s, %ld Hz, split %d, "
                        "satmode %d, %d selections\n", rig_strvfo(vfo), ret, actual_freq,
                rig_strrmode(actual_mode), (long)actual_width, split, satmode,
                set_vfo_calls);
        return 1;
    }

    return 0;
}

static int passive_get_mode_calls;
static int (*poll_get_mode)(RIG *, vfo_t, rmode_t *, pbwidth_t *);

static int counting_poll_mode(RIG *rig, vfo_t vfo, rmode_t *mode, pbwidth_t *width)
{
    ++passive_get_mode_calls;
    return poll_get_mode(rig, vfo, mode, width);
}

static int selecting_poll_mode(RIG *rig, vfo_t vfo, rmode_t *mode, pbwidth_t *width)
{
    (void)vfo;
    (void)mode;
    (void)width;
    return rig_set_vfo(rig, RIG_VFO_A);
}

static int failing_poll_mode(RIG *rig, vfo_t vfo, rmode_t *mode, pbwidth_t *width)
{
    (void)rig;
    (void)vfo;
    (void)mode;
    (void)width;
    return -RIG_EIO;
}

struct poll_selection
{
    RIG *rig;
    pthread_mutex_t mutex;
    pthread_cond_t cond;
    int started;
    int checkpoint;
    int lock_status;
    int status;
};

static struct poll_selection selection;

static void *select_during_poll(void *arg)
{
    struct poll_selection *test = arg;
    pthread_mutex_lock(&test->mutex);
    while (!test->started) { pthread_cond_wait(&test->cond, &test->mutex); }
    pthread_mutex_unlock(&test->mutex);
    int ret = pthread_mutex_trylock(&STATE(test->rig)->api_mutex);
    if (ret == 0) { pthread_mutex_unlock(&STATE(test->rig)->api_mutex); }
    pthread_mutex_lock(&test->mutex);
    test->lock_status = ret;
    test->checkpoint = 1;
    pthread_cond_signal(&test->cond);
    pthread_mutex_unlock(&test->mutex);
    test->status = rig_set_vfo(test->rig, RIG_VFO_A);
    return NULL;
}

static int concurrent_poll_mode(RIG *rig, vfo_t vfo, rmode_t *mode, pbwidth_t *width)
{
    /* Expose the gap between nested getters while preserving the outer poll. */
    rig_lock(rig, 0);
    struct timespec deadline;
    clock_gettime(CLOCK_REALTIME, &deadline);
    deadline.tv_sec += 5;
    pthread_mutex_lock(&selection.mutex);
    selection.started = 1;
    pthread_cond_signal(&selection.cond);
    int ret = 0;
    while (!selection.checkpoint && !ret)
    {
        ret = pthread_cond_timedwait(&selection.cond, &selection.mutex, &deadline);
    }
    pthread_mutex_unlock(&selection.mutex);
    rig_lock(rig, 1);
    if (ret) { return -RIG_ETIMEOUT; }
    return poll_get_mode(rig, vfo, mode, width);
}

static int test_info_polling(RIG *rig)
{
    struct rig_caps *dummy = rig->caps;
    struct rig_caps caps = *dummy;
    int result = 1;
    freq_t freq;
    rmode_t mode;
    pbwidth_t width;
    split_t split;
    int satmode;

    rig->caps = &caps;
    caps.set_vfo = counting_set_vfo;
    set_vfo_calls = 0;
    STATE(rig)->targetable_vfo = caps.targetable_vfo = 0;

    if (rig_set_split_vfo(rig, RIG_VFO_A, RIG_SPLIT_ON, RIG_VFO_B)
            || check_info(rig, RIG_VFO_B, 0, RIG_MODE_NONE, 0)
            || check_info(rig, RIG_VFO_B, 0, RIG_MODE_NONE, 0))
    {
        goto done;
    }

    STATE(rig)->targetable_vfo = caps.targetable_vfo = RIG_TARGETABLE_FREQ | RIG_TARGETABLE_MODE;

    /* Program the simulated radio independently of the frontend cache. */
    if (dummy->set_freq(rig, RIG_VFO_MAIN_B, 14100000)
            || dummy->set_mode(rig, RIG_VFO_MAIN_B, RIG_MODE_USB, 2400)
            || dummy->set_freq(rig, RIG_VFO_SUB_B, 7100000)
            || dummy->set_mode(rig, RIG_VFO_SUB_B, RIG_MODE_LSB, 1800)
            || dummy->set_freq(rig, RIG_VFO_C, 3505000)
            || dummy->set_mode(rig, RIG_VFO_C, RIG_MODE_CW, 500)
            || check_info(rig, RIG_VFO_MAIN_B, 14100000, RIG_MODE_USB, 2400)
            || check_info(rig, RIG_VFO_SUB_B, 7100000, RIG_MODE_LSB, 1800)
            || check_info(rig, RIG_VFO_C, 3505000, RIG_MODE_CW, 500))
    {
        goto done;
    }

    STATE(rig)->targetable_vfo = caps.targetable_vfo = 0;

    if (dummy->set_freq(rig, RIG_VFO_B, 14200000)
            || dummy->set_mode(rig, RIG_VFO_B, RIG_MODE_AM, 6000)
            || check_info(rig, RIG_VFO_B, 14100000, RIG_MODE_USB, 2400)
            || check_info(rig, RIG_VFO_B, 14100000, RIG_MODE_USB, 2400))
    {
        goto done;
    }

    STATE(rig)->targetable_vfo = caps.targetable_vfo = RIG_TARGETABLE_FREQ;

    if (check_info(rig, RIG_VFO_B, 14200000, RIG_MODE_USB, 2400))
    {
        goto done;
    }

    STATE(rig)->targetable_vfo = caps.targetable_vfo = RIG_TARGETABLE_MODE;

    if (dummy->set_freq(rig, RIG_VFO_B, 14250000)
            || check_info(rig, RIG_VFO_B, 14200000, RIG_MODE_AM, 6000))
    {
        goto done;
    }

    caps.get_mode = NULL;

    if (rig_get_vfo_info(rig, RIG_VFO_C, &freq, &mode, &width, &split,
                         &satmode) != -RIG_ENAVAIL)
    {
        fprintf(stderr, "poll did not propagate the missing mode getter\n");
        goto done;
    }

    caps.get_mode = dummy->get_mode;
    STATE(rig)->targetable_vfo = caps.targetable_vfo = 0;

    if (dummy->set_vfo(rig, RIG_VFO_B)
            || check_info(rig, RIG_VFO_CURR, 14250000, RIG_MODE_AM, 6000)
            || check_info(rig, RIG_VFO_C, 3505000, RIG_MODE_CW, 500)
            || rig_set_freq(rig, RIG_VFO_CURR, 14260000)
            || dummy->get_freq(rig, RIG_VFO_B, &freq) || freq != 14260000
            || dummy->get_freq(rig, RIG_VFO_C, &freq) || freq != 3505000
            || set_vfo_calls != 0)
    {
        fprintf(stderr, "poll changed the destination of the next write\n");
        goto done;
    }

    /* Runtime restrictions override static capability advertisements. */
    STATE(rig)->targetable_vfo = 0;
    caps.targetable_vfo = RIG_TARGETABLE_FREQ | RIG_TARGETABLE_MODE;
    poll_get_mode = dummy->get_mode;
    caps.get_mode = counting_poll_mode;
    passive_get_mode_calls = 0;
    if (check_info(rig, RIG_VFO_C, 3505000, RIG_MODE_CW, 500)
            || passive_get_mode_calls != 0) { goto done; }

    STATE(rig)->targetable_vfo = caps.targetable_vfo;
    caps.rig_model = RIG_MODEL_NETRIGCTL;
    STATE(rig)->vfo_opt = 0;
    if (check_info(rig, RIG_VFO_C, 3505000, RIG_MODE_CW, 500)
            || passive_get_mode_calls != 0) { goto done; }

    caps.rig_model = RIG_MODEL_IC9700;
    vfo_t saved_list = STATE(rig)->vfo_list;
    STATE(rig)->vfo_list |= RIG_VFO_MAIN | RIG_VFO_SUB | RIG_VFO_A | RIG_VFO_B;
    if (check_info(rig, RIG_VFO_SUB_B, 7100000, RIG_MODE_LSB, 1800)
            || passive_get_mode_calls != 0)
    {
        STATE(rig)->vfo_list = saved_list;
        goto done;
    }
    STATE(rig)->vfo_list = saved_list;
    caps.rig_model = dummy->rig_model;

    /* A backend may discover that a targeted command needs selection. */
    caps.get_vfo = NULL;
    caps.get_mode = selecting_poll_mode;
    if (check_info(rig, RIG_VFO_C, 3505000, RIG_MODE_CW, 500)
            || check_info(rig, RIG_VFO_C, 3505000, RIG_MODE_CW, 500)
            || set_vfo_calls != 0) { goto done; }

    caps.get_mode = failing_poll_mode;
    if (rig_get_vfo_info(rig, RIG_VFO_C, &freq, &mode, &width, &split, &satmode)
            != -RIG_EIO || rig_set_vfo(rig, RIG_VFO_A) != RIG_OK
            || set_vfo_calls != 1 || dummy->set_vfo(rig, RIG_VFO_B) != RIG_OK)
    {
        fprintf(stderr, "failed poll leaked its selection scope\n");
        goto done;
    }
    set_vfo_calls = 0;
    caps.get_mode = concurrent_poll_mode;
    selection.rig = rig;
    pthread_mutex_init(&selection.mutex, NULL);
    pthread_cond_init(&selection.cond, NULL);
    pthread_t thread;
    if (pthread_create(&thread, NULL, select_during_poll, &selection)) { goto done; }
    int poll_ret = rig_get_vfo_info(rig, RIG_VFO_B, &freq, &mode, &width, &split,
                                    &satmode);
    pthread_join(thread, NULL);
    pthread_cond_destroy(&selection.cond);
    pthread_mutex_destroy(&selection.mutex);
    if (poll_ret || selection.status || selection.lock_status != EBUSY
            || set_vfo_calls != 1)
    {
        fprintf(stderr, "poll did not serialize receiver selection\n");
        goto done;
    }

    if (rig_set_freq(rig, RIG_VFO_CURR, 14270000)
            || dummy->get_freq(rig, RIG_VFO_A, &freq) || freq != 14270000)
    {
        fprintf(stderr, "write did not follow the selection after polling\n");
        goto done;
    }

    result = 0;

done:
    STATE(rig)->targetable_vfo = dummy->targetable_vfo;
    rig->caps = dummy;
    return result;
}

int main(void)
{
    RIG *rig;
    int (*dummy_set_vfo)(RIG *, vfo_t);
    vfo_t vfo;
    int age_before;
    int age_after;
    int timeout_ms;
    int result = 1;

    rig_set_debug(RIG_DEBUG_ERR);

    if (check_status("rig_load_backend", rig_load_backend("dummy")))
    {
        return 1;
    }

    rig = rig_init(RIG_MODEL_DUMMY);

    if (rig == NULL || check_status("rig_open", rig_open(rig)))
    {
        fprintf(stderr, "failed to open Dummy rig\n");
        return 1;
    }

    dummy_get_vfo = rig->caps->get_vfo;
    dummy_set_vfo = rig->caps->set_vfo;

    if (check_status("disable VFO cache",
                     rig_set_cache_timeout_ms(rig, HAMLIB_CACHE_ALL, 0)))
    {
        goto cleanup;
    }

    if (test_info_polling(rig)
            || dummy_set_vfo(rig, RIG_VFO_A) != RIG_OK
            || rig_set_split_vfo(rig, RIG_VFO_A, RIG_SPLIT_OFF, RIG_VFO_A))
    {
        goto cleanup;
    }

    rig->caps->get_vfo = failing_get_vfo;
    vfo = RIG_VFO_MEM;

    if (rig_get_vfo(rig, &vfo) != -RIG_EIO || vfo != RIG_VFO_MEM)
    {
        fprintf(stderr, "failed get_vfo changed its caller output\n");
        goto cleanup;
    }

    rig->caps->set_vfo = counting_set_vfo;
    set_vfo_calls = 0;

    if (check_status("set VFO after failed equality probe",
                     rig_set_vfo(rig, RIG_VFO_B)) || set_vfo_calls != 1)
    {
        fprintf(stderr, "failed equality probe suppressed set_vfo\n");
        goto cleanup;
    }

    rig->caps->get_vfo = dummy_get_vfo;
    rig->caps->set_vfo = dummy_set_vfo;

    if (check_status("restore Dummy VFO A",
                     dummy_set_vfo(rig, RIG_VFO_A))
            || check_status("observe VFO A", rig_get_vfo(rig, &vfo))
            || check_status("set VFO cache timeout",
                            rig_set_cache_timeout_ms(rig, HAMLIB_CACHE_ALL,
                                    1000)))
    {
        goto cleanup;
    }

    rig->caps->get_vfo = counting_get_vfo;
    get_vfo_calls = 0;

    if (check_status("toggle current VFO",
                     rig_vfo_op(rig, RIG_VFO_CURR, RIG_OP_TOGGLE))
            || check_status("query toggled VFO", rig_get_vfo(rig, &vfo)))
    {
        goto cleanup;
    }

    if (vfo != RIG_VFO_B || get_vfo_calls != 1)
    {
        fprintf(stderr, "successful TOGGLE did not invalidate VFO freshness\n");
        goto cleanup;
    }

    if (check_status("disable VFO cache again",
                     rig_set_cache_timeout_ms(rig, HAMLIB_CACHE_ALL, 0))
            || check_status("observe VFO B", rig_get_vfo(rig, &vfo)))
    {
        goto cleanup;
    }

    hl_usleep(25 * 1000);
    rig_get_cached_vfo(rig, &vfo, &age_before, &timeout_ms);

    if (check_status("exchange VFO contents",
                     rig_vfo_op(rig, RIG_VFO_CURR, RIG_OP_XCHG)))
    {
        goto cleanup;
    }

    rig_get_cached_vfo(rig, &vfo, &age_after, &timeout_ms);

    if (age_after < age_before)
    {
        fprintf(stderr, "XCHG incorrectly refreshed VFO freshness\n");
        goto cleanup;
    }

    result = 0;

cleanup:
    rig->caps->get_vfo = dummy_get_vfo;
    rig->caps->set_vfo = dummy_set_vfo;
    rig_close(rig);
    rig_cleanup(rig);
    return result;
}
