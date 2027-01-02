/*
 * dnssd_announce_windns.c - DNS-SD announcement through Windows' own functions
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
 * DnsServiceRegister and its companions, in Windows 10 and later. They are
 * looked up at run time: linked by name, the daemons would not start at all on
 * a Windows that lacks them.
 */

#include "hamlib/config.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <wchar.h>

#include <winsock2.h>
#include <windows.h>
#include <windns.h>

#include "hamlib/rig.h"
#include "dnssd_announce.h"

/* how long Windows may take to answer */
#define REGISTER_WAIT_MSEC 5000
#define WITHDRAW_WAIT_MSEC 2000

#define HOST_NAME_SIZE 256

/* missing in older headers */
#ifndef LOAD_LIBRARY_SEARCH_SYSTEM32
#define LOAD_LIBRARY_SEARCH_SYSTEM32 0x00000800
#endif

/* more entries than the common part writes */
#define PROPERTIES_MAX 16

/* the longest TXT entry and a terminating zero */
#define TXT_TEXT_SIZE 256

typedef PDNS_SERVICE_INSTANCE (WINAPI *construct_function)(PCWSTR, PCWSTR,
        PIP4_ADDRESS, PIP6_ADDRESS, WORD, WORD, WORD, DWORD, PCWSTR *,
        PCWSTR *);
typedef VOID (WINAPI *free_function)(PDNS_SERVICE_INSTANCE);
typedef DWORD (WINAPI *request_function)(PDNS_SERVICE_REGISTER_REQUEST,
        PDNS_SERVICE_CANCEL);
typedef DWORD (WINAPI *cancel_function)(PDNS_SERVICE_CANCEL);

/* What Windows answers to one request. The callback fills it and sets the
 * event; from then on it belongs to the thread that waited for the event. */
struct answer
{
    HANDLE event;                      /* auto-reset */
    DWORD status;
    PDNS_SERVICE_INSTANCE instance;    /* a copy to be freed, or NULL */
};

struct registration
{
    DNS_SERVICE_REGISTER_REQUEST request;
    DNS_SERVICE_CANCEL cancel;
    PDNS_SERVICE_INSTANCE instance;    /* the service as asked for */
    struct answer registered;          /* the service as Windows named it */
    struct answer withdrawal;
    int unanswered;          /* a callback can still come: never free this */
};

/* dnsapi.dll's functions; cancel_register may be missing */
static construct_function construct_instance;
static free_function free_instance;
static request_function register_service;
static request_function deregister_service;
static cancel_function cancel_register;

/* Find the functions, once. The library stays loaded: a callback may still be
 * on its way out of it when the service is stopped. */
static int load_functions(void)
{
    static int loaded;
    HMODULE library;

    if (loaded)
    {
        return 0;
    }

    library = LoadLibraryExW(L"dnsapi.dll", NULL,
                             LOAD_LIBRARY_SEARCH_SYSTEM32);

    if (!library)
    {
        return -1;
    }

    /* by way of void (*)(void), which gcc lets become any function pointer */
#define FIND(type, name) \
    ((type)(void (*)(void)) GetProcAddress(library, name))
    construct_instance = FIND(construct_function,
                              "DnsServiceConstructInstance");
    free_instance = FIND(free_function, "DnsServiceFreeInstance");
    register_service = FIND(request_function, "DnsServiceRegister");
    deregister_service = FIND(request_function, "DnsServiceDeRegister");
    cancel_register = FIND(cancel_function, "DnsServiceRegisterCancel");
#undef FIND

    if (!construct_instance || !free_instance || !register_service
            || !deregister_service)
    {
        FreeLibrary(library);
        return -1;
    }

    loaded = 1;
    return 0;
}

/* The string in UTF-16, to be freed; NULL with the reason in GetLastError. */
static WCHAR *to_wide(const char *utf8)
{
    WCHAR *wide;
    int size = MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, utf8, -1,
                                   NULL, 0);

    if (size <= 0)
    {
        return NULL;
    }

    wide = malloc(size * sizeof(*wide));

    if (!wide)
    {
        SetLastError(ERROR_NOT_ENOUGH_MEMORY);
        return NULL;
    }

    if (MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, utf8, -1, wide,
                            size) == 0)
    {
        free(wide);
        return NULL;
    }

    return wide;
}

/* Called by Windows, in a thread of its own, when a registration or a
 * withdrawal is done. */
static VOID WINAPI answered(DWORD status, PVOID context,
                            PDNS_SERVICE_INSTANCE instance)
{
    struct answer *answer = context;
    char name[HOST_NAME_SIZE] = "";

    if (instance && instance->pszInstanceName
            && WideCharToMultiByte(CP_UTF8, 0, instance->pszInstanceName, -1,
                                   name, sizeof(name), NULL, NULL) == 0)
    {
        name[0] = '\0';
    }

    rig_debug(RIG_DEBUG_VERBOSE,
              "dnssd_announce: Windows answers %lu for \"%s\"\n",
              (unsigned long) status, name);

    answer->status = status;
    answer->instance = instance;
    SetEvent(answer->event);    /* the last use of answer */
}

static void withdraw(struct registration *registration)
{
    DWORD error;

    /* Windows withdraws by name, whoever registered it. It may have renamed
     * this service because another one has the name: then the instance asked
     * for would withdraw the other one. */
    if (registration->registered.instance)
    {
        registration->request.pServiceInstance =
            registration->registered.instance;
    }

    registration->request.pQueryContext = &registration->withdrawal;
    error = deregister_service(&registration->request, NULL);

    if (error != DNS_REQUEST_PENDING)
    {
        rig_debug(RIG_DEBUG_ERR, "dnssd_announce: not withdrawn, error %lu\n",
                  (unsigned long) error);
        return;
    }

    if (WaitForSingleObject(registration->withdrawal.event,
                            WITHDRAW_WAIT_MSEC) != WAIT_OBJECT_0)
    {
        registration->unanswered = 1;
        rig_debug(RIG_DEBUG_ERR, "dnssd_announce: Windows did not say that "
                  "the service is withdrawn\n");
        return;
    }

    if (registration->withdrawal.status != ERROR_SUCCESS)
    {
        rig_debug(RIG_DEBUG_ERR, "dnssd_announce: not withdrawn, error %lu\n",
                  (unsigned long) registration->withdrawal.status);
    }
}

static void release_answer(struct answer *answer)
{
    if (answer->instance)
    {
        free_instance(answer->instance);
    }

    if (answer->event)
    {
        CloseHandle(answer->event);
    }
}

/* Only when no callback can come any more. The request's own pointer is one of
 * the instances freed here. */
static void release(struct registration *registration)
{
    if (registration->instance)
    {
        free_instance(registration->instance);
    }

    release_answer(&registration->registered);
    release_answer(&registration->withdrawal);
    free(registration);
}

/* The TXT record as arrays of keys and values, to be freed one by one in
 * every case. Returns their number, or -1 with the reason in GetLastError. */
static int read_properties(const struct dnssd_announce_service *service,
                           WCHAR *keys[PROPERTIES_MAX],
                           WCHAR *values[PROPERTIES_MAX])
{
    char key[TXT_TEXT_SIZE];
    char value[TXT_TEXT_SIZE];
    size_t pos = 0;
    int count = 0;
    int found;

    while ((found = dnssd_announce_txt_next(service->txt, service->txt_len,
                                            &pos, key, sizeof(key), value,
                                            sizeof(value))) == 1)
    {
        if (count == PROPERTIES_MAX)
        {
            found = -1;
            break;
        }

        keys[count] = to_wide(key);
        values[count] = keys[count] ? to_wide(value) : NULL;

        if (!values[count])
        {
            return -1;
        }

        ++count;
    }

    if (found != 0)
    {
        SetLastError(ERROR_INVALID_DATA);
        return -1;
    }

    return count;
}

/* The service as Windows wants it, or NULL with the reason in GetLastError. */
static PDNS_SERVICE_INSTANCE
make_instance(const struct dnssd_announce_service *service)
{
    WCHAR *keys[PROPERTIES_MAX] = { NULL };
    WCHAR *values[PROPERTIES_MAX] = { NULL };
    WCHAR host[HOST_NAME_SIZE + sizeof(".local")];
    DWORD host_size = HOST_NAME_SIZE;
    char full_name[DNSSD_ANNOUNCE_NAME_MAX + 64];
    WCHAR *name;
    PDNS_SERVICE_INSTANCE instance = NULL;
    DWORD error;
    int count;
    int i;

    if (!GetComputerNameExW(ComputerNameDnsHostname, host, &host_size))
    {
        return NULL;
    }

    wcscat(host, L".local");
    snprintf(full_name, sizeof(full_name), "%s.%s.local", service->name,
             service->type);
    name = to_wide(full_name);

    if (!name)
    {
        return NULL;
    }

    count = read_properties(service, keys, values);

    if (count >= 0)
    {
        /* the port in host byte order; no address: Windows has its own */
        instance = construct_instance(name, host, NULL, NULL, service->port,
                                      0, 0, (DWORD) count, (PCWSTR *) keys,
                                      (PCWSTR *) values);
    }

    error = GetLastError();     /* free may change it */

    for (i = 0; i < PROPERTIES_MAX; i++)
    {
        free(keys[i]);
        free(values[i]);
    }

    free(name);
    SetLastError(error);
    return instance;
}

static void refused(char *message, size_t message_size, DWORD error)
{
    snprintf(message, message_size,
             "not announced, Windows DNS-SD refused (error %lu)",
             (unsigned long) error);
}

static int windns_start(const struct dnssd_announce_service *service,
                        void **handle, char *message, size_t message_size)
{
    struct registration *registration;
    DWORD error;

    if (load_functions() != 0)
    {
        snprintf(message, message_size, "not announced, this Windows has no "
                 "DNS-SD functions (Windows 10 or later is needed)");
        return -1;
    }

    registration = calloc(1, sizeof(*registration));

    if (!registration)
    {
        snprintf(message, message_size, "not announced, out of memory");
        return -1;
    }

    registration->registered.event = CreateEventW(NULL, FALSE, FALSE, NULL);
    registration->withdrawal.event = CreateEventW(NULL, FALSE, FALSE, NULL);

    if (!registration->registered.event || !registration->withdrawal.event)
    {
        snprintf(message, message_size, "not announced, cannot make an event");
        release(registration);
        return -1;
    }

    registration->instance = make_instance(service);

    if (!registration->instance)
    {
        snprintf(message, message_size, "not announced, the service cannot be "
                 "described to Windows (error %lu)",
                 (unsigned long) GetLastError());
        release(registration);
        return -1;
    }

    registration->request.Version = DNS_QUERY_REQUEST_VERSION1;
    registration->request.InterfaceIndex = service->ifindex;
    registration->request.pServiceInstance = registration->instance;
    registration->request.pRegisterCompletionCallback = answered;
    registration->request.pQueryContext = &registration->registered;
    registration->request.unicastEnabled = FALSE;
    error = register_service(&registration->request, &registration->cancel);

    if (error != DNS_REQUEST_PENDING)
    {
        /* no callback follows a refusal */
        refused(message, message_size, error);
        release(registration);
        return -1;
    }

    if (WaitForSingleObject(registration->registered.event,
                            REGISTER_WAIT_MSEC) != WAIT_OBJECT_0)
    {
        if (cancel_register)
        {
            cancel_register(&registration->cancel);
        }

        /* registration is leaked, this once: the callback can still come and
         * write to it */
        snprintf(message, message_size, "not announced, Windows DNS-SD did "
                 "not answer in 5 seconds");
        return -1;
    }

    if (registration->registered.status != ERROR_SUCCESS)
    {
        refused(message, message_size, registration->registered.status);
        release(registration);
        return -1;
    }

    *handle = registration;
    return 0;
}

/* Windows withdraws the service itself when the process ends, so a daemon that
 * ends without this (rotctld and ampctld on Ctrl-C, any killed daemon) needs
 * nothing more. */
static void windns_stop(void *handle)
{
    struct registration *registration = handle;

    withdraw(registration);

    /* leaked otherwise: the callback can still come and write to it */
    if (!registration->unanswered)
    {
        release(registration);
    }
}

const struct dnssd_announce_backend dnssd_announce_backend_windns =
{
    "windns",
    windns_start,
    windns_stop
};
