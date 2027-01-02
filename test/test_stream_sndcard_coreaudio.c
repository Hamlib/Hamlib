/*
 *  Hamlib sound card stream source tests
 *  Copyright (c) 2026 by Sardar Azari AC8L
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

/* Tests for the CoreAudio backend of the sound card stream source, against a
 * stand-in for CoreAudio's devices and audio queues (coreaudio_mock.c). The
 * program has its own copy of the backend, compiled to call the stand-in; no
 * sound device is opened. The devices are made up. */

#ifdef HAVE_CONFIG_H
#  include "hamlib/config.h"
#endif

/* How many cases ran, and how many of them had their timing not judged. Each
 * case runs in a child process: these are in memory that they share. */
static struct case_counts
{
    int run;
    int not_judged;
} *case_counts;

static void end_case(void);

#define TEST_INIT case_counts->run++
#define TEST_FINI end_case()

#include "acutest.h"
#include "test_debug.h"
#include <hamlib/rig.h>
#include "hamlib/rig_state.h"
#include <pthread.h>
#include <stdarg.h>
#include <stdatomic.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <sys/mman.h>
#include <time.h>
#include <unistd.h>

#include "coreaudio_mock.h"
#include "misc.h"
#include "stream.h"
#include "stream_sndcard.h"

#define USB_NAME    "USB Audio Device"
#define USB_UID     "AppleUSBAudioEngine:Example:USB Audio Device:14200000:2,1"
#define LOOP_UID    "com.example.Loopback:0A1B::2"
#define MIC_UID     "BuiltInMicrophoneDevice"
#define SPEAKER_UID "BuiltInSpeakerDevice"

/* The bound of a wait for something that has to happen. It is far longer than
 * that takes, so that only a hang reaches it, on a busy machine too. */
#define LONG_MS     5000


/* ------------------------------------------------------------------ */
/* Timing                                                              */
/* ------------------------------------------------------------------ */

/* The stand-in's queue runs by the clock, and so does the source. On a machine
 * whose threads wake up late, the source is right to stop the queue, to start
 * it again and to count an underrun. So a check that is true only if threads
 * wake up in time is a TIMING_CHECK, in a TIMED_CASE. All else is a
 * TEST_CHECK, which has to hold on any machine: where it fails, the case
 * fails.
 *
 * A TIMED_CASE has up to TRIES tries. It passes with the first one in which
 * all timing checks hold. A try in which one fails is void if a thread was
 * late. If none was, that is a judged failure, and the second one fails the
 * case. One alone does not, because not every thread can be measured: the
 * source's own may have been late, and no other. When the tries are used up,
 * the case passes without a verdict on its timing, and says so. */

/* A try with a thread later than this is no verdict on timing. The source
 * feeds the queue while 20 ms of audio are left in it, so a check that fails
 * must not be laid to the source when a thread was about that late. The system
 * takes a leeway of its own for a long wait. Measured on a Mac with time to
 * spare, that was 5 ms in the morning and 10 ms in the afternoon, and no thread
 * was more than 10.2 ms late. With all threads in the background class it was
 * 60 ms and more. */
#define LATE_LIMIT_MS 15.0
#define TRIES       4

/* The most that a thread of the test was late in this try, in nanoseconds */
static _Atomic int64_t late_ns;
/* When each watchdog has to be awake again */
static _Atomic int64_t *watchdog_due_ns;
static int watchdogs;

/* What the tries of this case showed */
static struct try_result
{
    int finished;                   /* Not ended by a TEST_ASSERT */
    double late_ms;
    char played[100];               /* The last comparison of the audio */
    int failed;                     /* Timing checks. More than there is room
                                     * for are only counted. */
    struct
    {
        int line;
        char where[TEST_CASE_MAXSIZE];
        char text[200];
    } first[16];
} tries[TRIES];

static int tries_made;
static int in_try;      /* The last of them has not ended. */


/* The clock of the stand-in, in nanoseconds */
static int64_t up_ns(void)
{
    return (int64_t)clock_gettime_nsec_np(CLOCK_UPTIME_RAW);
}


/* This thread does now what it had planned for due_ns. */
static void note_lateness(int64_t due_ns)
{
    int64_t late = up_ns() - due_ns;
    int64_t most = atomic_load(&late_ns);

    while (late > most && !atomic_compare_exchange_weak(&late_ns, &most, late))
    {
        /* most is the new value */
    }
}


static void sleep_us(int us)
{
    int64_t due_ns = up_ns() + us * 1000LL;

    hl_usleep((rig_useconds_t)us);
    note_lateness(due_ns);
}


/* A sample of how the system wakes threads, for those that cannot be measured,
 * such as the source's own. Runs until the process ends. */
static void *watchdog_thread(void *arg)
{
    _Atomic int64_t *due_ns = arg;
    const struct timespec ms = { 0, 1000000 };

    for (;;)
    {
        atomic_store(due_ns, up_ns() + ms.tv_nsec);
        nanosleep(&ms, NULL);
        note_lateness(atomic_load(due_ns));
    }

    return NULL;
}


/* One for each processor: one of them alone may be held up. */
static void start_watchdogs(void)
{
    long processors = sysconf(_SC_NPROCESSORS_ONLN);
    int count = processors > 0 ? (int)processors : 1;

    watchdog_due_ns = calloc((size_t)count, sizeof(*watchdog_due_ns));
    TEST_ASSERT(watchdog_due_ns != NULL);

    while (watchdogs < count)
    {
        pthread_t thread;

        atomic_store(&watchdog_due_ns[watchdogs], INT64_MAX);
        TEST_ASSERT(pthread_create(&thread, NULL, watchdog_thread,
                                   &watchdog_due_ns[watchdogs]) == 0);
        pthread_detach(thread);
        watchdogs++;
    }
}


static void begin_try(void)
{
    if (!watchdogs)
    {
        start_watchdogs();
    }

    acutest_case_(NULL);
    memset(&tries[tries_made], 0, sizeof(tries[tries_made]));
    tries_made++;
    in_try = 1;
    coreaudio_mock_take_lateness();
    atomic_store(&late_ns, 0);
}


static struct try_result *this_try(void)
{
    return &tries[tries_made - 1];
}


static void end_try(void)
{
    int64_t queue_late_ns = coreaudio_mock_take_lateness();

    /* A watchdog may be late just now. */
    for (int i = 0; i < watchdogs; i++)
    {
        note_lateness(atomic_load(&watchdog_due_ns[i]));
    }

    int64_t late = atomic_load(&late_ns);
    late = late > queue_late_ns ? late : queue_late_ns;
    this_try()->late_ms = (double)late / 1e6;
    in_try = 0;
}


static void __attribute__((format(printf, 3, 4)))
timing_check(int holds, int line, const char *format, ...)
{
    TEST_ASSERT_(in_try, "line %d is in a TIMED_CASE", line);

    if (holds)
    {
        return;
    }

    struct try_result *t = this_try();
    size_t i = (size_t)t->failed++;

    if (i < sizeof(t->first) / sizeof(t->first[0]))
    {
        va_list args;

        t->first[i].line = line;
        memcpy(t->first[i].where, acutest_case_name_,
               sizeof(t->first[i].where));
        va_start(args, format);
        vsnprintf(t->first[i].text, sizeof(t->first[i].text), format, args);
        va_end(args);
    }
}

/* The condition and what to print, as printf() does, when it does not hold */
#define TIMING_CHECK(cond, ...) timing_check(!!(cond), __LINE__, __VA_ARGS__)


static int kept_time(const struct try_result *t)
{
    return t->late_ms <= LATE_LIMIT_MS;
}


/* By the rule above. end_case() prints what the tries showed. */
static void run_timed_case(void (*try_case)(void))
{
    int judged_failures = 0;

    while (tries_made < TRIES)
    {
        begin_try();
        try_case();
        end_try();
        this_try()->finished = 1;

        if (acutest_test_failures_ > 0 || this_try()->failed == 0)
        {
            return;
        }

        judged_failures += kept_time(this_try());

        if (judged_failures == 2)
        {
            acutest_case_(NULL);
            acutest_check_(0, __FILE__, this_try()->first[0].line,
                           "timing checks failed in 2 tries that kept time");
            return;
        }
    }

    case_counts->not_judged++;
}


static const char *try_kind(const struct try_result *t)
{
    return !t->finished ? "not finished" : t->failed == 0 ? "good"
           : kept_time(t) ? "failed" : "void";
}


/* One line for a case that was tried more than once */
static void print_tries(void)
{
    acutest_line_indent_(1);
    printf("%s: %s, %d tries:", acutest_current_test_->name,
           acutest_test_failures_ > 0 ? "failed"
           : this_try()->failed == 0 ? "passed" : "timing not judged",
           tries_made);

    for (int i = 0; i < tries_made; i++)
    {
        printf("%s %s (%.1f ms late)", i ? "," : "", try_kind(&tries[i]),
               tries[i].late_ms);
    }

    printf("\n");
}


/* All that is known of a try of a case that failed */
static void print_try(int number)
{
    const struct try_result *t = &tries[number - 1];
    int room = sizeof(t->first) / sizeof(t->first[0]);

    acutest_line_indent_(1);
    printf("try %d %s, threads were late by up to %.1f ms, timing checks that "
           "failed: %d\n", number, try_kind(t), t->late_ms, t->failed);

    for (int i = 0; i < t->failed && i < room; i++)
    {
        acutest_line_indent_(2);
        printf("%s:%d: %s%s%s\n", acutest_basename_(__FILE__),
               t->first[i].line, t->first[i].where,
               t->first[i].where[0] ? ": " : "", t->first[i].text);
    }

    if (t->played[0])
    {
        acutest_line_indent_(2);
        printf("%s\n", t->played);
    }
}


/* After every case, also one that a TEST_ASSERT has ended */
static void end_case(void)
{
    if (in_try)
    {
        end_try();
    }

    if (tries_made > 1 && acutest_verbose_level_ >= 1)
    {
        print_tries();
    }

    for (int i = 1; i <= tries_made && acutest_test_failures_ > 0
            && acutest_verbose_level_ >= 2; i++)
    {
        print_try(i);
    }

    tries_made = 0;
}

/* In place of the head of a case that has timing checks or compares the audio
 * that was played */
#define TIMED_CASE(test) \
    static void test##_try(void); \
    static void test(void) \
    { \
        run_timed_case(test##_try); \
    } \
    static void test##_try(void)


static pid_t suite_pid;


/* After acutest's own summary, and not in the children */
static void print_case_counts(void)
{
    if (getpid() == suite_pid && case_counts->run > 0
            && acutest_verbose_level_ >= 1 && !acutest_no_summary_)
    {
        printf("%d of %d cases judged in full, %d with their timing not "
               "judged.\n", case_counts->run - case_counts->not_judged,
               case_counts->run, case_counts->not_judged);
    }
}


static __attribute__((constructor)) void share_case_counts(void)
{
    case_counts = mmap(NULL, sizeof(*case_counts), PROT_READ | PROT_WRITE,
                       MAP_ANON | MAP_SHARED, -1, 0);

    if (case_counts == MAP_FAILED)
    {
        abort();
    }

    suite_pid = getpid();
    atexit(print_case_counts);
}


/* ------------------------------------------------------------------ */
/* Helpers                                                             */
/* ------------------------------------------------------------------ */

static void add_example_devices(void)
{
    coreaudio_mock_add_device(USB_NAME, USB_UID, 1, 2);
    coreaudio_mock_add_device("Loop A", LOOP_UID, 2, 2);
    coreaudio_mock_add_device("Speakers", SPEAKER_UID, 0, 2);
    coreaudio_mock_add_device("Mic", MIC_UID, 1, 0);
}


static void set_name(RIG *rig, const char *token, const char *name)
{
    hamlib_token_t t = rig_token_lookup(rig, token);

    TEST_ASSERT_(t != RIG_CONF_END, "token %s exists", token);
    TEST_CHECK(rig_set_conf(rig, t, name) == RIG_OK);
}


/* A rig without streams of its own, served by this program's copy of the
 * backend. The names stay the library's. */
static RIG *open_rig(const char *capture, const char *playback)
{
    RIG *rig = rig_init(RIG_MODEL_DUMMY_NOVFO);
    TEST_ASSERT(rig != NULL);

    if (capture)
    {
        set_name(rig, "stream_sndcard_capture", capture);
    }

    if (playback)
    {
        set_name(rig, "stream_sndcard_playback", playback);
    }

    TEST_ASSERT(rig_open(rig) == RIG_OK);

    struct rig_stream_state *state = STATE(rig)->stream_state;
    TEST_ASSERT(state != NULL);
    TEST_ASSERT(state->fallback_ops != NULL);
    state->fallback_ops = &stream_sndcard_backend_ops;
    return rig;
}


static void close_rig(RIG *rig)
{
    TEST_CHECK(rig_close(rig) == RIG_OK);
    rig_cleanup(rig);
}


static int open_stream(RIG *rig, rig_stream_type_t type,
                       rig_stream_format_t format, int channels,
                       rig_stream_t **stream)
{
    struct rig_stream_config *config = rig_stream_config_alloc();
    TEST_ASSERT(config != NULL);
    config->type = type;
    config->format = format;
    config->sample_rate = 48000;
    config->channels = channels;
    *stream = NULL;
    int ret = rig_stream_open(rig, config, stream);
    rig_stream_config_free(config);
    return ret;
}


static int open_native(RIG *rig, rig_stream_type_t type, rig_stream_t **stream)
{
    return open_stream(rig, type, RIG_STREAM_FORMAT_PCM_S16, 1, stream);
}


static int64_t now_ms(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (int64_t)ts.tv_sec * 1000 + ts.tv_nsec / 1000000;
}


/* Reads until want frames have come, but for ms milliseconds at most; with
 * want 0, for ms milliseconds or until a read gets nothing in 200 ms. Returns
 * the frames read. Each read must begin
 * at the sample index where the one before ended. With last, which is for the
 * native format, every sample must be the one before plus 1, as the stand-in
 * counts them: *last is the sample before, or -1 for none. Only a reader that
 * was away for longer than the ring holds, a quarter of a second, may find
 * audio missing, and only at the start of a read that reports it. */
static size_t read_frames(RIG *rig, rig_stream_t *stream, size_t frame_bytes,
                          size_t want, int ms, int *last)
{
    static int16_t buf[4096];
    size_t total = 0;
    uint64_t next_index = 0;
    int jumps = 0, steps = 0, losses = 0;
    int64_t end = now_ms() + ms;

    while (now_ms() < end && (want == 0 || total < want))
    {
        struct rig_stream_read_info info;
        size_t frames = want && want - total < 480 ? want - total : 480;
        size_t got = 0;
        int ret = rig_stream_read(rig, stream, buf, frames * frame_bytes, &got,
                                  200, &info);

        if (ret == -RIG_ETIMEOUT && want)
        {
            continue;
        }

        if (ret != RIG_OK)
        {
            break;
        }

        TEST_CHECK(info.time_valid);
        TEST_CHECK(info.time_source == RIG_STREAM_TIME_SRC_HOST);
        int lost = (info.drop_flags & RIG_STREAM_DROP_OVERRUN) != 0;
        losses += lost;
        steps += !lost && total > 0 && got > 0
                 && info.sample_index != next_index;
        next_index = info.sample_index + got / frame_bytes;
        total += got / frame_bytes;

        for (size_t i = 0; last && i < got / frame_bytes; i++)
        {
            jumps += !(lost && i == 0) && *last >= 0
                     && buf[i] != ((*last + 1) & 0x7fff);
            *last = buf[i];
        }
    }

    TEST_CHECK_(jumps == 0, "%d jumps in the samples", jumps);
    TEST_CHECK_(steps == 0, "%d steps in the sample index", steps);
    TIMING_CHECK(losses == 0, "%d reads report lost audio", losses);
    return total;
}


static size_t read_for(RIG *rig, rig_stream_t *stream, size_t frame_bytes,
                       int ms, int *last)
{
    return read_frames(rig, stream, frame_bytes, 0, ms, last);
}


/* The stream gives audio: one period of it. */
static void check_audio_comes(RIG *rig, rig_stream_t *stream)
{
    TEST_CHECK(read_frames(rig, stream, 2, 480, LONG_MS, NULL) == 480);
}


/* Everything that was written since open_radio(), a running count */
static int16_t written[5 * 48000];
static size_t written_frames;


/* One write. Up to a quarter of a second the ring takes it whole, so the
 * source has all of it at once, however busy the machine is. */
static void write_with(RIG *rig, rig_stream_t *tx, size_t frames,
                       const struct rig_stream_write_info *info)
{
    int16_t *audio = written + written_frames;
    size_t n = 0;

    TEST_ASSERT(written_frames + frames <= sizeof(written) / sizeof(*written));

    for (size_t i = 0; i < frames; i++)
    {
        audio[i] = (int16_t)((written_frames + i + 1) & 0x7fff);
    }

    TEST_CHECK(rig_stream_write(rig, tx, audio, frames * sizeof(*audio), &n,
                                LONG_MS, info) == RIG_OK);
    TEST_CHECK(n == frames * sizeof(*audio));
    written_frames += n / sizeof(*audio);
}


static void write_frames(RIG *rig, rig_stream_t *tx, size_t frames)
{
    write_with(rig, tx, frames, NULL);
}


static void write_audio(RIG *rig, rig_stream_t *tx, int blocks)
{
    for (int i = 0; i < blocks; i++)
    {
        write_frames(rig, tx, 480);
    }
}


/* Nothing more until the next write: silence is meant. */
static void end_burst(RIG *rig, rig_stream_t *tx)
{
    const struct rig_stream_write_info end =
    { .flags = RIG_STREAM_TIME_FLAG_EOB };
    size_t n;

    TEST_CHECK(rig_stream_write(rig, tx, "", 0, &n, 100, &end) == RIG_OK);
}


/* The same, said with the last audio */
static void write_last_frames(RIG *rig, rig_stream_t *tx, size_t frames)
{
    const struct rig_stream_write_info end =
    { .flags = RIG_STREAM_TIME_FLAG_EOB };

    write_with(rig, tx, frames, &end);
}


/* What it found is in this_try()->played. */
static int played_equals_written(void)
{
    static int16_t played[sizeof(written) / sizeof(*written)];
    size_t frames = coreaudio_mock_played(played,
                                          sizeof(played) / sizeof(*played));
    size_t same = 0;

    while (same < frames && same < written_frames
            && played[same] == written[same])
    {
        same++;
    }

    snprintf(this_try()->played, sizeof(this_try()->played),
             "%zu frames written, %zu played, the first %zu equal",
             written_frames, frames, same);
    return frames == written_frames && same == frames;
}


/* An underrun was reported, or is within ms milliseconds. */
static int underrun_reported(RIG *rig, rig_stream_t *tx, int ms)
{
    struct rig_stream_write_status status;
    int ret = rig_stream_wait_write_status(rig, tx, &status, ms);

    TEST_CHECK_(ret == RIG_OK || ret == -RIG_ETIMEOUT, "wait returns %d", ret);
    TEST_CHECK(ret != RIG_OK
               || status.event == RIG_STREAM_WRITE_EVENT_UNDERRUN);
    return ret == RIG_OK;
}


/* Writes blocks until the stream fails; returns what the last write did. */
static int write_until_failure(RIG *rig, rig_stream_t *tx, int ms)
{
    static const int16_t audio[480];
    int64_t end = now_ms() + ms;
    int ret = RIG_OK;

    while (ret != -RIG_EIO && now_ms() < end)
    {
        size_t n;
        ret = rig_stream_write(rig, tx, audio, sizeof(audio), &n, 10, NULL);
        sleep_us(1000);
    }

    return ret;
}


/* A drain on a thread of its own, as rigctld's is while audio still comes */
struct drain_call
{
    RIG *rig;
    rig_stream_t *tx;
    int ret;
    size_t played;      /* What the device had played when it returned */
    pthread_t thread;
};


static void *drain_thread(void *arg)
{
    struct drain_call *call = arg;

    call->ret = stream_drain_passive(call->rig, call->tx, LONG_MS);
    call->played = coreaudio_mock_played_frames();
    return NULL;
}


static void start_drain(struct drain_call *call, RIG *rig, rig_stream_t *tx)
{
    call->rig = rig;
    call->tx = tx;
    TEST_ASSERT(pthread_create(&call->thread, NULL, drain_thread, call) == 0);
}


static int end_drain(struct drain_call *call)
{
    pthread_join(call->thread, NULL);
    return call->ret;
}


static void wait_until_played(size_t frames)
{
    int64_t end = now_ms() + LONG_MS;

    while (coreaudio_mock_played_frames() < frames && now_ms() < end)
    {
        sleep_us(1000);
    }
}


/* The source has been given back the buffers of that many frames. */
static void wait_until_returned(size_t frames)
{
    int64_t end = now_ms() + LONG_MS;

    while (coreaudio_mock_returned_frames() < frames && now_ms() < end)
    {
        sleep_us(500);
    }
}


/* The radio's output queue runs, or no longer does. */
static void wait_until_running(int running)
{
    int64_t end = now_ms() + LONG_MS;

    while (coreaudio_mock_running("radio1", 0) != running && now_ms() < end)
    {
        sleep_us(1000);
    }
}


static unsigned underruns(RIG *rig, rig_stream_t *tx)
{
    struct rig_stream_stats stats;
    TEST_ASSERT(rig_stream_get_stats(rig, tx, &stats) == RIG_OK);
    return stats.underruns;
}


/* As long as the reader comes in time, as in read_frames() */
static void check_no_loss(RIG *rig, rig_stream_t *stream)
{
    struct rig_stream_stats stats;
    TEST_ASSERT(rig_stream_get_stats(rig, stream, &stats) == RIG_OK);
    TIMING_CHECK(stats.overruns == 0, "overruns %u", stats.overruns);
    TEST_CHECK_(stats.gaps == 0, "gaps %u", stats.gaps);
}


/* The lines at RIG_DEBUG_ERR while a callback is set, and how many there were
 * at RIG_DEBUG_WARN */
struct error_lines
{
    int count;
    int warnings;
    atomic_int stalls;      /* Warnings that no audio comes. May be read while
                             * the source still runs. */
    char last[4096];
};


static int capture_errors(enum rig_debug_level_e level, rig_ptr_t arg,
                          const char *format, va_list args)
{
    struct error_lines *lines = arg;

    if (level == RIG_DEBUG_ERR)
    {
        lines->count++;
        vsnprintf(lines->last, sizeof(lines->last), format, args);
    }

    lines->warnings += level == RIG_DEBUG_WARN;

    if (level == RIG_DEBUG_WARN
            && strstr(format, ": no audio from the sound device for "))
    {
        atomic_fetch_add(&lines->stalls, 1);
    }

    return RIG_OK;
}


/* The open is refused softly, with one error line, and leaves no queue and no
 * device listener. */
static void check_refused(RIG *rig, rig_stream_type_t type,
                          struct error_lines *lines)
{
    rig_stream_t *stream;

    memset(lines, 0, sizeof(*lines));
    rig_set_debug_callback(capture_errors, lines);
    int ret = open_native(rig, type, &stream);
    rig_set_debug_callback(NULL, NULL);

    TEST_CHECK_(ret == -RIG_ENAVAIL, "open returns %d", ret);
    TEST_CHECK_(lines->count == 1, "%d error lines", lines->count);
    TEST_CHECK_(strncmp(lines->last, "coreaudio_open: sound device \"", 30) == 0,
                "line: %s", lines->last);
    TEST_CHECK(coreaudio_mock_live_queues() == 0);
    TEST_CHECK(coreaudio_mock_device_listeners() == 0);
}


static void check_line_has(const struct error_lines *lines, const char *text)
{
    TEST_CHECK_(strstr(lines->last, text) != NULL, "\"%s\" in: %s", text,
                lines->last);
}


/* The open succeeds on the device with that identifier. */
static void check_opens(RIG *rig, rig_stream_type_t type, const char *uid)
{
    rig_stream_t *stream;
    int ret = open_native(rig, type, &stream);

    TEST_CHECK_(ret == RIG_OK, "open returns %d", ret);

    if (ret == RIG_OK)
    {
        const char *last =
            coreaudio_mock_last_uid(type == RIG_STREAM_TYPE_AUDIO_RX);
        TEST_CHECK_(strcmp(last, uid) == 0, "opened \"%s\", not \"%s\"", last,
                    uid);
        TEST_CHECK(rig_stream_close(rig, stream) == RIG_OK);
    }
}


static void check_capture_opens(const char *capture, const char *uid)
{
    RIG *rig = open_rig(capture, NULL);
    check_opens(rig, RIG_STREAM_TYPE_AUDIO_RX, uid);
    close_rig(rig);
}


static void check_capture_refused(const char *capture,
                                  struct error_lines *lines)
{
    RIG *rig = open_rig(capture, NULL);
    check_refused(rig, RIG_STREAM_TYPE_AUDIO_RX, lines);
    close_rig(rig);
}


/* ------------------------------------------------------------------ */
/* Choosing the device                                                 */
/* ------------------------------------------------------------------ */

static void test_lookup_by_name(void)
{
    coreaudio_mock_reset();
    add_example_devices();

    RIG *rig = open_rig("USB%20Audio%20Device", "USB%20Audio%20Device");
    check_opens(rig, RIG_STREAM_TYPE_AUDIO_RX, USB_UID);
    check_opens(rig, RIG_STREAM_TYPE_AUDIO_TX, USB_UID);
    close_rig(rig);
}


static void test_lookup_by_identifier(void)
{
    coreaudio_mock_reset();
    add_example_devices();

    RIG *rig = open_rig(
                   "AppleUSBAudioEngine:Example:USB%20Audio%20Device:14200000:2%2C1",
                   LOOP_UID);
    check_opens(rig, RIG_STREAM_TYPE_AUDIO_RX, USB_UID);
    check_opens(rig, RIG_STREAM_TYPE_AUDIO_TX, LOOP_UID);
    close_rig(rig);
}


/* A device whose name is another one's identifier, listed first and last */
static void test_identifier_before_name(void)
{
    coreaudio_mock_reset();
    add_example_devices();
    coreaudio_mock_add_device(MIC_UID, "other", 1, 0);
    check_capture_opens(MIC_UID, MIC_UID);

    coreaudio_mock_reset();
    coreaudio_mock_add_device(MIC_UID, "other", 1, 0);
    add_example_devices();
    check_capture_opens(MIC_UID, MIC_UID);
}


static void test_direction_filter(void)
{
    struct error_lines lines;

    coreaudio_mock_reset();
    add_example_devices();
    coreaudio_mock_add_device("Radio", "in1", 1, 0);
    coreaudio_mock_add_device("Radio", "out1", 0, 2);

    RIG *rig = open_rig("Speakers", "Speakers");
    check_refused(rig, RIG_STREAM_TYPE_AUDIO_RX, &lines);
    check_opens(rig, RIG_STREAM_TYPE_AUDIO_TX, SPEAKER_UID);
    close_rig(rig);

    rig = open_rig("Radio", "Radio");
    check_opens(rig, RIG_STREAM_TYPE_AUDIO_RX, "in1");
    check_opens(rig, RIG_STREAM_TYPE_AUDIO_TX, "out1");
    close_rig(rig);
}


static void test_ambiguous_name_is_refused(void)
{
    struct error_lines lines;

    coreaudio_mock_reset();
    add_example_devices();
    coreaudio_mock_add_device("Twin", "t1", 1, 0);
    coreaudio_mock_add_device("Twin", "t2", 1, 0);

    check_capture_refused("Twin", &lines);
    check_line_has(&lines, "\"Twin\": 2 capture devices have this name, "
                   "use an identifier: \"Twin\" (id t1), \"Twin\" (id t2)\n");
    check_capture_opens("t2", "t2");
}


static void test_missing_device_lists_candidates(void)
{
    struct error_lines lines;
    freq_t freq;

    coreaudio_mock_reset();
    add_example_devices();
    RIG *rig = open_rig("Nothing", "Nothing");

    for (int i = 0; i < 3; i++)
    {
        check_refused(rig, RIG_STREAM_TYPE_AUDIO_RX, &lines);
        check_line_has(&lines, "\"Nothing\": no capture device has this "
                       "identifier or name; capture devices: ");
        check_line_has(&lines, "\"" USB_NAME "\" (id " USB_UID ")");
        check_line_has(&lines, "\"Loop A\"");
        check_line_has(&lines, "\"Mic\"");
        TEST_CHECK(strstr(lines.last, "Speakers") == NULL);

        check_refused(rig, RIG_STREAM_TYPE_AUDIO_TX, &lines);
        check_line_has(&lines, "no playback device has this identifier or "
                       "name; playback devices: ");
        check_line_has(&lines, "\"Speakers\" (id " SPEAKER_UID ")");
        TEST_CHECK(strstr(lines.last, "\"Mic\"") == NULL);

        /* The radio is not affected. */
        TEST_CHECK(rig_get_freq(rig, RIG_VFO_CURR, &freq) == RIG_OK);
    }

    coreaudio_mock_reset();
    check_refused(rig, RIG_STREAM_TYPE_AUDIO_RX, &lines);
    check_line_has(&lines, "; no capture devices found\n");
    close_rig(rig);
    TEST_CHECK(coreaudio_mock_live_queues() == 0);
}


static void test_name_must_be_equal(void)
{
    struct error_lines lines;

    coreaudio_mock_reset();
    add_example_devices();
    coreaudio_mock_add_device("caf\xC3\xA9", "cafe1", 1, 0);

    check_capture_refused("usb%20audio%20device", &lines);
    check_capture_refused("USB%20Audio", &lines);
    check_capture_refused("USB%20Audio%20Device%20", &lines);
    check_capture_opens("caf%C3%A9", "cafe1");
}


/* A radio that is plugged in after the rig was opened */
static void test_device_found_at_stream_open(void)
{
    struct error_lines lines;

    coreaudio_mock_reset();
    add_example_devices();
    RIG *rig = open_rig("Late", NULL);
    TEST_CHECK(rig_stream_caps_count(rig) == 1);
    check_refused(rig, RIG_STREAM_TYPE_AUDIO_RX, &lines);

    coreaudio_mock_add_device("Late", "late1", 1, 0);
    check_opens(rig, RIG_STREAM_TYPE_AUDIO_RX, "late1");
    close_rig(rig);
}


/* ------------------------------------------------------------------ */
/* Open and close                                                      */
/* ------------------------------------------------------------------ */

static void test_open_failure_leaves_nothing(void)
{
    static const struct
    {
        const char *call;
        rig_stream_type_t type;
        const char *text;
    } cases[] =
    {
        { "AudioQueueNewInput", RIG_STREAM_TYPE_AUDIO_RX, ": new queue: error -50\n" },
        { "AudioQueueNewOutput", RIG_STREAM_TYPE_AUDIO_TX, ": new queue: error -50\n" },
        { "AudioQueueSetProperty", RIG_STREAM_TYPE_AUDIO_RX, ": set device: error -50\n" },
        { "AudioQueueAllocateBuffer", RIG_STREAM_TYPE_AUDIO_RX, ": allocate: error -50\n" },
        { "AudioQueueAddPropertyListener", RIG_STREAM_TYPE_AUDIO_RX, ": listener: error -50\n" },
        { "AudioQueueEnqueueBuffer", RIG_STREAM_TYPE_AUDIO_RX, ": enqueue: error -50\n" },
        { "AudioObjectGetPropertyDataSize", RIG_STREAM_TYPE_AUDIO_RX, ": list devices: error -50\n" },
        { "AudioObjectGetPropertyData", RIG_STREAM_TYPE_AUDIO_RX, ": list devices: error -50\n" },
    };
    struct error_lines lines;

    coreaudio_mock_reset();
    add_example_devices();
    RIG *rig = open_rig("Loop%20A", "Loop%20A");

    for (size_t i = 0; i < sizeof(cases) / sizeof(cases[0]); i++)
    {
        TEST_CASE(cases[i].call);
        coreaudio_mock_fail_next(cases[i].call, -50);
        check_refused(rig, cases[i].type, &lines);
        check_line_has(&lines, cases[i].text);
        check_opens(rig, cases[i].type, LOOP_UID);
        TEST_CHECK(coreaudio_mock_live_queues() == 0);
    }

    /* Some of the buffers were made: they go with the queue. */
    static const rig_stream_type_t types[] =
    { RIG_STREAM_TYPE_AUDIO_RX, RIG_STREAM_TYPE_AUDIO_TX };

    for (size_t i = 0; i < sizeof(types) / sizeof(types[0]); i++)
    {
        TEST_CASE_("the fourth buffer, type %d", (int)types[i]);
        int before = coreaudio_mock_count("AudioQueueAllocateBuffer");
        coreaudio_mock_fail_after("AudioQueueAllocateBuffer", 3, -50);
        check_refused(rig, types[i], &lines);
        check_line_has(&lines, ": allocate: error -50\n");
        TEST_CHECK(coreaudio_mock_count("AudioQueueAllocateBuffer")
                   == before + 4);
        check_opens(rig, types[i], LOOP_UID);
    }

    close_rig(rig);
}


static void test_close_disposes_the_queue(void)
{
    rig_stream_t *rx;
    rig_stream_t *tx;

    coreaudio_mock_reset();
    add_example_devices();
    RIG *rig = open_rig("Loop%20A", "Loop%20A");

    TEST_ASSERT(open_native(rig, RIG_STREAM_TYPE_AUDIO_RX, &rx) == RIG_OK);
    TEST_CHECK(coreaudio_mock_live_queues() == 1);
    TEST_CHECK(rig_stream_close(rig, rx) == RIG_OK);
    TEST_CHECK(coreaudio_mock_live_queues() == 0);

    TEST_ASSERT(open_native(rig, RIG_STREAM_TYPE_AUDIO_RX, &rx) == RIG_OK);
    TEST_ASSERT(open_native(rig, RIG_STREAM_TYPE_AUDIO_TX, &tx) == RIG_OK);
    TEST_CHECK(coreaudio_mock_live_queues() == 2);
    close_rig(rig);
    TEST_CHECK(coreaudio_mock_live_queues() == 0);
}


/* ------------------------------------------------------------------ */
/* Receive                                                             */
/* ------------------------------------------------------------------ */

static RIG *open_radio(void)
{
    written_frames = 0;
    coreaudio_mock_reset();
    coreaudio_mock_add_device("Radio", "radio1", 1, 2);
    return open_rig("Radio", "Radio");
}


/* The audio comes at the pace of the clock. The time is the time the reading
 * took, and the bounds are wide: a busy machine reads late. That no audio is
 * left out or made up shows in the samples, the sample index and the
 * counts. */
static void check_real_time(RIG *rig, rig_stream_t *stream, size_t frame_bytes,
                            int ms, int *last)
{
    int64_t start = now_ms();
    size_t frames = read_for(rig, stream, frame_bytes, ms, last);
    size_t due = (size_t)(now_ms() - start) * 48;

    TIMING_CHECK(frames * 5 > due && frames < due * 5,
                 "%zu frames read, %zu due", frames, due);
    check_no_loss(rig, stream);
}


TIMED_CASE(test_capture_runs_at_real_time)
{
    rig_stream_t *stream;
    int last = -1;
    RIG *rig = open_radio();
    TEST_ASSERT(open_native(rig, RIG_STREAM_TYPE_AUDIO_RX, &stream) == RIG_OK);
    check_real_time(rig, stream, 2, 1000, &last);
    TEST_CHECK(rig_stream_close(rig, stream) == RIG_OK);

    /* Converted by the frontend: stereo float */
    TEST_ASSERT(open_stream(rig, RIG_STREAM_TYPE_AUDIO_RX,
                            RIG_STREAM_FORMAT_PCM_F32, 2, &stream) == RIG_OK);
    check_real_time(rig, stream, 8, 500, NULL);
    TEST_CHECK(rig_stream_close(rig, stream) == RIG_OK);
    close_rig(rig);
}


/* The time of a sample is when the queue took it, not when the source got
 * it: here the first audio comes 200 ms late, all at once. */
TIMED_CASE(test_capture_time_is_when_taken)
{
    rig_stream_t *stream;
    struct rig_stream_time_anchor anchor;
    struct timespec before, after;
    RIG *rig = open_radio();

    coreaudio_mock_hold_input(200);
    clock_gettime(CLOCK_REALTIME, &before);
    TEST_ASSERT(open_native(rig, RIG_STREAM_TYPE_AUDIO_RX, &stream) == RIG_OK);
    clock_gettime(CLOCK_REALTIME, &after);
    check_audio_comes(rig, stream);
    TEST_ASSERT(rig_stream_get_time_anchor(stream, &anchor) == RIG_OK);

    /* When sample 0 was taken, by this anchor: while the stream was opened.
     * The 100 ms more are for two readings of the clock in the source that a
     * busy machine may keep apart. */
    int64_t first_ms = (anchor.seconds - before.tv_sec) * 1000
                       + (int64_t)(anchor.picoseconds / 1000000000)
                       - before.tv_nsec / 1000000
                       - (int64_t)(anchor.sample_index / 48);
    int64_t open_ms = (after.tv_sec - before.tv_sec) * 1000
                      + (after.tv_nsec - before.tv_nsec) / 1000000;

    TEST_CHECK_(first_ms >= -2, "sample 0 taken %lld ms after the open began",
                (long long)first_ms);
    TIMING_CHECK(first_ms <= open_ms + 100, "sample 0 taken %lld ms after the "
                 "open began, which took %lld ms", (long long)first_ms,
                 (long long)open_ms);
    TEST_CHECK(anchor.source == RIG_STREAM_TIME_SRC_HOST);
    TEST_CHECK(rig_stream_close(rig, stream) == RIG_OK);
    close_rig(rig);
}


static int newest_anchor_is_marked(rig_stream_t *stream)
{
    struct rig_stream_time_anchor anchor;

    return rig_stream_get_time_anchor(stream, &anchor) == RIG_OK
           && (anchor.flags & RIG_STREAM_TIME_FLAG_DISCONTINUITY);
}


TIMED_CASE(test_capture_pause)
{
    rig_stream_t *stream;
    struct rig_stream_stats stats;
    RIG *rig = open_radio();
    TEST_ASSERT(open_native(rig, RIG_STREAM_TYPE_AUDIO_RX, &stream) == RIG_OK);
    read_for(rig, stream, 2, 100, NULL);
    TEST_CHECK(!newest_anchor_is_marked(stream));

    TEST_CHECK(rig_stream_pause(rig, stream) == RIG_OK);
    sleep_us(100 * 1000);
    uint64_t before = rig_stream_get_samples_written(stream);
    sleep_us(200 * 1000);
    TIMING_CHECK(rig_stream_get_samples_written(stream) == before,
                 "audio came 100 ms after the pause");
    TEST_CHECK(coreaudio_mock_count("AudioQueuePause") == 1);

    /* The first audio after it has a marked anchor, which stays the newest
     * for a quarter of a second. */
    TEST_CHECK(rig_stream_resume(rig, stream) == RIG_OK);
    int64_t end = now_ms() + LONG_MS;

    while (!newest_anchor_is_marked(stream) && now_ms() < end)
    {
        sleep_us(2 * 1000);
    }

    TIMING_CHECK(newest_anchor_is_marked(stream),
                 "no marked anchor was seen after the resume");
    TEST_CHECK(read_frames(rig, stream, 2, 9600, LONG_MS, NULL) == 9600);
    TEST_CHECK(rig_stream_get_samples_written(stream) > before);
    check_no_loss(rig, stream);

    /* A second resume, or one without a pause, changes nothing. */
    int last = -1;
    read_for(rig, stream, 2, 20, &last);
    TEST_CHECK(rig_stream_resume(rig, stream) == RIG_OK);
    TEST_CHECK(rig_stream_resume(rig, stream) == RIG_OK);
    TEST_CHECK(read_frames(rig, stream, 2, 4800, LONG_MS, &last) == 4800);
    check_no_loss(rig, stream);

    /* A pause that the queue refuses leaves the stream running. */
    coreaudio_mock_fail_next("AudioQueuePause", -50);
    TEST_CHECK(rig_stream_pause(rig, stream) == -RIG_EIO);
    before = rig_stream_get_samples_written(stream);
    TEST_CHECK(read_frames(rig, stream, 2, 4800, LONG_MS, NULL) == 4800);

    /* A reader that was late had all of that waiting in the ring. */
    end = now_ms() + LONG_MS;

    while (rig_stream_get_samples_written(stream) == before && now_ms() < end)
    {
        sleep_us(1000);
    }

    TEST_CHECK(rig_stream_get_samples_written(stream) > before);
    check_no_loss(rig, stream);

    /* A resume that it refuses ends the stream. */
    TEST_CHECK(rig_stream_pause(rig, stream) == RIG_OK);
    coreaudio_mock_fail_next("AudioQueueStart", -66680);
    TEST_CHECK(rig_stream_resume(rig, stream) == -RIG_EIO);
    TEST_ASSERT(rig_stream_get_stats(rig, stream, &stats) == RIG_OK);
    TEST_CHECK(stats.fail_reason != RIG_COMM_REASON_NONE);
    TEST_CHECK(rig_stream_close(rig, stream) == RIG_OK);
    close_rig(rig);
}


TIMED_CASE(test_capture_lost_audio_is_accounted)
{
    rig_stream_t *stream;
    struct rig_stream_stats stats;
    uint8_t flags = 0;
    RIG *rig = open_radio();
    TEST_ASSERT(open_native(rig, RIG_STREAM_TYPE_AUDIO_RX, &stream) == RIG_OK);
    read_for(rig, stream, 2, 100, NULL);

    coreaudio_mock_lose_input(1000);

    /* The reads up to the lost audio, then the first one behind it */
    struct rig_stream_time_anchor anchor;
    struct rig_stream_read_info info;
    int16_t audio[480];
    size_t n;
    uint64_t lost_index = 0;
    int lost_seen = 0, next_seen = 0;

    for (int i = 0; i < 100 && !next_seen; i++)
    {
        TEST_ASSERT(rig_stream_read(rig, stream, audio, sizeof(audio), &n,
                                    LONG_MS, &info) == RIG_OK);
        flags |= info.drop_flags;

        if (!lost_seen && (info.drop_flags & RIG_STREAM_DROP_OVERRUN))
        {
            lost_seen = 1;
            lost_index = info.sample_index;
            TEST_CHECK(info.time_flags & RIG_STREAM_TIME_FLAG_DISCONTINUITY);
            TEST_CHECK(info.time_flags & RIG_STREAM_TIME_FLAG_DISC_OVERRUN);
        }

        /* The source's own mark: the newest anchor stands where the audio
         * goes on, and the read that begins there or behind it has its flag.
         * Until that anchor is there, the newest one is before the loss. A
         * quarter of a second later there is another one, without the mark. */
        if (lost_seen
                && rig_stream_get_time_anchor(stream, &anchor) == RIG_OK
                && anchor.sample_index > lost_index
                && info.sample_index >= anchor.sample_index)
        {
            next_seen = 1;
            TIMING_CHECK(anchor.flags & RIG_STREAM_TIME_FLAG_DISCONTINUITY,
                         "the anchor behind the loss has flags 0x%x",
                         (unsigned)anchor.flags);
            TIMING_CHECK(info.drop_flags == 0, "drop flags 0x%x behind the "
                         "loss", (unsigned)info.drop_flags);
            TIMING_CHECK(info.time_flags & RIG_STREAM_TIME_FLAG_DISCONTINUITY,
                         "the read behind the loss has time flags 0x%x",
                         (unsigned)info.time_flags);
        }
    }

    TEST_CHECK(lost_seen && next_seen);
    TEST_CHECK((flags & RIG_STREAM_DROP_OVERRUN) != 0);
    TEST_CHECK((flags & RIG_STREAM_DROP_CONCEALED) != 0);
    TEST_ASSERT(rig_stream_get_stats(rig, stream, &stats) == RIG_OK);
    TIMING_CHECK(stats.overruns == 1, "overruns %u", stats.overruns);
    TEST_CHECK(stats.gaps == 0);
    TEST_CHECK_(stats.concealed_samples_overrun == 1000, "%llu samples",
                (unsigned long long)stats.concealed_samples_overrun);
    TEST_CHECK(stats.fail_reason == RIG_COMM_REASON_NONE);
    TEST_CHECK(rig_stream_close(rig, stream) == RIG_OK);
    close_rig(rig);
}


/* A sample time that is behind the one expected, or less than a sample
 * ahead, is no lost audio: nothing is put in and nothing is counted. */
TIMED_CASE(test_capture_time_behind_is_no_loss)
{
    static const double steps[] = { -1000, 0.5, -0.5 };
    rig_stream_t *stream;
    struct rig_stream_stats stats;
    struct error_lines lines;
    int last = -1;
    RIG *rig = open_radio();
    TEST_ASSERT(open_native(rig, RIG_STREAM_TYPE_AUDIO_RX, &stream) == RIG_OK);
    TEST_CHECK(read_frames(rig, stream, 2, 480, LONG_MS, &last) == 480);

    memset(&lines, 0, sizeof(lines));
    rig_set_debug_callback(capture_errors, &lines);

    for (size_t i = 0; i < sizeof(steps) / sizeof(steps[0]); i++)
    {
        coreaudio_mock_step_input_time(steps[i]);
        TEST_CHECK(read_frames(rig, stream, 2, 4800, LONG_MS, &last) == 4800);
    }

    rig_set_debug_callback(NULL, NULL);
    TEST_CHECK_(lines.warnings == 0 && lines.count == 0,
                "%d warning lines, %d error lines", lines.warnings,
                lines.count);
    TEST_CHECK(!newest_anchor_is_marked(stream));
    TEST_ASSERT(rig_stream_get_stats(rig, stream, &stats) == RIG_OK);
    TIMING_CHECK(stats.overruns == 0, "overruns %u", stats.overruns);
    TEST_CHECK_(stats.gaps == 0, "gaps %u", stats.gaps);
    TEST_CHECK_(stats.concealed_samples_overrun == 0, "%llu samples",
                (unsigned long long)stats.concealed_samples_overrun);
    TEST_CHECK(stats.fail_reason == RIG_COMM_REASON_NONE);
    TEST_CHECK(rig_stream_close(rig, stream) == RIG_OK);
    close_rig(rig);
}


/* A reader that stays away for less than the ring holds, but for more than
 * the queue's own buffers hold */
TIMED_CASE(test_capture_blocked_reader_loses_nothing)
{
    rig_stream_t *stream;
    int last = -1;
    RIG *rig = open_radio();
    TEST_ASSERT(open_native(rig, RIG_STREAM_TYPE_AUDIO_RX, &stream) == RIG_OK);
    TEST_CHECK(read_frames(rig, stream, 2, 480, LONG_MS, &last) == 480);

    /* Until ten periods wait in the ring, which holds twenty-five */
    int64_t end = now_ms() + LONG_MS;

    while (stream_ringbuf_available(&stream->ringbuf) < 10 * 480 * 2
            && now_ms() < end)
    {
        sleep_us(1000);
    }

    TEST_CHECK(read_frames(rig, stream, 2, 9600, LONG_MS, &last) == 9600);
    check_no_loss(rig, stream);
    TEST_CHECK(rig_stream_close(rig, stream) == RIG_OK);
    close_rig(rig);
}


/* The queue does not take a buffer back while the stream runs. */
TIMED_CASE(test_capture_enqueue_refused)
{
    static int16_t buf[480];
    rig_stream_t *stream;
    struct error_lines lines;
    size_t n = 0;
    int ret = RIG_OK;
    RIG *rig = open_radio();
    TEST_ASSERT(open_native(rig, RIG_STREAM_TYPE_AUDIO_RX, &stream) == RIG_OK);
    check_audio_comes(rig, stream);

    memset(&lines, 0, sizeof(lines));
    rig_set_debug_callback(capture_errors, &lines);
    coreaudio_mock_fail_next("AudioQueueEnqueueBuffer", -66687);

    for (int i = 0; i < 100 && ret == RIG_OK; i++)
    {
        ret = rig_stream_read(rig, stream, buf, sizeof(buf), &n, LONG_MS, NULL);
    }

    sleep_us(50 * 1000);
    rig_set_debug_callback(NULL, NULL);
    TEST_CHECK_(ret == -RIG_EIO, "read returns %d", ret);
    TEST_CHECK_(lines.count == 1, "%d error lines", lines.count);
    check_line_has(&lines, ": enqueue: error -66687\n");
    TEST_CHECK(rig_stream_close(rig, stream) == RIG_OK);
    close_rig(rig);
}


/* A radio that is unplugged ends its stream; plugged in again, it is found by
 * the next open. */
TIMED_CASE(test_capture_device_gone)
{
    static int16_t buf[4096];
    rig_stream_t *stream;
    struct rig_stream_stats stats;
    struct error_lines lines;
    size_t n = 0;
    int ret = RIG_OK;
    RIG *rig = open_radio();
    TEST_ASSERT(open_native(rig, RIG_STREAM_TYPE_AUDIO_RX, &stream) == RIG_OK);
    check_audio_comes(rig, stream);

    memset(&lines, 0, sizeof(lines));
    rig_set_debug_callback(capture_errors, &lines);
    coreaudio_mock_remove_device("radio1");

    for (int i = 0; i < 100 && ret == RIG_OK; i++)
    {
        ret = rig_stream_read(rig, stream, buf, sizeof(buf), &n, LONG_MS, NULL);
    }

    rig_set_debug_callback(NULL, NULL);
    TEST_CHECK_(ret == -RIG_EIO, "read returns %d", ret);
    TEST_CHECK_(lines.count == 1, "%d error lines", lines.count);
    /* From the listener, or from the callback if one ran just then */
    TEST_CHECK_(strstr(lines.last, ": the sound device stopped\n")
                || strstr(lines.last, ": enqueue: error "), "line: %s",
                lines.last);
    TEST_ASSERT(rig_stream_get_stats(rig, stream, &stats) == RIG_OK);
    TEST_CHECK(stats.fail_reason != RIG_COMM_REASON_NONE);
    TEST_CHECK(rig_stream_close(rig, stream) == RIG_OK);
    check_refused(rig, RIG_STREAM_TYPE_AUDIO_RX, &lines);

    coreaudio_mock_add_device("Radio", "radio1", 1, 2);
    TEST_ASSERT(open_native(rig, RIG_STREAM_TYPE_AUDIO_RX, &stream) == RIG_OK);
    check_audio_comes(rig, stream);
    TEST_CHECK(rig_stream_close(rig, stream) == RIG_OK);
    close_rig(rig);
}


static void test_capture_start_refused(void)
{
    struct error_lines lines;
    RIG *rig = open_radio();

    coreaudio_mock_fail_next("AudioQueueStart", -66680);
    check_refused(rig, RIG_STREAM_TYPE_AUDIO_RX, &lines);
    check_line_has(&lines, ": start: error -66680\n");
    TEST_CHECK(coreaudio_mock_live_queues() == 0);
    close_rig(rig);
}


TIMED_CASE(test_capture_close_is_prompt)
{
    RIG *rig = open_radio();

    for (int i = 0; i < 5; i++)
    {
        rig_stream_t *stream;
        TEST_ASSERT(open_native(rig, RIG_STREAM_TYPE_AUDIO_RX, &stream)
                    == RIG_OK);
        check_audio_comes(rig, stream);

        int64_t start = now_ms();
        TEST_CHECK(rig_stream_close(rig, stream) == RIG_OK);
        int64_t took = now_ms() - start;
        TIMING_CHECK(took < 500, "close took %lld ms", (long long)took);
    }

    TEST_CHECK(coreaudio_mock_live_queues() == 0);
    close_rig(rig);
}


/* ------------------------------------------------------------------ */
/* Transmit                                                            */
/* ------------------------------------------------------------------ */

/* The comparisons after a drain are made at once: when it returns, the sound
 * is out. */
TIMED_CASE(test_playback_drain)
{
    rig_stream_t *tx;
    RIG *rig = open_radio();
    TEST_ASSERT(open_native(rig, RIG_STREAM_TYPE_AUDIO_TX, &tx) == RIG_OK);
    int64_t start = now_ms();
    TEST_CHECK(rig_stream_drain(rig, tx, LONG_MS) == RIG_OK);
    int64_t took = now_ms() - start;
    TIMING_CHECK(took < 500, "a drain of nothing took %lld ms",
                 (long long)took);

    write_audio(rig, tx, 20);
    TEST_CHECK(rig_stream_drain(rig, tx, LONG_MS) == RIG_OK);
    TEST_CHECK(played_equals_written());
    TEST_CHECK(stream_ringbuf_available(&tx->ringbuf) == 0);
    TEST_CHECK(coreaudio_mock_dropped_frames() == 0);

    /* Nothing is taken in a pause. */
    TEST_CHECK(rig_stream_pause(rig, tx) == RIG_OK);
    sleep_us(50 * 1000);
    write_audio(rig, tx, 1);
    TEST_CHECK(rig_stream_drain(rig, tx, 100) == -RIG_ETIMEOUT);
    TEST_CHECK(rig_stream_resume(rig, tx) == RIG_OK);
    TEST_CHECK(rig_stream_drain(rig, tx, LONG_MS) == RIG_OK);
    TEST_CHECK(played_equals_written());

    TEST_CHECK(rig_stream_close(rig, tx) == RIG_OK);
    close_rig(rig);
}


TIMED_CASE(test_playback_start_cushion)
{
    rig_stream_t *tx;
    RIG *rig = open_radio();
    TEST_ASSERT(open_native(rig, RIG_STREAM_TYPE_AUDIO_TX, &tx) == RIG_OK);

    /* Too short to start by itself: started 50 ms after it came, when no
     * more has come */
    int64_t t0 = now_ms();
    write_frames(rig, tx, 480);
    wait_until_played(480);
    TEST_CHECK(coreaudio_mock_played_frames() == 480);
    TEST_CHECK(coreaudio_mock_count("AudioQueueStart") == 1);
    int64_t after = coreaudio_mock_last_call_ms("AudioQueueStart") - t0;
    TEST_CHECK_(after >= 45, "started after %lld ms", (long long)after);
    TEST_CHECK_(coreaudio_mock_frames_at_start() == 480, "started with %zu "
                "frames", coreaudio_mock_frames_at_start());
    TEST_CHECK(rig_stream_close(rig, tx) == RIG_OK);

    /* Ten periods at once: started when half of the buffers are in the
     * queue, not when all eight are, and not after a wait */
    TEST_ASSERT(open_native(rig, RIG_STREAM_TYPE_AUDIO_TX, &tx) == RIG_OK);
    write_frames(rig, tx, 10 * 480);
    wait_until_running(1);
    TIMING_CHECK(coreaudio_mock_count("AudioQueueStart") == 2, "%d starts",
                 coreaudio_mock_count("AudioQueueStart"));
    TIMING_CHECK(coreaudio_mock_frames_at_start() == 4 * 480, "started with "
                 "%zu frames", coreaudio_mock_frames_at_start());
    TEST_CHECK(rig_stream_close(rig, tx) == RIG_OK);
    close_rig(rig);
}


/* The burst has ended and all of it was played: no underrun came of it. */
static void check_quiet_end(RIG *rig, rig_stream_t *tx)
{
    wait_until_played(written_frames);
    TEST_CHECK(coreaudio_mock_played_frames() == written_frames);
    TIMING_CHECK(!underrun_reported(rig, tx, 100), "an underrun at the end of the burst");
}


TIMED_CASE(test_playback_underrun_once)
{
    rig_stream_t *tx;
    struct rig_stream_write_status status;
    RIG *rig = open_radio();
    TEST_ASSERT(open_native(rig, RIG_STREAM_TYPE_AUDIO_TX, &tx) == RIG_OK);

    /* Audio was due: one event for the episode, however long it lasts */
    write_frames(rig, tx, 5 * 480);
    TEST_ASSERT(rig_stream_wait_write_status(rig, tx, &status, LONG_MS)
                == RIG_OK);
    TEST_CHECK(status.event == RIG_STREAM_WRITE_EVENT_UNDERRUN);
    TIMING_CHECK(status.sample_index == 5 * 480, "underrun at %llu",
                 (unsigned long long)status.sample_index);
    TIMING_CHECK(!underrun_reported(rig, tx, 400), "a second event for one episode");

    /* The end of a marked burst is not an underrun, wherever it falls in a
     * buffer, and whether the mark comes after the last audio or with it.
     * The bursts are long, so that the mark is there before they end. */
    write_frames(rig, tx, 20 * 480);
    end_burst(rig, tx);
    check_quiet_end(rig, tx);
    write_frames(rig, tx, 20 * 480 + 100);
    end_burst(rig, tx);
    check_quiet_end(rig, tx);
    write_last_frames(rig, tx, 5 * 480 + 100);
    check_quiet_end(rig, tx);

    TIMING_CHECK(underruns(rig, tx) == 1, "underruns %u", underruns(rig, tx));
    TEST_CHECK(played_equals_written());
    TEST_CHECK(rig_stream_close(rig, tx) == RIG_OK);
    close_rig(rig);
}


/* What is enqueued into a running queue that has nothing left is lost without
 * an error. So such a queue is stopped first: here just after it ran dry,
 * and then when it has stopped by itself. */
TIMED_CASE(test_never_enqueues_into_a_dry_queue)
{
    rig_stream_t *tx;
    RIG *rig = open_radio();
    TEST_ASSERT(open_native(rig, RIG_STREAM_TYPE_AUDIO_TX, &tx) == RIG_OK);

    for (int part = 1; part <= 2; part++)
    {
        TEST_CASE_("part %d", part);
        write_frames(rig, tx, 5 * 480);
        wait_until_returned(written_frames);

        if (part == 2)
        {
            wait_until_running(0);
            TEST_CHECK(!coreaudio_mock_running("radio1", 0));
        }

        write_frames(rig, tx, 6 * 480);
        TEST_CHECK(rig_stream_drain(rig, tx, LONG_MS) == RIG_OK);
        TEST_CHECK(played_equals_written());
        TEST_CHECK_(coreaudio_mock_dropped_frames() == 0, "%zu frames dropped",
                    coreaudio_mock_dropped_frames());
        TEST_CHECK(coreaudio_mock_enqueued_while_stopping() == 0);
        TIMING_CHECK(coreaudio_mock_count("AudioQueueStart") == 2 * part,
                     "%d starts", coreaudio_mock_count("AudioQueueStart"));
    }

    TEST_CHECK(rig_stream_close(rig, tx) == RIG_OK);
    close_rig(rig);
}


/* Ten periods, and more audio when all but the last of them have come back.
 * From there on the source puts nothing into the queue, which may be dry
 * before a new buffer is in it: it lets it run dry, counts one underrun,
 * though a drain is waiting by then, and starts it again with the audio. So
 * every round has one underrun, however late the audio is; a source that
 * wakes up too late to feed the queue has more. Several rounds, because it
 * matters what the source is waiting for just then. */
static void check_late_audio(size_t frames, int marked)
{
    rig_stream_t *tx;
    RIG *rig = open_radio();
    TEST_ASSERT(open_native(rig, RIG_STREAM_TYPE_AUDIO_TX, &tx) == RIG_OK);

    for (int round = 1; round <= 8; round++)
    {
        unsigned before = underruns(rig, tx);
        TEST_CASE_("round %d", round);
        write_frames(rig, tx, 10 * 480);
        wait_until_returned(written_frames - 480);
        write_frames(rig, tx, frames);

        if (marked)
        {
            end_burst(rig, tx);
        }

        TEST_CHECK(rig_stream_drain(rig, tx, LONG_MS) == RIG_OK);
        TEST_CHECK(played_equals_written());
        TIMING_CHECK(underruns(rig, tx) - before == 1, "%u underruns",
                     underruns(rig, tx) - before);
    }

    TEST_CASE("all rounds");
    TEST_CHECK_(coreaudio_mock_dropped_frames() == 0, "%zu frames dropped",
                coreaudio_mock_dropped_frames());
    TEST_CHECK(coreaudio_mock_enqueued_while_stopping() == 0);
    TEST_CHECK(rig_stream_close(rig, tx) == RIG_OK);
    close_rig(rig);
}


TIMED_CASE(test_late_writer)
{
    check_late_audio(10 * 480, 0);
}


/* The end mark is behind the late audio. */
TIMED_CASE(test_late_tail)
{
    check_late_audio(300, 1);
}


/* A drain that is asked for while audio still comes does not stop the queue:
 * it returns when the last of the audio has been played. The writer keeps
 * 80 ms ahead of the device. */
TIMED_CASE(test_drain_before_the_last_audio)
{
    rig_stream_t *tx;
    struct drain_call drain;
    RIG *rig = open_radio();
    TEST_ASSERT(open_native(rig, RIG_STREAM_TYPE_AUDIO_TX, &tx) == RIG_OK);

    int64_t t0 = up_ns();
    write_frames(rig, tx, 8 * 480);
    start_drain(&drain, rig, tx);

    for (int i = 1; i <= 6; i++)
    {
        int64_t due_ns = t0 + i * 20000000LL;
        int64_t left = due_ns - up_ns();

        if (left > 0)
        {
            hl_usleep((rig_useconds_t)(left / 1000));
        }

        write_frames(rig, tx, 2 * 480);
        note_lateness(due_ns);
    }

    TEST_CHECK(end_drain(&drain) == RIG_OK);
    TIMING_CHECK(drain.played == written_frames, "%zu of %zu frames were "
                 "played when the drain returned", drain.played,
                 written_frames);

    /* Audio that came after the end of the first drain is still to play. */
    TEST_CHECK(rig_stream_drain(rig, tx, LONG_MS) == RIG_OK);
    TEST_CHECK(played_equals_written());
    TIMING_CHECK(coreaudio_mock_count("AudioQueueStart") == 1, "%d starts",
                 coreaudio_mock_count("AudioQueueStart"));
    TEST_CHECK(coreaudio_mock_dropped_frames() == 0);
    TEST_CHECK(coreaudio_mock_enqueued_while_stopping() == 0);
    TIMING_CHECK(underruns(rig, tx) == 0, "underruns %u", underruns(rig, tx));
    TEST_CHECK(rig_stream_close(rig, tx) == RIG_OK);
    close_rig(rig);
}


/* The queue has been asked to play out and stop, for a drain, or it has done
 * so. */
static void wait_until_stop_asked(void)
{
    int64_t end = now_ms() + LONG_MS;
    int was_running = 0;

    while (!coreaudio_mock_stop_pending("radio1") && now_ms() < end)
    {
        int running = coreaudio_mock_running("radio1", 0);

        if (was_running && !running)
        {
            break;
        }

        was_running |= running;
        sleep_us(500);
    }
}


/* Audio comes when a drain has asked the queue to stop and still waits for
 * it: an underrun. Where the stand-in still had the stop before it when the
 * audio was written, that is certain. Where the queue had stopped by then,
 * the audio may have come after the end, and it may be none. */
TIMED_CASE(test_late_writer_in_a_drain)
{
    rig_stream_t *tx;
    int certain = 0;
    RIG *rig = open_radio();
    TEST_ASSERT(open_native(rig, RIG_STREAM_TYPE_AUDIO_TX, &tx) == RIG_OK);

    for (int round = 1; round <= 4; round++)
    {
        struct drain_call drain;
        unsigned before = underruns(rig, tx);
        TEST_CASE_("round %d", round);
        write_frames(rig, tx, 10 * 480);
        start_drain(&drain, rig, tx);
        wait_until_stop_asked();
        write_frames(rig, tx, 10 * 480);
        int in_time = coreaudio_mock_stop_pending("radio1");
        TEST_CHECK(end_drain(&drain) == RIG_OK);
        TEST_CHECK(rig_stream_drain(rig, tx, LONG_MS) == RIG_OK);
        TEST_CHECK(played_equals_written());

        unsigned counted = underruns(rig, tx) - before;
        TEST_CHECK_(counted >= 1 || !in_time, "no underrun, the stop was still "
                    "to come");
        TIMING_CHECK(counted <= 1, "%u underruns, the stop was %s", counted,
                     in_time ? "still to come" : "over");
        certain += in_time;
    }

    TEST_CASE("all rounds");
    TIMING_CHECK(certain > 0, "no round had its audio before the stop");
    TEST_CHECK(coreaudio_mock_dropped_frames() == 0);
    TEST_CHECK(coreaudio_mock_enqueued_while_stopping() == 0);
    TEST_CHECK(rig_stream_close(rig, tx) == RIG_OK);
    close_rig(rig);
}


/* A writer of less than a buffer at a time */
TIMED_CASE(test_small_writes)
{
    rig_stream_t *tx;
    RIG *rig = open_radio();
    TEST_ASSERT(open_native(rig, RIG_STREAM_TYPE_AUDIO_TX, &tx) == RIG_OK);

    for (int i = 0; i < 240; i++)
    {
        write_frames(rig, tx, 100);
    }

    TEST_CHECK(rig_stream_drain(rig, tx, LONG_MS) == RIG_OK);
    TEST_CHECK(played_equals_written());
    TEST_CHECK(coreaudio_mock_dropped_frames() == 0);
    TIMING_CHECK(underruns(rig, tx) == 0, "underruns %u", underruns(rig, tx));
    TEST_CHECK(rig_stream_close(rig, tx) == RIG_OK);
    close_rig(rig);
}


TIMED_CASE(test_plays_only_what_was_written)
{
    rig_stream_t *tx;
    RIG *rig = open_radio();
    TEST_ASSERT(open_native(rig, RIG_STREAM_TYPE_AUDIO_TX, &tx) == RIG_OK);

    write_frames(rig, tx, 580);
    TEST_CHECK(rig_stream_drain(rig, tx, LONG_MS) == RIG_OK);
    TEST_CHECK(coreaudio_mock_played_frames() == 580);
    TEST_CHECK(played_equals_written());
    TEST_CHECK(rig_stream_close(rig, tx) == RIG_OK);
    close_rig(rig);
}


/* When the drain returns, all has been heard, not only handed over. */
TIMED_CASE(test_drain_waits_for_the_sound)
{
    rig_stream_t *tx;
    RIG *rig = open_radio();
    TEST_ASSERT(open_native(rig, RIG_STREAM_TYPE_AUDIO_TX, &tx) == RIG_OK);

    write_frames(rig, tx, 20 * 480);
    TEST_CHECK(rig_stream_drain(rig, tx, LONG_MS) == RIG_OK);
    TEST_CHECK(played_equals_written());
    TEST_CHECK(coreaudio_mock_enqueued_while_stopping() == 0);

    write_frames(rig, tx, 6 * 480);
    TEST_CHECK(rig_stream_drain(rig, tx, LONG_MS) == RIG_OK);
    TEST_CHECK(played_equals_written());
    TEST_CHECK(coreaudio_mock_enqueued_while_stopping() == 0);
    TIMING_CHECK(coreaudio_mock_count("AudioQueueStart") == 2, "%d starts",
                 coreaudio_mock_count("AudioQueueStart"));
    TEST_CHECK(rig_stream_close(rig, tx) == RIG_OK);
    close_rig(rig);
}


/* A marked burst that ends without a drain */
TIMED_CASE(test_quiet_end_reaches_a_stopped_queue)
{
    rig_stream_t *tx;
    struct error_lines lines;
    RIG *rig = open_radio();
    TEST_ASSERT(open_native(rig, RIG_STREAM_TYPE_AUDIO_TX, &tx) == RIG_OK);

    write_frames(rig, tx, 20 * 480);
    end_burst(rig, tx);
    wait_until_played(written_frames);
    wait_until_running(0);
    TEST_CHECK(!coreaudio_mock_running("radio1", 0));
    TEST_CHECK(played_equals_written());
    TIMING_CHECK(!underrun_reported(rig, tx, 0), "an underrun at the end of the burst");

    /* A drain has nothing to wait for then: not for the notice of a stop,
     * which would take 500 ms. */
    int64_t start = now_ms();
    TEST_CHECK(rig_stream_drain(rig, tx, LONG_MS) == RIG_OK);
    int64_t took = now_ms() - start;
    TIMING_CHECK(took < 250, "drain took %lld ms", (long long)took);

    /* The queue never says that it has stopped: the drain gives it 500 ms
     * from the last buffer's return, which is some 70 ms after the write. The
     * time is taken before the write, so that it is no less than that on any
     * machine. */
    memset(&lines, 0, sizeof(lines));
    rig_set_debug_callback(capture_errors, &lines);
    coreaudio_mock_no_stop_notice("radio1");
    start = now_ms();
    write_frames(rig, tx, 5 * 480);
    TEST_CHECK(rig_stream_drain(rig, tx, LONG_MS) == RIG_OK);
    took = now_ms() - start;
    rig_set_debug_callback(NULL, NULL);
    TEST_CHECK_(took >= 500, "drain took %lld ms", (long long)took);
    TIMING_CHECK(took < 3000, "drain took %lld ms", (long long)took);
    TEST_CHECK_(lines.warnings == 1, "%d warning lines", lines.warnings);
    TEST_CHECK(lines.count == 0);
    TEST_CHECK(played_equals_written());
    TEST_CHECK(rig_stream_close(rig, tx) == RIG_OK);
    close_rig(rig);
}


TIMED_CASE(test_playback_device_gone)
{
    rig_stream_t *tx;
    struct rig_stream_stats stats;
    struct error_lines lines;
    RIG *rig = open_radio();
    TEST_ASSERT(open_native(rig, RIG_STREAM_TYPE_AUDIO_TX, &tx) == RIG_OK);

    /* Unplugged */
    memset(&lines, 0, sizeof(lines));
    rig_set_debug_callback(capture_errors, &lines);
    write_audio(rig, tx, 10);
    coreaudio_mock_remove_device("radio1");
    TEST_CHECK(write_until_failure(rig, tx, LONG_MS) == -RIG_EIO);
    rig_set_debug_callback(NULL, NULL);
    TEST_CHECK_(lines.count == 1, "%d error lines", lines.count);
    TEST_ASSERT(rig_stream_get_stats(rig, tx, &stats) == RIG_OK);
    TEST_CHECK(stats.fail_reason != RIG_COMM_REASON_NONE);
    TEST_CHECK(rig_stream_close(rig, tx) == RIG_OK);

    /* It takes audio and gives no buffer back. */
    coreaudio_mock_add_device("Radio", "radio1", 1, 2);
    TEST_ASSERT(open_native(rig, RIG_STREAM_TYPE_AUDIO_TX, &tx) == RIG_OK);
    memset(&lines, 0, sizeof(lines));
    rig_set_debug_callback(capture_errors, &lines);
    write_audio(rig, tx, 10);
    coreaudio_mock_freeze("radio1");
    TEST_CHECK(write_until_failure(rig, tx, 6000) == -RIG_EIO);
    rig_set_debug_callback(NULL, NULL);
    TEST_CHECK_(lines.count == 1, "%d error lines", lines.count);
    check_line_has(&lines, ": the sound device returns no audio buffers\n");
    TEST_CHECK(rig_stream_close(rig, tx) == RIG_OK);

    /* Unplugged while it plays: a drain does not wait for audio that cannot
     * be played. */
    TEST_ASSERT(open_native(rig, RIG_STREAM_TYPE_AUDIO_TX, &tx) == RIG_OK);
    write_frames(rig, tx, 20 * 480);
    int ret = rig_stream_drain(rig, tx, 40);
    TEST_CHECK_(ret == -RIG_ETIMEOUT || ret == RIG_OK, "drain returns %d", ret);
    TIMING_CHECK(ret == -RIG_ETIMEOUT, "200 ms of audio were played in 40 ms");
    coreaudio_mock_remove_device("radio1");
    ret = rig_stream_drain(rig, tx, 6000);
    TEST_CHECK_(ret == -RIG_EIO || ret == RIG_OK, "drain returns %d", ret);
    TIMING_CHECK(ret == -RIG_EIO, "the audio was played before the device was "
                 "gone");
    TEST_CHECK(rig_stream_close(rig, tx) == RIG_OK);
    TEST_CHECK(coreaudio_mock_live_queues() == 0);
    close_rig(rig);
}


static void test_playback_start_refused(void)
{
    rig_stream_t *tx;
    struct error_lines lines;
    RIG *rig = open_radio();
    TEST_ASSERT(open_native(rig, RIG_STREAM_TYPE_AUDIO_TX, &tx) == RIG_OK);

    memset(&lines, 0, sizeof(lines));
    rig_set_debug_callback(capture_errors, &lines);
    coreaudio_mock_fail_next("AudioQueueStart", -66680);
    /* In one write: after the first part of it the start may fail already. */
    write_frames(rig, tx, 4 * 480);
    TEST_CHECK(write_until_failure(rig, tx, LONG_MS) == -RIG_EIO);
    rig_set_debug_callback(NULL, NULL);
    TEST_CHECK_(lines.count == 1, "%d error lines", lines.count);
    check_line_has(&lines, ": start: error -66680\n");
    TEST_CHECK(rig_stream_close(rig, tx) == RIG_OK);
    close_rig(rig);
}


/* A radio that is one device for both */
TIMED_CASE(test_both_directions_on_one_device)
{
    rig_stream_t *rx, *tx;
    size_t frames = 0;
    int last = -1;
    RIG *rig = open_radio();
    TEST_ASSERT(open_native(rig, RIG_STREAM_TYPE_AUDIO_RX, &rx) == RIG_OK);
    TEST_ASSERT(open_native(rig, RIG_STREAM_TYPE_AUDIO_TX, &tx) == RIG_OK);

    int64_t start = now_ms();

    for (int i = 0; i < 50; i++)
    {
        write_audio(rig, tx, 1);
        int64_t left = start + (i + 1) * 10 - now_ms();
        frames += read_for(rig, rx, 2, left > 0 ? (int)left : 0, &last);
    }

    size_t due = (size_t)(now_ms() - start) * 48;
    TIMING_CHECK(frames * 5 > due && frames < due * 5,
                 "%zu frames read, %zu due", frames, due);
    check_no_loss(rig, rx);
    TEST_CHECK(rig_stream_drain(rig, tx, LONG_MS) == RIG_OK);
    TEST_CHECK(played_equals_written());
    TEST_CHECK(coreaudio_mock_dropped_frames() == 0);
    TEST_CHECK(rig_stream_close(rig, rx) == RIG_OK);
    TEST_CHECK(rig_stream_close(rig, tx) == RIG_OK);
    close_rig(rig);
}


/* Streams still open are closed with the rig, and none of it takes long. */
TIMED_CASE(test_close_is_prompt)
{
    rig_stream_t *rx, *tx;
    RIG *rig = open_radio();

    for (int i = 0; i < 5; i++)
    {
        int64_t start = now_ms();
        TEST_ASSERT(open_native(rig, RIG_STREAM_TYPE_AUDIO_RX, &rx) == RIG_OK);
        TEST_ASSERT(open_native(rig, RIG_STREAM_TYPE_AUDIO_TX, &tx) == RIG_OK);
        TEST_CHECK(rig_stream_close(rig, rx) == RIG_OK);
        TEST_CHECK(rig_stream_close(rig, tx) == RIG_OK);
        int64_t took = now_ms() - start;
        TIMING_CHECK(took < 1000, "open and close took %lld ms",
                     (long long)took);
    }

    TEST_ASSERT(open_native(rig, RIG_STREAM_TYPE_AUDIO_RX, &rx) == RIG_OK);
    TEST_ASSERT(open_native(rig, RIG_STREAM_TYPE_AUDIO_TX, &tx) == RIG_OK);
    write_audio(rig, tx, 3);
    close_rig(rig);
    TEST_CHECK(coreaudio_mock_live_queues() == 0);
}


/* A transmit stream that is closed while it plays does not play to the end
 * first, not even what the queue already has, and the next one starts
 * clean. */
TIMED_CASE(test_playback_close_during_play)
{
    rig_stream_t *tx;
    RIG *rig = open_radio();
    TEST_ASSERT(open_native(rig, RIG_STREAM_TYPE_AUDIO_TX, &tx) == RIG_OK);

    write_frames(rig, tx, 24 * 480);
    wait_until_returned(2 * 480);
    int64_t start = now_ms();
    TEST_CHECK(rig_stream_close(rig, tx) == RIG_OK);
    int64_t took = now_ms() - start;
    TIMING_CHECK(took < 1000, "close took %lld ms", (long long)took);
    TEST_CHECK(coreaudio_mock_live_queues() == 0);

    size_t cut = coreaudio_mock_returned_frames();
    TEST_CHECK_(cut >= 2 * 480, "%zu frames were played", cut);
    TIMING_CHECK(cut < written_frames, "%zu of %zu frames were played", cut,
                 written_frames);
    TIMING_CHECK(coreaudio_mock_unplayed_frames() > 0, "the queue played all "
                 "it had");

    TEST_ASSERT(open_native(rig, RIG_STREAM_TYPE_AUDIO_TX, &tx) == RIG_OK);
    write_frames(rig, tx, 5 * 480);
    TEST_CHECK(rig_stream_drain(rig, tx, LONG_MS) == RIG_OK);
    TEST_CHECK_(coreaudio_mock_played_frames() == cut + 5 * 480, "%zu frames "
                "played", coreaudio_mock_played_frames());
    TEST_CHECK(coreaudio_mock_dropped_frames() == 0);
    TEST_CHECK(rig_stream_close(rig, tx) == RIG_OK);
    close_rig(rig);
}


/* ------------------------------------------------------------------ */
/* The system's notices of a device that is gone                       */
/* ------------------------------------------------------------------ */

/* The line of a sign that the device is gone. A receive stream has no other,
 * unless its queue says that it stopped. A transmit stream may fail in another
 * way first: if its thread is late, the queue runs dry, and the source stops it
 * and is refused when it starts it again. So there this line is a matter of
 * timing. That there is one line is not. */
#define GONE_LINE   ": the sound device is gone\n"

/* From the end of the audio to the notices, as measured with a USB device */
#define NOTICE_US   (90 * 1000)


/* The radio is unplugged, and its queue does not say that it stopped. On a
 * thread of its own, while the test is inside a read or a write */
struct unplug_call
{
    int64_t notice_ms;      /* When the system said so */
    pthread_t thread;
};


static void *unplug_thread(void *arg)
{
    struct unplug_call *call = arg;

    sleep_us(100 * 1000);
    coreaudio_mock_lose_device("radio1", 0);
    sleep_us(NOTICE_US);
    call->notice_ms = now_ms();
    coreaudio_mock_device_notices("radio1");
    return NULL;
}


static void start_unplug(struct unplug_call *call)
{
    TEST_ASSERT(pthread_create(&call->thread, NULL, unplug_thread, call) == 0);
}


/* The call that waited for the device has just returned. */
static void end_unplug(struct unplug_call *call)
{
    int64_t end = now_ms();

    pthread_join(call->thread, NULL);

    int64_t took = end - call->notice_ms;
    TIMING_CHECK(took < 500, "the failure showed %lld ms after the notice",
                 (long long)took);
}


/* Reads or writes, each time waiting for as long as it takes, until that
 * fails. Returns the error. */
static int use_until_failure(RIG *rig, rig_stream_t *stream,
                             rig_stream_type_t type)
{
    static int16_t buf[480];
    int64_t end = now_ms() + 2 * LONG_MS;
    int ret = RIG_OK;

    while (ret == RIG_OK && now_ms() < end)
    {
        size_t n = 0;
        ret = type == RIG_STREAM_TYPE_AUDIO_RX
              ? rig_stream_read(rig, stream, buf, sizeof(buf), &n, LONG_MS,
                                NULL)
              : rig_stream_write(rig, stream, buf, sizeof(buf), &n, LONG_MS,
                                 NULL);
    }

    return ret;
}


static void check_failed(RIG *rig, rig_stream_t *stream, int failed)
{
    struct rig_stream_stats stats;

    TEST_ASSERT(rig_stream_get_stats(rig, stream, &stats) == RIG_OK);
    TEST_CHECK_((stats.fail_reason != RIG_COMM_REASON_NONE) == failed,
                "fail reason %u", (unsigned)stats.fail_reason);
}


/* The stream has failed, or does so soon: a notice returns without a word when
 * another thread of the source was first, which may not yet have marked the
 * stream. */
static void check_fails(RIG *rig, rig_stream_t *stream)
{
    struct rig_stream_stats stats;
    int64_t end = now_ms() + LONG_MS;

    while (rig_stream_get_stats(rig, stream, &stats) == RIG_OK
            && stats.fail_reason == RIG_COMM_REASON_NONE && now_ms() < end)
    {
        sleep_us(1000);
    }

    check_failed(rig, stream, 1);
}


static void check_nothing_left(void)
{
    TEST_CHECK_(coreaudio_mock_live_queues() == 0, "%d queues",
                coreaudio_mock_live_queues());
    TEST_CHECK_(coreaudio_mock_device_listeners() == 0, "%d device listeners",
                coreaudio_mock_device_listeners());
}


TIMED_CASE(test_capture_device_gone_without_stop)
{
    rig_stream_t *stream;
    struct error_lines lines;
    struct unplug_call unplug;
    RIG *rig = open_radio();
    TEST_ASSERT(open_native(rig, RIG_STREAM_TYPE_AUDIO_RX, &stream) == RIG_OK);
    check_audio_comes(rig, stream);

    memset(&lines, 0, sizeof(lines));
    rig_set_debug_callback(capture_errors, &lines);
    start_unplug(&unplug);
    int ret = use_until_failure(rig, stream, RIG_STREAM_TYPE_AUDIO_RX);
    end_unplug(&unplug);
    rig_set_debug_callback(NULL, NULL);
    TEST_CHECK_(ret == -RIG_EIO, "read returns %d", ret);
    TEST_CHECK_(lines.count == 1, "%d error lines", lines.count);
    check_line_has(&lines, GONE_LINE);
    TIMING_CHECK(strncmp(lines.last, "device_notice:", 14) == 0, "line: %s",
                 lines.last);
    check_failed(rig, stream, 1);
    /* Else this was not the case that is meant. */
    TEST_CHECK(coreaudio_mock_running("radio1", 1));
    TEST_CHECK(rig_stream_close(rig, stream) == RIG_OK);
    check_nothing_left();
    check_refused(rig, RIG_STREAM_TYPE_AUDIO_RX, &lines);

    coreaudio_mock_add_device("Radio", "radio1", 1, 2);
    TEST_ASSERT(open_native(rig, RIG_STREAM_TYPE_AUDIO_RX, &stream) == RIG_OK);
    check_audio_comes(rig, stream);

    /* In a pause no audio is missed, but the device is. */
    memset(&lines, 0, sizeof(lines));
    rig_set_debug_callback(capture_errors, &lines);
    TEST_CHECK(rig_stream_pause(rig, stream) == RIG_OK);
    coreaudio_mock_lose_device("radio1", 0);
    coreaudio_mock_device_notices("radio1");
    check_fails(rig, stream);
    TEST_CHECK(rig_stream_close(rig, stream) == RIG_OK);
    rig_set_debug_callback(NULL, NULL);
    TEST_CHECK_(lines.count == 1, "%d error lines", lines.count);
    check_line_has(&lines, GONE_LINE);
    check_nothing_left();
    close_rig(rig);
}


TIMED_CASE(test_playback_device_gone_without_stop)
{
    rig_stream_t *tx;
    struct error_lines lines;
    struct unplug_call unplug;
    struct drain_call drain;
    RIG *rig = open_radio();
    TEST_ASSERT(open_native(rig, RIG_STREAM_TYPE_AUDIO_TX, &tx) == RIG_OK);

    /* While a write waits for room */
    memset(&lines, 0, sizeof(lines));
    rig_set_debug_callback(capture_errors, &lines);
    start_unplug(&unplug);
    int ret = use_until_failure(rig, tx, RIG_STREAM_TYPE_AUDIO_TX);
    end_unplug(&unplug);
    rig_set_debug_callback(NULL, NULL);
    TEST_CHECK_(ret == -RIG_EIO, "write returns %d", ret);
    TEST_CHECK_(lines.count == 1, "%d error lines", lines.count);
    TIMING_CHECK(strstr(lines.last, GONE_LINE), "line: %s", lines.last);
    check_failed(rig, tx, 1);
    TEST_CHECK(rig_stream_close(rig, tx) == RIG_OK);
    check_nothing_left();

    /* While a drain waits for the audio to be played */
    coreaudio_mock_add_device("Radio", "radio1", 1, 2);
    TEST_ASSERT(open_native(rig, RIG_STREAM_TYPE_AUDIO_TX, &tx) == RIG_OK);
    size_t before = coreaudio_mock_returned_frames();
    memset(&lines, 0, sizeof(lines));
    rig_set_debug_callback(capture_errors, &lines);
    write_frames(rig, tx, 24 * 480);
    start_drain(&drain, rig, tx);
    wait_until_returned(before + 480);
    coreaudio_mock_lose_device("radio1", 0);
    size_t played = coreaudio_mock_returned_frames() - before;
    sleep_us(NOTICE_US);
    int64_t start = now_ms();
    coreaudio_mock_device_notices("radio1");
    ret = end_drain(&drain);
    int64_t took = now_ms() - start;
    check_fails(rig, tx);
    TEST_CHECK(rig_stream_close(rig, tx) == RIG_OK);
    rig_set_debug_callback(NULL, NULL);

    /* On a machine that was very busy it may all have been played. */
    int cut = played + 480 < written_frames;
    TIMING_CHECK(cut, "the audio was played before the device was gone");
    TEST_CHECK_(ret == -RIG_EIO || !cut, "drain returns %d", ret);
    TIMING_CHECK(took < 500, "drain took %lld ms", (long long)took);
    TEST_CHECK_(lines.count == 1, "%d error lines", lines.count);
    TIMING_CHECK(strstr(lines.last, GONE_LINE), "line: %s", lines.last);
    check_nothing_left();
    close_rig(rig);
}


/* The queue says that it stopped, and the system that the device is gone, in
 * either order: that is one failure. If threads are late there may be another
 * sign first, and no notice from a transmit queue: it has played all it had and
 * stopped before, or the source stops it just then. */
TIMED_CASE(test_device_gone_is_one_failure)
{
    static const rig_stream_type_t types[] =
    { RIG_STREAM_TYPE_AUDIO_RX, RIG_STREAM_TYPE_AUDIO_TX };

    for (int i = 0; i < 4; i++)
    {
        rig_stream_type_t type = types[i / 2];
        int queue_first = i % 2;
        rig_stream_t *stream;
        struct error_lines lines;

        TEST_CASE_("type %d, %s first", (int)type,
                   queue_first ? "queue" : "device");
        RIG *rig = open_radio();
        TEST_ASSERT(open_native(rig, type, &stream) == RIG_OK);

        if (type == RIG_STREAM_TYPE_AUDIO_RX)
        {
            check_audio_comes(rig, stream);
        }
        else
        {
            write_audio(rig, stream, 20);
            wait_until_returned(480);
        }

        memset(&lines, 0, sizeof(lines));
        rig_set_debug_callback(capture_errors, &lines);

        if (!queue_first)
        {
            coreaudio_mock_lose_device("radio1", 0);
            coreaudio_mock_device_notices("radio1");
        }

        /* The listener asks whether the queue runs. */
        int asked = coreaudio_mock_count("AudioQueueGetProperty");
        int ran = coreaudio_mock_running("radio1",
                                         type == RIG_STREAM_TYPE_AUDIO_RX);
        coreaudio_mock_remove_device("radio1");
        int64_t end = now_ms() + (ran ? 1000 : 0);

        while (coreaudio_mock_count("AudioQueueGetProperty") == asked
                && now_ms() < end)
        {
            sleep_us(1000);
        }

        TIMING_CHECK(coreaudio_mock_count("AudioQueueGetProperty") > asked,
                     "no notice from the queue, which %s",
                     ran ? "ran" : "did not run");
        int ret = use_until_failure(rig, stream, type);
        TEST_CHECK_(ret == -RIG_EIO, "read or write returns %d", ret);

        if (queue_first)
        {
            coreaudio_mock_device_notices("radio1");
        }

        check_failed(rig, stream, 1);
        /* No callback is running after this. */
        TEST_CHECK(rig_stream_close(rig, stream) == RIG_OK);
        rig_set_debug_callback(NULL, NULL);
        TEST_CHECK_(lines.count == 1, "%d error lines", lines.count);
        TIMING_CHECK((strstr(lines.last, GONE_LINE) != NULL) == !queue_first,
                     "line: %s", lines.last);
        check_nothing_left();
        close_rig(rig);
    }
}


/* Other devices come and go. */
TIMED_CASE(test_other_devices_are_no_failure)
{
    rig_stream_t *rx, *tx;
    struct error_lines lines;
    int last = -1;
    RIG *rig = open_radio();
    TEST_ASSERT(open_native(rig, RIG_STREAM_TYPE_AUDIO_RX, &rx) == RIG_OK);
    TEST_ASSERT(open_native(rig, RIG_STREAM_TYPE_AUDIO_TX, &tx) == RIG_OK);
    memset(&lines, 0, sizeof(lines));
    rig_set_debug_callback(capture_errors, &lines);
    write_frames(rig, tx, 20 * 480);
    TEST_CHECK(read_frames(rig, rx, 2, 480, LONG_MS, &last) == 480);

    int asked = coreaudio_mock_count("AudioObjectGetPropertyData");
    coreaudio_mock_add_device("Other", "other1", 1, 2);
    coreaudio_mock_device_notices(NULL);
    TEST_CHECK(read_frames(rig, rx, 2, 5 * 480, LONG_MS, &last) == 5 * 480);
    coreaudio_mock_remove_device("other1");
    coreaudio_mock_device_notices(NULL);
    TEST_CHECK(read_frames(rig, rx, 2, 5 * 480, LONG_MS, &last) == 5 * 480);
    /* Its own notice, with the device alive */
    coreaudio_mock_device_notices("radio1");
    TEST_CHECK(read_frames(rig, rx, 2, 5 * 480, LONG_MS, &last) == 5 * 480);
    /* Every notice reached both streams. (There are more if the machine was
     * so busy that no audio came for a second.) */
    TEST_CHECK(coreaudio_mock_count("AudioObjectGetPropertyData")
               >= asked + 8);

    TEST_CHECK(rig_stream_drain(rig, tx, LONG_MS) == RIG_OK);
    rig_set_debug_callback(NULL, NULL);
    TEST_CHECK_(lines.count == 0, "%d error lines, the last: %s", lines.count,
                lines.last);
    check_failed(rig, rx, 0);
    check_failed(rig, tx, 0);
    check_no_loss(rig, rx);
    TEST_CHECK(played_equals_written());
    close_rig(rig);
    check_nothing_left();
}


/* check_refused() looks at what a failed open leaves. */
static void test_no_device_listener_left(void)
{
    static const rig_stream_type_t types[] =
    { RIG_STREAM_TYPE_AUDIO_RX, RIG_STREAM_TYPE_AUDIO_TX };
    rig_stream_t *rx, *tx;
    struct error_lines lines;
    RIG *rig = open_radio();

    TEST_ASSERT(open_native(rig, RIG_STREAM_TYPE_AUDIO_RX, &rx) == RIG_OK);
    TEST_CHECK(coreaudio_mock_device_listeners() == 2);
    TEST_ASSERT(open_native(rig, RIG_STREAM_TYPE_AUDIO_TX, &tx) == RIG_OK);
    TEST_CHECK(coreaudio_mock_device_listeners() == 4);
    TEST_CHECK(rig_stream_close(rig, rx) == RIG_OK);
    TEST_CHECK(coreaudio_mock_device_listeners() == 2);
    TEST_CHECK(rig_stream_close(rig, tx) == RIG_OK);
    check_nothing_left();

    /* A stream that failed keeps them until it is closed. */
    for (int i = 0; i < 2; i++)
    {
        TEST_CASE_("type %d", (int)types[i]);
        memset(&lines, 0, sizeof(lines));
        rig_set_debug_callback(capture_errors, &lines);
        TEST_ASSERT(open_native(rig, types[i], &rx) == RIG_OK);
        coreaudio_mock_lose_device("radio1", 0);
        coreaudio_mock_device_notices("radio1");
        check_fails(rig, rx);
        TEST_CHECK(coreaudio_mock_device_listeners() == 2);
        TEST_CHECK(rig_stream_close(rig, rx) == RIG_OK);
        rig_set_debug_callback(NULL, NULL);
        /* Nothing was played, so there is no other sign. */
        TEST_CHECK_(lines.count == 1, "%d error lines", lines.count);
        check_line_has(&lines, GONE_LINE);
        check_nothing_left();
        coreaudio_mock_add_device("Radio", "radio1", 1, 2);
    }

    close_rig(rig);
}


/* The stream opens without a listener that cannot be added, and hears the
 * other one. */
TIMED_CASE(test_device_listener_refused)
{
    for (int i = 0; i < 2; i++)
    {
        rig_stream_t *stream;
        struct error_lines lines;

        TEST_CASE_("listener %d", i);
        RIG *rig = open_radio();
        memset(&lines, 0, sizeof(lines));
        rig_set_debug_callback(capture_errors, &lines);
        coreaudio_mock_fail_after("AudioObjectAddPropertyListener", i, -50);
        int ret = open_native(rig, RIG_STREAM_TYPE_AUDIO_RX, &stream);
        rig_set_debug_callback(NULL, NULL);
        TEST_ASSERT_(ret == RIG_OK, "open returns %d", ret);
        TEST_CHECK_(lines.warnings == 1, "%d warning lines", lines.warnings);
        TEST_CHECK_(lines.count == 0, "%d error lines", lines.count);
        TEST_CHECK(coreaudio_mock_device_listeners() == 1);
        check_audio_comes(rig, stream);

        memset(&lines, 0, sizeof(lines));
        rig_set_debug_callback(capture_errors, &lines);
        coreaudio_mock_lose_device("radio1", 0);
        coreaudio_mock_device_notices("radio1");
        check_fails(rig, stream);
        TEST_CHECK(rig_stream_close(rig, stream) == RIG_OK);
        rig_set_debug_callback(NULL, NULL);
        TEST_CHECK_(lines.count == 1, "%d error lines", lines.count);
        check_line_has(&lines, GONE_LINE);
        check_nothing_left();
        close_rig(rig);
    }
}


static atomic_int notices_end;

static void *notices_thread(void *arg)
{
    (void)arg;

    while (!atomic_load(&notices_end))
    {
        coreaudio_mock_device_notices("radio1");
    }

    return NULL;
}


/* The system calls a listener that was removed, after the stream was closed
 * and freed. An access to it shows under the address sanitizer. Without that,
 * it shows that the listener did not ask about the device. */
static void test_late_device_notice(void)
{
    static const rig_stream_type_t types[] =
    { RIG_STREAM_TYPE_AUDIO_RX, RIG_STREAM_TYPE_AUDIO_TX };
    rig_stream_t *stream;
    struct error_lines lines;
    pthread_t thread;
    RIG *rig = open_radio();

    memset(&lines, 0, sizeof(lines));
    rig_set_debug_callback(capture_errors, &lines);

    for (int i = 0; i < 2; i++)
    {
        TEST_ASSERT(open_native(rig, types[i], &stream) == RIG_OK);
        TEST_CHECK(rig_stream_close(rig, stream) == RIG_OK);
    }

    int asked = coreaudio_mock_count("AudioObjectGetPropertyData");
    TEST_CHECK(coreaudio_mock_late_notices() == 4);
    coreaudio_mock_lose_device("radio1", 0);
    TEST_CHECK(coreaudio_mock_late_notices() == 4);
    TEST_CHECK(coreaudio_mock_count("AudioObjectGetPropertyData") == asked);

    /* The next stream may have the memory of the last one. */
    coreaudio_mock_add_device("Radio", "radio1", 1, 2);
    TEST_ASSERT(open_native(rig, RIG_STREAM_TYPE_AUDIO_RX, &stream) == RIG_OK);
    TEST_CHECK(coreaudio_mock_late_notices() == 4);
    check_failed(rig, stream, 0);
    TEST_CHECK(rig_stream_close(rig, stream) == RIG_OK);

    /* Notices while streams are opened and closed */
    atomic_store(&notices_end, 0);
    TEST_ASSERT(pthread_create(&thread, NULL, notices_thread, NULL) == 0);

    for (int i = 0; i < 20; i++)
    {
        TEST_ASSERT(open_native(rig, types[i % 2], &stream) == RIG_OK);
        check_failed(rig, stream, 0);
        TEST_CHECK(rig_stream_close(rig, stream) == RIG_OK);
    }

    atomic_store(&notices_end, 1);
    pthread_join(thread, NULL);
    rig_set_debug_callback(NULL, NULL);
    TEST_CHECK_(lines.count == 0, "%d error lines, the last: %s", lines.count,
                lines.last);
    check_nothing_left();
    close_rig(rig);
}


/* The source reads whether the device is alive, or has done so: more device
 * properties were read than the count from before. A read that this thread is
 * too late to see in progress counts too. */
static void wait_for_alive_read(int before)
{
    int64_t end = now_ms() + LONG_MS;
    int count;

    while ((count = coreaudio_mock_count("AudioObjectGetPropertyData"))
            == before && now_ms() < end)
    {
        sleep_us(1000);
    }

    TEST_CHECK_(count > before, "%d property reads", count - before);
}


static void *one_notice_thread(void *arg)
{
    (void)arg;
    coreaudio_mock_device_notices("radio1");
    return NULL;
}


/* The stream is closed while a listener is at work on it. */
static void test_close_waits_for_a_device_notice(void)
{
    static const rig_stream_type_t types[] =
    { RIG_STREAM_TYPE_AUDIO_RX, RIG_STREAM_TYPE_AUDIO_TX };

    for (int i = 0; i < 2; i++)
    {
        rig_stream_t *stream;
        struct error_lines lines;
        pthread_t thread;

        TEST_CASE_("type %d", (int)types[i]);
        RIG *rig = open_radio();
        TEST_ASSERT(open_native(rig, types[i], &stream) == RIG_OK);
        memset(&lines, 0, sizeof(lines));
        rig_set_debug_callback(capture_errors, &lines);
        coreaudio_mock_slow_alive(300);
        int before = coreaudio_mock_count("AudioObjectGetPropertyData");
        coreaudio_mock_lose_device("radio1", 0);
        TEST_ASSERT(pthread_create(&thread, NULL, one_notice_thread, NULL)
                    == 0);
        wait_for_alive_read(before);
        TEST_CHECK(rig_stream_close(rig, stream) == RIG_OK);
        TEST_CHECK(coreaudio_mock_alive_reads() == 0);
        pthread_join(thread, NULL);
        rig_set_debug_callback(NULL, NULL);
        /* At most: the close may have begun after the read. */
        TEST_CHECK_(lines.count <= 1, "%d error lines", lines.count);
        check_nothing_left();
        close_rig(rig);
    }
}


/* ------------------------------------------------------------------ */
/* No audio, and no notice                                             */
/* ------------------------------------------------------------------ */

/* As in the source */
#define STALL_MS    1000
#define WATCH_MS    250


static void *silent_unplug_thread(void *arg)
{
    int empty_input = *(int *)arg;

    sleep_us(100 * 1000);
    coreaudio_mock_lose_device("radio1", empty_input);
    return NULL;
}


/* Nobody says that the device is gone. The queue gives no more buffers, or only
 * empty ones. */
TIMED_CASE(test_capture_device_gone_without_notice)
{
    for (int empty = 0; empty < 2; empty++)
    {
        rig_stream_t *stream;
        struct error_lines lines;
        pthread_t thread;

        TEST_CASE_("%s", empty ? "empty buffers" : "no buffers");
        RIG *rig = open_radio();
        TEST_ASSERT(open_native(rig, RIG_STREAM_TYPE_AUDIO_RX, &stream)
                    == RIG_OK);
        check_audio_comes(rig, stream);

        memset(&lines, 0, sizeof(lines));
        rig_set_debug_callback(capture_errors, &lines);
        int64_t start = now_ms();
        TEST_ASSERT(pthread_create(&thread, NULL, silent_unplug_thread, &empty)
                    == 0);
        int ret = use_until_failure(rig, stream, RIG_STREAM_TYPE_AUDIO_RX);
        int64_t took = now_ms() - start - 100;
        pthread_join(thread, NULL);
        TEST_CHECK_(ret == -RIG_EIO, "read returns %d", ret);
        TIMING_CHECK(took < STALL_MS + WATCH_MS + 250, "the failure showed "
                     "%lld ms after the loss", (long long)took);
        check_failed(rig, stream, 1);
        TEST_CHECK(rig_stream_close(rig, stream) == RIG_OK);
        rig_set_debug_callback(NULL, NULL);
        TEST_CHECK_(lines.count == 1, "%d error lines", lines.count);
        check_line_has(&lines, GONE_LINE);
        TEST_CHECK_(strncmp(lines.last, "coreaudio_watch:", 16) == 0,
                    "line: %s", lines.last);
        TIMING_CHECK(lines.stalls == 0, "%d stall warnings", lines.stalls);
        check_nothing_left();
        close_rig(rig);
    }
}


/* The device is there and gives nothing for a while. */
TIMED_CASE(test_capture_stall_is_no_failure)
{
    rig_stream_t *stream;
    struct error_lines lines;
    int last = -1;
    RIG *rig = open_radio();
    TEST_ASSERT(open_native(rig, RIG_STREAM_TYPE_AUDIO_RX, &stream) == RIG_OK);
    memset(&lines, 0, sizeof(lines));
    rig_set_debug_callback(capture_errors, &lines);
    TEST_CHECK(read_frames(rig, stream, 2, 480, LONG_MS, &last) == 480);

    for (int stall = 1; stall <= 2; stall++)
    {
        TEST_CASE_("stall %d", stall);
        /* Long enough for the source to look at it several times */
        coreaudio_mock_stop_input(1);
        sleep_us((STALL_MS + 4 * WATCH_MS) * 1000);
        int stalls = lines.stalls;
        TIMING_CHECK(stalls == stall, "%d stall warnings", stalls);
        check_failed(rig, stream, 0);
        coreaudio_mock_stop_input(0);
        TEST_CHECK(read_frames(rig, stream, 2, 10 * 480, LONG_MS, &last)
                   == 10 * 480);
    }

    check_no_loss(rig, stream);
    TEST_CHECK(rig_stream_close(rig, stream) == RIG_OK);
    rig_set_debug_callback(NULL, NULL);
    TEST_CHECK_(lines.count == 0, "%d error lines, the last: %s", lines.count,
                lines.last);
    close_rig(rig);
}


/* No audio is due in a pause, nor at once after it. */
TIMED_CASE(test_long_pause_is_no_stall)
{
    rig_stream_t *stream;
    struct error_lines lines;
    RIG *rig = open_radio();
    TEST_ASSERT(open_native(rig, RIG_STREAM_TYPE_AUDIO_RX, &stream) == RIG_OK);
    check_audio_comes(rig, stream);
    memset(&lines, 0, sizeof(lines));
    rig_set_debug_callback(capture_errors, &lines);
    TEST_CHECK(rig_stream_pause(rig, stream) == RIG_OK);
    sleep_us((STALL_MS + 2 * WATCH_MS) * 1000);
    TEST_CHECK_(lines.stalls == 0, "%d stall warnings in the pause",
                lines.stalls);

    /* The device takes a while to give audio again, so that the source looks
     * before any has come. */
    coreaudio_mock_stop_input(1);
    TEST_CHECK(rig_stream_resume(rig, stream) == RIG_OK);
    sleep_us(2 * WATCH_MS * 1000);
    int stalls = lines.stalls;
    TIMING_CHECK(stalls == 0, "%d stall warnings after the pause", stalls);
    coreaudio_mock_stop_input(0);
    check_audio_comes(rig, stream);
    check_failed(rig, stream, 0);
    TEST_CHECK(rig_stream_close(rig, stream) == RIG_OK);
    rig_set_debug_callback(NULL, NULL);
    TEST_CHECK_(lines.count == 0, "%d error lines", lines.count);
    close_rig(rig);
}


/* The source finds out for itself while the system's notice comes, or just
 * before on a busy machine. */
static void test_notice_during_the_watch(void)
{
    rig_stream_t *stream;
    struct error_lines lines;
    RIG *rig = open_radio();
    TEST_ASSERT(open_native(rig, RIG_STREAM_TYPE_AUDIO_RX, &stream) == RIG_OK);
    memset(&lines, 0, sizeof(lines));
    rig_set_debug_callback(capture_errors, &lines);
    coreaudio_mock_slow_alive(100);
    int before = coreaudio_mock_count("AudioObjectGetPropertyData");
    coreaudio_mock_lose_device("radio1", 0);
    wait_for_alive_read(before);
    coreaudio_mock_device_notices("radio1");
    check_fails(rig, stream);
    TEST_CHECK(rig_stream_close(rig, stream) == RIG_OK);
    rig_set_debug_callback(NULL, NULL);
    TEST_CHECK_(lines.count == 1, "%d error lines", lines.count);
    check_line_has(&lines, GONE_LINE);
    check_nothing_left();
    close_rig(rig);
}


/* The close does not wait until the watch thread wakes by itself, and waits
 * until it has ended. One that still ran would show under the address
 * sanitizer. */
TIMED_CASE(test_close_ends_the_watch)
{
    rig_stream_t *stream;
    struct error_lines lines;
    RIG *rig = open_radio();

    for (int i = 0; i < 5; i++)
    {
        TEST_ASSERT(open_native(rig, RIG_STREAM_TYPE_AUDIO_RX, &stream)
                    == RIG_OK);
        check_audio_comes(rig, stream);
        int64_t start = now_ms();
        TEST_CHECK(rig_stream_close(rig, stream) == RIG_OK);
        int64_t took = now_ms() - start;
        TIMING_CHECK(took < WATCH_MS / 2, "close took %lld ms",
                     (long long)took);
    }

    /* While it asks for the device */
    memset(&lines, 0, sizeof(lines));
    rig_set_debug_callback(capture_errors, &lines);
    TEST_ASSERT(open_native(rig, RIG_STREAM_TYPE_AUDIO_RX, &stream) == RIG_OK);
    coreaudio_mock_slow_alive(300);
    int before = coreaudio_mock_count("AudioObjectGetPropertyData");
    coreaudio_mock_stop_input(1);
    wait_for_alive_read(before);
    TEST_CHECK(rig_stream_close(rig, stream) == RIG_OK);
    TEST_CHECK(coreaudio_mock_alive_reads() == 0);
    sleep_us(2 * WATCH_MS * 1000);
    rig_set_debug_callback(NULL, NULL);
    TEST_CHECK_(lines.count == 0, "%d error lines", lines.count);
    check_nothing_left();
    close_rig(rig);
}


/* The lines about signs of a lost device, one after the other */
static pthread_mutex_t signs_lock = PTHREAD_MUTEX_INITIALIZER;
static char signs[4096];

static int capture_signs(enum rig_debug_level_e level, rig_ptr_t arg,
                         const char *format, va_list args)
{
    char line[512];

    (void)arg;
    vsnprintf(line, sizeof(line), format, args);

    if (level == RIG_DEBUG_VERBOSE
            && (strncmp(line, "device_notice:", 14) == 0
                || strncmp(line, "coreaudio_running:", 18) == 0
                || strncmp(line, "coreaudio_watch:", 16) == 0))
    {
        pthread_mutex_lock(&signs_lock);
        strncat(signs, line, sizeof(signs) - strlen(signs) - 1);
        pthread_mutex_unlock(&signs_lock);
    }

    return RIG_OK;
}


static int signs_have(const char *text)
{
    pthread_mutex_lock(&signs_lock);
    int found = strstr(signs, text) != NULL;
    pthread_mutex_unlock(&signs_lock);
    return found;
}


/* Each sign leaves a line, also when the stream has failed already. */
TIMED_CASE(test_signs_are_traced)
{
    rig_stream_t *stream;
    RIG *rig = open_radio();

    for (int notices = 0; notices < 2; notices++)
    {
        TEST_ASSERT(open_native(rig, RIG_STREAM_TYPE_AUDIO_RX, &stream)
                    == RIG_OK);
        check_audio_comes(rig, stream);
        signs[0] = '\0';
        rig_set_debug_callback(capture_signs, NULL);
        rig_set_debug(RIG_DEBUG_VERBOSE);

        if (notices)
        {
            int64_t end = now_ms() + LONG_MS;

            coreaudio_mock_device_notices(NULL);
            coreaudio_mock_lose_device("radio1", 0);
            coreaudio_mock_device_notices("radio1");
            coreaudio_mock_remove_device("radio1");

            /* The close would take the notice back. */
            while (!signs_have(": IsRunning 0,") && now_ms() < end)
            {
                sleep_us(1000);
            }
        }
        else
        {
            coreaudio_mock_lose_device("radio1", 0);
            TEST_CHECK(use_until_failure(rig, stream, RIG_STREAM_TYPE_AUDIO_RX)
                       == -RIG_EIO);
        }

        TEST_CHECK(rig_stream_close(rig, stream) == RIG_OK);
        rig_set_debug(RIG_DEBUG_WARN);
        rig_set_debug_callback(NULL, NULL);

        static const char *const wanted[2][4] =
        {
            { ": no audio for ", " ms, device gone\n", NULL },
            {
                ": device list notice, device alive\n",
                ": IsAlive notice, device gone\n",
                ": device list notice, device gone\n",
                ": IsRunning 0, error 0, not our own stop\n"
            },
        };
        const char *at = signs;

        for (int i = 0; i < 4 && wanted[notices][i]; i++)
        {
            const char *found = strstr(at, wanted[notices][i]);
            TEST_CHECK_(found != NULL, "\"%s\" in its place in: %s",
                        wanted[notices][i], signs);
            at = found ? found + strlen(wanted[notices][i]) : at;
        }

        coreaudio_mock_add_device("Radio", "radio1", 1, 2);
    }

    close_rig(rig);
}


TEST_LIST =
{
    { "coreaudio_lookup_by_name", test_lookup_by_name },
    { "coreaudio_lookup_by_identifier", test_lookup_by_identifier },
    { "coreaudio_identifier_before_name", test_identifier_before_name },
    { "coreaudio_direction_filter", test_direction_filter },
    { "coreaudio_ambiguous_name_is_refused", test_ambiguous_name_is_refused },
    { "coreaudio_missing_device_lists_candidates", test_missing_device_lists_candidates },
    { "coreaudio_name_must_be_equal", test_name_must_be_equal },
    { "coreaudio_device_found_at_stream_open", test_device_found_at_stream_open },
    { "coreaudio_open_failure_leaves_nothing", test_open_failure_leaves_nothing },
    { "coreaudio_close_disposes_the_queue", test_close_disposes_the_queue },
    { "coreaudio_capture_runs_at_real_time", test_capture_runs_at_real_time },
    { "coreaudio_capture_time_is_when_taken", test_capture_time_is_when_taken },
    { "coreaudio_capture_pause", test_capture_pause },
    { "coreaudio_capture_lost_audio_is_accounted", test_capture_lost_audio_is_accounted },
    { "coreaudio_capture_time_behind_is_no_loss", test_capture_time_behind_is_no_loss },
    { "coreaudio_capture_blocked_reader_loses_nothing", test_capture_blocked_reader_loses_nothing },
    { "coreaudio_capture_enqueue_refused", test_capture_enqueue_refused },
    { "coreaudio_capture_device_gone", test_capture_device_gone },
    { "coreaudio_capture_start_refused", test_capture_start_refused },
    { "coreaudio_capture_close_is_prompt", test_capture_close_is_prompt },
    { "coreaudio_playback_drain", test_playback_drain },
    { "coreaudio_playback_start_cushion", test_playback_start_cushion },
    { "coreaudio_playback_underrun_once", test_playback_underrun_once },
    { "coreaudio_never_enqueues_into_a_dry_queue", test_never_enqueues_into_a_dry_queue },
    { "coreaudio_late_writer", test_late_writer },
    { "coreaudio_late_tail", test_late_tail },
    { "coreaudio_late_writer_in_a_drain", test_late_writer_in_a_drain },
    { "coreaudio_drain_before_the_last_audio", test_drain_before_the_last_audio },
    { "coreaudio_small_writes", test_small_writes },
    { "coreaudio_plays_only_what_was_written", test_plays_only_what_was_written },
    { "coreaudio_drain_waits_for_the_sound", test_drain_waits_for_the_sound },
    { "coreaudio_quiet_end_reaches_a_stopped_queue", test_quiet_end_reaches_a_stopped_queue },
    { "coreaudio_playback_device_gone", test_playback_device_gone },
    { "coreaudio_playback_start_refused", test_playback_start_refused },
    { "coreaudio_both_directions_on_one_device", test_both_directions_on_one_device },
    { "coreaudio_close_is_prompt", test_close_is_prompt },
    { "coreaudio_playback_close_during_play", test_playback_close_during_play },
    { "coreaudio_capture_device_gone_without_stop", test_capture_device_gone_without_stop },
    { "coreaudio_playback_device_gone_without_stop", test_playback_device_gone_without_stop },
    { "coreaudio_device_gone_is_one_failure", test_device_gone_is_one_failure },
    { "coreaudio_other_devices_are_no_failure", test_other_devices_are_no_failure },
    { "coreaudio_no_device_listener_left", test_no_device_listener_left },
    { "coreaudio_device_listener_refused", test_device_listener_refused },
    { "coreaudio_late_device_notice", test_late_device_notice },
    { "coreaudio_close_waits_for_a_device_notice", test_close_waits_for_a_device_notice },
    { "coreaudio_capture_device_gone_without_notice", test_capture_device_gone_without_notice },
    { "coreaudio_capture_stall_is_no_failure", test_capture_stall_is_no_failure },
    { "coreaudio_long_pause_is_no_stall", test_long_pause_is_no_stall },
    { "coreaudio_notice_during_the_watch", test_notice_during_the_watch },
    { "coreaudio_close_ends_the_watch", test_close_ends_the_watch },
    { "coreaudio_signs_are_traced", test_signs_are_traced },
    { NULL, NULL }
};
