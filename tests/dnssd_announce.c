/*
 * dnssd_announce.c - DNS-SD announcement of the network daemons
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

#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include "dnssd_announce.h"

#ifdef _WIN32
#  include <windows.h>
#endif

#ifdef HAVE_DNSSD_WINDNS
#  include <iphlpapi.h>
#endif

#ifdef HAVE_NETINET_IN_H
#  include <netinet/in.h>
#endif

#ifdef HAVE_IFADDRS_H
#  include <ifaddrs.h>
#endif

#ifdef HAVE_NET_IF_H
#  include <net/if.h>
#endif

/* bytes in one TXT entry, without its length byte */
#define TXT_ENTRY_MAX 255

/* room for "<maker> <model>", more than a TXT entry can hold */
#define RADIO_SIZE 512

struct dnssd_announce
{
    const struct dnssd_announce_backend *backend;
    void *handle;
};

static const struct dnssd_announce_backend *current_backend =
#if defined(HAVE_DNSSD_DNS_SD)
    &dnssd_announce_backend_dns_sd;
#elif defined(HAVE_DNSSD_AVAHI)
    &dnssd_announce_backend_avahi;
#elif defined(HAVE_DNSSD_WINDNS)
    &dnssd_announce_backend_windns;
#else
    NULL;       /* built without a DNS-SD API */
#endif

static void set_message(char *message, size_t size, const char *format, ...)
{
    va_list args;

    if (!message || size == 0)
    {
        return;
    }

    va_start(args, format);
    vsnprintf(message, size, format, args);
    va_end(args);
}

/* Length of s after cutting it to max bytes without splitting a character. */
static size_t utf8_cut(const char *s, size_t len, size_t max)
{
    if (len <= max)
    {
        return len;
    }

    while (max > 0 && ((unsigned char) s[max] & 0xc0) == 0x80)
    {
        --max;
    }

    return max;
}

/* Well-formed UTF-8: whole characters in their shortest form, no surrogates,
 * nothing above U+10FFFF. */
static int utf8_is_valid(const char *string)
{
    const unsigned char *s = (const unsigned char *) string;

    while (*s)
    {
        /* what the second byte may be; the others are 0x80 to 0xbf */
        unsigned char low = 0x80;
        unsigned char high = 0xbf;
        int more;

        if (*s < 0x80)
        {
            more = 0;
        }
        else if (*s >= 0xc2 && *s <= 0xdf)
        {
            more = 1;
        }
        else if (*s >= 0xe0 && *s <= 0xef)
        {
            more = 2;
            low = *s == 0xe0 ? 0xa0 : low;      /* overlong below */
            high = *s == 0xed ? 0x9f : high;    /* surrogates above */
        }
        else if (*s >= 0xf0 && *s <= 0xf4)
        {
            more = 3;
            low = *s == 0xf0 ? 0x90 : low;      /* overlong below */
            high = *s == 0xf4 ? 0x8f : high;    /* U+10FFFF is the last */
        }
        else
        {
            return 0;
        }

        ++s;

        /* the terminating zero is never in the range */
        while (more--)
        {
            if (*s < low || *s > high)
            {
                return 0;
            }

            low = 0x80;
            high = 0xbf;
            ++s;
        }
    }

    return 1;
}

/* "<maker> <model>", or the one of them that is not empty */
static void radio_string(char *radio, size_t size, const char *mfg_name,
                         const char *model_name)
{
    const char *mfg = mfg_name ? mfg_name : "";
    const char *model = model_name ? model_name : "";

    snprintf(radio, size, "%s%s%s", mfg, *mfg && *model ? " " : "", model);
}

int dnssd_announce_default_name(char *name, size_t size, const char *mfg_name,
                                const char *model_name, const char *host)
{
    char radio[RADIO_SIZE];
    char full[2 * RADIO_SIZE];
    size_t host_len = host ? strcspn(host, ".") : 0;
    size_t suffix_len = host_len ? host_len + 3 : 0;   /* " (host)" */
    size_t len;

    if (!name || size < DNSSD_ANNOUNCE_NAME_MAX + 1)
    {
        return -1;
    }

    radio_string(radio, sizeof(radio), mfg_name, model_name);

    if (!radio[0])
    {
        return -1;
    }

    len = strlen(radio);

    /* shorten the radio part, so that the host stays whole */
    if (len + suffix_len > DNSSD_ANNOUNCE_NAME_MAX
            && suffix_len <= DNSSD_ANNOUNCE_NAME_MAX)
    {
        len = utf8_cut(radio, len, DNSSD_ANNOUNCE_NAME_MAX - suffix_len);

        while (len > 0 && radio[len - 1] == ' ')
        {
            --len;
        }
    }

    if (host_len)
    {
        snprintf(full, sizeof(full), "%.*s%s(%.*s)", (int) len, radio,
                 len > 0 ? " " : "",
                 (int)(host_len < RADIO_SIZE ? host_len : RADIO_SIZE), host);
    }
    else
    {
        snprintf(full, sizeof(full), "%.*s", (int) len, radio);
    }

    /* cuts only when the host part alone does not fit */
    len = utf8_cut(full, strlen(full), DNSSD_ANNOUNCE_NAME_MAX);
    memcpy(name, full, len);
    name[len] = '\0';
    return 0;
}

int dnssd_announce_protocol(char *value, size_t size, const char *version)
{
    static const char digits[] = "0123456789";
    const char *minor = "0";
    size_t major_len;
    size_t minor_len = 1;
    int written;

    if (!value || !version)
    {
        return -1;
    }

    major_len = strspn(version, digits);

    if (major_len == 0)
    {
        return -1;
    }

    if (version[major_len] == '.'
            && strspn(version + major_len + 1, digits) > 0)
    {
        minor = version + major_len + 1;
        minor_len = strspn(minor, digits);
    }

    written = snprintf(value, size, "hamlib,%.*s.%.*s", (int) major_len,
                       version, (int) minor_len, minor);

    return written > 0 && (size_t) written < size ? 0 : -1;
}

int dnssd_announce_streams(char *value, size_t size, const char *const *names,
                           int count)
{
    size_t len = 0;
    int i;

    if (!value || count < 0 || (count > 0 && !names))
    {
        return -1;
    }

    if (count == 0)
    {
        return snprintf(value, size, "NONE") < (int) size ? 0 : -1;
    }

    for (i = 0; i < count; i++)
    {
        int written;
        int j = 0;

        if (!names[i])
        {
            return -1;
        }

        while (j < i && strcmp(names[j], names[i]) != 0)
        {
            ++j;
        }

        if (j < i)
        {
            continue;       /* written already */
        }

        written = snprintf(value + len, size - len, "%s%s",
                           len ? "," : "", names[i]);

        if (written < 0 || (size_t) written >= size - len)
        {
            return -1;
        }

        len += written;
    }

    return 0;
}

int dnssd_announce_txt_add(unsigned char *txt, size_t size, size_t *len,
                           const char *key, const char *value)
{
    size_t key_len;
    size_t value_len;
    size_t entry_len;

    if (!txt || !len || !key || !*key || strchr(key, '='))
    {
        return -1;
    }

    key_len = strlen(key);

    if (key_len + 1 > TXT_ENTRY_MAX)
    {
        return -1;
    }

    if (!value)
    {
        value = "";
    }

    value_len = utf8_cut(value, strlen(value), TXT_ENTRY_MAX - key_len - 1);
    entry_len = key_len + 1 + value_len;

    if (*len > size || entry_len + 1 > size - *len)
    {
        return -1;
    }

    txt[(*len)++] = (unsigned char) entry_len;
    memcpy(txt + *len, key, key_len);
    *len += key_len;
    txt[(*len)++] = '=';
    memcpy(txt + *len, value, value_len);
    *len += value_len;
    return 0;
}

int dnssd_announce_txt_next(const unsigned char *txt, size_t txt_len,
                            size_t *pos, char *key, size_t key_size,
                            char *value, size_t value_size)
{
    const unsigned char *entry;
    const unsigned char *equals;
    size_t entry_len;
    size_t key_len;
    size_t value_len;

    if (!txt || !pos || !key || !value || *pos > txt_len)
    {
        return -1;
    }

    if (*pos == txt_len)
    {
        return 0;
    }

    entry_len = txt[*pos];
    entry = txt + *pos + 1;

    if (entry_len > txt_len - *pos - 1)
    {
        return -1;
    }

    equals = memchr(entry, '=', entry_len);
    key_len = equals ? (size_t)(equals - entry) : entry_len;
    value_len = equals ? entry_len - key_len - 1 : 0;

    if (key_len >= key_size || value_len >= value_size)
    {
        return -1;
    }

    memcpy(key, entry, key_len);
    key[key_len] = '\0';

    if (value_len > 0)
    {
        memcpy(value, equals + 1, value_len);
    }

    value[value_len] = '\0';
    *pos += 1 + entry_len;
    return 1;
}

int dnssd_announce_addr_is_loopback(const struct sockaddr *addr)
{
    /* ::1, and the prefix of an IPv4-mapped address */
    static const unsigned char loopback6[16] = { [15] = 1 };
    static const unsigned char mapped[12] = { [10] = 0xff, [11] = 0xff };

    if (!addr)
    {
        return 0;
    }

    if (addr->sa_family == AF_INET)
    {
        const struct sockaddr_in *in = (const struct sockaddr_in *) addr;

        return (ntohl(in->sin_addr.s_addr) >> 24) == 127;
    }

    if (addr->sa_family == AF_INET6)
    {
        const unsigned char *bytes =
            ((const struct sockaddr_in6 *) addr)->sin6_addr.s6_addr;

        return memcmp(bytes, loopback6, sizeof(loopback6)) == 0
               || (memcmp(bytes, mapped, sizeof(mapped)) == 0
                   && bytes[12] == 127);
    }

    return 0;
}

static int addr_is_wildcard(const struct sockaddr *addr)
{
    static const unsigned char any6[16] = { 0 };

    if (addr->sa_family == AF_INET)
    {
        return ((const struct sockaddr_in *) addr)->sin_addr.s_addr == 0;
    }

    return addr->sa_family == AF_INET6
           && memcmp(((const struct sockaddr_in6 *) addr)->sin6_addr.s6_addr,
                     any6, sizeof(any6)) == 0;
}

#if defined(HAVE_GETIFADDRS) && defined(HAVE_IF_NAMETOINDEX) \
    && defined(HAVE_IFADDRS_H) && defined(HAVE_NET_IF_H)
#  define FIND_IFINDEX_GETIFADDRS
#elif defined(HAVE_DNSSD_WINDNS)
#  define FIND_IFINDEX_WINDOWS
#endif

#if defined(FIND_IFINDEX_GETIFADDRS) || defined(FIND_IFINDEX_WINDOWS)
static int same_address(const struct sockaddr *a, const struct sockaddr *b)
{
    if (a->sa_family != b->sa_family)
    {
        return 0;
    }

    if (a->sa_family == AF_INET)
    {
        return ((const struct sockaddr_in *) a)->sin_addr.s_addr
               == ((const struct sockaddr_in *) b)->sin_addr.s_addr;
    }

    return a->sa_family == AF_INET6
           && memcmp(&((const struct sockaddr_in6 *) a)->sin6_addr,
                     &((const struct sockaddr_in6 *) b)->sin6_addr,
                     sizeof(struct in6_addr)) == 0;
}
#endif

#ifdef FIND_IFINDEX_WINDOWS
/* The list of this computer's adapters, to be freed, or NULL. */
static IP_ADAPTER_ADDRESSES *adapter_list(void)
{
    const ULONG flags = GAA_FLAG_SKIP_ANYCAST | GAA_FLAG_SKIP_MULTICAST
                        | GAA_FLAG_SKIP_DNS_SERVER;
    ULONG size = 16384;
    int tries;

    /* the list can grow between two calls */
    for (tries = 0; tries < 3; tries++)
    {
        IP_ADAPTER_ADDRESSES *list = malloc(size);
        ULONG error;

        if (!list)
        {
            return NULL;
        }

        error = GetAdaptersAddresses(AF_UNSPEC, flags, NULL, list, &size);

        if (error == ERROR_SUCCESS)
        {
            return list;
        }

        free(list);

        if (error != ERROR_BUFFER_OVERFLOW)
        {
            return NULL;
        }
    }

    return NULL;
}

static unsigned int adapter_ifindex(const struct sockaddr *addr)
{
    IP_ADAPTER_ADDRESSES *list = adapter_list();
    const IP_ADAPTER_ADDRESSES *adapter;
    unsigned int index = 0;

    for (adapter = list; adapter && index == 0; adapter = adapter->Next)
    {
        const IP_ADAPTER_UNICAST_ADDRESS *own;

        for (own = adapter->FirstUnicastAddress; own; own = own->Next)
        {
            if (same_address(own->Address.lpSockaddr, addr))
            {
                index = addr->sa_family == AF_INET6 ? adapter->Ipv6IfIndex
                        : adapter->IfIndex;
                break;
            }
        }
    }

    free(list);
    return index;
}
#endif

unsigned int dnssd_announce_addr_ifindex(const struct sockaddr *addr)
{
    unsigned int index = 0;

    if (!addr || addr_is_wildcard(addr))
    {
        return 0;
    }

    if (addr->sa_family == AF_INET6
            && ((const struct sockaddr_in6 *) addr)->sin6_scope_id != 0)
    {
        return ((const struct sockaddr_in6 *) addr)->sin6_scope_id;
    }

#if defined(FIND_IFINDEX_GETIFADDRS)
    {
        struct ifaddrs *list;
        const struct ifaddrs *ifa;

        if (getifaddrs(&list) != 0)
        {
            return 0;
        }

        for (ifa = list; ifa; ifa = ifa->ifa_next)
        {
            if (ifa->ifa_addr && same_address(ifa->ifa_addr, addr))
            {
                index = if_nametoindex(ifa->ifa_name);
                break;
            }
        }

        freeifaddrs(list);
    }
#elif defined(FIND_IFINDEX_WINDOWS)
    index = adapter_ifindex(addr);
#endif

    return index;
}

#ifdef _WIN32
/* The string in UTF-8, to be freed; NULL when it cannot be converted. Windows
 * gives a program its command line and host name in the ANSI code page. */
static char *ansi_to_utf8(const char *ansi)
{
    WCHAR *wide = NULL;
    char *utf8 = NULL;
    int size = MultiByteToWideChar(CP_ACP, MB_ERR_INVALID_CHARS, ansi, -1,
                                   NULL, 0);

    if (size > 0)
    {
        wide = malloc(size * sizeof(*wide));
    }

    if (!wide || MultiByteToWideChar(CP_ACP, MB_ERR_INVALID_CHARS, ansi, -1,
                                     wide, size) == 0)
    {
        free(wide);
        return NULL;
    }

    size = WideCharToMultiByte(CP_UTF8, 0, wide, -1, NULL, 0, NULL, NULL);

    if (size > 0)
    {
        utf8 = malloc(size);
    }

    if (utf8 && WideCharToMultiByte(CP_UTF8, 0, wide, -1, utf8, size, NULL,
                                    NULL) == 0)
    {
        free(utf8);
        utf8 = NULL;
    }

    free(wide);
    return utf8;
}
#endif

/* The request's name, or the default one. */
static int service_name(const struct dnssd_announce_request *request,
                        char *name, size_t size)
{
    char hostname[256] = "";
    const char *host = request->host;

    if (request->name && request->name[0])
    {
        size_t len = utf8_cut(request->name, strlen(request->name),
                              DNSSD_ANNOUNCE_NAME_MAX);

        memcpy(name, request->name, len);
        name[len] = '\0';
        return 0;
    }

    if (!host)
    {
        /* without a host name the default name is the radio alone */
        if (gethostname(hostname, sizeof(hostname)) != 0)
        {
            hostname[0] = '\0';
        }

        hostname[sizeof(hostname) - 1] = '\0';
#ifdef _WIN32
        {
            char *utf8 = ansi_to_utf8(hostname);

            if (utf8 && strlen(utf8) < sizeof(hostname))
            {
                strcpy(hostname, utf8);
            }

            free(utf8);
        }
#endif
        host = hostname;
    }

    return dnssd_announce_default_name(name, size, request->mfg_name,
                                       request->model_name, host);
}

/* The TXT record: txtvers, protocol, model, rig, rot or amp, then streams and
 * auth where they apply. */
static int service_txt(const struct dnssd_announce_request *request,
                       struct dnssd_announce_service *service)
{
    char protocol[64];
    char model[16];
    char radio[RADIO_SIZE];
    unsigned char *txt = service->txt;
    size_t size = sizeof(service->txt);
    size_t *len = &service->txt_len;

    if (dnssd_announce_protocol(protocol, sizeof(protocol),
                                PACKAGE_VERSION) != 0)
    {
        return -1;
    }

    snprintf(model, sizeof(model), "%u", request->model);
    radio_string(radio, sizeof(radio), request->mfg_name, request->model_name);

    if (dnssd_announce_txt_add(txt, size, len, "txtvers", "1") != 0
            || dnssd_announce_txt_add(txt, size, len, "protocol", protocol) != 0
            || dnssd_announce_txt_add(txt, size, len, "model", model) != 0
            || dnssd_announce_txt_add(txt, size, len, request->device_key,
                                      radio) != 0)
    {
        return -1;
    }

    /* a cut list would name types wrongly: it has to fit whole */
    if (request->streams
            && (strlen("streams=") + strlen(request->streams) > TXT_ENTRY_MAX
                || !utf8_is_valid(request->streams)
                || dnssd_announce_txt_add(txt, size, len, "streams",
                                          request->streams) != 0))
    {
        return -1;
    }

    if (request->password
            && dnssd_announce_txt_add(txt, size, len, "auth", "password") != 0)
    {
        return -1;
    }

    return 0;
}

/* dnssd_announce_prepare with the request's name in UTF-8 */
static enum dnssd_announce_status
prepare_service(const struct dnssd_announce_request *request,
                struct dnssd_announce_service *service,
                char *message, size_t message_size)
{
    struct sockaddr_storage storage;
    const struct sockaddr *addr = (const struct sockaddr *) &storage;
    socklen_t addr_len = sizeof(storage);

    if (!request || !service || !request->type || !request->device_key
            || !request->model_name)
    {
        set_message(message, message_size,
                    "not announced, the request is incomplete");
        return DNSSD_ANNOUNCE_FAILED;
    }

    memset(service, 0, sizeof(*service));
    memset(&storage, 0, sizeof(storage));

    if (getsockname(request->sock_listen, (struct sockaddr *) &storage,
                    &addr_len) != 0
            || (addr->sa_family != AF_INET && addr->sa_family != AF_INET6))
    {
        set_message(message, message_size,
                    "not announced, the listening socket has no address");
        return DNSSD_ANNOUNCE_FAILED;
    }

    if (dnssd_announce_addr_is_loopback(addr))
    {
        set_message(message, message_size, "not announced, the daemon listens "
                    "on a loopback address only");
        return DNSSD_ANNOUNCE_LOOPBACK;
    }

    service->type = request->type;
    service->ifindex = dnssd_announce_addr_ifindex(addr);

    if (addr->sa_family == AF_INET)
    {
        service->port =
            ntohs(((const struct sockaddr_in *) addr)->sin_port);
        service->family = AF_INET;
    }
    else
    {
        service->port =
            ntohs(((const struct sockaddr_in6 *) addr)->sin6_port);
        /* the daemons clear IPV6_V6ONLY: their wildcard takes both */
        service->family = addr_is_wildcard(addr) ? AF_UNSPEC : AF_INET6;
    }

    if (service_name(request, service->name, sizeof(service->name)) != 0)
    {
        set_message(message, message_size,
                    "not announced, the model has no name");
        return DNSSD_ANNOUNCE_FAILED;
    }

    /* a given name is checked as given: the cut must not hide a bad byte */
    if (!utf8_is_valid(request->name && request->name[0]
                       ? request->name : service->name))
    {
        set_message(message, message_size,
                    "not announced, the name is not valid UTF-8");
        return DNSSD_ANNOUNCE_FAILED;
    }

#ifdef HAVE_DNSSD_WINDNS
    {
        char *dot;

        /* Windows splits the name at a dot, escaped or not, and others then
         * do not find the service */
        while ((dot = strchr(service->name, '.')) != NULL)
        {
            *dot = '_';
        }
    }
#endif

    if (service_txt(request, service) != 0)
    {
        set_message(message, message_size,
                    "not announced, the TXT record cannot be built");
        return DNSSD_ANNOUNCE_FAILED;
    }

    set_message(message, message_size, "announcing \"%s\" as %s on port %u",
                service->name, service->type, (unsigned) service->port);
    return DNSSD_ANNOUNCE_STARTED;
}

enum dnssd_announce_status
dnssd_announce_prepare(const struct dnssd_announce_request *request,
                       struct dnssd_announce_service *service,
                       char *message, size_t message_size)
{
#ifdef _WIN32
    char *name = request && request->name ? ansi_to_utf8(request->name) : NULL;

    /* a name that cannot be converted is left to the UTF-8 check */
    if (name)
    {
        struct dnssd_announce_request converted = *request;
        enum dnssd_announce_status status;

        converted.name = name;
        status = prepare_service(&converted, service, message, message_size);
        free(name);
        return status;
    }

#endif
    return prepare_service(request, service, message, message_size);
}

enum dnssd_announce_status
dnssd_announce_start(const struct dnssd_announce_request *request,
                     struct dnssd_announce **announce,
                     char *message, size_t message_size)
{
    struct dnssd_announce_service service;
    struct dnssd_announce *running;
    enum dnssd_announce_status status;
    char line[DNSSD_ANNOUNCE_MSG_MAX] = "";
    void *handle = NULL;

    *announce = NULL;

    if (!current_backend)
    {
        set_message(message, message_size, "not available, this Hamlib was "
                    "built without DNS-SD (Bonjour, Avahi, Windows) support");
        return DNSSD_ANNOUNCE_UNAVAILABLE;
    }

    status = dnssd_announce_prepare(request, &service, message, message_size);

    if (status != DNSSD_ANNOUNCE_STARTED)
    {
        return status;
    }

    /* allocate first, so that nothing has to be undone */
    running = malloc(sizeof(*running));

    if (!running)
    {
        set_message(message, message_size, "not announced, out of memory");
        return DNSSD_ANNOUNCE_FAILED;
    }

    if (current_backend->start(&service, &handle, line, sizeof(line)) != 0)
    {
        set_message(message, message_size, "%s", line);
        free(running);
        return DNSSD_ANNOUNCE_FAILED;
    }

    running->backend = current_backend;
    running->handle = handle;
    *announce = running;
    return DNSSD_ANNOUNCE_STARTED;
}

void dnssd_announce_stop(struct dnssd_announce *announce)
{
    if (!announce)
    {
        return;
    }

    announce->backend->stop(announce->handle);
    free(announce);
}

const struct dnssd_announce_backend *
dnssd_announce_set_backend(const struct dnssd_announce_backend *backend)
{
    const struct dnssd_announce_backend *previous = current_backend;

    current_backend = backend;
    return previous;
}
