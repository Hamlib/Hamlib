/*
 * Test hooks for the multicast publisher.
 * Copyright (c) 2026 by Hamlib Team
 *
 * This library is free software; you can redistribute it and/or
 * modify it under the terms of the GNU Lesser General Public
 * License as published by the Free Software Foundation; either
 * version 2.1 of the License, or (at your option) any later version.
 */

#ifndef HAMLIB_MULTICAST_TEST_HOOKS_H
#define HAMLIB_MULTICAST_TEST_HOOKS_H

#include <pthread.h>
#include <stdint.h>
#include <sys/types.h>
#include <sys/socket.h>

#include "hamlib/rig.h"

ssize_t multicast_test_send(int fd, const void *data, size_t length, int flags);
int multicast_test_setsockopt(int fd, int level, int name, const void *value,
                              socklen_t length);
int64_t multicast_test_monotonic_ms(void);
int multicast_test_usleep(rig_useconds_t usec);
int multicast_test_pthread_create(pthread_t *thread,
                                  const pthread_attr_t *attr,
                                  void *(*routine)(void *), void *arg);
int multicast_test_pthread_join(pthread_t thread, void **result);

#endif
