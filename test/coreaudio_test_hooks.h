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

/* The AudioObject and AudioQueue calls of src/stream_sndcard_coreaudio.c as
 * its copy in the test program makes them, with Apple's signatures. */

#ifndef COREAUDIO_TEST_HOOKS_H
#define COREAUDIO_TEST_HOOKS_H

#include <AudioToolbox/AudioQueue.h>
#include <CoreAudio/CoreAudio.h>

OSStatus coreaudio_test_AudioObjectGetPropertyDataSize(
    AudioObjectID object, const AudioObjectPropertyAddress *address,
    UInt32 qualifier_size, const void *qualifier, UInt32 *size);
OSStatus coreaudio_test_AudioObjectGetPropertyData(
    AudioObjectID object, const AudioObjectPropertyAddress *address,
    UInt32 qualifier_size, const void *qualifier, UInt32 *size, void *data);
OSStatus coreaudio_test_AudioObjectAddPropertyListener(
    AudioObjectID object, const AudioObjectPropertyAddress *address,
    AudioObjectPropertyListenerProc proc, void *user);
OSStatus coreaudio_test_AudioObjectRemovePropertyListener(
    AudioObjectID object, const AudioObjectPropertyAddress *address,
    AudioObjectPropertyListenerProc proc, void *user);

OSStatus coreaudio_test_AudioQueueNewInput(
    const AudioStreamBasicDescription *format, AudioQueueInputCallback proc,
    void *user, CFRunLoopRef run_loop, CFStringRef run_loop_mode, UInt32 flags,
    AudioQueueRef *queue);
OSStatus coreaudio_test_AudioQueueNewOutput(
    const AudioStreamBasicDescription *format, AudioQueueOutputCallback proc,
    void *user, CFRunLoopRef run_loop, CFStringRef run_loop_mode, UInt32 flags,
    AudioQueueRef *queue);
OSStatus coreaudio_test_AudioQueueSetProperty(
    AudioQueueRef queue, AudioQueuePropertyID id, const void *data,
    UInt32 size);
OSStatus coreaudio_test_AudioQueueGetProperty(
    AudioQueueRef queue, AudioQueuePropertyID id, void *data, UInt32 *size);
OSStatus coreaudio_test_AudioQueueAddPropertyListener(
    AudioQueueRef queue, AudioQueuePropertyID id,
    AudioQueuePropertyListenerProc proc, void *user);
OSStatus coreaudio_test_AudioQueueAllocateBuffer(
    AudioQueueRef queue, UInt32 size, AudioQueueBufferRef *buffer);
OSStatus coreaudio_test_AudioQueueEnqueueBuffer(
    AudioQueueRef queue, AudioQueueBufferRef buffer, UInt32 descriptions,
    const AudioStreamPacketDescription *description);
OSStatus coreaudio_test_AudioQueueStart(
    AudioQueueRef queue, const AudioTimeStamp *start_time);
OSStatus coreaudio_test_AudioQueuePause(AudioQueueRef queue);
OSStatus coreaudio_test_AudioQueueStop(AudioQueueRef queue, Boolean immediate);
OSStatus coreaudio_test_AudioQueueDispose(AudioQueueRef queue,
        Boolean immediate);
OSStatus coreaudio_test_AudioQueueGetCurrentTime(
    AudioQueueRef queue, AudioQueueTimelineRef timeline, AudioTimeStamp *time,
    Boolean *discontinuity);

#endif /* COREAUDIO_TEST_HOOKS_H */
