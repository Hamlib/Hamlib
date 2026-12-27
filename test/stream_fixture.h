/* SPDX-License-Identifier: LGPL-2.1-or-later */
#ifndef HAMLIB_TEST_STREAM_FIXTURE_H
#define HAMLIB_TEST_STREAM_FIXTURE_H

#include "stream.h"
#include <hamlib/rig_state.h>

/* Single-threaded fixtures own the ring and stack stream. The registry
 * must release the slot before ordinary cleanup can free the handle. */
static void attach_test_stream(RIG *rig, rig_stream_t *stream)
{
    struct rig_stream_state *state;
    TEST_ASSERT(STATE(rig)->stream_state == NULL);
    TEST_ASSERT(rig_stream_state_init(&state) == 0);
    STATE(rig)->stream_state = state;
    stream->rig = rig;
    state->streams[stream->type][0] = stream;
}

static void detach_test_stream(RIG *rig, rig_stream_t *stream)
{
    struct rig_stream_state *state = STATE(rig)->stream_state;
    TEST_ASSERT(state->streams[stream->type][0] == stream);
    state->streams[stream->type][0] = NULL;
    rig_stream_state_cleanup(state);
    STATE(rig)->stream_state = NULL;
}

#endif
