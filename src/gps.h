/*
 *  Hamlib GPS position service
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

/* The GPS service: the latest position of a rig, GPS time and the options for */
/* both. A source publishes its fixes here; rig_get_position() and */
/* rig_get_time() read them. */

#ifndef HAMLIB_GPS_H
#define HAMLIB_GPS_H

#include <stdint.h>

#include "hamlib/rig.h"
#include "gps_clock.h"

enum gps_source
{
    GPS_SOURCE_AUTO = 0,    /* whatever is there */
    GPS_SOURCE_FEED,        /* only the feed at gps_pathname */
    GPS_SOURCE_RIG,         /* only the radio's own position command */
    GPS_SOURCE_NONE         /* no position at all */
};

enum gps_time_source
{
    GPS_TIME_SOURCE_AUTO = 0,   /* GPS time if there is any, else the host's */
    GPS_TIME_SOURCE_GPS,        /* only GPS time */
    GPS_TIME_SOURCE_HOST        /* only the computer's clock */
};

/* Sentences without a pulse arrive up to some hundred ms late */
#define GPS_MARK_UNCERTAINTY_FEED_MS 500

struct gps_config
{
    char pathname[HAMLIB_FILPATHLEN];       /* empty: no feed */
    int serial_speed;
    enum serial_control_state_e rts_state;
    enum serial_control_state_e dtr_state;
    int source;                             /* enum gps_source */
    int stale_ms;
    int time_offset_ms;                     /* added to GPS time */
    int time_source;                        /* enum gps_time_source */
    int holdover_ms;
    int withdraw_ms;
};

struct gps_service;

/* Called by rig_init(): allocates the service with the default options. */
HL_PRIVATE extern HAMLIB_EXPORT(int) gps_service_create(RIG *rig);
/* Called when the handle is freed. Does nothing without a service. */
HL_PRIVATE extern HAMLIB_EXPORT(void) gps_service_destroy(RIG *rig);

/* Called by rig_open(): starts the feed if one is configured and none runs.
 * Always RIG_OK: a GPS never keeps a radio closed. */
HL_PRIVATE extern HAMLIB_EXPORT(int) gps_service_start(RIG *rig);
/* Called by rig_close() and a failed rig_open(), without the rig lock. Does
 * nothing when no feed runs. */
HL_PRIVATE extern HAMLIB_EXPORT(void) gps_service_stop(RIG *rig);

/* The gps_* options and time_source, for rig_set_conf() and rig_get_conf2(). */
HL_PRIVATE extern HAMLIB_EXPORT(int)
gps_service_set_conf(RIG *rig, hamlib_token_t token, const char *val);
HL_PRIVATE extern HAMLIB_EXPORT(int)
gps_service_get_conf(RIG *rig, hamlib_token_t token, char *val, int val_len);

/* A source hands over a fix. rx_mono_ms is rig_monotonic_ms() when the first
 * byte of the sentence that carried it arrived. A fix with GPS time is a time
 * mark too. Thread-safe. */
HL_PRIVATE extern HAMLIB_EXPORT(void)
gps_service_publish(struct gps_service *svc, const struct rig_position *pos,
                    int64_t rx_mono_ms);

/* For tests: hands over a time mark without a check of its source, which the
 * library's own way in, gps_service_publish(), makes first. utc_ms was true no
 * later than steady time mono_ms. Thread-safe. */
HL_PRIVATE extern HAMLIB_EXPORT(void)
gps_service_mark(struct gps_service *svc, int64_t utc_ms, int64_t mono_ms,
                 uint8_t label, uint32_t uncertainty_ms);

/* GPS time now by the service's clocks: 1 and *out filled (and *wall_us, the
 * computer's clock at the same moment in microseconds, when not NULL), or 0
 * without usable GPS time. Thread-safe. */
HL_PRIVATE extern HAMLIB_EXPORT(int)
gps_service_read_clock(struct gps_service *svc, struct gps_clock_reading *out,
                       int64_t *wall_us);

/* For tests: the clocks the time code reads. NULL, or a NULL member, means the
 * real one. They are called with the service's lock held. */
struct gps_clocks
{
    int64_t (*mono_ms)(void);
    void (*wall)(int64_t *seconds, uint64_t *picoseconds);
};
HL_PRIVATE extern HAMLIB_EXPORT(void)
gps_service_set_clocks(struct gps_service *svc,
                       const struct gps_clocks *clocks);

/* The options as they are now. Thread-safe. */
HL_PRIVATE extern HAMLIB_EXPORT(void)
gps_service_copy_config(struct gps_service *svc, struct gps_config *out);

/* 1 if gps_source allows a source that is there: for "feed" a configured feed,
 * for "rig" a position command of the rig's model, for "auto" either of them;
 * otherwise 0. Does no I/O. */
HL_PRIVATE extern HAMLIB_EXPORT(int) gps_service_has_source(RIG *rig);
/* The same for GPS time: a configured feed, or the model's get_time entry. A
 * position command is no source of time. */
HL_PRIVATE extern HAMLIB_EXPORT(int) gps_service_has_time_source(RIG *rig);

/* 1 if one name is /dev/cu.X and the other /dev/tty.X with the same X: macOS
 * gives each serial port these two nodes, with different device numbers.
 * Compares the names only. */
HL_PRIVATE extern HAMLIB_EXPORT(int)
gps_is_cu_tty_pair(const char *a, const char *b);

#endif /* HAMLIB_GPS_H */
