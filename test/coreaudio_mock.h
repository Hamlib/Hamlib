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

/* The test's controls of the stand-in for CoreAudio's devices and audio
 * queues. The calls it stands in for are in coreaudio_test_hooks.h. */

#ifndef COREAUDIO_MOCK_H
#define COREAUDIO_MOCK_H

#include <CoreAudio/CoreAudio.h>
#include <stddef.h>
#include <stdint.h>

/* No devices, no faults, counters 0. Queues that are still open stay, and
 * are still counted as live. */
void coreaudio_mock_reset(void);

/* Name and identifier in UTF-8. The strings are not copied: they must outlive
 * the device (string literals). */
void coreaudio_mock_add_device(const char *name, const char *uid,
                               int in_channels, int out_channels);

/* Queues created and not disposed */
int coreaudio_mock_live_queues(void);

/* The device given to the last queue of that direction, or "". Valid until
 * the next call; for the test's own thread only. */
const char *coreaudio_mock_last_uid(int is_input);

/* The next call of that name, e.g. "AudioQueueNewInput", returns err. One
 * fault waits at a time. */
void coreaudio_mock_fail_next(const char *call, OSStatus err);

/* The same for the call after the next skip calls of that name */
void coreaudio_mock_fail_after(const char *call, int skip, OSStatus err);

/* The next input buffer's sample time is this much further on: audio was
 * lost. */
void coreaudio_mock_lose_input(unsigned frames);

/* From the next input buffer on, the sample times are this much further on
 * (behind, if negative) than the count of the audio, which goes on without a
 * break. */
void coreaudio_mock_step_input_time(double frames);

/* The next input queue that is started gives nothing for this long. What it
 * has by then comes at once, each buffer with the time it was taken at. */
void coreaudio_mock_hold_input(int ms);

/* Unplugged: its queues stop by themselves, IsRunning 0, also those of a
 * device that was lost before. The device listeners are not called;
 * coreaudio_mock_device_notices() does that. */
void coreaudio_mock_remove_device(const char *uid);

/* While stopped, input queues give no buffers, though the device is there and
 * they run. After that the audio goes on where it was, with no burst. */
void coreaudio_mock_stop_input(int stopped);

/* Unplugged, and its queues do not notice: IsRunning stays 1, but they give no
 * more audio. With empty_input an input queue goes on giving buffers, with
 * nothing in them. What an output queue is given it takes without an error, and
 * neither plays it nor gives it back. As for the listeners, see above. */
void coreaudio_mock_lose_device(const char *uid, int empty_input);

/* Call the listeners for the device's being alive, present or not, and then
 * those for the list of devices; with NULL only the latter. They are called on
 * a thread of the stand-in's own and have returned when this returns. */
void coreaudio_mock_device_notices(const char *uid);

/* Call each device listener that was removed since the reset, with the client
 * data it had, on a thread as above. Returns how many there were. */
int coreaudio_mock_late_notices(void);

/* From now on reading whether a device is alive takes this long. */
void coreaudio_mock_slow_alive(int ms);

/* Such reads that have begun and not ended */
int coreaudio_mock_alive_reads(void);

/* Device listeners that were added and not removed */
int coreaudio_mock_device_listeners(void);

/* Calls so far, by name, e.g. "AudioQueuePause" */
int coreaudio_mock_count(const char *call);

/* When the last one was made, in milliseconds of CLOCK_MONOTONIC; -1 for
 * never */
int64_t coreaudio_mock_last_call_ms(const char *call);

/* What the output device played since the reset, in order: a sample counts
 * once its sound is out, some time after its buffer came back. Returns the
 * frames copied. */
size_t coreaudio_mock_played(int16_t *out, size_t max);
size_t coreaudio_mock_played_frames(void);

/* Frames enqueued too late: not played */
size_t coreaudio_mock_dropped_frames(void);

/* Frames of the played buffers that the output callback has been given back
 * and has returned from */
size_t coreaudio_mock_returned_frames(void);

/* Frames of the buffers that an immediate stop took out of an output queue
 * before they were played */
size_t coreaudio_mock_unplayed_frames(void);

/* Frames that waited in the output queue when it was last started */
size_t coreaudio_mock_frames_at_start(void);

/* An asynchronous stop was asked of the device's output queue, and the call
 * of the listener that ends it has not begun. */
int coreaudio_mock_stop_pending(const char *uid);

/* Buffers enqueued between an asynchronous stop and its notice */
size_t coreaudio_mock_enqueued_while_stopping(void);

/* A queue of that direction on the device runs (IsRunning) */
int coreaudio_mock_running(const char *uid, int is_input);

/* The device's open queues return no more buffers and tell nobody. */
void coreaudio_mock_freeze(const char *uid);

/* The device's open queues stop without calling the listener. This is about
 * the stops that were asked for; a lost device's queues do not stop. */
void coreaudio_mock_no_stop_notice(const char *uid);

/* The most that a queue's thread, or the sleep in AudioQueueStart, woke up
 * behind the moment it had planned, in nanoseconds, since the last call of
 * this */
int64_t coreaudio_mock_take_lateness(void);

#endif /* COREAUDIO_MOCK_H */
