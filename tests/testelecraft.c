/*
 * Hamlib Elecraft response tests
 * Copyright (c) 2026 by Hamlib Team
 *
 * This library is free software; you can redistribute it and/or
 * modify it under the terms of the GNU Lesser General Public
 * License as published by the Free Software Foundation; either
 * version 2.1 of the License, or (at your option) any later version.
 */

#include <math.h>
#include <pthread.h>
#include <stdio.h>
#include <string.h>
#ifdef _WIN32
#include <winsock2.h>
#include <ws2tcpip.h>
#else
#include <sys/socket.h>
#include <unistd.h>
#endif

#include "hamlib/rig.h"
#include "hamlib/port.h"
#include "hamlib/rig_state.h"

#include "misc.h"
#include "cache.h"
#include "../rigs/kenwood/kenwood.h"

extern struct rig_caps k4_caps;
extern struct rig_caps k3_caps;

struct peer_case
{
    int fd;
    const char *const *commands;
    const char *const *responses;
    size_t count;
    int status;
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

static int read_command(int fd, char *buffer, size_t capacity)
{
    size_t used = 0;

    while (used + 1 < capacity)
    {
        int count = read_test_socket(fd, buffer + used, 1);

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

        if (test->responses[i] != NULL
                && write_all(test->fd, test->responses[i],
                             strlen(test->responses[i])) != 0)
        {
            return NULL;
        }
    }

    test->status = 0;
    return NULL;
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
    RIGPORT(rig)->timeout = 1000;
    RIGPORT(rig)->retry = 0;
    STATE(rig)->comm_state = 1;
    int failed = exercise(rig);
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

static int check_tx_verification(RIG *rig)
{
    RIGPORT(rig)->retry = 2;
    return rig_set_ptt(rig, RIG_VFO_CURR, RIG_PTT_ON) != -RIG_ERJCTED
           || rig_set_ptt(rig, RIG_VFO_CURR, RIG_PTT_ON) != RIG_OK
           || rig_set_ptt(rig, RIG_VFO_CURR, RIG_PTT_OFF) != RIG_OK
           || rig_set_ptt(rig, RIG_VFO_CURR, RIG_PTT_ON) != -RIG_EPROTO;
}

static int check_tx_errors(RIG *rig)
{
    ptt_t ptt;
    RIGPORT(rig)->retry = 2;
    return rig_set_ptt(rig, RIG_VFO_CURR, RIG_PTT_ON) != -RIG_EIO
           || rig_get_ptt(rig, RIG_VFO_CURR, &ptt) != RIG_OK
           || ptt != RIG_PTT_OFF
           || rig_set_ptt(rig, RIG_VFO_CURR, RIG_PTT_ON) != -RIG_ERJCTED
           || rig_get_ptt(rig, RIG_VFO_CURR, &ptt) != RIG_OK
           || ptt != RIG_PTT_OFF;
}

static int check_invalid_ptt(RIG *rig)
{
    ptt_t ptt = RIG_PTT_ON;
    int get = rig_get_ptt(rig, RIG_VFO_CURR, &ptt);
    int set = rig_set_ptt(rig, RIG_VFO_CURR, RIG_PTT_OFF);

    return get != -RIG_EPROTO || ptt != RIG_PTT_ON || set != -RIG_EPROTO;
}

static int check_ptt_timeout(RIG *rig)
{
    ptt_t ptt = RIG_PTT_ON;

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

    STATE(rig)->current_vfo = CACHE(rig)->vfo = RIG_VFO_A;
    elapsed_ms(&CACHE(rig)->time_vfo, HAMLIB_ELAPSED_SET);
    STATE(rig)->tx_vfo = RIG_VFO_B;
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
    STATE(rig)->tx_vfo = RIG_VFO_B;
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
    STATE(rig)->tx_vfo = RIG_VFO_B;
    if (rig_set_ptt(rig, RIG_VFO_CURR, RIG_PTT_ON) != RIG_OK) { return 1; }

    return rig_set_freq(rig, RIG_VFO_B, 7074500) != -RIG_EPROTO
           || rig_set_freq(rig, RIG_VFO_B, 7074500) != -RIG_EPROTO
           || rig_set_ptt(rig, RIG_VFO_CURR, RIG_PTT_OFF) != RIG_OK;
}

static int test_k4_ptt(void)
{
    static const char *commands[] = { "TQ;", "RX;", "TQ;" };
    static const char *replies[] = { "TQ7;", NULL, "TQ7;" };

    static const char *verify_commands[] =
    {
        "TX;", "ID;", "TX;", "ID;", "TQ;", "TQ;", "RX;", "TQ;", "TX;", "ID;"
    };
    static const char *verify_replies[] =
    {
        NULL, "TQ1;?;", NULL, "TQ1;ID017;", "TQ0;", "TQ1;", NULL, "TQ0;",
        NULL, "TQ1;TQ1;TQ1;TQ1;TQ1;"
    };

    static const char *error_commands[] =
    {
        "TX;", "ID;", "TQ;", "TX;", "ID;", "TQ;"
    };
    static const char *error_replies[] =
    {
        NULL, "E;", "TQ0;", NULL, "?;", "TQ0;"
    };

    static const char *timeout_commands[] =
    {
        "TX;", "ID;", "TQ;", "TQ;", "TQ;", "TQ;", "TQ;",
        "TQ;", "RX;", "TQ;", "TQ;", "TQ;", "TQ;", "TQ;",
        "TQ;", "RX;", "TQ;", "TQ;"
    };
    static const char *timeout_replies[] =
    {
        NULL, "ID017;", "TQ0;", "TQ0;", "TQ0;", "TQ0;", "TQ0;",
        "TQ0;", NULL, "TQ1;", "TQ1;", "TQ1;", "TQ1;", "TQ1;",
        "TQ1;", NULL, "TQ1;", "TQ0;"
    };

    static const char *route_commands[] =
    {
        "TX;", "ID;", "TQ;", "FR;", "FT;", "TQ;",
        "RX;", "TQ;", "FA00014074100;", "ID;", "FR;", "FT;", "TQ;"
    };
    static const char *route_replies[] =
    {
        NULL, "ID017;", "TQ1;", "FR0;", "FT1;", "TQ1;",
        NULL, "TQ0;", NULL, "ID017;", "FR0;", "FT1;", "TQ0;"
    };

    static const char *recover_commands[] =
    {
        "TX;", "ID;", "TQ;", "TQ;", "TQ;", "RX;", "TQ;", "TQ;", "TQ;", "RX;", "TQ;"
    };
    static const char *recover_replies[] =
    {
        NULL, "ID017;", "TQ7;", "TQ7;", "TQ1;", NULL, "TQ7;", "TQ7;", "TQ7;", NULL, "TQ0;"
    };

    static const char *band_commands[] =
    {
        "TX;", "ID;", "TQ;", "RX;", "TQ;", "TQ;", "RX;", "TQ;", "RX;", "TQ;"
    };
    static const char *band_replies[] =
    {
        NULL, "ID017;", "TQ1;", NULL, "TQ7;", "TQ1;", NULL, "TQ7;", NULL, "TQ0;"
    };

    return run_cat_case("invalid-ptt", commands, replies,
                        sizeof(commands) / sizeof(commands[0]), check_invalid_ptt)
           || run_cat_case("tx-verification", verify_commands, verify_replies,
                           sizeof(verify_commands) / sizeof(verify_commands[0]),
                           check_tx_verification)
           || run_cat_case("tx-errors", error_commands, error_replies,
                           sizeof(error_commands) / sizeof(error_commands[0]),
                           check_tx_errors)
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

static int check_k4_split_tx(RIG *rig)
{
    vfo_t active, tx;
    split_t split;

    return rig_set_cache_timeout_ms(rig, HAMLIB_CACHE_ALL, 0) != RIG_OK
           || rig_get_vfo(rig, &active) != RIG_OK || active != RIG_VFO_B
           || rig_get_split_vfo(rig, RIG_VFO_CURR, &split, &tx) != RIG_OK
           || split != RIG_SPLIT_ON || tx != RIG_VFO_B
           || STATE(rig)->rx_vfo != RIG_VFO_A || STATE(rig)->tx_vfo != RIG_VFO_B
           || STATE(rig)->current_vfo != RIG_VFO_B;
}

static int run_case(const char *name, const char *fr, const char *ft,
                    const char *tq, int expected_retval,
                    vfo_t expected_vfo, vfo_t expected_rx_vfo,
                    vfo_t expected_tx_vfo)
{
    static const char *commands[] = { "FR;", "FT;", "TQ;" };
    const char *responses[] = { fr, ft, tq };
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
        .count = tq != NULL ? 3 : ft != NULL ? 2 : 1,
        .status = -1
    };
    RIG *rig;
    vfo_t vfo = initial_vfo;
    vfo_t actual_rx_vfo;
    vfo_t actual_tx_vfo;
    int retval;

    if (open_test_connection(sockets) != 0)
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
        close_test_socket(sockets[0]);
        close_test_socket(sockets[1]);
        pthread_join(thread, NULL);
        return 1;
    }

    RIGPORT(rig)->fd = sockets[0];
    RIGPORT(rig)->type.rig = RIG_PORT_NETWORK;
    RIGPORT(rig)->timeout = 500;
    RIGPORT(rig)->retry = 0;
    STATE(rig)->rx_vfo = initial_rx_vfo;
    STATE(rig)->tx_vfo = initial_tx_vfo;

    retval = rig->caps->get_vfo(rig, &vfo);
    actual_rx_vfo = STATE(rig)->rx_vfo;
    actual_tx_vfo = STATE(rig)->tx_vfo;

    RIGPORT(rig)->fd = -1;
    rig_cleanup(rig);
    close_test_socket(sockets[0]);
    pthread_join(thread, NULL);
    close_test_socket(sockets[1]);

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
    STATE(rig)->current_vfo = RIG_VFO_A;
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
                || STATE(rig)->current_vfo != RIG_VFO_A)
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
    STATE(rig)->current_vfo = RIG_VFO_A;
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

static int test_k4_data(int variant)
{
    static const char *commands[] =
    {
        "MD;", "DT;", "BW;",
        "MD$;", "DT$;", "BW$;",
        "MD$;", "DT$;", "BW$;",
        "MD$;", "DT$;", "BW$;",
        "MD$;", "DT$;",
        "MD$;", "DT$;", "BW$;",
        "FT;",
        "FT;", "MD$9;", "ID;", "DT$2;", "ID;",
        "MD$;", "DT$;", "BW$;", "FT;", "FT1;", "ID;", "FT;",
        "FT;", "MD$6;", "ID;", "DT$0;", "ID;",
        "MD$;", "DT$;", "BW$;", "FT;",
        "MD$;", "DT$;", "BW$;",
        "FT;", "FT;",
        "MD$;", "DT$;", "BW$;",
        "FT;", "MD$9;", "ID;", "DT$0;", "ID;",
        "MD$;", "DT$;", "BW$;", "FT;",
        "FT;", "MD$6;", "ID;", "BW$0240;", "ID;", "DT$0;", "ID;",
        "MD$;", "DT$;", "BW$;", "FT;",
        "MD;", "DT;", "BW;"
    };
    static const char *responses[] =
    {
        "MD9;", "DT0;", "BW0230;",
        "MD$6;", "DT$1;", "BW$0310;",
        "MD$9;", "DT$1;", "BW$0310;",
        "MD$9;", "DT$2;", "BW$0310;",
        "MD$6;", "DT$X;",
        "MD$6;", "DT$3;", "BW$0310;",
        "FT7;",
        "FT1;", NULL, "ID017;", NULL, "ID017;",
        "MD$9;", "DT$2;", "BW$0310;", "FT0;", NULL, "ID017;", "FT1;",
        "FT1;", NULL, "ID017;", NULL, "ID017;",
        "MD$6;", "DT$1;", "BW$0310;", "FT1;",
        "MD$6;", "DT$1;", "BW$0310;",
        "FT1;", "FT1;",
        "MD$6;", "DT$0;", "BW$0310;",
        "FT1;", NULL, "ID017;", NULL, "ID017;",
        "MD$9;", "DT$0;", "BW$0310;", "FT1;",
        "FT0;", NULL, "ID017;", NULL, "ID017;", NULL, "ID017;",
        "MD$6;", "DT$0;", "BW$0240;", "FT0;",
        "MD9;", "DT0;", "BW0230;"
    };
    struct peer_case peer =
    {
        .commands = commands,
        .responses = responses,
        .count = sizeof(commands) / sizeof(commands[0]),
        .status = -1
    };
    RIG *rig = rig_init(RIG_MODEL_K4);
    struct kenwood_priv_data *priv;
    int sockets[2];
    pthread_t thread;
    int failed = 1;
    rmode_t mode = RIG_MODE_NONE;
    pbwidth_t width = 0;

    if (!rig) { return 1; }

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

    STATE(rig)->comm_state = 1;
    STATE(rig)->current_vfo = RIG_VFO_A;
    STATE(rig)->tx_vfo = RIG_VFO_B;
    priv = STATE(rig)->priv;
    priv->is_k4 = variant == 0;
    priv->is_k4d = variant == 1;
    priv->is_k4hd = variant == 2;
    priv->split = CACHE(rig)->split = RIG_SPLIT_ON;
    RIGPORT(rig)->fd = sockets[0];
    RIGPORT(rig)->type.rig = RIG_PORT_NETWORK;
    RIGPORT(rig)->timeout = 500;
    RIGPORT(rig)->retry = 0;
    rig_set_cache_timeout_ms(rig, HAMLIB_CACHE_ALL, 0);

    if (rig_get_mode(rig, RIG_VFO_A, &mode, &width) != RIG_OK
            || mode != RIG_MODE_PKTLSB || width != 2300
            || rig_get_mode(rig, RIG_VFO_B, &mode, &width) != RIG_OK
            || mode != RIG_MODE_PKTLSB || width != 3100
            || rig_get_split_mode(rig, RIG_VFO_CURR, &mode, &width) != RIG_OK
            || mode != RIG_MODE_PKTUSB || width != 3100
            || rig_get_split_mode(rig, RIG_VFO_CURR, &mode, &width) != RIG_OK
            || mode != RIG_MODE_RTTYR || width != 3100
            || rig_get_split_mode(rig, RIG_VFO_CURR, &mode, &width) != -RIG_EPROTO
            || rig_get_split_mode(rig, RIG_VFO_CURR, &mode, &width) != RIG_OK
            || mode != RIG_MODE_PKTUSB || width != 3100)
    {
        fprintf(stderr, "K4 DATA readback failed for variant %d (%s, %ld Hz)\n",
                variant, rig_strrmode(mode), width);
        goto cleanup;
    }

    rig_set_cache_timeout_ms(rig, HAMLIB_CACHE_ALL, 10000);

    if (rig_set_split_mode(rig, RIG_VFO_CURR, RIG_MODE_RTTYR,
                           RIG_PASSBAND_NOCHANGE) != -RIG_EPROTO
            || rig_set_split_mode(rig, RIG_VFO_CURR, RIG_MODE_RTTYR,
                                  RIG_PASSBAND_NOCHANGE) != RIG_OK
            || rig_get_mode(rig, RIG_VFO_B, &mode, &width) != RIG_OK
            || mode != RIG_MODE_RTTYR || width != 3100
            || rig_set_split_mode(rig, RIG_VFO_CURR, RIG_MODE_PKTUSB,
                                  RIG_PASSBAND_NOCHANGE) != -RIG_ERJCTED
            || rig_get_split_mode(rig, RIG_VFO_CURR, &mode, &width) != RIG_OK
            || mode != RIG_MODE_PKTLSB || width != 3100)
    {
        fprintf(stderr, "K4 split DATA change failed for variant %d\n", variant);
        goto cleanup;
    }

    if (rig_set_mode(rig, RIG_VFO_B, RIG_MODE_PSK, 2400) != -RIG_EINVAL
            || rig_set_mode(rig, RIG_VFO_B, RIG_MODE_PKTLSB,
                            RIG_PASSBAND_NOCHANGE) != RIG_OK)
    {
        fprintf(stderr, "K4 named B DATA change failed for variant %d\n", variant);
        goto cleanup;
    }

    rig_set_cache_timeout_ms(rig, HAMLIB_CACHE_ALL, 0);

    /* The backend can be called directly to prepare B before split is on. */
    priv->split = CACHE(rig)->split = RIG_SPLIT_OFF;
    STATE(rig)->tx_vfo = RIG_VFO_A;

    if (rig->caps->set_split_mode(rig, RIG_VFO_B, RIG_MODE_PKTUSB, 2400) != RIG_OK
            || rig_get_mode(rig, RIG_VFO_A, &mode, &width) != RIG_OK
            || mode != RIG_MODE_PKTLSB || width != 2300)
    {
        fprintf(stderr, "K4 simplex DATA change failed for variant %d\n", variant);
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
    return failed || peer.status != 0;
}

static int run_meter_case(const char *name, setting_t level,
                          const char *command,
                          const char *response, int expected_retval,
                          float expected_value)
{
    struct peer_case test =
    {
        .fd = -1,
        .commands = &command,
        .responses = &response,
        .count = 1,
        .status = -1
    };
    int sockets[2];
    pthread_t thread;
    RIG *rig;
    value_t value = { .f = -1.0f };
    int retval;

    if (open_test_connection(sockets) != 0) { return 1; }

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
        close_test_socket(sockets[0]);
        close_test_socket(sockets[1]);
        pthread_join(thread, NULL);
        return 1;
    }

    RIGPORT(rig)->fd = sockets[0];
    RIGPORT(rig)->type.rig = RIG_PORT_NETWORK;
    RIGPORT(rig)->timeout = 500;
    RIGPORT(rig)->retry = 0;

    retval = rig->caps->get_level(rig, RIG_VFO_CURR, level, &value);

    RIGPORT(rig)->fd = -1;
    rig_cleanup(rig);
    close_test_socket(sockets[0]);
    pthread_join(thread, NULL);
    close_test_socket(sockets[1]);

    if (test.status != 0 || retval != expected_retval
            || fabsf(value.f - (retval == RIG_OK ? expected_value : -1.0f))
            > 0.00001f)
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
            "PO;", "PO1100;", RIG_OK, 110.0f
        },
        {
            "zero-output", RIG_LEVEL_RFPOWER_METER_WATTS,
            "PO;", "PO0000;", RIG_OK, 0.0f
        },
        {
            "2w-normalized", RIG_LEVEL_RFPOWER_METER,
            "PO;", "PO0020;", RIG_OK, 0.02f
        },
        {
            "20w-normalized", RIG_LEVEL_RFPOWER_METER,
            "PO;", "PO0200;", RIG_OK, 0.2f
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
                           cases[i].response, cases[i].retval, cases[i].value))
        {
            return 1;
        }
    }

    return 0;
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
        "KS;", "KS008;", "ID;", "KS100;", "ID;", "KS061;", "ID;"
    };
    static const char *replies[] =
    {
        "KS061;", NULL, "ID017;", NULL, "ID017;", NULL, "ID017;"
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

    static const char *split_commands[] = { "FR;", "FT;", "TQ;", "IF;" };
    static const char *split_replies[] =
    {
        "FR0;", "FT1;", "TQ1;", "IF00014074000     +000000 0016001001 ;"
    };

    if (test_k4_keyer_speed() || test_k4_ptt()
            || run_cat_case("split-tx", split_commands, split_replies,
                            sizeof(split_commands) / sizeof(split_commands[0]),
                            check_k4_split_tx))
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

    failed = run_case("invalid-tq-value", "FR0;", "FT0;", "TQ7;",
                      -RIG_EPROTO, RIG_VFO_NONE, RIG_VFO_NONE,
                      RIG_VFO_NONE);

    if (!failed) { failed = test_meters(); }
    if (!failed) { failed = test_k3_agc_and_nb(); }
    if (!failed) { failed = test_k3_vfo_steps(); }
    if (!failed) { failed = run_k3_passband_readback(); }

    for (int i = 0; i < 3 && !failed; i++) { failed = test_k4_data(i); }

cleanup:
#ifdef _WIN32
    WSACleanup();
#endif
    return failed;
}
