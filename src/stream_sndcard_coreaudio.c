/*
 *  Hamlib streaming subsystem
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

/* CoreAudio backend of the sound card audio source, on audio queues. */
/* One queue for each open stream, and for a transmit stream a thread that */
/* fills it from the ring buffer; see HAMLIB_STREAMING_SNDCARD.md. */

#ifdef HAVE_CONFIG_H
#include "hamlib/config.h"
#endif

#include "stream_sndcard.h"

#ifdef HAVE_COREAUDIO

#include "stream.h"
#include "stream_proto.h"
#include "stream_time.h"
#include "hamlib/rig_state.h"
#include "misc.h"

#include <AudioToolbox/AudioQueue.h>
#include <AvailabilityMacros.h>
#include <CoreAudio/CoreAudio.h>
#include <CoreFoundation/CoreFoundation.h>
#include <mach/mach_time.h>
#include <math.h>
#include <pthread.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#ifdef HAMLIB_TEST_COREAUDIO
#include "coreaudio_test_hooks.h"
#define AudioObjectGetPropertyDataSize \
    coreaudio_test_AudioObjectGetPropertyDataSize
#define AudioObjectGetPropertyData coreaudio_test_AudioObjectGetPropertyData
#define AudioObjectAddPropertyListener \
    coreaudio_test_AudioObjectAddPropertyListener
#define AudioObjectRemovePropertyListener \
    coreaudio_test_AudioObjectRemovePropertyListener
#define AudioQueueNewInput coreaudio_test_AudioQueueNewInput
#define AudioQueueNewOutput coreaudio_test_AudioQueueNewOutput
#define AudioQueueSetProperty coreaudio_test_AudioQueueSetProperty
#define AudioQueueGetProperty coreaudio_test_AudioQueueGetProperty
#define AudioQueueAddPropertyListener \
    coreaudio_test_AudioQueueAddPropertyListener
#define AudioQueueAllocateBuffer coreaudio_test_AudioQueueAllocateBuffer
#define AudioQueueEnqueueBuffer coreaudio_test_AudioQueueEnqueueBuffer
#define AudioQueueStart coreaudio_test_AudioQueueStart
#define AudioQueuePause coreaudio_test_AudioQueuePause
#define AudioQueueStop coreaudio_test_AudioQueueStop
#define AudioQueueDispose coreaudio_test_AudioQueueDispose
#define AudioQueueGetCurrentTime coreaudio_test_AudioQueueGetCurrentTime
#endif

#if !defined(MAC_OS_VERSION_12_0) \
    || MAC_OS_X_VERSION_MAX_ALLOWED < MAC_OS_VERSION_12_0
#define kAudioObjectPropertyElementMain kAudioObjectPropertyElementMaster
#endif

/* Buffers of SNDCARD_PERIOD_FRAMES frames that each queue has */
#define COREAUDIO_BUFFERS       8
#define COREAUDIO_FRAME_BYTES   (SNDCARD_CHANNELS * (int)sizeof(int16_t))
#define COREAUDIO_BUFFER_BYTES  (SNDCARD_PERIOD_FRAMES * COREAUDIO_FRAME_BYTES)
/* A receive stream says this often when its audio was taken */
#define COREAUDIO_ANCHOR_FRAMES (SNDCARD_RATE / 4)

/* Playing starts with this much queued */
#define COREAUDIO_START_FRAMES  (COREAUDIO_BUFFERS / 2 * SNDCARD_PERIOD_FRAMES)
/* With less than this in flight the queue may be dry before more is in it */
#define COREAUDIO_LOW_FRAMES    (2 * SNDCARD_PERIOD_FRAMES)
/* A device that returns no output buffer for this long is gone. One that gives
 * no audio for this long may be. */
#define COREAUDIO_STALL_MS      1000
/* A receive stream looks this often whether audio comes */
#define COREAUDIO_WATCH_MS      250
/* Longest wait for the notice of an asynchronous stop */
#define COREAUDIO_STOP_MS       500
/* Listeners that a stream has with the system, see device_notice() */
#define COREAUDIO_NOTICES       2


/* The output queue as its callbacks and the transmit thread leave it */
struct coreaudio_play
{
    int stopping;                   /* An asynchronous stop was asked for, and
                                     * the queue has not yet said it stopped */
    int64_t stopping_ns;            /* When it was asked for */
    uint64_t queued_frames;         /* Enqueued since the last start, or for
                                     * the next one */
    uint64_t flight_frames;         /* Enqueued and not yet returned */
    int64_t returned_ns;            /* When the last buffer came back, or the
                                     * queue was started */
    int free_count;
    AudioQueueBufferRef free_buffers[COREAUDIO_BUFFERS];
    unsigned events;                /* Changes made by the callbacks */
};


/* Per-stream state, in stream->backend_priv */
struct coreaudio_stream
{
    struct rig_stream *stream;
    AudioQueueRef queue;
    AudioQueueBufferRef buffers[COREAUDIO_BUFFERS];     /* The queue's own */

    AudioObjectID device;           /* Set before the stream is watched */
    int listening[COREAUDIO_NOTICES];   /* For open and close only */
    struct coreaudio_stream *next_watched;  /* Protected by watched_lock */

    pthread_mutex_t pause_lock;     /* One pause or resume at a time; no
                                     * callback takes it */

    pthread_t thread;               /* Transmit */
    HAMLIB_ATOMIC int running;
    struct sndcard_tx tx;           /* Protected by stream->ringbuf.lock */

    pthread_t watch;                /* Receive */
    int watch_started;              /* For open and close only */

    /* Protects everything below. Never held across an AudioQueue, AudioObject
     * or stream_ call, and never together with ringbuf.lock. */
    pthread_mutex_t lock;
    pthread_cond_t idle;            /* callbacks reached 0 */
    int callbacks;                  /* Running now, past coreaudio_enter() */
    int closing;                    /* The stream may be gone */
    int failed;                     /* The failure was reported */
    int started;                    /* By us, and not stopped by us */
    int paused;

    /* Receive */
    int rebase;                     /* The next buffer is the first one after
                                     * a pause */
    double next_sample_time;        /* Expected of the next buffer; HUGE_VAL
                                     * when not known */
    uint64_t native_pos;            /* Index of the next sample to deliver */
    uint64_t anchor_at;             /* Next anchor at this index */
    int64_t audio_ns;               /* When the last buffer with audio came, or
                                     * the queue was started or resumed */
    int silent;                     /* That no audio comes was said, and none
                                     * has come since */
    int watch_end;                  /* The watch thread has to end */
    pthread_cond_t watch_wake;      /* watch_end was set */

    /* Transmit */
    struct coreaudio_play play;
    pthread_cond_t returned;        /* play.events changed */
};


/* A device with channels in the wanted direction */
struct coreaudio_device
{
    char *name;             /* Both UTF-8, never NULL */
    char *uid;              /* CoreAudio's lasting identifier */
    AudioObjectID id;       /* Until it is unplugged */
};


/* ------------------------------------------------------------------ */
/* Choosing the device                                                 */
/* ------------------------------------------------------------------ */

/* A device's string property in UTF-8, or NULL. The caller frees it. */
static char *device_string(AudioObjectID id, AudioObjectPropertySelector what)
{
    AudioObjectPropertyAddress address =
    {
        what, kAudioObjectPropertyScopeGlobal, kAudioObjectPropertyElementMain
    };
    CFStringRef string = NULL;
    UInt32 size = sizeof(string);

    if (AudioObjectGetPropertyData(id, &address, 0, NULL, &size, &string)
            != noErr || !string)
    {
        return NULL;
    }

    CFIndex room = CFStringGetMaximumSizeForEncoding(CFStringGetLength(string),
                   kCFStringEncodingUTF8) + 1;
    char *text = malloc((size_t)room);

    if (text && !CFStringGetCString(string, text, room, kCFStringEncodingUTF8))
    {
        free(text);
        text = NULL;
    }

    CFRelease(string);
    return text;
}


static int device_has_channels(AudioObjectID id, int is_rx)
{
    AudioObjectPropertyAddress address =
    {
        kAudioDevicePropertyStreamConfiguration,
        is_rx ? kAudioObjectPropertyScopeInput : kAudioObjectPropertyScopeOutput,
        kAudioObjectPropertyElementMain
    };
    UInt32 size = 0;
    int found = 0;

    if (AudioObjectGetPropertyDataSize(id, &address, 0, NULL, &size) != noErr
            || size < sizeof(UInt32))
    {
        return 0;
    }

    AudioBufferList *list = calloc(1, size);

    if (!list)
    {
        return 0;
    }

    if (AudioObjectGetPropertyData(id, &address, 0, NULL, &size, list) == noErr
            && size >= offsetof(AudioBufferList, mBuffers))
    {
        /* As many as were returned, whatever the count says */
        size_t returned = (size - offsetof(AudioBufferList, mBuffers))
                          / sizeof(AudioBuffer);

        for (UInt32 i = 0; i < list->mNumberBuffers && i < returned; i++)
        {
            found |= list->mBuffers[i].mNumberChannels > 0;
        }
    }

    free(list);
    return found;
}


static void free_devices(struct coreaudio_device *devices, int count)
{
    for (int i = 0; i < count; i++)
    {
        free(devices[i].name);
        free(devices[i].uid);
    }

    free(devices);
}


/* The devices with channels in the wanted direction. Opens none of them. A
 * device that goes away meanwhile is left out. free_devices() frees the
 * list. */
static OSStatus list_devices(int is_rx, struct coreaudio_device **devices,
                             int *count)
{
    AudioObjectPropertyAddress address =
    {
        kAudioHardwarePropertyDevices, kAudioObjectPropertyScopeGlobal,
        kAudioObjectPropertyElementMain
    };
    UInt32 size = 0;

    *devices = NULL;
    *count = 0;

    OSStatus err = AudioObjectGetPropertyDataSize(kAudioObjectSystemObject,
                   &address, 0, NULL, &size);

    if (err != noErr || size < sizeof(AudioObjectID))
    {
        return err;
    }

    AudioObjectID *ids = calloc(1, size);
    struct coreaudio_device *list = calloc(size / sizeof(*ids), sizeof(*list));

    err = ids && list
          ? AudioObjectGetPropertyData(kAudioObjectSystemObject, &address, 0,
                                       NULL, &size, ids)
          : kAudio_MemFullError;

    if (err != noErr)
    {
        free(ids);
        free(list);
        return err;
    }

    int n = 0;

    for (UInt32 i = 0; i < size / sizeof(*ids); i++)
    {
        if (!device_has_channels(ids[i], is_rx))
        {
            continue;
        }

        list[n].name = device_string(ids[i], kAudioObjectPropertyName);
        list[n].uid = device_string(ids[i], kAudioDevicePropertyDeviceUID);
        list[n].id = ids[i];

        if (list[n].name && list[n].uid)
        {
            n++;
        }
        else
        {
            free(list[n].name);
            free(list[n].uid);
        }
    }

    free(ids);
    *devices = list;
    *count = n;
    return noErr;
}


/* The device with this identifier, else the one device with this name. NULL
 * when there is none; *named is then the number of devices with the name. */
static const struct coreaudio_device *find_device(
    const struct coreaudio_device *devices, int count, const char *name,
    int *named)
{
    const struct coreaudio_device *found = NULL;

    *named = 0;

    for (int i = 0; i < count; i++)
    {
        if (strcmp(devices[i].uid, name) == 0)
        {
            return &devices[i];
        }

        if (strcmp(devices[i].name, name) == 0)
        {
            found = &devices[i];
            (*named)++;
        }
    }

    return *named == 1 ? found : NULL;
}


/* The devices as "NAME" (id IDENTIFIER), ...; only those called name unless
 * that is NULL. The caller frees the text. NULL when there is no memory. */
static char *device_list_text(const struct coreaudio_device *devices,
                              int count, const char *name)
{
    static const char form[] = "%s\"%s\" (id %s)";
    size_t size = 1;
    size_t used = 0;

    for (int i = 0; i < count; i++)
    {
        size += strlen(devices[i].name) + strlen(devices[i].uid)
                + sizeof(form);
    }

    char *text = calloc(1, size);

    for (int i = 0; text && i < count; i++)
    {
        if (!name || strcmp(devices[i].name, name) == 0)
        {
            used += (size_t)snprintf(text + used, size - used, form,
                                     used ? ", " : "", devices[i].name,
                                     devices[i].uid);
        }
    }

    return text;
}


/* ------------------------------------------------------------------ */
/* The queue                                                           */
/* ------------------------------------------------------------------ */

/* Every callback runs between these two, on a thread of the queue or of the
 * system. Returns 0 when the stream is closing: then the callback must touch
 * nothing more. */
static int coreaudio_enter(struct coreaudio_stream *cs)
{
    pthread_mutex_lock(&cs->lock);
    int open = !cs->closing;
    cs->callbacks += open;
    pthread_mutex_unlock(&cs->lock);
    return open;
}


static void coreaudio_leave(struct coreaudio_stream *cs)
{
    pthread_mutex_lock(&cs->lock);

    if (--cs->callbacks == 0)
    {
        pthread_cond_broadcast(&cs->idle);
    }

    pthread_mutex_unlock(&cs->lock);
}


/* Wait until the callbacks that are running have ended. */
static void coreaudio_wait_callbacks(struct coreaudio_stream *cs)
{
    pthread_mutex_lock(&cs->lock);

    while (cs->callbacks > 0)
    {
        pthread_cond_wait(&cs->idle, &cs->lock);
    }

    pthread_mutex_unlock(&cs->lock);
}


/* 1 for the first failure of a stream that is not closing: the one to
 * report */
static int coreaudio_first_failure(struct coreaudio_stream *cs)
{
    pthread_mutex_lock(&cs->lock);
    int first = !cs->closing && !cs->failed;
    cs->failed |= first;
    pthread_mutex_unlock(&cs->lock);
    return first;
}


/* ------------------------------------------------------------------ */
/* Watching the device                                                 */
/* ------------------------------------------------------------------ */

/* The notice that the queue has stopped is not enough: with a USB device that
 * was unplugged, a stream was seen to go silent without it. So the system's
 * own notices are heard too: that the device died, and that the list of
 * devices changed. And because a notice may not come at all, a receive stream
 * that gets no audio asks for itself. A transmit stream has its own check for
 * that, in its thread. */

/* The streams whose device is watched. Apple does not document that
 * AudioObjectRemovePropertyListener() waits for a listener that is running,
 * nor that no listener is called after it has returned. So a listener does
 * not trust the stream it is given until it has found it here.
 *
 * watched_lock is taken before a stream's lock, never after it, and is not
 * held across an AudioObject, AudioQueue or stream_ call. */
static pthread_mutex_t watched_lock = PTHREAD_MUTEX_INITIALIZER;
static struct coreaudio_stream *watched;


/* coreaudio_enter() for a stream that may have been freed. Under the lock, so
 * that it is not freed before it is entered. If a new stream has the address
 * of the one that is meant, that one is entered: it only has its own device
 * looked at. */
static int device_notice_enter(struct coreaudio_stream *cs)
{
    int entered = 0;

    pthread_mutex_lock(&watched_lock);

    for (struct coreaudio_stream *w = watched; w; w = w->next_watched)
    {
        if (w == cs)
        {
            entered = coreaudio_enter(cs);
            break;
        }
    }

    pthread_mutex_unlock(&watched_lock);
    return entered;
}


/* The identifier of a device that was unplugged is no longer valid: reading
 * from it is an error. */
static int device_is_gone(AudioObjectID id)
{
    AudioObjectPropertyAddress address =
    {
        kAudioDevicePropertyDeviceIsAlive, kAudioObjectPropertyScopeGlobal,
        kAudioObjectPropertyElementMain
    };
    UInt32 alive = 0;
    UInt32 size = sizeof(alive);

    return AudioObjectGetPropertyData(id, &address, 0, NULL, &size, &alive)
           != noErr || !alive;
}


/* A span of mach_absolute_time(), which does not count a sleep of the
 * system, in nanoseconds */
static int64_t mach_ns(int64_t ticks)
{
    mach_timebase_info_data_t base;

    mach_timebase_info(&base);
    return ticks * base.numer / base.denom;
}


static int64_t up_ns(void)
{
    return mach_ns((int64_t)mach_absolute_time());
}


/* The device died, or some device came or went. */
static OSStatus device_notice(AudioObjectID object, UInt32 count,
                              const AudioObjectPropertyAddress *addresses,
                              void *user)
{
    struct coreaudio_stream *cs = user;
    int of_device = 0;

    (void)object;

    if (!device_notice_enter(cs))
    {
        return noErr;
    }

    for (UInt32 i = 0; i < count; i++)
    {
        of_device |= addresses[i].mSelector
                     == kAudioDevicePropertyDeviceIsAlive;
    }

    int gone = device_is_gone(cs->device);

    rig_debug(RIG_DEBUG_VERBOSE, "%s: stream %d: %s notice, device %s\n",
              __func__, cs->stream->id, of_device ? "IsAlive" : "device list",
              gone ? "gone" : "alive");

    if (gone && coreaudio_first_failure(cs))
    {
        rig_debug(RIG_DEBUG_ERR, "%s: stream %d: the sound device is gone\n",
                  __func__, cs->stream->id);
        stream_mark_failed(cs->stream, RIG_COMM_REASON_SOCKET_ERROR);

        /* The transmit thread may be waiting for a buffer. */
        pthread_mutex_lock(&cs->lock);
        cs->play.events++;
        pthread_cond_signal(&cs->returned);
        pthread_mutex_unlock(&cs->lock);
    }

    coreaudio_leave(cs);
    return noErr;
}


/* What the listener with this number listens to */
static AudioObjectID notice_source(const struct coreaudio_stream *cs,
                                   int number,
                                   AudioObjectPropertyAddress *address)
{
    address->mSelector = number == 0 ? kAudioDevicePropertyDeviceIsAlive
                         : kAudioHardwarePropertyDevices;
    address->mScope = kAudioObjectPropertyScopeGlobal;
    address->mElement = kAudioObjectPropertyElementMain;
    return number == 0 ? cs->device : kAudioObjectSystemObject;
}


/* Before the queue is started: a device that goes away before this makes the
 * start fail. A listener that cannot be added is done without. */
static void watch_device(struct coreaudio_stream *cs, AudioObjectID device)
{
    cs->device = device;

    pthread_mutex_lock(&watched_lock);
    cs->next_watched = watched;
    watched = cs;
    pthread_mutex_unlock(&watched_lock);

    for (int i = 0; i < COREAUDIO_NOTICES; i++)
    {
        AudioObjectPropertyAddress address;
        AudioObjectID source = notice_source(cs, i, &address);
        OSStatus err = AudioObjectAddPropertyListener(source, &address,
                       device_notice, cs);

        cs->listening[i] = err == noErr;

        if (err != noErr)
        {
            rig_debug(RIG_DEBUG_WARN, "%s: stream %d: device listener %d: "
                      "error %d\n", __func__, cs->stream->id, i, (int)err);
        }
    }
}


/* After this no notice enters the stream; one that has entered may still be
 * running. */
static void unwatch_device(struct coreaudio_stream *cs)
{
    pthread_mutex_lock(&watched_lock);
    struct coreaudio_stream **link = &watched;

    while (*link && *link != cs)
    {
        link = &(*link)->next_watched;
    }

    if (*link)
    {
        *link = cs->next_watched;
    }

    pthread_mutex_unlock(&watched_lock);

    for (int i = 0; i < COREAUDIO_NOTICES; i++)
    {
        AudioObjectPropertyAddress address;
        AudioObjectID source = notice_source(cs, i, &address);

        if (cs->listening[i])
        {
            /* An error is no surprise if the device is gone, and harmless: a
             * listener that stays does not find the stream. */
            OSStatus err = AudioObjectRemovePropertyListener(source, &address,
                           device_notice, cs);

            if (err != noErr)
            {
                rig_debug(RIG_DEBUG_VERBOSE, "%s: stream %d: device listener "
                          "%d: error %d\n", __func__, cs->stream->id, i,
                          (int)err);
            }
        }
    }
}


/* The thread of a receive stream that needs no notice. No audio alone is no
 * failure: it asks whether the device is gone. */
static void *coreaudio_watch(void *arg)
{
    struct coreaudio_stream *cs = arg;
    const struct timespec period = { 0, COREAUDIO_WATCH_MS * NS_PER_MS };

    pthread_mutex_lock(&cs->lock);

    while (!cs->watch_end && !cs->failed)
    {
        pthread_cond_timedwait_relative_np(&cs->watch_wake, &cs->lock,
                                           &period);

        int64_t since = cs->audio_ns;
        int64_t silent_ns = up_ns() - since;
        int silent_ms = (int)(silent_ns / NS_PER_MS);
        int said = cs->silent;

        if (cs->watch_end || cs->failed || !cs->started || cs->paused
                || silent_ns < COREAUDIO_STALL_MS * NS_PER_MS)
        {
            continue;
        }

        pthread_mutex_unlock(&cs->lock);
        int gone = device_is_gone(cs->device);

        if (gone || !said)
        {
            rig_debug(RIG_DEBUG_VERBOSE, "%s: stream %d: no audio for %d ms, "
                      "device %s\n", __func__, cs->stream->id, silent_ms,
                      gone ? "gone" : "alive");
        }

        if (gone && coreaudio_first_failure(cs))
        {
            rig_debug(RIG_DEBUG_ERR, "%s: stream %d: the sound device is "
                      "gone\n", __func__, cs->stream->id);
            stream_mark_failed(cs->stream, RIG_COMM_REASON_SOCKET_ERROR);
        }

        /* Audio or a pause may have come meanwhile. */
        pthread_mutex_lock(&cs->lock);

        if (!gone && !said && cs->audio_ns == since && !cs->paused)
        {
            cs->silent = 1;
            pthread_mutex_unlock(&cs->lock);
            rig_debug(RIG_DEBUG_WARN, "%s: stream %d: no audio from the sound "
                      "device for %d ms\n", __func__, cs->stream->id,
                      silent_ms);
            pthread_mutex_lock(&cs->lock);
        }
    }

    pthread_mutex_unlock(&cs->lock);
    return NULL;
}


static int start_watch(struct coreaudio_stream *cs)
{
    int err = pthread_create(&cs->watch, NULL, coreaudio_watch, cs);

    cs->watch_started = err == 0;
    return err;
}


static void end_watch(struct coreaudio_stream *cs)
{
    if (cs->watch_started)
    {
        pthread_mutex_lock(&cs->lock);
        cs->watch_end = 1;
        pthread_cond_signal(&cs->watch_wake);
        pthread_mutex_unlock(&cs->lock);
        pthread_join(cs->watch, NULL);
        cs->watch_started = 0;
    }
}


/* ------------------------------------------------------------------ */
/* The queue's callbacks                                               */
/* ------------------------------------------------------------------ */

/* Stop and dispose of the queue and free cs. The transmit thread has ended.
 * After this no callback touches the stream, even if the queue could not be
 * disposed of: cs then stays in memory, marked as closing, for the callbacks
 * that may still come. */
static void coreaudio_free(struct coreaudio_stream *cs)
{
    OSStatus err = noErr;

    end_watch(cs);
    unwatch_device(cs);

    pthread_mutex_lock(&cs->lock);
    cs->closing = 1;
    int started = cs->started;
    pthread_mutex_unlock(&cs->lock);

    if (cs->queue)
    {
        /* At once, both. Disposing of the queue stops it too, so an error of
         * the stop alone changes nothing. The buffers go with the queue. */
        OSStatus stop_err = started ? AudioQueueStop(cs->queue, true) : noErr;

        err = AudioQueueDispose(cs->queue, true);

        if (stop_err != noErr || err != noErr)
        {
            rig_debug(RIG_DEBUG_WARN, "%s: stream %d: stop: error %d, "
                      "dispose: error %d\n", __func__, cs->stream->id,
                      (int)stop_err, (int)err);
        }
    }

    coreaudio_wait_callbacks(cs);

    if (err == noErr)
    {
        pthread_cond_destroy(&cs->watch_wake);
        pthread_cond_destroy(&cs->returned);
        pthread_cond_destroy(&cs->idle);
        pthread_mutex_destroy(&cs->pause_lock);
        pthread_mutex_destroy(&cs->lock);
        free(cs);
    }
}


static void coreaudio_fail(struct coreaudio_stream *cs, const char *what,
                           OSStatus err)
{
    if (coreaudio_first_failure(cs))
    {
        rig_debug(RIG_DEBUG_ERR, "%s: stream %d: %s: error %d\n", __func__,
                  cs->stream->id, what, (int)err);
        stream_mark_failed(cs->stream, RIG_COMM_REASON_SOCKET_ERROR);
    }
}


/* The queue started or stopped. A stop that is not ours is the device going
 * away. The end of an asynchronous stop is ours.
 *
 * Two stops of a device are taken for ours and are not reported here. One is
 * a stop whose notice comes before `started` is set, between the return of
 * AudioQueueStart() and the caller's next lines. The other is a stop while a
 * receive stream is paused. device_notice() reports both if the device is
 * gone, and coreaudio_watch() reports the first one of a receive stream.
 *
 * The other way round, the notice of an earlier stop that came after a later
 * start would be taken for the device going away. None came in twenty
 * immediate stops that were each followed by a start. A start that follows
 * an asynchronous stop before its notice was not measured, and is not made:
 * the transmit thread waits for the notice or stops the queue at once
 * first. */
static void coreaudio_running(void *user, AudioQueueRef queue,
                              AudioQueuePropertyID id)
{
    struct coreaudio_stream *cs = user;
    UInt32 running = 1;
    UInt32 size = sizeof(running);
    int ours = 0;

    if (!coreaudio_enter(cs))
    {
        return;
    }

    OSStatus err = AudioQueueGetProperty(queue, id, &running, &size);
    int stopped = err == noErr && !running;

    if (stopped)
    {
        pthread_mutex_lock(&cs->lock);
        ours = !cs->started || cs->paused || cs->play.stopping;

        if (cs->play.stopping)
        {
            cs->play.stopping = 0;
            cs->play.queued_frames = 0;
            cs->started = 0;
            cs->play.events++;
            pthread_cond_signal(&cs->returned);
        }

        pthread_mutex_unlock(&cs->lock);
    }

    rig_debug(RIG_DEBUG_VERBOSE, "%s: stream %d: IsRunning %u, error %d%s\n",
              __func__, cs->stream->id, (unsigned)running, (int)err,
              !stopped ? "" : ours ? ", our own stop" : ", not our own stop");

    if (stopped && !ours && coreaudio_first_failure(cs))
    {
        rig_debug(RIG_DEBUG_ERR, "%s: stream %d: the sound device stopped\n",
                  __func__, cs->stream->id);
        stream_mark_failed(cs->stream, RIG_COMM_REASON_SOCKET_ERROR);
    }

    coreaudio_leave(cs);
}


/* When the buffer's first sample was taken, as stream_time_to_ns() counts */
static int64_t capture_time_ns(const AudioTimeStamp *start, uint64_t frames)
{
    int64_t seconds;
    uint64_t picoseconds;
    int64_t age = (int64_t)(frames * NS_PER_SEC / SNDCARD_RATE);

    if (start->mFlags & kAudioTimeStampHostTimeValid)
    {
        age = mach_ns((int64_t)(mach_absolute_time() - start->mHostTime));
    }

    stream_time_now(&seconds, &picoseconds);
    return stream_time_to_ns(seconds, picoseconds) - age;
}


/* Deliver one buffer of audio. Audio that the queue lost shows as a sample
 * time further on than expected. */
static void coreaudio_deliver(struct coreaudio_stream *cs,
                              AudioQueueBufferRef buffer,
                              const AudioTimeStamp *start)
{
    uint64_t frames = buffer->mAudioDataByteSize / COREAUDIO_FRAME_BYTES;
    int valid = (start->mFlags & kAudioTimeStampSampleTimeValid) != 0;
    uint64_t lost = 0;

    /* In a pause the audio is dropped and the index stands still. The first
     * buffer after it starts a new run of sample times. */
    pthread_mutex_lock(&cs->lock);

    if (cs->paused || frames == 0)
    {
        pthread_mutex_unlock(&cs->lock);
        return;
    }

    int resumed = cs->rebase;
    cs->rebase = 0;

    if (resumed)
    {
        cs->next_sample_time = HUGE_VAL;
    }

    if (valid && start->mSampleTime - cs->next_sample_time >= 1)
    {
        lost = (uint64_t)(start->mSampleTime - cs->next_sample_time);
    }

    cs->next_sample_time = (valid ? start->mSampleTime : cs->next_sample_time)
                           + (double)frames;
    cs->native_pos += lost;

    uint64_t index = cs->native_pos;
    int anchor = lost > 0 || resumed || index >= cs->anchor_at;

    if (anchor)
    {
        cs->anchor_at = index + COREAUDIO_ANCHOR_FRAMES;
    }

    cs->native_pos += frames;
    pthread_mutex_unlock(&cs->lock);

    if (lost > 0)
    {
        rig_debug(RIG_DEBUG_WARN, "%s: stream %d: overrun, %llu samples "
                  "lost\n", __func__, cs->stream->id,
                  (unsigned long long)lost);
        stream_fill_gap(cs->stream, lost, RIG_STREAM_DROP_OVERRUN);
    }

    if (anchor)
    {
        stream_sndcard_rx_anchor(cs->stream, index,
                                 capture_time_ns(start, frames),
                                 lost > 0 || resumed
                                 ? RIG_STREAM_TIME_FLAG_DISCONTINUITY : 0);
    }

    stream_backend_write(cs->stream, buffer->mAudioData,
                         (size_t)frames * COREAUDIO_FRAME_BYTES);
}


static void coreaudio_input(void *user, AudioQueueRef queue,
                            AudioQueueBufferRef buffer,
                            const AudioTimeStamp *start, UInt32 packets,
                            const AudioStreamPacketDescription *descriptions)
{
    struct coreaudio_stream *cs = user;

    (void)packets;
    (void)descriptions;

    if (!coreaudio_enter(cs))
    {
        return;
    }

    /* An empty buffer is no sign of a device: the queue of one that was
     * unplugged gives some. */
    if (buffer->mAudioDataByteSize > 0)
    {
        pthread_mutex_lock(&cs->lock);
        cs->audio_ns = up_ns();
        cs->silent = 0;
        pthread_mutex_unlock(&cs->lock);
    }

    coreaudio_deliver(cs, buffer, start);

    OSStatus err = AudioQueueEnqueueBuffer(queue, buffer, 0, NULL);

    if (err != noErr)
    {
        coreaudio_fail(cs, "enqueue", err);
    }

    coreaudio_leave(cs);
}


/* The buffer is played, or as good as: a stop cannot take it back. */
static void coreaudio_output(void *user, AudioQueueRef queue,
                             AudioQueueBufferRef buffer)
{
    struct coreaudio_stream *cs = user;
    struct coreaudio_play *play = &cs->play;

    (void)queue;

    if (!coreaudio_enter(cs))
    {
        return;
    }

    pthread_mutex_lock(&cs->lock);
    play->free_buffers[play->free_count++] = buffer;
    play->flight_frames -= buffer->mAudioDataByteSize / COREAUDIO_FRAME_BYTES;
    play->returned_ns = up_ns();
    play->events++;
    pthread_cond_signal(&cs->returned);
    pthread_mutex_unlock(&cs->lock);
    coreaudio_leave(cs);
}


/* Make the stream's queue on the device, with its buffers and listener. On an
 * error *what is the step that failed, and cs->queue is set if it has to be
 * disposed. */
static OSStatus coreaudio_new_queue(struct coreaudio_stream *cs,
                                    const char *uid, int is_rx,
                                    const char **what)
{
    AudioStreamBasicDescription format =
    {
        .mSampleRate = SNDCARD_RATE,
        .mFormatID = kAudioFormatLinearPCM,
        .mFormatFlags = kLinearPCMFormatFlagIsSignedInteger
                        | kLinearPCMFormatFlagIsPacked,
        .mBitsPerChannel = 16,
        .mChannelsPerFrame = SNDCARD_CHANNELS,
        .mBytesPerFrame = COREAUDIO_FRAME_BYTES,
        .mFramesPerPacket = 1,
        .mBytesPerPacket = COREAUDIO_FRAME_BYTES,
    };
    OSStatus err;

    /* No run loop: the queue calls back on a thread of its own. */
    *what = "new queue";
    err = is_rx
          ? AudioQueueNewInput(&format, coreaudio_input, cs, NULL, NULL, 0,
                               &cs->queue)
          : AudioQueueNewOutput(&format, coreaudio_output, cs, NULL, NULL, 0,
                                &cs->queue);

    if (err != noErr)
    {
        cs->queue = NULL;
        return err;
    }

    *what = "set device";
    CFStringRef device = CFStringCreateWithCString(NULL, uid,
                         kCFStringEncodingUTF8);

    if (!device)
    {
        return kAudio_MemFullError;
    }

    err = AudioQueueSetProperty(cs->queue, kAudioQueueProperty_CurrentDevice,
                                &device, sizeof(device));
    CFRelease(device);

    *what = err == noErr ? "allocate" : *what;

    for (int i = 0; err == noErr && i < COREAUDIO_BUFFERS; i++)
    {
        err = AudioQueueAllocateBuffer(cs->queue, COREAUDIO_BUFFER_BYTES,
                                       &cs->buffers[i]);
    }

    if (err == noErr)
    {
        *what = "listener";
        err = AudioQueueAddPropertyListener(cs->queue,
                                            kAudioQueueProperty_IsRunning,
                                            coreaudio_running, cs);
    }

    return err;
}


/* Give the queue its buffers and start it, and then the watch thread. As
 * coreaudio_new_queue() on an error. */
static OSStatus coreaudio_start_input(struct coreaudio_stream *cs,
                                      const char **what)
{
    OSStatus err = noErr;

    *what = "enqueue";

    for (int i = 0; err == noErr && i < COREAUDIO_BUFFERS; i++)
    {
        err = AudioQueueEnqueueBuffer(cs->queue, cs->buffers[i], 0, NULL);
    }

    if (err == noErr)
    {
        *what = "start";
        err = AudioQueueStart(cs->queue, NULL);
    }

    if (err == noErr)
    {
        pthread_mutex_lock(&cs->lock);
        cs->started = 1;
        cs->audio_ns = up_ns();
        pthread_mutex_unlock(&cs->lock);

        *what = "watch thread";
        err = start_watch(cs);
    }

    return err;
}


/* ------------------------------------------------------------------ */
/* Playback                                                            */
/* ------------------------------------------------------------------ */

/* The system drops, without an error, what is enqueued into a running queue
 * that has nothing left to play. So nothing is enqueued into a queue that may
 * be dry: it is first stopped, which cuts nothing once all buffers have come
 * back, and then started again with a new cushion. */

static int playback_stopped(struct coreaudio_stream *cs)
{
    struct rig_stream_ringbuf *rb = &cs->stream->ringbuf;

    pthread_mutex_lock(&rb->lock);
    int stopped = !cs->running || rb->closing || rb->failed;
    pthread_mutex_unlock(&rb->lock);
    return stopped;
}


static struct coreaudio_play playback_look(struct coreaudio_stream *cs,
        int *started)
{
    pthread_mutex_lock(&cs->lock);
    struct coreaudio_play play = cs->play;
    *started = cs->started;
    pthread_mutex_unlock(&cs->lock);
    return play;
}


/* Wait up to timeout_ms for a callback that came after *seen was copied. */
static void playback_wait(struct coreaudio_stream *cs,
                          const struct coreaudio_play *seen, int timeout_ms)
{
    struct timespec ts = { 0, timeout_ms * NS_PER_MS };

    pthread_mutex_lock(&cs->lock);

    if (cs->play.events == seen->events)
    {
        pthread_cond_timedwait_relative_np(&cs->returned, &cs->lock, &ts);
    }

    pthread_mutex_unlock(&cs->lock);
}


static OSStatus playback_start(struct coreaudio_stream *cs)
{
    OSStatus err = AudioQueueStart(cs->queue, NULL);

    if (err == noErr)
    {
        pthread_mutex_lock(&cs->lock);
        cs->started = 1;
        cs->play.returned_ns = up_ns();
        pthread_mutex_unlock(&cs->lock);
    }

    return err;
}


/* Stop a queue that has given back all its buffers. A listener's call that is
 * still running has seen this stop or an earlier one: it must not find the
 * queue started again. */
static OSStatus playback_stop(struct coreaudio_stream *cs)
{
    pthread_mutex_lock(&cs->lock);
    int started = cs->started;
    cs->started = 0;
    cs->play.stopping = 0;
    cs->play.queued_frames = 0;
    pthread_mutex_unlock(&cs->lock);

    OSStatus err = started ? AudioQueueStop(cs->queue, true) : noErr;

    coreaudio_wait_callbacks(cs);
    return err;
}


/* Let the queue play all it has and then say that it has stopped: the last
 * buffer comes back before its sound is out. */
static OSStatus playback_finish(struct coreaudio_stream *cs)
{
    pthread_mutex_lock(&cs->lock);
    cs->play.stopping = 1;
    cs->play.stopping_ns = up_ns();
    pthread_mutex_unlock(&cs->lock);
    return AudioQueueStop(cs->queue, false);
}


static OSStatus playback_enqueue(struct coreaudio_stream *cs,
                                 AudioQueueBufferRef buffer, size_t frames)
{
    buffer->mAudioDataByteSize = (UInt32)(frames * COREAUDIO_FRAME_BYTES);

    pthread_mutex_lock(&cs->lock);
    cs->play.flight_frames += frames;
    cs->play.queued_frames += frames;
    pthread_mutex_unlock(&cs->lock);
    return AudioQueueEnqueueBuffer(cs->queue, buffer, 0, NULL);
}


/* May a started queue be dry before the next buffer is in it? By what it has
 * not returned, or by its own clock, which goes on when nothing is left. */
static int playback_may_be_dry(struct coreaudio_stream *cs,
                               const struct coreaudio_play *play)
{
    AudioTimeStamp now = { 0 };

    return play->flight_frames < COREAUDIO_LOW_FRAMES
           || (AudioQueueGetCurrentTime(cs->queue, NULL, &now, NULL) == noErr
               && (now.mFlags & kAudioTimeStampSampleTimeValid)
               && now.mSampleTime >= (Float64)play->queued_frames);
}


static void *coreaudio_playback(void *arg)
{
    struct coreaudio_stream *cs = arg;
    struct rig_stream *stream = cs->stream;
    struct rig_stream_ringbuf *rb = &stream->ringbuf;
    AudioQueueBufferRef buffer = NULL;  /* In hand */
    size_t fill = 0;                /* Frames in it */
    int in_audio = 0;               /* Running dry is an underrun */
    int fill_due = 0;               /* What is in hand followed on, without an
                                     * end mark before it */
    int64_t last_audio_ns = 0;
    const char *what = "";
    OSStatus err = noErr;

    while (err == noErr && !playback_stopped(cs))
    {
        uint64_t next_index = stream_sndcard_tx_marks(stream, &in_audio);

        int started;
        struct coreaudio_play play = playback_look(cs, &started);

        pthread_mutex_lock(&rb->lock);
        int more = fill > 0 || rb->count >= COREAUDIO_FRAME_BYTES;
        int draining = cs->tx.drainers > 0;
        pthread_mutex_unlock(&rb->lock);

        /* A queue that has stopped holds buffers only for the next start. */
        int in_flight = play.flight_frames > 0
                        && (started || play.queued_frames == 0);

        if (in_flight && up_ns() - play.returned_ns
                >= COREAUDIO_STALL_MS * NS_PER_MS)
        {
            if (coreaudio_first_failure(cs))
            {
                rig_debug(RIG_DEBUG_ERR, "%s: stream %d: the sound device "
                          "returns no audio buffers\n", __func__, stream->id);
                stream_mark_failed(stream, RIG_COMM_REASON_SOCKET_ERROR);
            }

            break;
        }

        if (play.stopping)
        {
            if (more && in_audio)
            {
                /* Audio for a drain that comes too late to follow on */
                stream_sndcard_tx_ran_dry(stream, &cs->tx, in_audio, 0,
                                          next_index);
                in_audio = 0;
            }

            int64_t since = play.stopping_ns > play.returned_ns
                            ? play.stopping_ns : play.returned_ns;
            int late = up_ns() - since >= COREAUDIO_STOP_MS * NS_PER_MS;

            if (in_flight || !(late || (more && !draining)))
            {
                playback_wait(cs, &play, SNDCARD_BUSY_WAIT_MS);
                continue;
            }

            if (late)
            {
                rig_debug(RIG_DEBUG_WARN, "%s: stream %d: no stop notice from "
                          "the sound device\n", __func__, stream->id);
            }

            what = "stop";
            err = playback_stop(cs);
            continue;
        }

        if (started && !in_flight)
        {
            /* Dry. What is in hand is audio that is still due. In a drain
             * with nothing waiting it depends on what comes before the queue
             * has stopped. */
            int reported =
                stream_sndcard_tx_ran_dry(stream, &cs->tx,
                                          fill > 0 ? fill_due : in_audio,
                                          fill > 0, next_index - fill);

            if (reported || !draining)
            {
                in_audio = in_audio && fill > 0;
            }

            what = "stop";
            err = more ? playback_stop(cs) : playback_finish(cs);
            continue;
        }

        if (!started && in_flight)
        {
            /* It stopped without returning them: the device may be gone. */
            playback_wait(cs, &play, SNDCARD_BUSY_WAIT_MS);
            continue;
        }

        int idle = !started && play.flight_frames == 0 && fill == 0;

        if (idle)
        {
            if (more)
            {
                /* As above, if the queue stopped before this round */
                stream_sndcard_tx_ran_dry(stream, &cs->tx, in_audio, 0,
                                          next_index);
            }

            in_audio = 0;
            pthread_mutex_lock(&rb->lock);
            cs->tx.status = RIG_OK;
            pthread_mutex_unlock(&rb->lock);
        }

        if (stream->paused)
        {
            /* What the queue holds plays out; nothing more is taken. */
            in_audio = 0;
        }

        /* Half of the buffers start the queue. Less than that with nothing to
         * follow is started too. */
        int follows = fill > 0 || (more && !stream->paused);

        if (!started && play.queued_frames > 0
                && (play.queued_frames >= COREAUDIO_START_FRAMES
                    || ((draining || !in_audio) && !follows)
                    || (!buffer && play.free_count == 0)
                    || up_ns() - last_audio_ns
                    >= SNDCARD_START_IDLE_MS * NS_PER_MS))
        {
            what = "start";
            err = playback_start(cs);
            continue;
        }

        if (started && playback_may_be_dry(cs, &play))
        {
            /* Nothing can be enqueued any more. In a drain with nothing left
             * this is the end; until here more audio could follow on. */
            if (draining && !more)
            {
                what = "stop";
                err = playback_finish(cs);
            }
            else
            {
                playback_wait(cs, &play, SNDCARD_BUSY_WAIT_MS);
            }

            continue;
        }

        if (!buffer)
        {
            if (play.free_count == 0)
            {
                playback_wait(cs, &play, SNDCARD_WAIT_MS);
                continue;
            }

            pthread_mutex_lock(&cs->lock);
            buffer = cs->play.free_buffers[--cs->play.free_count];
            pthread_mutex_unlock(&cs->lock);
        }

        size_t frames = 0;

        if (fill < SNDCARD_PERIOD_FRAMES)
        {
            pthread_mutex_lock(&rb->lock);
            enum stream_tx_wait_result result =
                stream_sndcard_tx_wait_locked(stream, COREAUDIO_FRAME_BYTES,
                                              idle ? SNDCARD_WAIT_MS
                                              : SNDCARD_BUSY_WAIT_MS);

            if (result == STREAM_TX_DATA)
            {
                frames = rb->count / COREAUDIO_FRAME_BYTES;

                if (frames > SNDCARD_PERIOD_FRAMES - fill)
                {
                    frames = SNDCARD_PERIOD_FRAMES - fill;
                }

                stream_ringbuf_consume_locked(rb, (uint8_t *)buffer->mAudioData
                                              + fill * COREAUDIO_FRAME_BYTES,
                                              frames * COREAUDIO_FRAME_BYTES);
                cs->tx.status = -RIG_ETIMEOUT;
            }

            pthread_mutex_unlock(&rb->lock);

            if (result == STREAM_TX_STOPPED)
            {
                break;
            }

            if (result == STREAM_TX_PAUSED && fill == 0)
            {
                hl_usleep(SNDCARD_IDLE_MS * 1000);
            }
        }

        if (frames > 0)
        {
            fill_due = fill > 0 ? fill_due : in_audio;
            fill += frames;
            in_audio = 1;
            last_audio_ns = up_ns();
        }

        /* A buffer goes out full, or when there is no more for it. The wait
         * took time: look again whether the queue still has enough. If not,
         * the buffer stays in hand until the queue has been stopped. */
        if (fill == SNDCARD_PERIOD_FRAMES || (fill > 0 && frames == 0))
        {
            play = playback_look(cs, &started);

            if (!started || !playback_may_be_dry(cs, &play))
            {
                what = "enqueue";
                err = playback_enqueue(cs, buffer, fill);
                buffer = NULL;
                fill = 0;
            }
        }
    }

    if (err != noErr)
    {
        coreaudio_fail(cs, what, err);
    }

    return NULL;
}


static int playback_open(struct coreaudio_stream *cs)
{
    memcpy(cs->play.free_buffers, cs->buffers, sizeof(cs->buffers));
    cs->play.free_count = COREAUDIO_BUFFERS;
    cs->running = 1;

    int err = pthread_create(&cs->thread, NULL, coreaudio_playback, cs);

    cs->running = err == 0;
    return err;
}


/* ------------------------------------------------------------------ */
/* Stream callbacks                                                    */
/* ------------------------------------------------------------------ */

/* Every refusal is -RIG_ENAVAIL, a soft error: a sound device that is missing
 * says nothing about the radio, which rigctld would otherwise close and
 * reopen. Each writes one error line, after that of device_notice() if the
 * device went away meanwhile. */
static int coreaudio_open(RIG *rig, struct rig_stream *stream)
{
    const struct rig_stream_state *state = STATE(rig)->stream_state;
    const struct sndcard_names *names = state->fallback_priv;
    int is_rx = stream_type_is_rx(stream->type);
    const char *name = is_rx ? names->capture : names->playback;
    const char *direction = is_rx ? "capture" : "playback";
    struct coreaudio_device *devices;
    int count;
    int named;
    const char *what = "list devices";

    rig_debug(RIG_DEBUG_VERBOSE, "%s: type=%s device=%s\n", __func__,
              stream_type_name(stream->type), name);

    OSStatus err = list_devices(is_rx, &devices, &count);

    if (err != noErr)
    {
        rig_debug(RIG_DEBUG_ERR, "%s: sound device \"%s\": %s: error %d\n",
                  __func__, name, what, (int)err);
        return -RIG_ENAVAIL;
    }

    const struct coreaudio_device *device = find_device(devices, count, name,
                                            &named);

    if (!device)
    {
        char *list = device_list_text(devices, count, named ? name : NULL);
        const char *text = list ? list : "(no memory for the list)";

        if (named)
        {
            rig_debug(RIG_DEBUG_ERR, "%s: sound device \"%s\": %d %s devices "
                      "have this name, use an identifier: %s\n", __func__,
                      name, named, direction, text);
        }
        else if (count)
        {
            rig_debug(RIG_DEBUG_ERR, "%s: sound device \"%s\": no %s device "
                      "has this identifier or name; %s devices: %s\n",
                      __func__, name, direction, direction, text);
        }
        else
        {
            rig_debug(RIG_DEBUG_ERR, "%s: sound device \"%s\": no %s device "
                      "has this identifier or name; no %s devices found\n",
                      __func__, name, direction, direction);
        }

        free(list);
        free_devices(devices, count);
        return -RIG_ENAVAIL;
    }

    struct coreaudio_stream *cs = calloc(1, sizeof(*cs));

    if (cs)
    {
        cs->stream = stream;
        cs->next_sample_time = HUGE_VAL;
        pthread_mutex_init(&cs->lock, NULL);
        pthread_mutex_init(&cs->pause_lock, NULL);
        pthread_cond_init(&cs->idle, NULL);
        pthread_cond_init(&cs->returned, NULL);
        pthread_cond_init(&cs->watch_wake, NULL);
        watch_device(cs, device->id);
        err = coreaudio_new_queue(cs, device->uid, is_rx, &what);

        if (err == noErr && is_rx)
        {
            err = coreaudio_start_input(cs, &what);
        }
        else if (err == noErr)
        {
            /* The queue is started by the first audio. */
            what = "thread";
            err = playback_open(cs);
        }
    }
    else
    {
        what = "stream state";
        err = kAudio_MemFullError;
    }

    free_devices(devices, count);

    if (err != noErr)
    {
        rig_debug(RIG_DEBUG_ERR, "%s: sound device \"%s\": %s: error %d\n",
                  __func__, name, what, (int)err);

        if (cs)
        {
            coreaudio_free(cs);
        }

        return -RIG_ENAVAIL;
    }

    stream->backend_priv = cs;
    return RIG_OK;
}


static int coreaudio_close(RIG *rig, struct rig_stream *stream)
{
    struct coreaudio_stream *cs = stream->backend_priv;

    (void)rig;

    if (cs)
    {
        /* The thread waits for the queue or the ring at most
         * SNDCARD_WAIT_MS. */
        if (cs->running)
        {
            cs->running = 0;
            pthread_join(cs->thread, NULL);
        }

        stream->backend_priv = NULL;
        coreaudio_free(cs);
    }

    return RIG_OK;
}


static int coreaudio_drain(RIG *rig, struct rig_stream *stream, int timeout_ms)
{
    struct coreaudio_stream *cs = stream->backend_priv;

    (void)rig;

    return stream_sndcard_tx_drain(stream, cs && stream_type_is_tx(stream->type)
                                   ? &cs->tx : NULL, timeout_ms);
}


/* A receive queue is paused itself: no thread of ours stands between it and
 * the ring. For a transmit stream there is nothing to do: no more is taken
 * from the ring, and what the queue holds plays out. */
static int coreaudio_pause(RIG *rig, struct rig_stream *stream)
{
    struct coreaudio_stream *cs = stream->backend_priv;

    (void)rig;

    if (!stream_type_is_rx(stream->type))
    {
        return RIG_OK;
    }

    /* Together with the resume, so that paused is what the queue is. */
    pthread_mutex_lock(&cs->pause_lock);
    pthread_mutex_lock(&cs->lock);
    int was_paused = cs->paused;
    cs->paused = 1;
    pthread_mutex_unlock(&cs->lock);

    OSStatus err = was_paused ? noErr : AudioQueuePause(cs->queue);

    if (err != noErr)
    {
        rig_debug(RIG_DEBUG_ERR, "%s: stream %d: error %d\n", __func__,
                  stream->id, (int)err);

        /* It goes on; what came meanwhile was dropped. */
        pthread_mutex_lock(&cs->lock);
        cs->rebase = 1;
        cs->paused = 0;
        pthread_mutex_unlock(&cs->lock);
    }

    pthread_mutex_unlock(&cs->pause_lock);
    return err == noErr ? RIG_OK : -RIG_EIO;
}


static int coreaudio_resume(RIG *rig, struct rig_stream *stream)
{
    struct coreaudio_stream *cs = stream->backend_priv;

    (void)rig;

    if (!stream_type_is_rx(stream->type))
    {
        return RIG_OK;
    }

    pthread_mutex_lock(&cs->pause_lock);
    pthread_mutex_lock(&cs->lock);
    int was_paused = cs->paused;
    pthread_mutex_unlock(&cs->lock);

    OSStatus err = was_paused ? AudioQueueStart(cs->queue, NULL) : noErr;

    if (err != noErr)
    {
        coreaudio_fail(cs, "restart", err);
    }
    else if (was_paused)
    {
        pthread_mutex_lock(&cs->lock);
        cs->rebase = 1;
        cs->paused = 0;
        cs->audio_ns = up_ns();
        pthread_mutex_unlock(&cs->lock);
    }

    pthread_mutex_unlock(&cs->pause_lock);
    return err == noErr ? RIG_OK : -RIG_EIO;
}


const struct rig_stream_ops stream_sndcard_backend_ops =
{
    .stream_open = coreaudio_open,
    .stream_close = coreaudio_close,
    .stream_drain = coreaudio_drain,
    .stream_pause = coreaudio_pause,
    .stream_resume = coreaudio_resume,
};

#endif /* HAVE_COREAUDIO */
