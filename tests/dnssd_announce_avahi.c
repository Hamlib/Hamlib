/*
 * dnssd_announce_avahi.c - DNS-SD announcement through Avahi's client library
 *
 * Copyright (c) 2026 by Sardar Azari AC8L
 *
 *   This program is free software; you can redistribute it and/or modify
 *   it under the terms of the GNU General Public License as published by
 *   the Free Software Foundation; either version 2 of the License, or
 *   (at your option) any later version.
 *
 *   This program is distributed in the hope that it will be useful,
 *   but WITHOUT ANY WARRANTY; without even the implied warranty of
 *   MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
 *   GNU General Public License for more details.
 *
 *   You should have received a copy of the GNU General Public License along
 *   with this program; if not, write to the Free Software Foundation, Inc.,
 *   51 Franklin Street, Fifth Floor, Boston, MA 02110-1301 USA.
 *
 */
/* SPDX-License-Identifier: GPL-2.0-or-later */

#include "hamlib/config.h"

#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <sys/socket.h>

#include <avahi-client/client.h>
#include <avahi-client/publish.h>
#include <avahi-common/address.h>
#include <avahi-common/alternative.h>
#include <avahi-common/defs.h>
#include <avahi-common/domain.h>
#include <avahi-common/error.h>
#include <avahi-common/malloc.h>
#include <avahi-common/strlst.h>
#include <avahi-common/thread-watch.h>

#include "hamlib/rig.h"
#include "dnssd_announce.h"

/*
 * Everything here belongs to the poll thread from avahi_threaded_poll_start to
 * avahi_threaded_poll_stop: only the callbacks, which run in that thread, use
 * it then. So there is nothing to lock.
 */
struct publication
{
    AvahiThreadedPoll *poll;
    AvahiClient *client;     /* NULL until avahi_client_new has returned */
    AvahiEntryGroup *group;  /* the client's; freed with it */
    AvahiStringList *txt;
    char *name;              /* changes on a collision */
    const char *type;        /* a string constant of the daemon */
    uint16_t port;
    AvahiIfIndex interface;
    AvahiProtocol protocol;
};

/* Take the next name, "Name #2" after "Name". */
static int next_name(struct publication *publication)
{
    char *name = avahi_alternative_service_name(publication->name);

    if (!name)
    {
        rig_debug(RIG_DEBUG_ERR, "dnssd_announce: no other name for \"%s\"\n",
                  publication->name);
        return -1;
    }

    rig_debug(RIG_DEBUG_VERBOSE,
              "dnssd_announce: \"%s\" is taken, trying \"%s\"\n",
              publication->name, name);
    avahi_free(publication->name);
    publication->name = name;
    return 0;
}

/* Put the service in the empty group and commit it. */
static void add_service(struct publication *publication,
                        AvahiEntryGroup *group)
{
    int error;

    for (;;)
    {
        error = avahi_entry_group_add_service_strlst(group,
                publication->interface, publication->protocol,
                (AvahiPublishFlags) 0, publication->name, publication->type,
                NULL, NULL, publication->port, publication->txt);

        if (error != AVAHI_ERR_COLLISION)
        {
            break;
        }

        /* another service of this computer has the name */
        if (next_name(publication) != 0)
        {
            return;
        }

        avahi_entry_group_reset(group);
    }

    if (error >= 0)
    {
        error = avahi_entry_group_commit(group);
    }

    if (error < 0)
    {
        rig_debug(RIG_DEBUG_ERR, "dnssd_announce: cannot add \"%s\": %s\n",
                  publication->name, avahi_strerror(error));
    }
}

/* Can run inside avahi_entry_group_new, before publication->group is set. */
static void group_callback(AvahiEntryGroup *group, AvahiEntryGroupState state,
                           void *userdata)
{
    struct publication *publication = userdata;

    switch (state)
    {
    case AVAHI_ENTRY_GROUP_ESTABLISHED:
        rig_debug(RIG_DEBUG_VERBOSE,
                  "dnssd_announce: registered \"%s\" as %s\n",
                  publication->name, publication->type);
        break;

    case AVAHI_ENTRY_GROUP_COLLISION:

        /* another computer has the name */
        if (next_name(publication) == 0)
        {
            avahi_entry_group_reset(group);
            add_service(publication, group);
        }

        break;

    case AVAHI_ENTRY_GROUP_FAILURE:
        rig_debug(RIG_DEBUG_ERR, "dnssd_announce: not registered: %s\n",
                  avahi_strerror(avahi_client_errno(
                                     avahi_entry_group_get_client(group))));
        break;

    case AVAHI_ENTRY_GROUP_UNCOMMITED:
    case AVAHI_ENTRY_GROUP_REGISTERING:
        break;
    }
}

/* avahi-daemon is ready: publish the service, unless it is already. */
static void publish(struct publication *publication, AvahiClient *client)
{
    int empty;

    if (!publication->group)
    {
        publication->group = avahi_entry_group_new(client, group_callback,
                             publication);

        if (!publication->group)
        {
            rig_debug(RIG_DEBUG_ERR, "dnssd_announce: no entry group: %s\n",
                      avahi_strerror(avahi_client_errno(client)));
            return;
        }
    }

    empty = avahi_entry_group_is_empty(publication->group);

    if (empty < 0)
    {
        rig_debug(RIG_DEBUG_ERR, "dnssd_announce: no entry group: %s\n",
                  avahi_strerror(empty));
    }
    else if (empty)
    {
        add_service(publication, publication->group);
    }
}

static void client_callback(AvahiClient *client, AvahiClientState state,
                            void *userdata);

/* avahi-daemon went away: wait for it with a new client. */
static void replace_client(struct publication *publication)
{
    AvahiClient *old = publication->client;
    int error = 0;

    rig_debug(RIG_DEBUG_VERBOSE,
              "dnssd_announce: lost avahi-daemon, waiting for it\n");

    /* the group goes with its client; the callback can run in client_new */
    publication->client = NULL;
    publication->group = NULL;
    avahi_client_free(old);

    publication->client =
        avahi_client_new(avahi_threaded_poll_get(publication->poll),
                         AVAHI_CLIENT_NO_FAIL, client_callback, publication,
                         &error);

    if (!publication->client)
    {
        /* a group made in the callback went with the failed client */
        publication->group = NULL;
        rig_debug(RIG_DEBUG_ERR, "dnssd_announce: no longer announced: %s\n",
                  avahi_strerror(error));
    }
}

/* Can run inside avahi_client_new, before publication->client is set. */
static void client_callback(AvahiClient *client, AvahiClientState state,
                            void *userdata)
{
    struct publication *publication = userdata;

    switch (state)
    {
    case AVAHI_CLIENT_S_RUNNING:
        publish(publication, client);
        break;

    case AVAHI_CLIENT_S_COLLISION:
    case AVAHI_CLIENT_S_REGISTERING:

        /* the host name is changing: published again when it is settled */
        if (publication->group)
        {
            avahi_entry_group_reset(publication->group);
        }

        break;

    case AVAHI_CLIENT_FAILURE:

        /* a client that avahi_client_new still works on is not freed here */
        if (avahi_client_errno(client) == AVAHI_ERR_DISCONNECTED
                && client == publication->client)
        {
            replace_client(publication);
        }
        else
        {
            rig_debug(RIG_DEBUG_ERR, "dnssd_announce: Avahi: %s\n",
                      avahi_strerror(avahi_client_errno(client)));
        }

        break;

    case AVAHI_CLIENT_CONNECTING:
        rig_debug(RIG_DEBUG_VERBOSE,
                  "dnssd_announce: waiting for avahi-daemon\n");
        break;
    }
}

/* The poll thread must not run, or not run any more. */
static void free_publication(struct publication *publication)
{
    if (publication->client)
    {
        avahi_client_free(publication->client);     /* and its group */
    }

    avahi_string_list_free(publication->txt);
    avahi_free(publication->name);

    if (publication->poll)
    {
        avahi_threaded_poll_free(publication->poll);
    }

    free(publication);
}

/* Create it all; returns an Avahi error code. */
static int start_publication(struct publication *publication,
                             const struct dnssd_announce_service *service)
{
    int error = AVAHI_OK;

    /* libdbus aborts the program when it is given a string that is not UTF-8 */
    if (!avahi_is_valid_service_name(service->name))
    {
        return AVAHI_ERR_INVALID_SERVICE_NAME;
    }

    publication->type = service->type;
    publication->port = service->port;
    publication->interface = service->ifindex == 0
                             ? AVAHI_IF_UNSPEC
                             : (AvahiIfIndex) service->ifindex;
    publication->protocol = service->family == AF_INET ? AVAHI_PROTO_INET
                            : service->family == AF_INET6 ? AVAHI_PROTO_INET6
                            : AVAHI_PROTO_UNSPEC;
    publication->name = avahi_strdup(service->name);

    if (!publication->name
            || avahi_string_list_parse(service->txt, service->txt_len,
                                       &publication->txt) < 0)
    {
        return AVAHI_ERR_NO_MEMORY;
    }

    publication->poll = avahi_threaded_poll_new();

    if (!publication->poll)
    {
        return AVAHI_ERR_NO_MEMORY;
    }

    /* NO_FAIL: avahi-daemon may be started later than this daemon */
    publication->client =
        avahi_client_new(avahi_threaded_poll_get(publication->poll),
                         AVAHI_CLIENT_NO_FAIL, client_callback, publication,
                         &error);

    if (!publication->client)
    {
        return error;
    }

    return avahi_threaded_poll_start(publication->poll) < 0
           ? AVAHI_ERR_FAILURE : AVAHI_OK;
}

static int avahi_start(const struct dnssd_announce_service *service,
                       void **handle, char *message, size_t message_size)
{
    struct publication *publication = calloc(1, sizeof(*publication));
    int error = publication ? start_publication(publication, service)
                : AVAHI_ERR_NO_MEMORY;

    if (error != AVAHI_OK)
    {
        snprintf(message, message_size, "not announced, Avahi: %s",
                 avahi_strerror(error));

        if (publication)
        {
            free_publication(publication);
        }

        return -1;
    }

    *handle = publication;
    return 0;
}

static void avahi_stop(void *handle)
{
    struct publication *publication = handle;

    avahi_threaded_poll_stop(publication->poll);
    free_publication(publication);
}

const struct dnssd_announce_backend dnssd_announce_backend_avahi =
{
    "avahi",
    avahi_start,
    avahi_stop
};
