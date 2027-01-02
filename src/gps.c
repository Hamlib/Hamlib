/*
 *  Hamlib GPS position service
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
 * \file src/gps.c
 * \brief The position of the GPS that belongs to a radio
 *
 * The GPS service keeps the latest position of a rig and the gps_* options,
 * and answers rig_get_position() from them.
 */

#include "hamlib/config.h"

#include <errno.h>
#include <pthread.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>

#include "hamlib/rig.h"
#include "hamlib/port.h"
#include "hamlib/rig_state.h"
#include "gps.h"
#include "gps_feed.h"
#include "gps_priv.h"
#include "misc.h"
#include "rig_internal.h"
#include "token.h"

#define GPS_DEFAULT_SERIAL_SPEED 9600
#define GPS_DEFAULT_STALE_MS     10000
#define GPS_DEFAULT_HOLDOVER_MS  5000
#define GPS_DEFAULT_WITHDRAW_MS  600000
/* How long an answer of the radio's position command serves every caller */
#define GPS_RIG_CACHE_MS         1000
/* A record with both has GPS time; without a fix it may be anything */
#define GPS_TIME_BITS \
    (RIG_POSITION_VALID_FIX_TIME | RIG_POSITION_VALID_TIME_IS_GPS)

/* Indexed by enum serial_control_state_e */
static const char *const line_state_names[] = { "Unset", "ON", "OFF", NULL };

/* Indexed by enum gps_source */
static const char *const source_names[] =
{
    "auto", "feed", "rig", "none", NULL
};


int gps_service_create(RIG *rig)
{
    struct gps_service *svc = calloc(1, sizeof(*svc));

    if (svc == NULL)
    {
        return -RIG_ENOMEM;
    }

    pthread_mutex_init(&svc->mutex, NULL);
    svc->config.serial_speed = GPS_DEFAULT_SERIAL_SPEED;
    svc->config.rts_state = RIG_SIGNAL_OFF;
    svc->config.dtr_state = RIG_SIGNAL_OFF;
    svc->config.source = GPS_SOURCE_AUTO;
    svc->config.stale_ms = GPS_DEFAULT_STALE_MS;
    svc->config.time_source = GPS_TIME_SOURCE_AUTO;
    svc->config.holdover_ms = GPS_DEFAULT_HOLDOVER_MS;
    svc->config.withdraw_ms = GPS_DEFAULT_WITHDRAW_MS;
    gps_clock_init(&svc->clock);
    rig_set_gps_service(rig, svc);

    return RIG_OK;
}


void gps_service_destroy(RIG *rig)
{
    struct gps_service *svc = rig_gps_service(rig);

    if (svc == NULL)
    {
        return;
    }

    gps_service_stop(rig);
    rig_set_gps_service(rig, NULL);
    pthread_mutex_destroy(&svc->mutex);
    free(svc);
}


/* What follows prefix in name, or NULL. */
static const char *after_prefix(const char *name, const char *prefix)
{
    size_t length = strlen(prefix);

    return strncmp(name, prefix, length) == 0 ? name + length : NULL;
}


int HAMLIB_API gps_is_cu_tty_pair(const char *a, const char *b)
{
    const char *cu = after_prefix(a, "/dev/cu.");
    const char *tty = after_prefix(cu != NULL ? b : a, "/dev/tty.");

    if (cu == NULL)
    {
        cu = after_prefix(b, "/dev/cu.");
    }

    return cu != NULL && tty != NULL && cu[0] != '\0' && strcmp(cu, tty) == 0;
}


/* 1 if both names are of the same device. Opens nothing. */
static int is_same_device(const char *a, const char *b)
{
#ifdef _WIN32
    return strcasecmp(a, b) == 0;
#else
    struct stat st_a, st_b;
    char *real_a, *real_b;
    int is_pair;

    if (strcmp(a, b) == 0)
    {
        return 1;
    }

    /* NULL for a name that does not exist: that one is taken as it is */
    real_a = realpath(a, NULL);
    real_b = realpath(b, NULL);
    is_pair = gps_is_cu_tty_pair(real_a != NULL ? real_a : a,
                                 real_b != NULL ? real_b : b);
    free(real_a);
    free(real_b);

    if (is_pair)
    {
        return 1;
    }

    /* a symbolic link or another node of the device */
    return stat(a, &st_a) == 0 && stat(b, &st_b) == 0
           && S_ISCHR(st_a.st_mode) && S_ISCHR(st_b.st_mode)
           && st_a.st_rdev == st_b.st_rdev;
#endif
}


/* 1 if a GPS at pathname would be read from a port that the radio is
 * controlled or keyed through: opening that raises RTS and DTR, which may key
 * the radio, and the feed would take the radio's answers. */
static int is_radio_port(RIG *rig, const char *pathname)
{
    const hamlib_port_t *const ports[] =
    {
        RIGPORT(rig), PTTPORT(rig), DCDPORT(rig)
    };
    struct gps_feed_address address;

    gps_feed_parse_pathname(pathname, &address);

    if (address.kind != GPS_FEED_SERIAL)
    {
        return 0;
    }

    for (size_t i = 0; i < sizeof(ports) / sizeof(ports[0]); i++)
    {
        if (ports[i]->pathname[0] != '\0'
                && is_same_device(pathname, ports[i]->pathname))
        {
            return 1;
        }
    }

    return 0;
}


int gps_service_start(RIG *rig)
{
    struct gps_service *svc = rig_gps_service(rig);
    struct gps_config config;
    struct gps_feed *feed;
    int wanted;

    pthread_mutex_lock(&svc->mutex);
    config = svc->config;
    wanted = svc->feed == NULL && config.pathname[0] != '\0'
             && (config.source == GPS_SOURCE_AUTO
                 || config.source == GPS_SOURCE_FEED);

    pthread_mutex_unlock(&svc->mutex);

    if (!wanted)
    {
        return RIG_OK;
    }

    if (is_radio_port(rig, config.pathname))
    {
        rig_debug(RIG_DEBUG_WARN, "%s: the GPS at %s is not read: the radio is "
                  "controlled or keyed through this port\n", __func__,
                  config.pathname);
        return RIG_OK;
    }

    pthread_mutex_lock(&svc->mutex);
    SNPRINTF(svc->feed_pathname, sizeof(svc->feed_pathname), "%s",
             config.pathname);
    pthread_mutex_unlock(&svc->mutex);

    feed = gps_feed_start(svc, &config);

    pthread_mutex_lock(&svc->mutex);
    svc->feed = feed;

    if (feed == NULL)
    {
        svc->feed_pathname[0] = '\0';
    }

    pthread_mutex_unlock(&svc->mutex);
    return RIG_OK;
}


void gps_service_stop(RIG *rig)
{
    struct gps_service *svc = rig_gps_service(rig);
    struct gps_feed *feed;

    pthread_mutex_lock(&svc->mutex);
    feed = svc->feed;
    svc->feed = NULL;
    svc->has_rig_answer = 0;
    pthread_mutex_unlock(&svc->mutex);

    if (feed == NULL)
    {
        return;
    }

    gps_feed_stop(feed);    /* without the lock: the feed may be publishing */

    pthread_mutex_lock(&svc->mutex);
    svc->feed_pathname[0] = '\0';
    pthread_mutex_unlock(&svc->mutex);
}


/* The whole of val as a number from min to max, or -RIG_EINVAL. */
int gps_parse_number(const char *val, long min, long max, int *number)
{
    char *end;
    long n;

    errno = 0;
    n = strtol(val, &end, 10);

    if (end == val || *end != '\0' || errno != 0 || n < min || n > max)
    {
        return -RIG_EINVAL;
    }

    *number = (int) n;
    return RIG_OK;
}


/* The index of val in a NULL-terminated list of names, or -RIG_EINVAL. */
int gps_parse_name(const char *val, const char *const names[])
{
    for (int i = 0; names[i] != NULL; i++)
    {
        if (strcmp(val, names[i]) == 0)
        {
            return i;
        }
    }

    return -RIG_EINVAL;
}


int gps_service_set_conf(RIG *rig, hamlib_token_t token, const char *val)
{
    struct gps_service *svc = rig_gps_service(rig);
    struct gps_config *config = &svc->config;
    int ret = RIG_OK;
    int index;

    pthread_mutex_lock(&svc->mutex);

    switch (token)
    {
    case TOK_GPS_PATHNAME:
        if (strlen(val) >= sizeof(config->pathname))
        {
            ret = -RIG_EINVAL;
            break;
        }

        if (strcmp(config->pathname, val) != 0)
        {
            strcpy(config->pathname, val);
            svc->has_record = 0;    /* it came from the old one */
            svc->has_rig_answer = 0;
            gps_clock_clear(&svc->clock);
        }

        break;

    case TOK_GPS_SERIAL_SPEED:
        ret = gps_parse_number(val, 300, 115200, &config->serial_speed);
        break;

    case TOK_GPS_STALE_MS:
        ret = gps_parse_number(val, 100, 3600000, &config->stale_ms);
        break;

    case TOK_GPS_RTS_STATE:
    case TOK_GPS_DTR_STATE:
        index = gps_parse_name(val, line_state_names);

        if (index < 0)
        {
            ret = index;
        }
        else if (token == TOK_GPS_RTS_STATE)
        {
            config->rts_state = (enum serial_control_state_e) index;
        }
        else
        {
            config->dtr_state = (enum serial_control_state_e) index;
        }

        break;

    case TOK_GPS_SOURCE:
        index = gps_parse_name(val, source_names);

        if (index < 0)
        {
            ret = index;
        }
        else if (config->source != index)
        {
            config->source = index;
            svc->has_record = 0;
            svc->has_rig_answer = 0;
            gps_clock_clear(&svc->clock);
        }

        break;

    default:
        ret = gps_utc_set_conf(config, token, val);
        break;
    }

    pthread_mutex_unlock(&svc->mutex);
    return ret;
}


int gps_service_get_conf(RIG *rig, hamlib_token_t token, char *val,
                         int val_len)
{
    struct gps_service *svc = rig_gps_service(rig);
    const struct gps_config *config = &svc->config;
    int ret = RIG_OK;

    pthread_mutex_lock(&svc->mutex);

    switch (token)
    {
    case TOK_GPS_PATHNAME:
        SNPRINTF(val, val_len, "%s", config->pathname);
        break;

    case TOK_GPS_SERIAL_SPEED:
        SNPRINTF(val, val_len, "%d", config->serial_speed);
        break;

    case TOK_GPS_RTS_STATE:
        SNPRINTF(val, val_len, "%s", line_state_names[config->rts_state]);
        break;

    case TOK_GPS_DTR_STATE:
        SNPRINTF(val, val_len, "%s", line_state_names[config->dtr_state]);
        break;

    case TOK_GPS_SOURCE:
        SNPRINTF(val, val_len, "%s", source_names[config->source]);
        break;

    case TOK_GPS_STALE_MS:
        SNPRINTF(val, val_len, "%d", config->stale_ms);
        break;

    default:
        ret = gps_utc_get_conf(config, token, val, val_len);
        break;
    }

    pthread_mutex_unlock(&svc->mutex);
    return ret;
}


void gps_service_publish(struct gps_service *svc,
                         const struct rig_position *pos, int64_t rx_mono_ms)
{
    int has_jumped = 0;

    pthread_mutex_lock(&svc->mutex);

    /* The pathname was changed while the feed runs: it goes on reading the old
     * one until the rig is closed */
    if (svc->feed_pathname[0] != '\0'
            && strcmp(svc->feed_pathname, svc->config.pathname) != 0)
    {
        pthread_mutex_unlock(&svc->mutex);
        return;
    }

    svc->record = *pos;
    /* The reader works these out, and the tail stays zero */
    svc->record.flags &= (uint8_t) ~RIG_POSITION_FLAG_STALE;
    svc->record.age_ms = 0;
    memset(svc->record._reserved, 0, sizeof(svc->record._reserved));
    svc->rx_mono_ms = rx_mono_ms;
    svc->has_record = 1;

    /* in the same hold of the lock: a new gps_pathname empties the clock */
    if ((pos->valid & GPS_TIME_BITS) == GPS_TIME_BITS
            && pos->fix_seconds >= 0
            && pos->fix_seconds <= GPS_CLOCK_MAX_MS / 1000
            && (svc->config.source == GPS_SOURCE_AUTO
                || svc->config.source == GPS_SOURCE_FEED))
    {
        has_jumped = gps_take_mark(svc, pos->fix_seconds * 1000
                                   + pos->fix_millis, rx_mono_ms,
                                   RIG_STREAM_TIME_SRC_GPS,
                                   GPS_MARK_UNCERTAINTY_FEED_MS);
    }

    pthread_mutex_unlock(&svc->mutex);
    gps_log_jump(has_jumped);
}


void gps_service_copy_config(struct gps_service *svc, struct gps_config *out)
{
    pthread_mutex_lock(&svc->mutex);
    *out = svc->config;
    pthread_mutex_unlock(&svc->mutex);
}


/* 1 if gps_source allows a source that is there: the configured feed, or the
 * model's own entry if it has one (has_entry). */
static int has_source(RIG *rig, int has_entry)
{
    struct gps_service *svc = rig_gps_service(rig);
    int has_feed;
    int source;

    pthread_mutex_lock(&svc->mutex);
    has_feed = svc->config.pathname[0] != '\0';
    source = svc->config.source;
    pthread_mutex_unlock(&svc->mutex);

    switch (source)
    {
    case GPS_SOURCE_AUTO:
        return has_feed || has_entry;

    case GPS_SOURCE_FEED:
        return has_feed;

    case GPS_SOURCE_RIG:
        return has_entry;

    default:
        return 0;
    }
}


int HAMLIB_API gps_service_has_source(RIG *rig)
{
    return has_source(rig, rig->caps->get_position != NULL);
}


int HAMLIB_API gps_service_has_time_source(RIG *rig)
{
    return has_source(rig, rig->caps->get_time != NULL);
}


/* Brings a position up to date that came since_ms ago: adds that to the age it
 * had then, and marks it if the sum is over stale_ms. */
static void update_age(struct rig_position *pos, int64_t since_ms, int stale_ms)
{
    /* another thread may have stored the position after "now" was read */
    int64_t age_ms = pos->age_ms + (since_ms > 0 ? since_ms : 0);

    if (age_ms > stale_ms)
    {
        pos->flags |= RIG_POSITION_FLAG_STALE;
    }

    pos->age_ms = age_ms > UINT32_MAX ? UINT32_MAX : (uint32_t) age_ms;
}


/* The latest record of the feed, with its age as of now. */
static int read_feed_position(struct gps_service *svc,
                              struct rig_position *pos)
{
    pthread_mutex_lock(&svc->mutex);

    if (svc->config.pathname[0] == '\0'
            || svc->config.source == GPS_SOURCE_NONE
            || svc->config.source == GPS_SOURCE_RIG)
    {
        pthread_mutex_unlock(&svc->mutex);
        return -RIG_ENAVAIL;
    }

    if (!svc->has_record)
    {
        pthread_mutex_unlock(&svc->mutex);
        memset(pos, 0, sizeof(*pos));
        pos->origin = RIG_POSITION_ORIGIN_EXTERNAL;
        return RIG_OK;
    }

    *pos = svc->record;
    update_age(pos, rig_monotonic_ms() - svc->rx_mono_ms, svc->config.stale_ms);
    pthread_mutex_unlock(&svc->mutex);

    return RIG_OK;
}


/* 1 if the position is to be asked from the radio: it is open, its model has
 * the command, and gps_source picks it (for "auto": no feed is configured). */
int gps_wants_rig(RIG *rig, struct gps_service *svc)
{
    int wanted;

    if (rig->caps->get_position == NULL || !STATE(rig)->comm_state)
    {
        return 0;
    }

    pthread_mutex_lock(&svc->mutex);
    wanted = gps_config_picks_rig(&svc->config);
    pthread_mutex_unlock(&svc->mutex);
    return wanted;
}


/* Gives the radio's last answer if it is fresh enough: 1, with its code in
 * *ret and, for RIG_OK, the position with its age as of now in *pos.
 * Otherwise 0. */
static int read_rig_cache(struct gps_service *svc, struct rig_position *pos,
                          int *ret)
{
    int64_t now = rig_monotonic_ms();

    pthread_mutex_lock(&svc->mutex);

    if (!svc->has_rig_answer || now - svc->rig_answered_ms >= GPS_RIG_CACHE_MS)
    {
        pthread_mutex_unlock(&svc->mutex);
        return 0;
    }

    *ret = svc->rig_ret;

    if (svc->rig_ret == RIG_OK)
    {
        *pos = svc->rig_record;
        update_age(pos, now - svc->rig_answered_ms, svc->config.stale_ms);
    }

    pthread_mutex_unlock(&svc->mutex);
    return 1;
}


/* Asks the radio and keeps the answer, an error too: a radio that does not
 * answer is not to be asked at every poll of every client. Called with the
 * rig's lock held and without the service's mutex, which the feed and the
 * options need meanwhile. */
int gps_ask_rig(RIG *rig, struct gps_service *svc,
                struct rig_position *pos)
{
    struct rig_position record;
    int ret;

    memset(&record, 0, sizeof(record));
    ret = rig->caps->get_position(rig, &record);

    if (ret == -RIG_ENIMPL)
    {
        ret = -RIG_ENAVAIL;
    }

    if (ret == RIG_OK && record.origin != RIG_POSITION_ORIGIN_EXTERNAL
            && record.origin != RIG_POSITION_ORIGIN_MANUAL)
    {
        record.origin = RIG_POSITION_ORIGIN_RIG;
    }

    pthread_mutex_lock(&svc->mutex);

    /* rig_close() may have cleared the answer already and now waits for the
     * rig's lock: this one must not live on into the next opening */
    if (!rig_is_closing(rig))
    {
        svc->has_rig_answer = 1;
        svc->rig_ret = ret;
        svc->rig_record = record;
        svc->rig_answered_ms = rig_monotonic_ms();
    }

    if (ret == RIG_OK)
    {
        *pos = record;
        update_age(pos, 0, svc->config.stale_ms);
    }

    pthread_mutex_unlock(&svc->mutex);

    return ret;
}


/* The position from the radio's own command, or from its last answer. */
static int read_rig_position(RIG *rig, struct gps_service *svc,
                             struct rig_position *pos)
{
    int ret;

    if (read_rig_cache(svc, pos, &ret))
    {
        return ret;
    }

    ret = rig_lock_until(rig, rig_monotonic_ms() + GPS_LOCK_WAIT_MS);

    if (ret != RIG_OK)
    {
        return ret;
    }

    /* while this waited for the lock, the rig may have been closed or another
     * thread may have asked */
    if (!STATE(rig)->comm_state)
    {
        ret = -RIG_ENAVAIL;
    }
    else if (!read_rig_cache(svc, pos, &ret))
    {
        ret = gps_ask_rig(rig, svc, pos);
    }

    rig_lock(rig, 0);
    return ret;
}


/**
 * \addtogroup rig
 * @{
 */

/**
 * \brief get the position from the GPS that belongs to the radio
 * \param rig   The rig handle
 * \param pos   The location where to store the position
 *
 *  Retrieves the latest position received from the GPS feed configured with
 *  the \c gps_pathname option.  The rig does not have to be open.  An open rig
 *  whose model has a position command is asked instead if \c gps_source is
 *  \c rig, or \c auto without a feed.  Its answer, an error too, serves all
 *  calls for one second.
 *
 *  There are three answers.  Without a source for a position the call returns
 *  -RIG_ENAVAIL.  A source that has no fix is not an error: the call returns
 *  RIG_OK with \c fix set to #RIG_POSITION_FIX_NONE and no coordinates.  A
 *  source with a fix gives RIG_OK and the coordinates.  A position older than
 *  the \c gps_stale_ms option keeps its coordinates and has
 *  #RIG_POSITION_FLAG_STALE set in \c flags.
 *
 *  Check \c valid before using a value: a field whose bit is not set there
 *  means nothing, whatever the call returned.
 *
 *  The call does not block when the position comes from a feed.  When the
 *  radio itself is asked, it waits at most two seconds for other calls to the
 *  rig; the exchange itself is limited only by the rig's timeout (and its
 *  retries) for each wait for data, of which the answer can need several, as
 *  through NET rigctl.
 *
 * \return RIG_OK if the operation has been successful, otherwise
 * a negative value if an error occurred (in which case, cause is
 * set appropriately).
 *
 * \retval -RIG_EINVAL   \a rig is NULL or inconsistent, or \a pos is NULL.
 * \retval -RIG_ENAVAIL  there is no source for a position.
 */
int HAMLIB_API rig_get_position(RIG *rig, struct rig_position *pos)
{
    if (!rig || !rig->caps)
    {
        rig_debug(RIG_DEBUG_ERR, "%s: rig or rig->caps is null\n", __func__);
        return -RIG_EINVAL;
    }

    ENTERFUNC;

    if (!pos)
    {
        RETURNFUNC(-RIG_EINVAL);
    }

    struct gps_service *svc = rig_gps_service(rig);

    if (gps_wants_rig(rig, svc))
    {
        RETURNFUNC(read_rig_position(rig, svc, pos));
    }

    RETURNFUNC(read_feed_position(svc, pos));
}

/*! @} */
