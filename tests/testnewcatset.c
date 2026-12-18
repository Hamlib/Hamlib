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
#include "misc.h"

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
    RIGPORT(rig)->timeout = 100;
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

static int read_ftx1_menu_addresses(RIG *rig)
{
    const struct confparams *position = rig_ext_lookup(rig, "DT_MY_POSITION");
    const struct confparams *packet = rig_ext_lookup(rig, "RING_MY_PACKET");
    value_t value = { .f = -1 };

    if (!position || !packet)
    {
        return -RIG_EINVAL;
    }

    if (rig->caps->get_ext_parm(rig, position->token, &value) != RIG_OK
            || value.f != 0
            || rig->caps->get_ext_parm(rig, packet->token, &value) != RIG_OK
            || value.f != 1)
    {
        return -RIG_EPROTO;
    }

    value.f = 1;
    int ret = rig->caps->set_ext_parm(rig, position->token, value);
    value.f = 0;
    return ret != RIG_OK ? ret : rig->caps->set_ext_parm(rig, packet->token, value);
}

static int test_ftx1_menu_addresses(void)
{
    static const struct cat_exchange exchanges[] =
    {
        { "AI;", "AI0;" }, { "ID;", "ID0840;" },
        { "PC;", "PC2100;" }, { "VE4;", "VE40110;" },
        { "EX050201;", "EX0502010;" },
        { "EX080405;", "EX0804051;" },
        { "EX0502011;", NULL },
        { "EX0804050;", NULL },
    };

    return run_ftx1_case("FTX-1 menu addresses", exchanges,
                         sizeof(exchanges) / sizeof(exchanges[0]),
                         read_ftx1_menu_addresses);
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
    return ret != RIG_OK ? ret
           : set_ftx1_ext_parm(rig, "DISP_AUTO_PWR_OFF", 4, RIG_OK);
}

/*
 * The script opens as an SPA-1; the Field head's menus are writable whichever
 * head is attached.
 */
static int test_ftx1_ext_parm_units(void)
{
    static const struct cat_exchange exchanges[] =
    {
        { "AI;", "AI0;" },
        { "ID;", "ID0840;" },
        { "PC;", "PC2100;" },
        { "VE4;", "VE40110;" },
        { "EX030503100;", NULL },
        { "EX030504090;", NULL },
        { "EX030503005;", NULL },
        { "EX030503;", "EX030503100;" },
        { "EX0103182000;", NULL },
        { "EX010318;", "EX0103180012;" },
        { "EX010322005;", NULL },
        { "EX04010704;", NULL },
    };

    return run_ftx1_case("FTX-1 ext parm units", exchanges,
                         sizeof(exchanges) / sizeof(exchanges[0]),
                         set_ftx1_ext_parm_units);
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
        { "PC1005;", NULL },
        { "PC;", "PC1005;" },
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

/* 2 W and 5 W on the 6 W battery scale are repeating decimals */
static int set_ftx1_battery_whole_watts(RIG *rig)
{
    int ret = set_ftx1_power(rig, 0.333333f);

    return ret != RIG_OK ? ret : set_ftx1_power(rig, 0.833333f);
}

/*
 * just below full scale, and a value stepped up from the minimum; a level
 * that isn't a number sends nothing
 */
static int set_ftx1_12v_rounded_watts(RIG *rig)
{
    int ret = set_ftx1_power(rig, 0.999f);

    ret = ret != RIG_OK ? ret : set_ftx1_power(rig, 0.05f + 25 * 0.01f);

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
    static const struct cat_exchange battery[] =
    {
        { "AI;", "AI0;" },
        { "ID;", "ID0840;" },
        { "PC;", "PC1005;" },
        { "PC;", "PC1005;" },
        { "PC1008;", NULL },
        { "PC;", "PC1006;" },
        { "PC1005;", NULL },
        { "VE4;", "?;" },
        { "PC1002;", NULL },
        { "PC;", "PC1002;" },
        { "PC1005;", NULL },
        { "PC;", "PC1005;" },
    };
    static const struct cat_exchange field_12v[] =
    {
        { "AI;", "AI0;" },
        { "ID;", "ID0840;" },
        { "PC;", "PC1005;" },
        { "PC;", "PC1005;" },
        { "PC1008;", NULL },
        { "PC;", "PC1008;" },
        { "PC1005;", NULL },
        { "VE4;", "?;" },
        { "PC1010;", NULL },
        { "PC;", "PC1010;" },
        { "PC1003;", NULL },
        { "PC;", "PC1003;" },
    };
    static const struct cat_exchange spa1[] =
    {
        { "AI;", "AI0;" },
        { "ID;", "ID0840;" },
        { "PC;", "PC2100;" },
        { "VE4;", "VE40110;" },
        { "PC2023;", NULL },
        { "PC;", "PC2023;" },
        { "PC2053;", NULL },
        { "PC;", "PC2053;" },
    };

    return run_ftx1_case("FTX-1 battery whole watts", battery,
                         sizeof(battery) / sizeof(battery[0]),
                         set_ftx1_battery_whole_watts)
           || run_ftx1_case("FTX-1 12 V power rounding", field_12v,
                            sizeof(field_12v) / sizeof(field_12v[0]),
                            set_ftx1_12v_rounded_watts)
           || run_ftx1_case("FTX-1 SPA-1 power rounding", spa1,
                            sizeof(spa1) / sizeof(spa1[0]),
                            set_ftx1_spa1_rounded_watts);
}

/* a second open without a close must not keep the battery head's limits */
static int reopen_ftx1_as_spa1(RIG *rig)
{
    const int index = rig_setting2idx(RIG_LEVEL_RFPOWER);
    const gran_t *gran = &STATE(rig)->level_gran[index];
    const gran_t *caps = &rig->caps->level_gran[index];
    const freq_range_t *vhf;
    const freq_range_t *hf;
    int ret;

    if (gran->max.f != caps->max.f || gran->step.f == caps->step.f)
    {
        fprintf(stderr, "FTX-1 reopen: battery grid not set (%g/%g)\n",
                gran->min.f, gran->step.f);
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
        { "PC;", "PC1005;" },
        { "PC1008;", NULL },
        { "PC;", "PC1006;" },
        { "PC1005;", NULL },
        { "VE4;", "?;" },
        { "AI;", "AI0;" },
        { "PC;", "PC2100;" },
        { "VE4;", "VE40110;" },
    };

    return run_ftx1_case("FTX-1 head change on reopen", exchanges,
                         sizeof(exchanges) / sizeof(exchanges[0]),
                         reopen_ftx1_as_spa1);
}

static int test_ft991_band_slots(void)
{
    RIG rig = {0};

    rig.caps = &ft991_caps;

    if (rig_get_band_rig(&rig, 0, "BAND2M") != 15
            || rig_get_band_rig(&rig, 0, "BAND70CM") != 16
            || rig_get_band_rig(&rig, 0, "BAND33CM") != -RIG_EINVAL)
    {
        fprintf(stderr, "FT-991 band slots do not match the CAT table\n");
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
             || test_ftx1_menu_addresses() != 0
             || test_ftx1_ext_parm_units() != 0
             || test_ftx1_text_values() != 0
             || test_ftx1_field_power_recovery() != 0
             || test_ftx1_spa1_power_meter() != 0
             || test_ftx1_power_rounding() != 0
             || test_ftx1_head_change_on_reopen() != 0
             || test_ft991_band_slots() != 0;

#ifdef _WIN32
    WSACleanup();
#endif

    return result;
}
