/*
 *  Hamlib streaming format-conversion tests
 *  Copyright (c) 2026 by Mikael Nousiainen OH3BHX
 *
 *   This library is free software; you can redistribute it and/or
 *   modify it under the terms of the GNU Lesser General Public
 *   License as published by the Free Software Foundation; either
 *   version 2.1 of the License, or (at your option) any later version.
 *
 *   This library is distributed in the hope that it will be useful,
 *   but WITHOUT ANY WARRANTY; without even the implied warranty of
 *   MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the GNU
 *   Lesser General Public License for more details.
 *
 *   You should have received a copy of the GNU Lesser General Public
 *   License along with this library; if not, write to the Free Software
 *   Foundation, Inc., 51 Franklin Street, Fifth Floor, Boston, MA  02110-1301  USA
 *
 */
/* SPDX-License-Identifier: LGPL-2.1-or-later */

/* Format conversion unit tests for the Hamlib streaming subsystem. */
/* Tests sample size, direct integer, float, fallback, and channel converters. */

#ifdef HAVE_CONFIG_H
#include "hamlib/config.h"
#endif

#include "acutest.h"
#include "test_debug.h"
#include "stream_convert.h"
#include <stdint.h>
#include <string.h>
#include <math.h>


/* --- Sample size --- */

void test_sample_size(void)
{
    TEST_CHECK(rig_stream_format_sample_size(RIG_STREAM_FORMAT_PCM_S8) == 1);
    TEST_CHECK(rig_stream_format_sample_size(RIG_STREAM_FORMAT_PCM_U8) == 1);
    TEST_CHECK(rig_stream_format_sample_size(RIG_STREAM_FORMAT_PCM_S16) == 2);
    TEST_CHECK(rig_stream_format_sample_size(RIG_STREAM_FORMAT_PCM_F32) == 4);
    TEST_CHECK(rig_stream_format_sample_size(RIG_STREAM_FORMAT_IQ_CU8) == 2);
    TEST_CHECK(rig_stream_format_sample_size(RIG_STREAM_FORMAT_IQ_CS8) == 2);
    TEST_CHECK(rig_stream_format_sample_size(RIG_STREAM_FORMAT_IQ_CS16) == 4);
    TEST_CHECK(rig_stream_format_sample_size(RIG_STREAM_FORMAT_IQ_CF32) == 8);
    TEST_CHECK(rig_stream_format_sample_size(RIG_STREAM_FORMAT_OPUS) == 0);
    /* Unknown format */
    TEST_CHECK(rig_stream_format_sample_size(0) == 0);
}


/* --- Same format memcpy --- */

void test_same_format_memcpy(void)
{
    int16_t src[4] = { 100, -200, 32767, -32768 };
    int16_t dst[4] = { 0 };
    int ret = rig_stream_convert(src, RIG_STREAM_FORMAT_PCM_S16,
                                 dst, RIG_STREAM_FORMAT_PCM_S16,
                                 4, 1);
    TEST_CHECK(ret == 0);
    TEST_CHECK(memcmp(src, dst, sizeof(src)) == 0);
}


/* --- Direct integer converters --- */

void test_s8_to_s16(void)
{
    int8_t src[3] = { 0, 127, -128 };
    int16_t dst[3] = { 0 };
    int ret = rig_stream_convert(src, RIG_STREAM_FORMAT_PCM_S8,
                                 dst, RIG_STREAM_FORMAT_PCM_S16,
                                 3, 1);
    TEST_CHECK(ret == 0);
    TEST_CHECK(dst[0] == 0);
    TEST_CHECK(dst[1] == (127 << 8));      /* 32512 */
    TEST_CHECK(dst[2] == -(128 << 8));     /* -32768 */
    TEST_MSG("dst: %d %d %d", dst[0], dst[1], dst[2]);
}

void test_u8_to_s16(void)
{
    uint8_t src[3] = { 0, 128, 255 };
    int16_t dst[3] = { 0 };
    int ret = rig_stream_convert(src, RIG_STREAM_FORMAT_PCM_U8,
                                 dst, RIG_STREAM_FORMAT_PCM_S16,
                                 3, 1);
    TEST_CHECK(ret == 0);
    TEST_CHECK(dst[0] == -32768);          /* (0 - 128) << 8 */
    TEST_CHECK(dst[1] == 0);              /* (128 - 128) << 8 */
    TEST_CHECK(dst[2] == 32512);          /* (255 - 128) << 8 = 127 << 8 */
    TEST_MSG("dst: %d %d %d", dst[0], dst[1], dst[2]);
}

void test_s16_to_s8(void)
{
    int16_t src[3] = { 0, 32767, -32768 };
    int8_t dst[3] = { 0 };
    int ret = rig_stream_convert(src, RIG_STREAM_FORMAT_PCM_S16,
                                 dst, RIG_STREAM_FORMAT_PCM_S8,
                                 3, 1);
    TEST_CHECK(ret == 0);
    TEST_CHECK(dst[0] == 0);
    TEST_CHECK(dst[1] == 127);            /* 32767 >> 8 */
    TEST_CHECK(dst[2] == -128);           /* -32768 >> 8 */
    TEST_MSG("dst: %d %d %d", dst[0], dst[1], dst[2]);
}

void test_s16_to_u8(void)
{
    int16_t src[3] = { -32768, 0, 32767 };
    uint8_t dst[3] = { 0 };
    int ret = rig_stream_convert(src, RIG_STREAM_FORMAT_PCM_S16,
                                 dst, RIG_STREAM_FORMAT_PCM_U8,
                                 3, 1);
    TEST_CHECK(ret == 0);
    TEST_CHECK(dst[0] == 0);             /* (-128 + 128) */
    TEST_CHECK(dst[1] == 128);           /* (0 + 128) */
    TEST_CHECK(dst[2] == 255);           /* (127 + 128) */
    TEST_MSG("dst: %u %u %u", dst[0], dst[1], dst[2]);
}

void test_cu8_to_cs8(void)
{
    /* CU8: pairs of uint8 (I, Q). Subtract 128 to get signed. */
    uint8_t src[6] = { 128, 128,    /* 0, 0 */
                       0, 0,        /* -128, -128 */
                       255, 255
                     };  /* 127, 127 */
    int8_t dst[6] = { 0 };
    int ret = rig_stream_convert(src, RIG_STREAM_FORMAT_IQ_CU8,
                                 dst, RIG_STREAM_FORMAT_IQ_CS8,
                                 3, 1);
    TEST_CHECK(ret == 0);
    TEST_CHECK(dst[0] == 0 && dst[1] == 0);
    TEST_CHECK(dst[2] == -128 && dst[3] == -128);
    TEST_CHECK(dst[4] == 127 && dst[5] == 127);
}

void test_cs8_to_cu8(void)
{
    int8_t src[4] = { 0, 0, 127, -128 };
    uint8_t dst[4] = { 0 };
    int ret = rig_stream_convert(src, RIG_STREAM_FORMAT_IQ_CS8,
                                 dst, RIG_STREAM_FORMAT_IQ_CU8,
                                 2, 1);
    TEST_CHECK(ret == 0);
    TEST_CHECK(dst[0] == 128 && dst[1] == 128);
    TEST_CHECK(dst[2] == 255 && dst[3] == 0);
}

void test_cu8_to_cs16(void)
{
    uint8_t src[4] = { 128, 0,     /* I=0, Q=-128 after offset */
                       255, 1
                     };   /* I=127, Q=-127 after offset */
    int16_t dst[4] = { 0 };
    int ret = rig_stream_convert(src, RIG_STREAM_FORMAT_IQ_CU8,
                                 dst, RIG_STREAM_FORMAT_IQ_CS16,
                                 2, 1);
    TEST_CHECK(ret == 0);
    TEST_CHECK(dst[0] == 0);              /* (128-128) << 8 */
    TEST_CHECK(dst[1] == -(128 << 8));    /* (0-128) << 8 = -32768 */
    TEST_CHECK(dst[2] == (127 << 8));     /* (255-128) << 8 = 32512 */
    TEST_CHECK(dst[3] == -(127 << 8));    /* (1-128) << 8 = -32512 */
    TEST_MSG("dst: %d %d %d %d", dst[0], dst[1], dst[2], dst[3]);
}

void test_cs8_to_cs16(void)
{
    int8_t src[4] = { 0, 127, -128, -1 };
    int16_t dst[4] = { 0 };
    int ret = rig_stream_convert(src, RIG_STREAM_FORMAT_IQ_CS8,
                                 dst, RIG_STREAM_FORMAT_IQ_CS16,
                                 2, 1);
    TEST_CHECK(ret == 0);
    TEST_CHECK(dst[0] == 0);
    TEST_CHECK(dst[1] == (127 << 8));     /* 32512 */
    TEST_CHECK(dst[2] == -(128 << 8));    /* -32768 */
    TEST_CHECK(dst[3] == -(1 << 8));      /* -256 */
}

void test_cs16_to_cs8(void)
{
    int16_t src[4] = { 0, 32767, -32768, -256 };
    int8_t dst[4] = { 0 };
    int ret = rig_stream_convert(src, RIG_STREAM_FORMAT_IQ_CS16,
                                 dst, RIG_STREAM_FORMAT_IQ_CS8,
                                 2, 1);
    TEST_CHECK(ret == 0);
    TEST_CHECK(dst[0] == 0);
    TEST_CHECK(dst[1] == 127);            /* 32767 >> 8 */
    TEST_CHECK(dst[2] == -128);           /* -32768 >> 8 */
    TEST_CHECK(dst[3] == -1);             /* -256 >> 8 */
}

void test_cs16_to_cu8(void)
{
    int16_t src[4] = { 0, 32512, -32768, -32512 };
    uint8_t dst[4] = { 0 };
    int ret = rig_stream_convert(src, RIG_STREAM_FORMAT_IQ_CS16,
                                 dst, RIG_STREAM_FORMAT_IQ_CU8,
                                 2, 1);
    TEST_CHECK(ret == 0);
    TEST_CHECK(dst[0] == 128);            /* (0>>8) + 128 */
    TEST_CHECK(dst[1] == 255);            /* (32512>>8=127) + 128 */
    TEST_CHECK(dst[2] == 0);              /* (-32768>>8=-128) + 128 */
    TEST_CHECK(dst[3] == 1);              /* (-32512>>8=-127) + 128 */
    TEST_MSG("dst: %u %u %u %u", dst[0], dst[1], dst[2], dst[3]);
}


/* --- Direct float converters --- */

void test_s16_to_f32(void)
{
    int16_t src[3] = { 0, 32767, -32768 };
    float dst[3] = { 0 };
    int ret = rig_stream_convert(src, RIG_STREAM_FORMAT_PCM_S16,
                                 dst, RIG_STREAM_FORMAT_PCM_F32,
                                 3, 1);
    TEST_CHECK(ret == 0);
    TEST_CHECK(fabsf(dst[0] - 0.0f) < 1e-6f);
    TEST_CHECK(fabsf(dst[1] - (32767.0f / 32768.0f)) < 1e-4f);
    TEST_CHECK(fabsf(dst[2] - (-1.0f)) < 1e-6f);
    TEST_MSG("dst: %f %f %f", dst[0], dst[1], dst[2]);
}

void test_f32_to_s16(void)
{
    float src[4] = { 0.0f, 1.0f, -1.0f, 0.5f };
    int16_t dst[4] = { 0 };
    int ret = rig_stream_convert(src, RIG_STREAM_FORMAT_PCM_F32,
                                 dst, RIG_STREAM_FORMAT_PCM_S16,
                                 4, 1);
    TEST_CHECK(ret == 0);
    TEST_CHECK(dst[0] == 0);
    TEST_CHECK(dst[1] == 32767);   /* 1.0 * 32768 = 32768, clamped */
    TEST_CHECK(dst[2] == -32768);  /* -1.0 * 32768 = full-scale negative */
    TEST_CHECK(dst[3] == 16384);   /* 0.5 * 32768, exact */
    TEST_MSG("dst: %d %d %d %d", dst[0], dst[1], dst[2], dst[3]);
}

void test_f32_to_s16_clipping(void)
{
    /* Values beyond +/-1.0 must clamp to the int16 range. The converter
     * uses the SYMMETRIC power-of-two scale (v * 32768, the inverse of
     * the s16 -> f32 direction) with round-to-nearest, so integer ->
     * float -> integer round-trips are value-exact:
     *   0.0  -> 0
     *   1.0  -> 32768 clamped to 32767
     *  -1.0  -> -32768 (exact full-scale)
     *   2.0  -> 65536 clamped to 32767
     *  -2.0  -> -65536 clamped to -32768
     *   0.5  -> 16384 (exact)
     */
    float src[6] = { 0.0f, 1.0f, -1.0f, 2.0f, -2.0f, 0.5f };
    int16_t dst[6] = { 0 };
    int ret = rig_stream_convert(src, RIG_STREAM_FORMAT_PCM_F32,
                                 dst, RIG_STREAM_FORMAT_PCM_S16,
                                 6, 1);
    TEST_CHECK(ret == 0);
    TEST_CHECK(dst[0] == 0);
    TEST_CHECK(dst[1] == 32767);
    TEST_CHECK(dst[2] == -32768);
    TEST_CHECK(dst[3] == 32767);     /* clipped from 65536 */
    TEST_CHECK(dst[4] == -32768);    /* clipped from -65536 */
    TEST_CHECK(dst[5] == 16384);
    TEST_MSG("dst: %d %d %d %d %d %d",
             dst[0], dst[1], dst[2], dst[3], dst[4], dst[5]);
}

void test_roundtrip_s16_f32(void)
{
    int16_t src[4] = { 0, 1000, -1000, 32767 };
    float mid[4] = { 0 };
    int16_t dst[4] = { 0 };

    rig_stream_convert(src, RIG_STREAM_FORMAT_PCM_S16,
                       mid, RIG_STREAM_FORMAT_PCM_F32, 4, 1);
    rig_stream_convert(mid, RIG_STREAM_FORMAT_PCM_F32,
                       dst, RIG_STREAM_FORMAT_PCM_S16, 4, 1);

    for (int i = 0; i < 4; i++)
    {
        TEST_CHECK(abs(src[i] - dst[i]) <= 1);
        TEST_MSG("sample %d: src=%d dst=%d", i, src[i], dst[i]);
    }
}

void test_cs16_to_cf32(void)
{
    int16_t src[4] = { 0, 32767, -32768, -1 };
    float dst[4] = { 0 };
    int ret = rig_stream_convert(src, RIG_STREAM_FORMAT_IQ_CS16,
                                 dst, RIG_STREAM_FORMAT_IQ_CF32,
                                 2, 1);
    TEST_CHECK(ret == 0);
    TEST_CHECK(fabsf(dst[0] - 0.0f) < 1e-6f);
    TEST_CHECK(fabsf(dst[1] - (32767.0f / 32768.0f)) < 1e-4f);
    TEST_CHECK(fabsf(dst[2] - (-1.0f)) < 1e-6f);
    TEST_CHECK(fabsf(dst[3] - (-1.0f / 32768.0f)) < 1e-4f);
}

void test_roundtrip_cs16_cf32(void)
{
    int16_t src[4] = { 100, -100, 32000, -32000 };
    float mid[4] = { 0 };
    int16_t dst[4] = { 0 };

    rig_stream_convert(src, RIG_STREAM_FORMAT_IQ_CS16,
                       mid, RIG_STREAM_FORMAT_IQ_CF32, 2, 1);
    rig_stream_convert(mid, RIG_STREAM_FORMAT_IQ_CF32,
                       dst, RIG_STREAM_FORMAT_IQ_CS16, 2, 1);

    for (int i = 0; i < 4; i++)
    {
        TEST_CHECK(abs(src[i] - dst[i]) <= 1);
        TEST_MSG("component %d: src=%d dst=%d", i, src[i], dst[i]);
    }
}

void test_cu8_to_cf32(void)
{
    uint8_t src[6] = { 128, 128,   /* 0.0, 0.0 */
                       0, 0,       /* -1.0, -1.0 */
                       255, 255
                     }; /* ~1.0, ~1.0 */
    float dst[6] = { 0 };
    int ret = rig_stream_convert(src, RIG_STREAM_FORMAT_IQ_CU8,
                                 dst, RIG_STREAM_FORMAT_IQ_CF32,
                                 3, 1);
    TEST_CHECK(ret == 0);
    TEST_CHECK(fabsf(dst[0] - 0.0f) < 0.01f);
    TEST_CHECK(fabsf(dst[1] - 0.0f) < 0.01f);
    TEST_CHECK(fabsf(dst[2] - (-1.0f)) < 0.01f);
    TEST_CHECK(fabsf(dst[3] - (-1.0f)) < 0.01f);
    TEST_CHECK(fabsf(dst[4] - (127.0f / 128.0f)) < 0.01f);
    TEST_CHECK(fabsf(dst[5] - (127.0f / 128.0f)) < 0.01f);
}

void test_cs8_to_cf32(void)
{
    int8_t src[4] = { 0, 127, -128, -1 };
    float dst[4] = { 0 };
    int ret = rig_stream_convert(src, RIG_STREAM_FORMAT_IQ_CS8,
                                 dst, RIG_STREAM_FORMAT_IQ_CF32,
                                 2, 1);
    TEST_CHECK(ret == 0);
    TEST_CHECK(fabsf(dst[0] - 0.0f) < 0.01f);
    TEST_CHECK(fabsf(dst[1] - (127.0f / 128.0f)) < 0.01f);
    TEST_CHECK(fabsf(dst[2] - (-1.0f)) < 0.01f);
    TEST_CHECK(fabsf(dst[3] - (-1.0f / 128.0f)) < 0.01f);
}

void test_s8_to_f32(void)
{
    int8_t src[3] = { 0, 127, -128 };
    float dst[3] = { 0 };
    int ret = rig_stream_convert(src, RIG_STREAM_FORMAT_PCM_S8,
                                 dst, RIG_STREAM_FORMAT_PCM_F32,
                                 3, 1);
    TEST_CHECK(ret == 0);
    TEST_CHECK(fabsf(dst[0] - 0.0f) < 0.01f);
    TEST_CHECK(fabsf(dst[1] - (127.0f / 128.0f)) < 0.01f);
    TEST_CHECK(fabsf(dst[2] - (-1.0f)) < 0.01f);
}

void test_u8_to_f32(void)
{
    uint8_t src[3] = { 0, 128, 255 };
    float dst[3] = { 0 };
    int ret = rig_stream_convert(src, RIG_STREAM_FORMAT_PCM_U8,
                                 dst, RIG_STREAM_FORMAT_PCM_F32,
                                 3, 1);
    TEST_CHECK(ret == 0);
    TEST_CHECK(fabsf(dst[0] - (-1.0f)) < 0.01f);
    TEST_CHECK(fabsf(dst[1] - 0.0f) < 0.01f);
    TEST_CHECK(fabsf(dst[2] - (127.0f / 128.0f)) < 0.01f);
}


/* --- Direct converters: S8<->U8 --- */

void test_s8_to_u8(void)
{
    int8_t src[3] = { 0, 127, -128 };
    uint8_t dst[3] = { 0 };
    int ret = rig_stream_convert(src, RIG_STREAM_FORMAT_PCM_S8,
                                 dst, RIG_STREAM_FORMAT_PCM_U8,
                                 3, 1);
    TEST_CHECK(ret == 0);
    TEST_CHECK(dst[0] == 128);           /* 0 + 128 */
    TEST_CHECK(dst[1] == 255);           /* 127 + 128 */
    TEST_CHECK(dst[2] == 0);             /* -128 + 128 */
    TEST_MSG("dst: %u %u %u", dst[0], dst[1], dst[2]);
}

void test_u8_to_s8(void)
{
    uint8_t src[3] = { 0, 128, 255 };
    int8_t dst[3] = { 0 };
    int ret = rig_stream_convert(src, RIG_STREAM_FORMAT_PCM_U8,
                                 dst, RIG_STREAM_FORMAT_PCM_S8,
                                 3, 1);
    TEST_CHECK(ret == 0);
    TEST_CHECK(dst[0] == -128);          /* 0 - 128 */
    TEST_CHECK(dst[1] == 0);             /* 128 - 128 */
    TEST_CHECK(dst[2] == 127);           /* 255 - 128 */
    TEST_MSG("dst: %d %d %d", dst[0], dst[1], dst[2]);
}

void test_s8_u8_roundtrip(void)
{
    int8_t src[4] = { 0, 1, 127, -128 };
    uint8_t mid[4] = { 0 };
    int8_t dst[4] = { 0 };

    rig_stream_convert(src, RIG_STREAM_FORMAT_PCM_S8,
                       mid, RIG_STREAM_FORMAT_PCM_U8, 4, 1);
    rig_stream_convert(mid, RIG_STREAM_FORMAT_PCM_U8,
                       dst, RIG_STREAM_FORMAT_PCM_S8, 4, 1);
    TEST_CHECK(memcmp(src, dst, sizeof(src)) == 0);
    TEST_MSG("Roundtrip S8->U8->S8 failed");
}


/* --- Multichannel --- */

void test_multichannel(void)
{
    /* Stereo S16 -> F32 */
    int16_t src[4] = { 0, 32767, -32768, 16384 };
    float dst[4] = { 0 };
    int ret = rig_stream_convert(src, RIG_STREAM_FORMAT_PCM_S16,
                                 dst, RIG_STREAM_FORMAT_PCM_F32,
                                 2, 2);  /* 2 samples, 2 channels */
    TEST_CHECK(ret == 0);
    TEST_CHECK(fabsf(dst[0] - 0.0f) < 1e-6f);
    TEST_CHECK(fabsf(dst[1] - (32767.0f / 32768.0f)) < 1e-4f);
    TEST_CHECK(fabsf(dst[2] - (-1.0f)) < 1e-6f);
    TEST_CHECK(fabsf(dst[3] - (16384.0f / 32768.0f)) < 1e-4f);
}


/* --- Unsupported conversion --- */

void test_unsupported_conversion(void)
{
    int16_t src[2] = { 0, 0 };
    float dst[4] = { 0 };
    /* Audio -> I/Q cross-conversion not supported */
    int ret = rig_stream_convert(src, RIG_STREAM_FORMAT_PCM_S16,
                                 dst, RIG_STREAM_FORMAT_IQ_CF32,
                                 1, 1);
    TEST_CHECK(ret == -1);
}


/* --- Channel conversion --- */

void test_mono_to_stereo_s16(void)
{
    int16_t src[3] = { 100, -200, 32767 };
    int16_t dst[6] = { 0 };
    int ret = rig_stream_convert_channels(src, 1, dst, 2, 3,
                                          RIG_STREAM_FORMAT_PCM_S16);
    TEST_CHECK(ret == 0);
    TEST_CHECK(dst[0] == 100 && dst[1] == 100);
    TEST_CHECK(dst[2] == -200 && dst[3] == -200);
    TEST_CHECK(dst[4] == 32767 && dst[5] == 32767);
}

void test_stereo_to_mono_s16(void)
{
    int16_t src[6] = { 100, 200, 32767, 32767, -32768, -32768 };
    int16_t dst[3] = { 0 };
    int ret = rig_stream_convert_channels(src, 2, dst, 1, 3,
                                          RIG_STREAM_FORMAT_PCM_S16);
    TEST_CHECK(ret == 0);
    TEST_CHECK(dst[0] == 150);           /* (100+200)/2 */
    TEST_CHECK(dst[1] == 32767);         /* (32767+32767)/2 = 32767 */
    TEST_CHECK(dst[2] == -32768);        /* (-32768+-32768)/2 = -32768 */
}

void test_mono_to_stereo_f32(void)
{
    float src[2] = { 0.5f, -0.5f };
    float dst[4] = { 0 };
    int ret = rig_stream_convert_channels(src, 1, dst, 2, 2,
                                          RIG_STREAM_FORMAT_PCM_F32);
    TEST_CHECK(ret == 0);
    TEST_CHECK(dst[0] == 0.5f && dst[1] == 0.5f);
    TEST_CHECK(dst[2] == -0.5f && dst[3] == -0.5f);
}

void test_stereo_to_mono_f32(void)
{
    float src[4] = { 0.5f, 0.3f, -1.0f, 1.0f };
    float dst[2] = { 0 };
    int ret = rig_stream_convert_channels(src, 2, dst, 1, 2,
                                          RIG_STREAM_FORMAT_PCM_F32);
    TEST_CHECK(ret == 0);
    TEST_CHECK(fabsf(dst[0] - 0.4f) < 1e-6f);   /* (0.5+0.3)/2 */
    TEST_CHECK(fabsf(dst[1] - 0.0f) < 1e-6f);   /* (-1.0+1.0)/2 */
}

void test_stereo_to_mono_u8(void)
{
    uint8_t src[4] = { 100, 200, 0, 0 };
    uint8_t dst[2] = { 0 };
    int ret = rig_stream_convert_channels(src, 2, dst, 1, 2,
                                          RIG_STREAM_FORMAT_PCM_U8);
    TEST_CHECK(ret == 0);
    TEST_CHECK(dst[0] == 150);           /* (100+200)/2 */
    TEST_CHECK(dst[1] == 0);             /* (0+0)/2 */
}

void test_channel_convert_noop(void)
{
    int16_t src[2] = { 100, 200 };
    int16_t dst[2] = { 0 };
    int ret = rig_stream_convert_channels(src, 2, dst, 2, 1,
                                          RIG_STREAM_FORMAT_PCM_S16);
    TEST_CHECK(ret == -1);  /* Same channel count is a no-op error */
}

void test_channel_convert_unsupported(void)
{
    int16_t src[6] = { 0 };
    int16_t dst[2] = { 0 };
    int ret = rig_stream_convert_channels(src, 3, dst, 1, 2,
                                          RIG_STREAM_FORMAT_PCM_S16);
    TEST_CHECK(ret == -1);  /* 3-channel not supported */
}


/* NULL src/dst must be rejected, not dereferenced (the same-format path
 * memcpy's them, so an unguarded call would crash). */
void test_convert_null_args(void)
{
    int16_t buf[4] = { 1, 2, 3, 4 };

    TEST_CHECK(rig_stream_convert(NULL, RIG_STREAM_FORMAT_PCM_S16,
                                  buf, RIG_STREAM_FORMAT_PCM_S16,
                                  4, 1) == -1);
    TEST_CHECK(rig_stream_convert(buf, RIG_STREAM_FORMAT_PCM_S16,
                                  NULL, RIG_STREAM_FORMAT_PCM_S16,
                                  4, 1) == -1);
}

void test_channel_convert_null_args(void)
{
    int16_t buf[4] = { 1, 2, 3, 4 };

    TEST_CHECK(rig_stream_convert_channels(NULL, 2, buf, 1, 2,
                                           RIG_STREAM_FORMAT_PCM_S16) == -1);
    TEST_CHECK(rig_stream_convert_channels(buf, 2, NULL, 1, 2,
                                           RIG_STREAM_FORMAT_PCM_S16) == -1);
}


/* --- Resample --- */

void test_resample_upsample(void)
{
    /* 10 samples at 8kHz -> ~60 samples at 48kHz (6:1 ratio) */
    float src[10];
    float dst[120] = { 0 };
    size_t dst_samples = 120;

    /* Fill source with a simple ramp */
    for (int i = 0; i < 10; i++)
    {
        src[i] = (float)i / 9.0f;  /* 0.0 to 1.0 */
    }

    int ret = rig_stream_resample(src, 8000, dst, 48000,
                                  10, &dst_samples, 1,
                                  RIG_RESAMPLE_FAST);
#ifdef HAVE_SAMPLERATE
    TEST_CHECK(ret == 0);
    TEST_MSG("upsample returned %d", ret);
    /* Output should be ~60 samples */
    TEST_CHECK(dst_samples >= 55 && dst_samples <= 65);
    TEST_MSG("dst_samples = %zu (expected ~60)", dst_samples);
    /* Mid-signal value should be near 0.5 (middle of input ramp) */
    size_t mid = dst_samples / 2;
    TEST_CHECK(fabsf(dst[mid] - 0.5f) < 0.1f);
    TEST_MSG("dst[mid=%zu]=%f (expected ~0.5)", mid, dst[mid]);
#else
    TEST_CHECK(ret < 0);
    TEST_MSG("libsamplerate not available, stub returns error");
#endif
}

void test_resample_downsample(void)
{
    /* 60 samples at 48kHz -> ~10 samples at 8kHz (1:6 ratio) */
    float src[60];
    float dst[30] = { 0 };
    size_t dst_samples = 30;

    /* Fill source with a ramp */
    for (int i = 0; i < 60; i++)
    {
        src[i] = (float)i / 59.0f;  /* 0.0 to 1.0 */
    }

    int ret = rig_stream_resample(src, 48000, dst, 8000,
                                  60, &dst_samples, 1,
                                  RIG_RESAMPLE_FAST);
#ifdef HAVE_SAMPLERATE
    TEST_CHECK(ret == 0);
    TEST_MSG("downsample returned %d", ret);
    /* Output should be ~10 samples */
    TEST_CHECK(dst_samples >= 8 && dst_samples <= 12);
    TEST_MSG("dst_samples = %zu (expected ~10)", dst_samples);
    /* Endpoints should approximate source endpoints */
    TEST_CHECK(fabsf(dst[0] - 0.0f) < 0.15f);
#else
    TEST_CHECK(ret < 0);
    TEST_MSG("libsamplerate not available, stub returns error");
#endif
}

void test_resample_identity(void)
{
    /* Same rate: output should closely match input.
     * Use enough samples for the SINC filter to settle. */
    float src[256];
    float dst[512] = { 0 };
    size_t dst_samples = 512;

    for (int i = 0; i < 256; i++)
    {
        src[i] = (float)i / 255.0f;
    }

    int ret = rig_stream_resample(src, 48000, dst, 48000,
                                  256, &dst_samples, 1,
                                  RIG_RESAMPLE_FAST);
#ifdef HAVE_SAMPLERATE
    TEST_CHECK(ret == 0);
    TEST_MSG("identity resample returned %d", ret);
    TEST_CHECK(dst_samples == 256);
    TEST_MSG("dst_samples = %zu (expected 256)", dst_samples);

    /* Check interior samples (skip first/last 8 for filter edge effects) */
    for (int i = 8; i < 248; i++)
    {
        TEST_CHECK(fabsf(src[i] - dst[i]) < 0.01f);
        TEST_MSG("sample %d: src=%f dst=%f", i, src[i], dst[i]);
    }

#else
    TEST_CHECK(ret < 0);
    TEST_MSG("libsamplerate not available, stub returns error");
#endif
}


void test_resample_quality_levels(void)
{
    /* Verify all three quality levels produce valid output */
    float src[64];
    size_t dst_samples;
    int ret;

    for (int i = 0; i < 64; i++)
    {
        src[i] = (float)i / 63.0f;
    }

    int qualities[] = { RIG_RESAMPLE_BEST, RIG_RESAMPLE_MEDIUM,
                        RIG_RESAMPLE_FAST
                      };

    for (int q = 0; q < 3; q++)
    {
        float dst[256] = { 0 };
        dst_samples = 256;
        ret = rig_stream_resample(src, 16000, dst, 48000,
                                  64, &dst_samples, 1, qualities[q]);
#ifdef HAVE_SAMPLERATE
        TEST_CHECK(ret == 0);
        TEST_MSG("quality %d returned %d", qualities[q], ret);
        /* 3:1 ratio, expect ~192 samples */
        TEST_CHECK(dst_samples >= 180 && dst_samples <= 200);
        TEST_MSG("quality %d: dst_samples=%zu (expected ~192)",
                 qualities[q], dst_samples);
#else
        TEST_CHECK(ret < 0);
#endif
    }
}

#ifdef HAVE_SAMPLERATE
struct counting_sink
{
    size_t bytes;
};

static size_t count_converted_bytes(void *ctx, const void *buf, size_t len)
{
    struct counting_sink *sink = ctx;
    (void)buf;
    sink->bytes += len;
    return len;
}
#endif

void test_conversion_context_rate_bounds(void)
{
    struct stream_conv *conv = NULL;

    TEST_CHECK(stream_conv_rate_supported(48000, 48000));
    TEST_CHECK(!stream_conv_rate_supported(0, 48000));
    TEST_CHECK(!stream_conv_rate_supported(48000, 0));

#ifdef HAVE_SAMPLERATE
    TEST_CHECK(stream_conv_rate_supported(1, 256));
    TEST_CHECK(stream_conv_rate_supported(256, 1));
    TEST_CHECK(!stream_conv_rate_supported(1, 257));
    TEST_CHECK(!stream_conv_rate_supported(257, 1));
    TEST_CHECK(!stream_conv_rate_supported(1, 24000));

    TEST_CHECK(stream_conv_init(&conv,
                                RIG_STREAM_FORMAT_PCM_F32, 1, 1,
                                RIG_STREAM_FORMAT_PCM_F32, 256, 1,
                                0, RIG_RESAMPLE_FAST) == RIG_OK);
    TEST_ASSERT(conv != NULL);

    float upsample_input[1024] = { 0 };
    struct counting_sink sink = { 0 };
    TEST_CHECK(stream_conv_process(conv, upsample_input,
                                   sizeof(upsample_input),
                                   count_converted_bytes, &sink)
               == (ssize_t)sizeof(upsample_input));
    TEST_CHECK(sink.bytes > 0);
    stream_conv_free(conv);
    conv = NULL;

    TEST_CHECK(stream_conv_init(&conv,
                                RIG_STREAM_FORMAT_PCM_F32, 256, 1,
                                RIG_STREAM_FORMAT_PCM_F32, 1, 1,
                                0, RIG_RESAMPLE_FAST) == RIG_OK);
    TEST_ASSERT(conv != NULL);

    float downsample_input[4096] = { 0 };
    sink.bytes = 0;
    TEST_CHECK(stream_conv_process(conv, downsample_input,
                                   sizeof(downsample_input),
                                   count_converted_bytes, &sink)
               == (ssize_t)sizeof(downsample_input));
    stream_conv_free(conv);
    conv = NULL;

    /* The exact ratio limit remains available for current four-channel IQ. */
    TEST_CHECK(stream_conv_init(&conv,
                                RIG_STREAM_FORMAT_IQ_CF32, 1, 4,
                                RIG_STREAM_FORMAT_IQ_CF32, 256, 4,
                                1, RIG_RESAMPLE_FAST) == RIG_OK);
    TEST_ASSERT(conv != NULL);
    stream_conv_free(conv);
    conv = NULL;

    /* Supported ratios still have to fit the scratch working-set limit. */
    TEST_CHECK(stream_conv_init(&conv,
                                RIG_STREAM_FORMAT_IQ_CF32, 1, 64,
                                RIG_STREAM_FORMAT_IQ_CF32, 256, 64,
                                1, RIG_RESAMPLE_FAST) == -RIG_EINVAL);
    TEST_CHECK(conv == NULL);
#else
    TEST_CHECK(!stream_conv_rate_supported(1, 256));
    TEST_CHECK(!stream_conv_rate_supported(256, 1));
#endif

    TEST_CHECK(stream_conv_init(&conv,
                                RIG_STREAM_FORMAT_PCM_F32, 1, 1,
                                RIG_STREAM_FORMAT_PCM_F32, 257, 1,
                                0, RIG_RESAMPLE_FAST) == -RIG_EINVAL);
    TEST_CHECK(conv == NULL);
    TEST_CHECK(stream_conv_init(&conv,
                                RIG_STREAM_FORMAT_PCM_F32, 257, 1,
                                RIG_STREAM_FORMAT_PCM_F32, 1, 1,
                                0, RIG_RESAMPLE_FAST) == -RIG_EINVAL);
    TEST_CHECK(conv == NULL);
    TEST_CHECK(stream_conv_init(&conv,
                                RIG_STREAM_FORMAT_IQ_CF32, 1, 4,
                                RIG_STREAM_FORMAT_IQ_CF32, 24000, 4,
                                1, RIG_RESAMPLE_FAST) == -RIG_EINVAL);
    TEST_CHECK(conv == NULL);
}

/* As with an undersized dummy loopback RX ring, keep the latest sample. */
static size_t keep_last_sample(void *ctx, const void *buf, size_t len)
{
    memcpy(ctx, (const unsigned char *)buf + len - sizeof(int16_t),
           sizeof(int16_t));
    return sizeof(int16_t);
}

static void test_conv_overwrite_sink(void)
{
    int16_t blocks[][6] = {{10, 10, 20, 20, 30, 30}, {40, 40, 50, 50, 60, 60}};
    struct stream_conv *conv = NULL;
    TEST_ASSERT(stream_conv_init(&conv,
                                 RIG_STREAM_FORMAT_PCM_S16, 48000, 2,
                                 RIG_STREAM_FORMAT_PCM_S16, 48000, 1,
                                 0, RIG_RESAMPLE_MEDIUM) == RIG_OK);

    for (size_t i = 0; i < 2; ++i)
    {
        int16_t last = 0;
        ssize_t used = stream_conv_process(conv, blocks[i], sizeof(blocks[i]),
                                           keep_last_sample, &last);
        TEST_CHECK(used == 2 * (ssize_t)sizeof(int16_t));
        TEST_CHECK(last == blocks[i][5]);
    }

    stream_conv_free(conv);
}

#ifdef HAVE_SAMPLERATE
struct bounded_capture_sink
{
    unsigned char *buf;
    size_t cap;
    size_t len;
    size_t budget;
    int limit_active;
};

static size_t bounded_capture_write(void *ctx, const void *buf, size_t len)
{
    struct bounded_capture_sink *s = ctx;
    size_t take = len;

    if (s->limit_active && take > s->budget)
    {
        take = s->budget;
    }

    if (take > s->cap - s->len)
    {
        take = s->cap - s->len;
    }

    if (take > 0)
    {
        memcpy(s->buf + s->len, buf, take);
        s->len += take;

        if (s->limit_active)
        {
            s->budget -= take;
        }
    }

    return take;
}

static void test_conv_finish_and_reset(void)
{
    struct stream_conv *conv = NULL;
    int16_t input[1200];
    int16_t seg1[5200];
    int16_t seg2[5200];

    for (size_t i = 0; i < 1200; i++)
    {
        input[i] = 16000;
    }

    TEST_CHECK(stream_conv_init(&conv,
                                RIG_STREAM_FORMAT_PCM_S16, 12000, 1,
                                RIG_STREAM_FORMAT_PCM_S16, 48000, 1,
                                0, RIG_RESAMPLE_MEDIUM) == RIG_OK);
    TEST_ASSERT(conv != NULL);

    struct bounded_capture_sink s1 =
    {
        (unsigned char *)seg1, sizeof(seg1), 0, 0, 0
    };
    TEST_CHECK(stream_conv_process(conv, input, sizeof(input),
                                   bounded_capture_write, &s1)
               == (ssize_t)sizeof(input));

    /* Filter delay retains part of the 4800-sample output before finish. */
    size_t pre_finish = s1.len / sizeof(int16_t);
    TEST_CHECK(pre_finish < 4800);

    TEST_CHECK(stream_conv_finish(conv, bounded_capture_write, &s1) == 0);
    size_t post_finish = s1.len / sizeof(int16_t);
    TEST_CHECK(post_finish == 4800);
    TEST_CHECK(seg1[4795] > 14000);
    TEST_CHECK(seg1[4799] > 0);

    /* Calling finish again is idempotent and emits no duplicate samples. */
    TEST_CHECK(stream_conv_finish(conv, bounded_capture_write, &s1) == 0);
    TEST_CHECK(s1.len == post_finish * sizeof(int16_t));

    /* Next process resets the resampler and reproduces segment 1 identically. */
    struct bounded_capture_sink s2 =
    {
        (unsigned char *)seg2, sizeof(seg2), 0, 0, 0
    };
    TEST_CHECK(stream_conv_process(conv, input, sizeof(input),
                                   bounded_capture_write, &s2)
               == (ssize_t)sizeof(input));
    TEST_CHECK(stream_conv_finish(conv, bounded_capture_write, &s2) == 0);
    TEST_CHECK(s2.len == s1.len);

    if (s2.len == s1.len)
    {
        TEST_CHECK(memcmp(seg1, seg2, s1.len) == 0);
    }

    stream_conv_free(conv);
}

static void test_conv_backpressure_retains_tail(void)
{
    struct stream_conv *ref_conv = NULL;
    struct stream_conv *bp_conv = NULL;
    int16_t input[1200];
    int16_t ref_out[5200];
    int16_t bp_out[5200];

    for (size_t i = 0; i < 1200; i++)
    {
        input[i] = (int16_t)((i % 64) * 300 - 9600);
    }

    TEST_CHECK(stream_conv_init(&ref_conv,
                                RIG_STREAM_FORMAT_PCM_S16, 12000, 1,
                                RIG_STREAM_FORMAT_PCM_S16, 48000, 1,
                                0, RIG_RESAMPLE_MEDIUM) == RIG_OK);
    TEST_CHECK(stream_conv_init(&bp_conv,
                                RIG_STREAM_FORMAT_PCM_S16, 12000, 1,
                                RIG_STREAM_FORMAT_PCM_S16, 48000, 1,
                                0, RIG_RESAMPLE_MEDIUM) == RIG_OK);
    TEST_ASSERT(ref_conv != NULL && bp_conv != NULL);

    struct bounded_capture_sink ref_sink =
    {
        (unsigned char *)ref_out, sizeof(ref_out), 0, 0, 0
    };
    TEST_CHECK(stream_conv_process(ref_conv, input, sizeof(input),
                                   bounded_capture_write, &ref_sink)
               == (ssize_t)sizeof(input));
    TEST_CHECK(stream_conv_finish(ref_conv, bounded_capture_write,
                                  &ref_sink) == 0);

    struct bounded_capture_sink bp_sink =
    {
        (unsigned char *)bp_out, sizeof(bp_out), 0, 0, 0
    };
    TEST_CHECK(stream_conv_process(bp_conv, input, sizeof(input),
                                   bounded_capture_write, &bp_sink)
               == (ssize_t)sizeof(input));

    /* Zero budget during finish retains pending tail and blocks new writes. */
    bp_sink.limit_active = 1;
    TEST_CHECK(stream_conv_finish(bp_conv, bounded_capture_write,
                                  &bp_sink) == 1);
    TEST_CHECK(stream_conv_is_finishing(bp_conv));
    TEST_CHECK(stream_conv_process(bp_conv, input, sizeof(int16_t),
                                   bounded_capture_write, &bp_sink) == -1);

    int done = 1;

    while (done == 1)
    {
        bp_sink.budget = 32;
        size_t before = bp_sink.len;
        done = stream_conv_finish(bp_conv, bounded_capture_write, &bp_sink);
        TEST_ASSERT(done >= 0);
        TEST_ASSERT(done == 0 || bp_sink.len > before);
    }

    TEST_CHECK(done == 0);
    TEST_CHECK(!stream_conv_is_finishing(bp_conv));
    TEST_CHECK(bp_sink.len == ref_sink.len);

    if (bp_sink.len == ref_sink.len)
    {
        TEST_CHECK(memcmp(bp_out, ref_out, ref_sink.len) == 0);
    }

    stream_conv_free(ref_conv);
    stream_conv_free(bp_conv);
}
#endif

struct partial_sink
{
    float output[64];
    size_t bytes;
};

static size_t accept_partial(void *ctx, const void *buf, size_t len)
{
    struct partial_sink *sink = ctx;

    if (len > sizeof(float)) { len = sizeof(float); }

    memcpy((unsigned char *)sink->output + sink->bytes, buf, len);
    sink->bytes += len;
    return len;
}

static void test_conversion_retains_partial_output(void)
{
    struct stream_conv *conv = NULL;
    TEST_ASSERT(stream_conv_init(&conv,
                                 RIG_STREAM_FORMAT_PCM_S16, 48000, 1,
                                 RIG_STREAM_FORMAT_PCM_F32, 48000, 1,
                                 0, RIG_RESAMPLE_FAST) == RIG_OK);
    int16_t input[64];

    for (int i = 0; i < 64; ++i) { input[i] = (int16_t)(i * 100); }

    struct partial_sink sink = { { 0 }, 0 };

    TEST_CHECK(stream_conv_process_bounded(conv, input, sizeof(input),
                                           accept_partial,
                                           &sink) == sizeof(input));

    for (int i = 0; i < 64; ++i)
    {
        if (!stream_conv_flush_pending(conv, accept_partial, &sink)) { break; }
    }

    TEST_CHECK(sink.bytes == sizeof(sink.output));

    for (int i = 0; i < 64; ++i)
    {
        TEST_CHECK(fabs(sink.output[i] - input[i] / 32768.0) < 0.0001);
    }

    stream_conv_free(conv);
}

#ifdef HAVE_SAMPLERATE
struct resample_sink
{
    float output[10000];
    size_t bytes;
    size_t limit;
};

static size_t collect_resampled(void *ctx, const void *buf, size_t len)
{
    struct resample_sink *sink = ctx;

    if (len > sink->limit) { len = sink->limit; }

    TEST_ASSERT(sink->bytes + len <= sizeof(sink->output));
    memcpy((unsigned char *)sink->output + sink->bytes, buf, len);
    sink->bytes += len;
    return len;
}

static void test_resampler_backpressure_preserves_state(void)
{
    struct resample_sink full = { { 0 }, 0, 40000 };
    struct resample_sink partial = { { 0 }, 0, 28 };
    float input[2048];

    for (int i = 0; i < 2048; ++i) { input[i] = (float)sin(i * 0.03); }

    for (int pass = 0; pass < 2; ++pass)
    {
        struct stream_conv *conv = NULL;
        TEST_ASSERT(stream_conv_init(&conv,
                                     RIG_STREAM_FORMAT_PCM_F32, 12000, 1,
                                     RIG_STREAM_FORMAT_PCM_F32, 48000, 1,
                                     0, RIG_RESAMPLE_FAST) == RIG_OK);
        struct resample_sink *sink = pass ? &partial : &full;
        size_t offset = 0;

        for (int i = 0; i < 10000 && offset < sizeof(input); ++i)
        {
            ssize_t n = stream_conv_process_bounded(conv,
                                                    (unsigned char *)input + offset,
                                                    sizeof(input) - offset,
                                                    collect_resampled, sink);
            TEST_ASSERT(n >= 0);
            offset += (size_t)n;
        }

        TEST_CHECK(offset == sizeof(input));

        for (int i = 0; i < 10000; ++i)
        {
            if (!stream_conv_flush_pending(conv, collect_resampled, sink)) { break; }
        }

        stream_conv_free(conv);
    }

    TEST_CHECK(full.bytes > 0);
    TEST_CHECK(partial.bytes == full.bytes);
    TEST_CHECK(memcmp(partial.output, full.output, full.bytes) == 0);
}
#endif


TEST_LIST =
{
    { "sample_size",              test_sample_size },
    { "same_format_memcpy",       test_same_format_memcpy },
    /* Direct integer converters */
    { "s8_to_s16",                test_s8_to_s16 },
    { "u8_to_s16",                test_u8_to_s16 },
    { "s16_to_s8",                test_s16_to_s8 },
    { "s16_to_u8",                test_s16_to_u8 },
    { "cu8_to_cs8",               test_cu8_to_cs8 },
    { "cs8_to_cu8",               test_cs8_to_cu8 },
    { "cu8_to_cs16",              test_cu8_to_cs16 },
    { "cs8_to_cs16",              test_cs8_to_cs16 },
    { "cs16_to_cs8",              test_cs16_to_cs8 },
    { "cs16_to_cu8",              test_cs16_to_cu8 },
    /* Direct float */
    { "s16_to_f32",               test_s16_to_f32 },
    { "f32_to_s16",               test_f32_to_s16 },
    { "f32_to_s16_clipping",      test_f32_to_s16_clipping },
    { "roundtrip_s16_f32",        test_roundtrip_s16_f32 },
    { "cs16_to_cf32",             test_cs16_to_cf32 },
    { "roundtrip_cs16_cf32",      test_roundtrip_cs16_cf32 },
    { "cu8_to_cf32",              test_cu8_to_cf32 },
    { "cs8_to_cf32",              test_cs8_to_cf32 },
    { "s8_to_f32",                test_s8_to_f32 },
    { "u8_to_f32",                test_u8_to_f32 },
    /* Direct converters: S8<->U8 */
    { "s8_to_u8",                 test_s8_to_u8 },
    { "u8_to_s8",                 test_u8_to_s8 },
    { "s8_u8_roundtrip",          test_s8_u8_roundtrip },
    /* Multichannel and dispatch */
    { "multichannel",             test_multichannel },
    { "unsupported_conversion",   test_unsupported_conversion },
    /* Channel conversion */
    { "mono_to_stereo_s16",       test_mono_to_stereo_s16 },
    { "stereo_to_mono_s16",       test_stereo_to_mono_s16 },
    { "mono_to_stereo_f32",       test_mono_to_stereo_f32 },
    { "stereo_to_mono_f32",       test_stereo_to_mono_f32 },
    { "stereo_to_mono_u8",        test_stereo_to_mono_u8 },
    { "channel_convert_noop",     test_channel_convert_noop },
    { "channel_convert_unsupported", test_channel_convert_unsupported },
    { "convert_null_args",        test_convert_null_args },
    { "channel_convert_null_args", test_channel_convert_null_args },
    /* Resample */
    { "resample_upsample",        test_resample_upsample },
    { "resample_downsample",      test_resample_downsample },
    { "resample_identity",        test_resample_identity },
    { "resample_quality_levels",  test_resample_quality_levels },
    {
        "conversion_context_rate_bounds",
        test_conversion_context_rate_bounds
    },
    { "conv_overwrite_sink",      test_conv_overwrite_sink },
    { "conversion_retains_partial_output", test_conversion_retains_partial_output },
#ifdef HAVE_SAMPLERATE
    { "conv_finish_and_reset",    test_conv_finish_and_reset },
    { "conv_backpressure_retains_tail", test_conv_backpressure_retains_tail },
    { "resampler_backpressure_preserves_state", test_resampler_backpressure_preserves_state },
#endif
    { NULL, NULL }
};
