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

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "hamlib/rig.h"
#include "cJSON.h"
#include "gps_gpsd.h"
#include "gps_time.h"

#define GPSD_MAX_SATELLITES  255
#define GPSD_LINE_SIZE       16384  /* a SKY line can run to many kilobytes */
#define GPSD_MAX_FRACTION    18     /* more digits than a double holds */
#define GPSD_MAX_EXP_DIGITS  4
#define GPSD_MAX_DEPTH       8      /* cJSON calls itself for each level */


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
            && gps_time_parse(time->valuestring, &pos->fix_seconds,
                              &pos->fix_millis))
    {
        pos->valid |= RIG_POSITION_VALID_FIX_TIME;

        if (pos->fix != RIG_POSITION_FIX_NONE)
        {
            pos->valid |= RIG_POSITION_VALID_TIME_IS_GPS;
        }
    }
}


static size_t count_digits(const char *s)
{
    size_t n = 0;

    while (s[n] >= '0' && s[n] <= '9')
    {
        n++;
    }

    return n;
}


/* Adds length bytes to out, which has size bytes. Returns 1 if they fitted. */
static int append(char *out, size_t size, size_t *used, const char *s,
                  size_t length)
{
    if (length >= size - *used)
    {
        return 0;
    }

    memcpy(out + *used, s, length);
    *used += length;
    return 1;
}


/* One number, the length bytes at s. A number with a fraction is written as a
 * whole mantissa and an exponent; any other, and a malformed one, as it is.
 * Returns 0 when it does not fit or its exponent is too long. */
static int append_number(char *out, size_t size, size_t *used, const char *s,
                         size_t length)
{
    const char *end = s + length, *p = s, *whole, *fraction, *exp_digits;
    size_t whole_count, fraction_count, exp_count = 0, kept;
    int exponent = 0, exp_sign = 1;
    char tail[16];

    p += (*p == '-');
    whole = p;
    whole_count = count_digits(p);
    p += whole_count;

    if (whole_count == 0 || *p != '.')
    {
        return append(out, size, used, s, length);
    }

    fraction = ++p;
    fraction_count = count_digits(p);
    p += fraction_count;
    exp_digits = p;

    if (*p == 'e' || *p == 'E')
    {
        p++;

        if (*p == '+' || *p == '-')
        {
            exp_sign = *p++ == '-' ? -1 : 1;
        }

        exp_digits = p;
        exp_count = count_digits(p);
        p += exp_count;

        if (exp_count == 0)
        {
            fraction_count = 0;     /* malformed */
        }
    }

    if (fraction_count == 0 || p != end)
    {
        return append(out, size, used, s, length);
    }

    if (exp_count > GPSD_MAX_EXP_DIGITS)
    {
        return 0;
    }

    while (exp_count-- > 0)
    {
        exponent = exponent * 10 + (*exp_digits++ - '0');
    }

    kept = fraction_count > GPSD_MAX_FRACTION ? GPSD_MAX_FRACTION
           : fraction_count;
    exponent = exp_sign * exponent - (int) kept;

    if (*s == '-' && !append(out, size, used, "-", 1))
    {
        return 0;
    }

    /* JSON allows no leading zeros: drop them, but keep one digit */
    while (whole_count > 0 && *whole == '0')
    {
        whole++;
        whole_count--;
    }

    if (whole_count == 0)
    {
        while (kept > 1 && *fraction == '0')
        {
            fraction++;
            kept--;
        }
    }

    snprintf(tail, sizeof(tail), "e%d", exponent);

    return append(out, size, used, whole, whole_count)
           && append(out, size, used, fraction, kept)
           && append(out, size, used, tail, strlen(tail));
}


/* cJSON reads numbers with strtod, which under some locales wants a comma for
 * the decimal point. Copies line to out with no decimal point left in any
 * number; strings are left alone. Returns 0 when it does not fit or objects
 * and arrays are nested too deep. */
static int prepare_line(const char *line, char *out, size_t size)
{
    size_t used = 0, length;
    int in_string = 0, depth = 0;

    for (; *line; line += length)
    {
        length = 1;

        if (in_string)
        {
            if (*line == '\\' && line[1] != '\0')
            {
                length = 2;
            }
            else if (*line == '"')
            {
                in_string = 0;
            }
        }
        else if (*line == '"')
        {
            in_string = 1;
        }
        else if (*line == '-' || (*line >= '0' && *line <= '9'))
        {
            length = strspn(line, "0123456789+-.eE");

            if (!append_number(out, size, &used, line, length))
            {
                return 0;
            }

            continue;
        }
        else if (*line == '.')
        {
            /* ".5" is not a number: it stays, for cJSON to refuse */
            length = strspn(line, "0123456789+-.eE");
        }
        else if (*line == '{' || *line == '[')
        {
            if (++depth > GPSD_MAX_DEPTH)
            {
                return 0;
            }
        }
        else if (*line == '}' || *line == ']')
        {
            depth--;
        }

        if (!append(out, size, &used, line, length))
        {
            return 0;
        }
    }

    out[used] = '\0';
    return 1;
}


void gps_gpsd_init(struct gps_gpsd *g)
{
    memset(g, 0, sizeof(*g));
}


int gps_gpsd_feed_line(struct gps_gpsd *g, const char *line,
                       struct rig_position *out)
{
    char *text = malloc(GPSD_LINE_SIZE);    /* much for a thread's stack */
    cJSON *root;
    const cJSON *class;
    int result = 0;

    if (text == NULL)
    {
        return -RIG_ENOMEM;
    }

    if (!prepare_line(line, text, GPSD_LINE_SIZE))
    {
        free(text);
        return -RIG_EPROTO;
    }

    /* the last argument refuses anything but blanks after the object */
    root = cJSON_ParseWithOpts(text, NULL, 1);
    free(text);
    class = cJSON_GetObjectItemCaseSensitive(root, "class");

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
