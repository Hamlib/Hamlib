/*
 *  Hamlib NET rigctl, the answers of \get_position and \get_time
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

/* Reads the text that a rigctld answers to \get_position and \get_time. No */
/* I/O: the caller reads the lines. */

#ifndef HAMLIB_NETRIGCTL_GPS_H
#define HAMLIB_NETRIGCTL_GPS_H

#include <stdint.h>

#include "hamlib/rig.h"

/* What the lines of one answer have said so far. */
struct netrigctl_position
{
    struct rig_position pos;
    int has_latitude;
    int has_longitude;
    int has_fix;                /* there was a Fix line */
    int status;                 /* -RIG_EPROTO after a line that is wrong */
};

void netrigctl_position_init(struct netrigctl_position *p);

/* Takes one "Key: value" line without its line end; line is changed. A key
 * that is not known is of a newer server and is ignored. */
void netrigctl_position_line(struct netrigctl_position *p, char *line);

/* After the last line: fills *pos and returns RIG_OK, or returns -RIG_EPROTO
 * and leaves *pos alone when a value cannot be right or the coordinates and
 * the kind of fix contradict each other. */
int netrigctl_position_finish(const struct netrigctl_position *p,
                              struct rig_position *pos);

/* The same for the time. */
struct netrigctl_time
{
    struct rig_time t;
    int has_utc;
    int status;                 /* -RIG_EPROTO after a line that is wrong */
};

void netrigctl_time_init(struct netrigctl_time *p);

/* Takes one "Key: value" line without its line end; line is changed. A key
 * that is not known is ignored. */
void netrigctl_time_line(struct netrigctl_time *p, char *line);

/* After the last line: fills *t and returns RIG_OK, or returns -RIG_EPROTO and
 * leaves *t alone when a value cannot be right or the time or its source is
 * missing. first_line_ms is from sending the command to the first line of the
 * answer, rest_ms from there to its end: the time is moved by half of the
 * first and all of the second. A time that is both locked and in holdover is
 * given as holdover. */
HL_PRIVATE extern HAMLIB_EXPORT(int)
netrigctl_time_finish(const struct netrigctl_time *p, int64_t first_line_ms,
                      int64_t rest_ms, struct rig_time *t);

#endif /* HAMLIB_NETRIGCTL_GPS_H */
