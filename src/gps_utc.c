/*
 *  GPS time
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

/**
 * \file src/gps_utc.c
 * \brief UTC from the GPS that belongs to a radio
 *
 * Answers rig_get_time() from the time marks that the GPS service collects,
 * from a model that forwards the time of a server, or from the computer's
 * clock.
 */

#include "hamlib/config.h"

#include <pthread.h>
#include <string.h>

#include "hamlib/rig.h"
#include "gps.h"
#include "gps_priv.h"
#include "misc.h"
#include "rig_internal.h"
#include "stream_time.h"
#include "token.h"

#define PS_PER_US 1000000ULL
#define US_PER_SEC 1000000LL

/* Indexed by enum gps_time_source */
static const char *const time_source_names[] = { "auto", "gps", "host", NULL };


int gps_utc_set_conf(struct gps_config *config, hamlib_token_t token,
                     const char *val)
{
    int index;

    switch (token)
    {
    case TOK_GPS_TIME_OFFSET_MS:
        return gps_parse_number(val, -5000, 5000, &config->time_offset_ms);

    case TOK_TIME_SOURCE:
        index = gps_parse_name(val, time_source_names);

        if (index < 0)
        {
            return index;
        }

        config->time_source = index;
        return RIG_OK;

    case TOK_GPS_HOLDOVER_MS:
        return gps_parse_number(val, 1000, 3600000, &config->holdover_ms);

    case TOK_GPS_WITHDRAW_MS:
        return gps_parse_number(val, 1000, 86400000, &config->withdraw_ms);

    default:
        return -RIG_EINVAL;
    }
}


int gps_utc_get_conf(const struct gps_config *config, hamlib_token_t token,
                     char *val, int val_len)
{
    switch (token)
    {
    case TOK_GPS_TIME_OFFSET_MS:
        SNPRINTF(val, val_len, "%d", config->time_offset_ms);
        return RIG_OK;

    case TOK_TIME_SOURCE:
        SNPRINTF(val, val_len, "%s", time_source_names[config->time_source]);
        return RIG_OK;

    case TOK_GPS_HOLDOVER_MS:
        SNPRINTF(val, val_len, "%d", config->holdover_ms);
        return RIG_OK;

    case TOK_GPS_WITHDRAW_MS:
        SNPRINTF(val, val_len, "%d", config->withdraw_ms);
        return RIG_OK;

    default:
        return -RIG_EINVAL;
    }
}


void gps_service_mark(struct gps_service *svc, int64_t utc_ms, int64_t mono_ms,
                      uint8_t label, uint32_t uncertainty_ms)
{
    int has_jumped;

    pthread_mutex_lock(&svc->mutex);
    has_jumped = gps_take_mark(svc, utc_ms, mono_ms, label, uncertainty_ms);
    pthread_mutex_unlock(&svc->mutex);
    gps_log_jump(has_jumped);
}


void gps_service_set_clocks(struct gps_service *svc,
                            const struct gps_clocks *clocks)
{
    static const struct gps_clocks real_clocks;

    pthread_mutex_lock(&svc->mutex);
    svc->clocks = clocks != NULL ? *clocks : real_clocks;
    pthread_mutex_unlock(&svc->mutex);
}


/* The computer's clock. Called with the mutex held. */
static void read_wall(const struct gps_service *svc, int64_t *seconds,
                      uint64_t *picoseconds)
{
    if (svc->clocks.wall != NULL)
    {
        svc->clocks.wall(seconds, picoseconds);
    }
    else
    {
        stream_time_now(seconds, picoseconds);
    }
}


/* The steady clock. Called with the mutex held. */
static int64_t read_mono(const struct gps_service *svc)
{
    return svc->clocks.mono_ms != NULL ? svc->clocks.mono_ms()
           : rig_monotonic_ms();
}


/* When the computer's clock has moved against the steady clock since that was
 * last noted, the computer slept, which stops the steady clock on some systems,
 * or its clock was set. Which of them cannot be told, so that the pairing may
 * be wrong by as much, and so may a sentence from before the sleep that is read
 * only now: the pairing is emptied until new marks prove the time, and 1 is
 * returned. Otherwise 0.
 *
 * Not seen here: a pause that stops both clocks together, as of a virtual
 * machine, and a jump before the very first mark. Sentences from before a sleep
 * that arrive slowly after it, at least 500 ms apart and in step with real time,
 * cannot be told from live ones and would prove an old time.
 *
 * Called with the mutex held. */
static int drop_after_jump(struct gps_service *svc, int64_t wall_us,
                           int64_t mono_ms)
{
    int64_t wall_ahead_ms = wall_us / 1000 - mono_ms;
    int64_t moved_ms = wall_ahead_ms - svc->wall_ahead_ms;

    if ((!svc->clock.has_mark && !svc->clock.is_unproven)
            || (moved_ms <= GPS_CLOCK_STEP_MS && moved_ms >= -GPS_CLOCK_STEP_MS))
    {
        return 0;
    }

    svc->wall_ahead_ms = wall_ahead_ms;
    gps_clock_distrust(&svc->clock, mono_ms);
    return 1;
}


/* GPS time now, as gps_clock_read(). wall_us is the computer's clock now;
 * *has_jumped is set as by gps_take_mark(). Called with the mutex held. */
static int read_clock(struct gps_service *svc, int64_t wall_us,
                      struct gps_clock_reading *out, int *has_jumped)
{
    const struct gps_clock_params params =
    {
        svc->config.time_offset_ms, svc->config.holdover_ms,
        svc->config.withdraw_ms
    };
    int64_t now = read_mono(svc);

    *has_jumped = drop_after_jump(svc, wall_us, now);
    return gps_clock_read(&svc->clock, now, &params, out);
}


static int64_t to_us(int64_t seconds, uint64_t picoseconds)
{
    return seconds * US_PER_SEC + (int64_t)(picoseconds / PS_PER_US);
}


int gps_take_mark(struct gps_service *svc, int64_t utc_ms, int64_t mono_ms,
                  uint8_t label, uint32_t uncertainty_ms)
{
    int64_t seconds, wall_us, now;
    uint64_t picoseconds;
    int has_jumped;

    read_wall(svc, &seconds, &picoseconds);
    wall_us = to_us(seconds, picoseconds);
    now = read_mono(svc);
    has_jumped = drop_after_jump(svc, wall_us, now);
    svc->wall_ahead_ms = wall_us / 1000 - now;
    gps_clock_mark(&svc->clock, utc_ms, mono_ms, label, uncertainty_ms);
    return has_jumped;
}


void gps_log_jump(int has_jumped)
{
    if (has_jumped)
    {
        rig_debug(RIG_DEBUG_VERBOSE, "%s: the computer slept or its clock was "
                  "set: no GPS time until three time marks agree\n",
                  __func__);
    }
}


int gps_service_read_clock(struct gps_service *svc,
                           struct gps_clock_reading *out, int64_t *wall_us)
{
    int64_t seconds, now_us;
    uint64_t picoseconds;
    int has_time, has_jumped;

    pthread_mutex_lock(&svc->mutex);
    read_wall(svc, &seconds, &picoseconds);
    now_us = to_us(seconds, picoseconds);
    has_time = read_clock(svc, now_us, out, &has_jumped);
    pthread_mutex_unlock(&svc->mutex);
    gps_log_jump(has_jumped);

    if (has_time && wall_us != NULL)
    {
        *wall_us = now_us;
    }

    return has_time;
}


/* Asks the model's own entry, which is one exchange with a server. */
static int ask_server(RIG *rig, struct rig_time *t)
{
    int ret = rig_lock_until(rig, rig_monotonic_ms() + GPS_LOCK_WAIT_MS);

    if (ret != RIG_OK)
    {
        return ret;
    }

    /* the rig may have been closed while this waited for the lock */
    ret = STATE(rig)->comm_state ? rig->caps->get_time(rig, t) : -RIG_ENAVAIL;
    rig_lock(rig, 0);
    return ret;
}


/**
 * \addtogroup rig
 * @{
 */

/**
 * \brief get UTC now from the GPS that belongs to the radio
 * \param rig   The rig handle
 * \param t     The location where to store the time
 *
 *  Retrieves the time of this moment, where it comes from and how good it is.
 *  GPS time comes from the feed configured with the \c gps_pathname option and
 *  runs on between its sentences with the computer's steady clock, which
 *  nobody sets.  The rig does not have to be open.
 *
 *  The \c time_source option says which time is given.  \c auto, the default,
 *  gives GPS time if there is any and otherwise the computer's clock.  \c gps
 *  gives GPS time or -RIG_ENAVAIL.  \c host gives the computer's clock, for a
 *  computer whose clock is already set from GPS.
 *
 *  Every answer carries its label: check \c source and \c flags before relying
 *  on the time.  \c source is #RIG_STREAM_TIME_SRC_GPS for GPS time and
 *  #RIG_STREAM_TIME_SRC_HOST for the computer's clock, of which Hamlib does not
 *  know whether it is right.  GPS time has #RIG_STREAM_TIME_FLAG_LOCKED set in
 *  \c flags while the GPS sends it, and #RIG_STREAM_TIME_FLAG_HOLDOVER instead
 *  when the last time mark is older than the \c gps_holdover_ms option, when a
 *  new one is ahead of the time told so far by more than half a second, or when
 *  new ones come and none has agreed with it for a second and a half.  A
 *  sentence that is only late changes nothing while one on time came within the
 *  last second and a half; with one sentence a second, one that is held up by
 *  more than half a second still shows as holdover until the next one.  After
 *  the \c gps_withdraw_ms option GPS time is no longer given.
 *
 *  \c uncertainty_ms is an estimate, not a bound.  GPS time taken from
 *  sentences is late by the time the sentence took to arrive; the
 *  \c gps_time_offset_ms option corrects it.
 *
 *  GPS time is also withdrawn when the computer's clock jumps against the
 *  steady clock: the computer slept, or its clock was set.  It comes back after
 *  three sentences in a row, each about a second after the one before, agree.
 *
 *  Check \c valid before using \c host_offset_us and \c age_ms.  Both are also
 *  given with the computer's clock as long as there is GPS time to compare.
 *
 *  The call never waits for the GPS or the radio: it answers at once from what
 *  has been received.
 *
 *  An open NET rigctl rig asks its server instead if \c gps_source is \c rig,
 *  or \c auto without a feed.  Every call is then one exchange with the
 *  server.  It waits at most two seconds for other calls to the rig; the
 *  exchange itself is limited only by the rig's timeout (and its retries) for
 *  each wait for data, of which the answer can need several.  The time is
 *  corrected for the time the exchange took, and \c uncertainty_ms grows by as
 *  much.  \c host_offset_us is that of the server's clock.  With \c auto the
 *  server's answer counts only if it is GPS time, which a server whose
 *  \c time_source is \c host does not give: use \c auto there.
 *  #RIG_STREAM_TIME_FLAG_LOCKED is passed on as the server said it, however
 *  long the exchange took.
 *
 *  rig_get_clock() reads the clock the radio shows: local time or UTC as the
 *  radio is set, on some radios to the minute only, and nothing says whether
 *  it is right.  rig_get_time() gives UTC now with where it comes from and how
 *  good it is.  Use rig_get_time() to time transmissions.
 *
 * \return RIG_OK if the operation has been successful, otherwise
 * a negative value if an error occurred (in which case, cause is
 * set appropriately).
 *
 * \retval -RIG_EINVAL   \a rig is NULL or inconsistent, or \a t is NULL.
 * \retval -RIG_ENAVAIL  \c time_source is \c gps and there is no GPS time.
 *
 * With \c time_source \c gps an error of the exchange with a server is
 * returned as it is.
 */
int HAMLIB_API rig_get_time(RIG *rig, struct rig_time *t)
{
    struct gps_service *svc;
    struct gps_clock_reading reading;
    int64_t wall_seconds;
    uint64_t wall_picoseconds;
    int64_t wall_us;
    int has_gps_time;
    int has_jumped = 0;
    int time_source;
    int wants_server;

    if (!rig || !rig->caps)
    {
        rig_debug(RIG_DEBUG_ERR, "%s: rig or rig->caps is null\n", __func__);
        return -RIG_EINVAL;
    }

    ENTERFUNC;

    if (!t)
    {
        RETURNFUNC(-RIG_EINVAL);
    }

    memset(t, 0, sizeof(*t));
    svc = rig_gps_service(rig);

    pthread_mutex_lock(&svc->mutex);
    time_source = svc->config.time_source;
    wants_server = rig->caps->get_time != NULL && STATE(rig)->comm_state
                   && time_source != GPS_TIME_SOURCE_HOST
                   && gps_config_picks_rig(&svc->config);
    pthread_mutex_unlock(&svc->mutex);

    if (wants_server)
    {
        struct rig_time answer;
        int ret;

        memset(&answer, 0, sizeof(answer));
        ret = ask_server(rig, &answer);

        if (ret == RIG_OK && answer.source == RIG_STREAM_TIME_SRC_GPS)
        {
            *t = answer;
            RETURNFUNC(RIG_OK);
        }

        if (time_source == GPS_TIME_SOURCE_GPS)
        {
            RETURNFUNC(ret == RIG_OK || ret == -RIG_ENIMPL ? -RIG_ENAVAIL
                       : ret);
        }

        /* -RIG_ENAVAIL is normal: a server without the command */
        if (ret != RIG_OK && ret != -RIG_ENAVAIL)
        {
            rig_debug(RIG_DEBUG_WARN, "%s: no time from the server (error %d), "
                      "the computer's clock is used\n", __func__, ret);
        }
    }

    /* read after the exchange, which took its time */
    pthread_mutex_lock(&svc->mutex);
    read_wall(svc, &wall_seconds, &wall_picoseconds);
    wall_us = to_us(wall_seconds, wall_picoseconds);
    has_gps_time = !wants_server
                   && read_clock(svc, wall_us, &reading, &has_jumped);
    pthread_mutex_unlock(&svc->mutex);
    gps_log_jump(has_jumped);

    if (!has_gps_time && time_source == GPS_TIME_SOURCE_GPS)
    {
        RETURNFUNC(-RIG_ENAVAIL);
    }

    if (has_gps_time)
    {
        t->age_ms = reading.age_ms;
        t->host_offset_us = reading.utc_ms * 1000 - wall_us;
        t->valid = RIG_TIME_VALID_HOST_OFFSET | RIG_TIME_VALID_AGE;
    }

    if (has_gps_time && time_source != GPS_TIME_SOURCE_HOST)
    {
        t->seconds = reading.utc_ms / 1000;
        t->picoseconds = (uint64_t)(reading.utc_ms % 1000)
                         * RIG_STREAM_PS_PER_MS;
        t->source = reading.label;
        t->accuracy = RIG_STREAM_TIME_ACC_COARSE;
        t->flags = reading.flags;
        t->uncertainty_ms = reading.uncertainty_ms;
    }
    else
    {
        t->seconds = wall_seconds;
        t->picoseconds = wall_picoseconds;
        t->source = RIG_STREAM_TIME_SRC_HOST;
        t->accuracy = RIG_STREAM_TIME_ACC_UNKNOWN;
    }

    RETURNFUNC(RIG_OK);
}

/*! @} */
