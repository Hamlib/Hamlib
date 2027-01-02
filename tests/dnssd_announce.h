/*
 * dnssd_announce.h - DNS-SD announcement of the network daemons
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

#ifndef DNSSD_ANNOUNCE_H
#define DNSSD_ANNOUNCE_H

#include "hamlib/config.h"

#include <stddef.h>

#include <sys/types.h>

#ifdef HAVE_SYS_SOCKET_H
#  include <sys/socket.h>
#elif HAVE_WS2TCPIP_H
#  include <ws2tcpip.h>
#endif

#define DNSSD_ANNOUNCE_TYPE_RIGCTLD "_rigctld._tcp"
#define DNSSD_ANNOUNCE_TYPE_ROTCTLD "_rotctld._tcp"
#define DNSSD_ANNOUNCE_TYPE_AMPCTLD "_ampctld._tcp"

#define DNSSD_ANNOUNCE_NAME_MAX 63   /* bytes in a DNS-SD instance name */
#define DNSSD_ANNOUNCE_TXT_MAX 512   /* bytes of TXT record built here */
#define DNSSD_ANNOUNCE_MSG_MAX 256   /* enough for any message */

enum dnssd_announce_status
{
    DNSSD_ANNOUNCE_STARTED = 0,     /* handed to the responder */
    DNSSD_ANNOUNCE_LOOPBACK = 1,    /* not announced: loopback address only */
    DNSSD_ANNOUNCE_UNAVAILABLE = 2, /* built without a DNS-SD API */
    DNSSD_ANNOUNCE_FAILED = 3       /* the socket or the responder refused */
};

/* What a daemon asks for. */
struct dnssd_announce_request
{
    const char *type;        /* one of DNSSD_ANNOUNCE_TYPE_* */
    const char *name;        /* instance name; NULL or "" for the default */
    const char *device_key;  /* "rig", "rot" or "amp" */
    const char *mfg_name;    /* from the model's caps */
    const char *model_name;  /* from the model's caps */
    unsigned int model;      /* model number */
    const char *host;        /* NULL: use gethostname() */
    int sock_listen;         /* the bound, listening TCP socket */
    const char *streams;     /* stream types or "NONE"; NULL: not known */
    int password;            /* non-zero: the daemon asks for a password */
};

/* What is handed to a responder API. */
struct dnssd_announce_service
{
    const char *type;
    char name[DNSSD_ANNOUNCE_NAME_MAX + 1];
    unsigned short port;     /* host byte order */
    unsigned int ifindex;    /* 0: every interface */
    int family;              /* AF_INET, AF_INET6, or AF_UNSPEC for both */
    unsigned char txt[DNSSD_ANNOUNCE_TXT_MAX]; /* TXT record, wire format */
    size_t txt_len;
};

/* One responder API. start returns 0 on success and sets *handle; on failure
 * it returns non-zero and writes one line (no newline) to message. */
struct dnssd_announce_backend
{
    const char *name;
    int (*start)(const struct dnssd_announce_service *service, void **handle,
                 char *message, size_t message_size);
    void (*stop)(void *handle);
};

/* The responder API that configure found, if any. */
#ifdef HAVE_DNSSD_DNS_SD
extern const struct dnssd_announce_backend dnssd_announce_backend_dns_sd;
#endif
#ifdef HAVE_DNSSD_AVAHI
extern const struct dnssd_announce_backend dnssd_announce_backend_avahi;
#endif
#ifdef HAVE_DNSSD_WINDNS
extern const struct dnssd_announce_backend dnssd_announce_backend_windns;
#endif

struct dnssd_announce;       /* opaque: one running announcement */

/*
 * Announce a listening daemon. message, when wanted, receives one line without
 * a newline. *announce is set only when DNSSD_ANNOUNCE_STARTED is returned.
 */
enum dnssd_announce_status
dnssd_announce_start(const struct dnssd_announce_request *request,
                     struct dnssd_announce **announce,
                     char *message, size_t message_size);
void dnssd_announce_stop(struct dnssd_announce *announce);

/* The parts, exported for the unit test. */
int dnssd_announce_default_name(char *name, size_t size, const char *mfg_name,
                                const char *model_name, const char *host);
int dnssd_announce_protocol(char *value, size_t size, const char *version);
int dnssd_announce_streams(char *value, size_t size, const char *const *names,
                           int count);
int dnssd_announce_txt_add(unsigned char *txt, size_t size, size_t *len,
                           const char *key, const char *value);
/* Read the entry at *pos and advance *pos. Returns 1 for an entry, 0 at the
 * end, -1 for a malformed record or a buffer too small (*pos is kept). */
int dnssd_announce_txt_next(const unsigned char *txt, size_t txt_len,
                            size_t *pos, char *key, size_t key_size,
                            char *value, size_t value_size);
int dnssd_announce_addr_is_loopback(const struct sockaddr *addr);
unsigned int dnssd_announce_addr_ifindex(const struct sockaddr *addr);
enum dnssd_announce_status
dnssd_announce_prepare(const struct dnssd_announce_request *request,
                       struct dnssd_announce_service *service,
                       char *message, size_t message_size);

/* Replace the backend (NULL: none) and return the previous one. Not
 * thread-safe. */
const struct dnssd_announce_backend *
dnssd_announce_set_backend(const struct dnssd_announce_backend *backend);

#endif /* DNSSD_ANNOUNCE_H */
