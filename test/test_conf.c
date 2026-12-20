/*
 * Hamlib frontend configuration tests
 * Copyright (c) 2026 by Hamlib Team
 * SPDX-License-Identifier: LGPL-2.1-or-later
 */

#include "acutest.h"
#include "test_debug.h"
#include <stdlib.h>
#include <string.h>

static void check_ptt_config(RIG *rig, const char *expected)
{
    char actual[32];
    hamlib_token_t token = rig_token_lookup(rig, "ptt_type");

    TEST_ASSERT(token != RIG_CONF_END);
    TEST_ASSERT(rig_get_conf2(rig, token, actual, sizeof(actual)) == RIG_OK);
    TEST_CHECK_(strcmp(actual, expected) == 0,
                "PTT configuration: expected %s, got %s", expected, actual);
}

static void test_ptt_overrides_are_instance_local(void)
{
    const char *values[] =
    {
        "None", "DTR", "RTS", "Parallel", "CM108",
        "GPIO", "GPION", "RIGMICDATA", "RIG"
    };
    RIG *configured = rig_init(RIG_MODEL_DUMMY);
    RIG *existing = rig_init(RIG_MODEL_DUMMY);

    TEST_ASSERT(configured != NULL && existing != NULL);
    hamlib_token_t token = rig_token_lookup(configured, "ptt_type");
    TEST_ASSERT(token != RIG_CONF_END);
    TEST_ASSERT(configured->caps->ptt_type == RIG_PTT_RIG);

    for (size_t i = 0; i < sizeof(values) / sizeof(values[0]); ++i)
    {
        TEST_CASE(values[i]);
        TEST_ASSERT(rig_set_conf(configured, token, values[i]) == RIG_OK);
        check_ptt_config(configured, values[i]);
        check_ptt_config(existing, "RIG");
        TEST_CHECK(configured->caps->ptt_type == RIG_PTT_RIG);
        TEST_CHECK(rig_get_caps_int(RIG_MODEL_DUMMY, RIG_CAPS_PTT_TYPE)
                   == RIG_PTT_RIG);

        RIG *subsequent = rig_init(RIG_MODEL_DUMMY);
        TEST_ASSERT(subsequent != NULL);
        check_ptt_config(subsequent, "RIG");
        TEST_CHECK(rig_cleanup(subsequent) == RIG_OK);
    }

    TEST_CHECK(rig_set_conf(configured, token, "invalid") == -RIG_EINVAL);
    check_ptt_config(configured, "RIG");
    TEST_CHECK(rig_cleanup(configured) == RIG_OK);
    TEST_CHECK(rig_cleanup(existing) == RIG_OK);
}

static void test_ptt_none_then_cat(void)
{
    RIG *configured = rig_init(RIG_MODEL_DUMMY);
    RIG *existing = rig_init(RIG_MODEL_DUMMY);
    ptt_t ptt;

    TEST_ASSERT(configured != NULL && existing != NULL);
    hamlib_token_t token = rig_token_lookup(configured, "ptt_type");
    TEST_ASSERT(token != RIG_CONF_END);
    TEST_ASSERT(rig_set_conf(configured, token, "None") == RIG_OK);
    TEST_ASSERT(rig_set_cache_timeout_ms(configured, HAMLIB_CACHE_ALL, 0)
                == RIG_OK);
    TEST_ASSERT(rig_open(configured) == RIG_OK);
    TEST_CHECK(rig_get_ptt(configured, RIG_VFO_CURR, &ptt) == -RIG_ENAVAIL);

    RIG *subsequent = rig_init(RIG_MODEL_DUMMY);
    TEST_ASSERT(subsequent != NULL);
    RIG *cat_rigs[] = { existing, subsequent };

    for (size_t i = 0; i < sizeof(cat_rigs) / sizeof(cat_rigs[0]); ++i)
    {
        TEST_ASSERT(rig_set_cache_timeout_ms(cat_rigs[i], HAMLIB_CACHE_ALL, 0)
                    == RIG_OK);
        TEST_ASSERT(rig_open(cat_rigs[i]) == RIG_OK);
        TEST_CHECK(rig_get_ptt(cat_rigs[i], RIG_VFO_CURR, &ptt) == RIG_OK);
        TEST_CHECK(rig_close(cat_rigs[i]) == RIG_OK);
        TEST_CHECK(rig_cleanup(cat_rigs[i]) == RIG_OK);
    }

    TEST_CHECK(rig_close(configured) == RIG_OK);
    TEST_ASSERT(rig_set_conf(configured, token, "RIG") == RIG_OK);
    TEST_ASSERT(rig_open(configured) == RIG_OK);
    TEST_CHECK(rig_get_ptt(configured, RIG_VFO_CURR, &ptt) == RIG_OK);
    TEST_CHECK(rig_close(configured) == RIG_OK);
    TEST_CHECK(rig_cleanup(configured) == RIG_OK);
}

static void test_ptt_bitnum_outside_cm108_gpio_is_refused(void)
{
    const char *refused[] = { "-1", "8", "31", "32", "1000" };
    char actual[16];
    RIG *rig = rig_init(RIG_MODEL_DUMMY);

    TEST_ASSERT(rig != NULL);
    hamlib_token_t token = rig_token_lookup(rig, "ptt_bitnum");
    TEST_ASSERT(token != RIG_CONF_END);
    TEST_ASSERT(rig_set_conf(rig, token, "7") == RIG_OK);

    for (size_t i = 0; i < sizeof(refused) / sizeof(refused[0]); ++i)
    {
        TEST_CASE(refused[i]);
        /* The value becomes a shift count for the GPIO mask. */
        TEST_CHECK(rig_set_conf(rig, token, refused[i]) == -RIG_EINVAL);
    }

    TEST_ASSERT(rig_get_conf2(rig, token, actual, sizeof(actual)) == RIG_OK);
    TEST_CHECK_(strcmp(actual, "7") == 0, "ptt_bitnum kept 7, got %s", actual);
    TEST_CHECK(rig_cleanup(rig) == RIG_OK);
}

/* mingw has no setenv()/unsetenv(); an empty value removes the variable. */
static int set_environment(const char *name, const char *value)
{
#ifdef _WIN32
    return _putenv_s(name, value ? value : "");
#else
    return value ? setenv(name, value, 1) : unsetenv(name);
#endif
}

static void test_open_with_overlong_settings_path(void)
{
    static char long_path[9000];
    const char *saved = getenv("XDG_CONFIG_HOME");
    char *saved_copy = saved ? strdup(saved) : NULL;
    RIG *rig = rig_init(RIG_MODEL_DUMMY);

    TEST_ASSERT(rig != NULL);
    /* Longer than the 8 KiB buffer rig_open() builds the settings path in. */
    memset(long_path, 'x', sizeof(long_path) - 1);
    long_path[0] = '/';
    TEST_ASSERT(set_environment("XDG_CONFIG_HOME", long_path) == 0);
    TEST_CHECK(rig_open(rig) == RIG_OK);
    TEST_CHECK(rig_close(rig) == RIG_OK);
    TEST_CHECK(rig_cleanup(rig) == RIG_OK);

    set_environment("XDG_CONFIG_HOME", saved_copy);
    free(saved_copy);
}

struct config_log_capture
{
    char text[4096];
    int truncated;
};

static int capture_config_log(enum rig_debug_level_e level, rig_ptr_t arg,
                              const char *format, va_list args)
{
    struct config_log_capture *capture = arg;
    size_t used = strlen(capture->text);
    int length;

    (void)level;
    length = vsnprintf(capture->text + used, sizeof(capture->text) - used,
                       format, args);

    if (length < 0 || (size_t)length >= sizeof(capture->text) - used)
    {
        capture->truncated = 1;
    }

    return length;
}

static void test_network_credentials_redacted(void)
{
    RIG *rig = rig_init(RIG_MODEL_IC9700NET);
    const struct
    {
        const char *name;
        const char *value;
        int result;
        int sensitive;
    } cases[] =
    {
        { "net_username", "test-operator", RIG_OK, 1 },
        { "net_username", "long-test-operator", -RIG_EINVAL, 1 },
        { "net_password", "test-passcode", RIG_OK, 1 },
        { "net_password", "long-test-passcode", -RIG_EINVAL, 1 },
        { "net_radio_name", "test-radio", RIG_OK, 0 },
        { "net_control_port", "70000", -RIG_EINVAL, 0 }
    };
    enum rig_debug_level_e previous_level;

    TEST_ASSERT(rig != NULL);
    rig_get_debug(&previous_level);
    rig_set_debug(RIG_DEBUG_TRACE);

    for (size_t i = 0; i < sizeof(cases) / sizeof(cases[0]); ++i)
    {
        struct config_log_capture capture = { { 0 }, 0 };
        hamlib_token_t token = rig_token_lookup(rig, cases[i].name);
        TEST_CASE(cases[i].name);
        TEST_ASSERT(token != RIG_CONF_END);
        rig_set_debug_callback(capture_config_log, &capture);
        int result = rig_set_conf(rig, token, cases[i].value);
        rig_set_debug_callback(NULL, NULL);
        TEST_CHECK(result == cases[i].result);
        TEST_CHECK(!capture.truncated);
        TEST_CHECK(strstr(capture.text, cases[i].name) != NULL);
        TEST_CHECK((strstr(capture.text,
                           cases[i].value) == NULL) == cases[i].sensitive);

        if (cases[i].sensitive)
        {
            TEST_CHECK(strstr(capture.text, "<redacted>") != NULL);
        }

        if (result == RIG_OK)
        {
            char value[64];

            if (TEST_CHECK(rig_get_conf2(rig, token, value, sizeof(value)) == RIG_OK))
            {
                TEST_CHECK(strcmp(value, cases[i].value) == 0);
            }
        }
    }

    rig_set_debug(previous_level);
    TEST_CHECK(rig_cleanup(rig) == RIG_OK);
}

TEST_LIST =
{
    { "network_credentials_redacted", test_network_credentials_redacted },
    { "ptt_overrides_are_instance_local", test_ptt_overrides_are_instance_local },
    { "ptt_none_then_cat", test_ptt_none_then_cat },
    { "ptt_bitnum_outside_cm108_gpio_is_refused",
      test_ptt_bitnum_outside_cm108_gpio_is_refused },
    { "open_with_overlong_settings_path", test_open_with_overlong_settings_path },
    { NULL, NULL }
};
