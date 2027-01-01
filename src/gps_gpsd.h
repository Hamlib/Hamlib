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


/* Turns the JSON lines of a gpsd daemon into struct rig_position records. */
/* No I/O, no clock, no global state: the caller reads the lines. */

#ifndef HAMLIB_GPS_GPSD_H
#define HAMLIB_GPS_GPSD_H

#include "hamlib/rig.h"

/* Sent to gpsd to make it report. */
#define GPS_GPSD_WATCH "?WATCH={\"enable\":true,\"json\":true}\n"

/* What the SKY reports said last. */
struct gps_gpsd
{
    int satellites;
    float hdop;
    int have_sky;               /* RIG_POSITION_VALID_SATELLITES, _HDOP */
};

HL_PRIVATE extern HAMLIB_EXPORT(void) gps_gpsd_init(struct gps_gpsd *g);

/* line: one JSON object from gpsd; a CR or LF at its end is ignored. The
 * caller bounds its length. Returns 1 when *out was filled from a TPV, 0 when
 * the line was used (SKY) or ignored (VERSION, DEVICES, WATCH, ...),
 * -RIG_EPROTO when it is not a JSON object with a "class" string or is nested
 * more than 8 deep, -RIG_ENOMEM.
 * Sets origin to RIG_POSITION_ORIGIN_EXTERNAL. No I/O, no clock. */
HL_PRIVATE extern HAMLIB_EXPORT(int)
gps_gpsd_feed_line(struct gps_gpsd *g, const char *line,
                   struct rig_position *out);

#endif /* HAMLIB_GPS_GPSD_H */
