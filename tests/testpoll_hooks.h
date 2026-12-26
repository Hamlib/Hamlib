/*
 * Test hooks for the rig poll worker.
 * Copyright (c) 2026 by Hamlib Team
 *
 * This library is free software; you can redistribute it and/or
 * modify it under the terms of the GNU Lesser General Public
 * License as published by the Free Software Foundation; either
 * version 2.1 of the License, or (at your option) any later version.
 */

#ifndef HAMLIB_TESTPOLL_HOOKS_H
#define HAMLIB_TESTPOLL_HOOKS_H

#include <pthread.h>
#include <time.h>

#include "hamlib/rig.h"

int64_t testpoll_monotonic_ms(void);
int testpoll_publish(RIG *rig);
int testpoll_timedwait(pthread_cond_t *cond, pthread_mutex_t *mutex,
                       const struct timespec *deadline);

#if defined(__APPLE__) || defined(_WIN32)
int testpoll_timedwait_relative(pthread_cond_t *cond, pthread_mutex_t *mutex,
                                const struct timespec *duration);
#else
int testpoll_clock_gettime(clockid_t clock, struct timespec *now);
#ifdef HAVE_PTHREAD_CONDATTR_SETCLOCK
int testpoll_setclock(pthread_condattr_t *attr, clockid_t clock);
int testpoll_cond_init(pthread_cond_t *cond, const pthread_condattr_t *attr);
#endif
#endif

#endif
