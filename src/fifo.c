/*
 *  Hamlib Interface - FIFO routines
 *  Copyright (c) 2023-2025 by the Hamlib group
 *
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

#include "hamlib/config.h"

#include <stdio.h>
#include <ctype.h>

#include "hamlib/rig.h"
#include "fifo.h"

void initFIFO(FIFO_RIG *fifo)
{
    fifo->head = 0;
    fifo->tail = 0;
    pthread_mutex_init(&fifo->mutex, NULL);
}

void destroyFIFO(FIFO_RIG *fifo)
{
    if (fifo == NULL)
    {
        return;
    }

    pthread_mutex_destroy(&fifo->mutex);
}

void resetFIFO(FIFO_RIG *fifo)
{
    rig_debug(RIG_DEBUG_TRACE, "%s: fifo flushed\n", __func__);
    pthread_mutex_lock(&fifo->mutex);
    fifo->head = fifo->tail;
    pthread_mutex_unlock(&fifo->mutex);
}

// Whether c belongs in Morse text: CR, LF and characters with the high
// bit set don't work with CW and are dropped.
int hl_morse_char(char c)
{
    return !(c & 0x80) && c != 0x0d && c != 0x0a;
}

// Like hl_push(), for a caller that holds fifo->mutex.
// returns RIG_OK if added
// returns -RIG_EDOM, adding nothing, if the text does not fit
int hl_push_locked(FIFO_RIG *fifo, const char *msg)
{
    int len = strlen(msg);
    // Readers see the text only once fifo->tail is stored
    int tail = fifo->tail;

    for (int i = 0; i < len; ++i)
    {
        // FIFO is meant for CW use only
        if (!hl_morse_char(msg[i])) { continue; }

        int next = (tail + 1) % HAMLIB_FIFO_SIZE;

        if (next == fifo->head)
        {
            return -RIG_EDOM;
        }

        fifo->data[tail] = msg[i];

        if (isalnum(msg[i]))
            rig_debug(RIG_DEBUG_VERBOSE, "%s: push %c (%d,%d)\n", __func__, msg[i],
                      fifo->head, tail);
        else
            rig_debug(RIG_DEBUG_VERBOSE, "%s: push 0x%02x (%d,%d)\n", __func__, msg[i],
                      fifo->head, tail);

        tail = next;
    }

    fifo->tail = tail;
    return RIG_OK;
}

// returns RIG_OK if added
// returns -RIG_EDOM, adding nothing, if the text does not fit
int hl_push(FIFO_RIG *fifo, const char *msg)
{
    int retval;

    pthread_mutex_lock(&fifo->mutex);
    retval = hl_push_locked(fifo, msg);
    pthread_mutex_unlock(&fifo->mutex);
    return retval;
}

int hl_peek(FIFO_RIG *fifo)
{
    if (fifo == NULL) { return -1; }

    pthread_mutex_lock(&fifo->mutex);

    if (fifo->tail < 0 || fifo->head < 0
            || fifo->tail >= HAMLIB_FIFO_SIZE
            || fifo->head >= HAMLIB_FIFO_SIZE
            || fifo->tail == fifo->head)
    {
        pthread_mutex_unlock(&fifo->mutex);
        return -1;
    }

    char c = fifo->data[fifo->head];

#if 0

    if (isalnum(c))
        rig_debug(RIG_DEBUG_VERBOSE, "%s: peek %c (%d,%d)\n", __func__, c, fifo->head,
                  fifo->tail);
    else
        rig_debug(RIG_DEBUG_VERBOSE, "%s: peek 0x%02x (%d,%d)\n", __func__, c,
                  fifo->head,
                  fifo->tail);

#endif
    pthread_mutex_unlock(&fifo->mutex);
    return c;
}

int hl_pop(FIFO_RIG *fifo)
{
    pthread_mutex_lock(&fifo->mutex);

    if (fifo->tail == fifo->head)
    {
        pthread_mutex_unlock(&fifo->mutex);
        return -1;
    }

    char c = fifo->data[fifo->head];
#if 0

    if (isalnum(c))
        rig_debug(RIG_DEBUG_VERBOSE, "%s: pop %c (%d,%d)\n", __func__, c, fifo->head,
                  fifo->tail);
    else
        rig_debug(RIG_DEBUG_VERBOSE, "%s: pop 0x%02x (%d,%d)\n", __func__, c,
                  fifo->head,
                  fifo->tail);

#endif
    fifo->head = (fifo->head + 1) % HAMLIB_FIFO_SIZE;
    pthread_mutex_unlock(&fifo->mutex);
    return c;
}

#ifdef TEST
int main()
{
    FIFO_RIG fifo;
    initFIFO(&fifo);

    const char *str = "Hello, World!\n";

    // Pushing the string onto the FIFO
    hl_push(&fifo, str);

    // Popping and printing one character at a time
    int c;

    while ((c = hl_pop(&fifo)) != -1)
    {
        printf("%c", c);
    }

    return 0;
}
#endif
