/*
 *  Hamlib NMEA 0183 parser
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

/* Parses the RMC, GGA, GSA and ZDA sentences of any talker. */
/* Numbers are read digit by digit, so the locale does not matter. */

#include "hamlib/config.h"

#include <string.h>

#include "hamlib/rig.h"
#include "gps_nmea.h"

#define NMEA_MAX_LINE    255        /* more than the standard's 82 */
#define NMEA_MAX_FIELDS  24
#define NMEA_MAX_NUMBER  15         /* a longer number reads as empty */
#define NMEA_KNOT_MPS    0.514444
#define NMEA_PAIR_MS     2000       /* RMC and GGA this close belong together */
#define MS_PER_DAY       86400000
#define MS_PER_10MIN     600000


static int is_digit(char c)
{
    return c >= '0' && c <= '9';
}


static int hex_value(char c)
{
    if (is_digit(c))
    {
        return c - '0';
    }

    if (c >= 'A' && c <= 'F')
    {
        return c - 'A' + 10;
    }

    if (c >= 'a' && c <= 'f')
    {
        return c - 'a' + 10;
    }

    return -1;
}


/* The number in count digits at s, or -1. */
static int parse_digits(const char *s, int count)
{
    int value = 0;

    while (count-- > 0)
    {
        if (!is_digit(*s))
        {
            return -1;
        }

        value = value * 10 + (*s++ - '0');
    }

    return value;
}


/* [-]digits[.digits], the whole field. Returns 1 on success. */
static int parse_number(const char *s, double *value)
{
    double mantissa = 0, divisor = 1;
    int negative = (*s == '-');
    int digits = 0, point = 0;

    if (strlen(s) > NMEA_MAX_NUMBER)
    {
        return 0;
    }

    for (s += negative; *s; s++)
    {
        if (*s == '.' && !point)
        {
            point = 1;
        }
        else if (is_digit(*s))
        {
            mantissa = mantissa * 10 + (*s - '0');
            divisor *= point ? 10 : 1;
            digits++;
        }
        else
        {
            return 0;
        }
    }

    if (digits == 0)
    {
        return 0;
    }

    *value = (negative ? -mantissa : mantissa) / divisor;
    return 1;
}


/* hhmmss[.sss] to milliseconds since midnight, or -1. */
static int parse_time(const char *s)
{
    int hour, minute, second, millis = 0, scale = 100;

    if (strlen(s) < 6 || strlen(s) > NMEA_MAX_NUMBER)
    {
        return -1;
    }

    hour = parse_digits(s, 2);
    minute = parse_digits(s + 2, 2);
    second = parse_digits(s + 4, 2);

    if (hour < 0 || hour > 23 || minute < 0 || minute > 59
            || second < 0 || second > 60)       /* 60: a leap second */
    {
        return -1;
    }

    s += 6;

    if (*s == '.')
    {
        for (s++; is_digit(*s); s++, scale /= 10)
        {
            millis += (*s - '0') * scale;
        }
    }

    if (*s != '\0')
    {
        return -1;
    }

    return ((hour * 60 + minute) * 60 + second) * 1000 + millis;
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


/* An impossible date is ignored: the date known before is kept. */
static void set_date(struct gps_nmea *n, int year, int month, int day)
{
    if (year < 1970 || month < 1 || month > 12 || day < 1
            || day > month_length(year, month))
    {
        return;
    }

    n->date_days = days_from_civil(year, month, day);
    n->has_date = 1;
}


/* A sentence's time of day has arrived: notice that midnight has passed. */
static void advance_clock(struct gps_nmea *n, int tod_ms)
{
    if (tod_ms < 0)
    {
        return;
    }

    if (n->has_date && n->last_tod_ms >= MS_PER_DAY - MS_PER_10MIN
            && tod_ms < MS_PER_10MIN)
    {
        n->date_days++;
    }

    n->last_tod_ms = tod_ms;
}


static int same_moment(int a_ms, int b_ms)
{
    int diff;

    if (a_ms < 0 || b_ms < 0)
    {
        return 0;
    }

    diff = a_ms > b_ms ? a_ms - b_ms : b_ms - a_ms;
    return diff <= NMEA_PAIR_MS || diff >= MS_PER_DAY - NMEA_PAIR_MS;
}


/* ddmm.mmmm or dddmm.mmmm and its hemisphere letter. Returns 1 on success. */
static int parse_angle(const char *s, const char *hemisphere, char positive,
                       char negative, int max_degrees, double *angle)
{
    double value, minutes;
    int degrees;

    if (!parse_number(s, &value) || value < 0 || value > max_degrees * 100
            || (hemisphere[0] != positive && hemisphere[0] != negative))
    {
        return 0;
    }

    degrees = (int)(value / 100);
    minutes = value - degrees * 100;

    if (minutes >= 60)
    {
        return 0;
    }

    *angle = degrees + minutes / 60;

    if (hemisphere[0] == negative)
    {
        *angle = -*angle;
    }

    return 1;
}


/* Latitude, N/S, longitude, E/W in four fields. Sets fix and LATLON. */
static void set_latlon(const struct gps_nmea *n, char *const *field,
                       struct rig_position *pos)
{
    double latitude, longitude;

    if (!parse_angle(field[0], field[1], 'N', 'S', 90, &latitude)
            || !parse_angle(field[2], field[3], 'E', 'W', 180, &longitude))
    {
        return;
    }

    pos->latitude = latitude;
    pos->longitude = longitude;
    pos->valid |= RIG_POSITION_VALID_LATLON;
    pos->fix = n->gsa_mode == 2 ? RIG_POSITION_FIX_2D
               : n->gsa_mode == 3 ? RIG_POSITION_FIX_3D
               : RIG_POSITION_FIX_UNKNOWN;
}


static void set_fix_time(const struct gps_nmea *n, int tod_ms,
                         struct rig_position *pos)
{
    if (!n->has_date || tod_ms < 0)
    {
        return;
    }

    pos->fix_seconds = n->date_days * 86400 + tod_ms / 1000;
    pos->fix_millis = tod_ms % 1000;
    pos->valid |= RIG_POSITION_VALID_FIX_TIME;

    if (pos->fix != RIG_POSITION_FIX_NONE)
    {
        pos->valid |= RIG_POSITION_VALID_TIME_IS_GPS;
    }
}


/* What only a GGA says, taken over into a record. */
static void add_gga_fields(const struct gps_nmea *n, struct rig_position *pos)
{
    pos->altitude = n->gga.altitude;
    pos->satellites = n->gga.satellites;
    pos->hdop = n->gga.hdop;
    pos->valid |= n->gga.valid;
}


/* What only an RMC says, taken over into a record. */
static void add_rmc_fields(const struct gps_nmea *n, struct rig_position *pos)
{
    pos->speed = n->rmc.speed;
    pos->course = n->rmc.course;
    pos->valid |= n->rmc.valid;
}


/* $--RMC,time,status,lat,N/S,lon,E/W,knots,course,ddmmyy,... */
static void parse_rmc(struct gps_nmea *n, char *const *field,
                     struct rig_position *pos)
{
    int tod_ms = parse_time(field[1]);
    double value;

    advance_clock(n, tod_ms);

    if (tod_ms >= 0 && strlen(field[9]) == 6)
    {
        int day = parse_digits(field[9], 2);
        int month = parse_digits(field[9] + 2, 2);
        int year = parse_digits(field[9] + 4, 2);

        if (year >= 0)
        {
            set_date(n, year + (year >= 80 ? 1900 : 2000), month, day);
        }
    }

    n->rmc.tod_ms = tod_ms;
    n->rmc.valid = 0;

    /* mode (NMEA 2.3): estimated, manual, simulator and not valid are no fix */
    if (field[2][0] == 'A' && !(strlen(field[12]) == 1
                                && strchr("EMSN", field[12][0]) != NULL))
    {
        set_latlon(n, &field[3], pos);
    }

    if (pos->fix != RIG_POSITION_FIX_NONE)
    {
        if (parse_number(field[7], &value) && value >= 0 && value < 1000)
        {
            n->rmc.speed = value * NMEA_KNOT_MPS;
            n->rmc.valid |= RIG_POSITION_VALID_SPEED;
        }

        if (parse_number(field[8], &value) && value >= 0 && value <= 360)
        {
            n->rmc.course = value;
            n->rmc.valid |= RIG_POSITION_VALID_COURSE;
        }

        add_rmc_fields(n, pos);

        if (same_moment(tod_ms, n->gga.tod_ms))
        {
            add_gga_fields(n, pos);
        }
    }

    set_fix_time(n, tod_ms, pos);
}


/* $--GGA,time,lat,N/S,lon,E/W,quality,satellites,hdop,altitude,M,... */
static void parse_gga(struct gps_nmea *n, char *const *field,
                     struct rig_position *pos)
{
    int tod_ms = parse_time(field[1]);
    double value;

    advance_clock(n, tod_ms);

    n->gga.tod_ms = tod_ms;
    n->gga.valid = 0;

    /* quality 1 to 5; 6 to 8 are dead reckoning, manual and simulator */
    if (strlen(field[6]) == 1 && field[6][0] >= '1' && field[6][0] <= '5')
    {
        set_latlon(n, &field[2], pos);
    }

    if (pos->fix != RIG_POSITION_FIX_NONE)
    {
        if (parse_number(field[7], &value) && value >= 0 && value < 1000)
        {
            n->gga.satellites = (int32_t) value;
            n->gga.valid |= RIG_POSITION_VALID_SATELLITES;
        }

        if (parse_number(field[8], &value) && value >= 0 && value < 1000)
        {
            n->gga.hdop = (float) value;
            n->gga.valid |= RIG_POSITION_VALID_HDOP;
        }

        if (parse_number(field[9], &value) && value >= -1000 && value <= 100000)
        {
            n->gga.altitude = value;
            n->gga.valid |= RIG_POSITION_VALID_ALTITUDE;
        }

        add_gga_fields(n, pos);

        if (same_moment(tod_ms, n->rmc.tod_ms))
        {
            add_rmc_fields(n, pos);
        }
    }

    set_fix_time(n, tod_ms, pos);
}


/* $--ZDA,time,day,month,year,... */
static void parse_zda(struct gps_nmea *n, char *const *field)
{
    int tod_ms = parse_time(field[1]);

    advance_clock(n, tod_ms);

    if (tod_ms >= 0 && strlen(field[2]) == 2 && strlen(field[3]) == 2
            && strlen(field[4]) == 4)
    {
        set_date(n, parse_digits(field[4], 4), parse_digits(field[3], 2),
                 parse_digits(field[2], 2));
    }
}


/* Copies the text between '$' and '*' to body (NMEA_MAX_LINE bytes) if the
 * line is whole and its checksum is right. */
static int check_line(const char *line, char *body)
{
    const char *star, *p;
    unsigned char sum = 0;
    size_t length = strlen(line);
    int high, low;

    while (length > 0 && (line[length - 1] == '\r' || line[length - 1] == '\n'))
    {
        length--;
    }

    if (line[0] != '$' || length > NMEA_MAX_LINE)
    {
        return -RIG_EPROTO;
    }

    star = strchr(line, '*');

    if (star == NULL || (high = hex_value(star[1])) < 0
            || (low = hex_value(star[2])) < 0 || star + 3 != line + length)
    {
        return -RIG_EPROTO;
    }

    for (p = line + 1; p < star; p++)
    {
        sum ^= (unsigned char) * p;
    }

    if (sum != high * 16 + low)
    {
        return -RIG_EPROTO;
    }

    memcpy(body, line + 1, star - line - 1);
    body[star - line - 1] = '\0';
    return RIG_OK;
}


void gps_nmea_init(struct gps_nmea *n)
{
    memset(n, 0, sizeof(*n));
    n->last_tod_ms = -1;
    n->rmc.tod_ms = -1;
    n->gga.tod_ms = -1;
}


int gps_nmea_feed_line(struct gps_nmea *n, const char *line,
                       struct rig_position *out)
{
    char body[NMEA_MAX_LINE];
    char *field[NMEA_MAX_FIELDS];
    char empty[] = "";
    struct rig_position pos;
    const char *type;
    char *p;
    int i, count = 0;

    if (check_line(line, body) != RIG_OK)
    {
        return -RIG_EPROTO;
    }

    /* split at the commas; fields that are not there read as empty */
    for (p = body; p != NULL && count < NMEA_MAX_FIELDS; count++)
    {
        field[count] = p;
        p = strchr(p, ',');

        if (p != NULL)
        {
            *p++ = '\0';
        }
    }

    for (i = count; i < NMEA_MAX_FIELDS; i++)
    {
        field[i] = empty;
    }

    /* two letters of talker, three of sentence type; 'P' starts a maker's own
     * sentence, such as Garmin's PGRMC */
    if (strlen(field[0]) != 5 || field[0][0] == 'P')
    {
        return 0;
    }

    type = field[0] + 2;
    memset(&pos, 0, sizeof(pos));
    pos.origin = RIG_POSITION_ORIGIN_EXTERNAL;

    if (strcmp(type, "RMC") == 0)
    {
        parse_rmc(n, field, &pos);
    }
    else if (strcmp(type, "GGA") == 0)
    {
        parse_gga(n, field, &pos);
    }
    else
    {
        if (strcmp(type, "GSA") == 0)
        {
            n->gsa_mode = parse_digits(field[2], 1);
        }
        else if (strcmp(type, "ZDA") == 0)
        {
            parse_zda(n, field);
        }

        return 0;
    }

    *out = pos;
    return 1;
}
