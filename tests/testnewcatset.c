/*
 * Hamlib Yaesu NewCAT command transaction tests
 * Copyright (c) 2026 by Hamlib Team
 *
 * This library is free software; you can redistribute it and/or
 * modify it under the terms of the GNU Lesser General Public
 * License as published by the Free Software Foundation; either
 * version 2.1 of the License, or (at your option) any later version.
 */

#include <locale.h>
#include <math.h>
#include <pthread.h>
#include <stdio.h>
#include <math.h>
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

extern struct rig_caps ft710_caps;
extern struct rig_caps ft9000_caps;
extern struct rig_caps ft891_caps;
extern struct rig_caps ft991_caps;
extern struct rig_caps ftx1_caps;

enum peer_response
{
    PEER_SUCCESS,
    PEER_REJECT,
    PEER_TIMEOUT
};

enum set_action
{
    ACTION_TUNE,
    ACTION_TUNER_OFF,
    ACTION_TUNER_ON
};

struct peer_case
{
    int fd;
    const char *set_command;
    const char *verify_command;
    const char *verify_response;
    enum peer_response response;
    int status;
};

struct query_case
{
    int fd;
    int status;
};

struct cat_exchange
{
    const char *command;
    const char *reply;
};

struct cat_script
{
    int fd;
    const struct cat_exchange *exchanges;
    size_t count;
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

static int write_test_socket(int fd, const void *buffer, size_t length)
{
#ifdef _WIN32
    return send((SOCKET) fd, buffer, (int) length, 0);
#else
    return (int) write(fd, buffer, length);
#endif
}

static int wait_test_socket(int fd, int timeout_ms)
{
    fd_set read_fds;
    struct timeval timeout = { timeout_ms / 1000,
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

    if (listener == INVALID_SOCKET)
    {
        return -1;
    }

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
        if (client != INVALID_SOCKET)
        {
            closesocket(client);
        }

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

        if (wait_test_socket(fd, timeout_ms) != 1)
        {
            return -1;
        }

        count = read_test_socket(fd, buffer + used, 1);

        if (count != 1)
        {
            return -1;
        }

        if (buffer[used++] == ';')
        {
            buffer[used] = '\0';
            return 0;
        }
    }

    return -1;
}

static int write_all(int fd, const char *buffer)
{
    size_t length = strlen(buffer);
    size_t written = 0;

    while (written < length)
    {
        int count = write_test_socket(fd, buffer + written, length - written);

        if (count <= 0)
        {
            return -1;
        }

        written += (size_t)count;
    }

    return 0;
}

static void *run_cat_script(void *arg)
{
    struct cat_script *script = arg;
    char command[32];

    for (size_t i = 0; i < script->count; i++)
    {
        const struct cat_exchange *exchange = &script->exchanges[i];

        if (read_frame(script->fd, command, sizeof(command), 2000) != 0)
        {
            fprintf(stderr, "CAT: timed out waiting for %s\n", exchange->command);
            return NULL;
        }

        if (strcmp(command, exchange->command) != 0)
        {
            fprintf(stderr, "CAT: expected %s, got %s\n", exchange->command, command);
            return NULL;
        }

        if (exchange->reply && write_all(script->fd, exchange->reply) != 0)
        {
            return NULL;
        }
    }

    script->status = 0;
    return NULL;
}

static void *run_set_peer(void *arg)
{
    struct peer_case *test = arg;
    char command[32];

    test->status = -1;

    if (read_frame(test->fd, command, sizeof(command), 2000) != 0
            || strcmp(command, test->set_command) != 0)
    {
        return NULL;
    }

    if (test->response == PEER_REJECT && write_all(test->fd, "?;") != 0)
    {
        return NULL;
    }

    if (read_frame(test->fd, command, sizeof(command), 2000) != 0
            || strcmp(command, test->verify_command) != 0)
    {
        return NULL;
    }

    if (test->response != PEER_TIMEOUT
            && write_all(test->fd, test->verify_response) != 0)
    {
        return NULL;
    }

    if (test->response == PEER_TIMEOUT
            && read_frame(test->fd, command, sizeof(command), 400) == 0)
    {
        return NULL;
    }

    test->status = 0;
    return NULL;
}

static void *run_query_peer(void *arg)
{
    struct query_case *test = arg;
    char command[32];

    test->status = -1;

    if (read_frame(test->fd, command, sizeof(command), 2000) != 0
            || strcmp(command, "FA;") != 0
            || write_all(test->fd, "FA014074000;") != 0)
    {
        return NULL;
    }

    test->status = 0;
    return NULL;
}

static int invoke_set(RIG *rig, enum set_action action)
{
    switch (action)
    {
    case ACTION_TUNE:
        return rig->caps->vfo_op(rig, RIG_VFO_A, RIG_OP_TUNE);

    case ACTION_TUNER_OFF:
        return rig->caps->set_func(rig, RIG_VFO_A, RIG_FUNC_TUNER, 0);

    case ACTION_TUNER_ON:
        return rig->caps->set_func(rig, RIG_VFO_A, RIG_FUNC_TUNER, 1);
    }

    return -RIG_EINVAL;
}

static int socket_is_empty(int fd)
{
    return wait_test_socket(fd, 0) == 0;
}

static int run_case(const char *name, rig_model_t model,
                    enum set_action action, const char *set_command,
                    enum peer_response response, int expected,
                    int fast_commands, int verify_followup)
{
    int sockets[2];
    pthread_t thread;
    struct peer_case test =
    {
        .fd = -1,
        .set_command = set_command,
        .verify_command = model == RIG_MODEL_FT9000 ? "AI;" : "ID;",
        .verify_response = model == RIG_MODEL_FT9000 ? "AI0;" :
                           model == RIG_MODEL_FT891 ? "ID0650;" : "ID0000;",
        .response = response,
        .status = -1
    };
    RIG *rig;
    int retval;

    if (open_test_connection(sockets) != 0)
    {
        perror("test socket setup");
        return 1;
    }

    rig = rig_init(model);

    if (rig == NULL)
    {
        close_test_socket(sockets[0]);
        close_test_socket(sockets[1]);
        return 1;
    }

    RIGPORT(rig)->fd = sockets[0];
    RIGPORT(rig)->type.rig = RIG_PORT_NETWORK;
    RIGPORT(rig)->timeout = expected == -RIG_ETIMEOUT ? 100 : 1000;
    RIGPORT(rig)->retry = 3;
    test.fd = sockets[1];

    if (fast_commands
            && rig_set_conf(rig,
                            rig_token_lookup(rig, "fast_commands_token"),
                            "1") != RIG_OK)
    {
        fprintf(stderr, "%s: failed to enable fast commands\n", name);
        RIGPORT(rig)->fd = -1;
        rig_cleanup(rig);
        close_test_socket(sockets[0]);
        close_test_socket(sockets[1]);
        return 1;
    }

    if (pthread_create(&thread, NULL, run_set_peer, &test) != 0)
    {
        RIGPORT(rig)->fd = -1;
        rig_cleanup(rig);
        close_test_socket(sockets[0]);
        close_test_socket(sockets[1]);
        return 1;
    }

    retval = invoke_set(rig, action);
    pthread_join(thread, NULL);

    if (test.status != 0 || retval != expected)
    {
        fprintf(stderr, "%s: expected %d, got %d (peer status %d)\n",
                name, expected, retval, test.status);
        RIGPORT(rig)->fd = -1;
        rig_cleanup(rig);
        close_test_socket(sockets[0]);
        close_test_socket(sockets[1]);
        return 1;
    }

    if (response == PEER_REJECT && !socket_is_empty(sockets[0]))
    {
        fprintf(stderr, "%s: synchronization response was left unread\n", name);
        RIGPORT(rig)->fd = -1;
        rig_cleanup(rig);
        close_test_socket(sockets[0]);
        close_test_socket(sockets[1]);
        return 1;
    }

    if (verify_followup)
    {
        struct query_case query = { .fd = sockets[1], .status = -1 };
        freq_t frequency = 0;

        if (pthread_create(&thread, NULL, run_query_peer, &query) != 0)
        {
            RIGPORT(rig)->fd = -1;
            rig_cleanup(rig);
            close_test_socket(sockets[0]);
            close_test_socket(sockets[1]);
            return 1;
        }

        retval = rig->caps->get_freq(rig, RIG_VFO_A, &frequency);
        pthread_join(thread, NULL);

        if (query.status != 0 || retval != RIG_OK || frequency != 14074000)
        {
            fprintf(stderr,
                    "%s follow-up: expected 0/14074000, got %d/%g (peer %d)\n",
                    name, retval, frequency, query.status);
            RIGPORT(rig)->fd = -1;
            rig_cleanup(rig);
            close_test_socket(sockets[0]);
            close_test_socket(sockets[1]);
            return 1;
        }
    }

    RIGPORT(rig)->fd = -1;
    rig_cleanup(rig);
    close_test_socket(sockets[0]);
    close_test_socket(sockets[1]);
    return 0;
}

static int run_cat_case(const char *name, rig_model_t model,
                        const struct cat_exchange *exchanges, size_t count,
                        int (*exercise)(RIG *))
{
    int sockets[2];
    pthread_t thread;
    struct cat_script script = { .exchanges = exchanges, .count = count, .status = -1 };
    RIG *rig;
    int ret = -RIG_EINTERNAL;

    if (open_test_connection(sockets) != 0)
    {
        perror("test socket setup");
        return 1;
    }

    rig = rig_init(model);

    if (rig != NULL)
    {
        RIGPORT(rig)->fd = sockets[0];
        RIGPORT(rig)->type.rig = RIG_PORT_NETWORK;
        RIGPORT(rig)->timeout = 300;
        RIGPORT(rig)->retry = 0;
        /* the script answers at once; the radio's 50 ms gap only slows it */
        RIGPORT(rig)->post_write_delay = 5;
        STATE(rig)->auto_power_on = 0;
        script.fd = sockets[1];

        if (pthread_create(&thread, NULL, run_cat_script, &script) == 0)
        {
            ret = rig->caps->rig_open(rig);

            if (ret == RIG_OK)
            {
                ret = exercise(rig);
            }

            pthread_join(thread, NULL);
        }

        RIGPORT(rig)->fd = -1;
        rig_cleanup(rig);
    }

    /* every reply read, and nothing sent that the script didn't expect */
    if (ret == RIG_OK && script.status == 0
            && (!socket_is_empty(sockets[0]) || !socket_is_empty(sockets[1])))
    {
        fprintf(stderr, "%s: CAT data left unread (rig side %d, radio side %d)\n",
                name, !socket_is_empty(sockets[0]), !socket_is_empty(sockets[1]));
        ret = -RIG_EPROTO;
    }

    close_test_socket(sockets[0]);
    close_test_socket(sockets[1]);

    if (ret != RIG_OK || script.status != 0)
    {
        fprintf(stderr, "%s: rig status %d, CAT script status %d\n",
                name, ret, script.status);
        return 1;
    }

    return 0;
}

static int run_ftx1_case(const char *name, const struct cat_exchange *exchanges,
                         size_t count, int (*exercise)(RIG *))
{
    return run_cat_case(name, RIG_MODEL_FTX1, exchanges, count, exercise);
}

static int set_ft991_clock(RIG *rig)
{
    return rig_set_clock(rig, 2026, 12, 17, 12, 34, 56, 0.0, -330);
}

static int test_ft991_clock(void)
{
    static const struct cat_exchange exchanges[] =
    {
        { "AI;", "AI0;" }, { "ID;", "ID0670;" },
        { "EX0321;", NULL }, { "EX032;", "EX0321;" },
        { "DT020261217;", NULL }, { "ID;", "ID0670;" },
        { "DT1123456;", NULL }, { "ID;", "ID0670;" },
        { "DT2-0330;", NULL }, { "ID;", "ID0670;" },
    };

    return run_cat_case("FT-991A negative clock offset", RIG_MODEL_FT991,
                        exchanges, sizeof(exchanges) / sizeof(exchanges[0]),
                        set_ft991_clock);
}

static int expect_ftx1_meter(RIG *rig, setting_t setting, float expected)
{
    value_t level = { .f = -1.0f };
    int ret = rig->caps->get_level(rig, RIG_VFO_MAIN, setting, &level);

    if (ret != RIG_OK)
    {
        return ret;
    }

    if (level.f != expected)
    {
        fprintf(stderr, "FTX-1 %s: expected %g, got %g\n",
                rig_strlevel(setting), expected, level.f);
        return -RIG_EPROTO;
    }

    return RIG_OK;
}

static int set_ftx1_ext_parm(RIG *rig, const char *name, float value,
                             int expected)
{
    const struct confparams *cfp = rig_ext_lookup(rig, name);
    value_t val = { .f = value };
    int ret;

    if (cfp == NULL)
    {
        fprintf(stderr, "FTX-1 %s: no such ext parm\n", name);
        return -RIG_EINVAL;
    }

    ret = rig->caps->set_ext_parm(rig, cfp->token, val);

    if (ret != expected)
    {
        fprintf(stderr, "FTX-1 %s %g: expected %d, got %d\n", name, value,
                expected, ret);
        return -RIG_EPROTO;
    }

    return RIG_OK;
}

static int get_ftx1_ext_parm(RIG *rig, const char *name, float expected)
{
    const struct confparams *cfp = rig_ext_lookup(rig, name);
    value_t val = { .f = -1 };
    int ret = cfp ? rig->caps->get_ext_parm(rig, cfp->token, &val)
              : -RIG_EINVAL;

    if (ret != RIG_OK || val.f != expected)
    {
        fprintf(stderr, "FTX-1 %s: expected %g, got %d/%g\n", name, expected,
                ret, val.f);
        return -RIG_EPROTO;
    }

    return RIG_OK;
}

/*
 * The Field head's MAX POWER menus take tenths of a watt, 5-100 on HF and
 * 50 MHz; the 144 and 430 MHz repeater shifts take 50 kHz steps, 0-2000.
 * Values out of range are refused without anything being sent.
 */
static int set_ftx1_ext_parm_units(RIG *rig)
{
    int ret = set_ftx1_ext_parm(rig, "TXGEN_HF_MAX_PWR", 100, RIG_OK);

    ret = ret != RIG_OK ? ret
          : set_ftx1_ext_parm(rig, "TXGEN_50M_MAX_PWR", 90, RIG_OK);
    ret = ret != RIG_OK ? ret
          : set_ftx1_ext_parm(rig, "TXGEN_HF_MAX_PWR", 5, RIG_OK);
    ret = ret != RIG_OK ? ret
          : set_ftx1_ext_parm(rig, "TXGEN_HF_MAX_PWR", 101, -RIG_EINVAL);
    ret = ret != RIG_OK ? ret
          : set_ftx1_ext_parm(rig, "TXGEN_50M_MAX_PWR", 101, -RIG_EINVAL);
    ret = ret != RIG_OK ? ret
          : set_ftx1_ext_parm(rig, "TXGEN_HF_MAX_PWR", 4, -RIG_EINVAL);
    ret = ret != RIG_OK ? ret
          : set_ftx1_ext_parm(rig, "TXGEN_50M_MAX_PWR", 4, -RIG_EINVAL);
    ret = ret != RIG_OK ? ret : get_ftx1_ext_parm(rig, "TXGEN_HF_MAX_PWR", 100);
    ret = ret != RIG_OK ? ret
          : set_ftx1_ext_parm(rig, "FM_RPT_SHIFT_144", 2000, RIG_OK);
    ret = ret != RIG_OK ? ret
          : set_ftx1_ext_parm(rig, "FM_RPT_SHIFT_430", 2001, -RIG_EINVAL);
    ret = ret != RIG_OK ? ret : get_ftx1_ext_parm(rig, "FM_RPT_SHIFT_144", 12);
    /* a value in watts, or no number at all, is refused, not truncated */
    ret = ret != RIG_OK ? ret
          : set_ftx1_ext_parm(rig, "TXGEN_HF_MAX_PWR", 9.5f, -RIG_EINVAL);
    ret = ret != RIG_OK ? ret
          : set_ftx1_ext_parm(rig, "TXGEN_HF_MAX_PWR", 1e10f, -RIG_EINVAL);
    ret = ret != RIG_OK ? ret
          : set_ftx1_ext_parm(rig, "TXGEN_HF_MAX_PWR", NAN, -RIG_EINVAL);
    /* the radio takes 3 digits for the DCS code and 2 for auto power off */
    ret = ret != RIG_OK ? ret
          : set_ftx1_ext_parm(rig, "FM_DCS_CODE", 5, RIG_OK);
    ret = ret != RIG_OK ? ret
          : set_ftx1_ext_parm(rig, "DISP_AUTO_PWR_OFF", 4, RIG_OK);
    /* the radio rounds an AGC delay down to its 20 ms step; refused here */
    ret = ret != RIG_OK ? ret
          : set_ftx1_ext_parm(rig, "SSB_AGC_FAST", 310, -RIG_EINVAL);
    return ret != RIG_OK ? ret
           : set_ftx1_ext_parm(rig, "SSB_AGC_FAST", 320, RIG_OK);
}

/* an EX setting the radio takes: AI fence, setting, readback, ID */
#define FTX1_EX_SET(set, addr, value) \
        { "AI;", "AI0;" }, \
        { set, NULL }, \
        { addr ";", addr value ";" }, \
        { "ID;", "ID0840;" }

#define FTX1_EX_SPA1_OPEN \
        { "AI;", "AI0;" }, \
        { "ID;", "ID0840;" }, \
        { "PC;", "PC2100;" }, \
        { "VE4;", "VE40110;" }

/* 16 unrequested frames, and 256: more than an EX setting's exchange reads */
#define FTX1_FA_FLOOD "FA014074000;FA014074000;FA014074000;FA014074000;" \
        "FA014074000;FA014074000;FA014074000;FA014074000;" \
        "FA014074000;FA014074000;FA014074000;FA014074000;" \
        "FA014074000;FA014074000;FA014074000;FA014074000;"
#define FTX1_FA_FLOOD256 FTX1_FA_FLOOD FTX1_FA_FLOOD FTX1_FA_FLOOD \
        FTX1_FA_FLOOD FTX1_FA_FLOOD FTX1_FA_FLOOD FTX1_FA_FLOOD FTX1_FA_FLOOD \
        FTX1_FA_FLOOD FTX1_FA_FLOOD FTX1_FA_FLOOD FTX1_FA_FLOOD FTX1_FA_FLOOD \
        FTX1_FA_FLOOD FTX1_FA_FLOOD FTX1_FA_FLOOD

/*
 * The script opens as an SPA-1; the Field head's menus are writable whichever
 * head is attached.
 */
static int test_ftx1_ext_parm_units(void)
{
    static const struct cat_exchange exchanges[] =
    {
        FTX1_EX_SPA1_OPEN,
        FTX1_EX_SET("EX030503100;", "EX030503", "100"),
        FTX1_EX_SET("EX030504090;", "EX030504", "090"),
        FTX1_EX_SET("EX030503005;", "EX030503", "005"),
        { "EX030503;", "EX030503100;" },
        FTX1_EX_SET("EX0103182000;", "EX010318", "2000"),
        { "EX010318;", "EX0103180012;" },
        FTX1_EX_SET("EX010322005;", "EX010322", "005"),
        FTX1_EX_SET("EX04010704;", "EX040107", "04"),
        FTX1_EX_SET("EX0101040320;", "EX010104", "0320"),
    };

    return run_ftx1_case("FTX-1 ext parm units", exchanges,
                         sizeof(exchanges) / sizeof(exchanges[0]),
                         set_ftx1_ext_parm_units);
}

/* a repeater offset is rounded to the step of the band's shift menu */
static int set_ftx1_rptr_offs_steps(RIG *rig)
{
    static const shortfreq_t offs[] = { 105000, 104999, 519000 };

    for (size_t i = 0; i < sizeof(offs) / sizeof(offs[0]); i++)
    {
        int ret = rig->caps->set_rptr_offs(rig, RIG_VFO_MAIN, offs[i]);

        if (ret != RIG_OK)
        {
            fprintf(stderr, "FTX-1 set_rptr_offs %ld: expected 0, got %d\n",
                    (long) offs[i], ret);
            return -RIG_EPROTO;
        }
    }

    return RIG_OK;
}

static int test_ftx1_rptr_offs_steps(void)
{
    static const struct cat_exchange exchanges[] =
    {
        FTX1_EX_SPA1_OPEN,
        { "FA;", "FA029600000;" },
        FTX1_EX_SET("EX0103160110;", "EX010316", "0110"),
        { "FA;", "FA029600000;" },
        FTX1_EX_SET("EX0103160100;", "EX010316", "0100"),
        { "FA;", "FA051000000;" },
        FTX1_EX_SET("EX0103170520;", "EX010317", "0520"),
    };

    return run_ftx1_case("FTX-1 repeater offset steps", exchanges,
                         sizeof(exchanges) / sizeof(exchanges[0]),
                         set_ftx1_rptr_offs_steps);
}

/* a text value can't carry a ; or more characters than the item holds */
static int set_ftx1_text_values(RIG *rig)
{
    static const char *const values[] =
    {
        "AB;C", "ABCDEFGHIJK", "AB\tC", "AB\x7f", "AB\xe9"
    };
    char saved[64];
    int ret = RIG_OK;

    /* in a UTF-8 locale isprint() passes bytes like 0xE9; the check mustn't */
    snprintf(saved, sizeof(saved), "%s", setlocale(LC_CTYPE, NULL));

    if (setlocale(LC_CTYPE, "en_US.UTF-8") == NULL)
    {
        setlocale(LC_CTYPE, "C.UTF-8");
    }

    for (size_t i = 0; ret == RIG_OK && i < sizeof(values) / sizeof(values[0]);
            i++)
    {
        value_t text = { .cs = values[i] };
        int set = rig->caps->set_ext_parm(rig, 0x040101, text);  /* DISP_MY_CALL */

        if (set != -RIG_EINVAL)
        {
            fprintf(stderr, "FTX-1 DISP_MY_CALL '%s': expected %d, got %d\n",
                    values[i], -RIG_EINVAL, set);
            ret = -RIG_EPROTO;
        }
    }

    setlocale(LC_CTYPE, saved);
    return ret;
}

static int test_ftx1_text_values(void)
{
    static const struct cat_exchange exchanges[] =
    {
        { "AI;", "AI0;" },
        { "ID;", "ID0840;" },
        { "PC;", "PC2100;" },
        { "VE4;", "VE40110;" },
    };

    return run_ftx1_case("FTX-1 text values", exchanges,
                         sizeof(exchanges) / sizeof(exchanges[0]),
                         set_ftx1_text_values);
}

static int set_ftx1_dcs(RIG *rig, int expected)
{
    return set_ftx1_ext_parm(rig, "FM_DCS_CODE", 5, expected);
}

static int set_ftx1_dcs_ok(RIG *rig)
{
    return set_ftx1_dcs(rig, RIG_OK);
}

static int set_ftx1_dcs_rejected(RIG *rig)
{
    return set_ftx1_dcs(rig, -RIG_ERJCTED);
}

static int set_ftx1_dcs_garbled(RIG *rig)
{
    return set_ftx1_dcs(rig, -RIG_EPROTO);
}

static int set_ftx1_dcs_no_reply(RIG *rig)
{
    return set_ftx1_dcs(rig, -RIG_ETIMEOUT);
}

static int set_ftx1_fm_step_auto(RIG *rig)
{
    return set_ftx1_ext_parm(rig, "DIAL_FM_STEP", 6, RIG_OK);
}

/* text and signed items get no readback */
static int set_ftx1_text_and_signed(RIG *rig)
{
    value_t text = { .cs = "N0CALL" };
    value_t level = { .f = -5 };
    int ret = rig->caps->set_ext_parm(rig, 0x040101, text);  /* DISP_MY_CALL */

    if (ret != RIG_OK)
    {
        fprintf(stderr, "FTX-1 DISP_MY_CALL: expected 0, got %d\n", ret);
        return -RIG_EPROTO;
    }

    ret = rig->caps->set_ext_parm(rig, 0x010101, level);    /* SSB_AF_TREBLE */

    if (ret != -RIG_ERJCTED)
    {
        fprintf(stderr, "FTX-1 SSB_AF_TREBLE: expected %d, got %d\n",
                -RIG_ERJCTED, ret);
        return -RIG_EPROTO;
    }

    return RIG_OK;
}

/* the CAT port settings are sent unchecked */
static int set_ftx1_cat_ports(RIG *rig)
{
    static const char *const names[] =
    {
        "GEN_TUN_LIN_PORT", "GEN_CAT1_RATE", "GEN_CAT1_STOP_BIT", "GEN_CAT2_RATE",
        "GEN_CAT3_RATE", "PRE1_CAT1_RATE", "PRE1_STOP_BIT", "PRE2_CAT1_RATE",
        "PRE2_STOP_BIT", "PRE3_CAT1_RATE", "PRE3_STOP_BIT", "PRE4_CAT1_RATE",
        "PRE4_STOP_BIT", "PRE5_CAT1_RATE", "PRE5_STOP_BIT"
    };
    int ret = RIG_OK;

    for (size_t i = 0; ret == RIG_OK && i < sizeof(names) / sizeof(names[0]); i++)
    {
        ret = set_ftx1_ext_parm(rig, names[i], 0, RIG_OK);
    }

    return ret;
}

/* a repeater offset goes to the menu for the band of the frequency */
static int set_ftx1_rptr_offs(RIG *rig)
{
    int ret = rig->caps->set_rptr_offs(rig, RIG_VFO_MAIN, 600000);

    if (ret != RIG_OK)
    {
        fprintf(stderr, "FTX-1 set_rptr_offs: expected 0, got %d\n", ret);
        return -RIG_EPROTO;
    }

    return RIG_OK;
}

/*
 * An EX setting is checked with "AI; <setting> EX<address>; ID;": replies
 * before the AI reply are left from earlier commands, ?; is a rejection, the
 * EX reply must hold the value sent, and ID ends the exchange.
 */
static int test_ftx1_ex_set_checked(void)
{
    static const struct cat_exchange rejected[] =
    {
        FTX1_EX_SPA1_OPEN,
        { "AI;", "AI0;" },
        { "EX010322005;", "?;" },
        { "EX010322;", "EX010322000;" },
        { "ID;", "ID0840;" },
    };
    /*
     * refused, but the radio holds the value: it refuses FM DIAL STEP 4-6 over
     * CAT, Auto (6) included, even when it is set to it
     */
    static const struct cat_exchange refused_held[] =
    {
        FTX1_EX_SPA1_OPEN,
        { "AI;", "AI0;" },
        { "EX0306036;", "?;" },
        { "EX030603;", "EX0306036;" },
        { "ID;", "ID0840;" },
    };
    /* the radio won't read the item back, twice, but didn't refuse the setting */
    static const struct cat_exchange read_refused[] =
    {
        FTX1_EX_SPA1_OPEN,
        { "AI;", "AI0;" },
        { "EX010322005;", NULL },
        { "EX010322;", "?;" },
        { "ID;", "ID0840;" },
        { "AI;", "AI0;" },
        { "EX010322005;", NULL },
        { "EX010322;", "?;" },
        { "ID;", "ID0840;" },
    };
    /* a refused read counts only if it happens twice */
    static const struct cat_exchange garbled_unread[] =
    {
        FTX1_EX_SPA1_OPEN,
        { "AI;", "AI0;" },
        { "EX010322005;", "FA014074000;" },
        { "EX010322;", "EX010322005;" },
        { "ID;", "ID0840;" },
        { "AI;", "AI0;" },
        { "EX010322005;", NULL },
        { "EX010322;", "?;" },
        { "ID;", "ID0840;" },
    };
    /* refused, and the read's reply lost: the same replies, but only once */
    static const struct cat_exchange read_lost[] =
    {
        FTX1_EX_SPA1_OPEN,
        { "AI;", "AI0;" },
        { "EX010322005;", "?;" },
        { "EX010322;", NULL },
        { "ID;", "ID0840;" },
        { "AI;", "AI0;" },
        { "EX010322005;", "?;" },
        { "EX010322;", "EX010322000;" },
        { "ID;", "ID0840;" },
    };
    /* it refused both */
    static const struct cat_exchange both_refused[] =
    {
        FTX1_EX_SPA1_OPEN,
        { "AI;", "AI0;" },
        { "EX010322005;", "?;" },
        { "EX010322;", "?;" },
        { "ID;", "ID0840;" },
    };
    /* no error, but the radio holds another value */
    static const struct cat_exchange ignored[] =
    {
        FTX1_EX_SPA1_OPEN,
        FTX1_EX_SET("EX010322005;", "EX010322", "000"),
    };
    /* replies left from earlier commands come before the AI reply */
    static const struct cat_exchange stale[] =
    {
        FTX1_EX_SPA1_OPEN,
        { "AI;", "?;ID0840;EX010322000;AI0;" },
        { "EX010322005;", NULL },
        { "EX010322;", "EX010322005;" },
        { "ID;", "ID0840;" },
    };
    /* with auto information on, unrequested frames are skipped */
    static const struct cat_exchange ai_on[] =
    {
        FTX1_EX_SPA1_OPEN,
        { "AI;", "AI1;" },
        { "EX010322005;", "EX010322005;FA014074000;" },
        { "EX010322;", "RM1112000;EX010322005;" },
        { "ID;", "ID0840;" },
    };
    /* with it off, an unexpected reply is tried once more */
    static const struct cat_exchange garbled_once[] =
    {
        FTX1_EX_SPA1_OPEN,
        { "AI;", "AI0;" },
        { "EX010322005;", "FA014074000;" },
        { "EX010322;", "EX010322005;" },
        { "ID;", "ID0840;" },
        FTX1_EX_SET("EX010322005;", "EX010322", "005"),
    };
    static const struct cat_exchange garbled_twice[] =
    {
        FTX1_EX_SPA1_OPEN,
        { "AI;", "AI0;" },
        { "EX010322005;", "FA014074000;" },
        { "EX010322;", "EX010322005;" },
        { "ID;", "ID0840;" },
        { "AI;", "AI0;" },
        { "EX010322005;", "FA014074000;" },
        { "EX010322;", "EX010322005;" },
        { "ID;", "ID0840;" },
    };
    /* no reply to the readback, twice */
    static const struct cat_exchange no_readback[] =
    {
        FTX1_EX_SPA1_OPEN,
        { "AI;", "AI0;" },
        { "EX010322005;", NULL },
        { "EX010322;", NULL },
        { "ID;", "ID0840;" },
        { "AI;", "AI0;" },
        { "EX010322005;", NULL },
        { "EX010322;", NULL },
        { "ID;", "ID0840;" },
    };
    /* a busy line with auto information on */
    static const struct cat_exchange ai_busy[] =
    {
        FTX1_EX_SPA1_OPEN,
        { "AI;", "AI1;" },
        { "EX010322005;", FTX1_FA_FLOOD },
        { "EX010322;", FTX1_FA_FLOOD "EX010322005;" },
        { "ID;", "ID0840;" },
    };
    /* more unrequested frames than an exchange reads, twice */
    static const struct cat_exchange flood[] =
    {
        FTX1_EX_SPA1_OPEN,
        { "AI;", "AI1;" },
        { "EX010322005;", FTX1_FA_FLOOD256 },
        { "EX010322;", "EX010322005;" },
        { "ID;", "ID0840;" },
        /* stopped early, so the replies are brought back in step first */
        { "EX040102;", "EX0401021;" },
        { "AI;", "AI1;" },
        { "EX010322005;", FTX1_FA_FLOOD256 },
        { "EX010322;", "EX010322005;" },
        { "ID;", "ID0840;" },
    };
    /* no ID reply: the port's timeout */
    static const struct cat_exchange no_reply[] =
    {
        FTX1_EX_SPA1_OPEN,
        { "AI;", "AI0;" },
        { "EX010322005;", NULL },
        { "EX010322;", "EX010322005;" },
        { "ID;", NULL },
    };
    static const struct cat_exchange cat_ports[] =
    {
        FTX1_EX_SPA1_OPEN,
        { "EX0301030;", NULL },
        { "EX0301050;", NULL },
        { "EX0301070;", NULL },
        { "EX0301080;", NULL },
        { "EX0301100;", NULL },
        { "EX0901020;", NULL },
        { "EX0901040;", NULL },
        { "EX0902020;", NULL },
        { "EX0902040;", NULL },
        { "EX0903020;", NULL },
        { "EX0903040;", NULL },
        { "EX0904020;", NULL },
        { "EX0904040;", NULL },
        { "EX0905020;", NULL },
        { "EX0905040;", NULL },
    };
    static const struct cat_exchange rptr_offs[] =
    {
        FTX1_EX_SPA1_OPEN,
        { "FA;", "FA145290000;" },
        FTX1_EX_SET("EX0103180012;", "EX010318", "0012"),
    };
    static const struct cat_exchange text_and_signed[] =
    {
        FTX1_EX_SPA1_OPEN,
        { "AI;", "AI0;" },
        { "EX040101N0CALL;", NULL },
        { "ID;", "ID0840;" },
        { "AI;", "AI0;" },
        { "EX010101-005;", "?;" },
        { "ID;", "ID0840;" },
    };

    return run_ftx1_case("FTX-1 rejected EX setting", rejected,
                         sizeof(rejected) / sizeof(rejected[0]),
                         set_ftx1_dcs_rejected)
           || run_ftx1_case("FTX-1 refused EX setting, value held",
                            refused_held,
                            sizeof(refused_held) / sizeof(refused_held[0]),
                            set_ftx1_fm_step_auto)
           || run_ftx1_case("FTX-1 EX setting, read refused", read_refused,
                            sizeof(read_refused) / sizeof(read_refused[0]),
                            set_ftx1_dcs_ok)
           || run_ftx1_case("FTX-1 EX setting garbled, then unread",
                            garbled_unread,
                            sizeof(garbled_unread) / sizeof(garbled_unread[0]),
                            set_ftx1_dcs_garbled)
           || run_ftx1_case("FTX-1 EX setting refused, read lost", read_lost,
                            sizeof(read_lost) / sizeof(read_lost[0]),
                            set_ftx1_dcs_rejected)
           || run_ftx1_case("FTX-1 EX setting and read refused", both_refused,
                            sizeof(both_refused) / sizeof(both_refused[0]),
                            set_ftx1_dcs_rejected)
           || run_ftx1_case("FTX-1 EX setting not held", ignored,
                            sizeof(ignored) / sizeof(ignored[0]),
                            set_ftx1_dcs_rejected)
           || run_ftx1_case("FTX-1 EX setting, stale replies", stale,
                            sizeof(stale) / sizeof(stale[0]), set_ftx1_dcs_ok)
           || run_ftx1_case("FTX-1 EX setting, AI on", ai_on,
                            sizeof(ai_on) / sizeof(ai_on[0]), set_ftx1_dcs_ok)
           || run_ftx1_case("FTX-1 EX setting, garbled once", garbled_once,
                            sizeof(garbled_once) / sizeof(garbled_once[0]),
                            set_ftx1_dcs_ok)
           || run_ftx1_case("FTX-1 EX setting, garbled twice", garbled_twice,
                            sizeof(garbled_twice) / sizeof(garbled_twice[0]),
                            set_ftx1_dcs_garbled)
           || run_ftx1_case("FTX-1 EX setting, no readback", no_readback,
                            sizeof(no_readback) / sizeof(no_readback[0]),
                            set_ftx1_dcs_garbled)
           || run_ftx1_case("FTX-1 EX setting, AI busy", ai_busy,
                            sizeof(ai_busy) / sizeof(ai_busy[0]),
                            set_ftx1_dcs_ok)
           || run_ftx1_case("FTX-1 EX setting, flooded", flood,
                            sizeof(flood) / sizeof(flood[0]),
                            set_ftx1_dcs_garbled)
           || run_ftx1_case("FTX-1 EX setting, no reply", no_reply,
                            sizeof(no_reply) / sizeof(no_reply[0]),
                            set_ftx1_dcs_no_reply)
           || run_ftx1_case("FTX-1 CAT port settings", cat_ports,
                            sizeof(cat_ports) / sizeof(cat_ports[0]),
                            set_ftx1_cat_ports)
           || run_ftx1_case("FTX-1 repeater offset", rptr_offs,
                            sizeof(rptr_offs) / sizeof(rptr_offs[0]),
                            set_ftx1_rptr_offs)
           || run_ftx1_case("FTX-1 text and signed EX settings",
                            text_and_signed,
                            sizeof(text_and_signed) / sizeof(text_and_signed[0]),
                            set_ftx1_text_and_signed);
}

/*
 * After an exchange that stopped early, its replies can still arrive during
 * the next one. The next setting is then preceded by the read of a marker
 * item, a different one each time, and everything up to its reply is
 * skipped: the radio answers in order.
 */
static int set_ftx1_after_timeouts(RIG *rig, const char *name, int timeouts,
                                   int expected)
{
    int ret = RIG_OK;

    RIGPORT(rig)->timeout = 100;

    for (int i = 0; ret == RIG_OK && i < timeouts; i++)
    {
        ret = set_ftx1_ext_parm(rig, name, 5, -RIG_ETIMEOUT);
    }

    return ret != RIG_OK ? ret : set_ftx1_ext_parm(rig, name, 7, expected);
}

static int set_ftx1_dcs_after_timeout(RIG *rig)
{
    return set_ftx1_after_timeouts(rig, "FM_DCS_CODE", 1, RIG_OK);
}

static int set_ftx1_dcs_after_two_timeouts(RIG *rig)
{
    return set_ftx1_after_timeouts(rig, "FM_DCS_CODE", 2, RIG_OK);
}

static int set_ftx1_dcs_after_three_timeouts(RIG *rig)
{
    return set_ftx1_after_timeouts(rig, "FM_DCS_CODE", 3, RIG_OK);
}

/* a text item, not read back, refused after three timeouts */
static int set_ftx1_text_after_three_timeouts(RIG *rig)
{
    value_t text = { .cs = "N0CALL" };
    int ret;

    RIGPORT(rig)->timeout = 100;

    for (int i = 0; i < 3; i++)
    {
        ret = rig->caps->set_ext_parm(rig, 0x040101, text);  /* DISP_MY_CALL */

        if (ret != -RIG_ETIMEOUT)
        {
            fprintf(stderr, "FTX-1 DISP_MY_CALL: expected %d, got %d\n",
                    -RIG_ETIMEOUT, ret);
            return -RIG_EPROTO;
        }
    }

    ret = rig->caps->set_ext_parm(rig, 0x040101, text);

    if (ret != -RIG_ERJCTED)
    {
        fprintf(stderr, "FTX-1 DISP_MY_CALL: expected %d, got %d\n",
                -RIG_ERJCTED, ret);
        return -RIG_EPROTO;
    }

    return RIG_OK;
}

/* a write that fails also leaves the replies out of step */
static int set_ftx1_dcs_after_write_error(RIG *rig)
{
    int fd = RIGPORT(rig)->fd;
    int ret;

    RIGPORT(rig)->fd = -1;
    ret = set_ftx1_ext_parm(rig, "FM_DCS_CODE", 5, -RIG_EIO);
    RIGPORT(rig)->fd = fd;
    return ret != RIG_OK ? ret
           : set_ftx1_ext_parm(rig, "FM_DCS_CODE", 7, RIG_OK);
}

#define FTX1_EX_TIMEOUT(set, addr) \
        { "AI;", NULL }, \
        { set, NULL }, \
        { addr ";", NULL }, \
        { "ID;", NULL }

static int test_ftx1_ex_late_replies(void)
{
    /* the first exchange's replies, late, then the marker's */
    static const struct cat_exchange late[] =
    {
        FTX1_EX_SPA1_OPEN,
        FTX1_EX_TIMEOUT("EX010322005;", "EX010322"),
        { "EX040102;", "AI0;EX010322005;ID0840;EX0401021;" },
        FTX1_EX_SET("EX010322007;", "EX010322", "007"),
    };
    /* no late replies */
    static const struct cat_exchange quiet[] =
    {
        FTX1_EX_SPA1_OPEN,
        FTX1_EX_TIMEOUT("EX010322005;", "EX010322"),
        { "EX040102;", "EX0401021;" },
        FTX1_EX_SET("EX010322007;", "EX010322", "007"),
    };
    /* with auto information on, unrequested frames among them */
    static const struct cat_exchange late_ai_on[] =
    {
        FTX1_EX_SPA1_OPEN,
        FTX1_EX_TIMEOUT("EX010322005;", "EX010322"),
        { "EX040102;", "AI1;EX010322005;ID0840;FA014074000;EX0401021;" },
        { "AI;", "AI1;" },
        { "EX010322007;", NULL },
        { "EX010322;", "EX010322007;FA014074000;" },
        { "ID;", "ID0840;" },
    };
    /* the resync stops early too; its marker reply comes during the next */
    static const struct cat_exchange late_twice[] =
    {
        FTX1_EX_SPA1_OPEN,
        FTX1_EX_TIMEOUT("EX010322005;", "EX010322"),
        { "EX040102;", "AI0;EX010322005;ID0840;" },
        { "EX040103;", "EX0401021;EX0401031;" },
        FTX1_EX_SET("EX010322007;", "EX010322", "007"),
    };
    /* an earlier resync's late marker reply doesn't end this one */
    static const struct cat_exchange stale_marker[] =
    {
        FTX1_EX_SPA1_OPEN,
        FTX1_EX_TIMEOUT("EX010322005;", "EX010322"),
        { "EX040102;", "AI0;EX010322005;ID0840;" },
        { "EX040103;", "EX0401021;" },
        { "EX040104;", "EX0401031;EX0401046;" },
        FTX1_EX_SET("EX010322007;", "EX010322", "007"),
    };
    /* three timeouts in a row, then a text item the radio refuses */
    static const struct cat_exchange late_text[] =
    {
        FTX1_EX_SPA1_OPEN,
        { "AI;", NULL },
        { "EX040101N0CALL;", NULL },
        { "ID;", NULL },
        { "EX040102;", "AI0;ID0840;" },
        { "EX040103;", NULL },
        { "EX040104;", "EX0401021;EX0401031;EX0401046;" },
        { "AI;", "AI0;" },
        { "EX040101N0CALL;", "?;" },
        { "ID;", "ID0840;" },
    };
    static const struct cat_exchange write_error[] =
    {
        FTX1_EX_SPA1_OPEN,
        { "EX040102;", "EX0401021;" },
        FTX1_EX_SET("EX010322007;", "EX010322", "007"),
    };

    return run_ftx1_case("FTX-1 EX setting, late replies", late,
                         sizeof(late) / sizeof(late[0]),
                         set_ftx1_dcs_after_timeout)
           || run_ftx1_case("FTX-1 EX setting after a timeout", quiet,
                            sizeof(quiet) / sizeof(quiet[0]),
                            set_ftx1_dcs_after_timeout)
           || run_ftx1_case("FTX-1 EX setting, late, AI on", late_ai_on,
                            sizeof(late_ai_on) / sizeof(late_ai_on[0]),
                            set_ftx1_dcs_after_timeout)
           || run_ftx1_case("FTX-1 EX setting, late replies twice", late_twice,
                            sizeof(late_twice) / sizeof(late_twice[0]),
                            set_ftx1_dcs_after_two_timeouts)
           || run_ftx1_case("FTX-1 EX setting, stale marker", stale_marker,
                            sizeof(stale_marker) / sizeof(stale_marker[0]),
                            set_ftx1_dcs_after_three_timeouts)
           || run_ftx1_case("FTX-1 text setting after three timeouts",
                            late_text, sizeof(late_text) / sizeof(late_text[0]),
                            set_ftx1_text_after_three_timeouts)
           || run_ftx1_case("FTX-1 EX setting after a write error", write_error,
                            sizeof(write_error) / sizeof(write_error[0]),
                            set_ftx1_dcs_after_write_error);
}

/* a late read-back from a timed-out setting doesn't answer a later read */
static int read_ftx1_after_timeout(RIG *rig)
{
    int status = -1;
    int ret;

    RIGPORT(rig)->timeout = 100;
    ret = set_ftx1_ext_parm(rig, "FM_DCS_CODE", 5, -RIG_ETIMEOUT);
    ret = ret != RIG_OK ? ret : get_ftx1_ext_parm(rig, "DISP_AUTO_PWR_OFF", 0);
    ret = ret != RIG_OK ? ret
          : set_ftx1_ext_parm(rig, "FM_DCS_CODE", 5, -RIG_ETIMEOUT);

    if (ret == RIG_OK)
    {
        /* the tuner type comes from the antenna's menu items */
        ret = rig->caps->get_func(rig, RIG_VFO_MAIN, RIG_FUNC_TUNER, &status);

        if (ret != RIG_OK || status != 1)
        {
            fprintf(stderr, "FTX-1 get_func TUNER: expected 0/1, got %d/%d\n",
                    ret, status);
            ret = -RIG_EPROTO;
        }
    }

    return ret;
}

/* a reply for another menu item is an error, not its value */
static int read_ftx1_wrong_item(RIG *rig)
{
    const struct confparams *cfp = rig_ext_lookup(rig, "DISP_AUTO_PWR_OFF");
    value_t val = { .f = -1 };
    int ret = rig->caps->get_ext_parm(rig, cfp->token, &val);

    if (ret != -RIG_EPROTO)
    {
        fprintf(stderr, "FTX-1 DISP_AUTO_PWR_OFF: expected %d, got %d/%g\n",
                -RIG_EPROTO, ret, val.f);
        return -RIG_EPROTO;
    }

    return RIG_OK;
}

static int test_ftx1_ex_reads(void)
{
    static const struct cat_exchange late[] =
    {
        FTX1_EX_SPA1_OPEN,
        FTX1_EX_TIMEOUT("EX010322005;", "EX010322"),
        { "EX040102;", "AI0;EX010322005;ID0840;EX0401021;" },
        { "EX040107;", "EX04010700;" },
        FTX1_EX_TIMEOUT("EX010322005;", "EX010322"),
        { "EX040103;", "AI0;EX010322005;ID0840;EX0401031;" },
        { "EX030704;", "EX0307040;" },
        { "EX030701;", "EX0307013;" },
    };
    static const struct cat_exchange wrong_item[] =
    {
        FTX1_EX_SPA1_OPEN,
        { "EX040107;", "EX010322005;" },
    };

    return run_ftx1_case("FTX-1 EX reads after a timeout", late,
                         sizeof(late) / sizeof(late[0]),
                         read_ftx1_after_timeout)
           || run_ftx1_case("FTX-1 EX read, reply for another item", wrong_item,
                            sizeof(wrong_item) / sizeof(wrong_item[0]),
                            read_ftx1_wrong_item);
}

/*
 * get_ts, set_ts and the repeater offsets read the mode or frequency first,
 * so they bring the replies back in step before that; and get_ts takes only
 * its own menu item's reply.
 */
static int ts_offs_ftx1_after_timeouts(RIG *rig)
{
    shortfreq_t ts = -1;
    int ret;

    RIGPORT(rig)->timeout = 100;
    /* get_ts and set_ts read the mode through rig_get_mode() */
    STATE(rig)->comm_state = 1;
    rig_set_cache_timeout_ms(rig, HAMLIB_CACHE_ALL, 0);

    ret = set_ftx1_ext_parm(rig, "FM_DCS_CODE", 5, -RIG_ETIMEOUT);

    if (ret == RIG_OK && ((ret = rig->caps->get_ts(rig, RIG_VFO_MAIN, &ts))
                          != RIG_OK || ts != 20))
    {
        fprintf(stderr, "FTX-1 get_ts: expected 0/20, got %d/%ld\n", ret,
                (long) ts);
        ret = -RIG_EPROTO;
    }

    ret = ret != RIG_OK ? ret
          : set_ftx1_ext_parm(rig, "FM_DCS_CODE", 5, -RIG_ETIMEOUT);

    if (ret == RIG_OK
            && (ret = rig->caps->set_ts(rig, RIG_VFO_MAIN, 20)) != RIG_OK)
    {
        fprintf(stderr, "FTX-1 set_ts: expected 0, got %d\n", ret);
        ret = -RIG_EPROTO;
    }

    ret = ret != RIG_OK ? ret
          : set_ftx1_ext_parm(rig, "FM_DCS_CODE", 5, -RIG_ETIMEOUT);

    if (ret == RIG_OK && (ret = rig->caps->set_rptr_offs(rig, RIG_VFO_MAIN,
                                600000)) != RIG_OK)
    {
        fprintf(stderr, "FTX-1 set_rptr_offs: expected 0, got %d\n", ret);
        ret = -RIG_EPROTO;
    }

    ret = ret != RIG_OK ? ret
          : set_ftx1_ext_parm(rig, "FM_DCS_CODE", 5, -RIG_ETIMEOUT);

    if (ret == RIG_OK)
    {
        shortfreq_t offs = -1;

        ret = rig->caps->get_rptr_offs(rig, RIG_VFO_MAIN, &offs);

        if (ret != RIG_OK || offs != 600000)
        {
            fprintf(stderr, "FTX-1 get_rptr_offs: expected 0/600000, got %d/%ld\n",
                    ret, (long) offs);
            ret = -RIG_EPROTO;
        }
    }

    /* a reply for another dial step item is an error, not its value */
    if (ret == RIG_OK && (ret = rig->caps->get_ts(rig, RIG_VFO_MAIN, &ts))
            != -RIG_EPROTO)
    {
        fprintf(stderr, "FTX-1 get_ts: expected %d, got %d/%ld\n", -RIG_EPROTO,
                ret, (long) ts);
        ret = -RIG_EPROTO;
    }
    else if (ret == -RIG_EPROTO)
    {
        ret = RIG_OK;
    }

    STATE(rig)->comm_state = 0;
    return ret;
}

static int test_ftx1_ts_offs_after_timeouts(void)
{
    static const struct cat_exchange exchanges[] =
    {
        FTX1_EX_SPA1_OPEN,
        FTX1_EX_TIMEOUT("EX010322005;", "EX010322"),
        { "EX040102;", "AI0;EX010322005;ID0840;EX0401021;" },
        { "MD0;", "MD02;" },
        { "SH0;", "SH0019;" },
        { "EX030601;", "EX0306012;" },
        FTX1_EX_TIMEOUT("EX010322005;", "EX010322"),
        { "EX040103;", "AI0;EX010322005;ID0840;EX0401031;" },
        { "MD0;", "MD02;" },
        { "SH0;", "SH0019;" },
        FTX1_EX_SET("EX0306012;", "EX030601", "2"),
        FTX1_EX_TIMEOUT("EX010322005;", "EX010322"),
        { "EX040104;", "AI0;EX010322005;ID0840;EX0401046;" },
        { "FA;", "FA145290000;" },
        FTX1_EX_SET("EX0103180012;", "EX010318", "0012"),
        FTX1_EX_TIMEOUT("EX010322005;", "EX010322"),
        { "EX040105;", "AI0;EX010322005;ID0840;EX0401053;" },
        { "FA;", "FA145290000;" },
        { "EX010318;", "EX0103180012;" },
        { "MD0;", "MD02;" },
        { "SH0;", "SH0019;" },
        { "EX030601;", "EX0306036;" },
    };

    return run_ftx1_case("FTX-1 dial step and offsets after timeouts",
                         exchanges, sizeof(exchanges) / sizeof(exchanges[0]),
                         ts_offs_ftx1_after_timeouts);
}

#undef FTX1_EX_TIMEOUT

/* set_ts writes the dial step menu for the mode, checked like other settings */
static int set_ftx1_ts(RIG *rig)
{
    int ret;

    static const struct
    {
        shortfreq_t ts;
        int expected;
    } cases[] =
    {
        { 20, RIG_OK },                 /* SSB: 20 Hz */
        { 20000, -RIG_ERJCTED },        /* FM: 20 kHz, refused over CAT */
        { 0, RIG_OK },                  /* FM: Auto, refused but held */
    };

    /*
     * set_ts reads the mode through rig_get_mode(), which wants an open rig,
     * and would answer the later cases from its cache
     */
    STATE(rig)->comm_state = 1;
    rig_set_cache_timeout_ms(rig, HAMLIB_CACHE_ALL, 0);

    for (size_t i = 0; i < sizeof(cases) / sizeof(cases[0]); i++)
    {
        ret = rig->caps->set_ts(rig, RIG_VFO_MAIN, cases[i].ts);

        if (ret != cases[i].expected)
        {
            fprintf(stderr, "FTX-1 set_ts %ld: expected %d, got %d\n",
                    (long) cases[i].ts, cases[i].expected, ret);
            STATE(rig)->comm_state = 0;
            return -RIG_EPROTO;
        }
    }

    STATE(rig)->comm_state = 0;
    return RIG_OK;
}

static int test_ftx1_set_ts(void)
{
    static const struct cat_exchange exchanges[] =
    {
        FTX1_EX_SPA1_OPEN,
        { "MD0;", "MD02;" },
        { "SH0;", "SH0019;" },
        FTX1_EX_SET("EX0306012;", "EX030601", "2"),
        { "MD0;", "MD04;" },
        { "NA0;", "NA00;" },
        { "SH0;", "SH0019;" },
        { "AI;", "AI0;" },
        { "EX0306034;", "?;" },
        { "EX030603;", "EX0306036;" },
        { "ID;", "ID0840;" },
        { "MD0;", "MD04;" },
        { "NA0;", "NA00;" },
        { "SH0;", "SH0019;" },
        { "AI;", "AI0;" },
        { "EX0306036;", "?;" },
        { "EX030603;", "EX0306036;" },
        { "ID;", "ID0840;" },
    };

    return run_ftx1_case("FTX-1 set_ts", exchanges,
                         sizeof(exchanges) / sizeof(exchanges[0]), set_ftx1_ts);
}

/* the SSB/CW dial step and LED dimmer can be read and set like any other item */
static int set_ftx1_dial_and_dimmer(RIG *rig)
{
    int ret = get_ftx1_ext_parm(rig, "DIAL_SSB_CW_STEP", 2);

    ret = ret != RIG_OK ? ret : get_ftx1_ext_parm(rig, "DISP_LED_DIMMER", 20);
    ret = ret != RIG_OK ? ret
          : set_ftx1_ext_parm(rig, "DIAL_SSB_CW_STEP", 1, RIG_OK);
    return ret != RIG_OK ? ret
           : set_ftx1_ext_parm(rig, "DISP_LED_DIMMER", 5, RIG_OK);
}

static int test_ftx1_dial_and_dimmer(void)
{
    static const struct cat_exchange exchanges[] =
    {
        FTX1_EX_SPA1_OPEN,
        { "EX030601;", "EX0306012;" },
        { "EX040108;", "EX04010820;" },
        FTX1_EX_SET("EX0306011;", "EX030601", "1"),
        FTX1_EX_SET("EX04010805;", "EX040108", "05"),
    };

    return run_ftx1_case("FTX-1 dial step and LED dimmer", exchanges,
                         sizeof(exchanges) / sizeof(exchanges[0]),
                         set_ftx1_dial_and_dimmer);
}

static int read_ftx1_menu_addresses(RIG *rig)
{
    int ret = get_ftx1_ext_parm(rig, "DT_MY_POSITION", 0);

    ret = ret != RIG_OK ? ret : get_ftx1_ext_parm(rig, "RING_MY_PACKET", 1);
    ret = ret != RIG_OK ? ret
          : set_ftx1_ext_parm(rig, "DT_MY_POSITION", 1, RIG_OK);
    return ret != RIG_OK ? ret
           : set_ftx1_ext_parm(rig, "RING_MY_PACKET", 0, RIG_OK);
}

/* MY POSITION and MY PACKET are where the radio has them, not the manual */
static int test_ftx1_menu_addresses(void)
{
    static const struct cat_exchange exchanges[] =
    {
        FTX1_EX_SPA1_OPEN,
        { "EX050201;", "EX0502010;" },
        { "EX080405;", "EX0804051;" },
        FTX1_EX_SET("EX0502011;", "EX050201", "1"),
        FTX1_EX_SET("EX0804050;", "EX080405", "0"),
    };

    return run_ftx1_case("FTX-1 menu addresses", exchanges,
                         sizeof(exchanges) / sizeof(exchanges[0]),
                         read_ftx1_menu_addresses);
}

static int restore_ftx1_field_power(RIG *rig)
{
    const freq_t frequency = 14074000;
    const freq_range_t *range;
    value_t level = { .f = -1.0f };
    unsigned int mwpower = 0;
    int ret = rig->caps->get_level(rig, RIG_VFO_MAIN, RIG_LEVEL_RFPOWER, &level);

    if (ret != RIG_OK)
    {
        return ret;
    }

    ret = rig_power2mW(rig, &mwpower, level.f, frequency, RIG_MODE_USB);

    if (ret != RIG_OK || level.f != 0.5f || mwpower != 5000)
    {
        fprintf(stderr, "Field power: expected 0.5 and 5000 mW, got %g and %u\n",
                level.f, mwpower);
        return -RIG_EPROTO;
    }

    range = rig_get_range(STATE(rig)->tx_range_list, frequency, RIG_MODE_USB);

    if (range == NULL || range->high_power != 10000 || range->low_power != 500)
    {
        fprintf(stderr, "Field power: expected a 500 to 10000 mW TX range\n");
        return -RIG_EPROTO;
    }

    ret = rig->caps->set_level(rig, RIG_VFO_MAIN, RIG_LEVEL_RFPOWER, level);

    if (ret != RIG_OK)
    {
        return ret;
    }

    return expect_ftx1_meter(rig, RIG_LEVEL_RFPOWER_METER_WATTS, 4.0f);
}

static int test_ftx1_field_power_recovery(void)
{
    static const struct cat_exchange exchanges[] =
    {
        { "AI;", "AI0;" },
        { "ID;", "ID0840;" },
        { "PC;", "?;" },
        { "VE4;", "?;" },
        { "PC;", "PC1005;" },
        { "AI;", "AI0;" },
        { "PC1005;", NULL },
        { "PC;", "PC1005;" },
        { "ID;", "ID0840;" },
        { "RM5;", "RM5125000;" },
    };

    return run_ftx1_case("FTX-1 Field power recovery", exchanges,
                         sizeof(exchanges) / sizeof(exchanges[0]),
                         restore_ftx1_field_power);
}

static int read_ftx1_spa1_meter(RIG *rig)
{
    int ret = expect_ftx1_meter(rig, RIG_LEVEL_RFPOWER_METER_WATTS, 100.0f);

    if (ret != RIG_OK)
    {
        return ret;
    }

    return expect_ftx1_meter(rig, RIG_LEVEL_RFPOWER_METER, 1.0f);
}

static int retry_ftx1_spa1_meter(RIG *rig)
{
    value_t level = { .f = -1.0f };
    int ret = rig->caps->get_level(rig, RIG_VFO_MAIN,
                                   RIG_LEVEL_RFPOWER_METER_WATTS, &level);

    if (ret != -RIG_EPROTO || level.f != -1.0f)
    {
        fprintf(stderr, "FTX-1 meter: malformed PC reply returned %d and %g\n",
                ret, level.f);
        return -RIG_EPROTO;
    }

    return read_ftx1_spa1_meter(rig);
}

static int test_ftx1_spa1_power_meter(void)
{
    static const struct cat_exchange normal[] =
    {
        { "AI;", "AI0;" },
        { "ID;", "ID0840;" },
        { "PC;", "PC2100;" },
        { "VE4;", "VE40110;" },
        { "RM5;", "RM5185000;" },
        { "RM5;", "RM5185000;" },
    };
    static const struct cat_exchange recovered[] =
    {
        { "AI;", "AI0;" },
        { "ID;", "ID0840;" },
        { "PC;", "?;" },
        { "VE4;", "?;" },
        { "PC;", "PC2bad;" },
        { "PC;", "PC2100;" },
        { "RM5;", "RM5185000;" },
        { "RM5;", "RM5185000;" },
    };

    return run_ftx1_case("FTX-1 SPA-1 meter", normal,
                         sizeof(normal) / sizeof(normal[0]),
                         read_ftx1_spa1_meter)
           || run_ftx1_case("FTX-1 SPA-1 meter recovery", recovered,
                            sizeof(recovered) / sizeof(recovered[0]),
                            retry_ftx1_spa1_meter);
}

static int set_ftx1_power(RIG *rig, float power)
{
    value_t level = { .f = power };

    return rig->caps->set_level(rig, RIG_VFO_MAIN, RIG_LEVEL_RFPOWER, level);
}

/*
 * just below a whole watt, just below full scale, a value stepped up from
 * the minimum and a fraction; a level that isn't a number sends nothing
 */
static int set_ftx1_field_rounded_watts(RIG *rig)
{
    int ret = set_ftx1_power(rig, 0.2999999f);

    ret = ret != RIG_OK ? ret : set_ftx1_power(rig, 0.999f);
    ret = ret != RIG_OK ? ret : set_ftx1_power(rig, 0.05f + 25 * 0.01f);
    ret = ret != RIG_OK ? ret : set_ftx1_power(rig, 0.116667f);

    if (ret == RIG_OK && set_ftx1_power(rig, NAN) != -RIG_EINVAL)
    {
        fprintf(stderr, "FTX-1 set NaN: expected -RIG_EINVAL\n");
        ret = -RIG_EPROTO;
    }

    return ret;
}

/* stepped values a hair below a whole watt must not lose a watt */
static int set_ftx1_spa1_rounded_watts(RIG *rig)
{
    int ret = set_ftx1_power(rig, 0.05f + 18 * 0.01f);

    return ret != RIG_OK ? ret : set_ftx1_power(rig, 0.53f);
}

static int test_ftx1_power_rounding(void)
{
    static const struct cat_exchange field[] =
    {
        { "AI;", "AI0;" },
        { "ID;", "ID0840;" },
        { "PC;", "PC1005;" },
        { "VE4;", "?;" },
        { "AI;", "AI0;" },
        { "PC1003;", NULL },
        { "PC;", "PC1003;" },
        { "ID;", "ID0840;" },
        { "AI;", "AI0;" },
        { "PC1010;", NULL },
        { "PC;", "PC1010;" },
        { "ID;", "ID0840;" },
        { "AI;", "AI0;" },
        { "PC1003;", NULL },
        { "PC;", "PC1003;" },
        { "ID;", "ID0840;" },
        { "AI;", "AI0;" },
        { "PC11.2;", NULL },
        { "PC;", "PC11.2;" },
        { "ID;", "ID0840;" },
    };
    static const struct cat_exchange spa1[] =
    {
        { "AI;", "AI0;" },
        { "ID;", "ID0840;" },
        { "PC;", "PC2100;" },
        { "VE4;", "VE40110;" },
        { "AI;", "AI0;" },
        { "PC2023;", NULL },
        { "PC;", "PC2023;" },
        { "ID;", "ID0840;" },
        { "AI;", "AI0;" },
        { "PC2053;", NULL },
        { "PC;", "PC2053;" },
        { "ID;", "ID0840;" },
    };

    return run_ftx1_case("FTX-1 Field power rounding", field,
                         sizeof(field) / sizeof(field[0]),
                         set_ftx1_field_rounded_watts)
           || run_ftx1_case("FTX-1 SPA-1 power rounding", spa1,
                            sizeof(spa1) / sizeof(spa1[0]),
                            set_ftx1_spa1_rounded_watts);
}

/* a second open without a close must not keep the Field head's limits */
static int reopen_ftx1_as_spa1(RIG *rig)
{
    const int index = rig_setting2idx(RIG_LEVEL_RFPOWER);
    const gran_t *gran = &STATE(rig)->level_gran[index];
    const gran_t *caps = &rig->caps->level_gran[index];
    const freq_range_t *vhf;
    const freq_range_t *hf;
    int ret;

    hf = rig_get_range(STATE(rig)->tx_range_list, MHz(14.074), RIG_MODE_USB);

    if (hf == NULL || hf->high_power != 10000 || hf->low_power != 500)
    {
        fprintf(stderr, "FTX-1 reopen: Field limits not set (HF %d mW)\n",
                hf ? hf->high_power : -1);
        return -RIG_EPROTO;
    }

    ret = rig->caps->rig_open(rig);

    if (ret != RIG_OK)
    {
        return ret;
    }

    vhf = rig_get_range(STATE(rig)->tx_range_list, MHz(145.29), RIG_MODE_FM);
    hf = rig_get_range(STATE(rig)->tx_range_list, MHz(14.074), RIG_MODE_USB);

    if (gran->min.f != caps->min.f || gran->step.f != caps->step.f
            || vhf == NULL || vhf->high_power != 50000 || vhf->low_power != 5000
            || hf == NULL || hf->high_power != 100000)
    {
        fprintf(stderr, "FTX-1 reopen: grid %g/%g, 2 m %d mW, HF %d mW\n",
                gran->min.f, gran->step.f, vhf ? vhf->high_power : -1,
                hf ? hf->high_power : -1);
        return -RIG_EPROTO;
    }

    return RIG_OK;
}

static int test_ftx1_head_change_on_reopen(void)
{
    static const struct cat_exchange exchanges[] =
    {
        { "AI;", "AI0;" },
        { "ID;", "ID0840;" },
        { "PC;", "PC1005;" },
        { "VE4;", "?;" },
        { "AI;", "AI0;" },
        { "PC;", "PC2100;" },
        { "VE4;", "VE40110;" },
    };

    return run_ftx1_case("FTX-1 head change on reopen", exchanges,
                         sizeof(exchanges) / sizeof(exchanges[0]),
                         reopen_ftx1_as_spa1);
}

/* a Field head at 5 W; the open writes nothing */
#define FTX1_FIELD_OPEN \
        { "AI;", "AI0;" }, \
        { "ID;", "ID0840;" }, \
        { "PC;", "PC1005;" }, \
        { "VE4;", "?;" }

#define FTX1_ID_REPLY { "ID;", "ID0840;" }

static int expect_ftx1_set(RIG *rig, float power, int expected)
{
    int ret = set_ftx1_power(rig, power);

    if (ret != expected)
    {
        fprintf(stderr, "FTX-1 set %g: expected %d, got %d\n", power, expected,
                ret);
        return -RIG_EPROTO;
    }

    return RIG_OK;
}

static int expect_ftx1_level(RIG *rig, int expected_ret, float expected)
{
    value_t level = { .f = -1.0f };
    int ret = rig->caps->get_level(rig, RIG_VFO_MAIN, RIG_LEVEL_RFPOWER, &level);

    if (ret != expected_ret || (ret == RIG_OK && level.f != expected))
    {
        fprintf(stderr, "FTX-1 get: expected %d/%g, got %d/%g\n", expected_ret,
                expected, ret, level.f);
        return -RIG_EPROTO;
    }

    return RIG_OK;
}

static int set_ftx1_half_power(RIG *rig)
{
    return expect_ftx1_set(rig, 0.5f, RIG_OK);
}

/* a rejected setting, then a read that must get its own reply */
static int reject_ftx1_power(RIG *rig)
{
    int ret = expect_ftx1_set(rig, 0.05f, -RIG_ERJCTED);

    return ret != RIG_OK ? ret : expect_ftx1_level(rig, RIG_OK, 0.5f);
}

static int set_ftx1_power_no_reply(RIG *rig)
{
    return expect_ftx1_set(rig, 0.05f, -RIG_ETIMEOUT);
}

static int set_ftx1_power_garbled(RIG *rig)
{
    return expect_ftx1_set(rig, 0.05f, -RIG_EPROTO);
}

static int set_ftx1_power_mismatch(RIG *rig)
{
    return expect_ftx1_set(rig, 0.5f, -RIG_ERJCTED);
}

static int read_ftx1_power_strictly(RIG *rig)
{
    int ret = expect_ftx1_level(rig, -RIG_EPROTO, 0.0f);

    ret = ret != RIG_OK ? ret : expect_ftx1_level(rig, -RIG_EPROTO, 0.0f);
    ret = ret != RIG_OK ? ret : expect_ftx1_level(rig, -RIG_EPROTO, 0.0f);
    return ret != RIG_OK ? ret : expect_ftx1_level(rig, RIG_OK, 0.05f);
}

static int open_ftx1_only(RIG *rig)
{
    (void) rig;
    return RIG_OK;
}

static int test_ftx1_power_replies(void)
{
    static const struct cat_exchange accepted[] =
    {
        FTX1_FIELD_OPEN,
        { "AI;", "AI0;" },
        { "PC1005;", NULL },
        { "PC;", "PC1005;" },
        FTX1_ID_REPLY,
    };
    /* ?; then the PC; reply: rejected, and nothing is left to read */
    static const struct cat_exchange rejected[] =
    {
        FTX1_FIELD_OPEN,
        { "AI;", "AI0;" },
        { "PC10.5;", NULL },
        { "PC;", "?;PC1005;" },
        FTX1_ID_REPLY,
        { "PC;", "PC1005;" },
    };
    /* a stale PC1005; ahead of the replies must not pass for them */
    static const struct cat_exchange stale[] =
    {
        FTX1_FIELD_OPEN,
        { "AI;", "AI0;" },
        { "PC1005;", "PC1005;" },
        { "PC;", "?;PC1004;" },
        FTX1_ID_REPLY,
        { "AI;", "AI0;" },
        { "PC1005;", NULL },
        { "PC;", "PC1005;" },
        FTX1_ID_REPLY,
    };
    /* an unsolicited PC1006; ahead of the reply */
    static const struct cat_exchange unsolicited[] =
    {
        FTX1_FIELD_OPEN,
        { "AI;", "AI0;" },
        { "PC1005;", "PC1006;" },
        { "PC;", "PC1005;" },
        FTX1_ID_REPLY,
        { "AI;", "AI0;" },
        { "PC1005;", NULL },
        { "PC;", "PC1005;" },
        FTX1_ID_REPLY,
    };
    /* ?; and then nothing at all: the port's timeout, not a rejection */
    static const struct cat_exchange lost[] =
    {
        FTX1_FIELD_OPEN,
        { "AI;", "AI0;" },
        { "PC10.5;", NULL },
        { "PC;", "?;" },
        { "ID;", NULL },
    };
    /* ?; followed by ?;, another head's reply, or a malformed one */
    static const struct cat_exchange double_reject[] =
    {
        FTX1_FIELD_OPEN,
        { "AI;", "AI0;" },
        { "PC10.5;", NULL },
        { "PC;", "?;?;" },
        FTX1_ID_REPLY,
        { "AI;", "AI0;" },
        { "PC10.5;", NULL },
        { "PC;", "?;?;" },
        FTX1_ID_REPLY,
    };
    static const struct cat_exchange other_head[] =
    {
        FTX1_FIELD_OPEN,
        { "AI;", "AI0;" },
        { "PC10.5;", NULL },
        { "PC;", "?;PC2100;" },
        FTX1_ID_REPLY,
        { "AI;", "AI0;" },
        { "PC10.5;", NULL },
        { "PC;", "?;PC2100;" },
        FTX1_ID_REPLY,
    };
    static const struct cat_exchange malformed[] =
    {
        FTX1_FIELD_OPEN,
        { "AI;", "AI0;" },
        { "PC10.5;", NULL },
        { "PC;", "?;PC1junk;" },
        FTX1_ID_REPLY,
        { "AI;", "AI0;" },
        { "PC10.5;", NULL },
        { "PC;", "?;PC1 0.5;" },
        FTX1_ID_REPLY,
    };
    /* a clean readback of another value: the radio didn't take it */
    static const struct cat_exchange mismatch[] =
    {
        FTX1_FIELD_OPEN,
        { "AI;", "AI0;" },
        { "PC1005;", NULL },
        { "PC;", "PC1006;" },
        FTX1_ID_REPLY,
    };
    /* the readback grammar is checked in full */
    static const struct cat_exchange strict[] =
    {
        FTX1_FIELD_OPEN,
        { "PC;", "PC2;" },
        { "PC;", "PC2junk;" },
        { "PC;", "PC1 5.0;" },
        { "PC;", "PC10.5;" },
    };
    /* a malformed PC reply at open: no head, so no Field probe */
    static const struct cat_exchange strict_open[] =
    {
        { "AI;", "AI0;" },
        { "ID;", "ID0840;" },
        { "PC;", "PC1x05;" },
        { "VE4;", "?;" },
    };

    return run_ftx1_case("FTX-1 accepted PC", accepted,
                         sizeof(accepted) / sizeof(accepted[0]),
                         set_ftx1_half_power)
           || run_ftx1_case("FTX-1 rejected PC", rejected,
                            sizeof(rejected) / sizeof(rejected[0]),
                            reject_ftx1_power)
           || run_ftx1_case("FTX-1 stale PC reply", stale,
                            sizeof(stale) / sizeof(stale[0]),
                            set_ftx1_half_power)
           || run_ftx1_case("FTX-1 unsolicited PC reply", unsolicited,
                            sizeof(unsolicited) / sizeof(unsolicited[0]),
                            set_ftx1_half_power)
           || run_ftx1_case("FTX-1 rejected PC, no reply", lost,
                            sizeof(lost) / sizeof(lost[0]),
                            set_ftx1_power_no_reply)
           || run_ftx1_case("FTX-1 rejected PC twice", double_reject,
                            sizeof(double_reject) / sizeof(double_reject[0]),
                            set_ftx1_power_garbled)
           || run_ftx1_case("FTX-1 rejected PC, other head", other_head,
                            sizeof(other_head) / sizeof(other_head[0]),
                            set_ftx1_power_garbled)
           || run_ftx1_case("FTX-1 rejected PC, malformed", malformed,
                            sizeof(malformed) / sizeof(malformed[0]),
                            set_ftx1_power_garbled)
           || run_ftx1_case("FTX-1 PC readback differs", mismatch,
                            sizeof(mismatch) / sizeof(mismatch[0]),
                            set_ftx1_power_mismatch)
           || run_ftx1_case("FTX-1 strict PC replies", strict,
                            sizeof(strict) / sizeof(strict[0]),
                            read_ftx1_power_strictly)
           || run_ftx1_case("FTX-1 malformed PC at open", strict_open,
                            sizeof(strict_open) / sizeof(strict_open[0]),
                            open_ftx1_only);
}

static int set_ftx1_full_power(RIG *rig)
{
    return expect_ftx1_set(rig, 1.0f, RIG_OK);
}

static int set_ftx1_full_power_refused(RIG *rig)
{
    return expect_ftx1_set(rig, 1.0f, -RIG_ERJCTED);
}

static int set_ftx1_8w(RIG *rig)
{
    return expect_ftx1_set(rig, 0.8f, RIG_OK);
}

static int set_ftx1_8w_refused(RIG *rig)
{
    return expect_ftx1_set(rig, 0.8f, -RIG_ERJCTED);
}

static int set_ftx1_spa1_50w_refused(RIG *rig)
{
    return expect_ftx1_set(rig, 0.5f, -RIG_ERJCTED);
}

static int set_ftx1_full_power_bad_menu(RIG *rig)
{
    return expect_ftx1_set(rig, 1.0f, -RIG_EPROTO);
}

/* a Field head on 12 V asked for 10 W */
#define FTX1_SET_10W(reply) \
        { "AI;", "AI0;" }, \
        { "PC1010;", NULL }, \
        { "PC;", reply }, \
        FTX1_ID_REPLY

#define FTX1_TX_MAIN(freq, mode) \
        { "FT;", "FT0;" }, \
        { "FA;", "FA" freq ";" }, \
        { "MD0;", "MD0" mode ";" }

#define FTX1_MENU(item, value) { "EX03" item ";", "EX03" item value ";" }

static int test_ftx1_power_limits(void)
{
    /* the 2 m MAX POWER menu at 8.0 W */
    static const struct cat_exchange band_menu[] =
    {
        FTX1_FIELD_OPEN,
        FTX1_SET_10W("PC1008;"),
        FTX1_TX_MAIN("145290000", "4"),
        FTX1_MENU("0506", "080"),
        FTX1_MENU("0502", "0"),
    };
    /* on battery: the 6.0 W battery menu, checked with one step above it */
    static const struct cat_exchange battery[] =
    {
        FTX1_FIELD_OPEN,
        FTX1_SET_10W("PC1006;"),
        FTX1_TX_MAIN("145290000", "4"),
        FTX1_MENU("0506", "100"),
        FTX1_MENU("0502", "0"),
        FTX1_MENU("0501", "060"),
        { "AI;", "AI0;" },
        { "PC16.1;", NULL },
        { "PC;", "PC1006;" },
        FTX1_ID_REPLY,
    };
    /* on 12 V, 8 W lost and 6 W left over: the step shows 12 V, so resend */
    static const struct cat_exchange lost_on_12v[] =
    {
        FTX1_FIELD_OPEN,
        { "AI;", "AI0;" },
        { "PC1008;", NULL },
        { "PC;", "PC1006;" },
        FTX1_ID_REPLY,
        FTX1_TX_MAIN("145290000", "4"),
        FTX1_MENU("0506", "100"),
        FTX1_MENU("0502", "0"),
        FTX1_MENU("0501", "060"),
        { "AI;", "AI0;" },
        { "PC16.1;", NULL },
        { "PC;", "PC16.1;" },
        FTX1_ID_REPLY,
        { "AI;", "AI0;" },
        { "PC1008;", NULL },
        { "PC;", "PC1008;" },
        FTX1_ID_REPLY,
    };
    /* ... and lost again */
    static const struct cat_exchange lost_twice[] =
    {
        FTX1_FIELD_OPEN,
        { "AI;", "AI0;" },
        { "PC1008;", NULL },
        { "PC;", "PC1006;" },
        FTX1_ID_REPLY,
        FTX1_TX_MAIN("145290000", "4"),
        FTX1_MENU("0506", "100"),
        FTX1_MENU("0502", "0"),
        FTX1_MENU("0501", "060"),
        { "AI;", "AI0;" },
        { "PC16.1;", NULL },
        { "PC;", "PC16.1;" },
        FTX1_ID_REPLY,
        { "AI;", "AI0;" },
        { "PC1008;", NULL },
        { "PC;", "PC16.1;" },
        FTX1_ID_REPLY,
    };
    /*
     * split, Sub transmitting AM on 20 m: the AM HF/50 menu at 2.0 W replaces
     * the HF menu, even though that is lower
     */
    static const struct cat_exchange am_split[] =
    {
        FTX1_FIELD_OPEN,
        FTX1_SET_10W("PC1002;"),
        { "FT;", "FT1;" },
        { "FB;", "FB014200000;" },
        { "MD1;", "MD1D;" },
        FTX1_MENU("0508", "020"),
        FTX1_MENU("0502", "0"),
    };
    /* QRP MODE on, the 2 m menu at 8.0 W */
    static const struct cat_exchange qrp[] =
    {
        FTX1_FIELD_OPEN,
        FTX1_SET_10W("PC1005;"),
        FTX1_TX_MAIN("145290000", "4"),
        FTX1_MENU("0506", "080"),
        FTX1_MENU("0502", "1"),
    };
    /* a US 60 m channel is HF; DATA-U is not AM */
    static const struct cat_exchange sixty[] =
    {
        FTX1_FIELD_OPEN,
        FTX1_SET_10W("PC1009;"),
        FTX1_TX_MAIN("005332000", "C"),
        FTX1_MENU("0503", "090"),
        FTX1_MENU("0502", "0"),
    };
    /* 70 MHz FM: the 70 MHz menu */
    static const struct cat_exchange four_m[] =
    {
        FTX1_FIELD_OPEN,
        FTX1_SET_10W("PC1006;"),
        FTX1_TX_MAIN("070200000", "4"),
        FTX1_MENU("0505", "060"),
        FTX1_MENU("0502", "0"),
    };
    /* 70 MHz AM follows neither AM menu, so nothing explains it */
    static const struct cat_exchange four_m_am[] =
    {
        FTX1_FIELD_OPEN,
        FTX1_SET_10W("PC11.2;"),
        FTX1_TX_MAIN("070200000", "5"),
    };
    /* transmitting outside the bands the menus cover */
    static const struct cat_exchange no_band[] =
    {
        FTX1_FIELD_OPEN,
        FTX1_SET_10W("PC1008;"),
        FTX1_TX_MAIN("118100000", "4"),
    };
    /* a lower readback the menus don't explain, below the battery menu too */
    static const struct cat_exchange unexplained[] =
    {
        FTX1_FIELD_OPEN,
        FTX1_SET_10W("PC19.9;"),
        FTX1_TX_MAIN("145290000", "4"),
        FTX1_MENU("0506", "100"),
        FTX1_MENU("0502", "0"),
        FTX1_MENU("0501", "060"),
    };
    /* the SPA-1 on 2 m: its 144 MHz menu at 50 W */
    static const struct cat_exchange spa1[] =
    {
        { "AI;", "AI0;" },
        { "ID;", "ID0840;" },
        { "PC;", "PC2100;" },
        { "VE4;", "VE40110;" },
        { "AI;", "AI0;" },
        { "PC2100;", NULL },
        { "PC;", "PC2050;" },
        FTX1_ID_REPLY,
        FTX1_TX_MAIN("145290000", "4"),
        { "EX030708;", "EX030708050;" },
        FTX1_MENU("0502", "0"),
    };
    /* the SPA-1 with QRP MODE on */
    static const struct cat_exchange spa1_qrp[] =
    {
        { "AI;", "AI0;" },
        { "ID;", "ID0840;" },
        { "PC;", "PC2100;" },
        { "VE4;", "VE40110;" },
        { "AI;", "AI0;" },
        { "PC2100;", NULL },
        { "PC;", "PC2005;" },
        FTX1_ID_REPLY,
        FTX1_TX_MAIN("145290000", "4"),
        { "EX030708;", "EX030708050;" },
        FTX1_MENU("0502", "1"),
    };
    /* the SPA-1 on 20 m USB asked for 50 W, still at 25 W: not a limit */
    static const struct cat_exchange spa1_lost[] =
    {
        { "AI;", "AI0;" },
        { "ID;", "ID0840;" },
        { "PC;", "PC2100;" },
        { "VE4;", "VE40110;" },
        { "AI;", "AI0;" },
        { "PC2050;", NULL },
        { "PC;", "PC2025;" },
        FTX1_ID_REPLY,
        FTX1_TX_MAIN("014200000", "2"),
        { "EX030705;", "EX030705100;" },
        FTX1_MENU("0502", "0"),
    };
    /* a menu reply that isn't three digits */
    static const struct cat_exchange bad_menu[] =
    {
        FTX1_FIELD_OPEN,
        FTX1_SET_10W("PC1008;"),
        FTX1_TX_MAIN("145290000", "4"),
        { "EX030506;", "EX030506+80;" },
    };

    return run_ftx1_case("FTX-1 2 m menu limit", band_menu,
                         sizeof(band_menu) / sizeof(band_menu[0]),
                         set_ftx1_full_power)
           || run_ftx1_case("FTX-1 battery limit", battery,
                            sizeof(battery) / sizeof(battery[0]),
                            set_ftx1_full_power)
           || run_ftx1_case("FTX-1 setting lost on 12 V", lost_on_12v,
                            sizeof(lost_on_12v) / sizeof(lost_on_12v[0]),
                            set_ftx1_8w)
           || run_ftx1_case("FTX-1 setting lost twice", lost_twice,
                            sizeof(lost_twice) / sizeof(lost_twice[0]),
                            set_ftx1_8w_refused)
           || run_ftx1_case("FTX-1 AM-N limit on the TX VFO", am_split,
                            sizeof(am_split) / sizeof(am_split[0]),
                            set_ftx1_full_power)
           || run_ftx1_case("FTX-1 QRP limit", qrp,
                            sizeof(qrp) / sizeof(qrp[0]),
                            set_ftx1_full_power)
           || run_ftx1_case("FTX-1 60 m limit", sixty,
                            sizeof(sixty) / sizeof(sixty[0]),
                            set_ftx1_full_power)
           || run_ftx1_case("FTX-1 70 MHz limit", four_m,
                            sizeof(four_m) / sizeof(four_m[0]),
                            set_ftx1_full_power)
           || run_ftx1_case("FTX-1 70 MHz AM", four_m_am,
                            sizeof(four_m_am) / sizeof(four_m_am[0]),
                            set_ftx1_full_power_refused)
           || run_ftx1_case("FTX-1 limit outside the menu bands", no_band,
                            sizeof(no_band) / sizeof(no_band[0]),
                            set_ftx1_full_power_refused)
           || run_ftx1_case("FTX-1 unexplained readback", unexplained,
                            sizeof(unexplained) / sizeof(unexplained[0]),
                            set_ftx1_full_power_refused)
           || run_ftx1_case("FTX-1 SPA-1 2 m limit", spa1,
                            sizeof(spa1) / sizeof(spa1[0]),
                            set_ftx1_full_power)
           || run_ftx1_case("FTX-1 SPA-1 QRP limit", spa1_qrp,
                            sizeof(spa1_qrp) / sizeof(spa1_qrp[0]),
                            set_ftx1_full_power)
           || run_ftx1_case("FTX-1 SPA-1 lost setting", spa1_lost,
                            sizeof(spa1_lost) / sizeof(spa1_lost[0]),
                            set_ftx1_spa1_50w_refused)
           || run_ftx1_case("FTX-1 malformed menu reply", bad_menu,
                            sizeof(bad_menu) / sizeof(bad_menu[0]),
                            set_ftx1_full_power_bad_menu);
}

static int check_ftx1_field_scale(RIG *rig)
{
    const freq_t frequency = 14074000;
    const freq_range_t *range;
    unsigned int mwpower = 0;
    int ret = expect_ftx1_level(rig, RIG_OK, 0.6f);

    if (ret != RIG_OK)
    {
        return ret;
    }

    ret = rig_power2mW(rig, &mwpower, 1.0f, frequency, RIG_MODE_USB);
    range = rig_get_range(STATE(rig)->tx_range_list, frequency, RIG_MODE_USB);

    if (ret != RIG_OK || mwpower != 10000 || range == NULL
            || range->high_power != 10000 || range->low_power != 500
            || STATE(rig)->level_gran[rig_setting2idx(RIG_LEVEL_RFPOWER)].step.f
            != 1.0f / 100.0f)
    {
        fprintf(stderr, "Field scale: power2mW(1.0) %u mW, range %d-%d mW\n",
                mwpower, range ? range->low_power : -1,
                range ? range->high_power : -1);
        return -RIG_EPROTO;
    }

    return expect_ftx1_set(rig, 0.5f, RIG_OK);
}

/*
 * A Field head at 6 W (its battery limit) opens without the radio's power
 * being written, and 6 W reads as 0.6 of the head's 10 W.
 */
static int test_ftx1_field_scale(void)
{
    static const struct cat_exchange exchanges[] =
    {
        { "AI;", "AI0;" },
        { "ID;", "ID0840;" },
        { "PC;", "PC1006;" },
        { "VE4;", "?;" },
        { "PC;", "PC1006;" },
        { "AI;", "AI0;" },
        { "PC1005;", NULL },
        { "PC;", "PC1005;" },
        FTX1_ID_REPLY,
    };

    return run_ftx1_case("FTX-1 Field 10 W scale", exchanges,
                         sizeof(exchanges) / sizeof(exchanges[0]),
                         check_ftx1_field_scale);
}

/* no head yet: no scale, until a PC reply gives one */
static int convert_ftx1_unknown_head(RIG *rig)
{
    unsigned int mwpower = 0;
    float power = -1.0f;
    int ret;

    if (rig_power2mW(rig, &mwpower, 0.5f, 14074000, RIG_MODE_USB) != -RIG_ENAVAIL
            || rig_mW2power(rig, &power, 5000, 14074000, RIG_MODE_USB)
            != -RIG_ENAVAIL)
    {
        fprintf(stderr, "FTX-1 unknown head: conversions didn't fail\n");
        return -RIG_EPROTO;
    }

    ret = expect_ftx1_level(rig, RIG_OK, 0.5f);

    if (ret == RIG_OK
            && (rig_power2mW(rig, &mwpower, 0.5f, 14074000, RIG_MODE_USB) != RIG_OK
                || mwpower != 5000))
    {
        fprintf(stderr, "FTX-1 recovered head: power2mW(0.5) %u mW\n", mwpower);
        ret = -RIG_EPROTO;
    }

    return ret;
}

/* no head and no PC reply: nothing is set */
static int set_ftx1_unknown_head(RIG *rig)
{
    int ret = set_ftx1_power(rig, 0.5f);

    if (ret == RIG_OK)
    {
        fprintf(stderr, "FTX-1 unknown head: set succeeded\n");
        return -RIG_EPROTO;
    }

    return RIG_OK;
}

static int read_ftx1_other_head(RIG *rig)
{
    return expect_ftx1_level(rig, -RIG_EPROTO, 0.0f);
}

static int test_ftx1_head_consistency(void)
{
    static const struct cat_exchange unknown[] =
    {
        { "AI;", "AI0;" },
        { "ID;", "ID0840;" },
        { "PC;", "?;" },
        { "VE4;", "?;" },
        { "PC;", "PC1005;" },
    };
    static const struct cat_exchange unknown_set[] =
    {
        { "AI;", "AI0;" },
        { "ID;", "ID0840;" },
        { "PC;", "?;" },
        { "VE4;", "?;" },
        { "PC;", "?;" },
    };
    static const struct cat_exchange other_head[] =
    {
        FTX1_FIELD_OPEN,
        { "PC;", "PC2050;" },
    };

    return run_ftx1_case("FTX-1 unknown head conversions", unknown,
                         sizeof(unknown) / sizeof(unknown[0]),
                         convert_ftx1_unknown_head)
           || run_ftx1_case("FTX-1 unknown head set", unknown_set,
                            sizeof(unknown_set) / sizeof(unknown_set[0]),
                            set_ftx1_unknown_head)
           || run_ftx1_case("FTX-1 PC reply from another head", other_head,
                            sizeof(other_head) / sizeof(other_head[0]),
                            read_ftx1_other_head);
}

/*
 * After a PC exchange that stopped early, its replies can still arrive during
 * the next one. The next setting is then preceded by the read of a marker
 * item, a different one each time, and everything up to its reply is
 * skipped: the radio answers in order.
 */
static int set_ftx1_power_after_timeouts(RIG *rig, float power,
                                         int timeouts, int expected)
{
    int ret = RIG_OK;

    RIGPORT(rig)->timeout = 100;

    for (int i = 0; ret == RIG_OK && i < timeouts; i++)
    {
        ret = expect_ftx1_set(rig, power, -RIG_ETIMEOUT);
    }

    return ret != RIG_OK ? ret : expect_ftx1_set(rig, power, expected);
}

/* the first set times out; its replies arrive during the second */
static int set_ftx1_after_lost_replies(RIG *rig)
{
    return set_ftx1_power_after_timeouts(rig, 0.05f, 1, -RIG_ERJCTED);
}

static int set_ftx1_half_after_timeout(RIG *rig)
{
    return set_ftx1_power_after_timeouts(rig, 0.5f, 1, RIG_OK);
}

static int set_ftx1_half_after_two_timeouts(RIG *rig)
{
    return set_ftx1_power_after_timeouts(rig, 0.5f, 2, RIG_OK);
}

static int set_ftx1_half_after_three_timeouts(RIG *rig)
{
    return set_ftx1_power_after_timeouts(rig, 0.5f, 3, RIG_OK);
}

/* a read after a timed-out setting resyncs too */
static int read_ftx1_half_after_timeout(RIG *rig)
{
    int ret;

    RIGPORT(rig)->timeout = 100;
    ret = expect_ftx1_set(rig, 0.5f, -RIG_ETIMEOUT);
    return ret != RIG_OK ? ret : expect_ftx1_level(rig, RIG_OK, 0.5f);
}

/* a write that fails also leaves the replies out of step */
static int set_ftx1_half_after_write_error(RIG *rig)
{
    int fd = RIGPORT(rig)->fd;
    int ret;

    RIGPORT(rig)->fd = -1;
    ret = expect_ftx1_set(rig, 0.5f, -RIG_EIO);
    RIGPORT(rig)->fd = fd;
    return ret != RIG_OK ? ret : expect_ftx1_set(rig, 0.5f, RIG_OK);
}

/* 256 unrequested frames, more than an exchange reads */
#define FTX1_PC_FLOOD16 "FA014074000;FA014074000;FA014074000;FA014074000;" \
        "FA014074000;FA014074000;FA014074000;FA014074000;" \
        "FA014074000;FA014074000;FA014074000;FA014074000;" \
        "FA014074000;FA014074000;FA014074000;FA014074000;"
#define FTX1_PC_FLOOD256 FTX1_PC_FLOOD16 FTX1_PC_FLOOD16 FTX1_PC_FLOOD16 \
        FTX1_PC_FLOOD16 FTX1_PC_FLOOD16 FTX1_PC_FLOOD16 FTX1_PC_FLOOD16 \
        FTX1_PC_FLOOD16 FTX1_PC_FLOOD16 FTX1_PC_FLOOD16 FTX1_PC_FLOOD16 \
        FTX1_PC_FLOOD16 FTX1_PC_FLOOD16 FTX1_PC_FLOOD16 FTX1_PC_FLOOD16 \
        FTX1_PC_FLOOD16

static int set_ftx1_three_half_powers(RIG *rig)
{
    int ret = expect_ftx1_set(rig, 0.5f, RIG_OK);

    ret = ret != RIG_OK ? ret : expect_ftx1_set(rig, 0.5f, RIG_OK);
    return ret != RIG_OK ? ret : expect_ftx1_set(rig, 0.5f, RIG_OK);
}

static int set_ftx1_half_refused(RIG *rig)
{
    return expect_ftx1_set(rig, 0.5f, -RIG_ERJCTED);
}

#define FTX1_PC_TIMEOUT(set) \
        { "AI;", NULL }, \
        { set, NULL }, \
        { "PC;", NULL }, \
        { "ID;", NULL }

static int test_ftx1_late_replies(void)
{
    /* the late PC10.5; and ID reply, then the radio rejecting this one */
    static const struct cat_exchange late[] =
    {
        FTX1_FIELD_OPEN,
        FTX1_PC_TIMEOUT("PC10.5;"),
        { "EX040102;", "PC10.5;ID0840;EX0401021;" },
        { "AI;", "AI0;" },
        { "PC10.5;", NULL },
        { "PC;", "?;PC1005;" },
        FTX1_ID_REPLY,
    };
    /* no late replies */
    static const struct cat_exchange quiet[] =
    {
        FTX1_FIELD_OPEN,
        FTX1_PC_TIMEOUT("PC1005;"),
        { "EX040102;", "EX0401021;" },
        { "AI;", "AI0;" },
        { "PC1005;", NULL },
        { "PC;", "PC1005;" },
        FTX1_ID_REPLY,
    };
    /* with auto information on, unrequested frames among the late ones */
    static const struct cat_exchange late_ai_on[] =
    {
        FTX1_FIELD_OPEN,
        FTX1_PC_TIMEOUT("PC1005;"),
        { "EX040102;", "PC1005;FA014074000;ID0840;EX0401021;" },
        { "AI;", "AI0;" },
        { "PC1005;", NULL },
        { "PC;", "PC1005;" },
        FTX1_ID_REPLY,
    };
    /* the resync stops early too; its marker reply comes during the next */
    static const struct cat_exchange late_twice[] =
    {
        FTX1_FIELD_OPEN,
        FTX1_PC_TIMEOUT("PC1005;"),
        { "EX040102;", "PC1005;ID0840;" },
        { "EX040103;", "EX0401021;EX0401031;" },
        { "AI;", "AI0;" },
        { "PC1005;", NULL },
        { "PC;", "PC1005;" },
        FTX1_ID_REPLY,
    };
    /* an earlier resync's late marker reply doesn't end this one */
    static const struct cat_exchange stale_marker[] =
    {
        FTX1_FIELD_OPEN,
        FTX1_PC_TIMEOUT("PC1005;"),
        { "EX040102;", "PC1005;ID0840;" },
        { "EX040103;", "EX0401021;" },
        { "EX040104;", "EX0401031;EX0401046;" },
        { "AI;", "AI0;" },
        { "PC1005;", NULL },
        { "PC;", "PC1005;" },
        FTX1_ID_REPLY,
    };
    /*
     * the read resyncs before it sends PC; (newcat flushes before every
     * read, so this shows the marker read, not that late replies are skipped)
     */
    static const struct cat_exchange late_read[] =
    {
        FTX1_FIELD_OPEN,
        FTX1_PC_TIMEOUT("PC1005;"),
        { "EX040102;", "AI0;PC1005;ID0840;EX0401021;" },
        { "PC;", "PC1005;" },
    };
    /* with auto information off, more PC replies than the exchange has */
    static const struct cat_exchange extra[] =
    {
        FTX1_FIELD_OPEN,
        { "AI;", "AI0;" },
        { "PC1005;", NULL },
        { "PC;", "PC1005;PC1005;PC1005;PC1005;PC1005;" },
        FTX1_ID_REPLY,
        { "AI;", "AI0;" },
        { "PC1005;", NULL },
        { "PC;", "PC1005;" },
        FTX1_ID_REPLY,
    };
    /* more replies than an exchange reads, then a resync and a clean resend */
    static const struct cat_exchange flood[] =
    {
        FTX1_FIELD_OPEN,
        { "AI;", "AI1;" },
        { "PC1005;", NULL },
        { "PC;", FTX1_PC_FLOOD256 },
        FTX1_ID_REPLY,
        { "EX040102;", "EX0401021;" },
        { "AI;", "AI0;" },
        { "PC1005;", NULL },
        { "PC;", "PC1005;" },
        FTX1_ID_REPLY,
    };
    /* replies left from other commands come before the AI reply */
    static const struct cat_exchange stale[] =
    {
        FTX1_FIELD_OPEN,
        { "AI;", "ID0840;?;PC1003;AI0;" },
        { "PC1005;", NULL },
        { "PC;", "PC1005;" },
        FTX1_ID_REPLY,
    };
    /*
     * with auto information on, a change of power is echoed first, here after
     * a turn of the power knob; the last PC frame is the read-back
     */
    static const struct cat_exchange ai_on[] =
    {
        FTX1_FIELD_OPEN,
        { "AI;", "AI1;" },
        { "PC1005;", "PC1003;PC1005;FA014074000;" },
        { "PC;", "RM1112000;PC1005;" },
        FTX1_ID_REPLY,
    };
    /* refused, though the radio already holds that power */
    static const struct cat_exchange refused_held[] =
    {
        FTX1_FIELD_OPEN,
        { "AI;", "AI0;" },
        { "PC1005;", "?;" },
        { "PC;", "PC1005;" },
        FTX1_ID_REPLY,
    };
    /*
     * with auto information off: an unrequested frame, a ?; after the PC
     * reply, or two ?; don't fit, and the setting is sent once more
     */
    static const struct cat_exchange misfits[] =
    {
        FTX1_FIELD_OPEN,
        { "AI;", "AI0;" },
        { "PC1005;", "FA014074000;" },
        { "PC;", "PC1005;" },
        FTX1_ID_REPLY,
        { "AI;", "AI0;" },
        { "PC1005;", NULL },
        { "PC;", "PC1005;" },
        FTX1_ID_REPLY,
        { "AI;", "AI0;" },
        { "PC1005;", NULL },
        { "PC;", "PC1005;?;" },
        FTX1_ID_REPLY,
        { "AI;", "AI0;" },
        { "PC1005;", NULL },
        { "PC;", "PC1005;" },
        FTX1_ID_REPLY,
        { "AI;", "AI0;" },
        { "PC1005;", "?;?;" },
        { "PC;", "PC1005;" },
        FTX1_ID_REPLY,
        { "AI;", "AI0;" },
        { "PC1005;", NULL },
        { "PC;", "PC1005;" },
        FTX1_ID_REPLY,
    };
    static const struct cat_exchange write_error[] =
    {
        FTX1_FIELD_OPEN,
        { "EX040102;", "EX0401021;" },
        { "AI;", "AI0;" },
        { "PC1005;", NULL },
        { "PC;", "PC1005;" },
        FTX1_ID_REPLY,
    };

    return run_ftx1_case("FTX-1 late PC replies", late,
                         sizeof(late) / sizeof(late[0]),
                         set_ftx1_after_lost_replies)
           || run_ftx1_case("FTX-1 PC set after a timeout", quiet,
                            sizeof(quiet) / sizeof(quiet[0]),
                            set_ftx1_half_after_timeout)
           || run_ftx1_case("FTX-1 late PC replies, AI on", late_ai_on,
                            sizeof(late_ai_on) / sizeof(late_ai_on[0]),
                            set_ftx1_half_after_timeout)
           || run_ftx1_case("FTX-1 late PC replies twice", late_twice,
                            sizeof(late_twice) / sizeof(late_twice[0]),
                            set_ftx1_half_after_two_timeouts)
           || run_ftx1_case("FTX-1 PC set, stale marker", stale_marker,
                            sizeof(stale_marker) / sizeof(stale_marker[0]),
                            set_ftx1_half_after_three_timeouts)
           || run_ftx1_case("FTX-1 PC read after a timeout", late_read,
                            sizeof(late_read) / sizeof(late_read[0]),
                            read_ftx1_half_after_timeout)
           || run_ftx1_case("FTX-1 extra PC replies", extra,
                            sizeof(extra) / sizeof(extra[0]),
                            set_ftx1_half_power)
           || run_ftx1_case("FTX-1 too many PC replies", flood,
                            sizeof(flood) / sizeof(flood[0]),
                            set_ftx1_half_power)
           || run_ftx1_case("FTX-1 PC set, stale replies", stale,
                            sizeof(stale) / sizeof(stale[0]),
                            set_ftx1_half_power)
           || run_ftx1_case("FTX-1 PC set, AI on", ai_on,
                            sizeof(ai_on) / sizeof(ai_on[0]),
                            set_ftx1_half_power)
           || run_ftx1_case("FTX-1 PC set refused, power held", refused_held,
                            sizeof(refused_held) / sizeof(refused_held[0]),
                            set_ftx1_half_refused)
           || run_ftx1_case("FTX-1 PC replies that don't fit", misfits,
                            sizeof(misfits) / sizeof(misfits[0]),
                            set_ftx1_three_half_powers)
           || run_ftx1_case("FTX-1 PC set after a write error", write_error,
                            sizeof(write_error) / sizeof(write_error[0]),
                            set_ftx1_half_after_write_error);
}

#undef FTX1_PC_TIMEOUT
#undef FTX1_PC_FLOOD256
#undef FTX1_PC_FLOOD16

#define FTX1_SPA1_OPEN \
        { "AI;", "AI0;" }, \
        { "ID;", "ID0840;" }, \
        { "PC;", "PC2100;" }, \
        { "VE4;", "VE40110;" }

/* a SPA-1 asked for 100 W */
#define FTX1_SET_100W(reply) \
        { "AI;", "AI0;" }, \
        { "PC2100;", NULL }, \
        { "PC;", reply }, \
        FTX1_ID_REPLY

static int test_ftx1_power_menus(void)
{
    /* the Field head's AM V/U menu on 70 cm */
    static const struct cat_exchange am_uhf[] =
    {
        FTX1_FIELD_OPEN,
        FTX1_SET_10W("PC12.5;"),
        FTX1_TX_MAIN("433000000", "5"),
        FTX1_MENU("0509", "025"),
        FTX1_MENU("0502", "0"),
    };
    /* the 50 MHz and 430 MHz menus */
    static const struct cat_exchange six_m[] =
    {
        FTX1_FIELD_OPEN,
        FTX1_SET_10W("PC1008;"),
        FTX1_TX_MAIN("050200000", "2"),
        FTX1_MENU("0504", "080"),
        FTX1_MENU("0502", "0"),
    };
    static const struct cat_exchange seventy_cm[] =
    {
        FTX1_FIELD_OPEN,
        FTX1_SET_10W("PC1009;"),
        FTX1_TX_MAIN("446000000", "4"),
        FTX1_MENU("0507", "090"),
        FTX1_MENU("0502", "0"),
    };
    /* QRP MODE on battery: the battery menu at 4.0 W is the lower limit */
    static const struct cat_exchange qrp_battery[] =
    {
        FTX1_FIELD_OPEN,
        FTX1_SET_10W("PC1004;"),
        FTX1_TX_MAIN("145290000", "4"),
        FTX1_MENU("0506", "100"),
        FTX1_MENU("0502", "1"),
        FTX1_MENU("0501", "040"),
        { "AI;", "AI0;" },
        { "PC14.1;", NULL },
        { "PC;", "PC1004;" },
        FTX1_ID_REPLY,
    };
    /* AM on 2 m on battery: the battery menu at 2.0 W, below the AM menu */
    static const struct cat_exchange am_battery[] =
    {
        FTX1_FIELD_OPEN,
        FTX1_SET_10W("PC1002;"),
        FTX1_TX_MAIN("145290000", "5"),
        FTX1_MENU("0509", "025"),
        FTX1_MENU("0502", "0"),
        FTX1_MENU("0501", "020"),
        { "AI;", "AI0;" },
        { "PC12.1;", NULL },
        { "PC;", "PC1002;" },
        FTX1_ID_REPLY,
    };
    /* the SPA-1's AM menus on HF and 2 m, and its 430 MHz menu */
    static const struct cat_exchange spa1_am_hf[] =
    {
        FTX1_SPA1_OPEN,
        FTX1_SET_100W("PC2025;"),
        FTX1_TX_MAIN("014200000", "5"),
        { "EX030710;", "EX030710025;" },
        FTX1_MENU("0502", "0"),
    };
    static const struct cat_exchange spa1_am_vhf[] =
    {
        FTX1_SPA1_OPEN,
        FTX1_SET_100W("PC2013;"),
        FTX1_TX_MAIN("145290000", "D"),
        { "EX030711;", "EX030711013;" },
        FTX1_MENU("0502", "0"),
    };
    static const struct cat_exchange spa1_uhf[] =
    {
        FTX1_SPA1_OPEN,
        FTX1_SET_100W("PC2040;"),
        { "FT;", "FT1;" },
        { "FB;", "FB443350000;" },
        { "MD1;", "MD14;" },
        { "EX030709;", "EX030709040;" },
        FTX1_MENU("0502", "0"),
    };

    return run_ftx1_case("FTX-1 AM V/U limit", am_uhf,
                         sizeof(am_uhf) / sizeof(am_uhf[0]),
                         set_ftx1_full_power)
           || run_ftx1_case("FTX-1 50 MHz limit", six_m,
                            sizeof(six_m) / sizeof(six_m[0]),
                            set_ftx1_full_power)
           || run_ftx1_case("FTX-1 430 MHz limit", seventy_cm,
                            sizeof(seventy_cm) / sizeof(seventy_cm[0]),
                            set_ftx1_full_power)
           || run_ftx1_case("FTX-1 QRP and battery limits", qrp_battery,
                            sizeof(qrp_battery) / sizeof(qrp_battery[0]),
                            set_ftx1_full_power)
           || run_ftx1_case("FTX-1 AM and battery limits", am_battery,
                            sizeof(am_battery) / sizeof(am_battery[0]),
                            set_ftx1_full_power)
           || run_ftx1_case("FTX-1 SPA-1 AM limit on HF", spa1_am_hf,
                            sizeof(spa1_am_hf) / sizeof(spa1_am_hf[0]),
                            set_ftx1_full_power)
           || run_ftx1_case("FTX-1 SPA-1 AM-N limit on 2 m", spa1_am_vhf,
                            sizeof(spa1_am_vhf) / sizeof(spa1_am_vhf[0]),
                            set_ftx1_full_power)
           || run_ftx1_case("FTX-1 SPA-1 430 MHz limit", spa1_uhf,
                            sizeof(spa1_uhf) / sizeof(spa1_uhf[0]),
                            set_ftx1_full_power);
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
    rig_register(&ft710_caps);
    rig_register(&ft9000_caps);
    rig_register(&ft891_caps);
    rig_register(&ft991_caps);
    rig_register(&ftx1_caps);

    result = run_case("FT-891 tune", RIG_MODEL_FT891, ACTION_TUNE,
                      "AC002;", PEER_SUCCESS, RIG_OK, 0, 0) != 0
             || run_case("FT-891 rejected tune", RIG_MODEL_FT891,
                         ACTION_TUNE, "AC002;", PEER_REJECT,
                         -RIG_ERJCTED, 0, 1) != 0
             || run_case("FT-891 tune timeout", RIG_MODEL_FT891,
                         ACTION_TUNE, "AC002;", PEER_TIMEOUT,
                         -RIG_ETIMEOUT, 0, 0) != 0
             || run_case("FT-710 fast tune", RIG_MODEL_FT710,
                         ACTION_TUNE, "AC003;", PEER_SUCCESS,
                         RIG_OK, 1, 0) != 0
             || run_case("FT-891 tuner off", RIG_MODEL_FT891,
                         ACTION_TUNER_OFF, "AC000;", PEER_SUCCESS,
                         RIG_OK, 0, 0) != 0
             || run_case("FT-891 tuner on", RIG_MODEL_FT891,
                         ACTION_TUNER_ON, "AC001;", PEER_SUCCESS,
                         RIG_OK, 0, 0) != 0
             || run_case("FT-891 rejected tuner on", RIG_MODEL_FT891,
                         ACTION_TUNER_ON, "AC001;", PEER_REJECT,
                         -RIG_ERJCTED, 0, 0) != 0
             || run_case("FT-710 tune", RIG_MODEL_FT710, ACTION_TUNE,
                         "AC003;", PEER_SUCCESS, RIG_OK, 0, 0) != 0
             || run_case("FT-9000 tune", RIG_MODEL_FT9000, ACTION_TUNE,
                         "AC002;", PEER_SUCCESS, RIG_OK, 0, 0) != 0
             || run_case("FT-991 tune", RIG_MODEL_FT991, ACTION_TUNE,
                         "AC002;", PEER_SUCCESS, RIG_OK, 0, 0) != 0
             || test_ft991_clock() != 0
             || test_ftx1_ext_parm_units() != 0
             || test_ftx1_rptr_offs_steps() != 0
             || test_ftx1_text_values() != 0
             || test_ftx1_ex_set_checked() != 0
             || test_ftx1_ex_late_replies() != 0
             || test_ftx1_ex_reads() != 0
             || test_ftx1_ts_offs_after_timeouts() != 0
             || test_ftx1_set_ts() != 0
             || test_ftx1_dial_and_dimmer() != 0
             || test_ftx1_menu_addresses() != 0
             || test_ftx1_field_power_recovery() != 0
             || test_ftx1_spa1_power_meter() != 0
             || test_ftx1_power_rounding() != 0
             || test_ftx1_head_change_on_reopen() != 0
             || test_ftx1_power_replies() != 0
             || test_ftx1_power_limits() != 0
             || test_ftx1_field_scale() != 0
             || test_ftx1_head_consistency() != 0
             || test_ftx1_late_replies() != 0
             || test_ftx1_power_menus() != 0;

#ifdef _WIN32
    WSACleanup();
#endif

    return result;
}
