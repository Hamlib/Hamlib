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
#include <stdio.h>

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


/* Writes YYYY-MM-DDTHH:MM:SS.mmmZ (24 characters) for seconds since 1970.
 * Returns 1, or 0 and an empty text for a time outside the years 1970 to 9999,
 * more than 999 milliseconds or a size below 25. */
static inline int gps_time_format(int64_t seconds, uint32_t millis, char *text,
                                  size_t size)
{
    int days, era_day, era_year, year, month, day, second_of_day;

    if (size > 0)
    {
        text[0] = '\0';
    }

    if (seconds < 0 || seconds > INT64_C(253402300799) || millis > 999
            || size < 25)
    {
        return 0;
    }

    second_of_day = (int)(seconds % 86400);

    /* Years that begin on 1 March have their leap day at the end. 719468 days
     * from 0000-03-01 to 1970-01-01, 146097 days in 400 years. */
    days = (int)(seconds / 86400) + 719468;
    era_day = days % 146097;
    era_year = (era_day - era_day / 1460 + era_day / 36524 - era_day / 146096)
               / 365;
    day = era_day - (era_year * 365 + era_year / 4 - era_year / 100);
    month = (5 * day + 2) / 153;                /* 0 is March */
    day = day - (153 * month + 2) / 5 + 1;
    year = days / 146097 * 400 + era_year + (month >= 10);
    month = month < 10 ? month + 3 : month - 9;

    /* The remainders change nothing; they show the compiler that 24 characters
     * are enough. */
    snprintf(text, size, "%04u-%02u-%02uT%02u:%02u:%02u.%03uZ",
             (unsigned) year % 10000, (unsigned) month % 100,
             (unsigned) day % 100, (unsigned) second_of_day / 3600 % 24,
             (unsigned) second_of_day / 60 % 60, (unsigned) second_of_day % 60,
             (unsigned) millis % 1000);
    return 1;
}

#endif /* HAMLIB_GPS_TIME_H */
