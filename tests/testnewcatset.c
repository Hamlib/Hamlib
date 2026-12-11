/*
 * Hamlib Yaesu NewCAT command transaction tests
 * Copyright (c) 2026 by Hamlib Team
 *
 * This library is free software; you can redistribute it and/or
 * modify it under the terms of the GNU Lesser General Public
 * License as published by the Free Software Foundation; either
 * version 2.1 of the License, or (at your option) any later version.
 */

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

static int run_ftx1_case(const char *name, const struct cat_exchange *exchanges,
                         size_t count, int (*exercise)(RIG *))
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

    rig = rig_init(RIG_MODEL_FTX1);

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
