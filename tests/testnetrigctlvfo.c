/*
 * Exercise hierarchical VFO selection through netrigctl and a real rigctld.
 * SPDX-License-Identifier: LGPL-2.1-or-later
 */

#include "hamlib/config.h"

#if defined(_WIN32) || defined(__MINGW32__)
int main(void)
{
    return 77;
}
#else

#include <arpa/inet.h>
#include <poll.h>
#include <pthread.h>
#include <signal.h>
#include <stdio.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/wait.h>
#include <unistd.h>

#include "hamlib/rig.h"
#include "hamlib/rig_state.h"
#include "cache.h"
#include "testicomdual.h"

static int bind_loopback(unsigned *port)
{
    struct sockaddr_in address = { .sin_family = AF_INET,
        .sin_addr.s_addr = htonl(INADDR_LOOPBACK)
    };
    socklen_t length = sizeof(address);
    int fd = socket(AF_INET, SOCK_STREAM, 0);

    if (fd < 0) { return -1; }

    if (bind(fd, (struct sockaddr *)&address, length) != 0
            || getsockname(fd, (struct sockaddr *)&address, &length) != 0)
    {
        close(fd);
        return -1;
    }

    *port = ntohs(address.sin_port);
    return fd;
}

static int check_legacy(RIG *rig, const struct dual_peer *peer)
{
    freq_t freq;
    rmode_t mode;
    pbwidth_t width;
    split_t split;
    vfo_t tx_vfo;

    if (rig_get_freq(rig, RIG_VFO_SUB, &freq) != -RIG_ENAVAIL
            || rig_set_freq(rig, RIG_VFO_SUB, 145300000) != -RIG_ENAVAIL
            || rig_get_mode(rig, RIG_VFO_SUB, &mode, &width) != -RIG_ENAVAIL
            || rig_set_mode(rig, RIG_VFO_SUB, RIG_MODE_LSB, 2100) != -RIG_ENAVAIL
            || rig_get_freq(rig, RIG_VFO_CURR, &freq) != RIG_OK
            || freq != 145100000 || peer->band)
    {
        fprintf(stderr, "Legacy connection misdirected a targeted command\n");
        return 1;
    }

    if (rig_get_split_vfo(rig, RIG_VFO_CURR, &split, &tx_vfo) != RIG_OK
            || rig_set_vfo(rig, RIG_VFO_SUB) != RIG_OK || !peer->band
            || rig_set_freq(rig, RIG_VFO_CURR, 435300000) != RIG_OK
            || rig_get_freq(rig, RIG_VFO_CURR, &freq) != RIG_OK
            || freq != 435300000)
    {
        fprintf(stderr, "Legacy current-VFO commands failed\n");
        return 1;
    }

    return 0;
}

static int check_exchange(RIG *rig, struct dual_peer *peer)
{
    char info[1024] = { 0 };
    freq_t a, b;

    if (rig_set_cache_timeout_ms(rig, HAMLIB_CACHE_ALL, 60000) != RIG_OK
            || rig_set_vfo(rig, RIG_VFO_MAIN_A) != RIG_OK
            || rig_get_freq(rig, RIG_VFO_MAIN_A, &a) != RIG_OK || a != 145100000
            || rig_get_freq(rig, RIG_VFO_SUB_B, &b) != RIG_OK || b != 435200000)
    {
        fprintf(stderr, "Could not populate Main A and Sub B before exchange\n");
        return 1;
    }

    int bands = peer->band_selections;
    int letters = peer->letter_selections;
    peer->band = 1;

    if (rig_get_rig_info(rig, info, sizeof(info)) != RIG_OK
            || !strstr(info, "VFO=VFOB Freq=435200000 ")
            || peer->band_selections != bands || peer->letter_selections != letters)
    {
        fprintf(stderr, "Remote report did not follow the panel: %s\n", info);
        return 1;
    }

    if (rig_vfo_op(rig, RIG_VFO_CURR, RIG_OP_XCHG) != RIG_OK
            || peer->exchanges != 1
            || rig_get_freq(rig, RIG_VFO_MAIN_A, &a) != RIG_OK || a != 435100000
            || rig_get_freq(rig, RIG_VFO_SUB_B, &b) != RIG_OK || b != 145200000)
    {
        fprintf(stderr, "Remote exchange left stale frequencies in cache\n");
        return 1;
    }

    return 0;
}

static int check_client(unsigned port, struct dual_peer *peer,
                        int vfo_mode, vfo_t initial)
{
    char path[32];
    freq_t sub = 0, b = 0;
    int status;
    int failed = 1;
    RIG *rig = rig_init(RIG_MODEL_NETRIGCTL);

    if (!rig) { return 1; }

    snprintf(path, sizeof(path), "127.0.0.1:%u", port);

    if (rig_set_conf(rig, rig_token_lookup(rig, "rig_pathname"), path) != RIG_OK)
    {
        goto cleanup;
    }

    /* The daemon opens the radio before it starts listening. */
    for (int i = 0; (status = rig_open(rig)) != RIG_OK; i++)
    {
        if (status != -RIG_EIO || i == 100)
        {
            fprintf(stderr, "Could not open netrigctl on %s: %s\n", path,
                    rigerror(status));
            goto cleanup;
        }

        usleep(50000);
    }

    if (STATE(rig)->vfo_opt != vfo_mode || !VFO_HAS_DUAL)
    {
        fprintf(stderr, "Expected VFO mode %d and all four IC-9700 slots\n",
                vfo_mode);
    }
    else if (peer->letter_selections || peer->band_selections || peer->exchanges)
    {
        fprintf(stderr, "Opening rigctld or NET rigctl changed %s\n",
                rig_strvfo(initial));
    }
    else if (!vfo_mode)
    {
        failed = check_legacy(rig, peer);
    }
    else if (initial == RIG_VFO_MEM || initial == RIG_VFO_SUB_B)
    {
        freq_t freq;
        freq_t expected = initial == RIG_VFO_MEM ? 145450000 : 435200000;

        if (rig_get_freq(rig, RIG_VFO_CURR, &freq) != RIG_OK || freq != expected)
        {
            fprintf(stderr, "Wrong current frequency after open on %s\n",
                    rig_strvfo(initial));
        }
        else
        {
            failed = initial == RIG_VFO_SUB_B ? check_exchange(rig, peer) : 0;
        }
    }
    else if (rig_set_cache_timeout_ms(rig, HAMLIB_CACHE_ALL, 60000) != RIG_OK
             || rig_get_freq(rig, RIG_VFO_SUB, &sub) != RIG_OK
             || rig_get_freq(rig, RIG_VFO_B, &b) != RIG_OK
             || sub != 435100000 || b != 145200000
             || peer->band || peer->invalid_target)
    {
        fprintf(stderr, "Expected Sub A then Main B, got %.0f and %.0f, "
                        "band %d, invalid target %d\n", sub, b,
                peer->band, peer->invalid_target);
    }
    else if (rig_set_split_vfo(rig, RIG_VFO_MAIN, RIG_SPLIT_ON,
                               RIG_VFO_SUB) != RIG_OK || !rig_get_cache_satmode(rig))
    {
        fprintf(stderr, "Satellite mode did not follow receiver split\n");
    }
    else
    {
        rig_close(rig);

        if (rig_open(rig) != RIG_OK)
        {
            fprintf(stderr, "Could not reopen netrigctl in satellite mode\n");
            goto cleanup;
        }

        if (!rig_get_cache_satmode(rig)
                || rig_set_split_vfo(rig, RIG_VFO_A, RIG_SPLIT_ON, RIG_VFO_B) != RIG_OK
                || rig_get_cache_satmode(rig))
        {
            fprintf(stderr, "Satellite mode lost on reopen or A/B split\n");
        }
        else if (rig_set_vfo_opt(rig, 0) != RIG_OK
                 || rig_get_freq(rig, RIG_VFO_SUB, &sub) != -RIG_ENAVAIL)
        {
            fprintf(stderr, "Explicit VFO allowed after disabling VFO mode\n");
        }
        else
        {
            failed = 0;
        }
    }

    rig_close(rig);
cleanup:
    rig_cleanup(rig);
    return failed;
}

static int check_daemon(int vfo_mode, vfo_t initial)
{
    unsigned radio_port, daemon_port;
    char path[32], port[16];
    struct dual_peer peer =
    {
        .fd = -1,
        .band = initial == RIG_VFO_SUB_B,
        .letter = { initial == RIG_VFO_MAIN_B, initial == RIG_VFO_SUB_B },
        .memory = initial == RIG_VFO_MEM
    };
    pthread_t thread;
    int failed = 1;
    int listener = bind_loopback(&radio_port);
    int reserved = bind_loopback(&daemon_port);
    struct pollfd pending = { .fd = listener, .events = POLLIN };

    if (listener < 0 || reserved < 0 || listen(listener, 1) != 0)
    {
        perror("loopback setup");
        return 1;
    }

    snprintf(path, sizeof(path), "127.0.0.1:%u", radio_port);
    snprintf(port, sizeof(port), "%u", daemon_port);
    close(reserved);
    pid_t pid = fork();

    if (pid < 0)
    {
        perror("fork");
        return 1;
    }

    if (pid == 0)
    {
        close(listener);
        execl("./rigctld", "rigctld", "-m", "3081", "-T", "127.0.0.1",
              "-t", port, "-r", path, "-C", "cache_timeout=60000",
              vfo_mode ? "-o" : (char *)NULL,
              (char *)NULL);
        _exit(127);
    }

    signal(SIGPIPE, SIG_IGN);

    if (poll(&pending, 1, 10000) > 0 && (pending.revents & POLLIN))
    {
        peer.fd = accept(listener, NULL, NULL);
    }

    close(listener);

    if (peer.fd < 0 || pthread_create(&thread, NULL, run_dual_peer, &peer) != 0)
    {
        fprintf(stderr, "Could not connect rigctld to the CI-V peer\n");
    }
    else
    {
        rig_set_debug(RIG_DEBUG_NONE);
        failed = check_client(daemon_port, &peer, vfo_mode, initial);
        shutdown(peer.fd, SHUT_RDWR);
        pthread_join(thread, NULL);
    }

    if (peer.fd >= 0) { close(peer.fd); }

    kill(pid, SIGTERM);

    for (int i = 0; i < 100; i++)
    {
        if (waitpid(pid, NULL, WNOHANG) == pid) { return failed; }

        usleep(50000);
    }

    kill(pid, SIGKILL);
    waitpid(pid, NULL, 0);
    return 1;
}

int main(void)
{
    return check_daemon(1, RIG_VFO_MAIN_B)
           || check_daemon(1, RIG_VFO_SUB_B)
           || check_daemon(1, RIG_VFO_MEM)
           || check_daemon(0, RIG_VFO_MAIN_A);
}

#endif
