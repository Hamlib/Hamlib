/*
 * Hamlib BANDSELECT lookup tests, run without a radio.
 *
 * rig_get_band_rig() turns a band name, or a frequency, into the position of
 * that band in the rig's BANDSELECT list; that position is the value the rig
 * expects.  Every entry of the list is found, the last one included, and a
 * band the rig does not have is an error rather than the first position.
 *
 * SPDX-License-Identifier: LGPL-2.1-or-later
 */

#ifdef HAVE_CONFIG_H
#  include "hamlib/config.h"
#endif

#include "acutest.h"
#include "test_debug.h"

#include "hamlib/rig.h"
#include "misc.h"

static void test_band_masks(void)
{
    TEST_CHECK(RIG_BANDSELECT_VHF == (RIG_BANDSELECT_AIR | RIG_BANDSELECT_2M
                                      | RIG_BANDSELECT_1_25M));
    TEST_CHECK(RIG_BANDSELECT_ALL == UINT64_C(0x0ffffffe));
}

/* The dummy rig's list is "BANDUNUSED,BAND70CM,BAND33CM,BAND23CM". */
static void test_every_band_name_is_found(void)
{
    static const struct
    {
        const char *name;
        int position;
    } bands[] =
    {
        { "BANDUNUSED", 0 },
        { "BAND70CM", 1 },
        { "BAND33CM", 2 },
        { "BAND23CM", 3 },
    };
    RIG *rig = rig_init(RIG_MODEL_DUMMY);

    TEST_ASSERT(rig != NULL);

    for (size_t i = 0; i < sizeof(bands) / sizeof(bands[0]); ++i)
    {
        int position = rig_get_band_rig(rig, 0.0, bands[i].name);

        TEST_CASE(bands[i].name);
        TEST_CHECK_(position == bands[i].position, "expected %d, got %d",
                    bands[i].position, position);
    }

    rig_cleanup(rig);
}

static void test_frequency_maps_to_its_band(void)
{
    RIG *rig = rig_init(RIG_MODEL_DUMMY);

    TEST_ASSERT(rig != NULL);
    TEST_CHECK(rig_get_band_rig(rig, 435e6, NULL) == 1);
    /* Medium wave is 530-1700 kHz; 33 cm and 23 cm are not medium wave. */
    TEST_CHECK(rig_get_band_rig(rig, 915e6, NULL) == 2);
    TEST_CHECK(rig_get_band_rig(rig, 1296e6, NULL) == 3);
    rig_cleanup(rig);
}

static void test_band_the_rig_does_not_have_is_refused(void)
{
    RIG *rig = rig_init(RIG_MODEL_DUMMY);

    TEST_ASSERT(rig != NULL);
    TEST_CHECK(rig_get_band_rig(rig, 0.0, "BAND2M") == -RIG_EINVAL);
    TEST_CHECK(rig_get_band_rig(rig, 0.0, "BANDNOSUCH") == -RIG_EINVAL);
    /* 136 kHz is in the 2200 m range, which the dummy rig does not list */
    TEST_CHECK(rig_get_band_rig(rig, 136e3, NULL) == -RIG_EINVAL);
    /* frequencies outside every range, including BANDGEN's 0..1e12 */
    TEST_CHECK(rig_get_band_rig(rig, -1.0, NULL) == -RIG_EINVAL);
    TEST_CHECK(rig_get_band_rig(rig, 2e12, NULL) == -RIG_EINVAL);
    rig_cleanup(rig);
}

/* The FT-991 selects 144 MHz with BS15 and 430 MHz with BS16, so those are
 * the positions of its 2 m and 70 cm bands; it has no 33 cm band. */
static void test_ft991_vhf_and_uhf_positions(void)
{
    RIG *rig = rig_init(RIG_MODEL_FT991);

    TEST_ASSERT(rig != NULL);
    TEST_CHECK(rig_get_band_rig(rig, 0.0, "BAND2M") == 15);
    TEST_CHECK(rig_get_band_rig(rig, 0.0, "BAND70CM") == 16);
    TEST_CHECK(rig_get_band_rig(rig, 145e6, NULL) == 15);
    TEST_CHECK(rig_get_band_rig(rig, 435e6, NULL) == 16);
    TEST_CHECK(rig_get_band_rig(rig, 0.0, "BAND33CM") == -RIG_EINVAL);
    rig_cleanup(rig);
}

static void test_rig_without_a_band_list(void)
{
    RIG *rig = rig_init(RIG_MODEL_FT817);

    TEST_ASSERT(rig != NULL);
    TEST_ASSERT(rig->caps->parm_gran[rig_setting2idx(RIG_PARM_BANDSELECT)].step.s
                == NULL);
    TEST_CHECK(rig_get_band_rig(rig, 0.0, "BAND20M") == RIG_BAND_GEN);
    rig_cleanup(rig);
}

TEST_LIST =
{
    { "band_masks", test_band_masks },
    { "every_band_name_is_found", test_every_band_name_is_found },
    { "frequency_maps_to_its_band", test_frequency_maps_to_its_band },
    { "band_the_rig_does_not_have_is_refused",
      test_band_the_rig_does_not_have_is_refused },
    { "ft991_vhf_and_uhf_positions", test_ft991_vhf_and_uhf_positions },
    { "rig_without_a_band_list", test_rig_without_a_band_list },
    { NULL, NULL }
};
