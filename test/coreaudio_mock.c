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

/* Stand-in for CoreAudio's devices and audio queues. Opens no device. */

#include "coreaudio_mock.h"
#include "coreaudio_test_hooks.h"

#include <AudioToolbox/AudioFormat.h>
#include <mach/mach_time.h>
#include <pthread.h>
#include <stddef.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

#define MOCK_MAX_DEVICES    16
#define MOCK_UID_SIZE       256
#define MOCK_FIRST_ID       100     /* AudioObjectID of the first device */
#define MOCK_PREFIX         "coreaudio_test_"
#define MOCK_CALLS          16      /* In coreaudio_test_hooks.h */

#define MOCK_RATE           48000
#define MOCK_START_US       10000   /* How long AudioQueueStart takes */
#define MOCK_DEVICE_NS      10000000LL  /* From there until an output device
                                         * takes the first sample */
#define MOCK_NO_CLOCK_NS    5000000LL   /* From there until the clock can be
                                         * read */
#define MOCK_NOTICE_NS      20000000LL  /* From there to the listener's call */
#define MOCK_SOUND_NS       30000000LL  /* From an output buffer's return until
                                         * its sound is out */
#define MOCK_STOPPED_NS     10000000LL  /* From the last sound to the listener's
                                         * call after an asynchronous stop */
#define MOCK_PERIOD_FRAMES  480
#define MOCK_PERIOD_NS      10000000LL
#define MOCK_MAX_PLAYED     (10 * MOCK_RATE)
#define MOCK_MAX_CHUNKS     8192
#define MOCK_MAX_LISTENERS  128

struct mock_device
{
    const char *name;
    const char *uid;
    int in_channels;
    int out_channels;
    AudioObjectID id;               /* Never given to another device */
};

/* A listener of a device or of the list of devices. It stays here when it has
 * been removed, for coreaudio_mock_late_notices(). */
struct mock_listener
{
    AudioObjectID object;
    AudioObjectPropertyAddress address;
    AudioObjectPropertyListenerProc proc;
    void *user;
    const char *uid;                /* The device's; NULL for the list */
    int removed;
};

/* Listeners to call, in order */
struct mock_notices
{
    int count;
    struct mock_listener listeners[MOCK_MAX_LISTENERS];
};

/* The caller sees the AudioQueueBuffer, which comes first. */
struct mock_buffer
{
    AudioQueueBuffer buffer;
    AudioQueueRef queue;
    struct mock_buffer *next;           /* Of all the queue's buffers */
    struct mock_buffer *next_waiting;
    int waiting;                        /* Enqueued, not yet used */
    int64_t end;                        /* Output: where its place on the
                                         * timeline ends, in frames */
    int late;                           /* Output: enqueued too late */
};

/* What an AudioQueueRef points to. Each queue has a thread from its creation
 * to its disposal, and every callback is made there, but for the listener's in
 * an immediate stop. What does not change after the creation needs no lock;
 * the rest is protected by it. */
struct OpaqueAudioQueue
{
    int is_input;
    AudioQueueInputCallback input_proc;
    AudioQueueOutputCallback output_proc;
    void *user;
    pthread_t thread;

    pthread_cond_t changed;         /* Anything below, for the thread and for
                                     * those who wait for it */
    struct OpaqueAudioQueue *next;  /* Of all queues */
    char uid[MOCK_UID_SIZE];
    struct mock_buffer *buffers;    /* All that were allocated */
    struct mock_buffer *waiting;    /* Enqueued, in order */
    AudioQueuePropertyListenerProc listener;    /* Of IsRunning */
    void *listener_user;
    int running;                    /* What IsRunning reads */
    int paused;
    int stopping;                   /* Inside AudioQueueStop */
    int gone;                       /* Its device was unplugged */
    int64_t notify_ns;              /* The listener is called then; 0 for not */
    int frozen;                     /* The thread does nothing more */
    int empty;                      /* Input: the buffers have no audio */
    int in_callback;
    int quit;
    int64_t due_ns;                 /* Input: the next buffer is full then */
    int64_t held_ns;                /* Input: none is given before this */
    int64_t position;               /* Input: frames since the creation */
    double time_step;               /* Input: its sample times are this far
                                     * from the position */

    /* Output. The buffers lie end to end on a timeline that begins at the
     * start and goes on by the clock, whether there is audio or not. */
    int64_t start_ns;               /* The device takes frame 0 */
    int64_t end;                    /* Of all that was enqueued since then */
    int64_t sound_ns;               /* When its last sound is out */
    int flush;                      /* The thread returns all buffers now, */
    int64_t flush_at;               /* those after this frame unplayed */
    int finishing;                  /* Asked for an asynchronous stop */
    int64_t finish_ns;              /* at this time */
    int stop_pending;               /* ... whose notice has not been given */
    int no_stop_notice;
};

/* Audio that an output device was given in one buffer */
struct mock_chunk
{
    size_t end;                     /* Frames of played[] up to here */
    int64_t sound_ns;               /* When its sound is out */
};

struct mock_call
{
    const char *name;
    int count;
    int64_t last_ms;
};

/* Protects everything below */
static pthread_mutex_t lock = PTHREAD_MUTEX_INITIALIZER;
static struct mock_device devices[MOCK_MAX_DEVICES];
static int device_count;
static AudioObjectID next_id = MOCK_FIRST_ID;
static struct mock_listener listeners[MOCK_MAX_LISTENERS];
static int listener_count;
static struct OpaqueAudioQueue *queues;     /* Created and not disposed */
static char last_uid[2][MOCK_UID_SIZE];     /* Indexed by is_input */
static struct mock_call calls[MOCK_CALLS];
static const char *fault_call;
static OSStatus fault_err;
static int fault_skip;
static unsigned lose_input;
static double step_input_time;
static int hold_input_ms;
static int input_stopped;
static int slow_alive_ms;
static int alive_reads;
static int16_t played[MOCK_MAX_PLAYED];
static struct mock_chunk chunks[MOCK_MAX_CHUNKS];
static int chunk_count;
static size_t dropped_frames;
static size_t returned_frames;
static size_t unplayed_frames;
static size_t frames_at_start;
static size_t enqueued_while_stopping;
static int64_t most_late_ns;


/* The clock of mach_absolute_time(), in nanoseconds */
static int64_t up_ns(void)
{
    return (int64_t)clock_gettime_nsec_np(CLOCK_UPTIME_RAW);
}


/* A wait that was to end at due_ns has ended. Caller holds the lock. */
static void note_lateness(int64_t due_ns)
{
    int64_t late = up_ns() - due_ns;

    most_late_ns = late > most_late_ns ? late : most_late_ns;
}


/* ------------------------------------------------------------------ */
/* Controls                                                            */
/* ------------------------------------------------------------------ */

void coreaudio_mock_reset(void)
{
    pthread_mutex_lock(&lock);
    device_count = 0;

    /* Those that are registered stay. */
    int kept = 0;

    for (int i = 0; i < listener_count; i++)
    {
        if (!listeners[i].removed)
        {
            listeners[kept++] = listeners[i];
        }
    }

    listener_count = kept;
    memset(last_uid, 0, sizeof(last_uid));
    memset(calls, 0, sizeof(calls));
    fault_call = NULL;
    lose_input = 0;
    step_input_time = 0;
    hold_input_ms = 0;
    input_stopped = 0;
    slow_alive_ms = 0;
    chunk_count = 0;
    dropped_frames = 0;
    returned_frames = 0;
    unplayed_frames = 0;
    frames_at_start = 0;
    enqueued_while_stopping = 0;
    pthread_mutex_unlock(&lock);
}


void coreaudio_mock_add_device(const char *name, const char *uid,
                               int in_channels, int out_channels)
{
    pthread_mutex_lock(&lock);

    if (device_count == MOCK_MAX_DEVICES)
    {
        abort();
    }

    struct mock_device *device = &devices[device_count++];
    device->name = name;
    device->uid = uid;
    device->in_channels = in_channels;
    device->out_channels = out_channels;
    device->id = next_id++;
    pthread_mutex_unlock(&lock);
}


/* Take the device out of the list. Caller holds the lock. */
static void forget_device(const char *uid)
{
    for (int i = 0; i < device_count; i++)
    {
        if (strcmp(devices[i].uid, uid) == 0)
        {
            device_count--;
            memmove(&devices[i], &devices[i + 1],
                    (size_t)(device_count - i) * sizeof(devices[0]));
            break;
        }
    }
}


void coreaudio_mock_remove_device(const char *uid)
{
    pthread_mutex_lock(&lock);
    forget_device(uid);

    for (struct OpaqueAudioQueue *q = queues; q; q = q->next)
    {
        if (strcmp(q->uid, uid) == 0)
        {
            q->gone = 1;
            q->frozen = 0;
            q->notify_ns = q->running ? up_ns() : 0;
            q->running = 0;
            q->finishing = 0;
            q->stop_pending = 0;
            pthread_cond_broadcast(&q->changed);
        }
    }

    pthread_mutex_unlock(&lock);
}


void coreaudio_mock_freeze(const char *uid)
{
    pthread_mutex_lock(&lock);

    for (struct OpaqueAudioQueue *q = queues; q; q = q->next)
    {
        q->frozen |= strcmp(q->uid, uid) == 0;
    }

    pthread_mutex_unlock(&lock);
}


void coreaudio_mock_no_stop_notice(const char *uid)
{
    pthread_mutex_lock(&lock);

    for (struct OpaqueAudioQueue *q = queues; q; q = q->next)
    {
        q->no_stop_notice |= strcmp(q->uid, uid) == 0;
    }

    pthread_mutex_unlock(&lock);
}


void coreaudio_mock_stop_input(int stopped)
{
    pthread_mutex_lock(&lock);
    input_stopped = stopped;

    for (struct OpaqueAudioQueue *q = queues; q; q = q->next)
    {
        if (q->is_input && !stopped)
        {
            q->due_ns = up_ns() + MOCK_PERIOD_NS;
        }

        pthread_cond_broadcast(&q->changed);
    }

    pthread_mutex_unlock(&lock);
}


void coreaudio_mock_lose_device(const char *uid, int empty_input)
{
    pthread_mutex_lock(&lock);
    forget_device(uid);

    for (struct OpaqueAudioQueue *q = queues; q; q = q->next)
    {
        if (strcmp(q->uid, uid) == 0)
        {
            q->empty = q->is_input && empty_input;
            q->frozen = !q->empty;
        }
    }

    pthread_mutex_unlock(&lock);
}


static void *notice_thread(void *arg)
{
    const struct mock_notices *notices = arg;

    for (int i = 0; i < notices->count; i++)
    {
        const struct mock_listener *l = &notices->listeners[i];

        l->proc(l->object, 1, &l->address, l->user);
    }

    return NULL;
}


/* Without the lock: a listener may be removed, and what it was given freed,
 * before it is called. */
static void call_listeners(struct mock_notices *notices)
{
    pthread_t thread;

    if (pthread_create(&thread, NULL, notice_thread, notices) != 0)
    {
        abort();
    }

    pthread_join(thread, NULL);
}


void coreaudio_mock_device_notices(const char *uid)
{
    struct mock_notices notices = { 0 };

    pthread_mutex_lock(&lock);

    for (int list = uid ? 0 : 1; list < 2; list++)
    {
        for (int i = 0; i < listener_count; i++)
        {
            const struct mock_listener *l = &listeners[i];

            if (!l->removed
                    && (list ? !l->uid : l->uid && strcmp(l->uid, uid) == 0))
            {
                notices.listeners[notices.count++] = *l;
            }
        }
    }

    pthread_mutex_unlock(&lock);
    call_listeners(&notices);
}


int coreaudio_mock_late_notices(void)
{
    struct mock_notices notices = { 0 };

    pthread_mutex_lock(&lock);

    for (int i = 0; i < listener_count; i++)
    {
        if (listeners[i].removed)
        {
            notices.listeners[notices.count++] = listeners[i];
        }
    }

    pthread_mutex_unlock(&lock);
    call_listeners(&notices);
    return notices.count;
}


void coreaudio_mock_slow_alive(int ms)
{
    pthread_mutex_lock(&lock);
    slow_alive_ms = ms;
    pthread_mutex_unlock(&lock);
}


int coreaudio_mock_alive_reads(void)
{
    pthread_mutex_lock(&lock);
    int count = alive_reads;
    pthread_mutex_unlock(&lock);
    return count;
}


int coreaudio_mock_device_listeners(void)
{
    int count = 0;

    pthread_mutex_lock(&lock);

    for (int i = 0; i < listener_count; i++)
    {
        count += !listeners[i].removed;
    }

    pthread_mutex_unlock(&lock);
    return count;
}


int coreaudio_mock_running(const char *uid, int is_input)
{
    int running = 0;

    pthread_mutex_lock(&lock);

    for (struct OpaqueAudioQueue *q = queues; q; q = q->next)
    {
        running |= q->running && q->is_input == (is_input != 0)
                   && strcmp(q->uid, uid) == 0;
    }

    pthread_mutex_unlock(&lock);
    return running;
}


size_t coreaudio_mock_played(int16_t *out, size_t max)
{
    int64_t now = up_ns();
    size_t frames = 0;

    pthread_mutex_lock(&lock);

    for (int i = 0; i < chunk_count && chunks[i].sound_ns <= now; i++)
    {
        frames = chunks[i].end;
    }

    frames = frames < max ? frames : max;

    if (out)
    {
        memcpy(out, played, frames * sizeof(*out));
    }

    pthread_mutex_unlock(&lock);
    return frames;
}


size_t coreaudio_mock_played_frames(void)
{
    return coreaudio_mock_played(NULL, MOCK_MAX_PLAYED);
}


size_t coreaudio_mock_dropped_frames(void)
{
    pthread_mutex_lock(&lock);
    size_t frames = dropped_frames;
    pthread_mutex_unlock(&lock);
    return frames;
}


size_t coreaudio_mock_returned_frames(void)
{
    pthread_mutex_lock(&lock);
    size_t frames = returned_frames;
    pthread_mutex_unlock(&lock);
    return frames;
}


size_t coreaudio_mock_unplayed_frames(void)
{
    pthread_mutex_lock(&lock);
    size_t frames = unplayed_frames;
    pthread_mutex_unlock(&lock);
    return frames;
}


size_t coreaudio_mock_frames_at_start(void)
{
    pthread_mutex_lock(&lock);
    size_t frames = frames_at_start;
    pthread_mutex_unlock(&lock);
    return frames;
}


int coreaudio_mock_stop_pending(const char *uid)
{
    int pending = 0;

    pthread_mutex_lock(&lock);

    for (struct OpaqueAudioQueue *q = queues; q; q = q->next)
    {
        pending |= q->stop_pending && strcmp(q->uid, uid) == 0;
    }

    pthread_mutex_unlock(&lock);
    return pending;
}


size_t coreaudio_mock_enqueued_while_stopping(void)
{
    pthread_mutex_lock(&lock);
    size_t count = enqueued_while_stopping;
    pthread_mutex_unlock(&lock);
    return count;
}


int64_t coreaudio_mock_take_lateness(void)
{
    pthread_mutex_lock(&lock);
    int64_t late = most_late_ns;
    most_late_ns = 0;
    pthread_mutex_unlock(&lock);
    return late;
}


int coreaudio_mock_live_queues(void)
{
    int count = 0;

    pthread_mutex_lock(&lock);

    for (struct OpaqueAudioQueue *q = queues; q; q = q->next)
    {
        count++;
    }

    pthread_mutex_unlock(&lock);
    return count;
}


const char *coreaudio_mock_last_uid(int is_input)
{
    static char copy[MOCK_UID_SIZE];    /* The test's own thread's */

    pthread_mutex_lock(&lock);
    memcpy(copy, last_uid[is_input != 0], sizeof(copy));
    pthread_mutex_unlock(&lock);
    return copy;
}


void coreaudio_mock_fail_after(const char *call, int skip, OSStatus err)
{
    pthread_mutex_lock(&lock);
    fault_call = call;
    fault_err = err;
    fault_skip = skip;
    pthread_mutex_unlock(&lock);
}


void coreaudio_mock_fail_next(const char *call, OSStatus err)
{
    coreaudio_mock_fail_after(call, 0, err);
}


void coreaudio_mock_lose_input(unsigned frames)
{
    pthread_mutex_lock(&lock);
    lose_input = frames;
    pthread_mutex_unlock(&lock);
}


void coreaudio_mock_step_input_time(double frames)
{
    pthread_mutex_lock(&lock);
    step_input_time = frames;
    pthread_mutex_unlock(&lock);
}


void coreaudio_mock_hold_input(int ms)
{
    pthread_mutex_lock(&lock);
    hold_input_ms = ms;
    pthread_mutex_unlock(&lock);
}


/* The record of the calls of that name. Caller holds the lock. */
static struct mock_call *find_call(const char *name)
{
    for (int i = 0; i < MOCK_CALLS; i++)
    {
        if (!calls[i].name)
        {
            calls[i].name = name;
            calls[i].last_ms = -1;
        }

        if (strcmp(calls[i].name, name) == 0)
        {
            return &calls[i];
        }
    }

    abort();    /* A name that is none of them */
}


int coreaudio_mock_count(const char *call)
{
    pthread_mutex_lock(&lock);
    int count = find_call(call)->count;
    pthread_mutex_unlock(&lock);
    return count;
}


int64_t coreaudio_mock_last_call_ms(const char *call)
{
    pthread_mutex_lock(&lock);
    int64_t ms = find_call(call)->last_ms;
    pthread_mutex_unlock(&lock);
    return ms;
}


/* Notes the call. Returns the error the test wants from it, once. function is
 * __func__. */
static OSStatus enter_call(const char *function)
{
    const char *name = function + strlen(MOCK_PREFIX);
    struct timespec ts;
    OSStatus err = noErr;

    clock_gettime(CLOCK_MONOTONIC, &ts);
    pthread_mutex_lock(&lock);

    struct mock_call *call = find_call(name);
    call->count++;
    call->last_ms = (int64_t)ts.tv_sec * 1000 + ts.tv_nsec / 1000000;

    if (fault_call && strcmp(name, fault_call) == 0 && fault_skip-- == 0)
    {
        err = fault_err;
        fault_call = NULL;
    }

    pthread_mutex_unlock(&lock);
    return err;
}


/* ------------------------------------------------------------------ */
/* Devices                                                             */
/* ------------------------------------------------------------------ */

/* NULL for a device that is not there. Caller holds the lock. */
static const struct mock_device *device_with_id(AudioObjectID id)
{
    for (int i = 0; i < device_count; i++)
    {
        if (devices[i].id == id)
        {
            return &devices[i];
        }
    }

    return NULL;
}


/* The one read of a property: its size, and its data when data is not NULL */
static OSStatus get_property(AudioObjectID object,
                             const AudioObjectPropertyAddress *address,
                             UInt32 *size, void *data)
{
    UInt32 room = data ? *size : 0;

    if (object == kAudioObjectSystemObject)
    {
        if (address->mSelector != kAudioHardwarePropertyDevices)
        {
            return kAudioHardwareUnknownPropertyError;
        }

        *size = (UInt32)device_count * (UInt32)sizeof(AudioObjectID);

        for (UInt32 i = 0; data && i < *size / sizeof(AudioObjectID); i++)
        {
            if ((i + 1) * sizeof(AudioObjectID) > room)
            {
                *size = i * (UInt32)sizeof(AudioObjectID);
                break;
            }

            ((AudioObjectID *)data)[i] = devices[i].id;
        }

        return noErr;
    }

    const struct mock_device *device = device_with_id(object);

    if (!device)
    {
        return kAudioHardwareBadObjectError;
    }

    switch (address->mSelector)
    {
    case kAudioObjectPropertyName:
    case kAudioDevicePropertyDeviceUID:
        *size = sizeof(CFStringRef);

        if (data)
        {
            if (room < *size)
            {
                return kAudioHardwareBadPropertySizeError;
            }

            /* The caller releases it. */
            *(CFStringRef *)data = CFStringCreateWithCString(NULL,
                                   address->mSelector == kAudioObjectPropertyName
                                   ? device->name : device->uid,
                                   kCFStringEncodingUTF8);
        }

        return noErr;

    case kAudioDevicePropertyDeviceIsAlive:
        *size = sizeof(UInt32);

        if (data)
        {
            if (room < *size)
            {
                return kAudioHardwareBadPropertySizeError;
            }

            *(UInt32 *)data = 1;
        }

        return noErr;

    case kAudioDevicePropertyStreamConfiguration:
    {
        int channels = address->mScope == kAudioObjectPropertyScopeInput
                       ? device->in_channels
                       : address->mScope == kAudioObjectPropertyScopeOutput
                       ? device->out_channels : 0;

        *size = (UInt32)(offsetof(AudioBufferList, mBuffers)
                         + (channels ? sizeof(AudioBuffer) : 0));

        if (data)
        {
            if (room < *size)
            {
                return kAudioHardwareBadPropertySizeError;
            }

            AudioBufferList *list = data;
            list->mNumberBuffers = channels ? 1 : 0;

            if (channels)
            {
                list->mBuffers[0].mNumberChannels = (UInt32)channels;
                list->mBuffers[0].mDataByteSize = 0;
                list->mBuffers[0].mData = NULL;
            }
        }

        return noErr;
    }

    default:
        return kAudioHardwareUnknownPropertyError;
    }
}


OSStatus coreaudio_test_AudioObjectGetPropertyDataSize(
    AudioObjectID object, const AudioObjectPropertyAddress *address,
    UInt32 qualifier_size, const void *qualifier, UInt32 *size)
{
    OSStatus err = enter_call(__func__);

    (void)qualifier_size;
    (void)qualifier;

    if (err == noErr)
    {
        pthread_mutex_lock(&lock);
        err = get_property(object, address, size, NULL);
        pthread_mutex_unlock(&lock);
    }

    return err;
}


OSStatus coreaudio_test_AudioObjectGetPropertyData(
    AudioObjectID object, const AudioObjectPropertyAddress *address,
    UInt32 qualifier_size, const void *qualifier, UInt32 *size, void *data)
{
    OSStatus err = enter_call(__func__);

    (void)qualifier_size;
    (void)qualifier;

    if (err == noErr)
    {
        int is_alive = address->mSelector == kAudioDevicePropertyDeviceIsAlive;

        pthread_mutex_lock(&lock);

        if (is_alive && slow_alive_ms)
        {
            useconds_t us = (useconds_t)slow_alive_ms * 1000;

            alive_reads++;
            pthread_mutex_unlock(&lock);
            usleep(us);
            pthread_mutex_lock(&lock);
            alive_reads--;
        }

        err = get_property(object, address, size, data);
        pthread_mutex_unlock(&lock);
    }

    return err;
}


/* Takes the two listeners the source has: for a device's being alive, and for
 * the list of devices. */
OSStatus coreaudio_test_AudioObjectAddPropertyListener(
    AudioObjectID object, const AudioObjectPropertyAddress *address,
    AudioObjectPropertyListenerProc proc, void *user)
{
    OSStatus err = enter_call(__func__);
    int is_list = object == kAudioObjectSystemObject;

    if (err != noErr)
    {
        return err;
    }

    if (address->mSelector != (is_list ? kAudioHardwarePropertyDevices
                               : kAudioDevicePropertyDeviceIsAlive)
            || address->mScope != kAudioObjectPropertyScopeGlobal
            || address->mElement != 0)
    {
        return kAudioHardwareUnknownPropertyError;
    }

    pthread_mutex_lock(&lock);
    const struct mock_device *device = device_with_id(object);

    if (!is_list && !device)
    {
        err = kAudioHardwareBadObjectError;
    }
    else if (listener_count == MOCK_MAX_LISTENERS)
    {
        abort();
    }
    else
    {
        struct mock_listener *l = &listeners[listener_count++];
        l->object = object;
        l->address = *address;
        l->proc = proc;
        l->user = user;
        l->uid = is_list ? NULL : device->uid;
        l->removed = 0;
    }

    pthread_mutex_unlock(&lock);
    return err;
}


/* Does not wait for a listener that is running. For a device that is no longer
 * there the listener is removed too, but this returns an error. */
OSStatus coreaudio_test_AudioObjectRemovePropertyListener(
    AudioObjectID object, const AudioObjectPropertyAddress *address,
    AudioObjectPropertyListenerProc proc, void *user)
{
    OSStatus err = enter_call(__func__);

    if (err != noErr)
    {
        return err;
    }

    pthread_mutex_lock(&lock);
    struct mock_listener *found = NULL;

    for (int i = 0; i < listener_count; i++)
    {
        struct mock_listener *l = &listeners[i];

        if (!l->removed && l->object == object && l->proc == proc
                && l->user == user
                && memcmp(&l->address, address, sizeof(*address)) == 0)
        {
            found = l;
        }
    }

    if (!found)
    {
        abort();
    }

    found->removed = 1;

    if (object != kAudioObjectSystemObject && !device_with_id(object))
    {
        err = kAudioHardwareBadObjectError;
    }

    pthread_mutex_unlock(&lock);
    return err;
}


/* ------------------------------------------------------------------ */
/* Queues                                                              */
/* ------------------------------------------------------------------ */

static uint64_t ns_to_host_time(int64_t ns)
{
    mach_timebase_info_data_t base;

    mach_timebase_info(&base);
    return (uint64_t)ns * base.denom / base.numer;
}


static void free_queue(struct OpaqueAudioQueue *q)
{
    while (q->buffers)
    {
        struct mock_buffer *b = q->buffers;
        q->buffers = b->next;
        free(b->buffer.mAudioData);
        free(b);
    }

    pthread_cond_destroy(&q->changed);
    free(q);
}


/* Caller holds the lock. */
static struct mock_buffer *take_waiting(struct OpaqueAudioQueue *q)
{
    struct mock_buffer *b = q->waiting;

    q->waiting = b->next_waiting;
    b->next_waiting = NULL;
    b->waiting = 0;
    return b;
}


/* Fill the first waiting buffer and give it to the callback. Sample n of the
 * queue has the value n & 0x7fff. Caller holds the lock, which is released
 * for the callback. */
static void deliver_input(struct OpaqueAudioQueue *q)
{
    struct mock_buffer *b = take_waiting(q);
    int16_t *samples = b->buffer.mAudioData;
    AudioTimeStamp start = { 0 };

    q->position += lose_input;
    lose_input = 0;
    q->time_step += step_input_time;
    step_input_time = 0;

    for (int i = 0; i < MOCK_PERIOD_FRAMES; i++)
    {
        samples[i] = (int16_t)((q->position + i) & 0x7fff);
    }

    UInt32 frames = q->empty ? 0 : MOCK_PERIOD_FRAMES;

    b->buffer.mAudioDataByteSize = frames * (UInt32)sizeof(*samples);
    start.mSampleTime = (Float64)q->position + q->time_step;
    start.mHostTime = ns_to_host_time(q->due_ns - MOCK_PERIOD_NS);
    start.mFlags = kAudioTimeStampSampleHostTimeValid;
    q->position += frames;
    q->due_ns += MOCK_PERIOD_NS;

    q->in_callback = 1;
    pthread_mutex_unlock(&lock);
    q->input_proc(q->user, q, &b->buffer, &start, frames, NULL);
    pthread_mutex_lock(&lock);
    q->in_callback = 0;
    pthread_cond_broadcast(&q->changed);
}


/* The queue's time in frames since its start. Caller holds the lock. */
static int64_t output_position(const struct OpaqueAudioQueue *q)
{
    return (up_ns() - q->start_ns) * MOCK_RATE / 1000000000LL;
}


/* When the first waiting buffer comes back: at the end of its place, or at
 * once if it was too late or the queue is being stopped. Caller holds the
 * lock. */
static int64_t output_due_ns(const struct OpaqueAudioQueue *q)
{
    return q->flush || q->waiting->late
           ? 0 : q->start_ns + q->waiting->end * 1000000000LL / MOCK_RATE;
}


/* Give the first waiting buffer back. Its sound, if it has one, can no longer
 * be stopped and is out a little later. Caller holds the lock, which is
 * released for the callback. */
static void return_output(struct OpaqueAudioQueue *q)
{
    struct mock_buffer *b = take_waiting(q);
    size_t frames = b->buffer.mAudioDataByteSize / sizeof(*played);
    int was_played = 0;

    if (b->late)
    {
        dropped_frames += frames;
    }
    else if (!q->flush || b->end <= q->flush_at)
    {
        was_played = 1;
        size_t before = chunk_count ? chunks[chunk_count - 1].end : 0;

        if (before + frames > MOCK_MAX_PLAYED
                || chunk_count == MOCK_MAX_CHUNKS)
        {
            abort();
        }

        q->sound_ns = up_ns() + MOCK_SOUND_NS;
        memcpy(played + before, b->buffer.mAudioData,
               frames * sizeof(*played));
        chunks[chunk_count].end = before + frames;
        chunks[chunk_count++].sound_ns = q->sound_ns;
    }
    else
    {
        unplayed_frames += frames;
    }

    q->in_callback = 1;
    pthread_mutex_unlock(&lock);
    q->output_proc(q->user, q, &b->buffer);
    pthread_mutex_lock(&lock);
    q->in_callback = 0;
    returned_frames += was_played ? frames : 0;
    pthread_cond_broadcast(&q->changed);
}


/* As deliver_input(), for the listener */
static void call_listener(struct OpaqueAudioQueue *q)
{
    AudioQueuePropertyListenerProc proc = q->listener;
    void *user = q->listener_user;

    q->notify_ns = 0;
    q->stop_pending = q->stop_pending && q->running;

    if (proc)
    {
        q->in_callback = 1;
        pthread_mutex_unlock(&lock);
        proc(user, q, kAudioQueueProperty_IsRunning);
        pthread_mutex_lock(&lock);
        q->in_callback = 0;
        pthread_cond_broadcast(&q->changed);
    }
}


/* The end of an asynchronous stop: all is played and out. Caller holds the
 * lock. */
static void finish_stop(struct OpaqueAudioQueue *q)
{
    q->finishing = 0;
    q->running = 0;
    q->end = 0;
    q->notify_ns = q->no_stop_notice ? 0 : up_ns();
    q->stop_pending = q->stop_pending && !q->no_stop_notice;
}


static int64_t finished_ns(const struct OpaqueAudioQueue *q)
{
    return (q->sound_ns > q->finish_ns ? q->sound_ns : q->finish_ns)
           + MOCK_STOPPED_NS;
}


/* An input queue gives one buffer each period, by the clock. While no buffer
 * waits, or while the callback blocks, due_ns stays behind, and what it holds
 * comes later in a burst. An output queue gives each buffer back when it has
 * been played. */
static void *queue_thread(void *arg)
{
    struct OpaqueAudioQueue *q = arg;

    pthread_mutex_lock(&lock);

    while (!q->quit)
    {
        /* The first thing to do, and when; 0 for at once */
        void (*step)(struct OpaqueAudioQueue *) = NULL;
        int64_t at = INT64_MAX;

        if (q->frozen)
        {
            /* Nothing more */
        }
        else if (q->flush && !q->waiting)
        {
            q->flush = 0;
            pthread_cond_broadcast(&q->changed);
            continue;
        }
        else if (q->is_input && q->running && !q->paused
                 && !input_stopped && q->waiting)
        {
            step = deliver_input;
            at = q->due_ns > q->held_ns ? q->due_ns : q->held_ns;
        }
        else if (!q->is_input && (q->running || q->flush) && q->waiting)
        {
            step = return_output;
            at = output_due_ns(q);
        }
        else if (q->finishing)
        {
            step = finish_stop;
            at = finished_ns(q);
        }

        if (!q->frozen && q->notify_ns && q->notify_ns <= at)
        {
            step = call_listener;
            at = q->notify_ns;
        }

        int64_t left = at - up_ns();

        if (!step)
        {
            pthread_cond_wait(&q->changed, &lock);
        }
        else if (left > 0)
        {
            struct timespec ts = { (time_t)(left / 1000000000LL),
                       (long)(left % 1000000000LL)
            };

            pthread_cond_timedwait_relative_np(&q->changed, &lock, &ts);
            /* Only the wait counts: a callback that takes long is the
             * source's doing, not the machine's. */
            note_lateness(at);
        }
        else
        {
            step(q);
        }
    }

    pthread_mutex_unlock(&lock);
    return NULL;
}


/* Takes the one format the source has, and callbacks on the queue's own
 * thread. One of the two callbacks is set; that tells the direction. */
static OSStatus new_queue(const AudioStreamBasicDescription *format,
                          CFRunLoopRef run_loop, void *user,
                          AudioQueueInputCallback input_proc,
                          AudioQueueOutputCallback output_proc,
                          AudioQueueRef *queue)
{
    if (format->mSampleRate != 48000
            || format->mFormatID != kAudioFormatLinearPCM
            || format->mFormatFlags != (kLinearPCMFormatFlagIsSignedInteger
                                        | kLinearPCMFormatFlagIsPacked)
            || format->mBitsPerChannel != 16 || format->mChannelsPerFrame != 1
            || format->mBytesPerFrame != 2 || format->mFramesPerPacket != 1
            || format->mBytesPerPacket != 2)
    {
        return kAudioFormatUnsupportedDataFormatError;
    }

    if (run_loop)
    {
        return kAudio_ParamError;
    }

    struct OpaqueAudioQueue *q = calloc(1, sizeof(*q));

    if (!q)
    {
        return kAudio_MemFullError;
    }

    q->is_input = input_proc != NULL;
    q->input_proc = input_proc;
    q->output_proc = output_proc;
    q->user = user;
    pthread_cond_init(&q->changed, NULL);

    pthread_mutex_lock(&lock);

    if (pthread_create(&q->thread, NULL, queue_thread, q) != 0)
    {
        pthread_mutex_unlock(&lock);
        free_queue(q);
        return kAudio_MemFullError;
    }

    q->next = queues;
    queues = q;
    pthread_mutex_unlock(&lock);
    *queue = q;
    return noErr;
}


OSStatus coreaudio_test_AudioQueueNewInput(
    const AudioStreamBasicDescription *format, AudioQueueInputCallback proc,
    void *user, CFRunLoopRef run_loop, CFStringRef run_loop_mode, UInt32 flags,
    AudioQueueRef *queue)
{
    OSStatus err = enter_call(__func__);

    (void)run_loop_mode;
    (void)flags;

    return err != noErr
           ? err : new_queue(format, run_loop, user, proc, NULL, queue);
}


OSStatus coreaudio_test_AudioQueueNewOutput(
    const AudioStreamBasicDescription *format, AudioQueueOutputCallback proc,
    void *user, CFRunLoopRef run_loop, CFStringRef run_loop_mode, UInt32 flags,
    AudioQueueRef *queue)
{
    OSStatus err = enter_call(__func__);

    (void)run_loop_mode;
    (void)flags;

    return err != noErr
           ? err : new_queue(format, run_loop, user, NULL, proc, queue);
}


/* As the real one, this takes an identifier that no device has. */
OSStatus coreaudio_test_AudioQueueSetProperty(
    AudioQueueRef queue, AudioQueuePropertyID id, const void *data,
    UInt32 size)
{
    OSStatus err = enter_call(__func__);
    char uid[MOCK_UID_SIZE] = "";

    if (err != noErr)
    {
        return err;
    }

    if (id != kAudioQueueProperty_CurrentDevice)
    {
        return kAudioQueueErr_InvalidProperty;
    }

    if (size != sizeof(CFStringRef))
    {
        return kAudioQueueErr_InvalidPropertySize;
    }

    if (!CFStringGetCString(*(const CFStringRef *)data, uid, sizeof(uid),
                            kCFStringEncodingUTF8))
    {
        return kAudioQueueErr_InvalidPropertyValue;
    }

    pthread_mutex_lock(&lock);
    memcpy(queue->uid, uid, sizeof(uid));
    memcpy(last_uid[queue->is_input], uid, sizeof(uid));
    pthread_mutex_unlock(&lock);
    return noErr;
}


OSStatus coreaudio_test_AudioQueueGetProperty(
    AudioQueueRef queue, AudioQueuePropertyID id, void *data, UInt32 *size)
{
    OSStatus err = enter_call(__func__);

    if (err != noErr)
    {
        return err;
    }

    if (id != kAudioQueueProperty_IsRunning)
    {
        return kAudioQueueErr_InvalidProperty;
    }

    if (*size != sizeof(UInt32))
    {
        return kAudioQueueErr_InvalidPropertySize;
    }

    pthread_mutex_lock(&lock);
    *(UInt32 *)data = (UInt32)queue->running;
    pthread_mutex_unlock(&lock);
    return noErr;
}


/* One listener for each queue */
OSStatus coreaudio_test_AudioQueueAddPropertyListener(
    AudioQueueRef queue, AudioQueuePropertyID id,
    AudioQueuePropertyListenerProc proc, void *user)
{
    OSStatus err = enter_call(__func__);

    if (err != noErr)
    {
        return err;
    }

    if (id != kAudioQueueProperty_IsRunning)
    {
        return kAudioQueueErr_InvalidProperty;
    }

    pthread_mutex_lock(&lock);

    if (queue->listener)
    {
        abort();
    }

    queue->listener = proc;
    queue->listener_user = user;
    pthread_mutex_unlock(&lock);
    return noErr;
}


OSStatus coreaudio_test_AudioQueueAllocateBuffer(
    AudioQueueRef queue, UInt32 size, AudioQueueBufferRef *buffer)
{
    OSStatus err = enter_call(__func__);

    if (err != noErr)
    {
        return err;
    }

    struct mock_buffer *b = calloc(1, sizeof(*b));
    void *data = calloc(1, size);

    if (!b || !data)
    {
        free(b);
        free(data);
        return kAudio_MemFullError;
    }

    /* Capacity and data are const members. */
    AudioQueueBuffer init = { .mAudioDataBytesCapacity = size,
                              .mAudioData = data
                            };
    memcpy(&b->buffer, &init, sizeof(init));
    b->queue = queue;

    pthread_mutex_lock(&lock);
    b->next = queue->buffers;
    queue->buffers = b;
    pthread_mutex_unlock(&lock);
    *buffer = &b->buffer;
    return noErr;
}


/* An input buffer has to have room for a period. A stopped queue keeps what it
 * is given until it is started. */
OSStatus coreaudio_test_AudioQueueEnqueueBuffer(
    AudioQueueRef queue, AudioQueueBufferRef buffer, UInt32 descriptions,
    const AudioStreamPacketDescription *description)
{
    OSStatus err = enter_call(__func__);
    struct mock_buffer *b = (struct mock_buffer *)buffer;

    (void)descriptions;
    (void)description;

    if (err != noErr)
    {
        return err;
    }

    pthread_mutex_lock(&lock);

    enqueued_while_stopping += queue->finishing != 0;

    if (queue->gone)
    {
        err = kAudioQueueErr_InvalidDevice;
    }
    else if (queue->stopping)
    {
        err = kAudioQueueErr_EnqueueDuringReset;
    }
    else if (b->waiting)
    {
        err = kAudioQueueErr_BufferEnqueuedTwice;
    }
    else if (b->queue != queue
             || (queue->is_input && buffer->mAudioDataBytesCapacity
                 < MOCK_PERIOD_FRAMES * sizeof(int16_t)))
    {
        err = kAudioQueueErr_InvalidBuffer;
    }
    else
    {
        struct mock_buffer **end = &queue->waiting;

        while (*end)
        {
            end = &(*end)->next_waiting;
        }

        *end = b;
        b->waiting = 1;

        if (!queue->is_input)
        {
            /* A running queue whose time has passed all it had drops the
             * buffer, without an error. Its place on the timeline is taken
             * all the same. */
            b->late = queue->running && output_position(queue) >= queue->end;
            queue->end += buffer->mAudioDataByteSize
                          / (UInt32)sizeof(int16_t);
            b->end = queue->end;
        }

        pthread_cond_broadcast(&queue->changed);
    }

    pthread_mutex_unlock(&lock);
    return err;
}


/* Refuses an identifier that no device has, as the real one does. A paused
 * queue goes on. */
OSStatus coreaudio_test_AudioQueueStart(
    AudioQueueRef queue, const AudioTimeStamp *start_time)
{
    OSStatus err = enter_call(__func__);
    int found = 0;

    if (err != noErr)
    {
        return err;
    }

    if (start_time)
    {
        return kAudio_ParamError;
    }

    int64_t awake_ns = up_ns() + MOCK_START_US * 1000LL;
    usleep(MOCK_START_US);
    pthread_mutex_lock(&lock);
    note_lateness(awake_ns);

    for (int i = 0; i < device_count; i++)
    {
        found |= strcmp(devices[i].uid, queue->uid) == 0;
    }

    if (queue->gone || !found)
    {
        err = kAudioQueueErr_InvalidDevice;
    }
    else if (!queue->running || queue->paused)
    {
        int64_t now = up_ns();

        if (queue->is_input)
        {
            queue->held_ns = now + hold_input_ms * 1000000LL;
            hold_input_ms = 0;
        }
        else
        {
            frames_at_start = 0;

            for (struct mock_buffer *b = queue->waiting; b; b = b->next_waiting)
            {
                frames_at_start += b->buffer.mAudioDataByteSize
                                   / sizeof(int16_t);
            }
        }

        queue->start_ns = now + MOCK_DEVICE_NS;
        queue->due_ns = now + MOCK_PERIOD_NS;
        queue->notify_ns = queue->running ? 0 : now + MOCK_NOTICE_NS;
        queue->running = 1;
        queue->paused = 0;
        pthread_cond_broadcast(&queue->changed);
    }

    pthread_mutex_unlock(&lock);
    return err;
}


/* Returns at once: a callback that is running goes on, no other comes. */
OSStatus coreaudio_test_AudioQueuePause(AudioQueueRef queue)
{
    OSStatus err = enter_call(__func__);

    if (err == noErr)
    {
        pthread_mutex_lock(&lock);
        queue->paused = 1;
        pthread_cond_broadcast(&queue->changed);
        pthread_mutex_unlock(&lock);
    }

    return err;
}


/* The immediate stop calls the listener itself, before it returns. When it
 * returns, no callback is running and none will come. It gives an output
 * queue's buffers back, those that were not due unplayed; an input queue's are
 * only taken out. Not to be called from a callback. The asynchronous stop
 * returns at once; the queue plays all it has and calls the listener. */
OSStatus coreaudio_test_AudioQueueStop(AudioQueueRef queue, Boolean immediate)
{
    OSStatus err = enter_call(__func__);

    if (err != noErr)
    {
        return err;
    }

    if (pthread_equal(pthread_self(), queue->thread)
            || (!immediate && queue->is_input))
    {
        abort();
    }

    pthread_mutex_lock(&lock);

    if (!immediate)
    {
        queue->finishing = queue->running;
        queue->stop_pending = queue->running && !queue->no_stop_notice;
        queue->finish_ns = up_ns();
        pthread_cond_broadcast(&queue->changed);
        pthread_mutex_unlock(&lock);
        return noErr;
    }

    int was_running = queue->running;

    queue->flush_at = queue->running ? output_position(queue) : 0;
    queue->flush = !queue->is_input && !queue->frozen;
    queue->stopping = 1;
    queue->running = 0;
    queue->paused = 0;
    queue->finishing = 0;
    queue->stop_pending = 0;
    queue->notify_ns = 0;
    pthread_cond_broadcast(&queue->changed);

    while (queue->in_callback || queue->flush)
    {
        pthread_cond_wait(&queue->changed, &lock);
    }

    while (queue->waiting)
    {
        take_waiting(queue);
    }

    if (was_running && !queue->frozen)
    {
        call_listener(queue);
    }

    queue->end = 0;
    queue->stopping = 0;
    pthread_mutex_unlock(&lock);
    return noErr;
}


/* Ends the queue's thread, so that no callback runs afterwards, and frees the
 * buffers with the queue. Not to be called from a callback. */
OSStatus coreaudio_test_AudioQueueDispose(AudioQueueRef queue,
        Boolean immediate)
{
    OSStatus err = enter_call(__func__);

    if (err != noErr)
    {
        return err;
    }

    if (!immediate || pthread_equal(pthread_self(), queue->thread))
    {
        abort();
    }

    pthread_mutex_lock(&lock);
    queue->quit = 1;
    pthread_cond_broadcast(&queue->changed);
    pthread_mutex_unlock(&lock);
    pthread_join(queue->thread, NULL);

    pthread_mutex_lock(&lock);
    struct OpaqueAudioQueue **link = &queues;

    while (*link != queue)
    {
        link = &(*link)->next;
    }

    *link = queue->next;
    pthread_mutex_unlock(&lock);
    free_queue(queue);
    return noErr;
}


/* In frames since the device began; goes on when nothing is left to play. Just
 * after a start it is not known, and then may be negative. */
OSStatus coreaudio_test_AudioQueueGetCurrentTime(
    AudioQueueRef queue, AudioQueueTimelineRef timeline, AudioTimeStamp *time,
    Boolean *discontinuity)
{
    OSStatus err = enter_call(__func__);

    if (err != noErr)
    {
        return err;
    }

    if (timeline || discontinuity || queue->is_input)
    {
        return kAudio_ParamError;
    }

    pthread_mutex_lock(&lock);

    if (queue->running && up_ns() >= queue->start_ns - MOCK_DEVICE_NS
            + MOCK_NO_CLOCK_NS)
    {
        time->mSampleTime = (Float64)output_position(queue);
        time->mFlags = kAudioTimeStampSampleTimeValid;
    }
    else
    {
        err = kAudioQueueErr_InvalidRunState;
    }

    pthread_mutex_unlock(&lock);
    return err;
}
