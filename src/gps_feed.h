/*
 *  Hamlib GPS feed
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

/* The GPS feed: a thread that reads the device or connection named by the */
/* gps_pathname option and publishes each position to the GPS service. */

#ifndef HAMLIB_GPS_FEED_H
#define HAMLIB_GPS_FEED_H

#include "gps.h"

struct gps_feed;

/* Counters for tests and debug output. A line is good when the parser took
 * it, with or without a position in it. */
struct gps_feed_stats
{
    unsigned opens, open_failures, lines_good, lines_bad;
};

/* Starts the reader thread for cfg->pathname and keeps a copy of cfg. Returns
 * NULL (and logs) if the thread cannot be started; never blocks on the device.
 *
 * The pathname is one of
 *   gpsd://[host[:port]]   a gpsd daemon, by default localhost:2947
 *   host:port              NMEA sentences over TCP
 *   anything else          a serial device that sends NMEA sentences
 * An IPv6 address goes in brackets. */
extern HAMLIB_EXPORT(struct gps_feed *) gps_feed_start(struct gps_service *svc,
        const struct gps_config *cfg);

/* Stops and joins; returns within about 2 s whatever the device does. NULL is
 * allowed. Two system calls cannot be cut short and may take longer: the
 * lookup of a host name, and on Windows the connect to a host that is off. */
extern HAMLIB_EXPORT(void) gps_feed_stop(struct gps_feed *feed);

extern HAMLIB_EXPORT(void) gps_feed_get_stats(const struct gps_feed *feed,
        struct gps_feed_stats *out);

#endif /* HAMLIB_GPS_FEED_H */
