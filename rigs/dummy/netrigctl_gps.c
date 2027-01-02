/*
 *  Hamlib NET rigctl, the answers of \get_position and \get_time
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

/* Reads the text that a rigctld answers to \get_position and \get_time. */

#include "hamlib/config.h"

#include <float.h>
#include <math.h>
#include <stdint.h>
#include <string.h>

#include "hamlib/rig.h"
#include "gps_text.h"
#include "gps_time.h"
#include "netrigctl_gps.h"
#include "rigctl_protocol.h"
#include "stream_time.h"


/* A number from min to max, whatever the locale. */
static int parse_number(const char *value, double min, double max,
                        double *number)
{
    if (rigctl_parse_double(value, RIGCTL_DECIMAL_DOT_ONLY, number) != RIG_OK
            || !(*number >= min && *number <= max))
    {
        return -RIG_EPROTO;
    }

    return RIG_OK;
}


/* A whole number from 0 to UINT32_MAX. */
static int parse_uint32(const char *value, uint32_t *number)
{
    double parsed;

    if (parse_number(value, 0, UINT32_MAX, &parsed) != RIG_OK
            || parsed != floor(parsed))
    {
        return -RIG_EPROTO;
    }

    *number = (uint32_t) parsed;
    return RIG_OK;
}


/* A time in exactly the form that the server prints, 2027-01-01T13:06:41.000Z.
 * Returns 1, or 0 for anything else and for a date or time that does not
 * exist. */
static int parse_utc(const char *value, int64_t *seconds, uint32_t *millis)
{
    return strlen(value) == strlen("2027-01-01T13:06:41.000Z")
           && gps_time_parse(value, seconds, millis);
}


/* A FixTime that is not one leaves the time unknown. */
static void parse_fix_time(const char *value, struct rig_position *pos)
{
    if (parse_utc(value, &pos->fix_seconds, &pos->fix_millis))
    {
        pos->valid |= RIG_POSITION_VALID_FIX_TIME;
    }
}


/* One value that is not empty.  Returns -RIG_EPROTO if it cannot be right. */
static int parse_value(struct netrigctl_position *p, const char *key,
                       const char *value)
{
    struct rig_position *pos = &p->pos;
    double number;
    int word;

    if (strcmp(key, "Latitude") == 0)
    {
        p->has_latitude = 1;
        return parse_number(value, -90, 90, &pos->latitude);
    }

    if (strcmp(key, "Longitude") == 0)
    {
        p->has_longitude = 1;
        return parse_number(value, -180, 180, &pos->longitude);
    }

    if (strcmp(key, "Altitude") == 0)
    {
        pos->valid |= RIG_POSITION_VALID_ALTITUDE;
        return parse_number(value, -DBL_MAX, DBL_MAX, &pos->altitude);
    }

    if (strcmp(key, "Speed") == 0)
    {
        pos->valid |= RIG_POSITION_VALID_SPEED;
        return parse_number(value, 0, DBL_MAX, &pos->speed);
    }

    if (strcmp(key, "Course") == 0)
    {
        pos->valid |= RIG_POSITION_VALID_COURSE;
        return parse_number(value, -360, 360, &pos->course);
    }

    if (strcmp(key, "Fix") == 0)
    {
        word = gps_fix_parse(value);

        if (word < 0)
        {
            return -RIG_EPROTO;
        }

        pos->fix = word;
        p->has_fix = 1;
    }
    else if (strcmp(key, "Origin") == 0)
    {
        word = gps_origin_parse(value);
        pos->origin = word < 0 ? RIG_POSITION_ORIGIN_UNKNOWN : word;
    }
    else if (strcmp(key, "Satellites") == 0)
    {
        if (parse_number(value, 0, INT32_MAX, &number) != RIG_OK)
        {
            return -RIG_EPROTO;
        }

        pos->satellites = (int32_t) number;
        pos->valid |= RIG_POSITION_VALID_SATELLITES;
    }
    else if (strcmp(key, "HDOP") == 0)
    {
        if (parse_number(value, 0, FLT_MAX, &number) != RIG_OK)
        {
            return -RIG_EPROTO;
        }

        pos->hdop = (float) number;
        pos->valid |= RIG_POSITION_VALID_HDOP;
    }
    else if (strcmp(key, "FixTime") == 0)
    {
        parse_fix_time(value, pos);
    }
    else if (strcmp(key, "Age") == 0)
    {
        if (parse_number(value, 0, UINT32_MAX, &number) != RIG_OK)
        {
            return -RIG_EPROTO;
        }

        pos->age_ms = (uint32_t) number;
    }
    else if (strcmp(key, "Stale") == 0 && strcmp(value, "1") == 0)
    {
        pos->flags |= RIG_POSITION_FLAG_STALE;
    }

    /* Locator follows from the coordinates */
    return RIG_OK;
}


/* Cuts a "Key: value" line after the key. Returns the value, or NULL if there
 * is none: an empty value is one that the server does not know. */
static const char *split_line(char *line)
{
    char *value = strchr(line, ':');

    if (value == NULL)
    {
        return NULL;
    }

    *value++ = '\0';

    if (*value == ' ')
    {
        value++;
    }

    return *value != '\0' ? value : NULL;
}


void netrigctl_position_init(struct netrigctl_position *p)
{
    memset(p, 0, sizeof(*p));
}


void netrigctl_position_line(struct netrigctl_position *p, char *line)
{
    const char *value = split_line(line);

    if (value != NULL && parse_value(p, line, value) != RIG_OK)
    {
        p->status = -RIG_EPROTO;
    }
}


int netrigctl_position_finish(const struct netrigctl_position *p,
                              struct rig_position *pos)
{
    int has_latlon = p->has_latitude && p->has_longitude;

    if (p->status != RIG_OK)
    {
        return p->status;
    }

    /* Coordinates need a fix, and a 2D or 3D fix has coordinates.  UNKNOWN is
     * a radio that does not say whether it has one. */
    if (((p->has_latitude || p->has_longitude)
            && (!p->has_fix || p->pos.fix == RIG_POSITION_FIX_NONE))
            || (!has_latlon && (p->pos.fix == RIG_POSITION_FIX_2D
                                || p->pos.fix == RIG_POSITION_FIX_3D)))
    {
        return -RIG_EPROTO;
    }

    *pos = p->pos;

    if (has_latlon)
    {
        pos->valid |= RIG_POSITION_VALID_LATLON;
    }

    return RIG_OK;
}


/* One value that is not empty.  Returns -RIG_EPROTO if it cannot be right. */
static int parse_time_value(struct netrigctl_time *p, const char *key,
                            const char *value)
{
    struct rig_time *t = &p->t;
    uint32_t millis;
    double number;
    int word;

    if (strcmp(key, "UTC") == 0)
    {
        if (!parse_utc(value, &t->seconds, &millis))
        {
            return -RIG_EPROTO;
        }

        t->picoseconds = millis * RIG_STREAM_PS_PER_MS;
        p->has_utc = 1;
    }
    else if (strcmp(key, "Source") == 0)
    {
        word = gps_time_source_parse(value);

        if (word < 0)
        {
            return -RIG_EPROTO;
        }

        t->source = word;
    }
    else if (strcmp(key, "Accuracy") == 0)
    {
        word = gps_time_accuracy_parse(value);

        if (word < 0)
        {
            return -RIG_EPROTO;
        }

        t->accuracy = word;
    }
    else if (strcmp(key, "Locked") == 0 && strcmp(value, "1") == 0)
    {
        t->flags |= RIG_STREAM_TIME_FLAG_LOCKED;
    }
    else if (strcmp(key, "Holdover") == 0 && strcmp(value, "1") == 0)
    {
        t->flags |= RIG_STREAM_TIME_FLAG_HOLDOVER;
    }
    else if (strcmp(key, "Uncertainty") == 0)
    {
        return parse_uint32(value, &t->uncertainty_ms);
    }
    else if (strcmp(key, "HostOffset") == 0)
    {
        /* in microseconds it has to fit */
        if (parse_number(value, -9e15, 9e15, &number) != RIG_OK)
        {
            return -RIG_EPROTO;
        }

        t->host_offset_us = llround(number * 1000);
        t->valid |= RIG_TIME_VALID_HOST_OFFSET;
    }
    else if (strcmp(key, "Age") == 0)
    {
        t->valid |= RIG_TIME_VALID_AGE;
        return parse_uint32(value, &t->age_ms);
    }

    return RIG_OK;
}


void netrigctl_time_init(struct netrigctl_time *p)
{
    memset(p, 0, sizeof(*p));
}


void netrigctl_time_line(struct netrigctl_time *p, char *line)
{
    const char *value = split_line(line);

    if (value != NULL && parse_time_value(p, line, value) != RIG_OK)
    {
        p->status = -RIG_EPROTO;
    }
}


int netrigctl_time_finish(const struct netrigctl_time *p, int64_t first_line_ms,
                          int64_t rest_ms, struct rig_time *t)
{
    int64_t millis, uncertainty_ms;

    if (p->status != RIG_OK)
    {
        return p->status;
    }

    if (!p->has_utc || p->t.source == RIG_STREAM_TIME_SRC_NONE)
    {
        return -RIG_EPROTO;
    }

    *t = p->t;

    /* who tests only LOCKED must not rely on a time in holdover */
    if (t->flags & RIG_STREAM_TIME_FLAG_HOLDOVER)
    {
        t->flags &= (uint8_t) ~RIG_STREAM_TIME_FLAG_LOCKED;
    }

    /* The server read its clock at some moment before the first line came, or
     * after it if it sent that line early. Half of the first wait is the
     * middle; all of the rest has passed since. */
    millis = (int64_t)(t->picoseconds / RIG_STREAM_PS_PER_MS)
             + first_line_ms / 2 + rest_ms;
    t->seconds += millis / 1000;
    t->picoseconds = (uint64_t)(millis % 1000) * RIG_STREAM_PS_PER_MS;

    if (t->uncertainty_ms != 0)
    {
        uncertainty_ms = t->uncertainty_ms + (first_line_ms + 1) / 2 + rest_ms;
        t->uncertainty_ms = uncertainty_ms > UINT32_MAX ? UINT32_MAX
                            : (uint32_t) uncertainty_ms;
    }

    return RIG_OK;
}
