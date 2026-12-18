/* SPDX-License-Identifier: LGPL-2.1-or-later */
/* Manual IC-9700 LAN audio check. Never key the radio or change VOX. */

#include "hamlib/config.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#ifdef _WIN32
#include <winsock2.h>
#include <ws2tcpip.h>
#else
#include <arpa/inet.h>
#endif

#include "hamlib/rig.h"
#include "hamlib/riglist.h"
#include "frame.h"
#include "icom_defs.h"

enum
{
    RATE = 48000,
    FRAME_SAMPLES = RATE / 50,
    RX_BYTES = 16384,
    TIMEOUT_MS = 2000
};

static int check(const char *operation, int result)
{
    if (result == RIG_OK) { return 1; }

    fprintf(stderr, "%s failed (%d): %s\n", operation, result,
            rigerror2(result));
    return 0;
}

/* Read the exact CI-V status. A cached value or an unknown status byte
 * normalized to OFF cannot establish that the radio is in receive. */
static int require_status(RIG *rig, const char *name,
                          const unsigned char *query, int size, int expected)
{
    unsigned char reply[MAXFRAMELEN];
    int length;
    int ret = icom_transaction(rig, query[0], query[1], query + 2, size - 2,
                               reply, &length);

    if (!check(name, ret)) { return 0; }

    if (length != size + 1 || memcmp(reply, query, size) != 0
            || reply[size] != expected)
    {
        fprintf(stderr, "Cannot confirm %s is %s. Stopping.\n", name,
                expected ? "ON" : "OFF");
        return 0;
    }

    return 1;
}

static int receiving(RIG *rig)
{
    /* IC-9700 CI-V reference, SET > Function > PTT Lock (0042). */
    static const unsigned char lock[] = { C_CTL_MEM, S_MEM_PARM, 0x00, 0x42 };
    static const unsigned char vox[] = { C_CTL_FUNC, S_FUNC_VOX };
    static const unsigned char ptt[] = { C_CTL_PTT, S_PTT };

    return require_status(rig, "PTT Lock", lock, sizeof(lock), 1)
           && require_status(rig, "VOX", vox, sizeof(vox), 0)
           && require_status(rig, "PTT", ptt, sizeof(ptt), 0);
}

static int open_audio(RIG *rig, rig_stream_type_t type, rig_stream_t **stream)
{
    struct rig_stream_config *config = rig_stream_config_alloc();

    if (!config) { return check("stream config", -RIG_ENOMEM); }

    config->type = type;
    config->format = RIG_STREAM_FORMAT_PCM_S16;
    config->sample_rate = RATE;
    config->channels = 1;
    config->require_native = RIG_STREAM_CONV_ALL;

    if (type == RIG_STREAM_TYPE_AUDIO_RX) { config->buffer_bytes = RX_BYTES; }

    int ret = rig_stream_open(rig, config, stream);
    rig_stream_config_free(config);
    return check(type == RIG_STREAM_TYPE_AUDIO_RX ? "RX open" : "TX open", ret);
}

/* Buffered samples from before TX close do not prove RX is still running. */
static int read_fresh(RIG *rig, rig_stream_t *rx)
{
    unsigned char samples[RX_BYTES];
    size_t bytes = 0;
    int ret = rig_stream_read(rig, rx, samples, sizeof(samples), &bytes, 0, NULL);

    if (ret != -RIG_ETIMEOUT && !check("RX poll", ret)) { return 0; }

    ret = rig_stream_read(rig, rx, samples, sizeof(samples), &bytes,
                          TIMEOUT_MS, NULL);

    if (!check("RX read", ret)) { return 0; }

    if (!bytes)
    {
        fprintf(stderr, "Empty RX read\n");
        return 0;
    }

    printf("  RX received %zu new bytes\n", bytes);
    return 1;
}

static int submit_silence(RIG *rig, rig_stream_t *tx)
{
    static const int16_t silence[FRAME_SAMPLES] = { 0 };
    struct rig_stream_stats stats;
    size_t written = 0;

    if (!receiving(rig)
            || !check("TX write", rig_stream_write(rig, tx, silence,
                    sizeof(silence), &written, TIMEOUT_MS, NULL)))
    {
        return 0;
    }

    if (written != sizeof(silence))
    {
        fprintf(stderr, "Short TX write (%zu of %zu bytes)\n",
                written, sizeof(silence));
        return 0;
    }

    int ret = rig_stream_drain(rig, tx, 0);

    if (ret == -RIG_ETIMEOUT)
    {
        puts("  TX still pending at first drain poll");
        ret = rig_stream_drain(rig, tx, TIMEOUT_MS);
    }

    if (!check("TX drain", ret) || !receiving(rig)
            || !check("TX stats", rig_stream_get_stats(rig, tx, &stats)))
    {
        return 0;
    }

    printf("  %zu silent bytes drained, PTT Lock on, PTT and VOX off, "
           "TX overruns=%u underruns=%u failure=%u\n",
           written, stats.overruns, stats.underruns, stats.fail_reason);
    return !stats.overruns && !stats.underruns && !stats.fail_reason;
}

static int exercise_streams(RIG *rig)
{
    rig_stream_t *rx, *tx;
    int ok;

    if (!receiving(rig) || !open_audio(rig, RIG_STREAM_TYPE_AUDIO_RX, &rx))
    {
        return 0;
    }

    ok = read_fresh(rig, rx);

    for (int pass = 1; ok && pass <= 2; pass++)
    {
        printf("TX open %d with RX active\n", pass);

        if (!open_audio(rig, RIG_STREAM_TYPE_AUDIO_TX, &tx))
        {
            ok = 0;
            break;
        }

        ok = submit_silence(rig, tx);

        if (!check("TX close", rig_stream_close(rig, tx))) { ok = 0; }

        ok = ok && read_fresh(rig, rx) && receiving(rig);
    }

    if (!check("RX close", rig_stream_close(rig, rx))) { ok = 0; }

    return ok && receiving(rig);
}

static int configure(RIG *rig, const char *key, const char *value)
{
    return check(key, rig_set_conf(rig, rig_token_lookup(rig, key), value));
}

static int session(const char *host, const char *port, const char *user,
                   const char *password)
{
    RIG *rig = rig_init(RIG_MODEL_IC9700NET);

    if (!rig) { return check("IC-9700 init", -RIG_ECONF); }

    int ok = configure(rig, "rig_pathname", host)
             && configure(rig, "net_control_port", port)
             && configure(rig, "net_username", user)
             && configure(rig, "net_password", password)
             && check("rig open", rig_open(rig));

    if (ok)
    {
        ok = exercise_streams(rig);

        if (!check("rig close", rig_close(rig))) { ok = 0; }
    }

    if (!check("rig cleanup", rig_cleanup(rig))) { ok = 0; }

    return ok;
}

int main(int argc, char **argv)
{
    struct in_addr address;
    const char *port = argc == 4 ? argv[3] : "50001";
    const char *user = getenv("HAMLIB_ICOM_USER");
    const char *password = getenv("HAMLIB_ICOM_PASSWORD");

    if ((argc != 3 && argc != 4) || strcmp(argv[1], "--unkeyed") != 0
            || inet_pton(AF_INET, argv[2], &address) != 1
            || (ntohl(address.s_addr) >> 24) == 0
            || (ntohl(address.s_addr) >> 24) >= 224
            || !*port || strlen(port) > 5
            || strspn(port, "0123456789") != strlen(port)
            || atoi(port) < 1 || atoi(port) > 65535)
    {
        fprintf(stderr, "Usage: %s --unkeyed IPv4 [control-port]\n"
                        "IC-9700 only. Turn PTT Lock ON and VOX OFF.\n"
                        "Disable other keying sources and use a suitable dummy load.\n",
                argv[0]);
        return 2;
    }

    if (!user || !*user || strlen(user) > 16
            || !password || !*password || strlen(password) > 16)
    {
        fprintf(stderr, "Set HAMLIB_ICOM_USER and HAMLIB_ICOM_PASSWORD "
                        "(1 to 16 bytes each)\n");
        return 2;
    }

    rig_set_debug(RIG_DEBUG_NONE);
    setvbuf(stdout, NULL, _IONBF, 0);

    for (int i = 1; i <= 2; i++)
    {
        printf("IC-9700 network session %d\n", i);

        if (!session(argv[2], port, user, password)) { return EXIT_FAILURE; }
    }

    puts("PASS: local TX submission, RX continuity, reopen and reconnect");
    return EXIT_SUCCESS;
}
