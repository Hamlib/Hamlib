/*
 * The IC-9700 refuses commands 25 and 26 in satellite mode.  A fake rig
 * on a socket pair does the same, and checks that a rig already in that
 * mode is reported as powered on, opens, and can be read and tuned.
 *
 * SPDX-License-Identifier: LGPL-2.1-or-later
 */

#include <pthread.h>
#include <stdatomic.h>
#include <stdio.h>
#include <string.h>

#include "hamlib/rig.h"
#include "hamlib/port.h"
#include "hamlib/rig_state.h"
#include "cache.h"
#include "icom.h"
#include "icom_defs.h"
#include "frame.h"
#include "testicomsock.h"

struct peer_case
{
    int fd;
    unsigned char rig_addr;
    /* 0 Main, 1 Sub: what 07 D0 and 07 D1 select */
    atomic_int band;
    atomic_int satmode;
    /* counted by the peer, read by the main thread */
    atomic_int refused;
    unsigned char freq[2][5];
};

static void *run_peer(void *arg)
{
    struct peer_case *test = arg;
    unsigned char frame[MAXFRAMELEN];
    size_t length;

    while (read_frame(test->fd, frame, sizeof(frame), &length) == 0)
    {
        unsigned char reply[16] = { 0xfe, 0xfe, CTRLID, test->rig_addr };
        const unsigned char *cmd = &frame[4];
        size_t cmd_len = length - 5;
        size_t len = 4;
        int band = test->band;

        if (cmd[0] == C_RD_FREQ && cmd_len == 1)
        {
            reply[len++] = C_RD_FREQ;
            memcpy(&reply[len], test->freq[band], 5);
            len += 5;
        }
        else if (cmd[0] == C_SET_FREQ && cmd_len == 6)
        {
            memcpy(test->freq[band], &cmd[1], 5);
            reply[len++] = ACK;
        }
        else if (cmd[0] == C_SEND_SEL_FREQ && cmd_len == 2 && !test->satmode)
        {
            reply[len++] = C_SEND_SEL_FREQ;
            reply[len++] = cmd[1];
            memcpy(&reply[len], test->freq[0], 5);
            len += 5;
        }
        else if (cmd[0] == C_SET_VFO && cmd_len == 2
                 && (cmd[1] == S_MAIN || cmd[1] == S_SUB))
        {
            test->band = cmd[1] == S_SUB;
            reply[len++] = ACK;
        }
        else if (cmd[0] == C_CTL_FUNC && cmd_len == 2 && cmd[1] == S_FUNC_SATM)
        {
            reply[len++] = C_CTL_FUNC;
            reply[len++] = S_FUNC_SATM;
            reply[len++] = test->satmode;
        }
        else
        {
            if (cmd[0] == C_SEND_SEL_FREQ || cmd[0] == C_SEND_SEL_MODE)
            {
                test->refused++;
            }

            reply[len++] = NAK;
        }

        reply[len++] = FI;

        if (write_all(test->fd, reply, len) != 0) { break; }
    }

    return NULL;
}

static int expect_freq(RIG *rig, vfo_t vfo, freq_t expected)
{
    freq_t freq = 0;
    int retval;

    rig_set_cache_timeout_ms(rig, HAMLIB_CACHE_ALL, 0);
    retval = rig_get_freq(rig, vfo, &freq);

    if (retval != RIG_OK || freq != expected)
    {
        fprintf(stderr, "get_freq %s returned %d, %.0f, expected %.0f\n",
                rig_strvfo(vfo), retval, freq, expected);
        return 1;
    }

    return 0;
}

/* 145.900 MHz on Main and 435.800 MHz on Sub, Sub selected on the rig */
static int run_case(int satmode)
{
    struct peer_case test =
    {
        .fd = -1,
        .band = 1,
        .satmode = satmode,
        .freq = {
            { 0x00, 0x00, 0x90, 0x45, 0x01 },
            { 0x00, 0x00, 0x80, 0x35, 0x04 },
        },
    };
    powerstat_t power = RIG_POWER_UNKNOWN;
    pthread_t thread;
    int sockets[2];
    int retval;
    int failed = 0;
    RIG *rig = rig_init(RIG_MODEL_IC9700);

    if (rig == NULL || open_test_connection(sockets) != 0)
    {
        fprintf(stderr, "test setup failed\n");
        return 1;
    }

    test.fd = sockets[1];
    test.rig_addr = ((const struct icom_priv_caps *) ic9700_caps.priv)->re_civ_addr;

    if (pthread_create(&thread, NULL, run_peer, &test) != 0)
    {
        fprintf(stderr, "pthread_create failed\n");
        return 1;
    }

    RIGPORT(rig)->fd = sockets[0];
    RIGPORT(rig)->type.rig = RIG_PORT_NETWORK;
    RIGPORT(rig)->timeout = 250;
    RIGPORT(rig)->retry = 0;
    STATE(rig)->comm_state = 1;

    /* rig_open() asks for the power state before it calls the backend */
    retval = rig_get_powerstat(rig, &power);

    if (retval != RIG_OK || power != RIG_POWER_ON)
    {
        fprintf(stderr, "satmode %d: get_powerstat returned %d, status %d\n",
                satmode, retval, power);
        failed = 1;
    }

    if (test.band != 1)
    {
        fprintf(stderr, "satmode %d: get_powerstat selected Main\n", satmode);
        failed = 1;
    }

    retval = rig->caps->rig_open(rig);

    if (retval != RIG_OK)
    {
        fprintf(stderr, "satmode %d: rig_open returned %d\n", satmode, retval);
        failed = 1;
    }

    if (satmode)
    {
        failed |= expect_freq(rig, RIG_VFO_MAIN, 145900000);
        failed |= expect_freq(rig, RIG_VFO_SUB, 435800000);
        retval = rig_set_freq(rig, RIG_VFO_SUB, 435100000);

        if (retval != RIG_OK)
        {
            fprintf(stderr, "set_freq Sub returned %d\n", retval);
            failed = 1;
        }

        failed |= expect_freq(rig, RIG_VFO_SUB, 435100000);
        failed |= expect_freq(rig, RIG_VFO_MAIN, 145900000);
    }
    else
    {
        failed |= expect_freq(rig, RIG_VFO_MAIN, 145900000);

        /* switched on at the rig: one refused 0x25, then the other commands */
        test.satmode = 1;
        failed |= expect_freq(rig, RIG_VFO_MAIN, 145900000);
        retval = rig_set_freq(rig, RIG_VFO_MAIN, 145950000);

        if (retval != RIG_OK)
        {
            fprintf(stderr, "set_freq Main returned %d\n", retval);
            failed = 1;
        }

        failed |= expect_freq(rig, RIG_VFO_MAIN, 145950000);
        failed |= expect_freq(rig, RIG_VFO_SUB, 435800000);
        test.refused--;
    }

    if (test.refused != 0)
    {
        fprintf(stderr, "satmode %d: sent %d commands the rig refuses\n",
                satmode, test.refused);
        failed = 1;
    }

    stop_test_peer(sockets, thread);
    /* the sockets are closed already */
    RIGPORT(rig)->fd = -1;
    STATE(rig)->comm_state = 0;
    rig_cleanup(rig);
    return failed;
}

int main(void)
{
    int failed;

#ifdef _WIN32
    WSADATA wsa_data;

    if (WSAStartup(MAKEWORD(2, 2), &wsa_data) != 0)
    {
        fprintf(stderr, "WSAStartup failed\n");
        return 1;
    }

#endif

    rig_register(&ic9700_caps);

    failed = run_case(1);
    failed |= run_case(0);

#ifdef _WIN32
    WSACleanup();
#endif
    return failed;
}
