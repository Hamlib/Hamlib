/* SPDX-License-Identifier: LGPL-2.1-or-later */
/* Copyright (c) 2026 by Mikael Nousiainen OH3BHX */
#ifndef HAMLIB_TEST_RIGCTLD_LOOPBACK_H
#define HAMLIB_TEST_RIGCTLD_LOOPBACK_H

#include <arpa/inet.h>
#include <string.h>
#include <sys/socket.h>
#include <unistd.h>

/* Find an available TCP port by binding to port 0. */
static int find_free_port(void)
{
    int sock = socket(AF_INET, SOCK_STREAM, 0);
    struct sockaddr_in addr;
    socklen_t addrlen = sizeof(addr);

    if (sock < 0)
    {
        return -1;
    }

    memset(&addr, 0, sizeof(addr));
    addr.sin_family = AF_INET;
    addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    addr.sin_port = 0;

    if (bind(sock, (struct sockaddr *)&addr, sizeof(addr)) < 0)
    {
        close(sock);
        return -1;
    }

    if (getsockname(sock, (struct sockaddr *)&addr, &addrlen) < 0)
    {
        close(sock);
        return -1;
    }

    int port = ntohs(addr.sin_port);
    close(sock);
    return port;
}

/* Wait until rigctld is accepting TCP connections. */
static int wait_for_rigctld(int port, int timeout_ms)
{
    int elapsed = 0;

    while (elapsed < timeout_ms)
    {
        int sock = socket(AF_INET, SOCK_STREAM, 0);
        struct sockaddr_in addr;

        if (sock < 0)
        {
            return -1;
        }

        memset(&addr, 0, sizeof(addr));
        addr.sin_family = AF_INET;
        addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
        addr.sin_port = htons(port);

        if (connect(sock, (struct sockaddr *)&addr, sizeof(addr)) == 0)
        {
            close(sock);
            return 0;
        }

        close(sock);
        usleep(50000);  /* 50ms */
        elapsed += 50;
    }

    return -1;
}


/* Find the rigctld binary — check build tree first, then PATH. */
static const char *find_rigctld(void)
{
    if (access("../tests/rigctld", X_OK) == 0)
    {
        return "../tests/rigctld";
    }

    if (access("./tests/rigctld", X_OK) == 0)
    {
        return "./tests/rigctld";
    }

    /* Try absolute path from build directory */
    if (access("tests/rigctld", X_OK) == 0)
    {
        return "tests/rigctld";
    }

    return "rigctld";  /* Fallback to PATH */
}

#endif
