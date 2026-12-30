/*
 * Hamlib NET rigctl parser tests
 * Copyright (c) 2026 by Hamlib Team
 *
 * This library is free software; you can redistribute it and/or
 * modify it under the terms of the GNU Lesser General Public
 * License as published by the Free Software Foundation; either
 * version 2.1 of the License, or (at your option) any later version.
 */

#include "hamlib/config.h"

#include <locale.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#if defined(HAVE_SOCKETPAIR) && defined(HAVE_SYS_SOCKET_H) && \
    defined(HAVE_UNISTD_H)
#define HAVE_NETRIGCTL_SOCKET_TEST 1
#include <pthread.h>
#include <sys/socket.h>
#include <unistd.h>
#endif

#include "hamlib/rig.h"
#include "hamlib/port.h"
#include "hamlib/rig_state.h"

#include "../rigs/dummy/dummy.h"
#include "../rigs/dummy/dummy_common.h"

#ifdef HAVE_NETRIGCTL_SOCKET_TEST
enum wire_operation
{
    WIRE_SET_FREQ,
    WIRE_GET_FREQ,
    WIRE_SET_SPLIT_FREQ,
    WIRE_SET_LEVEL,
    WIRE_GET_LEVEL,
    WIRE_SET_PARM,
    WIRE_GET_PARM,
    WIRE_MW2POWER,
    WIRE_POWER2MW,
    WIRE_OPEN,
    WIRE_GET_INFO
};

struct wire_case
{
    const char *name;
    enum wire_operation operation;
    const char *expected_command;
    const char *response;
    int expected_status;
    double expected_value;
    int check_value;
};

struct wire_peer
{
    int fd;
    const char *expected_command;
    const char *response;
    int status;
};
#endif

struct parse_case
{
    const char *name;
    char *value;
    int expected_ret;
    int expected_count;
    const enum agc_level_e *expected_levels;
};

static const char *comma_locales[] = {
    "de_DE.UTF-8",
    "de_DE.utf8",
    "fr_FR.UTF-8",
    "fr_FR.utf8",
    "German_Germany.1252",
    "French_France.1252"
};

static int activate_comma_locale(char **saved_locale)
{
    const char *current_locale = setlocale(LC_NUMERIC, NULL);

    *saved_locale = current_locale == NULL ? NULL : strdup(current_locale);

    if (current_locale != NULL && *saved_locale == NULL)
    {
        return -1;
    }

    for (size_t i = 0; i < sizeof(comma_locales) / sizeof(comma_locales[0]); i++)
    {
        if (setlocale(LC_NUMERIC, comma_locales[i]) != NULL
                && strcmp(localeconv()->decimal_point, ",") == 0)
        {
            return 1;
        }
    }

    return 0;
}

static void restore_numeric_locale(char *saved_locale)
{
    if (saved_locale != NULL)
    {
        setlocale(LC_NUMERIC, saved_locale);
        free(saved_locale);
    }
}

static void fill_levels(enum agc_level_e *levels, enum agc_level_e value)
{
    for (int i = 0; i < HAMLIB_MAX_AGC_LEVELS; i++)
    {
        levels[i] = value;
    }
}

static int expect_state(const char *name, const enum agc_level_e *levels,
                        const enum agc_level_e *expected, int count,
                        int expected_count)
{
    if (count != expected_count)
    {
        fprintf(stderr, "%s: expected count %d, got %d\n", name,
                expected_count, count);
        return 1;
    }

    for (int i = 0; i < HAMLIB_MAX_AGC_LEVELS; i++)
    {
        if (levels[i] != expected[i])
        {
            fprintf(stderr, "%s: level %d expected %d, got %d\n", name, i,
                    expected[i], levels[i]);
            return 1;
        }
    }

    return 0;
}

#ifdef HAVE_NETRIGCTL_SOCKET_TEST
static int read_line(int fd, char *buffer, size_t capacity)
{
    size_t used = 0;

    while (used + 1 < capacity)
    {
        ssize_t count = read(fd, buffer + used, 1);

        if (count != 1) { return -1; }

        if (buffer[used++] == '\n')
        {
            buffer[used] = '\0';
            return 0;
        }
    }

    return -1;
}

static int write_all(int fd, const char *buffer, size_t length)
{
    size_t written = 0;

    while (written < length)
    {
        ssize_t count = write(fd, buffer + written, length - written);

        if (count <= 0) { return -1; }

        written += (size_t)count;
    }

    return 0;
}

static void register_client_models(void)
{
    static int registered;

    if (!registered)
    {
        rig_register(&netrigctl_caps);
        rig_register(&quisk_caps);
        registered = 1;
    }
}

static void *run_wire_peer(void *arg)
{
    struct wire_peer *peer = arg;
    char command[128];
    int command_matches;

    peer->status = -1;

    if (strcmp(peer->expected_command, "\\dump_state\n") == 0)
    {
        if (read_line(peer->fd, command, sizeof(command)) != 0
                || strcmp(command, "\\chk_vfo\n") != 0
                || write_all(peer->fd, "0\n", 2) != 0)
        {
            return NULL;
        }
    }

    if (read_line(peer->fd, command, sizeof(command)) != 0) { return NULL; }

    command_matches = strcmp(command, peer->expected_command) == 0;

    if (!command_matches)
    {
        fprintf(stderr, "expected command '%s', got '%s'", peer->expected_command,
                command);
    }

    if (write_all(peer->fd, peer->response, strlen(peer->response)) != 0)
    {
        return NULL;
    }

    peer->status = command_matches ? 0 : 1;
    return NULL;
}

static int invoke_wire_operation(RIG *rig, enum wire_operation operation,
                                 double *result)
{
    value_t value = { .f = 0.5f };
    freq_t frequency = 0.0;
    unsigned int mwpower = 0;
    float power = 0.0f;
    int status;

    switch (operation)
    {
    case WIRE_SET_FREQ:
        return rig->caps->set_freq(rig, RIG_VFO_A, 7177000.0);

    case WIRE_GET_FREQ:
        status = rig->caps->get_freq(rig, RIG_VFO_A, &frequency);
        *result = frequency;
        return status;

    case WIRE_SET_SPLIT_FREQ:
        return rig->caps->set_split_freq(rig, RIG_VFO_A, 7177000.0);

    case WIRE_SET_LEVEL:
        return rig->caps->set_level(rig, RIG_VFO_A, RIG_LEVEL_AF, value);

    case WIRE_GET_LEVEL:
        status = rig->caps->get_level(rig, RIG_VFO_A, RIG_LEVEL_AF, &value);
        *result = value.f;
        return status;

    case WIRE_SET_PARM:
        return rig->caps->set_parm(rig, RIG_PARM_BACKLIGHT, value);

    case WIRE_GET_PARM:
        status = rig->caps->get_parm(rig, RIG_PARM_BACKLIGHT, &value);
        *result = value.f;
        return status;

    case WIRE_MW2POWER:
        status = rig->caps->mW2power(rig, &power, 100000, 1296000000.0,
                                     RIG_MODE_PKTUSB);
        *result = power;
        return status;

    case WIRE_POWER2MW:
        status = rig->caps->power2mW(rig, &mwpower, 0.5f, 7177000.0,
                                     RIG_MODE_USB);
        *result = mwpower;
        return status;

    case WIRE_OPEN:
        return rig->caps->rig_open(rig);

    case WIRE_GET_INFO:
        return rig->caps->get_info(rig) == NULL ? -RIG_EPROTO : RIG_OK;
    }

    return -RIG_EINVAL;
}

static int run_wire_on_rig(const struct wire_case *test, RIG *rig,
                           int check_locale)
{
    int sockets[2];
    pthread_t thread;
    struct wire_peer peer = { .fd = -1,
        .expected_command = test->expected_command,
        .response = test->response,
        .status = -1
    };
    rig_model_t model = rig->caps->rig_model;
    int retval;
    double result = 0.0;

    if (socketpair(AF_UNIX, SOCK_STREAM, 0, sockets) != 0)
    {
        perror("socketpair");
        return 1;
    }

    peer.fd = sockets[1];

    if (pthread_create(&thread, NULL, run_wire_peer, &peer) != 0)
    {
        close(sockets[0]);
        close(sockets[1]);
        return 1;
    }

    RIGPORT(rig)->fd = sockets[0];
    RIGPORT(rig)->timeout = 500;
    RIGPORT(rig)->retry = 0;
    retval = invoke_wire_operation(rig, test->operation, &result);

    RIGPORT(rig)->fd = -1;
    close(sockets[0]);
    pthread_join(thread, NULL);
    close(sockets[1]);

    if (peer.status != 0 || retval != test->expected_status)
    {
        fprintf(stderr, "%s model %d: expected status 0/%d, got %d/%d\n",
                test->name, model, test->expected_status, peer.status, retval);
        return 1;
    }

    if (test->check_value && result != test->expected_value)
    {
        fprintf(stderr, "%s model %d: expected value %g, got %g\n",
                test->name, model, test->expected_value, result);
        return 1;
    }

    if (check_locale && strcmp(localeconv()->decimal_point, ",") != 0)
    {
        fprintf(stderr, "%s: numeric locale was not restored\n", test->name);
        return 1;
    }

    return 0;
}

static int run_wire_case(const struct wire_case *test, rig_model_t model,
                         int check_locale)
{
    RIG *rig = rig_init(model);

    if (!rig) { return 1; }

    int result = run_wire_on_rig(test, rig, check_locale);
    rig_cleanup(rig);
    return result;
}

static int open_with_masks(RIG *rig, const char *masks, int status)
{
    char response[2048];
    const struct wire_case test =
    {
        "capability masks", WIRE_OPEN, "\\dump_state\n", response, status, 0, 0
    };
    /* Protocol 0 with empty ranges, tuning steps, filters and dB lists. */
    snprintf(response, sizeof(response),
             "0\n1\n2\n0 0 0 0 0 0 0\n0 0 0 0 0 0 0\n"
             "0 0\n0 0\n0\n0\n0\n0\n0\n0\n%s", masks);
    return run_wire_on_rig(&test, rig, 0);
}

static int check_masks(RIG *rig, const setting_t expected[6])
{
    const struct rig_caps *caps = rig->caps;
    const struct rig_state *rs = HAMLIB_STATE(rig);
    const setting_t advertised[] =
    {
        caps->has_get_func, caps->has_set_func, caps->has_get_level,
        caps->has_set_level, caps->has_get_parm, caps->has_set_parm
    };
    const setting_t active[] =
    {
        rs->has_get_func, rs->has_set_func, rs->has_get_level,
        rs->has_set_level, rs->has_get_parm, rs->has_set_parm
    };

    for (size_t i = 0; i < 6; ++i)
    {
        if (advertised[i] != expected[i] || active[i] != expected[i])
        {
            fprintf(stderr, "wrong capability mask at index %zu\n", i);
            return 1;
        }
    }

    return 0;
}

static int test_session_masks(void)
{
    char oversized[1100];
    memset(oversized, '0', sizeof(oversized) - 1);
    oversized[sizeof(oversized) - 1] = '\0';
    const char *invalid[] =
    {
        "-1", " +1", "0x", "", "0x10000000000000000", "42junk", oversized
    };
    const setting_t high[] =
    {
        UINT64_C(0x8000000000000002), 0, UINT64_C(0xfffeff7083ffffff),
        UINT64_MAX, 17, 32
    };
    const setting_t empty[6] = { 0 };
    const setting_t low[] = { 1, 2, 3, 4, 5, 6 };
    const char *valid = " 0x8000000000000002 \r\n0\n0xfffeff7083ffffff\n"
                        "0xffffffffffffffff\n17\n0x20\n";
    RIG *first = rig_init(RIG_MODEL_NETRIGCTL);
    RIG *second = rig_init(RIG_MODEL_NETRIGCTL);
    int result = 1;

    if (!first || !second || open_with_masks(first, valid, RIG_OK)
            || check_masks(first, high) || check_masks(second, empty))
    {
        goto done;
    }

    for (size_t i = 0; i < sizeof(invalid) / sizeof(invalid[0]); ++i)
    {
        char masks[sizeof(oversized) + 16];
        snprintf(masks, sizeof(masks), "1\n2\n3\n4\n5\n%s\n", invalid[i]);

        if (open_with_masks(first, masks, -RIG_EPROTO)
                || check_masks(first, empty))
        {
            goto done;
        }
    }

    result = open_with_masks(first, "1\n2\n3\n4\n5\n6\n", RIG_OK)
             || open_with_masks(second, valid, RIG_OK)
             || check_masks(first, low) || check_masks(second, high)
             || netrigctl_caps.has_get_func != 0;

done:

    if (first) { rig_cleanup(first); }

    if (second) { rig_cleanup(second); }

    return result;
}

static int test_locale_output(void)
{
    static const struct wire_case cases[] = {
        { "set frequency", WIRE_SET_FREQ, "F 7177000.000000\n", "RPRT 0\n",
          RIG_OK, 0.0, 0 },
        { "set split frequency", WIRE_SET_SPLIT_FREQ,
          "I 7177000.000000\n", "RPRT 0\n", RIG_OK, 0.0, 0 },
        { "set level", WIRE_SET_LEVEL, "L AF 0.500000\n", "RPRT 0\n",
          RIG_OK, 0.0, 0 },
        { "set parameter", WIRE_SET_PARM, "P BACKLIGHT 0.500000\n",
          "RPRT 0\n", RIG_OK, 0.0, 0 },
        { "mW to power", WIRE_MW2POWER,
          "\\mW2power 100000 1296000000 PKTUSB\n", "1\n", RIG_OK, 1.0, 1 },
        { "power to mW", WIRE_POWER2MW,
          "\\power2mW 0.500 7177000 USB\n", "1000\n", RIG_OK, 1000.0, 1 }
    };
    const rig_model_t models[] = { RIG_MODEL_NETRIGCTL, RIG_MODEL_QUISK };
    char *saved_locale;
    int comma_locale_status;
    int result = 0;

    comma_locale_status = activate_comma_locale(&saved_locale);

    if (comma_locale_status < 0)
    {
        return 1;
    }

    if (comma_locale_status == 0)
    {
        fprintf(stderr, "testnetrigctl: no comma-decimal locale available; "
                "skipping locale output cases\n");
        result = 77;
        goto done;
    }

    register_client_models();

    for (size_t model = 0; model < sizeof(models) / sizeof(models[0]); ++model)
    {
        for (size_t i = 0; i < sizeof(cases) / sizeof(cases[0]); i++)
        {
            if (models[model] == RIG_MODEL_QUISK
                    && cases[i].operation == WIRE_SET_SPLIT_FREQ)
            {
                continue;
            }

            if (run_wire_case(&cases[i], models[model], 1) != 0)
            {
                result = 1;
                goto done;
            }
        }
    }

done:
    restore_numeric_locale(saved_locale);

    return result;
}

static int test_locale_available(void)
{
    char *saved_locale;
    int status = activate_comma_locale(&saved_locale);

    restore_numeric_locale(saved_locale);
    return status < 0 ? 1 : status == 0 ? 77 : 0;
}

static int test_client_parsing(void)
{
    static const struct wire_case cases[] = {
        { "get fractional frequency", WIRE_GET_FREQ, "f\n", "7177000.125\n",
          RIG_OK, 7177000.125, 1 },
        { "get fractional level", WIRE_GET_LEVEL, "l AF\n", "0.750000\n",
          RIG_OK, 0.75, 1 },
        { "get fractional parameter", WIRE_GET_PARM, "p BACKLIGHT\n",
          "0.625000\n", RIG_OK, 0.625, 1 },
        { "get fractional power", WIRE_MW2POWER,
          "\\mW2power 100000 1296000000 PKTUSB\n", "0.250000\n",
          RIG_OK, 0.25, 1 },
        { "get integral milliwatts", WIRE_POWER2MW,
          "\\power2mW 0.500 7177000 USB\n", "25000\n",
          RIG_OK, 25000.0, 1 },
        { "reject frequency suffix", WIRE_GET_FREQ, "f\n", "7177000.1junk\n",
          -RIG_EPROTO, 0.0, 0 },
        { "reject localized level", WIRE_GET_LEVEL, "l AF\n", "0,75\n",
          -RIG_EPROTO, 0.0, 0 },
        { "reject nonfinite parameter", WIRE_GET_PARM, "p BACKLIGHT\n",
          "nan\n", -RIG_EPROTO, 0.0, 0 },
        { "reject milliwatt suffix", WIRE_POWER2MW,
          "\\power2mW 0.500 7177000 USB\n", "25000junk\n",
          -RIG_EPROTO, 0.0, 0 },
        { "reject positive RPRT status", WIRE_GET_INFO, "_\n", "RPRT 1\n",
          -RIG_EPROTO, 0.0, 0 }
    };
    const rig_model_t models[] = { RIG_MODEL_NETRIGCTL, RIG_MODEL_QUISK };

    register_client_models();

    for (size_t model = 0; model < sizeof(models) / sizeof(models[0]); ++model)
    {
        for (size_t i = 0; i < sizeof(cases) / sizeof(cases[0]); ++i)
        {
            if (run_wire_case(&cases[i], models[model], 0) != 0)
            {
                return 1;
            }
        }
    }

    return test_session_masks();
}
#else
static int test_locale_output(void)
{
    fprintf(stderr, "testnetrigctl: socketpair unavailable; "
            "skipping locale output cases\n");
    return 77;
}

static int test_locale_available(void)
{
    return 77;
}

static int test_client_parsing(void)
{
    return 0;
}
#endif

static int test_dump_parsers(void)
{
    freq_range_t range;
    gran_t gran;
    double values[3];
    int index;

    if (dummy_parse_rigctl_range(
                "1000000.125 2000000.5 0x3 -1 -1 0x1 0x2\n", &range)
            != RIG_OK
            || range.startf != 1000000.125 || range.endf != 2000000.5
            || dummy_parse_rigctl_range(
                "1000000.125 2000000.5 10 -1 -1 10 10", &range)
            != RIG_OK
            || range.modes != 0x10 || range.vfo != 0x10 || range.ant != 0x10
            || dummy_parse_rigctl_range(
                "1000000,125 2000000.5 0x3 -1 -1 0x1 0x2", &range)
            != -RIG_EPROTO
            || dummy_parse_rigctl_range(
                "1000000.125 2000000.5 0x3 -1 -1 0x1 0x2 junk", &range)
            != -RIG_EPROTO
            /* vfo_t and ant_t are unsigned 32-bit masks: the top bit is a
             * real value (RIG_ANT_CURR, used by e.g. the IC-9700 ranges). */
            || dummy_parse_rigctl_range(
                "144000000 146000000 0x3 -1 -1 0x10000000 0x80000000", &range)
            != RIG_OK
            || range.vfo != RIG_VFO_MEM || range.ant != RIG_ANT_CURR
            || dummy_parse_rigctl_range(
                "144000000 146000000 0x3 -1 -1 0xffffffff 0xffffffff", &range)
            != RIG_OK
            || range.vfo != 0xffffffffu || range.ant != 0xffffffffu
            || dummy_parse_rigctl_range(
                "144000000 146000000 0x3 -1 -1 0x1 0x100000000", &range)
            != -RIG_EPROTO
            || dummy_parse_rigctl_range(
                "144000000 146000000 0x3 -1 -1 0x100000000 0x1", &range)
            != -RIG_EPROTO
            || dummy_parse_rigctl_range(
                "144000000 146000000 0x3 -1 -1 -1 0x1", &range)
            != -RIG_EPROTO
            || dummy_parse_rigctl_range(
                "144000000 146000000 0x3 -1 -1 0x1 -0x1", &range)
            != -RIG_EPROTO)
    {
        fprintf(stderr, "range parser validation failed\n");
        return 1;
    }

    if (dummy_parse_rigctl_double_list("67.0 71.9 74.4", " ", values, 3)
            != 3
            || values[0] != 67.0 || values[1] != 71.9 || values[2] != 74.4
            || dummy_parse_rigctl_double_list("67,0 71.9", " ", values, 3)
            != -RIG_EPROTO)
    {
        fprintf(stderr, "decimal list parser validation failed\n");
        return 1;
    }

    if (dummy_parse_rigctl_gran("2=0.0,1.0,0.01", 1, &index, &gran)
            != RIG_OK
            || index != 2 || gran.min.f != 0.0f || gran.max.f != 1.0f
            || gran.step.f != 0.01f
            || dummy_parse_rigctl_gran("2=0,0,1,0,0,01", 1, &index, &gran)
            != -RIG_EPROTO
            || dummy_parse_rigctl_gran("2=0.0,1.0,0.01junk", 1, &index,
                                       &gran) != -RIG_EPROTO)
    {
        fprintf(stderr, "granularity parser validation failed\n");
        return 1;
    }

    return 0;
}

static int expect_parm_command(const char *name, setting_t parm, value_t val,
                               const char *expected)
{
    char command[64];
    int ret = netrigctl_format_parm_command(command, sizeof(command), parm, val);

    if (ret < 0)
    {
        fprintf(stderr, "%s: command formatting failed with %d\n", name, ret);
        return 1;
    }

    if ((size_t)ret != strlen(expected) || strcmp(command, expected) != 0)
    {
        fprintf(stderr, "%s: expected '%s', got '%s'\n", name, expected,
                command);
        return 1;
    }

    return 0;
}

static int expect_parm_command_error(const char *name, setting_t parm,
                                     value_t val, int expected_ret)
{
    char command[64] = "partial command";
    int ret = netrigctl_format_parm_command(command, sizeof(command), parm, val);

    if (ret != expected_ret)
    {
        fprintf(stderr, "%s: expected return %d, got %d\n", name,
                expected_ret, ret);
        return 1;
    }

    if (command[0] != '\0')
    {
        fprintf(stderr, "%s: formatter retained a partial command\n", name);
        return 1;
    }

    return 0;
}

static int test_parm_commands(void)
{
    char maximum_value[51];
    char oversized_value[52];
    char command[64];
    value_t val;
    int ret;

    val.cs = "0";

    if (expect_parm_command("KEYERTYPE command", RIG_PARM_KEYERTYPE, val,
                            "P KEYERTYPE 0\n") != 0)
    {
        return 1;
    }

    val.cs = "BAND160M";

    if (expect_parm_command("BANDSELECT command", RIG_PARM_BANDSELECT, val,
                            "P BANDSELECT BAND160M\n") != 0)
    {
        return 1;
    }

    val.i = 1;

    if (expect_parm_command("integer command", RIG_PARM_BEEP, val,
                            "P BEEP 1\n") != 0)
    {
        return 1;
    }

    val.cs = NULL;

    if (expect_parm_command_error("null string", RIG_PARM_KEYERTYPE, val,
                                  -RIG_EINVAL) != 0)
    {
        return 1;
    }

    val.cs = "";

    if (expect_parm_command_error("empty string", RIG_PARM_KEYERTYPE, val,
                                  -RIG_EINVAL) != 0)
    {
        return 1;
    }

    val.cs = "0\nP BEEP 1";

    if (expect_parm_command_error("embedded command", RIG_PARM_KEYERTYPE, val,
                                  -RIG_EINVAL) != 0)
    {
        return 1;
    }

    memset(maximum_value, 'A', sizeof(maximum_value) - 1);
    maximum_value[sizeof(maximum_value) - 1] = '\0';
    val.cs = maximum_value;
    ret = netrigctl_format_parm_command(command, sizeof(command),
                                        RIG_PARM_KEYERTYPE, val);

    if (ret != (int)sizeof(command) - 1 || command[ret - 1] != '\n')
    {
        fprintf(stderr, "maximum string: expected a complete 63-byte command\n");
        return 1;
    }

    memset(oversized_value, 'A', sizeof(oversized_value) - 1);
    oversized_value[sizeof(oversized_value) - 1] = '\0';
    val.cs = oversized_value;

    return expect_parm_command_error("oversized string", RIG_PARM_KEYERTYPE,
                                     val, -RIG_ETRUNC);
}

static int expect_string_response(const char *name, setting_t parm,
                                  const char *response, const char *expected)
{
    char string_value[64];
    value_t val;
    int ret = netrigctl_decode_parm_response(parm, &val, response,
              strlen(response), string_value, sizeof(string_value));

    if (ret != RIG_OK)
    {
        fprintf(stderr, "%s: response decoding failed with %d\n", name, ret);
        return 1;
    }

    if (val.cs != string_value || strcmp(val.cs, expected) != 0)
    {
        fprintf(stderr, "%s: expected '%s', got '%s'\n", name, expected,
                val.cs);
        return 1;
    }

    return 0;
}

static int test_parm_responses(void)
{
    const char embedded_nul[] = { 'B', 'U', 'G', '\0', 'X', '\n' };
    const char embedded_newline[] = "BUG\nX\n";
    char string_value[64];
    char small_value[4];
    value_t val;
    int ret;

    if (expect_string_response("KEYERTYPE STRAIGHT", RIG_PARM_KEYERTYPE,
                               "STRAIGHT\n", "0") != 0
            || expect_string_response("KEYERTYPE BUG", RIG_PARM_KEYERTYPE,
                                      "BUG\r\n", "1") != 0
            || expect_string_response("KEYERTYPE PADDLE", RIG_PARM_KEYERTYPE,
                                      "PADDLE\n", "2") != 0
            || expect_string_response("KEYERTYPE UNKNOWN", RIG_PARM_KEYERTYPE,
                                      "UNKNOWN\n", "4") != 0
            || expect_string_response("numeric KEYERTYPE", RIG_PARM_KEYERTYPE,
                                      "0\n", "0") != 0
            || expect_string_response("BANDSELECT response", RIG_PARM_BANDSELECT,
                                      "BAND160M\n", "BAND160M") != 0)
    {
        return 1;
    }

    ret = netrigctl_decode_parm_response(RIG_PARM_BEEP, &val, "7\n", 2,
                                          NULL, 0);

    if (ret != RIG_OK || val.i != 7)
    {
        fprintf(stderr, "integer response: expected 7, got %d (ret=%d)\n",
                val.i, ret);
        return 1;
    }

    ret = netrigctl_decode_parm_response(RIG_PARM_BANDSELECT, &val,
                                          "BAND160M", 8, string_value,
                                          sizeof(string_value));

    if (ret != -RIG_EPROTO)
    {
        fprintf(stderr, "unterminated response: expected return %d, got %d\n",
                -RIG_EPROTO, ret);
        return 1;
    }

    ret = netrigctl_decode_parm_response(RIG_PARM_KEYERTYPE, &val,
                                          embedded_nul, sizeof(embedded_nul),
                                          string_value, sizeof(string_value));

    if (ret != -RIG_EPROTO)
    {
        fprintf(stderr, "embedded NUL: expected return %d, got %d\n",
                -RIG_EPROTO, ret);
        return 1;
    }

    ret = netrigctl_decode_parm_response(RIG_PARM_KEYERTYPE, &val,
                                          embedded_newline,
                                          sizeof(embedded_newline) - 1,
                                          string_value, sizeof(string_value));

    if (ret != -RIG_EPROTO)
    {
        fprintf(stderr, "embedded newline: expected return %d, got %d\n",
                -RIG_EPROTO, ret);
        return 1;
    }

    ret = netrigctl_decode_parm_response(RIG_PARM_BANDSELECT, &val,
                                          "BAND160M\n", 9, small_value,
                                          sizeof(small_value));

    if (ret != -RIG_ETRUNC)
    {
        fprintf(stderr, "small string buffer: expected return %d, got %d\n",
                -RIG_ETRUNC, ret);
        return 1;
    }

    return 0;
}

static int test_agc_parser(void)
{
    char short_value[] = "2=FAST 3=SLOW";
    char maximum_value[] =
        "0=OFF 1=SUPERFAST 2=FAST 3=SLOW 4=USER 5=MEDIUM 6=AUTO 7=LONG";
    char ninth_value[] =
        "0=OFF 1=SUPERFAST 2=FAST 3=SLOW 4=USER 5=MEDIUM 6=AUTO 7=LONG 8=ON";
    char malformed_value[] = "0=OFF invalid 2=FAST";
    const enum agc_level_e none[HAMLIB_MAX_AGC_LEVELS] = {
        RIG_AGC_NONE, RIG_AGC_NONE, RIG_AGC_NONE, RIG_AGC_NONE,
        RIG_AGC_NONE, RIG_AGC_NONE, RIG_AGC_NONE, RIG_AGC_NONE
    };
    const enum agc_level_e user[HAMLIB_MAX_AGC_LEVELS] = {
        RIG_AGC_USER, RIG_AGC_USER, RIG_AGC_USER, RIG_AGC_USER,
        RIG_AGC_USER, RIG_AGC_USER, RIG_AGC_USER, RIG_AGC_USER
    };
    const enum agc_level_e short_levels[HAMLIB_MAX_AGC_LEVELS] = {
        RIG_AGC_FAST, RIG_AGC_SLOW, RIG_AGC_NONE, RIG_AGC_NONE,
        RIG_AGC_NONE, RIG_AGC_NONE, RIG_AGC_NONE, RIG_AGC_NONE
    };
    const enum agc_level_e maximum_levels[HAMLIB_MAX_AGC_LEVELS] = {
        RIG_AGC_OFF, RIG_AGC_SUPERFAST, RIG_AGC_FAST, RIG_AGC_SLOW,
        RIG_AGC_USER, RIG_AGC_MEDIUM, RIG_AGC_AUTO, RIG_AGC_LONG
    };
    struct parse_case cases[] = {
        { "short list", short_value, RIG_OK, 2, short_levels },
        { "maximum list", maximum_value, RIG_OK, HAMLIB_MAX_AGC_LEVELS,
          maximum_levels },
        { "ninth entry truncated", ninth_value, RIG_OK, HAMLIB_MAX_AGC_LEVELS,
          maximum_levels },
        { "malformed token", malformed_value, -RIG_EPROTO, 42, user }
    };
    enum agc_level_e levels[HAMLIB_MAX_AGC_LEVELS];
    int count = 42;

    fill_levels(levels, RIG_AGC_USER);
    dummy_reset_agc_levels(levels, &count);

    if (expect_state("reset", levels, none, count, 0) != 0)
    {
        return 1;
    }

    for (size_t i = 0; i < sizeof(cases) / sizeof(cases[0]); i++)
    {
        fill_levels(levels, RIG_AGC_USER);
        count = 42;
        int ret = dummy_parse_agc_levels(cases[i].value, levels, &count);

        if (ret != cases[i].expected_ret)
        {
            fprintf(stderr, "%s: expected return %d, got %d\n", cases[i].name,
                    cases[i].expected_ret, ret);
            return 1;
        }

        if (expect_state(cases[i].name, levels, cases[i].expected_levels,
                         count, cases[i].expected_count) != 0)
        {
            return 1;
        }
    }

    return 0;
}

int main(int argc, char *argv[])
{
    if (argc == 2 && strcmp(argv[1], "--locale") == 0)
    {
        return test_locale_available();
    }

    if (argc != 1)
    {
        fprintf(stderr, "usage: %s [--locale]\n", argv[0]);
        return 1;
    }

    if (test_parm_commands() != 0 || test_parm_responses() != 0
            || test_agc_parser() != 0 || test_dump_parsers() != 0
            || test_client_parsing() != 0)
    {
        return 1;
    }

    int locale_status = test_locale_output();

    return locale_status == 77 ? 0 : locale_status;
}
