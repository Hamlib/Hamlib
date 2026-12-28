/*
 * Hamlib SmartSDR slice tuning tests
 * Copyright (c) 2026 by Hamlib Team
 * SPDX-License-Identifier: LGPL-2.1-or-later
 */

#include <stdio.h>
#include <string.h>

#include "testicomsock.h"
#include "hamlib/rig.h"
#include "hamlib/port.h"
#include "hamlib/rig_state.h"

static const struct
{
    freq_t requested;
    const char *command;
    const char *reply;
    int result;
    freq_t observed;
} tunes[] =
{
    {
        14074000, "C0|slice tune 1 14.074000 autopan=1\n",
        "R0|00000000|\n", RIG_OK, 14074000
    },
    {
        70154000, "C1|slice tune 1 70.154000 autopan=1\n",
        "R10|0|\nS1234|slice 0 RF_frequency=21.074000\nR1|5000000C|\n",
        -RIG_ERJCTED, 14074000
    },
    {
        10368100000.0, "C2|slice tune 1 10368.100000 autopan=1\n",
        "R1|5000000C|\nS1234|slice 1 RF_frequency=10368.100001\nR2|0|\r\n",
        RIG_OK, 10368100001.0
    },
    {
        70154000, "C3|slice tune 1 70.154000 autopan=1\n",
        "S1234|slice 1 RF_frequency=7.074\nR3|5000000c|Out of range\n",
        -RIG_ERJCTED, 7074000
    },
    {
        14075000, "C4|slice tune 1 14.075000 autopan=1\n",
        "S1234|slice 1 RF_frequency=14.075010\nR4|0|\n",
        RIG_OK, 14075010
    },
    {
        21074000, "C5|slice tune 1 21.074000 autopan=1\n",
        "S1234|slice 1 RF_frequency=21,074000\nR5|0x|\n",
        -RIG_EPROTO, 14075010
    },
    {
        28074000, "C6|slice tune 1 28.074000 autopan=1\n",
        "S1234|slice 1 RF_frequency=28.074abc\nR6||\n",
        -RIG_EPROTO, 14075010
    },
    /* The incomplete status spans a timeout and the following request. */
    {
        70154000, "C7|slice tune 1 70.154000 autopan=1\n",
        "R77|0|\nS1234|slice 1 RF_freq", -RIG_ETIMEOUT, 14075010
    },
    {
        70155000, "C8|slice tune 1 70.155000 autopan=1\n",
        "uency=7.076000\nR7|0|\nR8|5000000C|\n", -RIG_ERJCTED, 7076000
    },
    {
        70156000, "C9|slice tune 1 70.156000 autopan=1\n",
        "S1234|slice 1 RF_freq", -RIG_ETIMEOUT, 7076000
    },
    /* A status that started before this tune cannot correct its frequency. */
    {
        14075000, "C10|slice tune 1 14.075000 autopan=1\n",
        "uency=7.077000\nR9|0|\nR10|0|\n", RIG_OK, 14075000
    },
    {
        14074000, "C11|slice tune 1 14.074000 autopan=1\n",
        "S1234|slice 1 mode=USB tx=1\nS1234|interlock state=TRANSMITTING\n"
        "S1234|radio oscillator state=tcxo\nS1234|slice 0 tx=0\n"
        "R11|0|\n", RIG_OK, 14074000
    }
};

#define N_TUNES (sizeof(tunes) / sizeof(tunes[0]))

struct peer
{
    int fd;
    size_t completed;
};

static void *answer_tunes(void *arg)
{
    struct peer *peer = arg;
    size_t i;

    set_read_timeout(peer->fd, 10000);

    for (i = 0; i < N_TUNES; ++i)
    {
        const char *expected = tunes[i].command;
        const char *reply = tunes[i].reply;

        while (*expected)
        {
            char c;

            if (read_test_socket(peer->fd, &c, 1) != 1 || c != *expected++)
            {
                fprintf(stderr, "Expected %s", tunes[i].command);
                return NULL;
            }
        }

        if (write_all(peer->fd, (const unsigned char *)reply, strlen(reply)) != 0)
        {
            return NULL;
        }

        ++peer->completed;
    }

    return NULL;
}

static int check_frequency(RIG *rig, freq_t expected)
{
    freq_t actual = 0;
    int ret = rig_get_freq(rig, RIG_VFO_CURR, &actual);

    if (ret != RIG_OK || actual != expected)
    {
        fprintf(stderr, "Expected %.0f Hz, got %.0f (result %d)\n",
                expected, actual, ret);
        return 1;
    }

    return 0;
}

int main(void)
{
    int sockets[2];
    struct peer peer = {0};
    pthread_t thread;
    RIG *rig;
    int failed = 0;
    ptt_t ptt;
    size_t i;

#ifdef _WIN32
    WSADATA wsa_data;

    if (WSAStartup(MAKEWORD(2, 2), &wsa_data) != 0) { return 1; }

#endif

    rig_set_debug(RIG_DEBUG_ERR);
    rig = rig_init(RIG_MODEL_SMARTSDR_B);

    if (!rig || open_test_connection(sockets) != 0) { return 1; }

    peer.fd = sockets[1];

    if (pthread_create(&thread, NULL, answer_tunes, &peer) != 0) { return 1; }

    RIGPORT(rig)->fd = sockets[0];
    STATE(rig)->comm_state = 1;
    STATE(rig)->current_vfo = RIG_VFO_A;

    for (i = 0; i < N_TUNES && !failed; ++i)
    {
        int ret;

        RIGPORT(rig)->timeout = tunes[i].result == -RIG_ETIMEOUT ? 200 : 3000;
        rig_set_cache_timeout_ms(rig, HAMLIB_CACHE_ALL, 5000);

        ret = rig_set_freq(rig, RIG_VFO_CURR, tunes[i].requested);

        if (ret != tunes[i].result)
        {
            fprintf(stderr, "Tune %zu expected result %d, got %d\n",
                    i, tunes[i].result, ret);
            failed = 1;
            break;
        }

        failed |= check_frequency(rig, tunes[i].observed);
        rig_set_cache_timeout_ms(rig, HAMLIB_CACHE_ALL, 0);
        failed |= check_frequency(rig, tunes[i].observed);

        if (tunes[i].result == -RIG_ERJCTED
                && (rig_set_freq(rig, RIG_VFO_CURR, 0) != -RIG_EINVAL
                    || rig_set_freq(rig, RIG_VFO_CURR, 0.1) != -RIG_EINVAL))
        {
            fprintf(stderr, "Zero tune was not rejected locally\n");
            failed = 1;
        }
    }

    if (!failed && (rig_get_ptt(rig, RIG_VFO_CURR, &ptt) != RIG_OK
                    || ptt != RIG_PTT_ON))
    {
        fprintf(stderr, "Lost interlock update during tune\n");
        failed = 1;
    }

    stop_test_peer(sockets, thread);
    RIGPORT(rig)->fd = -1;
    STATE(rig)->comm_state = 0;
    rig_cleanup(rig);

#ifdef _WIN32
    WSACleanup();
#endif

    return failed || peer.completed != N_TUNES;
}
