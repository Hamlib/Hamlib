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

enum gps_feed_kind
{
    GPS_FEED_SERIAL = 0,        /* NMEA from a serial device */
    GPS_FEED_TCP,               /* NMEA from a TCP address */
    GPS_FEED_GPSD               /* JSON from gpsd */
};

/* What a pathname names. host and port are empty for a serial device; an empty
 * port in the other kinds means that the text in its place is not a port. */
struct gps_feed_address
{
    enum gps_feed_kind kind;
    char host[HAMLIB_FILPATHLEN];
    char port[8];
};

/* Takes the three forms apart:
 *   gpsd://[host[:port]]   a gpsd daemon, by default localhost:2947; one slash
 *                          at the end is ignored
 *   host:port              NMEA sentences over TCP
 *   anything else          a serial device that sends NMEA sentences
 * An IPv6 address with a port goes in brackets. Does no I/O. */
HL_PRIVATE extern HAMLIB_EXPORT(void)
gps_feed_parse_pathname(const char *pathname, struct gps_feed_address *out);

/* Counters for tests and debug output. A line is good when the parser took
 * it, with or without a position in it. */
struct gps_feed_stats
{
    unsigned opens, open_failures, lines_good, lines_bad;
};

/* Starts the reader thread for cfg->pathname and keeps a copy of cfg. Returns
 * NULL (and logs) if the thread cannot be started; never blocks on the device.
 * On Windows a serial device is refused this way: the list of open ports in
 * lib/termios.c is not safe to use from a second thread. */
HL_PRIVATE extern HAMLIB_EXPORT(struct gps_feed *)
gps_feed_start(struct gps_service *svc, const struct gps_config *cfg);

/* Stops and joins; returns within about 2 s whatever the device does. NULL is
 * allowed. Two system calls cannot be cut short and may take longer: the
 * lookup of a host name, and on Windows the connect to a host that is off. */
HL_PRIVATE extern HAMLIB_EXPORT(void) gps_feed_stop(struct gps_feed *feed);

HL_PRIVATE extern HAMLIB_EXPORT(void)
gps_feed_get_stats(const struct gps_feed *feed, struct gps_feed_stats *out);

/* For tests: how long a network feed may send nothing before it is opened
 * again. By default 5 s for NMEA and 60 s for gpsd, which has nothing to say
 * while no receiver is attached to it. */
HL_PRIVATE extern HAMLIB_EXPORT(void)
gps_feed_set_silence_ms(struct gps_feed *feed, int ms);

#endif /* HAMLIB_GPS_FEED_H */
