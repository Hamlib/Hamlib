
/*
 * Frequency conversion and tuning tests.
 */

#include "hamlib/config.h"

#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include "hamlib/rig.h"
#include "hamlib/rig_state.h"
#include "misc.h"

static int check_frequency_setter(void)
{
    static const struct
    {
        vfo_t vfo;
        freq_t freq;
        int expected_status;
        int expected_doppler;
    } cases[] =
    {
        {RIG_VFO_A, NAN, -RIG_EINVAL, 0},
        {RIG_VFO_B, INFINITY, -RIG_EINVAL, 0},
        {RIG_VFO_A, 10368100000.0, RIG_OK, 0},
        {RIG_VFO_B, 10368100055.5, RIG_OK, 0},
        {RIG_VFO_A, 10368100001.0, RIG_OK, 1}
    };
    RIG *rig = rig_init(RIG_MODEL_DUMMY);
    freq_t observed = 0;
    int failed = 0;

    if (rig == NULL) { return 1; }

    if (rig_open(rig) != RIG_OK)
    {
        rig_cleanup(rig);
        return 1;
    }

    for (size_t i = 0; i < sizeof(cases) / sizeof(cases[0]); i++)
    {
        int status = rig_set_freq(rig, cases[i].vfo, cases[i].freq);

        if (status != cases[i].expected_status
                || HAMLIB_STATE(rig)->doppler != cases[i].expected_doppler)
        {
            fprintf(stderr, "%s at %.1f Hz returned %d, Doppler %d\n",
                    rig_strvfo(cases[i].vfo), cases[i].freq, status,
                    HAMLIB_STATE(rig)->doppler);
            failed = 1;
            break;
        }
    }

    /* A cached WSJT-X precision probe must still read the radio. */
    rig_set_cache_timeout_ms(rig, HAMLIB_CACHE_ALL, HAMLIB_CACHE_ALWAYS);

    if (!failed
            && (rig_set_freq(rig, RIG_VFO_A, 10368100055.0) != RIG_OK
                || rig->caps->set_freq(rig, RIG_VFO_A, 10368100050.0) != RIG_OK
                || rig_get_freq(rig, RIG_VFO_A, &observed) != RIG_OK
                || observed != 10368100050.0))
    {
        fprintf(stderr, "microwave precision probe read %.1f Hz\n", observed);
        failed = 1;
    }

    rig_close(rig);
    rig_cleanup(rig);
    return failed;
}

int main(int argc, char *argv[])
{
    freq_t f = 0;

#if 0

    if (argc != 2)
    {
        fprintf(stderr, "Usage: %s <freq>\n", argv[0]);
        exit(1);
    }

    f = atoi(argv[1]);
#endif

    printf("%s\n", hamlib_version);
    printf("caps size: %lu\n", (long unsigned) sizeof(struct rig_caps));
    printf("state size: %lu\n", (long unsigned) sizeof(struct rig_state));
    printf("RIG size: %lu\n", (long unsigned) sizeof(RIG));
    printf("freq_t size: %lu\n", (long unsigned) sizeof(freq_t));
    printf("shortfreq_t size: %lu\n", (long unsigned) sizeof(shortfreq_t));

    /* freq on 31bits test */
    f = GHz(2);
    // cppcheck-suppress *
    printf("GHz(2) = %"PRIll"\n", (int64_t)f);

    /* freq on 32bits test */
    f = GHz(4);
    printf("GHz(4) = %"PRIll"\n", (int64_t)f);

    /* freq on >32bits test */
    f = GHz(5);
    printf("GHz(5) = %"PRIll"\n", (int64_t)f);

    /* floating point to freq conversion test */
    f = GHz(1.3);
    printf("GHz(1.3) = %"PRIll"\n", (int64_t)f);

    /* floating point to freq conversion precision test */
    f = GHz(1.234567890);
    printf("GHz(1.234567890) = %"PRIll"\n", (int64_t)f);

    /* floating point to freq conversion precision test, with freq >32bits */
    f = GHz(123.456789012);
    printf("GHz(123.456789012) = %"PRIll"\n", (int64_t)f);

    return check_frequency_setter();
}
