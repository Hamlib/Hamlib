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

/* Pairs GPS time marks with the steady clock. */
/* A mark can be late, because the sentence took time to arrive, but never */
/* early. So the mark with the largest UTC minus steady time is the truest. */

#include "hamlib/config.h"

#include <string.h>

#include "hamlib/rig.h"
#include "gps_clock.h"

#define DRIFT_STEP_MS  20000    /* 50 ppm: the steady clock is off 1 ms more */


static int is_less_late(const struct gps_clock_mark *a,
                        const struct gps_clock_mark *b)
{
    return a->diff_ms > b->diff_ms
           || (a->diff_ms == b->diff_ms && a->mono_ms >= b->mono_ms);
}


/* The least late mark of the window. There is one after the first mark. */
static const struct gps_clock_mark *find_pairing(const struct gps_clock *c)
{
    const struct gps_clock_mark *best = NULL;

    for (int i = 0; i < GPS_CLOCK_SLOTS; i++)
    {
        const struct gps_clock_mark *m = &c->slots[i];

        if (m->used && c->newest_mono_ms - m->mono_ms < GPS_CLOCK_WINDOW_MS
                && (!best || is_less_late(m, best)))
        {
            best = m;
        }
    }

    return best;
}


static void take(struct gps_clock *c, const struct gps_clock_mark *m)
{
    uint64_t second = (uint64_t) m->mono_ms / 1000;
    struct gps_clock_mark *slot = &c->slots[second % GPS_CLOCK_SLOTS];

    /* a mark of another second in this slot has left the window */
    if (!slot->used || (uint64_t) slot->mono_ms / 1000 != second
            || is_less_late(m, slot))
    {
        *slot = *m;
    }

    if (!c->has_mark || m->mono_ms >= c->newest_mono_ms)
    {
        c->newest_mono_ms = m->mono_ms;
        c->newest_label = m->label;
    }

    c->has_mark = 1;
}


/* 1 if the marks set aside and this one agree with each other. */
static int is_row(const struct gps_clock *c, const struct gps_clock_mark *m)
{
    int64_t lowest = m->diff_ms, highest = m->diff_ms;

    for (int i = 0; i < c->aside_count; i++)
    {
        int64_t diff_ms = c->aside[i].diff_ms;

        lowest = diff_ms < lowest ? diff_ms : lowest;
        highest = diff_ms > highest ? diff_ms : highest;
    }

    return highest - lowest <= GPS_CLOCK_STEP_MS;
}


/* 1 if this mark is later than the marks set aside, as the second sentence of
 * one second can be, and the last of them is recent: it says nothing against
 * them. There has to be one. */
static int is_later_than_row(const struct gps_clock *c,
                             const struct gps_clock_mark *m)
{
    const struct gps_clock_mark *last = &c->aside[c->aside_count - 1];

    return !is_row(c, m) && m->diff_ms < last->diff_ms
           && m->mono_ms - last->mono_ms < GPS_CLOCK_ROW_MS;
}


/* Adds the mark to the row, which first loses its oldest marks until the rest
 * agree with this one. A third that agrees is a step and does not come here. */
static void set_aside(struct gps_clock *c, const struct gps_clock_mark *m)
{
    while (c->aside_count > 0 && !is_row(c, m))
    {
        c->aside_count--;
        memmove(&c->aside[0], &c->aside[1],
                (size_t) c->aside_count * sizeof(c->aside[0]));
    }

    c->aside[c->aside_count++] = *m;
}


/* Starts again with the marks set aside and this one. */
static void step(struct gps_clock *c, const struct gps_clock_mark *m)
{
    struct gps_clock_mark row[GPS_CLOCK_STEP_COUNT - 1];

    memcpy(row, c->aside, sizeof(row));
    gps_clock_init(c);

    for (int i = 0; i < GPS_CLOCK_STEP_COUNT - 1; i++)
    {
        take(c, &row[i]);
    }

    take(c, m);
}


/* A mark while there is no trust in a single one. */
static int prove(struct gps_clock *c, const struct gps_clock_mark *m)
{
    if (m->mono_ms <= c->distrust_mono_ms)
    {
        return GPS_CLOCK_MARK_IGNORED;
    }

    if (c->aside_count > 0)
    {
        const struct gps_clock_mark *last = &c->aside[c->aside_count - 1];

        if (m->label != last->label)
        {
            c->aside_count = 0;
        }
        else if (is_later_than_row(c, m))
        {
            return GPS_CLOCK_MARK_ASIDE;
        }
        else if (!is_row(c, m))
        {
            c->aside_count = 0;
        }
        else if (m->mono_ms - last->mono_ms < GPS_CLOCK_APART_MS)
        {
            return GPS_CLOCK_MARK_ASIDE;
        }
        else if (c->aside_count == GPS_CLOCK_STEP_COUNT - 1)
        {
            step(c, m);
            return GPS_CLOCK_MARK_STEP;
        }
    }

    set_aside(c, m);
    return GPS_CLOCK_MARK_ASIDE;
}


/* A mark that disagrees with the pairing by off_ms, which is negative for one
 * that is later. */
static int disagree(struct gps_clock *c, const struct gps_clock_mark *m,
                    int64_t off_ms)
{
    /* A sentence can be late: that speaks against the pairing only when no mark
     * has agreed with it for a while. So a single mark of a step back with
     * silence after it leaves the time locked until holdover_ms. */
    if (off_ms < 0 && m->mono_ms - c->newest_mono_ms < GPS_CLOCK_PASS_MS)
    {
        return GPS_CLOCK_MARK_IGNORED;
    }

    if (c->aside_count > 0 && is_later_than_row(c, m))
    {
        return GPS_CLOCK_MARK_IGNORED;
    }

    if (c->aside_count == GPS_CLOCK_STEP_COUNT - 1 && is_row(c, m))
    {
        step(c, m);
        return GPS_CLOCK_MARK_STEP;
    }

    set_aside(c, m);
    return GPS_CLOCK_MARK_ASIDE;
}


void gps_clock_init(struct gps_clock *c)
{
    memset(c, 0, sizeof(*c));
}


void gps_clock_distrust(struct gps_clock *c, int64_t mono_ms)
{
    gps_clock_init(c);
    c->is_unproven = 1;
    c->distrust_mono_ms = mono_ms;
}


void gps_clock_clear(struct gps_clock *c)
{
    if (c->is_unproven)
    {
        gps_clock_distrust(c, c->distrust_mono_ms);
    }
    else
    {
        gps_clock_init(c);
    }
}


int gps_clock_mark(struct gps_clock *c, int64_t utc_ms, int64_t mono_ms,
                   uint8_t label, uint32_t uncertainty_ms)
{
    struct gps_clock_mark m = { 0 };

    if (utc_ms < 0 || utc_ms > GPS_CLOCK_MAX_MS)
    {
        return GPS_CLOCK_MARK_IGNORED;
    }

    /* a receiver that lost count of the GPS weeks is 1024 of them back */
    while (utc_ms < GPS_CLOCK_FLOOR_MS)
    {
        utc_ms += GPS_CLOCK_ERA_MS;
    }

    m.diff_ms = utc_ms - mono_ms;
    m.mono_ms = mono_ms;
    m.uncertainty_ms = uncertainty_ms;
    m.label = label;
    m.used = 1;

    if (mono_ms < 0 || (c->has_mark && mono_ms < c->newest_mono_ms))
    {
        return GPS_CLOCK_MARK_IGNORED;
    }

    if (c->is_unproven)
    {
        return prove(c, &m);
    }

    /* a radio's own time and GPS time are never mixed */
    if (c->has_mark && label != c->newest_label)
    {
        gps_clock_init(c);
    }

    /* after a whole window of silence there is nothing to compare with */
    if (c->has_mark && mono_ms - c->newest_mono_ms < GPS_CLOCK_WINDOW_MS)
    {
        int64_t off_ms = m.diff_ms - find_pairing(c)->diff_ms;

        if (off_ms > GPS_CLOCK_STEP_MS || off_ms < -GPS_CLOCK_STEP_MS)
        {
            return disagree(c, &m, off_ms);
        }
    }

    /* A pairing can have begun with a late sentence, whose like agree with it:
     * they say nothing against a row of marks that are less late */
    if (c->aside_count > 0 && !is_later_than_row(c, &m))
    {
        c->aside_count = 0;
    }

    take(c, &m);
    return GPS_CLOCK_MARK_TAKEN;
}


int gps_clock_read(const struct gps_clock *c, int64_t now_mono_ms,
                   const struct gps_clock_params *p,
                   struct gps_clock_reading *out)
{
    const struct gps_clock_mark *pairing;
    int64_t age_ms, pairing_age_ms, uncertainty_ms;

    if (!c->has_mark)
    {
        return 0;
    }

    age_ms = now_mono_ms - c->newest_mono_ms;
    age_ms = age_ms < 0 ? 0 : age_ms;

    if (age_ms >= p->withdraw_ms)
    {
        return 0;
    }

    pairing = find_pairing(c);
    pairing_age_ms = now_mono_ms - pairing->mono_ms;
    pairing_age_ms = pairing_age_ms < 0 ? 0 : pairing_age_ms;
    uncertainty_ms = pairing->uncertainty_ms + pairing_age_ms / DRIFT_STEP_MS;

    out->utc_ms = now_mono_ms + pairing->diff_ms + p->offset_ms;
    out->age_ms = (uint32_t) age_ms;
    out->uncertainty_ms = uncertainty_ms > UINT32_MAX ? UINT32_MAX
                          : (uint32_t) uncertainty_ms;
    out->label = c->newest_label;
    out->flags = 0;

    if (age_ms >= p->holdover_ms || c->aside_count > 0)
    {
        out->flags = RIG_STREAM_TIME_FLAG_HOLDOVER;
    }
    else if (c->newest_label == RIG_STREAM_TIME_SRC_GPS)
    {
        out->flags = RIG_STREAM_TIME_FLAG_LOCKED;
    }

    return 1;
}
