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

/* Turns NMEA 0183 sentences into struct rig_position records. */
/* No I/O, no clock, no global state: the caller reads the lines. */

#ifndef HAMLIB_GPS_NMEA_H
#define HAMLIB_GPS_NMEA_H

#include <stdint.h>

#include "hamlib/rig.h"

/* What the last RMC, GGA, GSA and ZDA said. A time of day is in milliseconds
 * since midnight UTC, -1 when not known. */
struct gps_nmea
{
    int has_date;
    int64_t date_days;          /* days since 1970-01-01 */
    int last_tod_ms;            /* of the last sentence that had a time */
    int gsa_mode;               /* 2: 2D, 3: 3D, otherwise unknown */

    struct
    {
        int tod_ms;
        uint32_t valid;         /* SPEED, COURSE */
        double speed;
        double course;
    } rmc;

    struct
    {
        int tod_ms;
        uint32_t valid;         /* ALTITUDE, SATELLITES, HDOP */
        double altitude;
        int32_t satellites;
        float hdop;
    } gga;
};

HL_PRIVATE extern HAMLIB_EXPORT(void) gps_nmea_init(struct gps_nmea *n);

/* line: one sentence; a CR or LF left at its end is ignored. Returns 1 when
 * *out was filled with a new record, 0 when the line was used or ignored
 * without a new record, -RIG_EPROTO for a damaged line (bad checksum, no '$',
 * no '*', over 255 chars without the line end; the standard says 82, but
 * high-precision receivers send longer sentences).
 * Sets origin to RIG_POSITION_ORIGIN_EXTERNAL. No I/O, no clock. */
HL_PRIVATE extern HAMLIB_EXPORT(int)
gps_nmea_feed_line(struct gps_nmea *n, const char *line,
                   struct rig_position *out);

#endif /* HAMLIB_GPS_NMEA_H */
