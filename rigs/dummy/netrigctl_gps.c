/*
 *  Hamlib NET rigctl, the answer of \get_position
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

/* Reads the text that a rigctld answers to \get_position. */

#include "hamlib/config.h"

#include <float.h>
#include <stdint.h>
#include <string.h>

#include "hamlib/rig.h"
#include "gps_text.h"
#include "gps_time.h"
#include "netrigctl_gps.h"
#include "rigctl_protocol.h"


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


/* The FixTime in exactly the form that the server prints,
 * 2027-01-01T13:06:41.000Z.  Anything else, and a date or time that does not
 * exist, leaves the time unknown. */
static void parse_fix_time(const char *value, struct rig_position *pos)
{
    if (strlen(value) == strlen("2027-01-01T13:06:41.000Z")
            && gps_time_parse(value, &pos->fix_seconds, &pos->fix_millis))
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


void netrigctl_position_init(struct netrigctl_position *p)
{
    memset(p, 0, sizeof(*p));
}


void netrigctl_position_line(struct netrigctl_position *p, char *line)
{
    char *value = strchr(line, ':');

    if (value == NULL)
    {
        return;
    }

    *value++ = '\0';

    if (*value == ' ')
    {
        value++;
    }

    /* an empty value is one that the server does not know */
    if (*value != '\0' && parse_value(p, line, value) != RIG_OK)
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
