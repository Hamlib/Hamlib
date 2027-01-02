/*
 *  Hamlib GPS position, the words of its text form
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

/* The words for fix and origin in the text form of a position, as the */
/* get_position command writes them and NET rigctl reads them. */

#ifndef HAMLIB_GPS_TEXT_H
#define HAMLIB_GPS_TEXT_H

#include <string.h>

#include "hamlib/rig.h"

/* In the order of enum rig_position_fix */
static const char *const gps_fix_words[] = { "NONE", "2D", "3D", "UNKNOWN" };

/* In the order of enum rig_position_origin */
static const char *const gps_origin_words[] =
{
    "UNKNOWN", "RIG", "EXTERNAL", "MANUAL"
};


static inline const char *gps_fix_str(int fix)
{
    if (fix < 0 || fix > RIG_POSITION_FIX_UNKNOWN)
    {
        fix = RIG_POSITION_FIX_UNKNOWN;
    }

    return gps_fix_words[fix];
}


/* The enum rig_position_fix of a word, -1 for an unknown word */
static inline int gps_fix_parse(const char *s)
{
    for (int i = 0; i <= RIG_POSITION_FIX_UNKNOWN; i++)
    {
        if (strcmp(s, gps_fix_words[i]) == 0)
        {
            return i;
        }
    }

    return -1;
}


static inline const char *gps_origin_str(int origin)
{
    if (origin < 0 || origin > RIG_POSITION_ORIGIN_MANUAL)
    {
        origin = RIG_POSITION_ORIGIN_UNKNOWN;
    }

    return gps_origin_words[origin];
}


/* The enum rig_position_origin of a word, -1 for an unknown word */
static inline int gps_origin_parse(const char *s)
{
    for (int i = 0; i <= RIG_POSITION_ORIGIN_MANUAL; i++)
    {
        if (strcmp(s, gps_origin_words[i]) == 0)
        {
            return i;
        }
    }

    return -1;
}

#endif /* HAMLIB_GPS_TEXT_H */
