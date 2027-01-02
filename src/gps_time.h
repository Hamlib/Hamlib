/*
 *  Hamlib GPS time, UTC calendar arithmetic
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

/* UTC dates and their text form to seconds since 1970, without the C */
/* library's time functions: those differ between systems and use the locale. */

#ifndef HAMLIB_GPS_TIME_H
#define HAMLIB_GPS_TIME_H

#include <stddef.h>
#include <stdint.h>

/* Seconds since 1970 of a UTC date and time of the years 1970 to 9999. A leap
 * second (60) counts as 59. Returns 1, or 0 for a date or time that does not
 * exist and leaves *seconds as it was. */
static inline int gps_time_from_utc(int year, int month, int day, int hour,
                                    int minute, int second, int64_t *seconds)
{
    static const int days_before[] =
    {
        0, 31, 59, 90, 120, 151, 181, 212, 243, 273, 304, 334, 365
    };
    int leap = (year % 4 == 0 && year % 100 != 0) || year % 400 == 0;
    int past = year - 1;        /* the last whole year */
    int64_t days;

    if (year < 1970 || year > 9999 || month < 1 || month > 12 || day < 1
            || day > days_before[month] - days_before[month - 1]
            + (month == 2 && leap)
            || hour < 0 || hour > 23 || minute < 0 || minute > 59
            || second < 0 || second > 60)
    {
        return 0;
    }

    if (second == 60)
    {
        second = 59;
    }

    /* 719162 days from 0001-01-01 to 1970-01-01 */
    days = (int64_t) past * 365 + past / 4 - past / 100 + past / 400 - 719162
           + days_before[month - 1] + (month > 2 && leap) + day - 1;
    *seconds = days * 86400 + hour * 3600 + minute * 60 + second;
    return 1;
}


/* The number that count decimal digits at s make, or -1 if one of them is no
 * digit. Reads nothing after the first such character. */
static inline int gps_time_digits(const char *s, int count)
{
    int number = 0;

    for (int i = 0; i < count; i++)
    {
        if (s[i] < '0' || s[i] > '9')
        {
            return -1;
        }

        number = number * 10 + (s[i] - '0');
    }

    return number;
}


/* Reads exactly YYYY-MM-DDTHH:MM:SS[.fraction]Z with 1 to 9 digits of
 * fraction, cut to milliseconds. Returns 1, or 0 for anything else and leaves
 * *seconds and *millis as they were. */
static inline int gps_time_parse(const char *s, int64_t *seconds,
                                 uint32_t *millis)
{
    static const char form[] = "dddd-dd-ddTdd:dd:dd";
    uint32_t fraction = 0;
    size_t i;

    for (i = 0; form[i] != '\0'; i++)
    {
        if (form[i] == 'd' ? s[i] < '0' || s[i] > '9' : s[i] != form[i])
        {
            return 0;
        }
    }

    if (s[i] == '.')
    {
        int digits = 0;

        for (i++; s[i] >= '0' && s[i] <= '9'; i++)
        {
            if (++digits > 9)
            {
                return 0;
            }

            if (digits <= 3)
            {
                fraction = fraction * 10 + (uint32_t)(s[i] - '0');
            }
        }

        if (digits == 0)
        {
            return 0;
        }

        for (; digits < 3; digits++)
        {
            fraction *= 10;
        }
    }

    if (s[i] != 'Z' || s[i + 1] != '\0'
            || !gps_time_from_utc(gps_time_digits(s, 4),
                                  gps_time_digits(s + 5, 2),
                                  gps_time_digits(s + 8, 2),
                                  gps_time_digits(s + 11, 2),
                                  gps_time_digits(s + 14, 2),
                                  gps_time_digits(s + 17, 2), seconds))
    {
        return 0;
    }

    *millis = fraction;
    return 1;
}

#endif /* HAMLIB_GPS_TIME_H */
