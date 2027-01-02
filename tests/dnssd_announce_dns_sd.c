/*
 * dnssd_announce_dns_sd.c - DNS-SD announcement through dns_sd.h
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

/*
 * The API of Bonjour (macOS, Windows), of Apple's mDNSResponder elsewhere and
 * of Avahi's compatibility library.
 */

#include "hamlib/config.h"

#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <pthread.h>

#ifdef _WIN32
#  include <winsock2.h>
#else
#  include <arpa/inet.h>
#  include <signal.h>
#  include <sys/select.h>
#  include <sys/time.h>
#endif

#include <dns_sd.h>

#include "hamlib/rig.h"
#include "dnssd_announce.h"

/* kDNSServiceErr_ServiceNotRunning, which older headers do not have */
#define ERR_SERVICE_NOT_RUNNING (-65563)

/* how long the thread can take to see that it has to stop */
#define WAIT_USEC 500000

/* what newer headers call dnssd_sock_t */
#ifdef _WIN32
typedef SOCKET responder_socket;
#else
typedef int responder_socket;
#endif

struct registration
{
    DNSServiceRef ref;       /* the thread's alone while it runs */
    pthread_t thread;
    int has_thread;
    pthread_mutex_t mutex;   /* guards stopping */
    int stopping;
};

static void DNSSD_API registered(DNSServiceRef ref, DNSServiceFlags flags,
                                 DNSServiceErrorType error, const char *name,
                                 const char *type, const char *domain,
                                 void *context)
{
    (void) ref;
    (void) flags;
    (void) context;

    if (error != kDNSServiceErr_NoError)
    {
        rig_debug(RIG_DEBUG_ERR, "dnssd_announce: not registered, error %d\n",
                  (int) error);
        return;
    }

    rig_debug(RIG_DEBUG_VERBOSE,
              "dnssd_announce: registered \"%s\" as %s in %s\n",
              name, type, domain);
}

static int is_stopping(struct registration *registration)
{
    int stopping;

    pthread_mutex_lock(&registration->mutex);
    stopping = registration->stopping;
    pthread_mutex_unlock(&registration->mutex);
    return stopping;
}

/* Hand the responder's replies to the callback. */
static void *process_replies(void *arg)
{
    struct registration *registration = arg;
    responder_socket sock = DNSServiceRefSockFD(registration->ref);

#ifndef _WIN32
    /* signals are for the daemon's own threads */
    sigset_t signals;

    sigfillset(&signals);
    pthread_sigmask(SIG_BLOCK, &signals, NULL);

    if (sock < 0 || sock >= FD_SETSIZE)
    {
        rig_debug(RIG_DEBUG_ERR,
                  "dnssd_announce: cannot wait for the responder's replies\n");
        return NULL;
    }

#endif

    while (!is_stopping(registration))
    {
        struct timeval timeout = { 0, WAIT_USEC };
        DNSServiceErrorType error;
        fd_set readable;
        int ready;

        FD_ZERO(&readable);
        FD_SET(sock, &readable);
        ready = select((int) sock + 1, &readable, NULL, NULL, &timeout);

        if (ready == 0)
        {
            continue;
        }

        if (ready < 0)
        {
            /* signals are blocked, so this is not an interruption */
            rig_debug(RIG_DEBUG_ERR,
                      "dnssd_announce: waiting for the responder failed\n");
            break;
        }

        error = DNSServiceProcessResult(registration->ref);

        if (error != kDNSServiceErr_NoError)
        {
            rig_debug(RIG_DEBUG_ERR,
                      "dnssd_announce: lost the DNS-SD responder, error %d\n",
                      (int) error);
            break;
        }
    }

    return NULL;
}

static int dns_sd_start(const struct dnssd_announce_service *service,
                        void **handle, char *message, size_t message_size)
{
    struct registration *registration = calloc(1, sizeof(*registration));
    DNSServiceErrorType error;

    if (!registration)
    {
        snprintf(message, message_size, "not announced, out of memory");
        return -1;
    }

    if (pthread_mutex_init(&registration->mutex, NULL) != 0)
    {
        snprintf(message, message_size, "not announced, cannot make a mutex");
        free(registration);
        return -1;
    }

    /* without flags the responder renames the service on a name conflict */
    error = DNSServiceRegister(&registration->ref, 0, service->ifindex,
                               service->name, service->type, NULL, NULL,
                               htons(service->port),
                               (uint16_t) service->txt_len, service->txt,
                               registered, registration);

    if (error != kDNSServiceErr_NoError)
    {
        if (error == ERR_SERVICE_NOT_RUNNING)
        {
            snprintf(message, message_size,
                     "not announced, no DNS-SD responder is running");
        }
        else
        {
            snprintf(message, message_size, "not announced, the DNS-SD "
                     "responder refused (error %d)", (int) error);
        }

        pthread_mutex_destroy(&registration->mutex);
        free(registration);
        return -1;
    }

    /* the service stays registered without the thread: only its log is lost */
    registration->has_thread = pthread_create(&registration->thread, NULL,
                               process_replies, registration) == 0;

    if (!registration->has_thread)
    {
        rig_debug(RIG_DEBUG_WARN, "dnssd_announce: no thread for the "
                  "responder's replies, they are not logged\n");
    }

    *handle = registration;
    return 0;
}

static void dns_sd_stop(void *handle)
{
    struct registration *registration = handle;

    if (registration->has_thread)
    {
        pthread_mutex_lock(&registration->mutex);
        registration->stopping = 1;
        pthread_mutex_unlock(&registration->mutex);
        pthread_join(registration->thread, NULL);
    }

    DNSServiceRefDeallocate(registration->ref);
    pthread_mutex_destroy(&registration->mutex);
    free(registration);
}

const struct dnssd_announce_backend dnssd_announce_backend_dns_sd =
{
    "dns_sd",
    dns_sd_start,
    dns_sd_stop
};
