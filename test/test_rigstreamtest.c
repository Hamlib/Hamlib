/*
 *  Hamlib rigstreamtest helper tests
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

/* Unit tests for the rigstreamtest tool's hardware-independent helpers. */
/* Covers PCM submission, issue tallies, tone synthesis, and WAV output. */

#include "acutest.h"
#include "test_debug.h"

#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <math.h>
#include <hamlib/riglist.h>

#include "rigstreamtest_util.h"


struct pcm_write_attempt
{
    size_t frames;
    int result;
    uint8_t flags;
    int time_valid;
};

static struct
{
    const float *samples;
    size_t sample_count;
    size_t accepted;
    const struct pcm_write_attempt *attempts;
    size_t attempt_count;
    size_t next_attempt;
} pcm_writer;

static int accept_pcm_prefix(RIG *rig, rig_stream_t *stream,
                             const void *buf, size_t size, size_t *written,
                             int timeout_ms,
                             const struct rig_stream_write_info *info)
{
    (void)rig;
    (void)stream;
    TEST_ASSERT(pcm_writer.next_attempt < pcm_writer.attempt_count);
    const struct pcm_write_attempt *attempt =
            &pcm_writer.attempts[pcm_writer.next_attempt++];

    TEST_CHECK(size == (pcm_writer.sample_count - pcm_writer.accepted)
               * sizeof(float));
    TEST_CHECK(memcmp(buf, pcm_writer.samples + pcm_writer.accepted,
                      attempt->frames * sizeof(float)) == 0);
    TEST_CHECK(timeout_ms > 0 && timeout_ms <= 20);

    if (attempt->flags || attempt->time_valid)
    {
        TEST_ASSERT(info != NULL);
        TEST_CHECK(info->flags == attempt->flags);
        TEST_CHECK(info->time_valid == attempt->time_valid);
        TEST_CHECK(info->seconds == (attempt->time_valid ? 12345 : 0));
        TEST_CHECK(info->picoseconds == (attempt->time_valid ? 60000 : 0));
    }
    else
    {
        TEST_CHECK(info == NULL);
    }

    pcm_writer.accepted += attempt->frames;
    *written = attempt->frames * sizeof(float);
    return attempt->result;
}

static void check_pcm_retries(const float *samples, size_t sample_count,
                              const struct pcm_write_attempt *attempts,
                              size_t attempt_count,
                              const struct rig_stream_write_info *info,
                              int expected_result, size_t expected_accepted)
{
    RIG *rig = rig_init(RIG_MODEL_DUMMY);
    TEST_ASSERT(rig != NULL);
    TEST_ASSERT(rig_open(rig) == RIG_OK);
    struct rig_stream_config *config = rig_stream_config_alloc();
    TEST_ASSERT(config != NULL);
    config->type = RIG_STREAM_TYPE_AUDIO_TX;
    config->format = RIG_STREAM_FORMAT_PCM_F32;
    config->sample_rate = 48000;
    config->channels = 1;

    struct rig_caps *saved_caps = rig->caps;
    struct rig_caps caps = *saved_caps;
    caps.stream_write = accept_pcm_prefix;
    rig->caps = &caps;
    rig_stream_t *stream = NULL;
    TEST_ASSERT(rig_stream_open(rig, config, &stream) == RIG_OK);
    rig_stream_config_free(config);

    pcm_writer.samples = samples;
    pcm_writer.sample_count = sample_count;
    pcm_writer.accepted = 0;
    pcm_writer.attempts = attempts;
    pcm_writer.attempt_count = attempt_count;
    pcm_writer.next_attempt = 0;

    size_t written = 0;
    int ret = write_pcm_buffer(rig, stream, samples,
                               sample_count * sizeof(float), &written,
                               500, info);
    TEST_CHECK(ret == expected_result);
    TEST_CHECK(written == expected_accepted * sizeof(float));
    TEST_CHECK(pcm_writer.next_attempt == attempt_count);

    rig_stream_close(rig, stream);
    rig->caps = saved_caps;
    rig_close(rig);
    rig_cleanup(rig);
}

static void test_generated_pcm_retries(void)
{
    float tone[4];
    uint64_t phase = 0;
    generate_tone(tone, 4, 48000, 1, &phase);
    const struct pcm_write_attempt attempts[] =
    {
        { 1, RIG_OK, 0, 0 },
        { 2, -RIG_EIO, 0, 0 }
    };
    check_pcm_retries(tone, 4, attempts, 2, NULL, -RIG_EIO, 3);
}

static void test_forwarded_pcm_retries(void)
{
    const float pcm[] = { 0.25f, -0.5f, 0.75f, -1.0f };
    const struct rig_stream_write_info info =
    {
        .time_valid = 1, .seconds = 12345, .picoseconds = 60000,
        .flags = RIG_STREAM_TIME_FLAG_SOB | RIG_STREAM_TIME_FLAG_EOB
    };
    const struct pcm_write_attempt attempts[] =
    {
        { 0, -RIG_ETIMEOUT, info.flags, 1 },
        { 1, RIG_OK, info.flags, 1 },
        { 0, -RIG_ETIMEOUT, RIG_STREAM_TIME_FLAG_EOB, 0 },
        { 1, RIG_OK, RIG_STREAM_TIME_FLAG_EOB, 0 },
        { 2, RIG_OK, RIG_STREAM_TIME_FLAG_EOB, 0 }
    };
    check_pcm_retries(pcm, 4, attempts, 5, &info, RIG_OK, 4);
}


/* --- Issue tally / exit-code contract --- */

static void test_issues_all_zero(void)
{
    struct dir_stats rx, tx;
    struct err_tally e;
    memset(&rx, 0, sizeof(rx));
    memset(&tx, 0, sizeof(tx));
    memset(&e, 0, sizeof(e));

    TEST_CHECK(dir_issues(&rx) == 0);
    TEST_CHECK(total_issues(&rx, &tx, &e) == 0);
}


static void test_dir_issues_counted_fields(void)
{
    /* Each of these means data was lost or a deadline missed; all count. */
    struct dir_stats d;

#define CHECK_COUNTS(field)                    \
    do {                                       \
        memset(&d, 0, sizeof(d));              \
        d.field = 3;                           \
        TEST_CHECK(dir_issues(&d) == 3);       \
        TEST_MSG("field " #field " should count");  \
    } while (0)

    CHECK_COUNTS(phase_failures);
    CHECK_COUNTS(gaps);
    CHECK_COUNTS(overruns);
    CHECK_COUNTS(underruns);
    CHECK_COUNTS(link_loss);
    CHECK_COUNTS(tx_late);
    CHECK_COUNTS(remote_overruns);
    CHECK_COUNTS(remote_underruns);
    CHECK_COUNTS(write_events_dropped);
#undef CHECK_COUNTS
}


static void test_dir_issues_uncounted_fields(void)
{
    /* bytes/phases are volume, gaps_unknown is a subset of gaps, and dropped_*
     * are sample totals of already-counted events: none add to the tally. */
    struct dir_stats d;

#define CHECK_IGNORED(field)                   \
    do {                                       \
        memset(&d, 0, sizeof(d));              \
        d.field = 7;                           \
        TEST_CHECK(dir_issues(&d) == 0);       \
        TEST_MSG("field " #field " must not count");  \
    } while (0)

    CHECK_IGNORED(phases);
    CHECK_IGNORED(bytes);
    CHECK_IGNORED(gaps_unknown);
    CHECK_IGNORED(dropped_gap);
    CHECK_IGNORED(dropped_overrun);
    CHECK_IGNORED(dropped_link);
    CHECK_IGNORED(concealed_gap);
    CHECK_IGNORED(concealed_overrun);
#undef CHECK_IGNORED
}


static void test_total_issues_err_fields(void)
{
    struct dir_stats rx, tx;
    struct err_tally e;

#define CHECK_ERR_COUNTS(field, expect)        \
    do {                                       \
        memset(&rx, 0, sizeof(rx));            \
        memset(&tx, 0, sizeof(tx));            \
        memset(&e, 0, sizeof(e));             \
        e.field = 5;                           \
        TEST_CHECK(total_issues(&rx, &tx, &e) == (expect)); \
        TEST_MSG("err field " #field);         \
    } while (0)

    CHECK_ERR_COUNTS(open_fail, 5);
    CHECK_ERR_COUNTS(read_err, 5);
    CHECK_ERR_COUNTS(write_err, 5);
    CHECK_ERR_COUNTS(ptt_fail, 5);
    CHECK_ERR_COUNTS(power_fail, 5);
    CHECK_ERR_COUNTS(starvation, 5);
    CHECK_ERR_COUNTS(short_write, 5);
    /* A retried-then-succeeded open is a recovered transient, not an issue. */
    CHECK_ERR_COUNTS(open_retry, 0);
#undef CHECK_ERR_COUNTS
}


static void test_total_issues_sums_both_directions(void)
{
    struct dir_stats rx, tx;
    struct err_tally e;
    memset(&rx, 0, sizeof(rx));
    memset(&tx, 0, sizeof(tx));
    memset(&e, 0, sizeof(e));

    rx.gaps = 2;
    tx.underruns = 3;
    e.short_write = 4;

    TEST_CHECK(total_issues(&rx, &tx, &e) == 9);
}


/* --- Tone synthesis --- */

static void test_generate_tone_phase_and_channels(void)
{
    float buf[8];
    uint64_t phase = 0;

    generate_tone(buf, 4, 48000, 2, &phase);

    TEST_CHECK(phase == 4);            /* advanced by frame count */
    TEST_CHECK(buf[0] == 0.0f);        /* sin(0) at phase 0 */

    for (int i = 0; i < 4; i++)
    {
        /* Same value written across all channels of a frame. */
        TEST_CHECK(buf[i * 2] == buf[i * 2 + 1]);
        /* Amplitude is 0.5. */
        TEST_CHECK(fabsf(buf[i * 2]) <= 0.5f + 1e-6f);
    }
}


static void test_generate_iq_tone_magnitude(void)
{
    float buf[8];
    uint64_t phase = 0;

    generate_iq_tone(buf, 4, 48000, &phase);

    TEST_CHECK(phase == 4);
    TEST_CHECK(fabsf(buf[0] - 0.0f) < 1e-6f);   /* I = 0.1*sin(0) */
    TEST_CHECK(fabsf(buf[1] - 0.1f) < 1e-6f);   /* Q = 0.1*cos(0) */

    for (int i = 0; i < 4; i++)
    {
        float mag_sq = buf[i * 2] * buf[i * 2]
                       + buf[i * 2 + 1] * buf[i * 2 + 1];
        /* Analytic tone has constant magnitude 0.1 -> power 0.01. */
        TEST_CHECK(fabsf(mag_sq - 0.01f) < 1e-6f);
    }
}


/* --- WAV output --- */

static uint32_t read_u32le(const unsigned char *p)
{
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8)
           | ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}

static uint16_t read_u16le(const unsigned char *p)
{
    return (uint16_t)((uint16_t)p[0] | ((uint16_t)p[1] << 8));
}


static void test_wav_header_fields(void)
{
    FILE *fp = tmpfile();
    TEST_ASSERT(fp != NULL);

    wav_write_header(fp, 44100, 2);

    unsigned char hdr[44];
    rewind(fp);
    TEST_CHECK(fread(hdr, 1, sizeof(hdr), fp) == sizeof(hdr));

    TEST_CHECK(memcmp(hdr + 0, "RIFF", 4) == 0);
    TEST_CHECK(memcmp(hdr + 8, "WAVE", 4) == 0);
    TEST_CHECK(memcmp(hdr + 12, "fmt ", 4) == 0);
    TEST_CHECK(memcmp(hdr + 36, "data", 4) == 0);
    TEST_CHECK(read_u32le(hdr + 16) == 16);     /* fmt chunk size */
    TEST_CHECK(read_u16le(hdr + 20) == 1);      /* PCM */
    TEST_CHECK(read_u16le(hdr + 22) == 2);      /* channels */
    TEST_CHECK(read_u32le(hdr + 24) == 44100);  /* sample rate */
    TEST_CHECK(read_u16le(hdr + 32) == 4);      /* block align = ch*2 */
    TEST_CHECK(read_u16le(hdr + 34) == 16);     /* bits per sample */

    fclose(fp);
}


static void test_wav_append_clamps_and_scales(void)
{
    FILE *fp = tmpfile();
    TEST_ASSERT(fp != NULL);

    const float samples[] = { 0.0f, 0.5f, 2.0f, -2.0f };
    uint32_t data_bytes = 0;

    wav_append_f32(fp, samples, 4, &data_bytes);

    TEST_CHECK(data_bytes == 8);   /* 4 samples * 2 bytes */

    unsigned char raw[8];
    rewind(fp);
    TEST_CHECK(fread(raw, 1, sizeof(raw), fp) == sizeof(raw));

    TEST_CHECK((int16_t)read_u16le(raw + 0) == 0);
    TEST_CHECK((int16_t)read_u16le(raw + 2) == (int16_t)(0.5f * 32767.0f));
    TEST_CHECK((int16_t)read_u16le(raw + 4) == 32767);    /* +2.0 clamped */
    TEST_CHECK((int16_t)read_u16le(raw + 6) == -32767);   /* -2.0 clamped */

    fclose(fp);
}


static void test_wav_finalize_patches_sizes(void)
{
    FILE *fp = tmpfile();
    TEST_ASSERT(fp != NULL);

    wav_write_header(fp, 48000, 1);
    uint32_t data_bytes = 200;
    wav_finalize(fp, data_bytes);

    unsigned char hdr[44];
    rewind(fp);
    TEST_CHECK(fread(hdr, 1, sizeof(hdr), fp) == sizeof(hdr));

    TEST_CHECK(read_u32le(hdr + 4) == 36 + data_bytes);   /* RIFF size */
    TEST_CHECK(read_u32le(hdr + 40) == data_bytes);       /* data size */

    fclose(fp);
}


TEST_LIST =
{
    { "generated_pcm_retries",       test_generated_pcm_retries },
    { "forwarded_pcm_retries",       test_forwarded_pcm_retries },
    { "issues_all_zero",              test_issues_all_zero },
    { "dir_issues_counted_fields",    test_dir_issues_counted_fields },
    { "dir_issues_uncounted_fields",  test_dir_issues_uncounted_fields },
    { "total_issues_err_fields",      test_total_issues_err_fields },
    { "total_issues_sums_both",       test_total_issues_sums_both_directions },
    { "generate_tone_phase_channels", test_generate_tone_phase_and_channels },
    { "generate_iq_tone_magnitude",   test_generate_iq_tone_magnitude },
    { "wav_header_fields",            test_wav_header_fields },
    { "wav_append_clamps_scales",     test_wav_append_clamps_and_scales },
    { "wav_finalize_patches_sizes",   test_wav_finalize_patches_sizes },
    { NULL, NULL }
};
