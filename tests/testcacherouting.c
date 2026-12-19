/*
 * Hamlib cache snapshot concurrency tests
 * Copyright (c) 2026 by Hamlib Team
 *
 * This library is free software; you can redistribute it and/or
 * modify it under the terms of the GNU Lesser General Public
 * License as published by the Free Software Foundation; either
 * version 2.1 of the License, or (at your option) any later version.
 */

#include <pthread.h>
#include <sched.h>
#include <stdio.h>

#include "hamlib/rig.h"
#include "hamlib/riglist.h"
#include "hamlib/rig_state.h"
#include "cache.h"
#include "misc.h"
#include "rig_internal.h"

#define ITERATION_COUNT 50000
#define INVALID_CACHE_AGE_MS 10000

/* which of a VFO's cached frequency, mode and width check_vfo_cache() wants
   valid */
#define CACHED_FREQ  1
#define CACHED_MODE  2
#define CACHED_WIDTH 4
#define CACHED_ALL   (CACHED_FREQ | CACHED_MODE | CACHED_WIDTH)

struct start_gate
{
    pthread_mutex_t mutex;
    pthread_cond_t cond;
    int waiting;
    int released;
};

struct worker_args
{
    RIG *rig;
    struct start_gate *gate;
    int failed;
};

static int check_status(const char *operation, int status)
{
    if (status == RIG_OK)
    {
        return 0;
    }

    fprintf(stderr, "%s failed: %s\n", operation, rigerror(status));
    return 1;
}

static int start_gate_init(struct start_gate *gate)
{
    int status = pthread_mutex_init(&gate->mutex, NULL);

    if (status != 0)
    {
        return status;
    }

    status = pthread_cond_init(&gate->cond, NULL);

    if (status != 0)
    {
        pthread_mutex_destroy(&gate->mutex);
        return status;
    }

    gate->waiting = 0;
    gate->released = 0;
    return 0;
}

static void start_gate_wait(struct start_gate *gate)
{
    pthread_mutex_lock(&gate->mutex);
    gate->waiting++;
    pthread_cond_broadcast(&gate->cond);

    while (!gate->released)
    {
        pthread_cond_wait(&gate->cond, &gate->mutex);
    }

    pthread_mutex_unlock(&gate->mutex);
}

static void start_gate_release(struct start_gate *gate)
{
    pthread_mutex_lock(&gate->mutex);

    while (gate->waiting < 2)
    {
        pthread_cond_wait(&gate->cond, &gate->mutex);
    }

    gate->released = 1;
    pthread_cond_broadcast(&gate->cond);
    pthread_mutex_unlock(&gate->mutex);
}

static void start_gate_release_early(struct start_gate *gate)
{
    pthread_mutex_lock(&gate->mutex);
    gate->released = 1;
    pthread_cond_broadcast(&gate->cond);
    pthread_mutex_unlock(&gate->mutex);
}

static void start_gate_destroy(struct start_gate *gate)
{
    pthread_cond_destroy(&gate->cond);
    pthread_mutex_destroy(&gate->mutex);
}

static void yield_periodically(int iteration)
{
    if ((iteration & 63) == 0)
    {
        sched_yield();
    }
}

static void *write_vfo_tuple(void *arg)
{
    struct worker_args *args = (struct worker_args *)arg;
    int i;

    start_gate_wait(args->gate);

    for (i = 0; i < ITERATION_COUNT; i++)
    {
        vfo_t vfo = (i & 1) ? RIG_VFO_B : RIG_VFO_A;

        rig_set_vfo_state(args->rig, vfo, vfo);
        yield_periodically(i);
    }

    return NULL;
}

static void *read_vfo_tuple(void *arg)
{
    struct worker_args *args = (struct worker_args *)arg;
    int i;

    start_gate_wait(args->gate);

    for (i = 0; i < ITERATION_COUNT; i++)
    {
        struct rig_cache_routing_snapshot snapshot;

        rig_get_cache_routing_snapshot(args->rig, &snapshot);

        if (!((snapshot.current_vfo == RIG_VFO_A
                && snapshot.tx_vfo == RIG_VFO_A)
                || (snapshot.current_vfo == RIG_VFO_B
                    && snapshot.tx_vfo == RIG_VFO_B)))
        {
            fprintf(stderr, "torn VFO tuple: current=%s, tx=%s\n",
                    rig_strvfo(snapshot.current_vfo),
                    rig_strvfo(snapshot.tx_vfo));
            args->failed = 1;
            break;
        }

        yield_periodically(i);
    }

    return NULL;
}

static void *write_split_tuple(void *arg)
{
    struct worker_args *args = (struct worker_args *)arg;
    int i;

    start_gate_wait(args->gate);

    for (i = 0; i < ITERATION_COUNT; i++)
    {
        if (i & 1)
        {
            rig_set_split_routing_state(args->rig, RIG_SPLIT_ON,
                                        RIG_VFO_B, RIG_VFO_B);
        }
        else
        {
            rig_set_split_routing_state(args->rig, RIG_SPLIT_OFF,
                                        RIG_VFO_A, RIG_VFO_A);
        }

        yield_periodically(i);
    }

    return NULL;
}

static void *read_split_tuple(void *arg)
{
    struct worker_args *args = (struct worker_args *)arg;
    int i;

    start_gate_wait(args->gate);

    for (i = 0; i < ITERATION_COUNT; i++)
    {
        struct rig_cache_routing_snapshot snapshot;
        int split_off;
        int split_on;

        rig_get_cache_routing_snapshot(args->rig, &snapshot);
        split_off = snapshot.split == RIG_SPLIT_OFF
                    && snapshot.rx_vfo == RIG_VFO_A
                    && snapshot.tx_vfo == RIG_VFO_A
                    && snapshot.split_vfo == RIG_VFO_A;
        split_on = snapshot.split == RIG_SPLIT_ON
                   && snapshot.rx_vfo == RIG_VFO_B
                   && snapshot.tx_vfo == RIG_VFO_B
                   && snapshot.split_vfo == RIG_VFO_B;

        if (!split_off && !split_on)
        {
            fprintf(stderr,
                    "torn split tuple: split=%d, rx=%s, tx=%s, split_vfo=%s\n",
                    snapshot.split, rig_strvfo(snapshot.rx_vfo),
                    rig_strvfo(snapshot.tx_vfo),
                    rig_strvfo(snapshot.split_vfo));
            args->failed = 1;
            break;
        }

        yield_periodically(i);
    }

    return NULL;
}

static void *write_cache_tuple(void *arg)
{
    struct worker_args *args = (struct worker_args *)arg;
    int i;

    start_gate_wait(args->gate);

    for (i = 0; i < ITERATION_COUNT; i++)
    {
        rmode_t mode = (i & 1) ? RIG_MODE_LSB : RIG_MODE_USB;
        pbwidth_t width = (i & 1) ? 2400 : 2100;
        freq_t freq = (i & 1) ? 7074000 : 14074000;

        if (rig_set_cache_mode(args->rig, RIG_VFO_A, mode, width) != RIG_OK
                || rig_set_cache_freq(args->rig, RIG_VFO_A, freq) != RIG_OK)
        {
            args->failed = 1;
            break;
        }

        rig_set_cache_ptt(args->rig, (i & 1) ? RIG_PTT_ON : RIG_PTT_OFF);
        rig_set_cache_satmode(args->rig, i & 1);
        yield_periodically(i);
    }

    return NULL;
}

static void *read_cache_tuple(void *arg)
{
    struct worker_args *args = (struct worker_args *)arg;
    int i;

    start_gate_wait(args->gate);

    for (i = 0; i < ITERATION_COUNT; i++)
    {
        struct rig_cache_snapshot snapshot;
        int usb;
        int lsb;

        rig_get_cache_snapshot(args->rig, &snapshot);
        usb = snapshot.modeMainA == RIG_MODE_USB
              && snapshot.widthMainA == 2100;
        lsb = snapshot.modeMainA == RIG_MODE_LSB
              && snapshot.widthMainA == 2400;

        if ((!usb && !lsb)
                || (snapshot.freqMainA != 14074000
                    && snapshot.freqMainA != 7074000)
                || (snapshot.ptt != RIG_PTT_OFF
                    && snapshot.ptt != RIG_PTT_ON)
                || (snapshot.satmode != 0 && snapshot.satmode != 1))
        {
            fprintf(stderr,
                    "invalid cache snapshot: freq=%.0f, mode=%s, width=%d, "
                    "ptt=%d, satmode=%d\n",
                    snapshot.freqMainA, rig_strrmode(snapshot.modeMainA),
                    (int)snapshot.widthMainA, snapshot.ptt,
                    snapshot.satmode);
            args->failed = 1;
            break;
        }

        yield_periodically(i);
    }

    return NULL;
}

static int run_workers(RIG *rig, const char *name,
                       void *(*writer)(void *), void *(*reader)(void *))
{
    struct start_gate gate;
    struct worker_args writer_args = { .rig = rig, .gate = &gate };
    struct worker_args reader_args = { .rig = rig, .gate = &gate };
    pthread_t writer_thread;
    pthread_t reader_thread;
    int writer_created = 0;
    int reader_created = 0;
    int status;

    status = start_gate_init(&gate);

    if (status != 0)
    {
        fprintf(stderr, "%s gate initialization failed: %d\n", name, status);
        return 1;
    }

    status = pthread_create(&writer_thread, NULL, writer, &writer_args);

    if (status == 0)
    {
        writer_created = 1;
        status = pthread_create(&reader_thread, NULL, reader, &reader_args);

        if (status == 0)
        {
            reader_created = 1;
            start_gate_release(&gate);
        }
    }

    if (!writer_created || !reader_created)
    {
        fprintf(stderr, "%s thread creation failed: %d\n", name, status);
        start_gate_release_early(&gate);
    }

    if (writer_created)
    {
        pthread_join(writer_thread, NULL);
    }

    if (reader_created)
    {
        pthread_join(reader_thread, NULL);
    }

    start_gate_destroy(&gate);
    return !writer_created || !reader_created
           || writer_args.failed || reader_args.failed;
}

static int check_snapshot_values(RIG *rig)
{
    struct rig_cache_snapshot snapshot;

    rig_observe_current_vfo(rig, RIG_VFO_B);
    rig_set_vfo_state(rig, RIG_VFO_A, RIG_VFO_B);
    rig_set_split_routing_state(rig, RIG_SPLIT_ON,
                                RIG_VFO_A, RIG_VFO_B);
    rig_set_cache_ptt(rig, RIG_PTT_ON);
    rig_set_cache_satmode(rig, 1);

    if (check_status("set VFO A frequency",
                     rig_set_cache_freq(rig, RIG_VFO_A, 14074000))
            || check_status("set VFO B frequency",
                            rig_set_cache_freq(rig, RIG_VFO_B, 7074000))
            || check_status("set VFO A mode",
                            rig_set_cache_mode(rig, RIG_VFO_A,
                                    RIG_MODE_USB, 2100))
            || check_status("set VFO B mode",
                            rig_set_cache_mode(rig, RIG_VFO_B,
                                    RIG_MODE_LSB, 2400))
            || check_status("set VFO C frequency",
                            rig_set_cache_freq(rig, RIG_VFO_C, 10136000))
            || check_status("set VFO C mode",
                            rig_set_cache_mode(rig, RIG_VFO_C,
                                    RIG_MODE_CW, 500))
            || check_status("set sub-A frequency",
                            rig_set_cache_freq(rig, RIG_VFO_SUB_A, 144174000))
            || check_status("set sub-A mode",
                            rig_set_cache_mode(rig, RIG_VFO_SUB_A,
                                    RIG_MODE_PKTUSB, 3000))
            || check_status("set sub-B frequency",
                            rig_set_cache_freq(rig, RIG_VFO_SUB_B, 432174000))
            || check_status("set sub-B mode",
                            rig_set_cache_mode(rig, RIG_VFO_SUB_B,
                                    RIG_MODE_FM, 12000))
            || check_status("set sub-C frequency",
                            rig_set_cache_freq(rig, RIG_VFO_SUB_C, 1296174000))
            || check_status("set sub-C mode",
                            rig_set_cache_mode(rig, RIG_VFO_SUB_C,
                                    RIG_MODE_AM, 6000))
            || check_status("set memory frequency",
                            rig_set_cache_freq(rig, RIG_VFO_MEM, 146520000))
            || check_status("set memory mode",
                            rig_set_cache_mode(rig, RIG_VFO_MEM,
                                    RIG_MODE_FM, 15000)))
    {
        return 1;
    }

    rig_get_cache_snapshot(rig, &snapshot);

    if (snapshot.current_vfo != RIG_VFO_A
            || snapshot.observed_vfo != RIG_VFO_B
            || snapshot.rx_vfo != RIG_VFO_A
            || snapshot.tx_vfo != RIG_VFO_B
            || snapshot.freqCurr != 14074000
            || snapshot.freqOther != 0
            || snapshot.freqMainA != 14074000
            || snapshot.freqMainB != 7074000
            || snapshot.freqMainC != 10136000
            || snapshot.freqSubA != 144174000
            || snapshot.freqSubB != 432174000
            || snapshot.freqSubC != 1296174000
            || snapshot.freqMem != 146520000
            || snapshot.modeCurr != RIG_MODE_USB
            || snapshot.modeOther != RIG_MODE_NONE
            || snapshot.modeMainA != RIG_MODE_USB
            || snapshot.modeMainB != RIG_MODE_LSB
            || snapshot.modeMainC != RIG_MODE_CW
            || snapshot.modeSubA != RIG_MODE_PKTUSB
            || snapshot.modeSubB != RIG_MODE_FM
            || snapshot.modeSubC != RIG_MODE_AM
            || snapshot.modeMem != RIG_MODE_FM
            || snapshot.widthCurr != 2100
            || snapshot.widthOther != 0
            || snapshot.widthMainA != 2100
            || snapshot.widthMainB != 2400
            || snapshot.widthMainC != 500
            || snapshot.widthSubA != 3000
            || snapshot.widthSubB != 12000
            || snapshot.widthSubC != 6000
            || snapshot.widthMem != 15000
            || snapshot.ptt != RIG_PTT_ON
            || snapshot.split != RIG_SPLIT_ON
            || snapshot.split_vfo != RIG_VFO_B
            || snapshot.satmode != 1)
    {
        fprintf(stderr, "full cache snapshot did not preserve seeded values\n");
        return 1;
    }

    return 0;
}

static int check_current_frequency_invalidation(RIG *rig)
{
    freq_t freq;
    rmode_t mode;
    pbwidth_t width;
    int freq_age;
    int mode_age;
    int width_age;

    rig_set_vfo_state(rig, RIG_VFO_A, RIG_VFO_A);

    if (check_status("set current frequency",
                     rig_set_cache_freq(rig, RIG_VFO_A, 14074000))
            || check_status("get current frequency before invalidation",
                            rig_get_cache(rig, RIG_VFO_A, &freq, &freq_age,
                                          &mode, &mode_age, &width, &width_age)))
    {
        return 1;
    }

    if (freq != 14074000 || freq_age < 0
            || freq_age >= INVALID_CACHE_AGE_MS)
    {
        fprintf(stderr,
                "current frequency cache was not valid: freq=%.0f, age=%dms\n",
                freq, freq_age);
        return 1;
    }

    rig_invalidate_cache_current_freq(rig);

    if (check_status("get current frequency after invalidation",
                     rig_get_cache(rig, RIG_VFO_A, &freq, &freq_age,
                                   &mode, &mode_age, &width, &width_age)))
    {
        return 1;
    }

    if (freq != 14074000 || freq_age < INVALID_CACHE_AGE_MS)
    {
        fprintf(stderr,
                "current frequency invalidation mismatch: freq=%.0f, "
                "age=%dms\n", freq, freq_age);
        return 1;
    }

    return 0;
}

static int split_set_calls;

static int rejected_split_setter(RIG *rig, vfo_t rx_vfo, split_t split,
                                 vfo_t tx_vfo)
{
    split_set_calls++;

    if (rx_vfo != RIG_VFO_A || split != RIG_SPLIT_ON || tx_vfo != RIG_VFO_B)
    {
        return -RIG_EINVAL;
    }

    rig_set_split_routing_state(rig, RIG_SPLIT_OFF, RIG_VFO_A, RIG_VFO_A);
    return -RIG_ERJCTED;
}

static int fixture_get_vfo(RIG *rig, vfo_t *vfo)
{
    *vfo = rig_get_current_vfo_state(rig);
    return RIG_OK;
}

static int observed_split_off_setter(RIG *rig, vfo_t rx_vfo, split_t split,
                                     vfo_t tx_vfo)
{
    split_set_calls++;

    if (rx_vfo != RIG_VFO_B || split != RIG_SPLIT_OFF || tx_vfo != RIG_VFO_SUB)
    {
        return -RIG_EINVAL;
    }

    rig_set_split_routing_state(rig, RIG_SPLIT_OFF, RIG_VFO_A, RIG_VFO_A);
    return RIG_OK;
}

static int check_split_setter_cache(RIG *rig)
{
    struct rig_caps *saved_caps = rig->caps;
    struct rig_caps caps = *saved_caps;
    struct rig_cache_routing_snapshot snapshot;
    int status;
    int failed = 1;
    int targetable;

    caps.rig_model = RIG_MODEL_K4;
    caps.set_split_vfo = rejected_split_setter;
    caps.get_vfo = fixture_get_vfo;
    caps.targetable_vfo = RIG_TARGETABLE_FREQ;
    rig->caps = &caps;
    rig_set_cache_ptt(rig, RIG_PTT_OFF);
    rig_set_cache_satmode(rig, 0);
    rig_set_current_vfo_state(rig, RIG_VFO_A);
    rig_set_split_routing_state(rig, RIG_SPLIT_ON, RIG_VFO_A, RIG_VFO_B);
    rig_invalidate_cache(rig);
    split_set_calls = 0;

    status = rig_set_split_vfo(rig, RIG_VFO_A, RIG_SPLIT_ON, RIG_VFO_B);
    rig_get_cache_routing_snapshot(rig, &snapshot);

    if (status != -RIG_ERJCTED || split_set_calls != 1
            || snapshot.current_vfo != RIG_VFO_A
            || snapshot.split != RIG_SPLIT_OFF
            || snapshot.rx_vfo != RIG_VFO_A
            || snapshot.tx_vfo != RIG_VFO_A
            || snapshot.split_vfo != RIG_VFO_A)
    {
        fprintf(stderr,
                "K4 split setter did not preserve rejected readback: "
                "status=%d, calls=%d, split=%d, rx=%s, tx=%s\n",
                status, split_set_calls, snapshot.split,
                rig_strvfo(snapshot.rx_vfo), rig_strvfo(snapshot.tx_vfo));
        goto cleanup;
    }

    caps.set_split_vfo = observed_split_off_setter;
    rig_set_current_vfo_state(rig, RIG_VFO_B);
    split_set_calls = 0;
    status = rig_set_split_vfo(rig, RIG_VFO_B, RIG_SPLIT_OFF, RIG_VFO_SUB);
    rig_get_cache_routing_snapshot(rig, &snapshot);

    if (status != RIG_OK || split_set_calls != 1
            || snapshot.current_vfo != RIG_VFO_B
            || snapshot.split != RIG_SPLIT_OFF
            || snapshot.rx_vfo != RIG_VFO_A
            || snapshot.tx_vfo != RIG_VFO_A
            || snapshot.split_vfo != RIG_VFO_A)
    {
        fprintf(stderr,
                "K4 split setter routing was overwritten: status=%d, calls=%d\n",
                status, split_set_calls);
        goto cleanup;
    }

    caps.rig_model = saved_caps->rig_model;
    caps.set_split_vfo = rejected_split_setter;
    rig_set_current_vfo_state(rig, RIG_VFO_A);

    for (targetable = 0; targetable < 2; targetable++)
    {
        caps.targetable_vfo = targetable ? RIG_TARGETABLE_FREQ : 0;
        rig_set_split_routing_state(rig, RIG_SPLIT_ON, RIG_VFO_A, RIG_VFO_B);
        split_set_calls = 0;
        status = rig_set_split_vfo(rig, RIG_VFO_A, RIG_SPLIT_ON, RIG_VFO_B);
        rig_get_cache_routing_snapshot(rig, &snapshot);

        if (status != RIG_OK || split_set_calls != 0
                || snapshot.split != RIG_SPLIT_ON
                || snapshot.rx_vfo != RIG_VFO_A
                || snapshot.tx_vfo != RIG_VFO_B
                || snapshot.split_vfo != RIG_VFO_B)
        {
            fprintf(stderr,
                    "split cache shortcut changed: targetable=%d, status=%d, calls=%d\n",
                    targetable, status, split_set_calls);
            goto cleanup;
        }
    }

    failed = 0;

cleanup:
    rig->caps = saved_caps;
    return failed;
}

static int check_fixup(RIG *rig, const char *name, vfo_t vfo, split_t split,
                       vfo_t expected)
{
    vfo_t fixed = vfo_fixup(rig, vfo, split);

    if (fixed == expected) { return 0; }

    fprintf(stderr, "%s: %s with split %d became %s, expected %s\n", name,
            rig_strvfo(vfo), split, rig_strvfo(fixed), rig_strvfo(expected));
    return 1;
}

/* A rig that declares an A and a B on Main and on Sub keeps the names Main
   and Sub; every other name is resolved as on a rig that does not. */
static int check_independent_main_sub_vfos(void)
{
    static const vfo_t unchanged[] =
    {
        RIG_VFO_A, RIG_VFO_B, RIG_VFO_TX, RIG_VFO_RX, RIG_VFO_OTHER,
        RIG_VFO_NONE, RIG_VFO_CURR, RIG_VFO_MAIN_A, RIG_VFO_SUB_B
    };
    RIG *declared = rig_init(RIG_MODEL_DUMMY);
    RIG *plain = rig_init(RIG_MODEL_DUMMY);
    int result = 1;
    size_t i;
    int split;

    if (!declared || !plain)
    {
        fprintf(stderr, "failed to initialize the rigs\n");
        goto cleanup;
    }

    rig_set_independent_main_sub_vfos(declared);

    if (!rig_has_independent_main_sub_vfos(declared)
            || rig_has_independent_main_sub_vfos(plain))
    {
        fprintf(stderr, "the declaration of one rig reached another\n");
        goto cleanup;
    }

    for (split = RIG_SPLIT_OFF; split <= RIG_SPLIT_ON; split++)
    {
        rig_set_vfo_state(declared, RIG_VFO_A, RIG_VFO_A);
        rig_set_vfo_state(plain, RIG_VFO_A, RIG_VFO_A);
        rig_set_split_routing_state(declared, split, RIG_VFO_A,
                                    split ? RIG_VFO_B : RIG_VFO_A);
        rig_set_split_routing_state(plain, split, RIG_VFO_A,
                                    split ? RIG_VFO_B : RIG_VFO_A);

        if (check_fixup(declared, "declared", RIG_VFO_MAIN, split,
                        RIG_VFO_MAIN)
                || check_fixup(declared, "declared", RIG_VFO_SUB, split,
                               RIG_VFO_SUB)
                || check_fixup(plain, "plain", RIG_VFO_MAIN, split, RIG_VFO_A)
                || check_fixup(plain, "plain", RIG_VFO_SUB, split, RIG_VFO_B))
        {
            goto cleanup;
        }

        for (i = 0; i < sizeof(unchanged) / sizeof(unchanged[0]); i++)
        {
            if (check_fixup(declared, "declared", unchanged[i], split,
                            vfo_fixup(plain, unchanged[i], split)))
            {
                goto cleanup;
            }
        }
    }

    result = 0;

cleanup:

    if (declared) { rig_cleanup(declared); }

    if (plain) { rig_cleanup(plain); }

    return result;
}

static int check_vfo_cache(RIG *rig, const char *name, vfo_t vfo,
                           freq_t want_freq, rmode_t want_mode,
                           pbwidth_t want_width, int want_valid)
{
    freq_t freq;
    rmode_t mode;
    pbwidth_t width;
    int freq_age, mode_age, width_age;
    int valid = 0;

    if (check_status(name, rig_get_cache(rig, vfo, &freq, &freq_age, &mode,
                                         &mode_age, &width, &width_age)))
    {
        return 1;
    }

    valid |= freq_age < INVALID_CACHE_AGE_MS ? CACHED_FREQ : 0;
    valid |= mode_age < INVALID_CACHE_AGE_MS ? CACHED_MODE : 0;
    valid |= width_age < INVALID_CACHE_AGE_MS ? CACHED_WIDTH : 0;

    if (valid != want_valid
            || ((want_valid & CACHED_FREQ) && freq != want_freq)
            || ((want_valid & CACHED_MODE) && mode != want_mode)
            || ((want_valid & CACHED_WIDTH) && width != want_width))
    {
        fprintf(stderr, "%s: %s %.0f Hz %s %d Hz, ages %d/%d/%d ms\n", name,
                rig_strvfo(vfo), freq, rig_strrmode(mode), (int)width,
                freq_age, mode_age, width_age);
        return 1;
    }

    return 0;
}

/* A rig that declares an A and a B on Main and on Sub (here a Dummy made
 * to) has Sub cached apart from B; elsewhere B and Sub share one entry (the
 * IC-7610 has Main and Sub only, the ID-5100 selects its Sub side for both
 * names). */
static int check_sub_cache_slot(rig_model_t model, int declare, int sub_is_b)
{
    RIG *rig = rig_init(model);
    freq_t b_freq = sub_is_b ? 437794000 : 145000000;
    rmode_t b_mode = sub_is_b ? RIG_MODE_FM : RIG_MODE_USB;
    pbwidth_t b_width = sub_is_b ? 15000 : 2400;
    int b_after_sub_invalidated = sub_is_b ? 0 : CACHED_ALL;
    int failed = 1;

    if (rig == NULL)
    {
        fprintf(stderr, "failed to initialize model %u\n", (unsigned)model);
        return 1;
    }

    if (declare) { rig_set_independent_main_sub_vfos(rig); }

    STATE(rig)->comm_state = 1;
    rig_set_cache_satmode(rig, 0);
    rig_set_vfo_state(rig, RIG_VFO_B, RIG_VFO_B);

    if (check_status("set B frequency",
                     rig_set_cache_freq(rig, RIG_VFO_B, 145000000))
            || check_status("set B mode",
                            rig_set_cache_mode(rig, RIG_VFO_B, RIG_MODE_USB, 2400))
            || check_status("set Sub frequency",
                            rig_set_cache_freq(rig, RIG_VFO_SUB, 437794000))
            || check_status("set Sub mode",
                            rig_set_cache_mode(rig, RIG_VFO_SUB, RIG_MODE_FM, 15000))
            || check_vfo_cache(rig, "B after Sub set", RIG_VFO_B,
                               b_freq, b_mode, b_width, CACHED_ALL)
            || check_vfo_cache(rig, "current B after Sub set", RIG_VFO_CURR,
                               b_freq, b_mode, b_width, CACHED_ALL)
            || check_vfo_cache(rig, "Sub after Sub set", RIG_VFO_SUB,
                               437794000, RIG_MODE_FM, 15000, CACHED_ALL))
    {
        goto cleanup;
    }

    /* invalidating Sub leaves B alone, where B is not Sub */
    rig_set_cache_freq(rig, RIG_VFO_SUB, 0);

    if (check_vfo_cache(rig, "B after Sub frequency invalidated", RIG_VFO_B,
                        b_freq, b_mode, b_width,
                        sub_is_b ? CACHED_MODE | CACHED_WIDTH : CACHED_ALL)
            || check_vfo_cache(rig, "Sub after Sub frequency invalidated",
                               RIG_VFO_SUB, 0, RIG_MODE_FM, 15000,
                               CACHED_MODE | CACHED_WIDTH))
    {
        goto cleanup;
    }

    rig_invalidate_cache_mode(rig, RIG_VFO_SUB);

    if (check_vfo_cache(rig, "B after Sub invalidated", RIG_VFO_B,
                        b_freq, b_mode, b_width, b_after_sub_invalidated)
            || check_vfo_cache(rig, "Sub after Sub invalidated", RIG_VFO_SUB,
                               0, RIG_MODE_NONE, 0, 0))
    {
        goto cleanup;
    }

    /* and so does invalidating the current VFO, Sub */
    rig_set_cache_freq(rig, RIG_VFO_SUB, 437794000);
    rig_set_cache_mode(rig, RIG_VFO_SUB, RIG_MODE_FM, 15000);
    rig_set_cache_freq(rig, RIG_VFO_B, 145000000);
    rig_set_cache_mode(rig, RIG_VFO_B, RIG_MODE_USB, 2400);
    rig_set_current_vfo_state(rig, RIG_VFO_SUB);
    rig_invalidate_cache_current_freq(rig);

    {
        freq_t freq;
        int b_age, sub_age;

        rig_get_cache_freq(rig, RIG_VFO_B, &freq, &b_age);
        rig_get_cache_freq(rig, RIG_VFO_SUB, &freq, &sub_age);

        if (sub_age < INVALID_CACHE_AGE_MS
                || (b_age < INVALID_CACHE_AGE_MS) != !sub_is_b)
        {
            fprintf(stderr, "current Sub invalidated: B age %d ms, Sub age %d ms\n",
                    b_age, sub_age);
            goto cleanup;
        }
    }

    /* whole-cache invalidation reaches Sub; a frequency reset of all VFOs
       drops their modes and widths too, a mode reset keeps the frequencies */
    rig_set_cache_freq(rig, RIG_VFO_SUB, 437794000);
    rig_set_cache_mode(rig, RIG_VFO_SUB, RIG_MODE_FM, 15000);
    rig_set_cache_freq(rig, RIG_VFO_ALL, 0);

    if (check_vfo_cache(rig, "Sub after all frequencies invalidated",
                        RIG_VFO_SUB, 0, RIG_MODE_NONE, 0, 0))
    {
        goto cleanup;
    }

    rig_set_cache_freq(rig, RIG_VFO_SUB, 437794000);
    rig_set_cache_mode(rig, RIG_VFO_SUB, RIG_MODE_FM, 15000);
    rig_set_cache_mode(rig, RIG_VFO_ALL, RIG_MODE_NONE, 0);

    if (check_vfo_cache(rig, "Sub after all modes invalidated", RIG_VFO_SUB,
                        437794000, RIG_MODE_NONE, 0, CACHED_FREQ))
    {
        goto cleanup;
    }

    rig_set_cache_freq(rig, RIG_VFO_SUB, 437794000);
    rig_set_cache_mode(rig, RIG_VFO_SUB, RIG_MODE_FM, 15000);
    rig_invalidate_cache(rig);

    if (check_vfo_cache(rig, "Sub after rig_invalidate_cache()", RIG_VFO_SUB,
                        0, RIG_MODE_NONE, 0, 0))
    {
        goto cleanup;
    }

    failed = 0;

cleanup:
    STATE(rig)->comm_state = 0;
    rig_cleanup(rig);
    return failed;
}

/* A frequency set and read through the public calls lands in the cache
 * entry that a cache read of the same VFO name returns: B's too where Sub
 * is VFO B, not B's on a rig that declares Sub's own A and B. */
static int check_public_sub_read(int declare)
{
    RIG *rig = rig_init(RIG_MODEL_DUMMY);
    freq_t freq = 0, cached = 0, cached_b = 0;
    int age = INVALID_CACHE_AGE_MS, age_b = INVALID_CACHE_AGE_MS;
    int failed = 1;

    if (rig == NULL)
    {
        fprintf(stderr, "failed to initialize Dummy rig\n");
        return 1;
    }

    if (declare) { rig_set_independent_main_sub_vfos(rig); }

    STATE(rig)->comm_state = 1;

    if (check_status("set VFO A", rig_set_vfo(rig, RIG_VFO_A))
            || check_status("set Sub frequency",
                            rig_set_freq(rig, RIG_VFO_SUB, 145123000))
            || check_status("read Sub frequency",
                            rig_get_freq(rig, RIG_VFO_SUB, &freq))
            || check_status("read cached Sub frequency",
                            rig_get_cache_freq(rig, RIG_VFO_SUB, &cached, &age))
            || check_status("read cached B frequency",
                            rig_get_cache_freq(rig, RIG_VFO_B, &cached_b,
                                               &age_b)))
    {
        goto cleanup;
    }

    if (freq != 145123000 || cached != freq || age >= INVALID_CACHE_AGE_MS
            || (cached_b == freq && age_b < INVALID_CACHE_AGE_MS) != !declare)
    {
        fprintf(stderr, "Dummy%s Sub read %.0f Hz, cached Sub %.0f Hz "
                "(%d ms), cached B %.0f Hz (%d ms)\n",
                declare ? " with Sub's own A and B" : "", freq, cached, age,
                cached_b, age_b);
        goto cleanup;
    }

    failed = 0;

cleanup:
    STATE(rig)->comm_state = 0;
    rig_cleanup(rig);
    return failed;
}

int main(void)
{
    RIG *rig;
    int result = 1;

    rig_set_debug(RIG_DEBUG_ERR);

    if (check_status("rig_load_backend", rig_load_backend("dummy")))
    {
        return 1;
    }

    rig = rig_init(RIG_MODEL_DUMMY);

    if (rig == NULL)
    {
        fprintf(stderr, "failed to initialize Dummy rig\n");
        return 1;
    }

    STATE(rig)->comm_state = 1;
    rig_set_vfo_state(rig, RIG_VFO_A, RIG_VFO_A);

    if (run_workers(rig, "VFO tuple", write_vfo_tuple, read_vfo_tuple))
    {
        goto cleanup;
    }

    rig_set_split_routing_state(rig, RIG_SPLIT_OFF,
                                RIG_VFO_A, RIG_VFO_A);

    if (run_workers(rig, "split tuple", write_split_tuple, read_split_tuple))
    {
        goto cleanup;
    }

    if (check_status("seed cache mode",
                     rig_set_cache_mode(rig, RIG_VFO_A,
                                        RIG_MODE_USB, 2100))
            || check_status("seed cache frequency",
                            rig_set_cache_freq(rig, RIG_VFO_A, 14074000)))
    {
        goto cleanup;
    }

    rig_set_cache_ptt(rig, RIG_PTT_OFF);
    rig_set_cache_satmode(rig, 0);

    if (run_workers(rig, "cache tuple", write_cache_tuple, read_cache_tuple)
            || check_snapshot_values(rig)
            || check_current_frequency_invalidation(rig)
            || check_split_setter_cache(rig)
            || check_independent_main_sub_vfos()
            || check_public_sub_read(0)
            || check_public_sub_read(1))
    {
        goto cleanup;
    }

    if (check_status("rig_load_backend", rig_load_backend("icom"))
            || check_sub_cache_slot(RIG_MODEL_DUMMY, 1, 0)
            || check_sub_cache_slot(RIG_MODEL_DUMMY, 0, 1)
            || check_sub_cache_slot(RIG_MODEL_IC7610, 0, 1)
            || check_sub_cache_slot(RIG_MODEL_ID5100, 0, 1))
    {
        goto cleanup;
    }

    result = 0;

cleanup:
    STATE(rig)->comm_state = 0;
    rig_cleanup(rig);
    return result;
}
