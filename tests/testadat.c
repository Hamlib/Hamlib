/*
 * Hamlib ADAT error recovery tests
 * Copyright (c) 2026 by Hamlib Team
 *
 * This library is free software; you can redistribute it and/or
 * modify it under the terms of the GNU Lesser General Public
 * License as published by the Free Software Foundation; either
 * version 2.1 of the License, or (at your option) any later version.
 */

#include <pthread.h>
#include <stdio.h>
#include <string.h>
#ifdef _WIN32
#include <winsock2.h>
#include <ws2tcpip.h>
#else
#include <sys/select.h>
#include <sys/socket.h>
#include <unistd.h>
#endif

#include "hamlib/rig.h"
#include "hamlib/port.h"
#include "hamlib/rig_state.h"
#include "adat.h"

struct peer_case
{
    int fd;
    int status;
};

static int close_test_socket(int fd)
{
#ifdef _WIN32
    return closesocket((SOCKET) fd);
#else
    return close(fd);
#endif
}

static int read_test_socket(int fd, void *buffer, size_t length)
{
#ifdef _WIN32
    return recv((SOCKET) fd, buffer, (int) length, 0);
#else
    return (int) read(fd, buffer, length);
#endif
}

static int wait_test_socket(int fd, int timeout_ms)
{
    fd_set read_fds;
    struct timeval timeout =
    {
        timeout_ms / 1000,
        (timeout_ms % 1000) * 1000
    };

    FD_ZERO(&read_fds);
#ifdef _WIN32
    FD_SET((SOCKET) fd, &read_fds);
#else
    FD_SET(fd, &read_fds);
#endif

    return select(fd + 1, &read_fds, NULL, NULL, &timeout);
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

    if (bind(listener, (struct sockaddr *) &address, sizeof(address)) != 0
            || listen(listener, 1) != 0
            || getsockname(listener, (struct sockaddr *) &address,
                           &address_length) != 0)
    {
        closesocket(listener);
        return -1;
    }

    client = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);

    if (client == INVALID_SOCKET
            || connect(client, (struct sockaddr *) &address,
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

static int read_frame(int fd, char *buffer, size_t capacity, int timeout_ms)
{
    size_t used = 0;

    while (used + 1 < capacity)
    {
        int count;

        if (wait_test_socket(fd, timeout_ms) != 1) { return -1; }

        count = read_test_socket(fd, buffer + used, 1);

        if (count != 1) { return -1; }

        if (buffer[used++] == '\r')
        {
            buffer[used] = '\0';
            return 0;
        }
    }

    return -1;
}

static void *run_timeout_peer(void *arg)
{
    static const char *expected[] = { "$CID?\r", "$VRU<\r" };
    struct peer_case *test = arg;
    char command[32] = "";
    size_t i;

    test->status = -1;

    for (i = 0; i < sizeof(expected) / sizeof(expected[0]); i++)
    {
        if (read_frame(test->fd, command, sizeof(command), 2000) != 0
                || strcmp(command, expected[i]) != 0)
        {
            fprintf(stderr, "ADAT: expected %s, got %s\n", expected[i], command);
            return NULL;
        }
    }

    if (wait_test_socket(test->fd, 200) != 0)
    {
        fprintf(stderr, "ADAT: recovery sent another command or closed the connection\n");
        return NULL;
    }

    test->status = 0;
    return NULL;
}

static int test_power_status_timeout(void)
{
    int sockets[2];
    pthread_t thread;
    struct peer_case peer = { .fd = -1, .status = -1 };
    powerstat_t power = RIG_POWER_ON;
    RIG *rig;
    int result;
    int connection_preserved;

    if (open_test_connection(sockets) != 0)
    {
        perror("test socket setup");
        return 1;
    }

    rig_register(&adt_200a_caps);
    rig = rig_init(RIG_MODEL_ADT_200A);

    if (rig == NULL)
    {
        close_test_socket(sockets[0]);
        close_test_socket(sockets[1]);
        return 1;
    }

    RIGPORT(rig)->fd = sockets[0];
    RIGPORT(rig)->type.rig = RIG_PORT_NETWORK;
    RIGPORT(rig)->timeout = 100;
    RIGPORT(rig)->retry = 0;
    STATE(rig)->comm_state = 1;
    peer.fd = sockets[1];

    if (pthread_create(&thread, NULL, run_timeout_peer, &peer) != 0)
    {
        RIGPORT(rig)->fd = -1;
        rig_cleanup(rig);
        close_test_socket(sockets[0]);
        close_test_socket(sockets[1]);
        return 1;
    }

    result = rig->caps->get_powerstat(rig, &power);
    pthread_join(thread, NULL);
    connection_preserved = RIGPORT(rig)->fd == sockets[0]
                           && STATE(rig)->comm_state == 1;

    RIGPORT(rig)->fd = -1;
    STATE(rig)->comm_state = 0;
    rig_cleanup(rig);
    close_test_socket(sockets[0]);
    close_test_socket(sockets[1]);

    if (result != -RIG_ETIMEOUT || peer.status != 0 || !connection_preserved)
    {
        fprintf(stderr,
                "ADAT timeout: result %d, peer %d, connection preserved %d\n",
                result, peer.status, connection_preserved);
        return 1;
    }

    return 0;
}

int main(void)
{
    int result;

#ifdef _WIN32
    WSADATA wsa_data;

    if (WSAStartup(MAKEWORD(2, 2), &wsa_data) != 0)
    {
        fprintf(stderr, "WSAStartup failed\n");
        return 1;
    }

#endif

    rig_set_debug(RIG_DEBUG_NONE);
    result = test_power_status_timeout();

#ifdef _WIN32
    WSACleanup();
#endif

    return result;
}
