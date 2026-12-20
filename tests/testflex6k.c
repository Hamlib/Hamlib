/*
 * FlexRadio 6xxx (SmartSDR CAT): split and CW modes.  A fake SmartSDR CAT on
 * a socket pair follows its User Guide: FT1 creates the split slice, which is
 * VFO B and becomes the active one, FB is refused without it, and ZZMD has
 * separate codes for the two CW modes.
 *
 * SPDX-License-Identifier: LGPL-2.1-or-later
 */

#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "hamlib/rig.h"
#include "hamlib/port.h"
#include "hamlib/rig_state.h"
#include "misc.h"
#include "testicomsock.h"

extern struct rig_caps f6k_caps;

struct peer_state
{
    int fd;
    long freq_a;
    long freq_b;
    int active;
    int split;
    int zzmd;
    int filter;
};

static int read_command(int fd, char *buffer, size_t capacity)
{
    size_t used = 0;

    while (used + 1 < capacity)
    {
        if (read_test_socket(fd, buffer + used, 1) <= 0) { return -1; }

        if (buffer[used] == ';')
        {
            buffer[used] = '\0';
            return 0;
        }

        used++;
    }

    return -1;
}

/* What MD reports for a ZZMD code: both CW modes are 3 */
static int md_of(int zzmd)
{
    switch (zzmd)
    {
    case 0: return 1;

    case 1: return 2;

    case 3:
    case 4: return 3;

    case 5: return 4;

    case 6: return 5;

    case 9: return 6;

    default: return 9;
    }
}

static void *run_peer(void *arg)
{
    struct peer_state *peer = arg;
    char cmd[32];
    char reply[64];

    while (read_command(peer->fd, cmd, sizeof(cmd)) == 0)
    {
        reply[0] = '\0';

        if (!strcmp(cmd, "ID")) { strcpy(reply, "ID909;"); }
        else if (!strcmp(cmd, "FA"))
        {
            snprintf(reply, sizeof(reply), "FA%011ld;", peer->freq_a);
        }
        else if (!strncmp(cmd, "FA", 2)) { peer->freq_a = atol(cmd + 2); }
        else if (!strncmp(cmd, "FB", 2) && !peer->split) { strcpy(reply, "?;"); }
        else if (!strcmp(cmd, "FB"))
        {
            snprintf(reply, sizeof(reply), "FB%011ld;", peer->freq_b);
        }
        else if (!strncmp(cmd, "FB", 2)) { peer->freq_b = atol(cmd + 2); }
        else if (!strcmp(cmd, "FR0")) { peer->active = 0; }
        else if (!strcmp(cmd, "FT1")) { peer->split = peer->active = 1; }
        else if (!strcmp(cmd, "FT0")) { peer->split = peer->active = 0; }
        else if (!strcmp(cmd, "IF"))
        {
            snprintf(reply, sizeof(reply),
                     "IF%011ld0000+00000000000%d%d0%d0000;", peer->freq_a,
                     md_of(peer->zzmd), peer->active, peer->split);
        }
        else if (!strcmp(cmd, "MD"))
        {
            snprintf(reply, sizeof(reply), "MD%d;", md_of(peer->zzmd));
        }
        else if (!strcmp(cmd, "ZZMD"))
        {
            snprintf(reply, sizeof(reply), "ZZMD%02d;", peer->zzmd);
        }
        else if (!strncmp(cmd, "ZZMD", 4)) { peer->zzmd = atoi(cmd + 4); }
        else if (!strcmp(cmd, "ZZFI"))
        {
            snprintf(reply, sizeof(reply), "ZZFI%02d;", peer->filter);
        }
        else if (!strncmp(cmd, "ZZFI", 4)) { peer->filter = atoi(cmd + 4); }
        else { strcpy(reply, "?;"); }

        if (reply[0] && write_all(peer->fd, (unsigned char *) reply,
                                  strlen(reply)) != 0)
        {
            break;
        }
    }

    return NULL;
}

static int check_split(RIG *rig, split_t split, vfo_t tx_vfo)
{
    split_t got_split = -1;
    vfo_t got_vfo = RIG_VFO_NONE;
    int retval;

    rig_set_cache_timeout_ms(rig, HAMLIB_CACHE_ALL, 0);
    retval = rig_get_split_vfo(rig, RIG_VFO_CURR, &got_split, &got_vfo);

    if (retval != RIG_OK || got_split != split || got_vfo != tx_vfo)
    {
        fprintf(stderr, "get_split_vfo returned %d, split %d, TX %s,"
                " expected split %d, TX %s\n", retval, got_split,
                rig_strvfo(got_vfo), split, rig_strvfo(tx_vfo));
        return 1;
    }

    return 0;
}

static int check_mode(RIG *rig, struct peer_state *peer, rmode_t mode,
                      int zzmd)
{
    rmode_t got_mode = RIG_MODE_NONE;
    pbwidth_t width = 0;
    int retval;

    rig_set_cache_timeout_ms(rig, HAMLIB_CACHE_ALL, 0);
    retval = rig_set_mode(rig, RIG_VFO_A, mode, 400);

    if (retval == RIG_OK)
    {
        retval = rig_get_mode(rig, RIG_VFO_A, &got_mode, &width);
    }

    if (retval != RIG_OK || got_mode != mode || width != 400
            || peer->zzmd != zzmd)
    {
        fprintf(stderr, "mode %s: result %d, read %s, width %ld, ZZMD %02d,"
                " expected %02d\n", rig_strrmode(mode), retval,
                rig_strrmode(got_mode), width, peer->zzmd, zzmd);
        return 1;
    }

    return 0;
}

int main(void)
{
    struct peer_state peer =
    {
        .freq_a = 14025000, .freq_b = 14030000, .zzmd = 4, .filter = 4
    };
    pthread_t thread;
    int sockets[2];
    freq_t freq = 0;
    int retval;
    int failed = 0;
    RIG *rig;

#ifdef _WIN32
    WSADATA wsa_data;

    if (WSAStartup(MAKEWORD(2, 2), &wsa_data) != 0) { return 1; }

#endif
    rig_register(&f6k_caps);
    rig = rig_init(RIG_MODEL_F6K);

    if (rig == NULL || open_test_connection(sockets) != 0)
    {
        fprintf(stderr, "test setup failed\n");
        return 1;
    }

    peer.fd = sockets[1];

    if (pthread_create(&thread, NULL, run_peer, &peer) != 0) { return 1; }

    RIGPORT(rig)->fd = sockets[0];
    RIGPORT(rig)->type.rig = RIG_PORT_NETWORK;
    RIGPORT(rig)->timeout = 500;
    RIGPORT(rig)->retry = 0;
    STATE(rig)->comm_state = 1;
    rig_set_vfo_state(rig, RIG_VFO_A, RIG_VFO_A);
    rig_set_rx_vfo_state(rig, RIG_VFO_A);

    failed |= check_split(rig, RIG_SPLIT_OFF, RIG_VFO_A);

    retval = rig_set_split_vfo(rig, RIG_VFO_A, RIG_SPLIT_ON, RIG_VFO_B);

    if (retval != RIG_OK)
    {
        fprintf(stderr, "set_split_vfo returned %d\n", retval);
        failed = 1;
    }

    /* VFO B is the active VFO now and has to stay the transmit VFO */
    failed |= check_split(rig, RIG_SPLIT_ON, RIG_VFO_B);
    retval = rig_get_split_freq(rig, RIG_VFO_CURR, &freq);

    if (retval != RIG_OK || freq != 14030000)
    {
        fprintf(stderr, "get_split_freq returned %d, %.0f, expected 14030000\n",
                retval, freq);
        failed = 1;
    }

    retval = rig_set_split_freq(rig, RIG_VFO_CURR, 14031000);

    if (retval != RIG_OK || peer.freq_b != 14031000 || peer.freq_a != 14025000)
    {
        fprintf(stderr, "set_split_freq returned %d, A %ld, B %ld\n", retval,
                peer.freq_a, peer.freq_b);
        failed = 1;
    }

    failed |= check_mode(rig, &peer, RIG_MODE_CWR, 3);
    failed |= check_mode(rig, &peer, RIG_MODE_CW, 4);

    stop_test_peer(sockets, thread);
    RIGPORT(rig)->fd = -1;
    STATE(rig)->comm_state = 0;
    rig_cleanup(rig);
#ifdef _WIN32
    WSACleanup();
#endif
    return failed;
}
