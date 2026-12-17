/* SPDX-License-Identifier: LGPL-2.1-or-later */
#ifndef HAMLIB_K4_NETWORK_H
#define HAMLIB_K4_NETWORK_H

#include <stdint.h>
#include <hamlib/rig.h>

void k4_network_register(void);
int k4_network_transaction(RIG *rig, const char *command, char *reply,
                           size_t reply_size);
int k4_network_query_fresh(RIG *rig, const char *command, char *reply,
                           size_t reply_size);
int k4_network_query_retained(RIG *rig, const char *command, char *reply,
                              size_t reply_size);
int k4_network_query_retained_until(RIG *rig, const char *command, char *reply,
                                    size_t reply_size, int64_t deadline);

#endif
