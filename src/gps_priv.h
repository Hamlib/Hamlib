/*
 *  GPS service internals
 *  Copyright (c) 2027 by Sardar Azari AC8L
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

/* What the files of the GPS service share; nothing else includes this. */

#ifndef HAMLIB_GPS_PRIV_H
#define HAMLIB_GPS_PRIV_H

#include <pthread.h>
#include <stdint.h>

#include "gps.h"

/* How long a call waits for a rig that is busy with other calls */
#define GPS_LOCK_WAIT_MS 2000

struct gps_service
{
    pthread_mutex_t mutex;          /* guards everything below */
    struct gps_config config;
    int has_record;                 /* something was published */
    struct rig_position record;
    int64_t rx_mono_ms;             /* when the record was received */
    struct gps_feed *feed;          /* NULL: none runs */
    char feed_pathname[HAMLIB_FILPATHLEN];  /* what it reads, empty: nothing */
    int has_rig_answer;             /* the three below are set, in this opening */
    int rig_ret;                    /* what the radio's command returned */
    struct rig_position rig_record; /* its position, if that was RIG_OK */
    int64_t rig_answered_ms;        /* when it came: age and cache count from it */
    struct gps_clock clock;         /* the GPS time marks, kept over rig_close() */
    int64_t wall_ahead_ms;          /* the computer's clock minus the steady
                                     * clock at the last mark or jump */
    struct gps_clocks clocks;       /* a NULL member: the real clock */
};

/* The whole of val as a number from min to max, or -RIG_EINVAL. */
HL_PRIVATE extern HAMLIB_EXPORT(int)
gps_parse_number(const char *val, long min, long max, int *number);

/* The index of val in a NULL-terminated list of names, or -RIG_EINVAL. */
HL_PRIVATE extern HAMLIB_EXPORT(int)
gps_parse_name(const char *val, const char *const names[]);

/* 1 if gps_source picks the radio's own command (for "auto": no feed is
 * configured). */
static inline int gps_config_picks_rig(const struct gps_config *config)
{
    return config->source == GPS_SOURCE_RIG
           || (config->source == GPS_SOURCE_AUTO && config->pathname[0] == '\0');
}

/* 1 if the position is to be asked from the radio. Takes the mutex. */
HL_PRIVATE extern HAMLIB_EXPORT(int)
gps_wants_rig(RIG *rig, struct gps_service *svc);

/* Asks the radio and keeps its answer. Called with the rig's lock held and
 * without the service's mutex. */
HL_PRIVATE extern HAMLIB_EXPORT(int)
gps_ask_rig(RIG *rig, struct gps_service *svc, struct rig_position *pos);

/* Hands a time mark over to the pairing, after emptying that and ending its
 * trust in a single mark if one of the computer's clocks has jumped: then 1,
 * else 0. The caller passes this to gps_log_jump() once it has released the
 * mutex. Called with the mutex held. */
HL_PRIVATE extern HAMLIB_EXPORT(int)
gps_take_mark(struct gps_service *svc, int64_t utc_ms, int64_t mono_ms,
              uint8_t label, uint32_t uncertainty_ms);
HL_PRIVATE extern HAMLIB_EXPORT(void) gps_log_jump(int has_jumped);

/* The options about time; -RIG_EINVAL for any other token. Called with the
 * mutex held. */
HL_PRIVATE extern HAMLIB_EXPORT(int)
gps_utc_set_conf(struct gps_config *config, hamlib_token_t token,
                 const char *val);
HL_PRIVATE extern HAMLIB_EXPORT(int)
gps_utc_get_conf(const struct gps_config *config, hamlib_token_t token,
                 char *val, int val_len);

#endif /* HAMLIB_GPS_PRIV_H */
