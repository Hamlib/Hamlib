/*
 * Deterministic tests for the rig poll scheduler.
 * Copyright (c) 2026 by Hamlib Team
 *
 * This library is free software; you can redistribute it and/or
 * modify it under the terms of the GNU Lesser General Public
 * License as published by the Free Software Foundation; either
 * version 2.1 of the License, or (at your option) any later version.
 */

#include "hamlib/config.h"
#include <errno.h>
#include <stdio.h>
#include <stdlib.h>

#include "cache.h"
#include "event.h"
#include "rig_internal.h"
#include "testpoll_hooks.h"

enum poll_test
{
    NORMAL_WAIT,
    OVERDUE_REALTIME_WAIT,
    CACHE_CHANGE_WAIT
};

/* A cache write made while the poller waits, and the publications it
   expects by its next wait: two when the change scan catches the write,
   one when only the heartbeat would publish it. */
struct cache_change
{
    const char *name;
    void (*write)(RIG *rig);
    int publications;
};

static pthread_mutex_t test_lock = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t test_progress = PTHREAD_COND_INITIALIZER;
static int worker_started;
static int worker_waiting;
static int worker_stopped;
static enum poll_test scenario;
static int64_t now_ms;
static int publications;
static int wait_calls;
static RIG *poll_rig;
static const struct cache_change *change;

static void require(int condition, const char *message)
{
    if (!condition)
    {
        fprintf(stderr, "%s\n", message);
        exit(EXIT_FAILURE);
    }
}

int64_t testpoll_monotonic_ms(void)
{
    return now_ms;
}

int testpoll_publish(RIG *rig)
{
    (void)rig;
    publications++;

    if (scenario == OVERDUE_REALTIME_WAIT && publications == 1)
    {
        now_ms += RIG_POLL_CHANGE_INTERVAL_MS;
    }

    return RIG_OK;
}

static int test_wait_entered(pthread_mutex_t *mutex)
{
    if (wait_calls++ == 0)
    {
        // Wait for the startup broadcast before testing the shutdown wakeup.
        pthread_mutex_unlock(mutex);
        pthread_mutex_lock(&test_lock);

        while (!worker_started)
        {
            pthread_cond_wait(&test_progress, &test_lock);
        }

        pthread_mutex_unlock(&test_lock);
        pthread_mutex_lock(mutex);
        now_ms += RIG_POLL_CHANGE_INTERVAL_MS;

        if (scenario == CACHE_CHANGE_WAIT)
        {
            change->write(poll_rig);
        }

        return 0;
    }

    if (scenario == CACHE_CHANGE_WAIT)
    {
        if (publications != change->publications)
        {
            fprintf(stderr, "%s: %d publications by the next scan, expected %d\n",
                    change->name, publications, change->publications);
            exit(EXIT_FAILURE);
        }
    }
    else
    {
        require(publications == 2, "Missing poll heartbeat after wait expiry");
    }

    pthread_mutex_lock(&test_lock);
    worker_waiting = 1;
    pthread_cond_signal(&test_progress);
    pthread_mutex_unlock(&test_lock);
    return 1;
}

#if defined(__APPLE__) || defined(_WIN32)
int testpoll_timedwait(pthread_cond_t *cond, pthread_mutex_t *mutex,
                       const struct timespec *deadline)
{
    (void)cond;
    (void)mutex;
    (void)deadline;
    require(0, "Poller used an absolute wait on a relative-wait platform");
    return EINVAL;
}

int testpoll_timedwait_relative(pthread_cond_t *cond, pthread_mutex_t *mutex,
                                const struct timespec *duration)
{
    require(duration->tv_sec == 0 &&
            duration->tv_nsec == RIG_POLL_CHANGE_INTERVAL_MS * 1000000L,
            "Incorrect relative poll wait duration");

    if (!test_wait_entered(mutex))
    {
        return ETIMEDOUT;
    }

    // Give the shutdown broadcast time to wake a real condition wait.
    const struct timespec shutdown_wait = {60, 0};
    int result = pthread_cond_timedwait_relative_np(cond, mutex, &shutdown_wait);
    require(result == 0, "Relative poll wait did not wake for shutdown");
    return result;
}
#else
static const struct timespec realtime_sample = {1000, 980000000L};
static int realtime_reads;
static int use_monotonic;

#ifdef HAVE_PTHREAD_CONDATTR_SETCLOCK
static const pthread_condattr_t *monotonic_attr;
static int setclock_attempted;

int testpoll_setclock(pthread_condattr_t *attr, clockid_t clock)
{
    require(clock == CLOCK_MONOTONIC, "Poller selected the wrong clock");
    setclock_attempted = 1;
    int result = scenario == OVERDUE_REALTIME_WAIT
                 ? EINVAL : pthread_condattr_setclock(attr, clock);
    use_monotonic = result == 0;
    monotonic_attr = use_monotonic ? attr : NULL;
    return result;
}

int testpoll_cond_init(pthread_cond_t *cond, const pthread_condattr_t *attr)
{
    require(setclock_attempted && attr == monotonic_attr,
            "Poller initialized the condition variable with the wrong clock");
    return pthread_cond_init(cond, attr);
}
#endif

int testpoll_clock_gettime(clockid_t clock, struct timespec *now)
{
    require(!use_monotonic && clock == CLOCK_REALTIME,
            "Poller read the wrong clock for a timed wait");
    realtime_reads++;
    *now = realtime_sample;
    return 0;
}

int testpoll_timedwait(pthread_cond_t *cond, pthread_mutex_t *mutex,
                       const struct timespec *deadline)
{
    if (use_monotonic)
    {
        int64_t expected_ms = now_ms + RIG_POLL_CHANGE_INTERVAL_MS;
        require(deadline->tv_sec == expected_ms / 1000 &&
                deadline->tv_nsec == (expected_ms % 1000) * 1000000L,
                "Incorrect monotonic poll deadline");
    }
    else
    {
        long expected_ns = realtime_sample.tv_nsec +
                           RIG_POLL_CHANGE_INTERVAL_MS * 1000000L;
        time_t expected_sec = realtime_sample.tv_sec + expected_ns / 1000000000L;
        require(realtime_reads == wait_calls + 1 &&
                deadline->tv_sec == expected_sec &&
                deadline->tv_nsec == expected_ns % 1000000000L,
                "Incorrect realtime poll deadline or an overdue wait");
    }

    if (!test_wait_entered(mutex))
    {
        return ETIMEDOUT;
    }

    struct timespec shutdown_wait;

    require(clock_gettime(use_monotonic ? CLOCK_MONOTONIC : CLOCK_REALTIME,
                          &shutdown_wait) == 0, "Unable to read shutdown clock");
    shutdown_wait.tv_sec += 60;
    int result = pthread_cond_timedwait(cond, mutex, &shutdown_wait);
    require(result == 0, "Absolute poll wait did not wake for shutdown");
    return result;
}
#endif

static void await_progress(const int *reached, const char *message)
{
    struct timespec watchdog = {time(NULL) + 10, 0};
    pthread_mutex_lock(&test_lock);

    while (!*reached &&
            pthread_cond_timedwait(&test_progress, &test_lock, &watchdog) == 0)
    {
    }

    require(*reached, message);
    pthread_mutex_unlock(&test_lock);
}

static void *stop_worker(void *arg)
{
    require(rig_poll_routine_stop(arg) == RIG_OK, "Unable to stop the poller");
    pthread_mutex_lock(&test_lock);
    worker_stopped = 1;
    pthread_cond_signal(&test_progress);
    pthread_mutex_unlock(&test_lock);
    return NULL;
}

static void run_worker(enum poll_test test, RIG *rig, int poll_interval)
{
    scenario = test;
    now_ms = 1234;
    publications = 0;
    wait_calls = 0;
    worker_started = 0;
    worker_waiting = 0;
    worker_stopped = 0;
#if !defined(__APPLE__) && !defined(_WIN32)
    use_monotonic = 0;
    realtime_reads = 0;
#ifdef HAVE_PTHREAD_CONDATTR_SETCLOCK
    monotonic_attr = NULL;
    setclock_attempted = 0;
#endif
#endif

    poll_rig = rig;
    rig_set_poll_interval(rig, poll_interval);
    require(rig_poll_routine_start(rig) == RIG_OK, "Unable to start the poller");
    pthread_mutex_lock(&test_lock);
    worker_started = 1;
    pthread_cond_signal(&test_progress);
    pthread_mutex_unlock(&test_lock);
    await_progress(&worker_waiting, "Poller did not reach the shutdown wait");

    // The worker holds its mutex until its condition wait starts.
    pthread_t stopper;
    require(pthread_create(&stopper, NULL, stop_worker, rig) == 0,
            "Unable to start the poll shutdown thread");
    await_progress(&worker_stopped, "Poller did not stop before the watchdog");
    require(pthread_join(stopper, NULL) == 0,
            "Unable to join the shutdown thread");
}

static void test_worker_wait(enum poll_test test)
{
    RIG *rig = rig_init(RIG_MODEL_DUMMY);
    require(rig != NULL, "Unable to initialize the dummy rig");
    run_worker(test, rig, RIG_POLL_CHANGE_INTERVAL_MS);
    rig_cleanup(rig);
}

static void set_sub_frequency(RIG *rig)
{
    rig_set_cache_freq(rig, RIG_VFO_SUB, 437800000);
}

static void set_sub_mode(RIG *rig)
{
    rig_set_cache_mode(rig, RIG_VFO_SUB, RIG_MODE_USB, 15000);
}

static void set_sub_width(RIG *rig)
{
    rig_set_cache_mode(rig, RIG_VFO_SUB, RIG_MODE_FM, 10000);
}

static void rewrite_sub(RIG *rig)
{
    rig_set_cache_freq(rig, RIG_VFO_SUB, 437794000);
    rig_set_cache_mode(rig, RIG_VFO_SUB, RIG_MODE_FM, 15000);
}

/* A rig that declares an A and a B on Main and on Sub has Sub cached apart
   from B, so a change of Sub alone must reach the change scan, not wait
   for the next heartbeat. */
static void test_sub_change_publishes(void)
{
    static const struct cache_change changes[] =
    {
        { "Sub frequency", set_sub_frequency, 2 },
        { "Sub mode", set_sub_mode, 2 },
        { "Sub width", set_sub_width, 2 },
        { "Sub rewritten unchanged", rewrite_sub, 1 },
    };
    size_t i;

    for (i = 0; i < sizeof(changes) / sizeof(changes[0]); i++)
    {
        RIG *rig = rig_init(RIG_MODEL_DUMMY);
        require(rig != NULL, "Unable to initialize the Dummy rig");
        rig_set_independent_main_sub_vfos(rig);
        rig_set_cache_freq(rig, RIG_VFO_B, 145000000);
        rig_set_cache_mode(rig, RIG_VFO_B, RIG_MODE_USB, 2400);
        rig_set_cache_freq(rig, RIG_VFO_SUB, 437794000);
        rig_set_cache_mode(rig, RIG_VFO_SUB, RIG_MODE_FM, 15000);
        change = &changes[i];
        run_worker(CACHE_CHANGE_WAIT, rig, 1000);
        rig_cleanup(rig);
    }
}

static void expect_result(const char *name,
                          struct rig_poll_schedule_result result,
                          int scan_cache, int publish,
                          int64_t next_deadline_ms)
{
    if (result.scan_cache != scan_cache || result.publish != publish
            || result.next_deadline_ms != next_deadline_ms)
    {
        fprintf(stderr,
                "%s: got scan=%d publish=%d deadline=%lld; "
                "expected scan=%d publish=%d deadline=%lld\n",
                name, result.scan_cache, result.publish,
                (long long) result.next_deadline_ms, scan_cache, publish,
                (long long) next_deadline_ms);
        exit(EXIT_FAILURE);
    }
}

static void test_short_intervals(void)
{
    static const int intervals[] = { 1, 17, 49 };
    size_t i;

    for (i = 0; i < sizeof(intervals) / sizeof(intervals[0]); i++)
    {
        struct rig_poll_schedule schedule;
        int interval = intervals[i];
        int64_t second_deadline = 100 + 2 * interval;

        if (second_deadline > 150)
        {
            second_deadline = 150;
        }

        rig_poll_schedule_init(&schedule, 100, interval);
        expect_result("short initial",
                      rig_poll_schedule_advance(&schedule, 100, interval),
                      1, 1, 100 + interval);
        expect_result("short heartbeat",
                      rig_poll_schedule_advance(&schedule,
                                                100 + interval, interval),
                      0, 1, second_deadline);
    }
}

static void test_nonmultiple_interval(void)
{
    struct rig_poll_schedule schedule;

    rig_poll_schedule_init(&schedule, 0, 75);
    expect_result("nonmultiple initial",
                  rig_poll_schedule_advance(&schedule, 0, 75),
                  1, 1, 50);
    expect_result("nonmultiple scan",
                  rig_poll_schedule_advance(&schedule, 50, 75),
                  1, 0, 75);
    expect_result("nonmultiple heartbeat",
                  rig_poll_schedule_advance(&schedule, 75, 75),
                  0, 1, 100);
}

static void test_no_catchup_burst(void)
{
    struct rig_poll_schedule schedule;

    rig_poll_schedule_init(&schedule, 0, 10);
    rig_poll_schedule_advance(&schedule, 0, 10);
    expect_result("late heartbeat",
                  rig_poll_schedule_advance(&schedule, 35, 10),
                  0, 1, 45);
    expect_result("no catchup",
                  rig_poll_schedule_advance(&schedule, 35, 10),
                  0, 0, 45);
}

static void test_runtime_disable_and_enable(void)
{
    struct rig_poll_schedule schedule;

    rig_poll_schedule_init(&schedule, 0, 20);
    rig_poll_schedule_advance(&schedule, 0, 20);
    expect_result("disabled heartbeat",
                  rig_poll_schedule_advance(&schedule, 20, 0),
                  0, 0, 50);
    expect_result("disabled scan",
                  rig_poll_schedule_advance(&schedule, 50, 0),
                  1, 0, 100);
    expect_result("enabled heartbeat pending",
                  rig_poll_schedule_advance(&schedule, 55, 7),
                  0, 0, 62);
    expect_result("enabled heartbeat",
                  rig_poll_schedule_advance(&schedule, 62, 7),
                  0, 1, 69);
}

static void test_change_publish_restarts_heartbeat(void)
{
    struct rig_poll_schedule schedule;

    rig_poll_schedule_init(&schedule, 0, 100);
    rig_poll_schedule_advance(&schedule, 0, 100);
    rig_poll_schedule_published(&schedule, 40);
    expect_result("change publish heartbeat pending",
                  rig_poll_schedule_advance(&schedule, 100, 100),
                  1, 0, 140);
    expect_result("change publish heartbeat",
                  rig_poll_schedule_advance(&schedule, 140, 100),
                  0, 1, 150);
}

int main(void)
{
    test_short_intervals();
    test_nonmultiple_interval();
    test_no_catchup_burst();
    test_runtime_disable_and_enable();
    test_change_publish_restarts_heartbeat();
    test_worker_wait(NORMAL_WAIT);
#if !defined(__APPLE__) && !defined(_WIN32)
    test_worker_wait(OVERDUE_REALTIME_WAIT);
#endif
    test_sub_change_publishes();
    return EXIT_SUCCESS;
}
