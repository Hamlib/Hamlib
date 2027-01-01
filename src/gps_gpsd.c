/*
 *  Hamlib gpsd line parser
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


/* Parses the TPV and SKY reports of gpsd's JSON protocol. */

#include "hamlib/config.h"

#include <string.h>

#include "hamlib/rig.h"
#include "cJSON.h"
#include "gps_gpsd.h"

#define GPSD_MAX_SATELLITES  255


/* The number called name, if it is a number from min to max. */
static int get_number(const cJSON *object, const char *name, double min,
                      double max, double *value)
{
    const cJSON *item = cJSON_GetObjectItemCaseSensitive(object, name);

    if (!cJSON_IsNumber(item)
            || !(item->valuedouble >= min && item->valuedouble <= max))
    {
        return 0;
    }

    *value = item->valuedouble;
    return 1;
}


/* The number in count digits at s, or -1. Stops at the first non-digit. */
static int parse_digits(const char *s, int count)
{
    int value = 0;

    while (count-- > 0)
    {
        if (*s < '0' || *s > '9')
        {
            return -1;
        }

        value = value * 10 + (*s++ - '0');
    }

    return value;
}


/* Days from 1970-01-01 to a Gregorian date (there is no timegm on Windows). */
static int64_t days_from_civil(int year, int month, int day)
{
    int64_t y = month <= 2 ? year - 1 : year;   /* the year starts in March */
    int64_t era = y / 400;
    int64_t yoe = y - era * 400;
    int64_t doy = (153 * (month > 2 ? month - 3 : month + 9) + 2) / 5 + day - 1;
    int64_t doe = yoe * 365 + yoe / 4 - yoe / 100 + doy;

    return era * 146097 + doe - 719468;
}


static int month_length(int year, int month)
{
    static const int length[] = { 31, 28, 31, 30, 31, 30, 31, 31, 30, 31, 30, 31 };
    int leap = (year % 4 == 0 && year % 100 != 0) || year % 400 == 0;

    return length[month - 1] + (month == 2 && leap);
}


/* "yyyy-mm-ddThh:mm:ss[.f]Z", one to nine digits of fraction. Returns 1 on
 * success. Each test relies on the ones before it not to pass the end. */
static int parse_time(const char *s, int64_t *seconds, uint32_t *millis)
{
    int year, month, day, hour, minute, second;
    int ms = 0, scale = 100, digits = 0;

    if ((year = parse_digits(s, 4)) < 1970 || s[4] != '-'
            || (month = parse_digits(s + 5, 2)) < 1 || month > 12
            || s[7] != '-'
            || (day = parse_digits(s + 8, 2)) < 1
            || day > month_length(year, month) || s[10] != 'T'
            || (hour = parse_digits(s + 11, 2)) < 0 || hour > 23
            || s[13] != ':'
            || (minute = parse_digits(s + 14, 2)) < 0 || minute > 59
            || s[16] != ':'
            || (second = parse_digits(s + 17, 2)) < 0
            || second > 60)                     /* 60: a leap second */
    {
        return 0;
    }

    s += 19;

    if (*s == '.')
    {
        for (s++; *s >= '0' && *s <= '9'; s++, scale /= 10)
        {
            ms += (*s - '0') * scale;

            if (++digits > 9)
            {
                return 0;
            }
        }

        if (digits == 0)
        {
            return 0;
        }
    }

    if (strcmp(s, "Z") != 0)
    {
        return 0;
    }

    *seconds = days_from_civil(year, month, day) * 86400
               + hour * 3600 + minute * 60 + second;
    *millis = ms;
    return 1;
}


/* The satellites in the list that are used, or -1 without a list. */
static int count_used(const cJSON *list)
{
    const cJSON *satellite;
    int used = 0;

    if (!cJSON_IsArray(list))
    {
        return -1;
    }

    cJSON_ArrayForEach(satellite, list)
    {
        used += cJSON_IsTrue(cJSON_GetObjectItemCaseSensitive(satellite, "used"));
    }

    return used;
}


/* A SKY without a usable value leaves the earlier one in place. */
static void parse_sky(struct gps_gpsd *g, const cJSON *sky)
{
    double value;
    int satellites = -1;

    if (cJSON_GetObjectItemCaseSensitive(sky, "uSat") == NULL)
    {
        satellites = count_used(
                         cJSON_GetObjectItemCaseSensitive(sky, "satellites"));
    }
    else if (get_number(sky, "uSat", 0, GPSD_MAX_SATELLITES, &value))
    {
        satellites = (int) value;
    }

    if (satellites >= 0 && satellites <= GPSD_MAX_SATELLITES)
    {
        g->satellites = satellites;
        g->have_sky |= RIG_POSITION_VALID_SATELLITES;
    }

    if (get_number(sky, "hdop", 0, 1000, &value))
    {
        g->hdop = (float) value;
        g->have_sky |= RIG_POSITION_VALID_HDOP;
    }
}


/* What only a record with a fix carries. */
static void add_fix_values(const struct gps_gpsd *g, const cJSON *tpv,
                           struct rig_position *pos)
{
    double value;

    if (get_number(tpv, "altMSL", -1000, 100000, &value)
            || (cJSON_GetObjectItemCaseSensitive(tpv, "altMSL") == NULL
                && get_number(tpv, "alt", -1000, 100000, &value)))
    {
        pos->altitude = value;
        pos->valid |= RIG_POSITION_VALID_ALTITUDE;
    }

    if (get_number(tpv, "speed", 0, 515, &value) && value < 515)
    {
        pos->speed = value;
        pos->valid |= RIG_POSITION_VALID_SPEED;
    }

    if (get_number(tpv, "track", 0, 360, &value))
    {
        pos->course = value;
        pos->valid |= RIG_POSITION_VALID_COURSE;
    }

    pos->satellites = g->satellites;
    pos->hdop = g->hdop;
    pos->valid |= g->have_sky;
}


static void parse_tpv(const struct gps_gpsd *g, const cJSON *tpv,
                      struct rig_position *pos)
{
    const cJSON *time = cJSON_GetObjectItemCaseSensitive(tpv, "time");
    double mode = 0, latitude, longitude;

    memset(pos, 0, sizeof(*pos));
    pos->origin = RIG_POSITION_ORIGIN_EXTERNAL;
    get_number(tpv, "mode", 2, 3, &mode);

    if ((mode == 2 || mode == 3)
            && get_number(tpv, "lat", -90, 90, &latitude)
            && get_number(tpv, "lon", -180, 180, &longitude))
    {
        pos->fix = mode == 2 ? RIG_POSITION_FIX_2D : RIG_POSITION_FIX_3D;
        pos->latitude = latitude;
        pos->longitude = longitude;
        pos->valid |= RIG_POSITION_VALID_LATLON;
        add_fix_values(g, tpv, pos);
    }

    if (cJSON_IsString(time)
            && parse_time(time->valuestring, &pos->fix_seconds,
                          &pos->fix_millis))
    {
        pos->valid |= RIG_POSITION_VALID_FIX_TIME;

        if (pos->fix != RIG_POSITION_FIX_NONE)
        {
            pos->valid |= RIG_POSITION_VALID_TIME_IS_GPS;
        }
    }
}


void gps_gpsd_init(struct gps_gpsd *g)
{
    memset(g, 0, sizeof(*g));
}


int gps_gpsd_feed_line(struct gps_gpsd *g, const char *line,
                       struct rig_position *out)
{
    /* the last argument refuses anything but blanks after the object */
    cJSON *root = cJSON_ParseWithOpts(line, NULL, 1);
    const cJSON *class = cJSON_GetObjectItemCaseSensitive(root, "class");
    int result = 0;

    if (!cJSON_IsObject(root) || !cJSON_IsString(class))
    {
        result = -RIG_EPROTO;
    }
    else if (strcmp(class->valuestring, "TPV") == 0)
    {
        parse_tpv(g, root, out);
        result = 1;
    }
    else if (strcmp(class->valuestring, "SKY") == 0)
    {
        parse_sky(g, root);
    }

    cJSON_Delete(root);
    return result;
}
