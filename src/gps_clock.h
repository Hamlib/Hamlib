/*
 *  Hamlib GPS clock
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

/* Pairs GPS time marks with the steady clock, to tell UTC between marks. */
/* No clock, no lock and no I/O in here: every time is a parameter. */

#ifndef HAMLIB_GPS_CLOCK_H
#define HAMLIB_GPS_CLOCK_H

#include <stdint.h>

#include "hamlib/rig.h"

#define GPS_CLOCK_WINDOW_MS  60000              /* the least-late mark of this long counts */
#define GPS_CLOCK_STEP_MS    500                /* a mark further off than this disagrees */
#define GPS_CLOCK_STEP_COUNT 3                  /* so many in a row that agree with each other: a step */
#define GPS_CLOCK_APART_MS   500                /* marks that come faster than this prove nothing more */
#define GPS_CLOCK_PASS_MS    1500               /* so long after the last mark taken later ones are passed over */
#define GPS_CLOCK_ROW_MS     3000               /* so long a row passes later marks over */
#define GPS_CLOCK_FLOOR_MS   1798761600000LL    /* 2027-01-01T00:00:00Z: no true mark is older */
#define GPS_CLOCK_ERA_MS     619315200000LL     /* 1024 weeks */
#define GPS_CLOCK_MAX_MS     253402300799999LL  /* 9999-12-31T23:59:59.999Z: no receiver sends a later one */

/* The seconds of steady time that a window can touch */
#define GPS_CLOCK_SLOTS      (GPS_CLOCK_WINDOW_MS / 1000 + 1)

struct gps_clock_mark
{
    int64_t diff_ms;            /* UTC minus steady time: larger is less late */
    int64_t mono_ms;
    uint32_t uncertainty_ms;
    uint8_t label;
    uint8_t used;
};

/* Each second of steady time keeps one mark, its least late one. When that
 * mark gets too old for the window, the other marks of its second are gone
 * with it, up to a second early. The time told can then be a little behind
 * what the least late mark of the last minute gives, never ahead of it.
 * All marks kept here have the same label.
 * The row of marks set aside agree with each other and not with the pairing. A
 * mark that is taken ends the row, unless it is later than the row and the last
 * of the row is less than GPS_CLOCK_ROW_MS old. Of two clocks in one feed that
 * are more than GPS_CLOCK_STEP_MS apart, the later one is passed over for
 * good. */
struct gps_clock
{
    struct gps_clock_mark slots[GPS_CLOCK_SLOTS];
    struct gps_clock_mark aside[GPS_CLOCK_STEP_COUNT - 1];  /* oldest first */
    int aside_count;            /* the length of that row */
    int is_unproven;            /* there is no time until that row is full */
    int64_t distrust_mono_ms;   /* a mark no later than this is not in the row */
    int has_mark;
    int64_t newest_mono_ms;     /* of the newest taken mark */
    uint8_t newest_label;       /* of every mark kept here */
};

struct gps_clock_params
{
    int offset_ms;              /* added to the time told */
    int holdover_ms;            /* at this age the time is no longer locked */
    int withdraw_ms;            /* at this age there is no time any more */
};

struct gps_clock_reading
{
    int64_t utc_ms;             /* UTC now, ms since 1970 */
    uint32_t age_ms;            /* since the newest mark that was taken */
    uint32_t uncertainty_ms;
    uint8_t label;              /* of every mark used: RIG_STREAM_TIME_SRC_GPS or _RADIO */
    uint8_t flags;              /* RIG_STREAM_TIME_FLAG_LOCKED, _HOLDOVER or 0 */
};

enum
{
    GPS_CLOCK_MARK_IGNORED = 0, /* older than the newest taken mark, or below 0,
                                 * or not a time of the years 1970 to 9999, or
                                 * not later than gps_clock_distrust(), or
                                 * passed over: later than the pairing within
                                 * GPS_CLOCK_PASS_MS of the newest taken mark,
                                 * or than the marks set aside within
                                 * GPS_CLOCK_ROW_MS of the last of them */
    GPS_CLOCK_MARK_TAKEN,       /* agrees with the pairing, or is the first of
                                 * its label */
    GPS_CLOCK_MARK_ASIDE,       /* disagrees, or is not proven: changes nothing
                                 * yet */
    GPS_CLOCK_MARK_STEP         /* the third that disagrees alike, or that proves
                                 * the time: a new pairing */
};

HL_PRIVATE extern HAMLIB_EXPORT(void) gps_clock_init(struct gps_clock *c);

/* Empties the clock and trusts no single mark after that: there is a time again
 * once GPS_CLOCK_STEP_COUNT marks agree, each later than steady time mono_ms
 * and GPS_CLOCK_APART_MS after the one before it. A mark that is later than the
 * others, as the second sentence of one second can be, is passed over, but not
 * once the last of them is GPS_CLOCK_ROW_MS old. gps_clock_init() ends all
 * that. */
HL_PRIVATE extern HAMLIB_EXPORT(void)
gps_clock_distrust(struct gps_clock *c, int64_t mono_ms);

/* Drops every mark, as gps_clock_init() does, but a clock that trusts no single
 * mark goes on so. */
HL_PRIVATE extern HAMLIB_EXPORT(void) gps_clock_clear(struct gps_clock *c);

/* utc_ms was true no later than steady time mono_ms, which is not negative.
 * Returns one of GPS_CLOCK_MARK_*. Marks count in the order of the calls. A
 * mark with another label than the marks before it drops them all and starts
 * again alone, so that a time has one origin. */
HL_PRIVATE extern HAMLIB_EXPORT(int)
gps_clock_mark(struct gps_clock *c, int64_t utc_ms, int64_t mono_ms,
               uint8_t label, uint32_t uncertainty_ms);

/* 1 and *out filled, or 0 without a mark or when the newest taken mark is
 * withdraw_ms old or older. */
HL_PRIVATE extern HAMLIB_EXPORT(int)
gps_clock_read(const struct gps_clock *c, int64_t now_mono_ms,
               const struct gps_clock_params *p,
               struct gps_clock_reading *out);

#endif /* HAMLIB_GPS_CLOCK_H */
