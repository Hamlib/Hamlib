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
#include "misc.h"

static const struct
{
    freq_t requested;
    const char *command;
    const char *reply;
    int result;
    freq_t observed;
    rmode_t mode;
    pbwidth_t width;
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
        "R1|5000000C|\nR2|0|\r\n", RIG_OK, 10368100000.0
    },
    {
        70154000, "C3|slice tune 1 70.154000 autopan=1\n",
        "S1234|slice 1 RF_frequency=7.074000\nR3|5000000c|Out of range\n",
        -RIG_ERJCTED, 7074000
    },
    {
        14075000, "C4|slice tune 1 14.075000 autopan=1\n",
        "S1234|slice 1 RF_frequency=14.075010\nR4|0|\n",
        RIG_OK, 14075010
    },
    {
        21074000, "C5|slice tune 1 21.074000 autopan=1\n",
        "R5|0x|\n", -RIG_EPROTO, 14075010
    },
    {
        28074000, "C6|slice tune 1 28.074000 autopan=1\n",
        "R6||\n", -RIG_EPROTO, 14075010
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
    },
    {
        14075000, "C12|slice tune 1 14.075000 autopan=1\n",
        "S1234|slice 1 mode=USB filter_lo=100 filter_hi=2800\nR12|0|\n",
        RIG_OK, 14075000, RIG_MODE_USB, 2700
    },
    {
        14076000, "C13|slice tune 1 14.076000 autopan=1\n",
        "S1234|slice 1 filter_hi=-100 filter_lo=-2800 mode=LSB\nR13|0|\n",
        RIG_OK, 14076000, RIG_MODE_LSB, 2700
    },
    {
        14077000, "C14|slice tune 1 14.077000 autopan=1\n",
        "S1234|slice 1 mode=DIGL filter_hi=0\nR14|0|\n",
        RIG_OK, 14077000, RIG_MODE_PKTLSB, RIG_PASSBAND_NORMAL
    },
    {
        14078000, "C15|slice tune 1 14.078000 autopan=1\n",
        "S1234|slice 1 filter_lo=-3000\nR15|0|\n",
        RIG_OK, 14078000, RIG_MODE_PKTLSB, 3000
    },
    {
        14079000, "C16|slice tune 1 14.079000 autopan=1\n",
        "S1234|slice 1 mode=DIGU filter_lo=0 filter_hi=3000\nR16|0|\n",
        RIG_OK, 14079000, RIG_MODE_PKTUSB, 3000
    },
    {
        14080000, "C17|slice tune 1 14.080000 autopan=1\n",
        "S1234|slice 1 filter_lo=200\nS1234|slice 0 filter_hi=5000\nR17|0|\n",
        RIG_OK, 14080000, RIG_MODE_PKTUSB, 2800
    },
    {
        14081000, "C18|slice tune 1 14.081000 autopan=1\n",
        "S1234|slice 1 filter_hi=2600\nR18|0|\n",
        RIG_OK, 14081000, RIG_MODE_PKTUSB, 2400
    },
    {
        14082000, "C19|slice tune 1 14.082000 autopan=1\n",
        "S1234|slice 1 filter_lo=999999999999999999999 filter_hi=4500Hz\nR19|0|\n",
        RIG_OK, 14082000, RIG_MODE_PKTUSB, 2400
    },
    {
        14083000, "C20|slice tune 1 14.083000 autopan=1\n",
        "S1234|slice 1 filter_hi=100\nR20|0|\n",
        RIG_OK, 14083000, RIG_MODE_PKTUSB, RIG_PASSBAND_NORMAL
    },
    {
        14084000, "C21|slice tune 1 14.084000 autopan=1\n",
        "S1234|slice 1 filter_hi=2900\nR21|0|\n",
        RIG_OK, 14084000, RIG_MODE_PKTUSB, 2700
    },
    {
        14085000, "C22|slice tune 1 14.085000 autopan=1\n",
        "S1234|slice 1 in_use=0\n"
        "S1234|slice 1 in_use=1 mode=DIGU filter_lo=0\nR22|0|\n",
        RIG_OK, 14085000, RIG_MODE_PKTUSB, RIG_PASSBAND_NORMAL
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

static int check_readback(RIG *rig, size_t i)
{
    freq_t expected = tunes[i].observed;
    freq_t actual = 0;
    int ret = rig_get_freq(rig, RIG_VFO_CURR, &actual);

    if (ret != RIG_OK || actual != expected)
    {
        fprintf(stderr, "Expected %.0f Hz, got %.0f (result %d)\n",
                expected, actual, ret);
        return 1;
    }

    if (tunes[i].mode != RIG_MODE_NONE)
    {
        rmode_t mode = RIG_MODE_NONE;
        pbwidth_t width = 0;
        ret = rig_get_mode(rig, RIG_VFO_CURR, &mode, &width);

        if (ret != RIG_OK || mode != tunes[i].mode || width != tunes[i].width)
        {
            fprintf(stderr, "Tune %zu expected %s %ld Hz, got %s %ld Hz (result %d)\n",
                    i, rig_strrmode(tunes[i].mode), tunes[i].width,
                    rig_strrmode(mode), width, ret);
            return 1;
        }
    }

    return 0;
}

/* A mode poll alone must pick up a filter change made in SmartSDR. */
static int check_filter_update(RIG *rig, int fd)
{
    static const unsigned char update[] = "S1234|slice 1 filter_hi=3200\n";
    struct timespec start;
    rmode_t mode;
    pbwidth_t width;

    if (write_all(fd, update, sizeof(update) - 1) != 0) { return 1; }

    elapsed_ms(&start, HAMLIB_ELAPSED_SET);

    do
    {
        if (rig_get_mode(rig, RIG_VFO_CURR, &mode, &width) != RIG_OK) { return 1; }

        if (mode == RIG_MODE_PKTUSB && width == 3200) { return 0; }

        hl_usleep(1000);
    }
    while (elapsed_ms(&start, HAMLIB_ELAPSED_GET) < 3000);

    fprintf(stderr, "Mode polling missed the new upper edge\n");
    return 1;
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
    rig_set_current_vfo_state(rig, RIG_VFO_A);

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

        failed |= check_readback(rig, i);
        rig_set_cache_timeout_ms(rig, HAMLIB_CACHE_ALL, 0);
        failed |= check_readback(rig, i);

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

    if (!failed) { failed = check_filter_update(rig, peer.fd); }

    stop_test_peer(sockets, thread);
    RIGPORT(rig)->fd = -1;
    STATE(rig)->comm_state = 0;
    rig_cleanup(rig);

#ifdef _WIN32
    WSACleanup();
#endif

    return failed || peer.completed != N_TUNES;
}
