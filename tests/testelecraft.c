/*
 * Hamlib Elecraft response tests
 * Copyright (c) 2026 by Hamlib Team
 *
 * This library is free software; you can redistribute it and/or
 * modify it under the terms of the GNU Lesser General Public
 * License as published by the Free Software Foundation; either
 * version 2.1 of the License, or (at your option) any later version.
 */

#undef rig_monotonic_ms
#undef read_string_direct
#undef elapsed_ms
#include <locale.h>
#include <math.h>
#include <pthread.h>
#include <time.h>
#include <stdio.h>
#include <string.h>
#ifdef _WIN32
#include <winsock2.h>
#include <ws2tcpip.h>
#else
#include <sys/socket.h>
#include <sys/time.h>
#include <unistd.h>
#endif

#include "hamlib/rig.h"
#include "hamlib/port.h"
#include "hamlib/rig_state.h"
#include "cache.h"
#include "iofunc.h"
#include "misc.h"
#include "../rigs/kenwood/kenwood.h"

extern struct rig_caps k4_caps;
extern struct rig_caps k3_caps;
extern struct rig_caps k3s_caps;

enum
{
    SETTER_TIMEOUT_MS = 1000,
    PEER_WATCHDOG_MS = 3000,
    SCRIPT_FRAME_MS = 25,
    CONFIRMATION_CLOCK_START_MS = 1,
    CONFIRMATION_READBACK_MS = 600
};

static int confirmation_clock_ms;
static int scripted_clock_ms;

static int bound_peer_reads(int fd);
static void finish_test_writes(int fd);

struct peer_case
{
    int fd;
    const char *const *commands;
    const char *const *responses;
    size_t count;
    int status;
    struct reply_gate *gate;
    size_t hold_at;
    bool check_eof;
};

static int close_test_socket(int fd)
{
#ifdef _WIN32
    return closesocket(fd);
#else
    return close(fd);
#endif
}

static int read_test_socket(int fd, void *buffer, size_t length)
{
#ifdef _WIN32
    return recv(fd, buffer, (int) length, 0);
#else
    return (int) read(fd, buffer, length);
#endif
}

static int write_test_socket(int fd, const void *buffer, size_t length)
{
#ifdef _WIN32
    return send(fd, buffer, (int) length, 0);
#else
    return (int) write(fd, buffer, length);
#endif
}

static int open_test_connection(int sockets[2])
{
#ifdef _WIN32
    SOCKET listener;
    SOCKET client;
    SOCKET peer;
    struct sockaddr_in address;
    int address_length = sizeof(address);

    listener = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);

    if (listener == INVALID_SOCKET) { return -1; }

    memset(&address, 0, sizeof(address));
    address.sin_family = AF_INET;
    address.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    address.sin_port = 0;

    if (bind(listener, (struct sockaddr *) &address, sizeof(address)) != 0 ||
            listen(listener, 1) != 0 ||
            getsockname(listener, (struct sockaddr *) &address,
                        &address_length) != 0)
    {
        closesocket(listener);
        return -1;
    }

    client = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);

    if (client == INVALID_SOCKET ||
            connect(client, (struct sockaddr *) &address,
                    sizeof(address)) != 0)
    {
        if (client != INVALID_SOCKET) { closesocket(client); }

        closesocket(listener);
        return -1;
    }

    peer = accept(listener, NULL, NULL);
    closesocket(listener);

    if (peer == INVALID_SOCKET)
    {
        closesocket(client);
        return -1;
    }

    sockets[0] = (int) client;
    sockets[1] = (int) peer;
    return 0;
#else
    return socketpair(AF_UNIX, SOCK_STREAM, 0, sockets);
#endif
}

static int open_k4_connection(int sockets[2])
{
    if (open_test_connection(sockets)) { return -1; }
    if (!bound_peer_reads(sockets[1])) { return 0; }

    close_test_socket(sockets[0]);
    close_test_socket(sockets[1]);
    return -1;
}

static void close_scripted_peer(const int sockets[2], pthread_t thread)
{
    scripted_clock_ms = 0;
    finish_test_writes(sockets[0]);
    pthread_join(thread, NULL);
    close_test_socket(sockets[0]);
    close_test_socket(sockets[1]);
}

static int read_command(int fd, char *buffer, size_t capacity)
{
    size_t used = 0;

    while (used + 1 < capacity)
    {
        int count = read_test_socket(fd, buffer + used, 1);

        if (!count && !used) { return 1; }
        if (count != 1) { return -1; }

        if (buffer[used++] == ';')
        {
            buffer[used] = '\0';
            return 0;
        }
    }

    return -1;
}

static int write_all(int fd, const char *buffer, size_t length)
{
    size_t written = 0;

    while (written < length)
    {
        int count = write_test_socket(fd, buffer + written, length - written);

        if (count <= 0) { return -1; }

        written += (size_t)count;
    }

    return 0;
}

static int hold_reply(struct reply_gate *gate, int stage);

static void *run_peer(void *arg)
{
    struct peer_case *test = arg;
    char command[32];
    size_t i;

    test->status = -1;

    for (i = 0; i < test->count; i++)
    {
        if (read_command(test->fd, command, sizeof(command)) != 0
                || strcmp(command, test->commands[i]) != 0)
        {
            return NULL;
        }

        if (test->gate && i == test->hold_at && hold_reply(test->gate, 1)) { return NULL; }

        if (test->responses[i] != NULL
                && write_all(test->fd, test->responses[i],
                             strlen(test->responses[i])) != 0)
        {
            return NULL;
        }
    }

    if (test->check_eof && read_test_socket(test->fd, command, 1) != 0)
    {
        return NULL;
    }

    test->status = 0;
    return NULL;
}

static int test_k3_dcd(void)
{
    static const char *commands[] = { "IC;", "IC;", "IC;", "IC;", "IC;", "IC;" };
    static const char *responses[] =
    {
        "IC\x80\x88\x84\xc0\x80;", "IC\x80\x88\x84\xc0\x90;",
        "IC\x80\x89\x84\xc0\x88;", "IC\x80\x88\x84\xc0\x80;",
        "IC\xc0\x88\x84\xc0\x80;", "IC\x80x\x84\xc0\x80;"
    };
    static const vfo_t vfos[] =
    {
        RIG_VFO_CURR, RIG_VFO_CURR, RIG_VFO_B, RIG_VFO_SUB, RIG_VFO_A, RIG_VFO_A
    };
    static const int expected[] =
    {
        RIG_DCD_ON, RIG_DCD_OFF, RIG_DCD_OFF,
        -RIG_ENAVAIL, -RIG_ENAVAIL, -RIG_EPROTO
    };
    struct peer_case peer =
    {
        .commands = commands,
        .responses = responses,
        .count = sizeof(commands) / sizeof(commands[0]),
        .status = -1
    };
    int sockets[2];
    int failed = 0;
    pthread_t thread;
    RIG *rig = rig_init(RIG_MODEL_K3);

    if (!rig)
    {
        return 1;
    }

    if (open_test_connection(sockets) != 0)
    {
        rig_cleanup(rig);
        return 1;
    }

    peer.fd = sockets[1];

    if (pthread_create(&thread, NULL, run_peer, &peer) != 0)
    {
        close_test_socket(sockets[0]);
        close_test_socket(sockets[1]);
        rig_cleanup(rig);
        return 1;
    }

    RIGPORT(rig)->fd = sockets[0];
    RIGPORT(rig)->type.rig = RIG_PORT_NETWORK;
    RIGPORT(rig)->timeout = 500;
    RIGPORT(rig)->retry = 0;

    struct kenwood_priv_data *priv = STATE(rig)->priv;
    dcd_t state = RIG_DCD_OFF;

    if (rig->caps->get_dcd(rig, RIG_VFO_CURR, &state) != -RIG_ENAVAIL)
    {
        fprintf(stderr, "K3 DCD should be unavailable on older firmware\n");
        failed = 1;
    }

    priv->has_k3_squelch_status = true;

    for (size_t i = 0; i < peer.count; i++)
    {
        state = RIG_DCD_OFF;
        int retval = rig->caps->get_dcd(rig, vfos[i], &state);

        if (retval != (expected[i] < 0 ? expected[i] : RIG_OK)
                || (expected[i] >= 0 && state != expected[i]))
        {
            fprintf(stderr, "K3 DCD case %zu: expected %d, got result %d, state %d\n",
                    i, expected[i], retval, state);
            failed = 1;
        }
    }

    RIGPORT(rig)->fd = -1;
    close_scripted_peer(sockets, thread);
    rig_cleanup(rig);

    return failed || peer.status != 0;
}

static int test_k3_agc_and_nb(void)
{
    static const char *commands[] =
    {
        "GT;", "GT;", "GT;", "GT;", "GT;", "GT;", "GT;", "GT;", "GT;",
        "NB;", "NB;", "NB;", "NB;", "NB;", "NB;", "NB;"
    };
    static const char *responses[] =
    {
        "GT000;", "GT002;", "GT004;", "GT0020;", "GT0040;", "GT0021;", "GT0041;",
        "GT0042;", "GT0050;",
        "NB0;", "NB1;", "NB00;", "NB10;", "NB20;", "NB11;", "NB100;"
    };
    static const int expected[] =
    {
        RIG_AGC_OFF, RIG_AGC_FAST, RIG_AGC_SLOW, RIG_AGC_OFF, RIG_AGC_OFF,
        RIG_AGC_FAST, RIG_AGC_SLOW, -RIG_EPROTO, -RIG_EPROTO,
        0, 1, 0, 1, -RIG_EPROTO, -RIG_EPROTO, -RIG_EPROTO
    };
    struct peer_case peer =
    {
        .commands = commands,
        .responses = responses,
        .count = sizeof(commands) / sizeof(commands[0]),
        .status = -1
    };
    int sockets[2], failed = 0;
    pthread_t thread;
    RIG *rig = rig_init(RIG_MODEL_K3);

    if (rig == NULL) { return 1; }

    if (open_test_connection(sockets) != 0)
    {
        rig_cleanup(rig);
        return 1;
    }

    peer.fd = sockets[1];

    if (pthread_create(&thread, NULL, run_peer, &peer) != 0)
    {
        close_test_socket(sockets[0]);
        close_test_socket(sockets[1]);
        rig_cleanup(rig);
        return 1;
    }

    RIGPORT(rig)->fd = sockets[0];
    RIGPORT(rig)->type.rig = RIG_PORT_NETWORK;
    RIGPORT(rig)->timeout = 500;
    RIGPORT(rig)->retry = 0;

    for (size_t i = 0; i < peer.count; i++)
    {
        int retval, actual;

        if (strcmp(commands[i], "GT;") == 0)
        {
            value_t level = { .i = -1 };
            retval = rig->caps->get_level(rig, RIG_VFO_A, RIG_LEVEL_AGC, &level);
            actual = level.i;
        }
        else
        {
            actual = -1;
            retval = rig->caps->get_func(rig, RIG_VFO_A, RIG_FUNC_NB, &actual);
        }

        if (retval != (expected[i] < 0 ? expected[i] : RIG_OK)
                || actual != (expected[i] < 0 ? -1 : expected[i]))
        {
            fprintf(stderr, "K3 %s reply %s: expected %d, got result %d, value %d\n",
                    commands[i], responses[i], expected[i], retval, actual);
            failed = 1;
        }
    }

    RIGPORT(rig)->fd = -1;
    close_test_socket(sockets[0]);
    pthread_join(thread, NULL);
    close_test_socket(sockets[1]);
    rig_cleanup(rig);

    return failed || peer.status != 0;
}

/* The K3S answers AP; only in CW with DUAL PB = APF; otherwise it may not
 * answer at all.  Each read is AP;ID; once, even with port retries set. */
static int test_k3s_apf(void)
{
    static const char *commands[] =
    {
        "AP;", "ID;", "AP;", "ID;", "AP;", "ID;", "AP;", "ID;"
    };
    static const char *responses[] =
    {
        "AP1;", "ID017;", NULL, "ID017;", "?;", "ID017;", "AP0;", "ID017;"
    };
    static const int expected[] = { 1, -RIG_ENAVAIL, -RIG_ERJCTED, 0 };
    struct peer_case peer =
    {
        .commands = commands,
        .responses = responses,
        .count = sizeof(commands) / sizeof(commands[0]),
        .status = -1
    };
    int sockets[2], failed = 0;
    pthread_t thread;
    RIG *rig = rig_init(RIG_MODEL_K3S);

    if (rig == NULL) { return 1; }

    if (open_test_connection(sockets) != 0)
    {
        rig_cleanup(rig);
        return 1;
    }

    peer.fd = sockets[1];

    if (pthread_create(&thread, NULL, run_peer, &peer) != 0)
    {
        close_test_socket(sockets[0]);
        close_test_socket(sockets[1]);
        rig_cleanup(rig);
        return 1;
    }

    RIGPORT(rig)->fd = sockets[0];
    RIGPORT(rig)->type.rig = RIG_PORT_NETWORK;
    RIGPORT(rig)->timeout = 200;
    RIGPORT(rig)->retry = 5;

    for (size_t i = 0; i < sizeof(expected) / sizeof(expected[0]); i++)
    {
        int actual = -1;
        int retval = rig->caps->get_func(rig, RIG_VFO_A, RIG_FUNC_APF, &actual);
        const char *reply = responses[2 * i];

        if (retval != (expected[i] < 0 ? expected[i] : RIG_OK)
                || (expected[i] >= 0 && actual != expected[i]))
        {
            fprintf(stderr, "K3S APF reply %s: expected %d, got result %d, value %d\n",
                    reply ? reply : "(none)", expected[i], retval, actual);
            failed = 1;
        }
    }

    if (RIGPORT(rig)->retry != 5)
    {
        fprintf(stderr, "K3S APF: port retry not restored (%d)\n", RIGPORT(rig)->retry);
        failed = 1;
    }

    RIGPORT(rig)->fd = -1;
    close_test_socket(sockets[0]);
    pthread_join(thread, NULL);
    close_test_socket(sockets[1]);
    rig_cleanup(rig);

    return failed || peer.status != 0;
}

/* SW (SWR) came with K3 firmware 5.66; a K3 on 5.62 must not be asked. */
static int test_k3_swr_firmware(void)
{
    static const char *commands[] = { "SW;" };
    static const char *responses[] = { "SW015;" };
    struct peer_case peer =
    {
        .commands = commands,
        .responses = responses,
        .count = 1,
        .status = -1
    };
    int sockets[2], failed = 0;
    pthread_t thread;
    value_t val = { .f = -1 };
    RIG *rig = rig_init(RIG_MODEL_K3);

    if (rig == NULL) { return 1; }

    if (open_test_connection(sockets) != 0)
    {
        rig_cleanup(rig);
        return 1;
    }

    peer.fd = sockets[1];

    if (pthread_create(&thread, NULL, run_peer, &peer) != 0)
    {
        close_test_socket(sockets[0]);
        close_test_socket(sockets[1]);
        rig_cleanup(rig);
        return 1;
    }

    RIGPORT(rig)->fd = sockets[0];
    RIGPORT(rig)->type.rig = RIG_PORT_NETWORK;
    RIGPORT(rig)->timeout = 200;
    RIGPORT(rig)->retry = 5;

    struct kenwood_priv_data *priv = STATE(rig)->priv;
    int retval;

    priv->fw_rev_uint = 562;
    retval = rig->caps->get_level(rig, RIG_VFO_A, RIG_LEVEL_SWR, &val);

    if (retval != -RIG_ENAVAIL)
    {
        fprintf(stderr, "K3 5.62 SWR: expected %d, got %d\n", -RIG_ENAVAIL, retval);
        failed = 1;
    }

    priv->fw_rev_uint = 566;
    retval = rig->caps->get_level(rig, RIG_VFO_A, RIG_LEVEL_SWR, &val);

    if (retval != RIG_OK || val.f < 1.49f || val.f > 1.51f)
    {
        fprintf(stderr, "K3 5.66 SWR: got %d, %.2f\n", retval, val.f);
        failed = 1;
    }

    RIGPORT(rig)->fd = -1;
    close_test_socket(sockets[0]);
    pthread_join(thread, NULL);
    close_test_socket(sockets[1]);
    rig_cleanup(rig);

    return failed || peer.status != 0;
}

static int run_cat_case(const char *name, const char *const *commands,
                        const char *const *replies, size_t count,
                        int (*exercise)(RIG *))
{
    struct peer_case peer =
    {
        .commands = commands, .responses = replies, .count = count, .status = -1
    };
    int sockets[2];
    pthread_t thread;
    RIG *rig = rig_init(RIG_MODEL_K4);

    if (!rig) { return 1; }
    if (open_k4_connection(sockets) != 0)
    {
        rig_cleanup(rig);
        return 1;
    }

    peer.fd = sockets[1];
    if (pthread_create(&thread, NULL, run_peer, &peer) != 0)
    {
        close_test_socket(sockets[0]);
        close_test_socket(sockets[1]);
        rig_cleanup(rig);
        return 1;
    }

    RIGPORT(rig)->fd = sockets[0];
    RIGPORT(rig)->type.rig = RIG_PORT_NETWORK;
    RIGPORT(rig)->timeout = 1000;
    RIGPORT(rig)->retry = 0;
    STATE(rig)->comm_state = 1;
    scripted_clock_ms = CONFIRMATION_CLOCK_START_MS;
    int failed = exercise(rig);
    scripted_clock_ms = 0;
    STATE(rig)->comm_state = 0;
    RIGPORT(rig)->fd = -1;
    close_test_socket(sockets[0]);
    pthread_join(thread, NULL);
    close_test_socket(sockets[1]);
    rig_cleanup(rig);

    if (failed || peer.status)
    {
        fprintf(stderr, "%s: API failure=%d, peer status=%d\n", name,
                failed, peer.status);
        return 1;
    }

    return 0;
}

static int check_invalid_ptt(RIG *rig)
{
    ptt_t ptt = RIG_PTT_ON;
    int get = rig_get_ptt(rig, RIG_VFO_CURR, &ptt);
    int set = rig_set_ptt(rig, RIG_VFO_CURR, RIG_PTT_OFF);

    return get != -RIG_EPROTO || ptt != RIG_PTT_ON || set != -RIG_EPROTO;
}

static int check_ptt_deadline(RIG *rig)
{
    /* The closing ID marker completes exactly at the deadline. */
    RIGPORT(rig)->timeout = 3 * SCRIPT_FRAME_MS;
    return rig_set_ptt(rig, RIG_VFO_CURR, RIG_PTT_ON) != RIG_OK;
}

static int check_ptt_timeout(RIG *rig)
{
    ptt_t ptt = RIG_PTT_ON;

    /* Each fenced query advances the test clock by three frames. */
    RIGPORT(rig)->timeout = 5 * 3 * SCRIPT_FRAME_MS + 100;
    if (rig_set_ptt(rig, RIG_VFO_CURR, RIG_PTT_ON) != -RIG_ETIMEOUT
            || rig_get_ptt(rig, RIG_VFO_CURR, &ptt) != RIG_OK
            || ptt != RIG_PTT_OFF)
    {
        return 1;
    }

    /* Keying took effect late. A failed release must discard cached OFF. */
    if (rig_set_ptt(rig, RIG_VFO_CURR, RIG_PTT_OFF) != -RIG_ETIMEOUT
            || rig_get_ptt(rig, RIG_VFO_CURR, &ptt) != RIG_OK
            || ptt != RIG_PTT_ON)
    {
        return 1;
    }

    return rig_set_ptt(rig, RIG_VFO_CURR, RIG_PTT_OFF) != RIG_OK
           || rig_get_ptt(rig, RIG_VFO_CURR, &ptt) != RIG_OK
           || ptt != RIG_PTT_OFF;
}

static int check_ptt_routing(RIG *rig)
{
    freq_t freq;
    vfo_t active;

    if (rig_set_cache_timeout_ms(rig, HAMLIB_CACHE_ALL, 60000) != RIG_OK) { return 1; }

    rig_observe_current_vfo(rig, RIG_VFO_A);
    rig_set_tx_vfo_state(rig, RIG_VFO_B);
    rig_set_cache_freq(rig, RIG_VFO_B, 14074500);
    if (rig_set_ptt(rig, RIG_VFO_CURR, RIG_PTT_ON) != RIG_OK) { return 1; }

    STATE(rig)->morse_busy = true;
    int rc = rig_get_freq(rig, RIG_VFO_CURR, &freq);
    STATE(rig)->morse_busy = false;
    if (rc != RIG_OK || freq != 14074500) { return 1; }
    if (rig_get_vfo(rig, &active) != RIG_OK || active != RIG_VFO_B) { return 1; }

    rig_set_cache_freq(rig, RIG_VFO_A, 14074000);
    if (rig_set_ptt(rig, RIG_VFO_CURR, RIG_PTT_OFF) != RIG_OK) { return 1; }
    STATE(rig)->morse_busy = true;
    rc = rig_get_freq(rig, RIG_VFO_CURR, &freq);
    STATE(rig)->morse_busy = false;
    if (rc != RIG_OK || freq != 14074000) { return 1; }

    /* A named write before the next poll must leave CURR unresolved. */
    return rig_set_freq(rig, RIG_VFO_A, 14074100) != RIG_OK
           || rig_get_freq(rig, RIG_VFO_CURR, &freq) != RIG_OK
           || freq != 14074100;
}

static int check_ptt_recovery(RIG *rig)
{
    rig_set_tx_vfo_state(rig, RIG_VFO_B);
    rig_set_cache_freq(rig, RIG_VFO_B, 14074500);
    if (rig_set_cache_timeout_ms(rig, HAMLIB_CACHE_ALL, 60000) != RIG_OK) { return 1; }

    /* TX took effect despite a malformed reply. A failed status query
     * must also leave the next band change guarded. */
    return rig_set_ptt(rig, RIG_VFO_CURR, RIG_PTT_ON) != -RIG_EPROTO
           || rig_set_freq(rig, RIG_VFO_B, 7074500) != -RIG_EPROTO
           || rig_set_freq(rig, RIG_VFO_B, 7074500) != -RIG_EPROTO
           || rig_set_mode(rig, RIG_VFO_A, RIG_MODE_CW,
                           RIG_PASSBAND_NOCHANGE) != -RIG_EPROTO
           || rig_set_split_vfo(rig, RIG_VFO_A, RIG_SPLIT_OFF,
                                RIG_VFO_A) != -RIG_EPROTO
           || rig_set_ptt(rig, RIG_VFO_CURR, RIG_PTT_OFF) != RIG_OK;
}

static int check_band_release(RIG *rig)
{
    rig_set_tx_vfo_state(rig, RIG_VFO_B);
    if (rig_set_ptt(rig, RIG_VFO_CURR, RIG_PTT_ON) != RIG_OK) { return 1; }

    return rig_set_freq(rig, RIG_VFO_B, 7074500) != -RIG_EPROTO
           || rig_set_freq(rig, RIG_VFO_B, 7074500) != -RIG_EPROTO
           || rig_set_ptt(rig, RIG_VFO_CURR, RIG_PTT_OFF) != RIG_OK;
}

static int test_k4_ptt(void)
{
    static const char *commands[] = { "TQ;", "ID;", "RX;", "ID;", "TQ;", "ID;" };
    static const char *replies[] = { "TQ7;", "ID017;", NULL, "ID017;", "TQ7;", "ID017;" };

    static const char *edge_commands[] = { "TX;", "ID;", "ID;", "TQ;", "ID;" };
    static const char *edge_replies[] = { NULL, "ID017;", "ID017;", "TQ1;", "ID017;" };

    static const char *timeout_commands[] =
    {
        "TX;", "ID;", "ID;", "TQ;", "ID;", "ID;",
        "TQ;", "ID;", "ID;", "TQ;", "ID;", "ID;",
        "TQ;", "ID;", "ID;", "TQ;", "ID;", "TQ;",
        "ID;", "RX;", "ID;", "TQ;", "ID;", "ID;",
        "TQ;", "ID;", "ID;", "TQ;", "ID;", "ID;",
        "TQ;", "ID;", "ID;", "TQ;", "ID;", "TQ;",
        "ID;", "RX;", "ID;", "TQ;", "ID;", "ID;",
        "TQ;", "ID;"
    };
    static const char *timeout_replies[] =
    {
        NULL, "ID017;", "ID017;", "TQ0;", "ID017;", "ID017;",
        "TQ0;", "ID017;", "ID017;", "TQ0;", "ID017;", "ID017;",
        "TQ0;", "ID017;", "ID017;", "TQ0;", "ID017;", "TQ0;",
        "ID017;", NULL, "ID017;", "TQ1;", "ID017;", "ID017;",
        "TQ1;", "ID017;", "ID017;", "TQ1;", "ID017;", "ID017;",
        "TQ1;", "ID017;", "ID017;", "TQ1;", "ID017;", "TQ1;",
        "ID017;", NULL, "ID017;", "TQ1;", "ID017;", "ID017;",
        "TQ0;", "ID017;"
    };

    static const char *route_commands[] =
    {
        "TX;", "ID;", "ID;", "TQ;", "ID;", "FR;",
        "ID;", "FT;", "ID;", "TQ;", "ID;", "RX;",
        "ID;", "TQ;", "ID;", "ID;", "FA;", "ID;", "FA00014074100;",
        "ID;", "ID;", "FA;", "ID;", "ID;", "FA;", "ID;",
        "FR;", "ID;", "FT;", "ID;", "TQ;", "ID;"
    };
    static const char *route_replies[] =
    {
        NULL, "ID017;", "ID017;", "TQ1;", "ID017;", "FR0;",
        "ID017;", "FT1;", "ID017;", "TQ1;", "ID017;", NULL,
        "ID017;", "TQ0;", "ID017;", "ID017;", "FA00014074000;", "ID017;", NULL,
        "ID017;", "ID017;", "FA00014074100;", "ID017;", "ID017;", "FA00014074100;", "ID017;",
        "FR0;", "ID017;", "FT1;", "ID017;", "TQ0;", "ID017;"
    };

    static const char *recover_commands[] =
    {
        "TX;", "ID;", "ID;", "TQ;", "ID;", "TQ;", "ID;", "TQ;", "ID;",
        "RX;", "ID;", "TQ;", "ID;", "TQ;", "ID;", "TQ;", "ID;",
        "RX;", "ID;", "TQ;", "ID;"
    };
    static const char *recover_replies[] =
    {
        NULL, "ID017;", "ID017;", "TQ7;", "ID017;", "TQ7;", "ID017;", "TQ1;", "ID017;",
        NULL, "ID017;", "TQ7;", "ID017;", "TQ7;", "ID017;", "TQ7;", "ID017;",
        NULL, "ID017;", "TQ0;", "ID017;"
    };

    static const char *band_commands[] =
    {
        "TX;", "ID;", "ID;", "TQ;", "ID;",
        "RX;", "ID;", "TQ;", "ID;", "TQ;", "ID;",
        "RX;", "ID;", "TQ;", "ID;",
        "RX;", "ID;", "TQ;", "ID;"
    };
    static const char *band_replies[] =
    {
        NULL, "ID017;", "ID017;", "TQ1;", "ID017;",
        NULL, "ID017;", "TQ7;", "ID017;", "TQ1;", "ID017;",
        NULL, "ID017;", "TQ7;", "ID017;",
        NULL, "ID017;", "TQ0;", "ID017;"
    };

    if (run_cat_case("ptt-deadline", edge_commands, edge_replies,
                     sizeof(edge_commands) / sizeof(edge_commands[0]),
                     check_ptt_deadline)) { return 1; }

    return run_cat_case("invalid-ptt", commands, replies,
                        sizeof(commands) / sizeof(commands[0]), check_invalid_ptt)
           || run_cat_case("ptt-timeout", timeout_commands, timeout_replies,
                           sizeof(timeout_commands) / sizeof(timeout_commands[0]),
                           check_ptt_timeout)
           || run_cat_case("ptt-routing", route_commands, route_replies,
                           sizeof(route_commands) / sizeof(route_commands[0]),
                           check_ptt_routing)
           || run_cat_case("ptt-recovery", recover_commands, recover_replies,
                           sizeof(recover_commands) / sizeof(recover_commands[0]),
                           check_ptt_recovery)
           || run_cat_case("band-release", band_commands, band_replies,
                           sizeof(band_commands) / sizeof(band_commands[0]),
                           check_band_release);
}

static int run_case(const char *name, const char *fr, const char *ft,
                    const char *tq, int expected_retval,
                    vfo_t expected_vfo, vfo_t expected_rx_vfo,
                    vfo_t expected_tx_vfo)
{
    static const char *commands[] = { "FR;", "ID;", "FT;", "ID;", "TQ;", "ID;" };
    const char *responses[] = { fr, "ID017;", ft, "ID017;", tq, "ID017;" };
    const vfo_t initial_vfo = RIG_VFO_MEM;
    const vfo_t initial_rx_vfo = RIG_VFO_MAIN;
    const vfo_t initial_tx_vfo = RIG_VFO_SUB;
    int sockets[2];
    pthread_t thread;
    struct peer_case test =
    {
        .fd = -1,
        .commands = commands,
        .responses = responses,
        .count = tq != NULL ? 6 : ft != NULL ? 4 : 2,
        .status = -1
    };
    RIG *rig;
    vfo_t vfo = initial_vfo;
    vfo_t actual_rx_vfo;
    vfo_t actual_tx_vfo;
    int retval;

    if (open_k4_connection(sockets) != 0)
    {
        fprintf(stderr, "test socket setup failed\n");
        return 1;
    }

    test.fd = sockets[1];

    if (pthread_create(&thread, NULL, run_peer, &test) != 0)
    {
        close_test_socket(sockets[0]);
        close_test_socket(sockets[1]);
        return 1;
    }

    rig = rig_init(RIG_MODEL_K4);

    if (rig == NULL)
    {
        close_scripted_peer(sockets, thread);
        return 1;
    }

    RIGPORT(rig)->fd = sockets[0];
    RIGPORT(rig)->type.rig = RIG_PORT_NETWORK;
    scripted_clock_ms = CONFIRMATION_CLOCK_START_MS;
    RIGPORT(rig)->timeout = 500;
    RIGPORT(rig)->retry = 0;
    rig_set_rx_vfo_state(rig, initial_rx_vfo);
    rig_set_tx_vfo_state(rig, initial_tx_vfo);

    retval = rig->caps->get_vfo(rig, &vfo);
    {
        struct rig_cache_routing_snapshot routing;

        rig_get_cache_routing_snapshot(rig, &routing);
        actual_rx_vfo = routing.rx_vfo;
        actual_tx_vfo = routing.tx_vfo;
    }

    RIGPORT(rig)->fd = -1;
    rig_cleanup(rig);
    close_scripted_peer(sockets, thread);

    if (expected_retval != RIG_OK)
    {
        expected_vfo = initial_vfo;
        expected_rx_vfo = initial_rx_vfo;
        expected_tx_vfo = initial_tx_vfo;
    }

    if (test.status != 0 || retval != expected_retval
            || vfo != expected_vfo
            || actual_rx_vfo != expected_rx_vfo
            || actual_tx_vfo != expected_tx_vfo)
    {
        fprintf(stderr,
                "%s: expected %d/%d/%d/%d, got %d/%d/%d/%d\n",
                name, expected_retval, expected_vfo, expected_rx_vfo,
                expected_tx_vfo, retval, vfo, actual_rx_vfo, actual_tx_vfo);
        return 1;
    }

    return 0;
}

static int test_k3s_attenuator(void)
{
    static const char *commands[] =
    {
        "RA;", "RA;", "RA;", "RA;", "RA;", "RA;", "RA;",
        "RA00;", "ID;", "RA05;", "ID;", "RA10;", "ID;", "RA15;", "ID;",
        "RA01;", "ID;"
    };
    static const char *responses[] =
    {
        "RA00;", "RA01;", "RA05;", "RA10;", "RA15;", "RA02;", "RA0x;",
        NULL, "ID017;", NULL, "ID017;", NULL, "ID017;", NULL, "ID017;",
        NULL, "ID017;"
    };
    static const int readbacks[] = { 0, 10, 5, 10, 15, -RIG_EPROTO, -RIG_EPROTO };
    static const int settings[] = { 0, 5, 10, 15 };
    struct peer_case peer =
    {
        .commands = commands,
        .responses = responses,
        .count = sizeof(commands) / sizeof(commands[0]),
        .status = -1,
        .check_eof = true
    };
    int sockets[2];
    int failed = 0;
    pthread_t thread;
    RIG *rig = rig_init(RIG_MODEL_K3S);

    if (!rig)
    {
        return 1;
    }

    if (open_test_connection(sockets) != 0)
    {
        rig_cleanup(rig);
        return 1;
    }

    peer.fd = sockets[1];

    if (bound_peer_reads(peer.fd) != 0
            || pthread_create(&thread, NULL, run_peer, &peer) != 0)
    {
        close_test_socket(sockets[0]);
        close_test_socket(sockets[1]);
        rig_cleanup(rig);
        return 1;
    }

    STATE(rig)->comm_state = 1;
    RIGPORT(rig)->fd = sockets[0];
    RIGPORT(rig)->type.rig = RIG_PORT_NETWORK;
    RIGPORT(rig)->timeout = 500;
    RIGPORT(rig)->retry = 0;
    struct kenwood_priv_data *priv = STATE(rig)->priv;
    priv->is_k3s = true;

    for (size_t i = 0; i < sizeof(readbacks) / sizeof(readbacks[0]); i++)
    {
        value_t level = { .i = -1 };
        int retval = rig_get_level(rig, RIG_VFO_CURR, RIG_LEVEL_ATT, &level);
        int expected = readbacks[i];

        if (retval != (expected < 0 ? expected : RIG_OK)
                || level.i != (expected < 0 ? -1 : expected))
        {
            fprintf(stderr, "K3S ATT reply %s: result %d, level %d\n",
                    responses[i], retval, level.i);
            failed = 1;
        }
    }

    for (size_t i = 0; i < sizeof(settings) / sizeof(settings[0]); i++)
    {
        value_t level = { .i = settings[i] };

        if (rig_set_level(rig, RIG_VFO_CURR, RIG_LEVEL_ATT, level) != RIG_OK)
        {
            fprintf(stderr, "K3S ATT set %d dB failed\n", level.i);
            failed = 1;
        }
    }

    priv->has_k3s_ra01 = true;
    value_t ten_db = { .i = 10 };
    failed |= rig_set_level(rig, RIG_VFO_CURR, RIG_LEVEL_ATT, ten_db) != RIG_OK;

    value_t invalid = { .i = 7 };
    failed |= rig_set_level(rig, RIG_VFO_CURR, RIG_LEVEL_ATT, invalid)
              != -RIG_EINVAL;
    STATE(rig)->comm_state = 0;
    RIGPORT(rig)->fd = -1;
    close_scripted_peer(sockets, thread);
    rig_cleanup(rig);

    return failed || peer.status != 0;
}

static int test_k3_vfo_steps(void)
{
    static const char *commands[] =
    {
        "UPB;", "ID;", "FB;", "FA;",
        "DNB;", "ID;", "FB;", "FA;",
        "UP;", "ID;", "FA;", "FB;"
    };
    static const char *responses[] =
    {
        NULL, "ID017;", "FB00007236010;", "FA00007155390;",
        NULL, "ID017;", "FB00007236000;", "FA00007155390;",
        NULL, "ID017;", "FA00007155400;", "FB00007236010;"
    };
    static const struct
    {
        vfo_t vfo;
        vfo_op_t operation;
        freq_t wanted;
        freq_t other;
    } steps[] =
    {
        { RIG_VFO_B,    RIG_OP_UP,   7236010, 7155390 },
        { RIG_VFO_B,    RIG_OP_DOWN, 7236000, 7155390 },
        { RIG_VFO_CURR, RIG_OP_UP,   7155400, 7236010 }
    };
    struct peer_case test =
    {
        .commands = commands,
        .responses = responses,
        .count = sizeof(commands) / sizeof(commands[0]),
        .status = -1
    };
    int sockets[2];
    pthread_t thread;
    RIG *rig = rig_init(RIG_MODEL_K3);
    int result = 1;

    if (rig == NULL) { return 1; }

    if (open_test_connection(sockets) != 0)
    {
        rig_cleanup(rig);
        return 1;
    }

    test.fd = sockets[1];

    if (pthread_create(&thread, NULL, run_peer, &test) != 0)
    {
        close_test_socket(sockets[0]);
        close_test_socket(sockets[1]);
        rig_cleanup(rig);
        return 1;
    }

    STATE(rig)->comm_state = 1;
    RIGPORT(rig)->fd = sockets[0];
    RIGPORT(rig)->type.rig = RIG_PORT_NETWORK;
    RIGPORT(rig)->timeout = 500;
    RIGPORT(rig)->retry = 0;
    rig_set_current_vfo_state(rig, RIG_VFO_A);
    rig_set_cache_timeout_ms(rig, HAMLIB_CACHE_ALL, HAMLIB_CACHE_ALWAYS);
    rig_set_cache_freq(rig, RIG_VFO_A, 7155390);
    rig_set_cache_freq(rig, RIG_VFO_B, 7236000);

    for (size_t i = 0; i < sizeof(steps) / sizeof(steps[0]); ++i)
    {
        vfo_t vfo = steps[i].vfo == RIG_VFO_CURR ? RIG_VFO_A : steps[i].vfo;
        vfo_t other_vfo = vfo == RIG_VFO_A ? RIG_VFO_B : RIG_VFO_A;
        freq_t freq = 0;
        freq_t other = 0;

        if (rig_vfo_op(rig, steps[i].vfo, steps[i].operation) != RIG_OK
                || rig_get_freq(rig, vfo, &freq) != RIG_OK
                || rig_get_freq(rig, other_vfo, &other) != RIG_OK
                || freq != steps[i].wanted || other != steps[i].other
                || rig_get_current_vfo_state(rig) != RIG_VFO_A)
        {
            fprintf(stderr, "K3 step %zu: unexpected operation or readback\n", i);
            goto cleanup;
        }
    }

    result = 0;

cleanup:
    STATE(rig)->comm_state = 0;
    RIGPORT(rig)->fd = -1;
    rig_cleanup(rig);
    close_test_socket(sockets[0]);
    pthread_join(thread, NULL);
    close_test_socket(sockets[1]);

    return result || test.status != 0;
}

static int run_mode_get_case(const char *name, int split, int is_k4,
                             const char *md_response,
                             const char *dt_response,
                             rmode_t expected_mode)
{
    static const char *k4_commands[] = { "MD$;", "ID;", "DT$;", "ID;", "BW$;", "ID;" };
    static const char *k3_commands[] = { "MD$;", "DT;", "BW$;" };
    const char *responses[] = { md_response, dt_response, "BW$0482;" };
    const char *k4_responses[] =
    { md_response, "ID017;", dt_response, "ID017;", "BW$0482;", "ID017;" };
    struct peer_case test =
    {
        .fd = -1,
        .commands = is_k4 ? k4_commands : k3_commands,
        .responses = is_k4 ? k4_responses : responses,
        .count = is_k4 ? 6 : 3,
        .status = -1
    };
    int sockets[2];
    pthread_t thread;
    RIG *rig;
    struct kenwood_priv_data *priv;
    rmode_t mode = RIG_MODE_NONE;
    pbwidth_t width = 0;
    int retval;

    if ((is_k4 ? open_k4_connection(sockets) : open_test_connection(sockets)) != 0) { return 1; }

    test.fd = sockets[1];

    if (pthread_create(&thread, NULL, run_peer, &test) != 0)
    {
        close_test_socket(sockets[0]);
        close_test_socket(sockets[1]);
        return 1;
    }

    rig = rig_init(is_k4 ? RIG_MODEL_K4 : RIG_MODEL_K3);

    if (rig == NULL)
    {
        close_scripted_peer(sockets, thread);
        return 1;
    }

    priv = STATE(rig)->priv;
    priv->is_k4 = is_k4;
    priv->is_k3 = !is_k4;
    RIGPORT(rig)->fd = sockets[0];
    RIGPORT(rig)->type.rig = RIG_PORT_NETWORK;
    if (is_k4) { scripted_clock_ms = CONFIRMATION_CLOCK_START_MS; }
    RIGPORT(rig)->timeout = 500;
    RIGPORT(rig)->retry = 0;

    if (split)
    {
        retval = rig->caps->get_split_mode(rig, RIG_VFO_B, &mode, &width);
    }
    else
    {
        retval = rig->caps->get_mode(rig, RIG_VFO_B, &mode, &width);
    }

    RIGPORT(rig)->fd = -1;
    rig_cleanup(rig);
    close_scripted_peer(sockets, thread);

    if (test.status != 0 || retval != RIG_OK || mode != expected_mode
            || width != 4820)
    {
        fprintf(stderr,
                "%s: expected status/retval/mode/width 0/%d/%llu/4820, "
                "got %d/%d/%llu/%ld\n",
                name, RIG_OK, (unsigned long long)expected_mode, test.status,
                retval, (unsigned long long)mode, (long)width);
        return 1;
    }

    return 0;
}

enum split_query
{
    SPLIT_FREQ,
    SPLIT_MODE,
    SPLIT_FREQ_MODE
};

static int run_k3_split_get_case(enum split_query query, bool split,
                                 bool retry_malformed)
{
    const char *commands[5];
    const char *responses[5];
    size_t count = 0;
    struct peer_case test =
    {
        .commands = commands,
        .responses = responses,
        .status = -1
    };
    int sockets[2];
    pthread_t thread;
    freq_t freq = -1;
    rmode_t mode = RIG_MODE_CW;
    pbwidth_t width = -1;
    int result = 1;

    RIG *rig = rig_init(RIG_MODEL_K3);

    if (rig == NULL) { return 1; }

    bool uses_if = rig->caps->get_split_vfo == kenwood_get_split_vfo_if;
    const char *status_command = uses_if ? "IF;" : "FT;";
    const char *split_on = uses_if ? "IF00007155390     -000000 0001001001 ;"
                           : "FT1;";
    const char *split_off = uses_if ? "IF00007155390     -000000 0001000001 ;"
                            : "FT0;";

    if (retry_malformed)
    {
        commands[count] = status_command;
        responses[count++] = uses_if ? "IF00007155390     -000000 0001002001 ;"
                             : "FT2;";
    }

    commands[count] = status_command;
    responses[count++] = split ? split_on : split_off;

    if (split && query != SPLIT_MODE)
    {
        commands[count] = "FB;";
        responses[count++] = "FB00007236000;";
    }

    if (split && query != SPLIT_FREQ)
    {
        commands[count] = "MD$;";
        responses[count++] = "MD$1;";
        commands[count] = "BW$;";
        responses[count++] = "BW$0400;";
    }

    test.count = count;

    if (open_test_connection(sockets) != 0)
    {
        rig_cleanup(rig);
        return 1;
    }

    test.fd = sockets[1];

    if (pthread_create(&thread, NULL, run_peer, &test) != 0)
    {
        close_test_socket(sockets[0]);
        close_test_socket(sockets[1]);
        rig_cleanup(rig);
        return 1;
    }

    RIGPORT(rig)->fd = sockets[0];
    RIGPORT(rig)->type.rig = RIG_PORT_NETWORK;
    RIGPORT(rig)->timeout = 500;
    RIGPORT(rig)->retry = 0;
    STATE(rig)->comm_state = 1;
    rig_set_current_vfo_state(rig, RIG_VFO_A);

    if (retry_malformed)
    {
        int ret = rig_get_split_freq_mode(rig, RIG_VFO_CURR, &freq, &mode, &width);

        if (ret != -RIG_EPROTO)
        {
            fprintf(stderr, "Malformed K3 split response returned %d\n", ret);
            goto cleanup;
        }

        /* The Kenwood wire cache retains any well-framed IF reply. Force
         * only that cache to expire to exercise retry of unknown routing. */
        if (uses_if)
        {
            struct kenwood_priv_data *priv = STATE(rig)->priv;
            elapsed_ms(&priv->cache_start, HAMLIB_ELAPSED_INVALIDATE);
        }
    }

    int ret;

    switch (query)
    {
    case SPLIT_FREQ:
        ret = rig_get_split_freq(rig, RIG_VFO_CURR, &freq);
        break;

    case SPLIT_MODE:
        ret = rig_get_split_mode(rig, RIG_VFO_CURR, &mode, &width);
        break;

    case SPLIT_FREQ_MODE:
    default:
        ret = rig_get_split_freq_mode(rig, RIG_VFO_CURR, &freq, &mode, &width);
        break;
    }

    if (ret == RIG_OK && (query == SPLIT_MODE || freq == (split ? 7236000 : 0))
            && (query == SPLIT_FREQ
                || (mode == (split ? RIG_MODE_LSB : RIG_MODE_NONE)
                    && width == (split ? 4000 : 0))))
    {
        result = 0;
    }
    else
    {
        fprintf(stderr, "K3 split query %d returned %d, freq %.0f, mode %s, "
                        "width %ld\n", query, ret, freq, rig_strrmode(mode), width);
    }

cleanup:
    RIGPORT(rig)->fd = -1;
    STATE(rig)->comm_state = 0;
    rig_cleanup(rig);
    close_test_socket(sockets[0]);
    pthread_join(thread, NULL);
    close_test_socket(sockets[1]);

    return result || test.status != 0;
}

static int run_k3_split_mode_set_case(rmode_t mode)
{
    static const char *k3_commands[] =
    {
        "MD$;", "DT;", "DT0;", "ID;", "DT;", "MD$;", "MD$6;", "ID;", "MD$;"
    };
    static const char *k3_responses[] =
    {
        "MD$9;", "DT2;", NULL, "ID017;", "DT0;", "MD$9;", NULL, "ID017;", "MD$6;"
    };
    static const char *k3_rttyr_commands[] =
    {
        "MD$;", "DT;", "DT2;", "ID;", "DT;", "MD$;", "MD$9;", "ID;", "MD$;"
    };
    static const char *k3_rttyr_responses[] =
    {
        "MD$6;", "DT0;", NULL, "ID017;", "DT2;", "MD$6;", NULL, "ID017;", "MD$9;"
    };
    const char *const *commands;
    const char *const *responses;
    size_t count;

    if (mode == RIG_MODE_RTTYR)
    {
        commands = k3_rttyr_commands;
        responses = k3_rttyr_responses;
        count = sizeof(k3_rttyr_commands) / sizeof(k3_rttyr_commands[0]);
    }
    else
    {
        commands = k3_commands;
        responses = k3_responses;
        count = sizeof(k3_commands) / sizeof(k3_commands[0]);
    }

    struct peer_case test =
    {
        .fd = -1,
        .commands = commands,
        .responses = responses,
        .count = count,
        .status = -1
    };

    int sockets[2];

    pthread_t thread;

    RIG *rig;

    struct kenwood_priv_data *priv;

    int retval;

    if (open_test_connection(sockets) != 0) { return 1; }

    test.fd = sockets[1];

    if (pthread_create(&thread, NULL, run_peer, &test) != 0)
    {
        close_test_socket(sockets[0]);
        close_test_socket(sockets[1]);
        return 1;
    }

    rig = rig_init(RIG_MODEL_K3);

    if (rig == NULL)
    {
        close_test_socket(sockets[0]);
        close_test_socket(sockets[1]);
        pthread_join(thread, NULL);
        return 1;
    }

    priv = STATE(rig)->priv;
    priv->is_k3 = true;
    priv->split = 1;
    RIGPORT(rig)->fd = sockets[0];
    RIGPORT(rig)->type.rig = RIG_PORT_NETWORK;
    RIGPORT(rig)->timeout = 500;
    RIGPORT(rig)->retry = 0;

    retval = rig->caps->set_split_mode(rig, RIG_VFO_B, mode,
                                       RIG_PASSBAND_NOCHANGE);

    RIGPORT(rig)->fd = -1;
    rig_cleanup(rig);
    close_test_socket(sockets[0]);
    pthread_join(thread, NULL);
    close_test_socket(sockets[1]);

    if (test.status != 0 || retval != RIG_OK)
    {
        fprintf(stderr,
                "k3-%s-split-mode-set: expected status/retval 0/%d, "
                "got %d/%d\n", rig_strrmode(mode),
                RIG_OK, test.status, retval);
        return 1;
    }

    return 0;
}

static int run_k3_split_sequence(rig_model_t model)
{
    static const char *commands[] =
    {
        "FT;",
        "FT;", "FT1;", "ID;", "FT;",
        "FB;", "FB00010136500;", "ID;", "FB;",
        "FB;", "FB00010136500;", "ID;", "FB;",
        "MD$;", "MD$6;", "ID;", "DT;", "MD$;",
        "FT;", "FT1;", "ID;", "FT;",
        "FT;",
        "FT;", "FR0;", "ID;", "FT;"
    };
    static const char *responses[] =
    {
        "FT2;",
        "FT0;", NULL, "ID017;", "FT0;",
        "FB00010136000;", NULL, "ID017;", "FB00010136000;",
        "FB00010136000;", NULL, "ID017;", "FB00010136500;",
        "MD$2;", NULL, "ID017;", "DT0;", "MD$6;",
        "FT0;", NULL, "ID017;", "FT1;",
        "FT1;",
        "FT1;", NULL, "ID017;", "FT0;"
    };
    struct peer_case test =
    {
        .commands = commands,
        .responses = responses,
        .count = sizeof(commands) / sizeof(commands[0]),
        .status = -1
    };
    int sockets[2];
    pthread_t thread;
    struct rig_cache_routing_snapshot routing;
    RIG *rig = rig_init(model);
    int result = 1;

    if (rig == NULL) { return 1; }

    if (open_test_connection(sockets) != 0)
    {
        rig_cleanup(rig);
        return 1;
    }

    test.fd = sockets[1];

    if (pthread_create(&thread, NULL, run_peer, &test) != 0)
    {
        close_test_socket(sockets[0]);
        close_test_socket(sockets[1]);
        rig_cleanup(rig);
        return 1;
    }

    STATE(rig)->comm_state = 1;
    RIGPORT(rig)->fd = sockets[0];
    RIGPORT(rig)->type.rig = RIG_PORT_NETWORK;
    RIGPORT(rig)->timeout = 500;
    RIGPORT(rig)->retry = 0;
    rig_set_current_vfo_state(rig, RIG_VFO_A);

    /* The prior band left a cached split-on value on this handle. */
    rig_set_split_routing_state(rig, RIG_SPLIT_ON, RIG_VFO_A, RIG_VFO_B);
    int ret = rig_set_split_vfo(rig, RIG_VFO_CURR, RIG_SPLIT_ON, RIG_VFO_B);

    if (ret != -RIG_EPROTO)
    {
        fprintf(stderr, "%s: malformed FT read returned %d\n",
                rig->caps->model_name, ret);
        goto cleanup;
    }

    ret = rig_set_split_vfo(rig, RIG_VFO_CURR, RIG_SPLIT_ON, RIG_VFO_B);
    rig_get_cache_routing_snapshot(rig, &routing);

    if (ret != -RIG_ERJCTED || routing.split != RIG_SPLIT_OFF
            || routing.tx_vfo != RIG_VFO_A)
    {
        fprintf(stderr, "%s: rejected FT1 returned %d, split %d, TX VFO %s\n",
                rig->caps->model_name, ret, routing.split,
                rig_strvfo(routing.tx_vfo));
        goto cleanup;
    }

    ret = rig_set_split_freq_mode(rig, RIG_VFO_CURR, 10136500,
                                  RIG_MODE_PKTUSB, RIG_PASSBAND_NOCHANGE);

    if (ret != -RIG_ERJCTED)
    {
        fprintf(stderr, "%s: ignored FB write returned %d\n",
                rig->caps->model_name, ret);
        goto cleanup;
    }

    ret = rig_set_split_freq_mode(rig, RIG_VFO_CURR, 10136500,
                                  RIG_MODE_PKTUSB, RIG_PASSBAND_NOCHANGE);
    rig_get_cache_routing_snapshot(rig, &routing);

    if (ret != RIG_OK || routing.split != RIG_SPLIT_ON
            || routing.tx_vfo != RIG_VFO_B)
    {
        fprintf(stderr, "%s: prepared split returned %d, split %d, TX VFO %s\n",
                rig->caps->model_name, ret, routing.split,
                rig_strvfo(routing.tx_vfo));
        goto cleanup;
    }

    if (rig_set_split_vfo(rig, RIG_VFO_CURR, RIG_SPLIT_ON, RIG_VFO_B) != RIG_OK
            || rig_set_split_vfo(rig, RIG_VFO_CURR, RIG_SPLIT_OFF,
                                  RIG_VFO_A) != RIG_OK)
    {
        fprintf(stderr, "%s: split confirm or cancel failed\n",
                rig->caps->model_name);
        goto cleanup;
    }

    rig_get_cache_routing_snapshot(rig, &routing);
    result = routing.split != RIG_SPLIT_OFF || routing.tx_vfo != RIG_VFO_A;

cleanup:
    STATE(rig)->comm_state = 0;
    RIGPORT(rig)->fd = -1;
    rig_cleanup(rig);
    close_test_socket(sockets[0]);
    pthread_join(thread, NULL);
    close_test_socket(sockets[1]);

    if (test.status != 0)
    {
        fprintf(stderr, "K3 split CAT sequence differed from expectation\n");
        return 1;
    }

    return result;
}

static int run_meter_case(const char *name, setting_t level,
                          const char *command,
                          const char *response, int expected_retval,
                          float expected_value, int has_pa)
{
    const char *commands[] = { command, "ID;" };
    const char *responses[] = { response, "ID017;" };
    struct peer_case test =
    {
        .fd = -1,
        .commands = commands,
        .responses = responses,
        .count = 2,
        .status = -1
    };
    int sockets[2];
    pthread_t thread;
    RIG *rig;
    value_t value = { .f = -1.0f };
    int retval;

    if (open_k4_connection(sockets) != 0) { return 1; }

    test.fd = sockets[1];

    if (pthread_create(&thread, NULL, run_peer, &test) != 0)
    {
        close_test_socket(sockets[0]);
        close_test_socket(sockets[1]);
        return 1;
    }

    rig = rig_init(RIG_MODEL_K4);

    if (rig == NULL)
    {
        close_scripted_peer(sockets, thread);
        return 1;
    }

    struct kenwood_priv_data *priv = STATE(rig)->priv;

    priv->has_kpa3 = has_pa;
    STATE(rig)->comm_state = 1;
    RIGPORT(rig)->fd = sockets[0];
    RIGPORT(rig)->type.rig = RIG_PORT_NETWORK;
    scripted_clock_ms = CONFIRMATION_CLOCK_START_MS;
    RIGPORT(rig)->timeout = 500;
    RIGPORT(rig)->retry = 0;

    retval = rig_get_level(rig, RIG_VFO_CURR, level, &value);

    STATE(rig)->comm_state = 0;
    RIGPORT(rig)->fd = -1;
    rig_cleanup(rig);
    close_scripted_peer(sockets, thread);

    if (test.status != 0 || retval != expected_retval
            || !(fabsf(value.f - (retval == RIG_OK ? expected_value : -1.0f))
                 <= 0.00001f))
    {
        fprintf(stderr, "%s: expected %d/%.4f, got %d/%.4f (peer %d)\n",
                name, expected_retval, expected_value, retval, value.f,
                test.status);
        return 1;
    }

    return 0;
}

static int test_meters(void)
{
    static const struct
    {
        const char *name;
        setting_t level;
        const char *command;
        const char *response;
        int retval;
        float value;
        int has_pa;
    } cases[] =
    {
        {
            "2w", RIG_LEVEL_RFPOWER_METER_WATTS,
            "PO;", "PO0020;", RIG_OK, 2.0f
        },
        {
            "20w", RIG_LEVEL_RFPOWER_METER_WATTS,
            "PO;", "PO0200;", RIG_OK, 20.0f
        },
        {
            "minimum-nonzero-output", RIG_LEVEL_RFPOWER_METER_WATTS,
            "PO;", "PO0001;", RIG_OK, 0.1f
        },
        {
            "110w", RIG_LEVEL_RFPOWER_METER_WATTS,
            "PO;", "PO1100;", RIG_OK, 110.0f, 1
        },
        {
            "zero-output", RIG_LEVEL_RFPOWER_METER_WATTS,
            "PO;", "PO0000;", RIG_OK, 0.0f
        },
        {
            "2w-normalized-qrp", RIG_LEVEL_RFPOWER_METER,
            "PO;", "PO0020;", RIG_OK, 0.2f
        },
        {
            "10w-normalized-qrp", RIG_LEVEL_RFPOWER_METER,
            "PO;", "PO0100;", RIG_OK, 1.0f
        },
        {
            "20w-normalized-qro", RIG_LEVEL_RFPOWER_METER,
            "PO;", "PO0200;", RIG_OK, 20.0f / 110.0f, 1
        },
        {
            "110w-normalized-qro", RIG_LEVEL_RFPOWER_METER,
            "PO;", "PO1100;", RIG_OK, 1.0f, 1
        },
        {
            "relative-peak-above-nominal", RIG_LEVEL_RFPOWER_METER,
            "PO;", "PO1110;", RIG_OK, 1.0f, 1
        },
        {
            "transverter-power-range", RIG_LEVEL_RFPOWER,
            "PCX;", "PC050X;", -RIG_ENAVAIL, 0.0f
        },
        {
            "malformed-configured-power", RIG_LEVEL_RFPOWER,
            "PCX;", "PC0a0L;", -RIG_EPROTO, 0.0f
        },
        {
            "swr", RIG_LEVEL_SWR,
            "TM;", "TM003004020012;", RIG_OK, 1.2f
        },
        {
            "alc", RIG_LEVEL_ALC,
            "TM;", "TM003004020012;", RIG_OK, 3.0f
        },
        {
            "malformed-power-response", RIG_LEVEL_RFPOWER_METER_WATTS,
            "PO;", "PO00X0;", -RIG_EPROTO, 0.0f
        },
        {
            "short-power-response", RIG_LEVEL_RFPOWER_METER_WATTS,
            "PO;", "PO020;", -RIG_EPROTO, 0.0f
        },
        {
            "power-query-unavailable", RIG_LEVEL_RFPOWER_METER_WATTS,
            "PO;", "N;", -RIG_ENAVAIL, 0.0f
        },
        {
            "malformed-tm-response", RIG_LEVEL_SWR,
            "TM;", "TM00300402X012;", -RIG_EPROTO, 0.0f
        }
    };
    size_t i;

    for (i = 0; i < sizeof(cases) / sizeof(cases[0]); i++)
    {
        if (run_meter_case(cases[i].name, cases[i].level, cases[i].command,
                           cases[i].response, cases[i].retval, cases[i].value,
                           cases[i].has_pa))
        {
            return 1;
        }
    }

    return 0;
}

static int run_k4_power_control_case(int has_pa, unsigned int mw,
                                     const char *command)
{
    const char *commands[] = {"PCX;", "ID;", command, "ID;", "PCX;", "ID;"};
    const char *responses[] =
    {
        "PC010L;", "ID017;", NULL, "ID017;", command, "ID017;"
    };
    struct peer_case peer =
    {
        .commands = commands,
        .responses = responses,
        .count = sizeof(commands) / sizeof(commands[0]),
        .status = -1
    };
    RIG *rig = rig_init(RIG_MODEL_K4);

    if (!rig) { return 1; }

    int sockets[2];

    if (open_k4_connection(sockets) != 0)
    {
        rig_cleanup(rig);
        return 1;
    }

    peer.fd = sockets[1];
    pthread_t thread;

    if (pthread_create(&thread, NULL, run_peer, &peer) != 0)
    {
        close_test_socket(sockets[0]);
        close_test_socket(sockets[1]);
        rig_cleanup(rig);
        return 1;
    }

    struct kenwood_priv_data *priv = STATE(rig)->priv;

    priv->has_kpa3 = has_pa;
    STATE(rig)->comm_state = 1;
    RIGPORT(rig)->fd = sockets[0];
    RIGPORT(rig)->type.rig = RIG_PORT_NETWORK;
    scripted_clock_ms = CONFIRMATION_CLOCK_START_MS;
    RIGPORT(rig)->timeout = 500;
    RIGPORT(rig)->retry = 0;

    const freq_t freq = MHz(14.2);
    const float expected = (float)mw / (has_pa ? 110000 : 10000);
    value_t value = {.f = -1};
    unsigned int converted = 0;
    int failed = rig_mW2power(rig, &value.f, mw, freq, RIG_MODE_USB) != RIG_OK
                 || !(fabsf(value.f - expected) <= 0.000001f)
                 || rig_set_level(rig, RIG_VFO_CURR, RIG_LEVEL_RFPOWER,
                                  value) != RIG_OK
                 || rig_get_level(rig, RIG_VFO_CURR, RIG_LEVEL_RFPOWER,
                                  &value) != RIG_OK
                 || !(fabsf(value.f - expected) <= 0.000001f)
                 || rig_power2mW(rig, &converted, value.f, freq, RIG_MODE_USB)
                 != RIG_OK || converted != mw;

    STATE(rig)->comm_state = 0;
    RIGPORT(rig)->fd = -1;
    rig_cleanup(rig);
    close_scripted_peer(sockets, thread);

    if (failed || peer.status != 0)
    {
        fprintf(stderr, "K4 PA=%d: %u mW (%s) round-trip returned %u mW, peer %d\n",
                has_pa, mw, command, converted, peer.status);
        return 1;
    }

    return 0;
}

static int test_k4_power_control(void)
{
    return run_k4_power_control_case(0, 5000, "PC050L;")
           || run_k4_power_control_case(0, 10000, "PC100L;")
           || run_k4_power_control_case(1, 10000, "PC100L;")
           || run_k4_power_control_case(1, 11000, "PC011H;")
           || run_k4_power_control_case(1, 50000, "PC050H;")
           || run_k4_power_control_case(1, 110000, "PC110H;");
}

static int run_k3_ai_restore_case(bool restore)
{
    static const char *commands[] =
    {
        "ID;", "K2;", "K22;", "OM;", "K2;", "K3;", "RVM;", "RVD;", "RVA;",
        "RVR;", "RVF;", "AI;", "AI0;", "ID;", "K20;", "ID;", "AI2;", "ID;"
    };
    static const char *responses[] =
    {
        "ID017;", "K20;", NULL, "OM AP----------;", "K22;", "K30;",
        "RVM05.67;", "RVD02.88;", "RVA99.99;", "RVR99.99;", "RVF01.26;",
        "AI2;", NULL, "ID017;", NULL, "ID017;", NULL, "ID017;"
    };
    struct peer_case peer =
    {
        .commands = commands,
        .responses = responses,
        .count = sizeof(commands) / sizeof(commands[0]) - (restore ? 0 : 2),
        .status = -1,
        .check_eof = true
    };
    int sockets[2];
    pthread_t thread;
    RIG *rig = rig_init(RIG_MODEL_K3);

    if (!rig)
    {
        return 1;
    }

    if (open_test_connection(sockets) != 0)
    {
        rig_cleanup(rig);
        return 1;
    }

    peer.fd = sockets[1];

    if (bound_peer_reads(peer.fd) != 0
            || pthread_create(&thread, NULL, run_peer, &peer) != 0)
    {
        close_test_socket(sockets[0]);
        close_test_socket(sockets[1]);
        rig_cleanup(rig);
        return 1;
    }

    STATE(rig)->comm_state = 1;
    STATE(rig)->auto_power_on = 0;
    STATE(rig)->auto_power_off = 0;
    RIGPORT(rig)->fd = sockets[0];
    RIGPORT(rig)->type.rig = RIG_PORT_NETWORK;
    RIGPORT(rig)->timeout = 500;
    RIGPORT(rig)->retry = 0;
    rig_set_current_vfo_state(rig, RIG_VFO_A);

    const int saved_no_restore_ai = no_restore_ai;
    no_restore_ai = !restore;
    const int opened = rig->caps->rig_open(rig);
    const int closed = opened == RIG_OK ? rig->caps->rig_close(rig) : opened;
    no_restore_ai = saved_no_restore_ai;

    STATE(rig)->comm_state = 0;
    RIGPORT(rig)->fd = -1;
    close_scripted_peer(sockets, thread);
    rig_cleanup(rig);

    if (opened != RIG_OK || closed != RIG_OK || peer.status != 0)
    {
        fprintf(stderr, "K3 AI restore %d: open %d, close %d, peer %d\n",
                restore, opened, closed, peer.status);
        return 1;
    }

    return 0;
}

static int run_k3_passband_readback(void)
{
    static const char *const commands[] =
    {
        "MD;", "BW;", "MD$;", "BW$;", "MD1;", "ID;", "BW0239;", "ID;",
        "MD;", "BW;",
        "MD;", "BW;", "MD;", "BW;", "MD$;", "BW$;", "MD2;", "ID;",
        "MD;", "BW;"
    };
    static const char *const responses[] =
    {
        "MD1;", "BW0390;", "MD$1;", "BW$0400;", NULL, "ID017;", NULL, "ID017;",
        "MD1;", "BW0235;",
        "MD1;", "BW0235;", "MD1;", "BW0235;", "MD$1;", "BW$0390;", NULL, "ID017;",
        "MD2;", "BW0290;"
    };
    struct peer_case test =
    {
        .commands = commands,
        .responses = responses,
        .count = sizeof(commands) / sizeof(commands[0]),
        .status = -1
    };
    RIG *rig = rig_init(RIG_MODEL_K3);
    int sockets[2];
    pthread_t thread;
    int failed = 1;
    rmode_t mode = RIG_MODE_NONE;
    pbwidth_t width = 0;

    if (rig == NULL) { return 1; }

    if (open_test_connection(sockets) != 0)
    {
        rig_cleanup(rig);
        return 1;
    }

    test.fd = sockets[1];

    if (pthread_create(&thread, NULL, run_peer, &test) != 0)
    {
        close_test_socket(sockets[0]);
        close_test_socket(sockets[1]);
        rig_cleanup(rig);
        return 1;
    }

    STATE(rig)->comm_state = 1;
    ((struct kenwood_priv_data *)STATE(rig)->priv)->is_k3 = 1;
    RIGPORT(rig)->fd = sockets[0];
    RIGPORT(rig)->type.rig = RIG_PORT_NETWORK;
    RIGPORT(rig)->timeout = 500;
    RIGPORT(rig)->retry = 0;
    rig_set_current_vfo_state(rig, RIG_VFO_A);
    rig_set_cache_timeout_ms(rig, HAMLIB_CACHE_ALL, 10000);

    if (rig_set_mode(rig, RIG_VFO_A, RIG_MODE_LSB, 2390) != RIG_OK
            || rig_get_mode(rig, RIG_VFO_A, &mode, &width) != RIG_OK
            || mode != RIG_MODE_LSB || width != 2350)
    {
        fprintf(stderr, "K3 mode readback did not report the quantized width "
                        "(got %ld Hz)\n", width);
        goto cleanup;
    }

    if (rig_set_mode(rig, RIG_VFO_A, RIG_MODE_USB, RIG_PASSBAND_NOCHANGE) != RIG_OK
            || rig_get_mode(rig, RIG_VFO_A, &mode, &width) != RIG_OK
            || mode != RIG_MODE_USB || width != 2900)
    {
        fprintf(stderr, "K3 mode readback did not report the recalled width "
                        "(got %ld Hz)\n", width);
        goto cleanup;
    }

    failed = 0;

cleanup:
    STATE(rig)->comm_state = 0;
    RIGPORT(rig)->fd = -1;
    rig_cleanup(rig);
    close_test_socket(sockets[0]);
    pthread_join(thread, NULL);
    close_test_socket(sockets[1]);
    return failed || test.status != 0;
}
enum setter_behavior
{
    SETTER_ACCEPT,
    SETTER_REJECT,
    SETTER_DELAY,
    SETTER_NOTIFICATION_ROLLBACK,
    SETTER_READBACK_ROLLBACK,
    SETTER_BARRIER_ROLLBACK,
    SETTER_UNCHANGED_ROLLBACK
};

struct setter_case
{
    const char *name;
    vfo_t vfo;
    freq_t initial;
    freq_t requested;
    freq_t wire_requested;
    double vfo_comp;
    freq_t lo_freq;
    freq_t retained_api;
    vfo_t current_vfo;
    vfo_t split_tx_vfo;
    enum setter_behavior behavior;
    freq_t rollback;
    const char *verify_error;
    const char *readback_error;
    const char *queued_error;
    int verify_timeout;
    int timeout_readback;
    int partial_readback;
    int readback_delay_ms;
    int confirmation_deadline;
    int trailing_id_delay_ms;
    int queued_notifications;
    int post_marker_notification;
    int retry_zero;
    int getter_after_error;
    int getter_expected_retval;
    int retry_id;
    int stale_cache;
    int expected_retval;
};

struct setter_peer
{
    int fd;
    const struct setter_case *test;
    int setters;
    int id_queries;
    int verification_queries;
    int queries;
    int readbacks;
    int status;
};

struct reply_gate
{
    pthread_mutex_t mutex;
    pthread_cond_t condition;
    int waiting;
    int released;
    int release_on_timeout;
};

#define REPLY_GATE_INIT { PTHREAD_MUTEX_INITIALIZER, PTHREAD_COND_INITIALIZER, 0, 0, 0 }

static int wait_for_stage(struct reply_gate *gate, int *value, int stage)
{
    struct timespec end = {time(NULL) + 6, 0};
    while (*value < stage)
    {
        if (pthread_cond_timedwait(&gate->condition, &gate->mutex, &end))
        { return -1; }
    }
    return 0;
}

static int hold_reply(struct reply_gate *gate, int stage)
{
    pthread_mutex_lock(&gate->mutex);
    gate->waiting = stage;
    pthread_cond_signal(&gate->condition);
    int result = wait_for_stage(gate, &gate->released, stage);
    pthread_mutex_unlock(&gate->mutex);
    return result;
}

static void release_reply(struct reply_gate *gate, int stage)
{
    pthread_mutex_lock(&gate->mutex);
    gate->released = stage;
    pthread_cond_signal(&gate->condition);
    pthread_mutex_unlock(&gate->mutex);
}

static void destroy_gate(struct reply_gate *gate)
{
    pthread_cond_destroy(&gate->condition);
    pthread_mutex_destroy(&gate->mutex);
}

/* Only the CAT reader accesses this script. The peer shares the gate. */
static struct reply_gate *timeout_gate;
static const char *timeout_prefix;
static int timeout_stage;

static void expect_read_timeout(struct reply_gate *gate, const char *prefix)
{
    timeout_gate = gate;
    timeout_prefix = prefix;
    timeout_stage = gate->released + 1;
}

static int finish_read_timeout(struct reply_gate *gate)
{
    int missed = timeout_gate != NULL;
    timeout_gate = NULL;
    if (timeout_stage && gate->released < timeout_stage) { release_reply(gate, timeout_stage); }
    timeout_stage = 0;
    return missed;
}

static int second_confirmation_readback;
static int confirmation_read_timeout_ms;
static int confirmation_read_past_deadline;

/* The two IF queries exercise truncation and reuse of the full cached reply. */
static struct timespec *fresh_if_cache;

double HAMLIB_API testelecraft_elapsed_ms(struct timespec *start, int option)
{
    if (fresh_if_cache && start == fresh_if_cache && option == HAMLIB_ELAPSED_GET) { return 0; }
    return elapsed_ms(start, option);
}

int64_t testelecraft_monotonic_ms(void)
{
    if (scripted_clock_ms) { return scripted_clock_ms; }

    int now = __atomic_load_n(&confirmation_clock_ms, __ATOMIC_RELAXED);
    return now ? now : rig_monotonic_ms();
}

int testelecraft_read_string_direct(hamlib_port_t *port, unsigned char *buffer,
                                    size_t size, const char *stopset,
                                    int stopset_len, int flush, int expected_len)
{
    int timeout = port->timeout;
    int controlled_clock = __atomic_load_n(&confirmation_clock_ms, __ATOMIC_RELAXED);

    if (controlled_clock || scripted_clock_ms)
    {
        if (controlled_clock >= CONFIRMATION_CLOCK_START_MS + SETTER_TIMEOUT_MS)
        {
            confirmation_read_past_deadline = 1;
        }

        /* Give the real socket a watchdog independent of the test clock. */
        port->timeout = PEER_WATCHDOG_MS;
    }

    /* Start the real timeout only after the expected bytes were consumed
     * and the peer has received the command and withheld its reply. */
    int expiring = timeout_gate && !*timeout_prefix;
    if (expiring)
    {
        pthread_mutex_lock(&timeout_gate->mutex);
        int ready = wait_for_stage(timeout_gate, &timeout_gate->waiting, timeout_stage);
        pthread_mutex_unlock(&timeout_gate->mutex);
        port->timeout = timeout;
        if (ready != 0) { return -RIG_EIO; }
    }

    int retval = read_string_direct(port, buffer, size, stopset, stopset_len,
                                    flush, expected_len);
    port->timeout = timeout;

    if (expiring && retval == -RIG_ETIMEOUT)
    {
        /* The power query retries inside the same API call. */
        if (timeout_gate->release_on_timeout) { release_reply(timeout_gate, timeout_stage); }
        timeout_gate = NULL;
    }
    else if (timeout_gate && retval == 1)
    {
        if (expiring || buffer[0] != (unsigned char)*timeout_prefix) { return -RIG_EPROTO; }
        timeout_prefix++;
    }

    /* Bound repeated confirmation attempts without charging for the length
     * of a CAT reply or scheduling delays between single-byte reads. */
    if (scripted_clock_ms && retval == 1 && buffer[0] == ';')
    {
        scripted_clock_ms += SCRIPT_FRAME_MS;
    }

    /* Let the second FA reply start in time and expire before it finishes. */
    if (controlled_clock && retval == 1 && buffer[0] == 'F'
            && __atomic_load_n(&second_confirmation_readback, __ATOMIC_ACQUIRE))
    {
        confirmation_read_timeout_ms = timeout;
        __atomic_store_n(&confirmation_clock_ms, CONFIRMATION_CLOCK_START_MS
                         + 2 * CONFIRMATION_READBACK_MS, __ATOMIC_RELAXED);
    }

    return retval;
}

static int bound_peer_reads(int fd)
{
#ifdef _WIN32
    DWORD timeout = PEER_WATCHDOG_MS;
    return setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO,
                      (const char *)&timeout, sizeof(timeout));
#else
    struct timeval timeout = { PEER_WATCHDOG_MS / 1000, 0 };
    return setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &timeout, sizeof(timeout));
#endif
}

static void shutdown_test_socket(int fd)
{
#ifdef _WIN32
    shutdown(fd, SD_BOTH);
#else
    shutdown(fd, SHUT_RDWR);
#endif
}

static void finish_test_writes(int fd)
{
#ifdef _WIN32
    shutdown(fd, SD_SEND);
#else
    shutdown(fd, SHUT_WR);
#endif
}

static freq_t setter_wire_value(const struct setter_case *test)
{
    return test->wire_requested ? test->wire_requested : test->requested;
}

static int setter_reply(struct setter_peer *peer, freq_t value)
{
    char reply[32];

    if (peer->test->vfo == RIG_VFO_NONE)
    {
        snprintf(reply, sizeof(reply), "FT%d;", (int)value);
    }
    else
    {
        char vfo = peer->test->vfo == RIG_VFO_B
                   || peer->test->vfo == RIG_VFO_SUB ? 'B' : 'A';
        snprintf(reply, sizeof(reply), "F%c%011lld;", vfo, (long long)value);
    }

    return write_all(peer->fd, reply, strlen(reply));
}

static int handle_setter_command(struct setter_peer *peer, const char *command)
{
    const struct setter_case *test = peer->test;
    char query[8];
    char setter[32];

    if (test->vfo == RIG_VFO_NONE)
    {
        snprintf(query, sizeof(query), "FT;");
        snprintf(setter, sizeof(setter), "FT%d;", (int)test->requested);
    }
    else
    {
        char vfo = test->vfo == RIG_VFO_B || test->vfo == RIG_VFO_SUB ? 'B' : 'A';
        snprintf(query, sizeof(query), "F%c;", vfo);
        snprintf(setter, sizeof(setter), "F%c%011lld;", vfo,
                 (long long)setter_wire_value(test));
    }

    if (strcmp(command, setter) == 0)
    {
        peer->setters++;

        if (test->behavior == SETTER_NOTIFICATION_ROLLBACK)
        {
            return setter_reply(peer, setter_wire_value(test));
        }

        return 0;
    }

    if (strcmp(command, "ID;") == 0)
    {
        peer->id_queries++;

        if (peer->id_queries == 1)
        {
            int i;

            for (i = 0; i < test->queued_notifications; i++)
            {
                if (write_all(peer->fd, "FB00014074000;", 14) != 0) { return -1; }
            }
        }

        if (peer->setters != 0)
        {
            peer->verification_queries++;

            if (test->verify_timeout) { return 0; }

            if (test->timeout_readback > 0
                    && peer->readbacks >= test->timeout_readback) { return 0; }

            if (test->retry_id && peer->verification_queries == 1) { return 0; }

            if (test->verify_error != NULL)
            {
                if (write_all(peer->fd, test->verify_error,
                              strlen(test->verify_error)) != 0) { return -1; }
            }
        }

        if (test->queued_error != NULL && peer->readbacks == 1
                && test->trailing_id_delay_ms)
        {
            hl_usleep(test->trailing_id_delay_ms * 1000);
        }

        if (write_all(peer->fd, "ID017;", 6) != 0) { return -1; }

        return test->post_marker_notification
               ? setter_reply(peer, setter_wire_value(test)) : 0;
    }

    if (strcmp(command, query) == 0)
    {
        freq_t value = test->initial;
        peer->queries++;

        if (test->behavior == SETTER_UNCHANGED_ROLLBACK && peer->queries > 1)
        {
            value = test->rollback;
        }

        if (peer->setters != 0)
        {
            peer->readbacks++;

            if (test->confirmation_deadline)
            {
                if (peer->readbacks == 2)
                {
                    __atomic_store_n(&second_confirmation_readback, 1,
                                     __ATOMIC_RELEASE);
                }
                else if (peer->readbacks == 1)
                {
                    __atomic_store_n(&confirmation_clock_ms,
                                     CONFIRMATION_CLOCK_START_MS + CONFIRMATION_READBACK_MS,
                                     __ATOMIC_RELAXED);
                }
            }

            if (test->readback_delay_ms)
            {
                hl_usleep(test->readback_delay_ms * 1000);
            }

            if (peer->readbacks == test->timeout_readback)
            {
                return test->partial_readback
                       ? write_all(peer->fd, "FA000", 5) : 0;
            }

            if (test->readback_error != NULL)
            {
                return write_all(peer->fd, test->readback_error,
                                 strlen(test->readback_error));
            }

            if (test->behavior == SETTER_ACCEPT
                    || (test->behavior == SETTER_DELAY && peer->readbacks > 1)
                    || (test->behavior == SETTER_READBACK_ROLLBACK
                        && peer->readbacks == 1)
                    || (test->behavior == SETTER_BARRIER_ROLLBACK
                        && peer->readbacks <= 2))
            {
                value = setter_wire_value(test);
            }

            if (test->behavior == SETTER_BARRIER_ROLLBACK && peer->readbacks == 2)
            {
                if (setter_reply(peer, value) != 0) { return -1; }

                return setter_reply(peer, test->initial);
            }

            if (test->queued_error != NULL && peer->readbacks == 1)
            {
                if (setter_reply(peer, value) != 0) { return -1; }

                return write_all(peer->fd, test->queued_error,
                                 strlen(test->queued_error));
            }
        }

        return setter_reply(peer, value);
    }

    if (strcmp(command, "FR;") == 0) { return write_all(peer->fd, "FR0;", 4); }

    if (strcmp(command, "FT;") == 0) { return write_all(peer->fd, "FT0;", 4); }

    if (strcmp(command, "TQ;") == 0) { return write_all(peer->fd, "TQ0;", 4); }

    fprintf(stderr, "%s: unexpected CAT command %s\n", test->name, command);
    return -1;
}

static void *run_setter_peer(void *arg)
{
    struct setter_peer *peer = arg;
    char command[64];

    int result;
    while ((result = read_command(peer->fd, command, sizeof(command))) == 0)
    {
        if (handle_setter_command(peer, command) != 0)
        {
            peer->status = 1;
            shutdown_test_socket(peer->fd);
            break;
        }
    }

    if (result < 0) { peer->status = 1; }
    return NULL;
}

static int run_setter_case(const struct setter_case *test)
{
    const freq_t untouched_b = 14074000;
    struct setter_peer peer = { .fd = -1, .test = test };
    struct rig_cache_routing_snapshot routing;
    int sockets[2];
    pthread_t thread;
    RIG *rig;
    freq_t cached = 0;
    freq_t cached_b = 0;
    int cache_age = 0;
    int cache_timeout;
    int retval;
    int failed = 0;
    vfo_t initial_current = test->current_vfo ? test->current_vfo : RIG_VFO_A;
    int expected_setters = test->expected_retval == -RIG_EINVAL
                           || test->initial == setter_wire_value(test) ? 0 : 1;
    freq_t expected_actual = test->behavior == SETTER_UNCHANGED_ROLLBACK
                             ? test->rollback : test->initial;
    freq_t expected_api = test->retained_api ? test->retained_api : expected_actual;

    if (open_k4_connection(sockets) != 0) { return 1; }

    peer.fd = sockets[1];
    rig = rig_init(RIG_MODEL_K4);

    if (rig == NULL)
    {
        close_test_socket(sockets[0]);
        close_test_socket(sockets[1]);
        return 1;
    }

    RIGPORT(rig)->fd = sockets[0];
    RIGPORT(rig)->type.rig = RIG_PORT_NETWORK;
    RIGPORT(rig)->timeout = SETTER_TIMEOUT_MS;
    RIGPORT(rig)->retry = test->retry_zero ? 0 : 1;
    STATE(rig)->comm_state = 1;
    STATE(rig)->twiddle_timeout = 0;
    STATE(rig)->vfo_comp = test->vfo_comp;
    STATE(rig)->lo_freq = test->lo_freq;
    rig_set_vfo_state(rig, initial_current,
                      initial_current == RIG_VFO_A ? RIG_VFO_B : RIG_VFO_A);
    rig_set_split_routing_state(rig, RIG_SPLIT_OFF, RIG_VFO_A, RIG_VFO_A);
    rig_set_cache_freq(rig, RIG_VFO_A, 28074000);
    rig_set_cache_freq(rig, RIG_VFO_B, untouched_b);

    if (test->vfo == RIG_VFO_NONE)
    {
        split_t initial = (split_t)(test->stale_cache ? test->requested : test->initial);
        rig_set_split_routing_state(rig, initial, RIG_VFO_A,
                                    initial ? RIG_VFO_B : RIG_VFO_A);
    }
    else
    {
        rig_set_cache_freq(rig, test->vfo,
                           test->stale_cache ? test->requested
                           : test->retained_api ? test->retained_api : test->initial);
    }

    if (pthread_create(&thread, NULL, run_setter_peer, &peer) != 0)
    {
        RIGPORT(rig)->fd = -1;
        rig_cleanup(rig);
        close_test_socket(sockets[0]);
        close_test_socket(sockets[1]);
        return 1;
    }

    if (test->confirmation_deadline)
    {
        confirmation_read_timeout_ms = 0;
        confirmation_read_past_deadline = 0;
        __atomic_store_n(&second_confirmation_readback, 0, __ATOMIC_RELAXED);
        __atomic_store_n(&confirmation_clock_ms, CONFIRMATION_CLOCK_START_MS,
                         __ATOMIC_RELAXED);
    }
    else if (!test->verify_timeout && !test->timeout_readback && !test->retry_id)
    {
        scripted_clock_ms = CONFIRMATION_CLOCK_START_MS;
    }

    if (test->vfo == RIG_VFO_NONE)
    {
        retval = rig_set_split_vfo(rig, RIG_VFO_A, (split_t)test->requested,
                                   test->split_tx_vfo ? test->split_tx_vfo
                                   : test->requested ? RIG_VFO_B : RIG_VFO_A);
    }
    else
    {
        retval = rig_set_freq(rig, test->vfo, test->requested);
    }

    rig_get_cache_routing_snapshot(rig, &routing);

    if (test->vfo == RIG_VFO_NONE)
    {
        split_t expected_split = (split_t)(retval == RIG_OK
                                           ? test->requested : expected_actual);
        split_t cached_split;
        vfo_t cached_tx;
        vfo_t expected_tx = expected_split ? RIG_VFO_B : RIG_VFO_A;
        rig_get_cache_freq(rig, RIG_VFO_B, &cached_b, NULL);
        rig_get_cache_split(rig, &cached_split, &cached_tx, &cache_age,
                            &cache_timeout);

        if (routing.split != expected_split || routing.rx_vfo != RIG_VFO_A
                || routing.tx_vfo != expected_tx || routing.split_vfo != expected_tx
                || cached_b != untouched_b)
        {
            fprintf(stderr, "%s: split/routing/B cache = %d/%d/%d/%d/%.0f\n",
                    test->name, routing.split, routing.rx_vfo, routing.tx_vfo,
                    routing.split_vfo, cached_b);
            failed = 1;
        }
    }
    else
    {
        rig_get_cache_freq(rig, test->vfo, &cached, &cache_age);
        cache_timeout = rig_get_cache_timeout_ms(rig, HAMLIB_CACHE_FREQ);

        if ((retval == RIG_OK && !test->vfo_comp && cached != test->requested)
                || (retval != RIG_OK && cache_age < cache_timeout))
        {
            fprintf(stderr, "%s: frequency cache = %.0f\n", test->name, cached);
            failed = 1;
        }

        if (retval != RIG_OK && STATE(rig)->current_freq == test->requested)
        {
            fprintf(stderr, "%s: requested current frequency survived failure\n",
                    test->name);
            failed = 1;
        }

        if (retval == -RIG_ERJCTED && test->verify_error == NULL
                && test->readback_error == NULL && test->queued_error == NULL)
        {
            freq_t observed = 0;
            int read_retval = rig_get_freq(rig, test->vfo, &observed);

            if (read_retval != RIG_OK || fabs(observed - expected_api) > 0.01)
            {
                fprintf(stderr, "%s: immediate get_freq returned %d/%.0f\n",
                        test->name, read_retval, observed);
                failed = 1;
            }
        }
    }

    if (retval != RIG_OK
            && (test->verify_error != NULL || test->readback_error != NULL
                || test->queued_error != NULL
                || test->verify_timeout
                || (test->timeout_readback && test->expected_retval == -RIG_ETIMEOUT))
            && cache_age < cache_timeout)
    {
        fprintf(stderr, "%s: failed operation left a fresh cache (%d ms)\n",
                test->name, cache_age);
        failed = 1;
    }

    if (routing.current_vfo != initial_current)
    {
        fprintf(stderr, "%s: current VFO changed to %d\n", test->name,
                routing.current_vfo);
        failed = 1;
    }

    if (test->getter_after_error)
    {
        freq_t observed = 0;
        int read_retval;
        rig_set_cache_freq(rig, test->vfo, 0);
        read_retval = rig_get_freq(rig, test->vfo, &observed);

        if (read_retval != test->getter_expected_retval
                || (read_retval == RIG_OK && observed != test->initial))
        {
            fprintf(stderr, "%s: getter after error returned %d/%.0f\n",
                    test->name, read_retval, observed);
            failed = 1;
        }
    }

    STATE(rig)->comm_state = 0;
    RIGPORT(rig)->fd = -1;
    rig_cleanup(rig);
    finish_test_writes(sockets[0]);
    pthread_join(thread, NULL);
    scripted_clock_ms = 0;
    __atomic_store_n(&confirmation_clock_ms, 0, __ATOMIC_RELAXED);
    close_test_socket(sockets[0]);
    close_test_socket(sockets[1]);

    if (retval != test->expected_retval || peer.status != 0
            || peer.setters != expected_setters
            || (expected_setters && peer.id_queries == 0)
            || ((test->verify_timeout || test->retry_id)
                && peer.verification_queries == 0)
            || (test->verify_timeout && peer.readbacks != 0)
            || peer.readbacks < test->timeout_readback
            || (test->confirmation_deadline && peer.readbacks != 2)
            || ((test->behavior == SETTER_DELAY
                 || test->behavior == SETTER_READBACK_ROLLBACK)
                && peer.readbacks < 3)
            || (test->retry_id && retval == RIG_OK))
    {
        fprintf(stderr, "%s: expected result/setters %d/%d, got %d/%d "
                "(ID=%d, post-setter ID=%d, readbacks=%d, peer=%d)\n",
                test->name, test->expected_retval, expected_setters, retval,
                peer.setters, peer.id_queries, peer.verification_queries,
                peer.readbacks, peer.status);
        failed = 1;
    }

    if (test->confirmation_deadline
            && confirmation_read_timeout_ms != SETTER_TIMEOUT_MS - CONFIRMATION_READBACK_MS)
    {
        fprintf(stderr, "%s: second readback got %d ms of the confirmation budget\n",
                test->name, confirmation_read_timeout_ms);
        failed = 1;
    }

    if (test->confirmation_deadline && confirmation_read_past_deadline)
    {
        fprintf(stderr, "%s: read continued past the confirmation deadline\n",
                test->name);
        failed = 1;
    }

    return failed;
}

enum recovery_reader
{
    RECOVERY_DEDICATED,
    RECOVERY_GENERIC,
    RECOVERY_RAW
};

struct recovery_peer
{
    int fd;
    enum recovery_reader reader;
    int generic_setter;
    const char *setter_rejection;
    int partial;
    struct reply_gate gate;
    int status;
};

static int expect_peer_command(int fd, const char *expected)
{
    char command[32];
    return read_command(fd, command, sizeof(command)) == 0
           && strcmp(command, expected) == 0 ? 0 : -1;
}

static void *run_recovery_peer(void *arg)
{
    struct recovery_peer *peer = arg;

    peer->status = 1;

    if (peer->generic_setter)
    {
        if (expect_peer_command(peer->fd, "MD1;") != 0) { return NULL; }
    }
    else
    {
        if (expect_peer_command(peer->fd, "ID;") != 0
                || write_all(peer->fd, "ID017;", 6) != 0
                || expect_peer_command(peer->fd, "FA;") != 0) { return NULL; }
    }

    if (expect_peer_command(peer->fd, "ID;") != 0) { return NULL; }

    if (peer->setter_rejection
            && (write_all(peer->fd, peer->setter_rejection,
                          strlen(peer->setter_rejection)) != 0
                || write_all(peer->fd, "ID017;", 6) != 0)) { return NULL; }

    if (peer->partial && write_all(peer->fd, "FA000", 5) != 0) { return NULL; }

    if (!peer->setter_rejection && hold_reply(&peer->gate, 1)) { return NULL; }

    /* The abandoned response must not satisfy the next operation. */
    const char *abandoned = peer->partial ? "28075000;ID017;"
                            : "FA00028075000;ID017;";

    if (!peer->setter_rejection
            && write_all(peer->fd, abandoned, strlen(abandoned)) != 0) { return NULL; }

    if (peer->reader == RECOVERY_DEDICATED)
    {
        if (expect_peer_command(peer->fd, "ID;") != 0
                || write_all(peer->fd, "FA00028075000;ID017;", 20) != 0)
        { return NULL; }
    }

    if (expect_peer_command(peer->fd, "FA;") != 0) { return NULL; }

    if (peer->reader != RECOVERY_RAW
            && expect_peer_command(peer->fd, "ID;") != 0)
    { return NULL; }

    const char *fresh = peer->reader != RECOVERY_RAW
                        ? "FA00028076000;ID017;" : "FA00028076000;";

    if (write_all(peer->fd, fresh, strlen(fresh)) == 0) { peer->status = 0; }

    return NULL;
}

static int run_recovery_case(enum recovery_reader reader, int partial,
                             int generic_setter, const char *setter_rejection)
{
    int sockets[2];
    pthread_t thread;
    RIG *rig;
    char reply[64] = {0};
    int first, second;
    struct recovery_peer peer =
    {
        .reader = reader, .partial = partial,
        .generic_setter = generic_setter, .setter_rejection = setter_rejection,
        .gate = REPLY_GATE_INIT
    };

    if (open_k4_connection(sockets) != 0) { return 1; }

    rig = rig_init(RIG_MODEL_K4);

    if (!rig)
    {
        close_test_socket(sockets[0]);
        close_test_socket(sockets[1]);
        return 1;
    }

    peer.fd = sockets[1];
    RIGPORT(rig)->fd = sockets[0];
    RIGPORT(rig)->rig = rig;
    RIGPORT(rig)->type.rig = RIG_PORT_NETWORK;
    RIGPORT(rig)->timeout = setter_rejection ? 1000 : 300;

    if (pthread_create(&thread, NULL, run_recovery_peer, &peer) != 0)
    {
        RIGPORT(rig)->fd = -1;
        rig_cleanup(rig);
        close_test_socket(sockets[0]);
        close_test_socket(sockets[1]);
        return 1;
    }

    scripted_clock_ms = CONFIRMATION_CLOCK_START_MS;
    if (!setter_rejection)
    {
        expect_read_timeout(&peer.gate, generic_setter ? "FA000"
                            : partial ? "ID017;FA000" : "ID017;");
    }
    first = generic_setter ? kenwood_transaction(rig, "MD1", NULL, 0)
            : kenwood_transaction_k4_read(rig, "FA", reply, sizeof(reply));
    int waited = !finish_read_timeout(&peer.gate);
    RIGPORT(rig)->timeout = PEER_WATCHDOG_MS;
    if (reader == RECOVERY_RAW)
    {
        second = rig_send_raw(rig, (const unsigned char *)"FA;", 3,
                              (unsigned char *)reply, sizeof(reply),
                              (unsigned char *)";");
    }
    else
    {
        second = reader == RECOVERY_GENERIC
                 ? kenwood_transaction(rig, "FA", reply, sizeof(reply))
                 : kenwood_transaction_k4_read(rig, "FA", reply, sizeof(reply));
    }
    finish_test_writes(sockets[0]);
    pthread_join(thread, NULL);
    close_test_socket(sockets[0]);
    close_test_socket(sockets[1]);
    RIGPORT(rig)->fd = -1;
    rig_cleanup(rig);
    scripted_clock_ms = 0;
    destroy_gate(&peer.gate);

    int expected_second = reader == RECOVERY_RAW ? 14 : RIG_OK;
    const char *expected_reply = reader == RECOVERY_RAW ? "FA00028076000;"
                                 : "FA00028076000";

    int expected_first = setter_rejection ? -RIG_ERJCTED : -RIG_ETIMEOUT;

    if (first != expected_first || second != expected_second
            || strcmp(reply, expected_reply) != 0 || peer.status != 0
            || (!setter_rejection && !waited))
    {
        fprintf(stderr, "recovery getter=%d setter=%d rejection=%s partial=%d: "
                "results %d/%d, reply=%s, peer=%d, waiting=%d\n", reader,
                generic_setter, setter_rejection ? setter_rejection : "none",
                partial, first, second, reply, peer.status, waited);
        return 1;
    }

    return 0;
}

static int run_failed_write_reset_case(int raw_write)
{
    static const char *commands[] = { "ID;", "FA;", "ID;", "TQ;", "RVM;", "ID;", "FA;", "ID;" };
    static const char *responses[] =
    {
        "ID017;", "FA00028076000;", "ID017;", "TQ0;",
        "RVM03.38;", "ID017;", "FA00028076000;", "ID017;"
    };
    struct peer_case peer = { .commands = commands, .responses = responses,
                              .count = 8, .status = -1 };
    RIG *rig = rig_init(RIG_MODEL_K4);
    struct kenwood_priv_data *priv;
    pthread_t thread;
    int sockets[2];
    int failed = 0;
    char reply[64] = {0};

    if (!rig) { return 1; }

    priv = STATE(rig)->priv;
    RIGPORT(rig)->fd = -1;
    RIGPORT(rig)->rig = rig;
    RIGPORT(rig)->type.rig = RIG_PORT_NETWORK;
    RIGPORT(rig)->timeout = 160;

    int write_result = raw_write
                       ? rig_send_raw(rig, (const unsigned char *)"ID;", 3,
                                      NULL, 0, NULL)
                       : kenwood_transaction_k4_set_once(rig, "FA00028075000");

    if (write_result >= RIG_OK || !priv->k4_stream_unusable) { failed = 1; }

    RIGPORT(rig)->type.rig = RIG_PORT_SERIAL;
    kenwood_k4_reset(rig);

    if (!priv->k4_stream_unusable
            || kenwood_transaction(rig, "FA", reply, sizeof(reply)) != -RIG_EIO)
    { failed = 1; }

    if (open_k4_connection(sockets) != 0)
    {
        rig_cleanup(rig);
        return 1;
    }

    peer.fd = sockets[1];
    RIGPORT(rig)->type.rig = RIG_PORT_NETWORK;
    RIGPORT(rig)->fd = sockets[0];
    RIGPORT(rig)->timeout = PEER_WATCHDOG_MS;

    if (rig_send_raw(rig, (const unsigned char *)"FA;", 3, NULL, 0, NULL)
            != -RIG_EIO) { failed = 1; }

    kenwood_k4_reset(rig);

    if (pthread_create(&thread, NULL, run_peer, &peer) != 0)
    {
        close_test_socket(sockets[0]);
        close_test_socket(sockets[1]);
        RIGPORT(rig)->fd = -1;
        rig_cleanup(rig);
        return 1;
    }

    scripted_clock_ms = CONFIRMATION_CLOCK_START_MS;
    if (kenwood_transaction_k4_read(rig, "FA", reply, sizeof(reply)) != RIG_OK
            || strcmp(reply, "FA00028076000") != 0) { failed = 1; }

    STATE(rig)->comm_state = 1;

    if (rig_send_raw(rig, (const unsigned char *)"TQ;", 3,
                     (unsigned char *)reply, sizeof(reply),
                     (unsigned char *)";") != 4
            || memcmp(reply, "TQ0;", 4) != 0) { failed = 1; }

    if (kenwood_transaction(rig, "FA", reply, sizeof(reply)) != RIG_OK
            || strcmp(reply, "FA00028076000") != 0) { failed = 1; }

    scripted_clock_ms = 0;
    STATE(rig)->comm_state = 0;

    finish_test_writes(sockets[0]);
    pthread_join(thread, NULL);
    close_test_socket(sockets[0]);
    close_test_socket(sockets[1]);
    RIGPORT(rig)->fd = -1;
    rig_cleanup(rig);

    if (failed || peer.status != 0)
    {
        fprintf(stderr, "failed-write reset: failed=%d, peer=%d\n", failed, peer.status);
        return 1;
    }

    return 0;
}


struct raw_exchange_case
{
    const char *name;
    const char *command;
    const char *response;
    const char *late_response;
    int capacity;
    int expected;
    const char *marker;
    int in_place;
    int partial_marker;
    int raw_ids;
};

struct raw_exchange_peer
{
    int fd;
    const struct raw_exchange_case *test;
    struct reply_gate gate;
    int status;
};

static void *run_raw_exchange_peer(void *arg)
{
    struct raw_exchange_peer *peer = arg;
    const struct raw_exchange_case *test = peer->test;
    char byte;

    if (hold_reply(&peer->gate, 1)) { return NULL; }

    for (size_t i = 0; i < strlen(test->command); i++)
    {
        if (read_test_socket(peer->fd, &byte, 1) != 1
                || byte != test->command[i]) { return NULL; }
    }

    if (test->response
            && write_all(peer->fd, test->response, strlen(test->response)) != 0)
    { return NULL; }

    if (hold_reply(&peer->gate, 2)) { return NULL; }

    if (test->late_response
            && write_all(peer->fd, test->late_response,
                         strlen(test->late_response)) != 0) { return NULL; }

    if (test->marker)
    {
        const int id_marker = strcmp(test->marker, "ID;") == 0;
        const char *boundary = id_marker ? "RVM03.38;ID017;" :
                               strcmp(test->marker, "RVM;") == 0 ? "ID017;RVM03.38;" :
                               "ID017;RVD01.47;";

        if (test->raw_ids)
        {
            if (expect_peer_command(peer->fd, "RVM;") != 0
                    || write_all(peer->fd, "RVM03.38;", 9) != 0) { return NULL; }
            for (int i = 0; i <= test->raw_ids; i++)
            {
                if (expect_peer_command(peer->fd, "ID;") != 0
                        || write_all(peer->fd, "ID017;", 6) != 0) { return NULL; }
            }
            boundary = "RVM03.38;";
        }
        else if (expect_peer_command(peer->fd, id_marker ? "RVM;" : "ID;") != 0)
        { return NULL; }

        if (expect_peer_command(peer->fd, test->marker) != 0) { return NULL; }
        if (test->partial_marker)
        {
            size_t prefix = strlen(boundary) - 2;
            if (write_all(peer->fd, boundary, prefix) != 0) { return NULL; }
            if (hold_reply(&peer->gate, 3)) { return NULL; }
            boundary += prefix;
        }
        if (write_all(peer->fd, boundary, strlen(boundary)) != 0) { return NULL; }
        if (expect_peer_command(peer->fd, "TQ;") != 0
                || expect_peer_command(peer->fd, "ID;") != 0
                || write_all(peer->fd, "TQ0;ID017;", 10) != 0) { return NULL; }
    }

    /* EOF proves blocked calls sent nothing after the raw exchange. */
    if (read_test_socket(peer->fd, &byte, 1) == 0) { peer->status = 0; }

    return NULL;
}

static int run_raw_exchange_case(const struct raw_exchange_case *test)
{
    int sockets[2];
    pthread_t thread;
    int failed = 0;
    unsigned char reply[64] = {0};
    ptt_t ptt = RIG_PTT_ON;
    freq_t frequency = 0;
    struct raw_exchange_peer peer =
    {
        .test = test, .status = -1,
        .gate = REPLY_GATE_INIT
    };
    RIG *rig = rig_init(RIG_MODEL_K4);

    if (!rig) { return 1; }

    if (open_k4_connection(sockets) != 0) { rig_cleanup(rig); return 1; }

    peer.fd = sockets[1];
    RIGPORT(rig)->fd = sockets[0];
    RIGPORT(rig)->rig = rig;
    RIGPORT(rig)->type.rig = RIG_PORT_NETWORK;
    /* The initial raw read uses the generic socket path outside the CAT clock. */
    RIGPORT(rig)->timeout = test->expected == -RIG_ETIMEOUT ? 1500 : PEER_WATCHDOG_MS;
    RIGPORT(rig)->retry = 0;
    STATE(rig)->comm_state = 1;
    STATE(rig)->twiddle_timeout = 0;
    rig_set_vfo_state(rig, RIG_VFO_A, RIG_VFO_B);
    rig_invalidate_cache(rig);
    struct kenwood_priv_data *priv = STATE(rig)->priv;

    if (pthread_create(&thread, NULL, run_raw_exchange_peer, &peer) != 0)
    {
        close_test_socket(sockets[0]);
        close_test_socket(sockets[1]);
        RIGPORT(rig)->fd = -1;
        STATE(rig)->comm_state = 0;
        rig_cleanup(rig);
        return 1;
    }

    pthread_mutex_lock(&peer.gate.mutex);
    if (wait_for_stage(&peer.gate, &peer.gate.waiting, 1)) { failed = 1; }
    pthread_mutex_unlock(&peer.gate.mutex);
    release_reply(&peer.gate, 1);
    scripted_clock_ms = CONFIRMATION_CLOCK_START_MS;

    /* Rejected arguments must not create a raw exchange or poison the stream. */
    if (rig_send_raw(rig, (const unsigned char *)"ID;", 3, reply, 0,
                     (unsigned char *)";") != -RIG_EINVAL
            || priv->k4_stream_unusable) { failed = 1; }

    const unsigned char *request = (const unsigned char *)test->command;
    if (test->in_place)
    {
        memcpy(reply, request, strlen(test->command));
        request = reply;
    }

    int first = rig_send_raw(rig, request, strlen(test->command),
                             test->capacity ? reply : NULL, test->capacity,
                             (unsigned char *)";");

    if (first != test->expected) { failed = 1; }

    if (first > 0 && memcmp(reply, test->response, first) != 0) { failed = 1; }

    pthread_mutex_lock(&peer.gate.mutex);
    if (test->expected == -RIG_ETIMEOUT && peer.gate.waiting != 2) { failed = 1; }
    pthread_mutex_unlock(&peer.gate.mutex);
    release_reply(&peer.gate, 2);
    if (test->partial_marker)
    {
        RIGPORT(rig)->timeout = 300;
        expect_read_timeout(&peer.gate, "ID017;RVM03.3");
        if (rig_send_raw(rig, (const unsigned char *)"MD;", 3, reply, sizeof(reply),
                         (unsigned char *)";") != -RIG_ETIMEOUT
                || priv->k4_frame_length != strlen("RVM03.3")) { failed = 1; }
        if (finish_read_timeout(&peer.gate)) { failed = 1; }
    }
    RIGPORT(rig)->timeout = 1000;
    int second = rig_get_ptt(rig, RIG_VFO_A, &ptt);

    if (test->marker)
    {
        if (second != RIG_OK || ptt != RIG_PTT_OFF) { failed = 1; }
    }
    else
    {
        if (second != -RIG_EIO
                || rig_get_freq(rig, RIG_VFO_A, &frequency) != -RIG_EIO
                || rig_send_raw(rig, (const unsigned char *)"ID;", 3,
                                reply, sizeof(reply), (unsigned char *)";")
                != -RIG_EIO) { failed = 1; }

        RIGPORT(rig)->type.rig = RIG_PORT_SERIAL;
        kenwood_k4_reset(rig);

        if (!priv->k4_stream_unusable) { failed = 1; }

        RIGPORT(rig)->type.rig = RIG_PORT_NETWORK;
    }

    finish_test_writes(sockets[0]);
    pthread_join(thread, NULL);
    close_test_socket(sockets[0]);
    close_test_socket(sockets[1]);
    RIGPORT(rig)->fd = -1;
    STATE(rig)->comm_state = 0;
    rig_cleanup(rig);
    scripted_clock_ms = 0;
    destroy_gate(&peer.gate);

    if (failed || peer.status != 0)
    {
        fprintf(stderr, "%s: raw=%d query=%d failed=%d peer=%d\n",
                test->name, first, second, failed, peer.status);
        return 1;
    }

    return 0;
}

static int run_raw_exchange_cases(void)
{
    char long_tail[KENWOOD_MAX_BUF_LEN + sizeof("ID017;TQ1;")];
    memset(long_tail, 'X', KENWOOD_MAX_BUF_LEN);
    strcpy(long_tail + KENWOOD_MAX_BUF_LEN, "ID017;TQ1;");

    const struct raw_exchange_case cases[] =
    {
        { "raw-read-only", "", "AI0;", NULL, 64, 4, "ID;" },
        { "raw-oversize-tail", "IF;", "IF", long_tail, 64, -RIG_ETIMEOUT, "ID;" },
        { "raw-id-timeout", "ID;", NULL, "ID017;", 64, -RIG_ETIMEOUT, "RVM;" },
        { "raw-id-partial", "ID;", "ID", "017;", 64, -RIG_ETIMEOUT, "RVM;" },
        { "raw-id-write-only", "ID;", NULL, "ID017;", 0, RIG_OK, "RVM;" },
        { "raw-compound-id", "ID;ID;", "ID017;", "ID017;TQ1;", 64, 6, "RVM;" },
        { "raw-compound-version", "ID;RVM;", "ID017;", "RVM03.38;", 64, 6, "RVD;" },
        { "raw-all-markers", "ID;RVM;RVD;", "TQ0;", "ID017;RVM03.38;RVD01.47;", 64, 4,
          "RVM;", .raw_ids = 1 },
        { "raw-all-markers-repeated-id", "ID;ID;RV;", "TQ0;",
          "ID017;ID017;RVM03.38;RVD01.47;TQ1;", 64, 4, "RVM;", .raw_ids = 2 },
        { "raw-capacity", "ID;", "ID017;", NULL, 4, -RIG_EINVAL, "RVM;" },
        { "raw-malformed-id", "ID;", "ID019;", NULL, 64, 6, "RVM;" },
        { "raw-partial-tail-matches-marker", "IF;", "IF", "ID017;TQ1;", 64, -RIG_ETIMEOUT, "ID;" },
        { "raw-command-rejected", "MD8;", "?;", NULL, 64, 2, "ID;" },
        { "raw-wrong-prefix", "TQ;", "FT1;", "TQ1;", 64, 4, "ID;" },
        { "raw-malformed-boolean", "TQ;", "TQ2;", NULL, 64, 4, "ID;" },
        { "raw-malformed-frequency", "FA;", "FA00028X75000;", NULL, 64, 14, "ID;" },
        { "raw-ai-query", "AI;", "AI0;", NULL, 64, 4, "ID;" },
        { "raw-mode-query", "MD;", "MD6;", NULL, 64, 4, "ID;" },
        { "raw-sub-mode-query", "MD$;", "MD$2;", NULL, 64, 5, "ID;" },
        { "raw-setter-write-only", "AI0;", NULL, NULL, 0, RIG_OK, "ID;" },
        { "raw-compound-query", "MD;TQ;", "MD6;", "TQ1;", 64, 4, "ID;" },
        { "raw-partial-marker", "ID;", "ID017;", NULL, 64, 6, "RVM;", 0, 1 },
        { "raw-id-in-place", "ID;", "ID017;", NULL, 64, 6, "RVM;", 1 },
        { "raw-fa-complete", "FA;", "FA00028075000;", NULL, 64, 14, "ID;" },
        { "raw-fb-complete", "FB;", "FB00014074000;", NULL, 64, 14, "ID;" },
        { "raw-ft-complete", "FT;", "FT1;", NULL, 64, 4, "ID;" },
        { "raw-tq-complete", "TQ;", "TQ1;", NULL, 64, 4, "ID;" },
        { "raw-unterminated", "FA", NULL, NULL, 0, RIG_OK, NULL }
    };

    for (size_t i = 0; i < sizeof(cases) / sizeof(cases[0]); i++)
    {
        if (run_raw_exchange_case(&cases[i]) != 0) { return 1; }
    }

    return run_failed_write_reset_case(1);
}


struct query_failure_case
{
    const char *name;
    const char *reply;
    int partial;
    int backlog;
    int missing_marker;
    int transmit;
    int expected;
};

struct query_failure_peer
{
    int fd;
    const struct query_failure_case *test;
    int queries;
    int markers;
    int rx;
    int tx;
    int setters;
    int failed;
    struct reply_gate gate;
    freq_t frequency;
};

static int query_failure_command(struct query_failure_peer *peer, const char *command)
{
    const struct query_failure_case *test = peer->test;

    if (strcmp(command, "TQ;") == 0)
    {
        peer->queries++;
        if (peer->queries > 1) { return write_all(peer->fd, "TQ0;", 4); }
        if (test->partial) { return write_all(peer->fd, "TQ", 2); }
        return test->reply ? write_all(peer->fd, test->reply, strlen(test->reply)) : 0;
    }

    if (strcmp(command, "ID;") == 0)
    {
        peer->markers++;
        if (peer->queries == 1)
        {
            for (int i = 0; i < test->backlog; i++)
            {
                if (write_all(peer->fd, "FB00014074000;", 14) != 0) { return -1; }
            }

            if (!test->reply && !test->backlog)
            {
                if (hold_reply(&peer->gate, 1)) { return -1; }

                if (test->missing_marker) { return 0; }
                const char *stale = test->partial ? "1;" : "TQ1;";
                if (write_all(peer->fd, stale, strlen(stale)) != 0) { return -1; }
            }
        }
        return write_all(peer->fd, "ID017;", 6);
    }

    if (strcmp(command, "TX;") == 0) { peer->tx++; return 0; }
    if (strcmp(command, "RX;") == 0) { peer->rx++; return 0; }

    if (strcmp(command, "FA;") == 0)
    {
        char reply[32];
        snprintf(reply, sizeof(reply), "FA%011lld;", (long long)peer->frequency);
        return write_all(peer->fd, reply, strlen(reply));
    }

    if (strcmp(command, "FA00007075000;") == 0)
    { peer->setters++; peer->frequency = 7075000; return 0; }

    return -1;
}

static void *run_query_failure_peer(void *arg)
{
    struct query_failure_peer *peer = arg;
    char command[64];


    int result;
    while ((result = read_command(peer->fd, command, sizeof(command))) == 0)
    {
        if (query_failure_command(peer, command) != 0)
        {
            fprintf(stderr, "%s: unexpected query command %s\n", peer->test->name, command);
            peer->failed = 1;
            shutdown_test_socket(peer->fd);
            break;
        }
    }
    if (result < 0) { peer->failed = 1; }
    return NULL;
}

static int run_query_failure_case(const struct query_failure_case *test, int serial)
{
    int sockets[2];
    pthread_t thread;
    int failed = 0;
    ptt_t ptt = RIG_PTT_ON;
    struct query_failure_peer peer =
    {
        .test = test, .frequency = 7074000,
        .gate = REPLY_GATE_INIT
    };
    RIG *rig = rig_init(RIG_MODEL_K4);

    if (!rig) { return 1; }
    if (open_k4_connection(sockets) != 0) { rig_cleanup(rig); return 1; }
    peer.fd = sockets[1];
    RIGPORT(rig)->fd = sockets[0];
    RIGPORT(rig)->type.rig = serial ? RIG_PORT_SERIAL : RIG_PORT_NETWORK;
    /* Budget for the frame limit and for draining the remaining reports on retry. */
    RIGPORT(rig)->timeout = test->backlog ? test->backlog * SCRIPT_FRAME_MS
                            : (test->expected == -RIG_ETIMEOUT ? 300 : 1000);
    RIGPORT(rig)->retry = 0;
    STATE(rig)->comm_state = 1;
    STATE(rig)->twiddle_timeout = 0;
    rig_set_vfo_state(rig, RIG_VFO_A, RIG_VFO_B);
    rig_set_split_routing_state(rig, RIG_SPLIT_OFF, RIG_VFO_A, RIG_VFO_A);
    rig_invalidate_cache(rig);

    if (pthread_create(&thread, NULL, run_query_failure_peer, &peer) != 0)
    {
        close_test_socket(sockets[0]);
        close_test_socket(sockets[1]);
        RIGPORT(rig)->fd = -1;
        rig_cleanup(rig);
        return 1;
    }

    scripted_clock_ms = CONFIRMATION_CLOCK_START_MS;
    if (test->expected == -RIG_ETIMEOUT)
    {
        expect_read_timeout(&peer.gate, test->transmit ? "ID017;ID017;" : test->partial ? "TQ" : "");
    }
    int first = test->transmit ? rig_set_ptt(rig, RIG_VFO_A, RIG_PTT_ON)
                : rig_get_ptt(rig, RIG_VFO_A, &ptt);
    struct kenwood_priv_data *priv = STATE(rig)->priv;
    if (first != test->expected || priv->k4_stream_unusable) { failed = 1; }

    if (finish_read_timeout(&peer.gate)) { failed = 1; }
    if (test->missing_marker) { scripted_clock_ms = 0; }
    else if (!test->backlog) { RIGPORT(rig)->timeout = 1000; }
    int second = rig_get_ptt(rig, RIG_VFO_A, &ptt);
    int set_frequency = RIG_OK;
    int stop_transmit = RIG_OK;
    if (test->missing_marker)
    {
        if (second != -RIG_ETIMEOUT || !priv->k4_marker_pending) { failed = 1; }
    }
    else
    {
        if (second != RIG_OK || ptt != RIG_PTT_OFF || priv->k4_marker_pending)
        { failed = 1; }
        RIGPORT(rig)->timeout = 1000;
        set_frequency = rig_set_freq(rig, RIG_VFO_A, 7075000);
        if (test->transmit) { stop_transmit = rig_set_ptt(rig, RIG_VFO_A, RIG_PTT_OFF); }
        if (set_frequency != RIG_OK || stop_transmit != RIG_OK) { failed = 1; }
    }

    finish_test_writes(sockets[0]);
    pthread_join(thread, NULL);
    close_test_socket(sockets[0]);
    close_test_socket(sockets[1]);
    RIGPORT(rig)->fd = -1;
    STATE(rig)->comm_state = 0;
    rig_cleanup(rig);
    scripted_clock_ms = 0;
    destroy_gate(&peer.gate);

    if (!test->missing_marker && peer.queries != 2 + test->transmit) { failed = 1; }
    if (test->missing_marker && (peer.queries != 1 || peer.markers != 1)) { failed = 1; }
    if (!test->missing_marker && peer.setters != 1) { failed = 1; }
    if (peer.tx != test->transmit || peer.rx != test->transmit) { failed = 1; }
    if (failed || peer.failed)
    {
        fprintf(stderr, "%s serial=%d: results %d/%d/%d/%d, queries=%d markers=%d "
                "TX/RX=%d/%d setters=%d peer=%d\n", test->name, serial,
                first, second, set_frequency, stop_transmit, peer.queries,
                peer.markers, peer.tx, peer.rx, peer.setters, peer.failed);
        return 1;
    }
    return 0;
}

static int run_query_contract_case(int power_retry)
{
    static const char *commands[] =
    {
        "ID;", "ID;", "KY;", "ID;", "MD$;", "ID;", "BW$;", "ID;",
        "RVM;", "ID;", "MD;", "ID;", "ER;", "ID;", "ER;", "ID;", "IF;", "ID;"
    };
    static const char *responses[] =
    {
        "ID017;", "ID017;", "KY0;", "ID017;", "MD$6;MD1;", "ID017;",
        "BW$0482;BW0240;", "ID017;", "RVM04.00;RVA01.00;", "ID017;",
        "MD2;MD$6;", "ID017;", "ER0;", "ID017;", "ER1;", "ID017;",
        "IF00007074000;", "ID017;"
    };
    static const char *power_commands[] = { "PS;", "ID;", "PS;", "ID;" };
    static const char *power_responses[] = { NULL, "PS0;ID017;", "PS1;", "ID017;" };
    struct reply_gate power_gate = REPLY_GATE_INIT;
    static const struct
    {
        const char *command;
        size_t capacity;
        const char *expected;
    } calls[] =
    {
        { "ID", 64, "ID017" }, { "ID;", 64, "ID017" },
        { "KY;", 4, "KY0" }, { "MD$", 64, "MD$6" },
        { "BW$\r", 64, "BW$0482" }, { "RVM", 4, "RVM" },
        { "MD", 64, "MD2" }, { "ER", 64, "ER0" }, { "ER", 64, "ER1" },
        { "IF", 4, "IF0" }, { "IF;", 64, "IF00007074000" }
    };
    struct peer_case peer =
    {
        .commands = power_retry ? power_commands : commands,
        .responses = power_retry ? power_responses : responses,
        .count = power_retry ? 4 : sizeof(commands) / sizeof(commands[0]),
        .gate = power_retry ? &power_gate : NULL, .hold_at = 1,
        .status = -1
    };
    int sockets[2];
    pthread_t thread;
    int failed = 0;
    char reply[64];
    RIG *rig = rig_init(RIG_MODEL_K4);

    if (!rig) { return 1; }
    if (open_k4_connection(sockets) != 0) { rig_cleanup(rig); return 1; }
    peer.fd = sockets[1];
    RIGPORT(rig)->fd = sockets[0];
    RIGPORT(rig)->type.rig = RIG_PORT_NETWORK;
    RIGPORT(rig)->timeout = 2000;
    RIGPORT(rig)->retry = 0;
    struct kenwood_priv_data *priv = STATE(rig)->priv;

    if (pthread_create(&thread, NULL, run_peer, &peer) != 0)
    {
        close_test_socket(sockets[0]);
        close_test_socket(sockets[1]);
        RIGPORT(rig)->fd = -1;
        rig_cleanup(rig);
        return 1;
    }

    if (power_retry)
    {
        powerstat_t power = RIG_POWER_OFF;
        priv->has_ps = 1;
        power_gate.release_on_timeout = 1;
        scripted_clock_ms = CONFIRMATION_CLOCK_START_MS;
        expect_read_timeout(&power_gate, "");
        if (kenwood_get_powerstat(rig, &power) != RIG_OK || power != RIG_POWER_ON)
        { failed = 1; }
        if (finish_read_timeout(&power_gate)) { failed = 1; }
    }
    else
    {
        scripted_clock_ms = CONFIRMATION_CLOCK_START_MS;
        const char *invalid[] = { NULL, "", "FA;FB", "FA;\r" };
        for (size_t i = 0; i < sizeof(invalid) / sizeof(invalid[0]); i++)
        {
            if (kenwood_transaction(rig, invalid[i], reply, sizeof(reply)) != -RIG_EINVAL
                    || priv->k4_stream_unusable || priv->k4_marker_pending)
            { failed = 1; }
        }
        if (kenwood_transaction(rig, "FA", NULL, sizeof(reply)) != -RIG_EINVAL
                || priv->k4_stream_unusable || priv->k4_marker_pending)
        { failed = 1; }
        fresh_if_cache = &priv->cache_start;
        for (size_t i = 0; i < sizeof(calls) / sizeof(calls[0]); i++)
        {
            memset(reply, 'X', sizeof(reply));
            int retval = kenwood_transaction(rig, calls[i].command, reply, calls[i].capacity);
            if (retval != RIG_OK || strncmp(reply, calls[i].expected, calls[i].capacity) != 0
                    || reply[strlen(calls[i].expected)] != '\0')
            {
                fprintf(stderr, "query contract %s: retval=%d reply=%.63s\n",
                        calls[i].command, retval, reply);
                failed = 1;
            }
        }
    }

    fresh_if_cache = NULL;
    close_scripted_peer(sockets, thread);
    RIGPORT(rig)->fd = -1;
    rig_cleanup(rig);
    destroy_gate(&power_gate);
    if (failed || peer.status != 0)
    {
        fprintf(stderr, "query contracts power=%d: failed=%d peer=%d\n",
                power_retry, failed, peer.status);
        return 1;
    }

    return 0;
}

static RIG *open_k4_fixture(int sockets[2], pthread_t *thread,
                            void *(*run)(void *), void *data, int *peer_fd)
{
    RIG *rig = rig_init(RIG_MODEL_K4);

    if (!rig) { return NULL; }

    if (open_k4_connection(sockets) != 0)
    {
        rig_cleanup(rig);
        return NULL;
    }

    *peer_fd = sockets[1];

    if (pthread_create(thread, NULL, run, data))
    {
        close_test_socket(sockets[0]);
        close_test_socket(sockets[1]);
        rig_cleanup(rig);
        return NULL;
    }

    struct kenwood_priv_data *priv = STATE(rig)->priv;

    priv->is_k4 = true;
    STATE(rig)->comm_state = 1;
    RIGPORT(rig)->fd = sockets[0];
    RIGPORT(rig)->type.rig = RIG_PORT_NETWORK;
    RIGPORT(rig)->timeout = 500;
    RIGPORT(rig)->retry = 0;
    rig_set_current_vfo_state(rig, RIG_VFO_A);
    rig_set_cache_timeout_ms(rig, HAMLIB_CACHE_ALL, 0);
    scripted_clock_ms = CONFIRMATION_CLOCK_START_MS;
    return rig;
}

static void close_k4_fixture(RIG *rig, const int sockets[2], pthread_t thread)
{
    close_scripted_peer(sockets, thread);
    RIGPORT(rig)->fd = -1;
    STATE(rig)->comm_state = 0;
    rig_cleanup(rig);
}

struct split_mode_peer
{
    int fd;
    split_t split;
    char md_b, dt_b, wanted_md, wanted_dt;
    unsigned width_b;
    unsigned mode_sets, data_sets, width_sets, split_sets;
    int failed;
};

static void *run_split_mode_peer(void *arg)
{
    struct split_mode_peer *peer = arg;
    char cmd[32];

    int result;
    while ((result = read_command(peer->fd, cmd, sizeof(cmd))) == 0)
    {
        char response[16] = "";

        if (!strcmp(cmd, "ID;")) { strcpy(response, "ID017;"); }
        else if (!strcmp(cmd, "FR;")) { strcpy(response, "FR0;"); }
        else if (!strcmp(cmd, "TQ;")) { strcpy(response, "TQ0;"); }
        else if (!strcmp(cmd, "FT;")) { snprintf(response, sizeof(response), "FT%d;", peer->split); }
        else if (!strcmp(cmd, "MD;")) { strcpy(response, "MD6;"); }
        else if (!strcmp(cmd, "DT;")) { strcpy(response, "DT1;"); }
        else if (!strcmp(cmd, "BW;")) { strcpy(response, "BW0270;"); }
        else if (!strcmp(cmd, "MD$;")) { snprintf(response, sizeof(response), "MD$%c;", peer->md_b); }
        else if (!strcmp(cmd, "DT$;")) { snprintf(response, sizeof(response), "DT$%c;", peer->dt_b); }
        else if (!strcmp(cmd, "BW$;")) { snprintf(response, sizeof(response), "BW$%04u;", peer->width_b); }
        else if (strlen(cmd) == 5 && !strncmp(cmd, "MD$", 3)
                 && cmd[3] == peer->wanted_md)
        {
            peer->md_b = cmd[3];
            peer->split = RIG_SPLIT_OFF;
            ++peer->mode_sets;
        }
        else if (strlen(cmd) == 5 && !strncmp(cmd, "DT$", 3)
                 && cmd[3] == peer->wanted_dt)
        {
            peer->dt_b = cmd[3];
            ++peer->data_sets;
        }
        else if (!strcmp(cmd, "BW$0240;"))
        {
            peer->width_b = 240;
            ++peer->width_sets;
        }
        else if (!strcmp(cmd, "FT1;"))
        {
            peer->split = RIG_SPLIT_ON;
            ++peer->split_sets;
        }
        else
        {
            fprintf(stderr, "K4 split-mode-only unexpected command %s\n", cmd);
            peer->failed = 1;
            shutdown_test_socket(peer->fd);
            break;
        }

        if (response[0] && write_all(peer->fd, response, strlen(response)))
        {
            peer->failed = 1;
            break;
        }
    }

    if (result < 0) { peer->failed = 1; }
    return NULL;
}

static int test_k4_b_mode(split_t initial, bool named)
{
    const bool splitting = initial == RIG_SPLIT_ON;
    const rmode_t wanted_mode = splitting ? RIG_MODE_RTTYR : RIG_MODE_PKTUSB;
    const pbwidth_t wanted_width = splitting ? 2400 : RIG_PASSBAND_NOCHANGE;
    const pbwidth_t expected_width = splitting ? 2400 : 2800;
    struct split_mode_peer peer =
    {
        .split = initial,
        .md_b = '6',
        .dt_b = splitting ? '0' : '2',
        .wanted_md = splitting ? '9' : '6',
        .wanted_dt = splitting ? '2' : '0',
        .width_b = 280
    };
    int sockets[2];
    pthread_t thread;
    RIG *rig = open_k4_fixture(sockets, &thread, run_split_mode_peer, &peer,
                               &peer.fd);

    if (!rig) { return 1; }

    split_t split = RIG_SPLIT_OFF;
    vfo_t tx_vfo = RIG_VFO_NONE;
    rmode_t mode_a = RIG_MODE_NONE, mode_b = RIG_MODE_NONE;
    pbwidth_t width_a = 0, width_b = 0;
    struct kenwood_priv_data *priv = STATE(rig)->priv;
    priv->split = initial;
    int rejected = named ? rig_set_mode(rig, RIG_VFO_B, RIG_MODE_PSK, 2400)
                   : rig_set_split_mode(rig, RIG_VFO_B, RIG_MODE_PSK, 2400);
    int rc = named ? rig_set_mode(rig, RIG_VFO_B, wanted_mode, wanted_width)
             : rig_set_split_mode(rig, RIG_VFO_B, wanted_mode, wanted_width);
    int failed = rejected != -RIG_EINVAL || rc != RIG_OK
                 || rig_get_mode(rig, RIG_VFO_A, &mode_a, &width_a) != RIG_OK
                 || rig_get_mode(rig, RIG_VFO_B, &mode_b, &width_b) != RIG_OK
                 || mode_a != RIG_MODE_PKTLSB || width_a != 2700
                 || mode_b != wanted_mode || width_b != expected_width
                 || rig_get_split_vfo(rig, RIG_VFO_A, &split, &tx_vfo) != RIG_OK
                 || split != initial || tx_vfo != (splitting ? RIG_VFO_B : RIG_VFO_A);

    close_k4_fixture(rig, sockets, thread);

    if (failed || peer.failed || peer.mode_sets != 1 || peer.data_sets != 1
            || peer.width_sets != splitting || peer.split_sets != splitting
            || peer.md_b != peer.wanted_md || peer.dt_b != peer.wanted_dt)
    {
        fprintf(stderr,
                "K4 VFO B mode named=%d initial=%d rc=%d A=%s/%ld B=%s/%ld final=%d\n",
                named, initial, rc, rig_strrmode(mode_a), width_a, rig_strrmode(mode_b), width_b,
                split);
        return 1;
    }

    return 0;
}

static int test_k4_receiver_functions(void)
{
    static const char *const commands[] =
    {
        "ID;", "AG;", "ID;",
        "ID;", "AG;", "ID;", "AG0;", "ID;", "ID;", "AG;", "ID;",
        "ID;", "AG;", "ID;",
        "ID;", "AG;", "ID;", "AG/;", "ID;", "ID;", "AG;", "ID;",
        "ID;", "AG;", "ID;",
        "ID;", "BL;", "ID;",
        "ID;", "BL;", "ID;", "ID;", "AG$;", "ID;", "AG$/;", "ID;"
    };
    static const char *const responses[] =
    {
        "ID017;", "AG025;", "ID017;",
        "ID017;", "AG025;", "ID017;", NULL, "ID017;", "ID017;", "AG000;", "ID017;",
        "ID017;", "AG000;", "ID017;",
        "ID017;", "AG000;", "ID017;", NULL, "ID017;", "ID017;", "AG025;", "ID017;",
        "ID017;", "AG025;", "ID017;",
        "ID017;", "BL1+00;", "ID017;",
        "ID017;", "BL0+00;", "ID017;", "ID017;", "AG$000;", "ID017;", NULL, NULL
    };
    struct reply_gate mute_gate = REPLY_GATE_INIT;
    struct peer_case peer =
    {
        .commands = commands, .responses = responses,
        .count = sizeof(commands) / sizeof(commands[0]),
        .gate = &mute_gate, .hold_at = sizeof(commands) / sizeof(commands[0]) - 1,
        .check_eof = true
    };
    int sockets[2];
    pthread_t thread;
    RIG *rig = open_k4_fixture(sockets, &thread, run_peer, &peer, &peer.fd);

    if (!rig) { return 1; }

    int failed = rig_set_func(rig, RIG_VFO_MAIN, RIG_FUNC_MUTE, 0) != RIG_OK
                 || rig_set_func(rig, RIG_VFO_A, RIG_FUNC_MUTE, 1) != RIG_OK
                 || rig_set_func(rig, RIG_VFO_A, RIG_FUNC_MUTE, 1) != RIG_OK
                 || rig_set_func(rig, RIG_VFO_CURR, RIG_FUNC_MUTE, 0) != RIG_OK
                 || rig_set_func(rig, RIG_VFO_CURR, RIG_FUNC_MUTE, 0) != RIG_OK
                 || rig_set_func(rig, RIG_VFO_SUB, RIG_FUNC_MUTE, 0) != -RIG_ENAVAIL;

    if (!failed)
    {
        expect_read_timeout(&mute_gate, "ID017;BL0+00;ID017;ID017;AG$000;ID017;");
        if (rig_set_func(rig, RIG_VFO_B, RIG_FUNC_MUTE, 0) != -RIG_ETIMEOUT)
        { failed = 1; }
        if (finish_read_timeout(&mute_gate)) { failed = 1; }
    }

    close_k4_fixture(rig, sockets, thread);
    destroy_gate(&mute_gate);

    if (failed || peer.status)
    {
        fprintf(stderr, "K4 receiver functions failed=%d peer=%d\n", failed,
                peer.status);
        return 1;
    }

    return 0;
}

static int test_k4_noise_blanker(void)
{
    static const char *const commands[] =
    {
        "NB$1;", "ID;", "ID;", "NB$;", "ID;",
        "ID;", "NB;", "ID;",
        "NB$0;", "ID;", "ID;", "NB$;", "ID;",
        "ID;", "NB;", "ID;",
        "ID;", "NB;", "ID;",
        "ID;", "NB;", "ID;",
        "ID;", "NB$;", "ID;",
        "ID;", "NB;", "ID;",
        "ID;", "NB;", "ID;",
        "ID;", "NB;", "ID;"
    };
    static const char *const responses[] =
    {
        NULL, "ID017;", "ID017;", "NB$1412;", "ID017;",
        "ID017;", "NB1501;", "ID017;",
        NULL, "ID017;", "ID017;", "NB$1402;", "ID017;",
        "ID017;", "NB071;", "ID017;",
        "ID017;", "NB10;", "ID017;",
        "ID017;", "NB0;", "ID017;",
        "ID017;", "NB$1422;", "ID017;",
        "ID017;", "NB0113;", "ID017;",
        "ID017;", "NB1610;", "ID017;",
        "ID017;", "NB11;", "ID017;"
    };
    struct peer_case peer =
    {
        .commands = commands, .responses = responses,
        .count = sizeof(commands) / sizeof(commands[0]),
        .check_eof = true
    };
    int sockets[2];
    pthread_t thread;
    RIG *rig = open_k4_fixture(sockets, &thread, run_peer, &peer, &peer.fd);

    if (!rig) { return 1; }

    int status = -1;
    int failed = rig_set_func(rig, RIG_VFO_SUB, RIG_FUNC_NB, 1) != RIG_OK
                 || rig_get_func(rig, RIG_VFO_B, RIG_FUNC_NB, &status) != RIG_OK
                 || status != 1
                 || rig_get_func(rig, RIG_VFO_MAIN, RIG_FUNC_NB, &status) != RIG_OK
                 || status != 0
                 || rig_set_func(rig, RIG_VFO_B, RIG_FUNC_NB, 0) != RIG_OK
                 || rig_get_func(rig, RIG_VFO_SUB, RIG_FUNC_NB, &status) != RIG_OK
                 || status != 0
                 || rig_get_func(rig, RIG_VFO_A, RIG_FUNC_NB, &status) != RIG_OK
                 || status != 1
                 || rig_get_func(rig, RIG_VFO_CURR, RIG_FUNC_NB, &status) != RIG_OK
                 || status != 1
                 || rig_get_func(rig, RIG_VFO_A, RIG_FUNC_NB, &status) != RIG_OK
                 || status != 0;

    status = -1;
    failed = failed
             || rig_get_func(rig, RIG_VFO_SUB, RIG_FUNC_NB, &status) != -RIG_EPROTO
             || status != -1
             || rig_get_func(rig, RIG_VFO_MAIN, RIG_FUNC_NB, &status) != -RIG_EPROTO
             || status != -1
             || rig_get_func(rig, RIG_VFO_MAIN, RIG_FUNC_NB, &status) != -RIG_EPROTO
             || status != -1
             || rig_get_func(rig, RIG_VFO_MAIN, RIG_FUNC_NB, &status) != -RIG_EPROTO
             || status != -1
             || rig_get_func(rig, RIG_VFO_MEM, RIG_FUNC_NB, &status) != -RIG_ENTARGET
             || status != -1;

    close_k4_fixture(rig, sockets, thread);

    if (failed || peer.status)
    {
        fprintf(stderr, "K4 noise blanker failed=%d peer=%d\n", failed, peer.status);
        return 1;
    }

    return 0;
}

static int test_k4_vox(void)
{
    static const struct
    {
        const char *mode, *submode, *reply;
        int expected;
    } cases[] =
    {
        {"MD2;", NULL, "VXV1;", 1},
        {"MD7;", NULL, "VXC0;", 0},
        {"MD6;", "DT0;", "VXD0;", 0},
        {"MD9;", "DT1;", "VXD1;", 1},
        {"MD6;", "DT2;", "VXC1;", 1},
        {"MD9;", "DT3;", "VXC0;", 0},
        {"MD2;", NULL, "VXD0;", -RIG_EPROTO},
        {"MD2;", NULL, "VXV2;", -RIG_EPROTO},
        {"MD2;", NULL, "VX1;", -RIG_EPROTO},
        {"MD2;", NULL, "VXV11;", -RIG_EPROTO}
    };

    for (size_t i = 0; i < sizeof(cases) / sizeof(cases[0]); ++i)
    {
        const char *submode = cases[i].submode;
        const char *commands[] =
        {
            "ID;", "MD;", "ID;", "ID;", submode ? "DT;" : "VX;", "ID;",
            "ID;", "VX;", "ID;"
        };
        const char *responses[] =
        {
            "ID017;", cases[i].mode, "ID017;", "ID017;",
            submode ? submode : cases[i].reply, "ID017;",
            "ID017;", cases[i].reply, "ID017;"
        };
        struct peer_case peer =
        {
            .commands = commands, .responses = responses,
            .count = submode ? 9 : 6, .check_eof = true
        };

        int sockets[2];
        pthread_t thread;
        RIG *rig = open_k4_fixture(sockets, &thread, run_peer, &peer, &peer.fd);

        if (!rig) { return 1; }

        int status = -1;
        int rc = rig_get_func(rig, RIG_VFO_CURR, RIG_FUNC_VOX, &status);
        int sub = rig_get_func(rig, RIG_VFO_SUB, RIG_FUNC_VOX, &status);

        close_k4_fixture(rig, sockets, thread);

        int expected_rc = cases[i].expected < 0 ? cases[i].expected : RIG_OK;
        int expected_status = cases[i].expected < 0 ? -1 : cases[i].expected;

        if (peer.status || rc != expected_rc || status != expected_status
                || sub != -RIG_ENAVAIL)
        {
            fprintf(stderr, "K4 VOX %s %s rc=%d status=%d sub=%d peer=%d\n",
                    cases[i].mode, cases[i].reply, rc, status, sub, peer.status);
            return 1;
        }
    }

    return 0;
}

static int run_query_cases(void)
{
    static const struct query_failure_case cases[] =
    {
        { .name = "query-timeout", .expected = -RIG_ETIMEOUT },
        { .name = "query-partial-timeout", .partial = 1, .expected = -RIG_ETIMEOUT },
        { .name = "query-rejected", .reply = "ER04;", .expected = -RIG_ERJCTED },
        { .name = "query-error-before-reply", .reply = "ER04;TQ1;", .expected = -RIG_ERJCTED },
        { .name = "query-error-after-reply", .reply = "TQ1;ER04;", .expected = -RIG_ERJCTED },
        { .name = "query-question", .reply = "?;", .expected = -RIG_ERJCTED },
        { .name = "query-no-matching-reply", .reply = "FT0;", .expected = -RIG_EPROTO },
        { .name = "query-frame-budget", .backlog = 200, .expected = -RIG_EPROTO },
        { .name = "query-missing-marker", .missing_marker = 1, .expected = -RIG_ETIMEOUT },
        { .name = "query-after-simulated-tx", .transmit = 1, .expected = -RIG_ETIMEOUT }
    };

    for (size_t i = 0; i < sizeof(cases) / sizeof(cases[0]); i++)
    {
        if (run_query_failure_case(&cases[i], 0) != 0) { return 1; }
#ifndef _WIN32
        /* Windows serial I/O requires a registered serial handle, not a socket. */
        if (run_query_failure_case(&cases[i], 1) != 0) { return 1; }
#endif
    }
    return run_query_contract_case(0) || run_query_contract_case(1);
}

struct combined_split_peer
{
    int fd;
    rmode_t requested_mode;
    int frequency_set;
    int mode_set;
    int data_set;
    int split;
    int reject_mode;
    int failed;
};

static void *run_combined_split_peer(void *arg)
{
    struct combined_split_peer *peer = arg;
    const char *expected_md = peer->requested_mode == RIG_MODE_RTTYR
                              ? "MD$9;" : "MD$6;";
    const char *expected_dt = peer->requested_mode == RIG_MODE_RTTYR
                              ? "DT$2;" : "DT$0;";
    char cmd[32];

    int result;
    while ((result = read_command(peer->fd, cmd, sizeof(cmd))) == 0)
    {
        const char *reply = NULL;

        if (strcmp(cmd, "ID;") == 0) { reply = "ID017;"; }
        else if (strcmp(cmd, "FR;") == 0) { reply = "FR0;"; }
        else if (strcmp(cmd, "TQ;") == 0) { reply = "TQ0;"; }
        else if (strcmp(cmd, "FT;") == 0) { reply = peer->split ? "FT1;" : "FT0;"; }
        else if (strcmp(cmd, "FB;") == 0)
        {
            reply = peer->frequency_set ? "FB00007075000;" : "FB00007074000;";
        }
        else if (strcmp(cmd, "MD$;") == 0) { reply = peer->mode_set ? expected_md : "MD$2;"; }
        else if (strcmp(cmd, "DT$;") == 0) { reply = peer->data_set ? expected_dt : "DT$1;"; }
        else if (strcmp(cmd, "BW$;") == 0) { reply = "BW$0280;"; }
        else if (strcmp(cmd, "FB00007075000;") == 0) { peer->frequency_set = 1; }
        else if (strcmp(cmd, expected_md) == 0 && peer->frequency_set) { peer->mode_set = 1; }
        else if (strcmp(cmd, expected_dt) == 0 && peer->mode_set) { peer->data_set = !peer->reject_mode; }
        else if (strcmp(cmd, "FT1;") == 0 && peer->data_set) { peer->split = 1; }
        else
        {
            fprintf(stderr,
                    "K4 combined split: unexpected %s (frequency=%d mode=%d data=%d)\n",
                    cmd, peer->frequency_set, peer->mode_set, peer->data_set);
            peer->failed = 1;
            shutdown_test_socket(peer->fd);
            break;
        }

        if (reply && write_all(peer->fd, reply, strlen(reply)) != 0)
        {
            peer->failed = 1;
            break;
        }
    }

    if (result < 0) { peer->failed = 1; }
    return NULL;
}

static int run_k4_combined_split_case(split_t initial_split, rmode_t mode,
                                      int reject_mode)
{
    struct combined_split_peer peer =
    {
        .requested_mode = mode,
        .split = initial_split,
        .reject_mode = reject_mode
    };
    int sockets[2];
    pthread_t thread;
    RIG *rig = rig_init(RIG_MODEL_K4);

    if (!rig) { return 1; }

    if (open_k4_connection(sockets) != 0) { rig_cleanup(rig); return 1; }

    peer.fd = sockets[1];
    RIGPORT(rig)->fd = sockets[0];
    RIGPORT(rig)->type.rig = RIG_PORT_NETWORK;
    RIGPORT(rig)->timeout = 500;
    RIGPORT(rig)->retry = 0;
    STATE(rig)->comm_state = 1;
    STATE(rig)->twiddle_timeout = 0;
    struct kenwood_priv_data *priv = STATE(rig)->priv;
    priv->is_k4 = 1;
    priv->split = initial_split;
    rig_set_vfo_state(rig, RIG_VFO_A, RIG_VFO_B);
    rig_set_split_routing_state(rig, initial_split, RIG_VFO_A,
                                initial_split ? RIG_VFO_B : RIG_VFO_A);

    int failed = pthread_create(&thread, NULL, run_combined_split_peer, &peer) != 0;

    if (!failed)
    {
        scripted_clock_ms = CONFIRMATION_CLOCK_START_MS;
        int rc = rig_set_split_freq_mode(rig, RIG_VFO_CURR, 7075000, mode,
                                         RIG_PASSBAND_NOCHANGE);
        scripted_clock_ms = 0;
        finish_test_writes(sockets[0]);
        pthread_join(thread, NULL);

        if (rc != (reject_mode ? -RIG_ERJCTED : RIG_OK) || peer.failed
                || !peer.frequency_set || !peer.mode_set
                || peer.data_set != !reject_mode || peer.split != !reject_mode)
        {
            fprintf(stderr,
                    "K4 combined mode=%s initial split=%d reject_mode=%d: rc=%d peer=%d\n",
                    rig_strrmode(mode), initial_split, reject_mode, rc, peer.failed);
            failed = 1;
        }
    }

    RIGPORT(rig)->fd = -1;
    STATE(rig)->comm_state = 0;
    close_test_socket(sockets[0]);
    close_test_socket(sockets[1]);
    rig_cleanup(rig);
    return failed;
}

static int run_mode_set_rttyr_case(int is_k4)
{
    static const char *k3_commands[] =
    {
        "MD;", "BW;", "MD;", "BW;", "MD$;", "BW$;", "MD9;", "ID;", "DT2;", "ID;"
    };
    static const char *k3_responses[] =
    {
        "MD2;", "BW0280;", "MD2;", "BW0280;", "MD$2;", "BW$0280;",
        NULL, "ID017;", NULL, "ID017;"
    };
    static const char *k4_commands[] =
    {
        "MD;", "ID;", "BW;", "ID;",
        "MD;", "ID;", "BW;", "ID;",
        "MD$;", "ID;", "BW$;", "ID;",
        "MD9;", "ID;", "DT2;", "ID;"
    };
    static const char *k4_responses[] =
    {
        "MD2;", "ID017;", "BW0280;", "ID017;",
        "MD2;", "ID017;", "BW0280;", "ID017;",
        "MD$2;", "ID017;", "BW$0280;", "ID017;",
        NULL, "ID017;", NULL, "ID017;"
    };
    struct peer_case test =
    {
        .fd = -1,
        .commands = is_k4 ? k4_commands : k3_commands,
        .responses = is_k4 ? k4_responses : k3_responses,
        .count = is_k4
        ? sizeof(k4_commands) / sizeof(k4_commands[0])
        : sizeof(k3_commands) / sizeof(k3_commands[0]),
        .status = -1
    };
    int sockets[2];
    pthread_t thread;
    RIG *rig;
    struct kenwood_priv_data *priv;
    int retval;

    if ((is_k4 ? open_k4_connection(sockets) : open_test_connection(sockets)) != 0) { return 1; }

    test.fd = sockets[1];

    if (pthread_create(&thread, NULL, run_peer, &test) != 0)
    {
        close_test_socket(sockets[0]);
        close_test_socket(sockets[1]);
        return 1;
    }

    rig = rig_init(is_k4 ? RIG_MODEL_K4 : RIG_MODEL_K3);

    if (rig == NULL)
    {
        close_scripted_peer(sockets, thread);
        return 1;
    }

    priv = STATE(rig)->priv;
    priv->is_k4 = is_k4;
    priv->is_k3 = !is_k4;
    STATE(rig)->comm_state = 1;
    RIGPORT(rig)->fd = sockets[0];
    RIGPORT(rig)->type.rig = RIG_PORT_NETWORK;
    if (is_k4) { scripted_clock_ms = CONFIRMATION_CLOCK_START_MS; }
    RIGPORT(rig)->timeout = 500;
    RIGPORT(rig)->retry = 0;
    rig_set_vfo_state(rig, RIG_VFO_A, RIG_VFO_B);

    retval = rig_set_mode(rig, RIG_VFO_A, RIG_MODE_RTTYR, RIG_PASSBAND_NOCHANGE);

    RIGPORT(rig)->fd = -1;
    STATE(rig)->comm_state = 0;
    rig_cleanup(rig);
    close_scripted_peer(sockets, thread);

    if (test.status != 0 || retval != RIG_OK)
    {
        fprintf(stderr, "%s-rttyr-mode-set: expected status/retval 0/%d, got %d/%d\n",
                is_k4 ? "k4" : "k3", RIG_OK, test.status, retval);
        return 1;
    }

    return 0;
}

static int run_k4_invalid_freq_cases(void)
{
    static const double bad_freqs[] =
    {
        -100.0, 0.0, 0.5, 99999.9, NAN, INFINITY, 100000000000.0
    };
    int sockets[2];
    RIG *rig;
    char wire[16];
    int n;
    size_t i;
    int failed = 0;

    if (open_test_connection(sockets) != 0) { return 1; }

    rig = rig_init(RIG_MODEL_K4);

    if (rig == NULL)
    {
        close_test_socket(sockets[0]);
        close_test_socket(sockets[1]);
        return 1;
    }

    RIGPORT(rig)->fd = sockets[0];
    RIGPORT(rig)->type.rig = RIG_PORT_NETWORK;
    RIGPORT(rig)->timeout = 500;
    RIGPORT(rig)->retry = 0;
    STATE(rig)->comm_state = 1;
    rig_set_vfo_state(rig, RIG_VFO_A, RIG_VFO_B);

    for (i = 0; i < sizeof(bad_freqs) / sizeof(bad_freqs[0]); i++)
    {
        int ret = rig_set_freq(rig, RIG_VFO_A, bad_freqs[i]);

        if (ret != -RIG_EINVAL)
        {
            fprintf(stderr, "k4-invalid-freq[%zu]: expected %d, got %d\n",
                    i, -RIG_EINVAL, ret);
            failed = 1;
        }
    }

    finish_test_writes(sockets[0]);
    n = read_test_socket(sockets[1], wire, sizeof(wire));

    if (n != 0)
    {
        fprintf(stderr, "k4-invalid-freq: expected no CAT output, got %d bytes\n", n);
        failed = 1;
    }

    RIGPORT(rig)->fd = -1;
    STATE(rig)->comm_state = 0;
    rig_cleanup(rig);
    close_test_socket(sockets[0]);
    close_test_socket(sockets[1]);
    return failed;
}

static int run_setter_cases(void)
{
    static const struct setter_case cases[] =
    {
        { .name = "frequency-rejected-after-id", .vfo = RIG_VFO_A,
          .initial = 28074000, .requested = 5357000, .behavior = SETTER_REJECT,
          .expected_retval = -RIG_ERJCTED },
        { .name = "frequency-main-accepted", .vfo = RIG_VFO_MAIN,
          .initial = 28074000, .requested = 28075000 },
        { .name = "frequency-fractional-accepted", .vfo = RIG_VFO_A,
          .initial = 28074000, .requested = 28075000.5,
          .wire_requested = 28075000 },
        { .name = "frequency-compensated-accepted", .vfo = RIG_VFO_A,
          .initial = 28074000, .requested = 28075000,
          .wire_requested = 28075028, .vfo_comp = 0.000001 },
        { .name = "frequency-compensated-rejected", .vfo = RIG_VFO_A,
          .initial = 28074000, .requested = 28075000,
          .wire_requested = 28075028, .vfo_comp = 0.000001,
          .retained_api = 28073971.926028077, .behavior = SETTER_REJECT,
          .expected_retval = -RIG_ERJCTED },
        { .name = "frequency-transverter-rejected", .vfo = RIG_VFO_A,
          .initial = 28074000, .requested = 144075000,
          .wire_requested = 28075000, .lo_freq = 116000000,
          .retained_api = 144074000, .behavior = SETTER_REJECT,
          .expected_retval = -RIG_ERJCTED },
        { .name = "frequency-queued-reports", .vfo = RIG_VFO_A,
          .initial = 28074000, .requested = 28075000,
          .queued_notifications = 7 },
        { .name = "frequency-queued-reports-without-retries", .vfo = RIG_VFO_A,
          .initial = 28074000, .requested = 28075000,
          .queued_notifications = 7, .retry_zero = 1 },
        { .name = "frequency-stale-notification-after-marker", .vfo = RIG_VFO_A,
          .initial = 28074000, .requested = 28075000,
          .behavior = SETTER_REJECT, .post_marker_notification = 1,
          .expected_retval = -RIG_ERJCTED },
        { .name = "frequency-fractional-unchanged", .vfo = RIG_VFO_A,
          .initial = 28075000, .requested = 28075000.5,
          .wire_requested = 28075000 },
        { .name = "frequency-sub-accepted", .vfo = RIG_VFO_SUB,
          .initial = 14074000, .requested = 14075000 },
        { .name = "frequency-xvtr-accepted", .vfo = RIG_VFO_A,
          .initial = 28074000, .requested = 144200000 },
        { .name = "frequency-from-xvtr-to-hf-accepted", .vfo = RIG_VFO_A,
          .initial = 144200000, .requested = 14074000 },
        { .name = "frequency-microwave-xvtr-accepted", .vfo = RIG_VFO_B,
          .initial = 28074000, .requested = 10368100000.0 },
        { .name = "frequency-lowest-cat-value", .vfo = RIG_VFO_A,
          .initial = 28074000, .requested = 100000 },
        { .name = "frequency-highest-cat-value", .vfo = RIG_VFO_A,
          .initial = 28074000, .requested = 99999999999.0 },
        { .name = "frequency-b-unchanged", .vfo = RIG_VFO_B,
          .initial = 14074000, .requested = 14074000 },
        { .name = "frequency-unchanged-match-then-rollback", .vfo = RIG_VFO_A,
          .initial = 28074000, .requested = 28074000, .rollback = 14074000,
          .behavior = SETTER_UNCHANGED_ROLLBACK, .expected_retval = -RIG_ERJCTED },
        { .name = "frequency-stale-requested-cache", .vfo = RIG_VFO_A,
          .initial = 28074000, .requested = 28075000, .stale_cache = 1 },
        { .name = "frequency-rejected-stale-requested-cache", .vfo = RIG_VFO_A,
          .initial = 28074000, .requested = 5357000, .behavior = SETTER_REJECT,
          .stale_cache = 1, .expected_retval = -RIG_ERJCTED },
        { .name = "frequency-unsolicited-match-rollback", .vfo = RIG_VFO_A,
          .initial = 28074000, .requested = 5357000,
          .behavior = SETTER_NOTIFICATION_ROLLBACK, .expected_retval = -RIG_ERJCTED },
        { .name = "frequency-readback-match-rollback", .vfo = RIG_VFO_A,
          .initial = 28074000, .requested = 5357000,
          .behavior = SETTER_READBACK_ROLLBACK, .readback_delay_ms = 60,
          .expected_retval = -RIG_ERJCTED },
        { .name = "frequency-second-match-rollback-before-barrier", .vfo = RIG_VFO_A,
          .initial = 28074000, .requested = 5357000,
          .behavior = SETTER_BARRIER_ROLLBACK, .expected_retval = -RIG_ERJCTED },
        { .name = "frequency-delayed-acceptance", .vfo = RIG_VFO_A,
          .initial = 28074000, .requested = 28075000, .behavior = SETTER_DELAY,
          .readback_delay_ms = 60 },
        { .name = "frequency-id-timeout-does-not-repeat-setter", .vfo = RIG_VFO_A,
          .initial = 28074000, .requested = 28075000, .retry_id = 1,
          .getter_after_error = 1, .getter_expected_retval = -RIG_ETIMEOUT,
          .expected_retval = -RIG_ETIMEOUT },
        { .name = "frequency-explicit-er01", .vfo = RIG_VFO_A,
          .initial = 28074000, .requested = 5357000,
          .verify_error = "ER01;", .expected_retval = -RIG_ERJCTED },
        { .name = "frequency-explicit-er04-text", .vfo = RIG_VFO_A,
          .initial = 28074000, .requested = 5357000,
          .readback_error = "ER04: VFO A frequency out of range;",
          .expected_retval = -RIG_ERJCTED },
        { .name = "frequency-queued-er04-during-confirmation", .vfo = RIG_VFO_A,
          .initial = 28074000, .requested = 28075000,
          .queued_error = "ER04: VFO A frequency out of range;",
          .trailing_id_delay_ms = 100,
          .expected_retval = -RIG_ERJCTED },
        { .name = "frequency-getter-after-queued-error", .vfo = RIG_VFO_A,
          .initial = 28074000, .requested = 28075000,
          .behavior = SETTER_REJECT, .queued_error = "ER04;",
          .trailing_id_delay_ms = 100, .getter_after_error = 1,
          .expected_retval = -RIG_ERJCTED },
        { .name = "frequency-confirmation-deadline", .vfo = RIG_VFO_A,
          .initial = 28074000, .requested = 28075000,
          .confirmation_deadline = 1, .expected_retval = -RIG_ETIMEOUT },
        { .name = "frequency-readback-timeout", .vfo = RIG_VFO_A,
          .initial = 28074000, .requested = 28075000, .timeout_readback = 1,
          .expected_retval = -RIG_ETIMEOUT },
        { .name = "frequency-partial-readback-timeout", .vfo = RIG_VFO_A,
          .initial = 28074000, .requested = 28075000,
          .timeout_readback = 1, .partial_readback = 1,
          .getter_after_error = 1, .getter_expected_retval = -RIG_ETIMEOUT,
          .expected_retval = -RIG_ETIMEOUT },
        { .name = "frequency-notification-then-timeout", .vfo = RIG_VFO_A,
          .initial = 28074000, .requested = 28075000,
          .behavior = SETTER_NOTIFICATION_ROLLBACK, .timeout_readback = 1,
          .expected_retval = -RIG_ETIMEOUT },
        { .name = "frequency-verification-timeout", .vfo = RIG_VFO_A,
          .initial = 28074000, .requested = 28075000, .verify_timeout = 1,
          .expected_retval = -RIG_ETIMEOUT },
        { .name = "frequency-malformed-numeric-readback", .vfo = RIG_VFO_A,
          .initial = 28074000, .requested = 28075000,
          .readback_error = "FA00028X75000;", .expected_retval = -RIG_EPROTO },
        { .name = "split-rejected-after-id", .vfo = RIG_VFO_NONE,
          .requested = 1, .behavior = SETTER_REJECT, .expected_retval = -RIG_ERJCTED },
        { .name = "split-on-accepted-preserves-b", .vfo = RIG_VFO_NONE,
          .requested = 1 },
        { .name = "split-on-other-current-a", .vfo = RIG_VFO_NONE,
          .requested = 1, .split_tx_vfo = RIG_VFO_OTHER },
        { .name = "split-on-other-current-b-rejected", .vfo = RIG_VFO_NONE,
          .requested = 1, .split_tx_vfo = RIG_VFO_OTHER,
          .current_vfo = RIG_VFO_B, .expected_retval = -RIG_EINVAL },
        { .name = "split-off-accepted-preserves-b", .vfo = RIG_VFO_NONE,
          .initial = 1 },
        { .name = "split-off-tx-b-current-a", .vfo = RIG_VFO_NONE,
          .initial = 1, .split_tx_vfo = RIG_VFO_B },
        { .name = "split-off-tx-sub-current-a", .vfo = RIG_VFO_NONE,
          .initial = 1, .split_tx_vfo = RIG_VFO_SUB },
        { .name = "split-off-tx-b-current-b", .vfo = RIG_VFO_NONE,
          .initial = 1, .split_tx_vfo = RIG_VFO_B, .current_vfo = RIG_VFO_B },
        { .name = "split-off-tx-sub-current-b", .vfo = RIG_VFO_NONE,
          .initial = 1, .split_tx_vfo = RIG_VFO_SUB, .current_vfo = RIG_VFO_B },
        { .name = "split-on-unchanged", .vfo = RIG_VFO_NONE,
          .initial = 1, .requested = 1 },
        { .name = "split-unchanged-match-then-rollback", .vfo = RIG_VFO_NONE,
          .initial = 1, .requested = 1, .behavior = SETTER_UNCHANGED_ROLLBACK,
          .expected_retval = -RIG_ERJCTED },
        { .name = "split-off-unchanged", .vfo = RIG_VFO_NONE },
        { .name = "split-stale-requested-cache", .vfo = RIG_VFO_NONE,
          .requested = 1, .stale_cache = 1 },
        { .name = "split-delayed-acceptance", .vfo = RIG_VFO_NONE,
          .requested = 1, .behavior = SETTER_DELAY, .readback_delay_ms = 60 },
        { .name = "split-readback-match-rollback", .vfo = RIG_VFO_NONE,
          .requested = 1, .behavior = SETTER_READBACK_ROLLBACK,
          .readback_delay_ms = 60, .expected_retval = -RIG_ERJCTED },
        { .name = "split-retained-at-confirmation-deadline", .vfo = RIG_VFO_NONE,
          .requested = 1, .behavior = SETTER_REJECT, .timeout_readback = 3,
          .expected_retval = -RIG_ERJCTED },
        { .name = "split-second-match-rollback-before-barrier", .vfo = RIG_VFO_NONE,
          .requested = 1, .behavior = SETTER_BARRIER_ROLLBACK,
          .expected_retval = -RIG_ERJCTED },
        { .name = "split-negative-acknowledgement", .vfo = RIG_VFO_NONE,
          .requested = 1, .verify_error = "N;", .expected_retval = -RIG_ENAVAIL },
        { .name = "split-overflow", .vfo = RIG_VFO_NONE,
          .requested = 1, .verify_error = "O;", .expected_retval = -RIG_EPROTO },
        { .name = "split-communication-error", .vfo = RIG_VFO_NONE,
          .requested = 1, .verify_error = "E;", .expected_retval = -RIG_EIO },
        { .name = "split-explicit-er23-text", .vfo = RIG_VFO_NONE,
          .requested = 1, .verify_error = "ER23: SPLIT unavailable;",
          .expected_retval = -RIG_ERJCTED },
        { .name = "split-queued-er23-during-confirmation", .vfo = RIG_VFO_NONE,
          .requested = 1, .queued_error = "ER23: SPLIT unavailable;",
          .expected_retval = -RIG_ERJCTED },
        { .name = "split-readback-timeout", .vfo = RIG_VFO_NONE,
          .requested = 1, .timeout_readback = 1, .expected_retval = -RIG_ETIMEOUT },
        { .name = "split-malformed-readback", .vfo = RIG_VFO_NONE,
          .requested = 1, .readback_error = "FTX;", .expected_retval = -RIG_EPROTO }
    };
    size_t i;

    if (run_k4_combined_split_case(RIG_SPLIT_OFF, RIG_MODE_PKTUSB, 0)
            || run_k4_combined_split_case(RIG_SPLIT_OFF, RIG_MODE_PKTUSB, 1)
            || run_k4_combined_split_case(RIG_SPLIT_ON, RIG_MODE_PKTUSB, 0)
            || run_k4_combined_split_case(RIG_SPLIT_OFF, RIG_MODE_RTTYR, 0)
            || run_k4_combined_split_case(RIG_SPLIT_ON, RIG_MODE_RTTYR, 0)
            || run_mode_set_rttyr_case(0)
            || run_mode_set_rttyr_case(1)) { return 1; }

    for (i = 0; i < sizeof(cases) / sizeof(cases[0]); i++)
    {
        if (run_setter_case(&cases[i]) != 0) { return 1; }
    }

    for (enum recovery_reader reader = RECOVERY_DEDICATED;
            reader <= RECOVERY_RAW; reader++)
    {
        for (int partial = 0; partial < 2; partial++)
        {
            if (run_recovery_case(reader, partial, 0, NULL) != 0) { return 1; }
        }
    }

    for (enum recovery_reader reader = RECOVERY_GENERIC;
            reader <= RECOVERY_RAW; reader++)
    {
        if (run_recovery_case(reader, 1, 1, NULL) != 0
                || run_recovery_case(reader, 0, 1, "ER04;") != 0
                || run_recovery_case(reader, 0, 1, "?;") != 0) { return 1; }
    }

    if (run_k4_invalid_freq_cases() != 0) { return 1; }

    return run_failed_write_reset_case(0);
}

struct split_vfo_b_peer
{
    int fd;
    long long fa;
    long long fb;
    int fr;
    int ft;
    int fb_setters;
    int status;
};

static int parse_elecraft_freq_setter(const char *command, char vfo,
                                      long long *out)
{
    char trailing = '\0';
    long long parsed = 0;

    if (command[0] != 'F' || command[1] != vfo || strlen(command) != 14)
    {
        return -1;
    }

    if (sscanf(command + 2, "%11lld%c", &parsed, &trailing) != 2
            || trailing != ';')
    {
        return -1;
    }

    *out = parsed;
    return 0;
}

static int handle_split_vfo_b_command(struct split_vfo_b_peer *peer,
                                      const char *command)
{
    char reply[48];

    if (strcmp(command, "FA;") == 0)
    {
        snprintf(reply, sizeof(reply), "FA%011lld;", peer->fa);
        return write_all(peer->fd, reply, strlen(reply));
    }

    if (strcmp(command, "FB;") == 0)
    {
        snprintf(reply, sizeof(reply), "FB%011lld;", peer->fb);
        return write_all(peer->fd, reply, strlen(reply));
    }

    if (strcmp(command, "IF;") == 0)
    {
        snprintf(reply, sizeof(reply), "IF%011lld     -000000 0001%c0%c001 ;",
                 peer->fa, '0' + peer->fr, '0' + peer->ft);
        return write_all(peer->fd, reply, strlen(reply));
    }

    if (strcmp(command, "ID;") == 0)
    {
        return write_all(peer->fd, "ID017;", 6);
    }

    if (strcmp(command, "FR0;") == 0)
    {
        peer->fr = 0;
        peer->ft = 0;
        return 0;
    }

    if (strcmp(command, "FR1;") == 0)
    {
        peer->fr = 1;
        peer->ft = 0;
        return 0;
    }

    if (strcmp(command, "FT0;") == 0)
    {
        peer->ft = 0;
        return 0;
    }

    if (strcmp(command, "FT1;") == 0)
    {
        peer->ft = 1;
        return 0;
    }

    if (strncmp(command, "FA", 2) == 0)
    {
        return parse_elecraft_freq_setter(command, 'A', &peer->fa);
    }

    if (strncmp(command, "FB", 2) == 0)
    {
        peer->fb_setters++;
        return parse_elecraft_freq_setter(command, 'B', &peer->fb);
    }

    fprintf(stderr, "split-vfo-b peer: unexpected command %s\n", command);
    return -1;
}

static void *run_split_vfo_b_peer(void *arg)
{
    struct split_vfo_b_peer *peer = arg;
    char command[64];

    while (read_command(peer->fd, command, sizeof(command)) == 0)
    {
        if (handle_split_vfo_b_command(peer, command) != 0)
        {
            peer->status = 1;
            shutdown_test_socket(peer->fd);
            break;
        }
    }

    return NULL;
}

static int run_elecraft_split_vfo_b_case(rig_model_t model,
        bool reenable_split)
{
    const long long parked_a = 7155390;
    const long long parked_b = 7236000;
    const long long expected_b = reenable_split ? parked_a : parked_b;
    const int expected_ft = reenable_split ? 1 : 0;
    const int expected_fb_setters = reenable_split ? 1 : 0;
    struct split_vfo_b_peer peer =
    {
        .fd = -1,
        .fa = parked_a,
        .fb = parked_b,
        .fr = 0,
        .ft = 1
    };
    int sockets[2];
    pthread_t thread;
    RIG *rig;
    freq_t freq_a = 0;
    freq_t freq_b = 0;
    split_t split = RIG_SPLIT_OFF;
    vfo_t tx_vfo = RIG_VFO_NONE;
    int failed = 1;

    if (open_test_connection(sockets) != 0) { return 1; }

    if (bound_peer_reads(sockets[1]) != 0)
    {
        close_test_socket(sockets[0]);
        close_test_socket(sockets[1]);
        return 1;
    }

    peer.fd = sockets[1];
    rig = rig_init(model);

    if (rig == NULL)
    {
        close_test_socket(sockets[0]);
        close_test_socket(sockets[1]);
        return 1;
    }

    if (pthread_create(&thread, NULL, run_split_vfo_b_peer, &peer) != 0)
    {
        rig_cleanup(rig);
        close_test_socket(sockets[0]);
        close_test_socket(sockets[1]);
        return 1;
    }

    STATE(rig)->comm_state = 1;
    RIGPORT(rig)->fd = sockets[0];
    RIGPORT(rig)->type.rig = RIG_PORT_NETWORK;
    RIGPORT(rig)->timeout = 500;
    RIGPORT(rig)->retry = 0;
    rig_set_current_vfo_state(rig, RIG_VFO_A);
    rig_set_cache_timeout_ms(rig, HAMLIB_CACHE_ALL, 10000);

    if (rig_get_freq(rig, RIG_VFO_A, &freq_a) != RIG_OK
            || freq_a != (freq_t)parked_a)
    {
        fprintf(stderr, "%s: initial VFO A read failed (%.0f)\n",
                rig->caps->model_name, freq_a);
        goto cleanup;
    }

    if (rig_get_split_vfo(rig, RIG_VFO_A, &split, &tx_vfo) != RIG_OK
            || split != RIG_SPLIT_ON || tx_vfo != RIG_VFO_B)
    {
        fprintf(stderr, "%s: initial split read returned %d/%s\n",
                rig->caps->model_name, split, rig_strvfo(tx_vfo));
        goto cleanup;
    }

    if (rig_set_split_vfo(rig, RIG_VFO_A, RIG_SPLIT_OFF, RIG_VFO_A) != RIG_OK)
    {
        fprintf(stderr, "%s: split-off failed\n", rig->caps->model_name);
        goto cleanup;
    }

    rig_invalidate_cache(rig);

    if (rig_get_split_vfo(rig, RIG_VFO_A, &split, &tx_vfo) != RIG_OK
            || split != RIG_SPLIT_OFF || tx_vfo != RIG_VFO_A
            || rig_get_freq(rig, RIG_VFO_A, &freq_a) != RIG_OK
            || rig_get_freq(rig, RIG_VFO_B, &freq_b) != RIG_OK
            || freq_a != (freq_t)parked_a || freq_b != (freq_t)parked_b)
    {
        fprintf(stderr,
                "%s: split-off state split=%d tx=%s A=%.0f B=%.0f\n",
                rig->caps->model_name, split, rig_strvfo(tx_vfo), freq_a,
                freq_b);
        goto cleanup;
    }

    if (reenable_split)
    {
        if (rig_set_split_vfo(rig, RIG_VFO_A, RIG_SPLIT_ON,
                              RIG_VFO_B) != RIG_OK)
        {
            fprintf(stderr, "%s: split-on failed\n", rig->caps->model_name);
            goto cleanup;
        }
    }

    failed = 0;

cleanup:
    STATE(rig)->comm_state = 0;
    RIGPORT(rig)->fd = -1;
    rig_cleanup(rig);
    finish_test_writes(sockets[0]);
    pthread_join(thread, NULL);
    close_test_socket(sockets[0]);
    close_test_socket(sockets[1]);

    if (peer.status != 0 || peer.fr != 0 || peer.ft != expected_ft
            || peer.fa != parked_a || peer.fb != expected_b
            || peer.fb_setters != expected_fb_setters)
    {
        fprintf(stderr,
                "model %u (reenable=%d): peer fr=%d ft=%d fa=%lld fb=%lld "
                "fb_setters=%d status=%d\n",
                model, reenable_split, peer.fr, peer.ft, peer.fa, peer.fb,
                peer.fb_setters, peer.status);
        return 1;
    }

    return failed;
}

struct smeter_open_case
{
    rig_model_t model;
    const char *om;
    const char *mcu;        /* RVM reply */
    const char *others;     /* digits answered to RVD, RVA, RVR and RVF */
    const char *smh;        /* SMH reply */
    int expected;           /* dB relative to S9 */
};

enum { SMETER_UNREAD = -999 };

struct smeter_open_peer
{
    int fd;
    const struct smeter_open_case *test;
    unsigned int sm_reads;
    unsigned int smh_reads;
    int status;
};

/* Answer every query elecraft_open() and the S-meter read can send. */
static void *run_smeter_open_peer(void *arg)
{
    struct smeter_open_peer *peer = arg;
    const struct smeter_open_case *test = peer->test;
    char command[32];
    int result;

    while ((result = read_command(peer->fd, command, sizeof(command))) == 0)
    {
        static const char *const fixed[][2] =
        {
            { "ID;", "ID017;" }, { "K2;", "K20;" }, { "K3;", "K30;" },
            { "AI;", "AI0;" }, { "FR;", "FR0;" }, { "FT;", "FT0;" },
            { "TQ;", "TQ0;" }, { "SM;", "SM0003;" }
        };
        char reply[32] = "";
        size_t i;

        peer->sm_reads += strcmp(command, "SM;") == 0;
        peer->smh_reads += strcmp(command, "SMH;") == 0;

        for (i = 0; i < sizeof(fixed) / sizeof(fixed[0]); i++)
        {
            if (strcmp(command, fixed[i][0]) == 0)
            {
                snprintf(reply, sizeof(reply), "%s", fixed[i][1]);
            }
        }

        if (strcmp(command, "OM;") == 0)
        {
            snprintf(reply, sizeof(reply), "%s", test->om);
        }
        else if (strcmp(command, "RVM;") == 0)
        {
            snprintf(reply, sizeof(reply), "%s", test->mcu);
        }
        else if (strncmp(command, "RV", 2) == 0)
        {
            snprintf(reply, sizeof(reply), "%.3s%s;", command, test->others);
        }
        else if (strcmp(command, "SMH;") == 0)
        {
            snprintf(reply, sizeof(reply), "%s", test->smh);
        }

        if (*reply && write_all(peer->fd, reply, strlen(reply)) != 0)
        {
            return NULL;
        }
    }

    peer->status = result == 1 ? 0 : -1;
    return NULL;
}

struct smeter_rig
{
    RIG *rig;
    int sockets[2];
    pthread_t thread;
    struct smeter_open_peer peer;
};

static int open_smeter_rig(struct smeter_rig *handle,
                           const struct smeter_open_case *test)
{
    memset(handle, 0, sizeof(*handle));
    handle->peer.test = test;
    handle->peer.status = -1;
    handle->rig = rig_init(test->model);

    if (!handle->rig) { return -1; }

    if (open_k4_connection(handle->sockets) != 0)
    {
        rig_cleanup(handle->rig);
        return -1;
    }

    handle->peer.fd = handle->sockets[1];

    if (pthread_create(&handle->thread, NULL, run_smeter_open_peer,
                       &handle->peer) != 0)
    {
        close_test_socket(handle->sockets[0]);
        close_test_socket(handle->sockets[1]);
        rig_cleanup(handle->rig);
        return -1;
    }

    STATE(handle->rig)->comm_state = 1;
    STATE(handle->rig)->auto_power_on = 0;
    RIGPORT(handle->rig)->fd = handle->sockets[0];
    RIGPORT(handle->rig)->type.rig = RIG_PORT_NETWORK;
    RIGPORT(handle->rig)->timeout = 500;
    RIGPORT(handle->rig)->retry = 0;
    rig_set_cache_timeout_ms(handle->rig, HAMLIB_CACHE_ALL, 0);

    return 0;
}

static int close_smeter_rig(struct smeter_rig *handle)
{
    STATE(handle->rig)->comm_state = 0;
    close_scripted_peer(handle->sockets, handle->thread);
    RIGPORT(handle->rig)->fd = -1;
    rig_cleanup(handle->rig);
    return handle->peer.status;
}

/* The S-meter command follows the MCU revision, not that of another module. */
static int check_smeter(const char *name, struct smeter_rig *handle)
{
    const struct smeter_open_case *test = handle->peer.test;
    value_t value = { .i = SMETER_UNREAD };
    int retval = rig_get_level(handle->rig, RIG_VFO_CURR, RIG_LEVEL_STRENGTH,
                               &value);

    if (retval == RIG_OK && value.i == test->expected) { return 0; }

    fprintf(stderr, "%s: %s %s others %s: level %d, expected %d dB, got %d dB\n",
            name, handle->rig->caps->model_name, test->mcu, test->others, retval,
            test->expected, value.i);
    return 1;
}

static int run_smeter_open_case(const char *name,
                                const struct smeter_open_case *test)
{
    struct smeter_rig handle;
    int failed;

    if (open_smeter_rig(&handle, test) != 0) { return 1; }

    failed = handle.rig->caps->rig_open(handle.rig) != RIG_OK
             || check_smeter(name, &handle);

    if (close_smeter_rig(&handle) != 0) { failed = 1; }

    if (failed) { fprintf(stderr, "%s: S-meter after open failed\n", name); }

    return failed;
}

static const struct smeter_open_case k3_mcu_436 =
{
    RIG_MODEL_K3, "OM AP----------;", "RVM04.36;", "05.00", "?;", -24
};
static const struct smeter_open_case k3_mcu_437 =
{
    RIG_MODEL_K3, "OM AP----------;", "RVM04.37;", "01.26", "SMH042;", 0
};
static const struct smeter_open_case k3_mcu_567 =
{
    RIG_MODEL_K3, "OM AP----------;", "RVM05.67;", "01.26", "SMH042;", 0
};

/* Opening a newer K3 must not change the command an open older one gets. */
static int test_smeter_two_rigs(void)
{
    struct smeter_rig older;
    struct smeter_rig newer;
    int failed;

    if (open_smeter_rig(&older, &k3_mcu_436) != 0) { return 1; }

    if (open_smeter_rig(&newer, &k3_mcu_567) != 0)
    {
        close_smeter_rig(&older);
        return 1;
    }

    failed = older.rig->caps->rig_open(older.rig) != RIG_OK
             || check_smeter("two rigs, older alone", &older)
             || newer.rig->caps->rig_open(newer.rig) != RIG_OK
             || check_smeter("two rigs, older", &older)
             || check_smeter("two rigs, newer", &newer);

    if (close_smeter_rig(&newer) != 0) { failed = 1; }

    if (!failed) { failed = check_smeter("two rigs, newer closed", &older); }

    if (close_smeter_rig(&older) != 0) { failed = 1; }

    /* The peers are joined, so their counters are final. */
    if (older.peer.sm_reads != 3 || older.peer.smh_reads != 0
            || newer.peer.sm_reads != 0 || newer.peer.smh_reads != 1)
    {
        fprintf(stderr, "two rigs: older SM %u SMH %u, newer SM %u SMH %u\n",
                older.peer.sm_reads, older.peer.smh_reads,
                newer.peer.sm_reads, newer.peer.smh_reads);
        failed = 1;
    }

    return failed;
}

/* A decimal-comma locale must not move the 4.37 cutoff. */
static int test_smeter_comma_locale(void)
{
    static const char *const locales[] =
    {
        "de_DE.UTF-8", "de_DE.utf8", "fr_FR.UTF-8", "fr_FR.utf8",
        "German_Germany.1252", "French_France.1252"
    };
    char saved[128];
    const char *current = setlocale(LC_NUMERIC, NULL);
    int failed = 0;
    size_t i;

    snprintf(saved, sizeof(saved), "%s", current ? current : "C");

    for (i = 0; i < sizeof(locales) / sizeof(locales[0]); i++)
    {
        if (setlocale(LC_NUMERIC, locales[i]) != NULL
                && strcmp(localeconv()->decimal_point, ",") == 0)
        {
            break;
        }
    }

    if (i == sizeof(locales) / sizeof(locales[0]))
    {
        fprintf(stderr, "S-meter: no decimal-comma locale installed, not tested\n");
    }
    else
    {
        failed = run_smeter_open_case("comma locale", &k3_mcu_436)
                 | run_smeter_open_case("comma locale", &k3_mcu_437);
    }

    setlocale(LC_NUMERIC, saved);
    return failed;
}

static int test_smeter_after_open(void)
{
    /* SM0003 is -24 dB and SMH042 is 0 dB in the calibration tables. */
    static const struct smeter_open_case cases[] =
    {
        { RIG_MODEL_K3S, "OM AP--------R-;", "RVM05.67;", "02.88", "SMH042;", 0 },
        { RIG_MODEL_K4, "OM AP-S----4---;", "RVM01.00;", "01.00", "SMH-073;", -24 },
        { RIG_MODEL_K4, "OM AP-S----4---;", "RVM05.00;", "05.00", "SMH-073;", -24 }
    };
    int failed = run_smeter_open_case("K3 4.36", &k3_mcu_436)
                 | run_smeter_open_case("K3 4.37", &k3_mcu_437)
                 | run_smeter_open_case("K3 5.67", &k3_mcu_567);
    size_t i;

    for (i = 0; i < sizeof(cases) / sizeof(cases[0]); i++)
    {
        failed |= run_smeter_open_case("K3S/K4", &cases[i]);
    }

    failed |= test_smeter_two_rigs();
    failed |= test_smeter_comma_locale();

    return failed;
}

static int check_keyer_speed(RIG *rig)
{
    value_t saved;
    const value_t low = { .i = 7 }, high = { .i = 101 };
    const value_t minimum = { .i = 8 }, maximum = { .i = 100 };

    return rig_get_level(rig, RIG_VFO_CURR, RIG_LEVEL_KEYSPD, &saved) != RIG_OK
           || saved.i != 61
           || rig_set_level(rig, RIG_VFO_CURR, RIG_LEVEL_KEYSPD, low) != -RIG_EINVAL
           || rig_set_level(rig, RIG_VFO_CURR, RIG_LEVEL_KEYSPD, minimum) != RIG_OK
           || rig_set_level(rig, RIG_VFO_CURR, RIG_LEVEL_KEYSPD, maximum) != RIG_OK
           || rig_set_level(rig, RIG_VFO_CURR, RIG_LEVEL_KEYSPD, high) != -RIG_EINVAL
           || rig_set_level(rig, RIG_VFO_CURR, RIG_LEVEL_KEYSPD, saved) != RIG_OK;
}

static int test_k4_keyer_speed(void)
{
    static const char *commands[] =
    {
        "KS;", "ID;", "KS008;", "ID;", "KS100;", "ID;", "KS061;", "ID;"
    };
    static const char *replies[] =
    {
        "KS061;", "ID017;", NULL, "ID017;", NULL, "ID017;", NULL, "ID017;"
    };

    return run_cat_case("keyer-speed", commands, replies,
                        sizeof(commands) / sizeof(commands[0]), check_keyer_speed);
}

int main(void)
{
    int failed = 0;

#ifdef _WIN32
    WSADATA wsa_data;

    if (WSAStartup(MAKEWORD(2, 2), &wsa_data) != 0)
    {
        fprintf(stderr, "WSAStartup failed\n");
        return 1;
    }

#endif

    rig_register(&k4_caps);
    rig_register(&k3_caps);
    rig_register(&k3s_caps);
    rig_register(&kx3_caps);
    rig_register(&kx2_caps);

    if (run_k3_ai_restore_case(true) || run_k3_ai_restore_case(false))
    {
        failed = 1;
        goto cleanup;
    }

    if (test_k4_keyer_speed() || test_k4_ptt())
    {
        failed = 1;
        goto cleanup;
    }

    if (run_case("receive-vfo-a", "FR0;", "FT0;", "TQ0;", RIG_OK,
                 RIG_VFO_A, RIG_VFO_MAIN, RIG_VFO_A) != 0)
    {
        failed = 1;
        goto cleanup;
    }

    if (run_case("receive-split-on", "FR0;", "FT1;", "TQ0;", RIG_OK,
                 RIG_VFO_A, RIG_VFO_MAIN, RIG_VFO_B) != 0)
    {
        failed = 1;
        goto cleanup;
    }

    if (run_case("receive-vfo-b", "FR1;", "FT0;", "TQ0;", RIG_OK,
                 RIG_VFO_B, RIG_VFO_B, RIG_VFO_A) != 0)
    {
        failed = 1;
        goto cleanup;
    }

    if (run_k3_split_sequence(RIG_MODEL_K3) != 0
            || run_k3_split_sequence(RIG_MODEL_K3S) != 0)
    {
        failed = 1;
        goto cleanup;
    }

    if (run_case("transmit-split-off", "FR1;", "FT0;", "TQ1;", RIG_OK,
                 RIG_VFO_A, RIG_VFO_MAIN, RIG_VFO_A) != 0)
    {
        failed = 1;
        goto cleanup;
    }

    if (run_case("transmit-split-on", "FR0;", "FT1;", "TQ1;", RIG_OK,
                 RIG_VFO_B, RIG_VFO_MAIN, RIG_VFO_B) != 0)
    {
        failed = 1;
        goto cleanup;
    }

    if (test_k3_dcd() != 0)
    {
        failed = 1;
        goto cleanup;
    }

    if (test_k3_agc_and_nb() != 0)
    {
        failed = 1;
        goto cleanup;
    }

    if (test_k3s_apf() != 0)
    {
        failed = 1;
        goto cleanup;
    }

    if (test_k3_swr_firmware() != 0)
    {
        failed = 1;
        goto cleanup;
    }

    if (run_case("malformed-fr", "FRX;", NULL, NULL, -RIG_EPROTO,
                 RIG_VFO_NONE, RIG_VFO_NONE, RIG_VFO_NONE) != 0)
    {
        failed = 1;
        goto cleanup;
    }

    if (run_case("malformed-ft", "FR0;", "FTX;", NULL, -RIG_EPROTO,
                 RIG_VFO_NONE, RIG_VFO_NONE, RIG_VFO_NONE) != 0)
    {
        failed = 1;
        goto cleanup;
    }

    if (run_case("malformed-tq", "FR0;", "FT0;", "TQX;", -RIG_EPROTO,
                 RIG_VFO_NONE, RIG_VFO_NONE, RIG_VFO_NONE) != 0)
    {
        failed = 1;
        goto cleanup;
    }

    if (run_case("invalid-fr-value", "FR9;", NULL, NULL, -RIG_EPROTO,
                 RIG_VFO_NONE, RIG_VFO_NONE, RIG_VFO_NONE) != 0)
    {
        failed = 1;
        goto cleanup;
    }

    if (run_case("invalid-ft-value", "FR0;", "FT2;", NULL, -RIG_EPROTO,
                 RIG_VFO_NONE, RIG_VFO_NONE, RIG_VFO_NONE) != 0)
    {
        failed = 1;
        goto cleanup;
    }

    if (run_k3_passband_readback() != 0)
    {
        failed = 1;
        goto cleanup;
    }

    if (run_case("invalid-tq-value", "FR0;", "FT0;", "TQ7;",
                 -RIG_EPROTO, RIG_VFO_NONE, RIG_VFO_NONE,
                 RIG_VFO_NONE) != 0)
    {
        failed = 1;
        goto cleanup;
    }

    if (test_k3_vfo_steps() != 0)
    {
        failed = 1;
        goto cleanup;
    }

    if (run_mode_get_case("mode-b-data-offset", 0, 1, "MD$6;", "DT$1;",
                          RIG_MODE_PKTLSB) != 0)
    {
        failed = 1;
        goto cleanup;
    }

    if (run_k3_split_get_case(SPLIT_FREQ, true, false)
            || run_k3_split_get_case(SPLIT_MODE, true, false)
            || run_k3_split_get_case(SPLIT_FREQ_MODE, true, true)
            || run_k3_split_get_case(SPLIT_FREQ_MODE, false, false))
    {
        failed = 1;
        goto cleanup;
    }

    if (run_mode_get_case("mode-b-reverse-data", 0, 1, "MD$9;", "DT$0;",
                          RIG_MODE_PKTLSB) != 0)
    {
        failed = 1;
        goto cleanup;
    }

    if (run_mode_get_case("mode-b-reverse-afsk", 0, 1, "MD$9;", "DT$1;",
                          RIG_MODE_PKTUSB) != 0)
    {
        failed = 1;
        goto cleanup;
    }

    if (run_mode_get_case("split-mode-data-vfo", 1, 1, "MD$6;", "DT$1;",
                          RIG_MODE_PKTLSB) != 0)
    {
        failed = 1;
        goto cleanup;
    }

    if (run_mode_get_case("split-mode-rttyr", 1, 1, "MD$9;", "DT$2;",
                          RIG_MODE_RTTYR) != 0)
    {
        failed = 1;
        goto cleanup;
    }

    if (run_mode_get_case("k3-mode-b-reverse-data", 0, 0, "MD$9;", "DT0;",
                          RIG_MODE_PKTLSB) != 0)
    {
        failed = 1;
        goto cleanup;
    }

    if (run_mode_get_case("k3-mode-b-reverse-afsk", 0, 0, "MD$9;", "DT1;",
                          RIG_MODE_PKTUSB) != 0)
    {
        failed = 1;
        goto cleanup;
    }

    if (run_mode_get_case("k3-split-shared-data", 1, 0, "MD$6;", "DT1;",
                          RIG_MODE_PKTLSB) != 0)
    {
        failed = 1;
        goto cleanup;
    }

    if (run_k3_split_mode_set_case(RIG_MODE_PKTUSB) != 0
            || run_k3_split_mode_set_case(RIG_MODE_RTTYR) != 0)
    {
        failed = 1;
        goto cleanup;
    }

    failed = test_k4_b_mode(RIG_SPLIT_OFF, false)
             || test_k4_b_mode(RIG_SPLIT_ON, false)
             || test_k4_b_mode(RIG_SPLIT_OFF, true)
             || test_k4_b_mode(RIG_SPLIT_ON, true)
             || test_k4_receiver_functions()
             || test_k4_noise_blanker()
             || test_k4_vox();

    if (!failed) { failed = test_k3s_attenuator(); }
    if (!failed) { failed = test_meters(); }
    if (!failed) { failed = test_smeter_after_open(); }

    if (!failed) { failed = test_k4_power_control(); }
    if (!failed) { failed = run_setter_cases(); }
    if (!failed) { failed = run_query_cases(); }
    if (!failed) { failed = run_raw_exchange_cases(); }

    if (!failed)
    {
        failed = run_elecraft_split_vfo_b_case(RIG_MODEL_KX3, false)
                 || run_elecraft_split_vfo_b_case(RIG_MODEL_KX2, false)
                 || run_elecraft_split_vfo_b_case(RIG_MODEL_KX3, true)
                 || run_elecraft_split_vfo_b_case(RIG_MODEL_KX2, true);
    }

cleanup:
#ifdef _WIN32
    WSACleanup();
#endif
    return failed;
}
