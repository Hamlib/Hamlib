# Audio streams from a sound card

Many radios have CAT control on a serial port and their audio on a sound
card. Their Hamlib drivers have no streams, because the CAT link carries no
audio. There are two kinds:

- a radio with an analogue audio connector, behind a sound card interface: a
  Digirig, a SignaLink and the like;
- a radio that is a USB sound card itself, such as the QRP Labs QMX and QMX+
  (one CAT command set for the family, Hamlib model 2057).

The sound card source gives any rig whose driver has no streams the two audio
streams of the streaming subsystem (`HAMLIB_STREAMING.md`), taken from sound
devices that you name. A client sees no difference from a radio whose driver
streams: `\stream_caps`, `\stream_open`, `rig_stream_open()` and
`rigstreamtest` work as usual, also through rigctld and model 2.

It uses ALSA on Linux and CoreAudio on macOS. A build has one of the two:

| System | Needs | Leave it out with |
|---|---|---|
| Linux | alsa-lib (`libasound2-dev` in Debian) | `--without-alsa` |
| macOS | AudioToolbox, part of the system's SDK | `--without-coreaudio` |

The summary of `configure` has a line "With sound card streams", which says
`ALSA`, `CoreAudio` or `no`. There is no backend for other systems. `configure`
looks for ALSA by itself only in a build for Linux, Android not included. For
another system that has alsa-lib, `--with-alsa` makes it look; no such build
was tried. A build for macOS never uses ALSA. In a build without a backend the
two tokens below do not exist.

The code is in `src/stream_sndcard.c`, which both systems share, and in
`src/stream_sndcard_alsa.c` and `src/stream_sndcard_coreaudio.c`.

## On both systems

### Choosing the devices

Two configuration tokens, both empty by default:

| Token                     | Gives the stream | Value               |
|---------------------------|------------------|---------------------|
| `stream_sndcard_capture`  | `AUDIO_RX`       | The capture device  |
| `stream_sndcard_playback` | `AUDIO_TX`       | The playback device |

What a device is called differs between the systems; see "Linux (ALSA)" and
"macOS (CoreAudio)" below.

**Spaces and commas.** `rigctld -C` splits its argument at commas and ends a
value at a space. Write such a character as `%` and its two hexadecimal digits:

| Device                 | Written as                 |
|------------------------|----------------------------|
| `USB Audio Device`     | `USB%20Audio%20Device`     |
| `plughw:CARD=QMX,DEV=0`| `plughw:CARD=QMX%2CDEV=0`  |

`%25` is a percent sign. `%00`, and a `%` without two hexadecimal digits after
it, stay as written. Names given with `rig_set_conf()` are decoded too, when the
rig is opened.

**Length.** A value has at most 127 characters as written; a longer one is
refused. `rigctld -C` takes only the first 99 characters of a value and drops
the rest.

**A misspelt token.** `rigctld -C` goes on after a token it does not know. A
misspelt `stream_sndcard_capture`, or a build without a backend, gives a
rigctld that starts and has no audio. The message "no such token" appears only
with `-vv` or more. To see what was understood, ask rigctld:
`rigctl -m 2 -r 127.0.0.1:4532 1` prints the capabilities, whose stream lines
name `AUDIO_RX` and `AUDIO_TX`, each only if its token was taken.

**When the names are used.** They are read when the rig is opened. Setting a
token on an open rig changes nothing until the rig is opened again. The devices
are opened with the streams, not with the rig, so a sound device may be plugged
in after rigctld has started.

**The source is a fallback.** A driver that has streams of its own keeps them,
and the tokens then have no effect.

### What it offers

One `AUDIO_RX` stream and one `AUDIO_TX` stream at a time: 48000 Hz, one
channel, `PCM_S16`. Hamlib converts to the other sample formats and to two
channels as for every stream, and to other sample rates in a build with
libsamplerate.

At most 80 ms of transmit audio is queued in the device; ALSA may choose
another size if the device does not allow this one. Playing starts when 40 ms
are queued. Less than that is played after 50 ms without more audio, at the end
of a burst marked with `EOB`, or in a drain.

What can go wrong, and how it shows:

| Event | Reported as |
|---|---|
| The device is missing or refuses to open | The open returns `-RIG_ENAVAIL`, and rigctld logs one error line, which shows only with `-vv` or more. rigctld keeps the radio open and CAT goes on. |
| Receive audio was lost before Hamlib got it | Silence for the lost audio, `overruns` and `concealed_samples_overrun` in the statistics, a time anchor marked as a discontinuity |
| Transmit audio came too late (underrun) | One `UNDERRUN` write-status event and one count in `underruns` for each time. The end of a burst marked with `EOB`, a pause and a mute are not underruns, nor is the end of the audio in a drain. |
| The device goes away | The stream fails: reads and writes return `-RIG_EIO`. Close it and open it again. |

A client that stops writing without an `EOB` mark and without a drain gets one
underrun at its last sample: the source cannot know that no more was meant to
come.

`rig_stream_drain()` waits until the device has played everything. If its
timeout passes first, it returns `-RIG_ETIMEOUT`. rigctld's `\stream_drain`
waits at most 1 s. Closing a stream without a drain drops what is not played
yet. A close waits at most about 100 ms for the stream's own thread, and then
for the system to close the device.

### What it does not do

- **Mixer and levels.** Levels, switches and input selection stay as they are.
  Set them with the system's own tools.
- **PTT.** The source never keys the radio. The application does, with
  `rig_set_ptt()`, or with stream metadata as `HAMLIB_STREAMING.md` describes.
- **Timed transmit.** The streams have no timed-transmit flags.
- **I/Q.** A radio that puts I/Q on its sound card gets no I/Q streams.
- **Time from the radio.** Capture times are the host's clock.

## Linux (ALSA)

The value of a token is an ALSA PCM name. `arecord -L` lists the names for
capture, `aplay -L` those for playback.

```
rigctld -m 2057 -r /dev/ttyACM0 \
    -C stream_sndcard_capture=plughw:CARD=QMX,stream_sndcard_playback=plughw:CARD=QMX
```

- **`plughw:` or `hw:`.** The device is asked for exactly 48000 Hz, one channel
  and `PCM_S16`, and the open fails if it cannot do that. A `hw:` device that
  has only stereo or only another rate is such a case; `plughw:` or a `plug`
  device converts.
- **A device with two channels.** Through `plughw:`, receive audio is the mean
  of the two channels, and transmit audio goes to both. This is what alsa-lib's
  `plug` conversion does unless its `route_policy` says otherwise. It was tried
  with alsa-lib 1.2.14 on its `file` device, not on a sound card.
- **A name with a comma** needs `%2C` in `rigctld -C`:
  `plughw:CARD=QMX%2CDEV=0`. `,DEV=0` is the default and can also be left out.
- **A device that another program holds** is not waited for: the open fails.
- **Buffers.** The device buffer is 40 ms for receive and 80 ms for transmit,
  where the device allows it. The device starts when half of the transmit
  buffer is filled. While it plays, a writer at the real pace may be late by
  that cushion, 40 ms, before the device runs dry.
- **An underrun** is the device running dry. What it plays before it stops is
  silence, not old audio.
- **The computer was suspended.** Playing goes on where it stopped if the
  device can resume. If not, it starts afresh, and audio lost that way is an
  underrun.
- **Levels** are set with `alsamixer`.

## macOS (CoreAudio)

### Naming the device

The value of a token is the device's name or its identifier. CoreAudio gives
each device an identifier, a longer text.

- The identifier is tried first, then the name.
- The value must be equal to it character for character, upper and lower case
  included. A part of a name does not fit.
- Each token looks only at devices with channels in its direction. A radio that
  appears as two devices with one name, one for each direction, can therefore
  be named by that name in both tokens.
- If no device fits, or several devices have the name, the open is refused with
  `-RIG_ENAVAIL`. The error line in rigctld's log (`-vv` or more) lists the
  devices that come into question, each with its name and identifier.

Audio MIDI Setup shows the names. To see the identifiers, name a device that
does not exist, start rigctld with `-vv` and open the stream: the error line
then lists all devices of that direction, and none is opened.
`tests/rigstreamtest-sndcard-hw.sh record` does this and prints the line:

```
SNDCARD_CAPTURE='no such device' tests/rigstreamtest-sndcard-hw.sh record
```

An example with a made-up name for capture and a made-up identifier for
playback:

```
rigctld -m 2057 -r /dev/cu.usbmodemEXAMPLE \
    -C stream_sndcard_capture=Example%20Transceiver,stream_sndcard_playback=ExampleEngine:Example%20Maker:Example%20Transceiver:1234:2
```

An identifier may be too long for the 99 characters of `rigctld -C` once its
spaces are written as `%20`. The name is usually shorter. The identifier of one
USB sound card interface had 73 characters, 83 as written for `-C`.

### Format, channels and levels

The source asks the system's audio queue for 48000 Hz, one channel, 16 bit, and
the system converts. With a virtual loopback device set to 44100 Hz and then to
96000 Hz, a tone played and recorded through the source for 10 s was in every
10 ms window, no audio was lost, and the level was 0.3 % and 0.2 % below the
level sent. The source does not change the device's own settings, and it does
not ask to have the device for itself alone.

On a device with two channels, receive audio is the device's first channel, and
transmit audio goes to both. This was measured on two virtual loopback devices.

Levels are left alone. A virtual loopback device can have a level of its own:
one returned a tone 22 dB down.

### Transmit

Buffers and start are as described under "What it offers". One thing differs
from Linux. An audio queue that has run dry drops, without an error, the audio
it is given next. So the source never adds audio to a queue that may be dry:

- Audio that arrives when fewer than 20 ms are left in the queue waits until
  the queue has been stopped and started again. The transmission gets a hole,
  and it counts as one underrun, also while a drain waits. After a burst that
  was ended with `EOB` it is not an underrun. The late audio itself is played.
- A writer at the real pace may therefore be late by 20 ms on macOS. On Linux
  it is the whole cushion of 40 ms. The difference comes from the queue: it
  takes audio ahead of the moment it plays it, so the source stops adding audio
  when fewer than two periods of 10 ms are left.
- When the audio ends and nothing more comes, the source lets the queue play
  what it has and stop, so the device does not keep running between
  transmissions. The next audio starts it again.

A drain returns when everything written has been played and the queue has said
that it stopped, or at its timeout. The queue is asked to stop only when nothing
more is waiting and it has nearly run out. If it does not say within 500 ms that
it stopped, the source logs a warning and stops it at once.

`rig_stream_drain()` ends the burst and keeps other writers out until it
returns. rigctld's `\stream_drain` does not: audio that still arrives is played
like any other. In 12 of 12 runs on a virtual loopback device, with such a drain
called 100 to 290 ms into 300 ms of audio written in blocks of 10 ms, there was
no hole, and the drain returned after the audio had ended.

### A device that goes away

A stream fails when its queue stops by itself or refuses a buffer, and when the
system says that its device is gone: the source listens for the system's notice
that the device is no longer alive and for a change of the list of devices. The
queue's own notice is not enough. With that alone, one of two receive streams
whose USB device was unplugged stayed silent without an error.

No notice is relied on alone. A transmit stream also fails when the queue
returns no buffer for one second. A receive stream that has had no audio for
one second asks whether its device is still there, and fails if it is not. A
receive device that is still there but delivers no audio is not failed: the
source logs one warning and the stream goes on.

A stream that has failed stays failed. A device that is plugged in again is a
new device to the system, so the stream is closed and a new one is opened. At
the verbose debug level each of these signs leaves a line.

### Microphone permission

macOS lets a program record only after the user has allowed it, for the
application that started the program: the terminal, for a rigctld started
there.

The source does not detect a missing permission. What the open returns without
it, and what audio then comes, was not measured. If a receive stream delivers
only zeros, check this permission first. rigctld opens a stream while its other
clients wait; whether the open waits for the answer to the system's question
was not measured either.

### What was measured

All figures are from one Mac with macOS 27.3. They were taken with devices at
48000 Hz, but for the run at two other rates under "Format, channels and
levels", and without a transmission. They say what to expect, not what is
guaranteed.

With test programs that use an audio queue in the same format, with the same
10 ms buffers, but not the source itself:

| What | Virtual loopback device | USB sound card interface |
|---|---|---|
| Receive: the start call returns after | 69 ms | 119 ms |
| Receive: first audio after | 79 ms | 128 ms |
| Transmit: the start call takes, first time in a process | 87 ms | not measured |
| Transmit: the start call takes, later | 14 ms | not measured |
| Transmit: an immediate stop takes | 2 to 12 ms | not measured |

- **Lost receive audio:** none on a virtual loopback device, with the queue's
  callback held up for 2 s. The audio came afterwards in a burst.
- **Round trip, both directions together:** 137 to 168 ms through one virtual
  loopback device, 143 to 174 ms for the first audio after a start. That device
  delays the sound by about 100 ms itself. Through another one the first sound
  was back 52 to 57 ms after the first audio was given to a stopped queue.
- **The end of the sound:** through that second device, the sound ended 28 ms
  after the queue had given back its last buffer. The queue's notice that it
  had stopped, which a drain waits for, came 42 to 47 ms after the last sound.
- **Latency as the system reports it,** not measured as sound: 12.8 ms for the
  output and 13.8 ms for the input of a USB sound card interface and of a
  radio's own USB sound card.

With the source itself, through a virtual loopback device:

- 3 s of audio written in blocks of 10 ms at the real pace came back without a
  hole.
- 100 ms of audio was written at once, and the next audio came later. Up to
  96 ms later there was no hole in five runs. From 97 to 106 ms later there
  was a hole of 28 or 39 ms in some of the runs, from 107 ms on in most. At
  120 ms the hole was 28 to 49 ms long, at 140 ms 49 to 60 ms, at 160 ms 81 to
  92 ms. Each hole counted as an underrun, and no audio was lost.
- Closing both streams and the rig took 81 to 165 ms in eight runs.

With the source itself, receiving from a USB sound card interface through
rigctld, the plug was pulled five times:

- Each time the stream failed at the system's notice that the device was no
  longer alive, and the client was told. The notice of the changed list of
  devices followed within 0.1 ms.
- Each recording holds audio up to its last sample.
- Each time a new stream opened once the plug was back.

Not measured:

- recording without the microphone permission;
- a transmit stream whose device is unplugged, and the receive check that
  needs no notice, on a real device: at every unplug the system's notice came
  first. Both were tried only with a stand-in for the audio queue;
- the system going to sleep. This document makes no claim about it;
- a real sound card at another rate than 48000 Hz, and a device whose rate is
  changed while a stream runs;
- how far ahead of the moment it plays it the queue takes its audio. The
  source allows 20 ms, counted by the buffers the queue has given back;
- the latency of each direction by itself;
- a transmit stream into a radio.

## What it was tested with

`make check` in the last column means that automated tests cover it. The rows
with real devices were run by hand on one Mac (macOS 27.3) with
`tests/rigstreamtest-sndcard-hw.sh`, the unplug row with `rigctld` and
`rigstreamtest`.

| System | Sound device | Radio | What was run | Result |
|---|---|---|---|---|
| Linux (Debian 13, arm64, in a container) | ALSA `null` and `file` devices | none | receive, transmit, a tone received and played, device faults by stand-in functions | `make check` |
| macOS | a stand-in for the audio queue, inside the unit test | none | lookup, receive, transmit, pause, lost audio, device gone | `make check` |
| macOS | virtual loopback device (VB-Cable), by name and by identifier | none | `loopback`, 10 s | The tone in every 10 ms window (1808 and 1849 windows), at the level sent. No receive audio lost, no underrun while the tone played. |
| macOS | the same device, set to 44100 Hz and then to 96000 Hz | none | `loopback`, 10 s | The tone in every 10 ms window (1800 and 1804 windows), 0.3 % and 0.2 % below the level sent. No receive audio lost, no underrun while the tone played. |
| macOS | virtual loopback device (Loopback by Rogue Amoeba), by name and by identifier | none | `loopback`, 10 s | The tone in every 10 ms window (1848 and 1800 windows), 21.8 dB below the level sent, which is this device's own level. No receive audio lost, no underrun while the tone played. |
| macOS | USB sound card interface (a Digirig) | an HF transceiver with an audio connector; receive audio only, no CAT port | `record`, 10 s | 481790 frames, no gap, no overrun, peak 0.43 of full scale |
| macOS | the radio's own USB sound card | QRP Labs QMX, CAT through the same rigctld (model 2057, RTS and DTR off) | `record`, 10 s, and a frequency read | The frequency was read. 520670 frames, no gap, no overrun. The audio was almost silence, see below. |
| macOS, Linux | any | any | transmit audio into a radio | not tested |
| macOS | USB sound card interface (a Digirig) | an HF transceiver with an audio connector; receive audio only, no CAT port | receive through rigctld (dummy rig), the USB plug pulled during the stream, five times | The stream failed each time and the client was told. Audio up to the last sample of each recording. A new stream opened after the plug was back. |
| macOS | any | any | a device unplugged during a transmit stream | not tested |
| Linux | a real sound card | any | any | not tested |
| Windows | no backend | none | nothing | not tested |

- The QMX delivered almost silence in its run, a peak of 2 of 32768. A plain
  recorder outside Hamlib read about the same from the device. The row shows the
  stream and CAT together, not audio quality.
- One more run on VB-Cable failed. That device keeps the end of what was played
  into it and gives it to the next recording, so the script's recording of the
  silence began with 139 ms of the tone from the run before. The run passed
  after a recording had read that out. The script now leaves the first half
  second of that recording out. With that change two runs in a row on the
  device passed; the second one's recording of the silence began with the tone
  of the first.
- A macOS build with `--without-coreaudio` has no backend and no tokens. The
  source's unit test passed in it.

## Trying it

### Without a radio or a sound card, on Linux

ALSA's `null` device captures silence and discards what is played. Model 6
("Dummy No VFO") has no streams and needs no radio:

```
tests/rigctld -m 6 -T 127.0.0.1 -t 4532 \
    -C stream_sndcard_capture=null,stream_sndcard_playback=null

tests/rigstreamtest -m 2 -r 127.0.0.1:4532 -t audio_rx -s 48000 -c 1 -d 3
tests/rigstreamtest -m 2 -r 127.0.0.1:4532 -t audio_tx -s 48000 -c 1 -d 3
```

`rigstreamtest` defaults to 24000 Hz, which needs libsamplerate; hence
`-s 48000`.

### With real devices

`tests/rigstreamtest-sndcard-hw.sh` is started by hand and is never part of
`make check`. It starts rigctld itself, with model 6 unless told otherwise, and
sends no PTT command. Opening a serial port can raise its RTS and DTR lines,
though, and some radios and interfaces key on them: if you give the script a
radio's CAT port, switch both off with `rts_state=OFF,dtr_state=OFF`, as the
example at the top of the script does. Write device names as the system shows
them: the script writes `%XX` itself.

Record from a device for 10 s and report the level. This plays nothing:

```
SNDCARD_CAPTURE='Example USB Audio' tests/rigstreamtest-sndcard-hw.sh record
```

**Warning: `loopback` plays the tone, at half of full scale, into the device
named in `SNDCARD_PLAYBACK`. Never name a radio's sound card there unless you
intend to transmit.** A radio that keys on audio (VOX), or that is already
transmitting, sends the tone out.

Play a 1 kHz tone into a loopback device, or through a cable, and look for it
in what comes back:

```
SNDCARD_CAPTURE='Example Loopback' SNDCARD_PLAYBACK='Example Loopback' \
    tests/rigstreamtest-sndcard-hw.sh loopback
```

Before the tone the script records the device for 2 s without playing. It
does not judge the first half second of that recording. If the rest is
louder than 0.002 of full scale, the run fails and says so: something plays
into the device, or the device still holds old audio.

The comment at the top of the script describes its other settings, among them
how to run it with a radio's CAT port. Interrupted during a run on macOS with
Ctrl-C, TERM or HUP, it ended within a second and left no rigctld behind (four
tries).

### The automated tests

- `test/test_stream_sndcard.c` tests the shared part, and in a build with ALSA
  the ALSA backend on the `null` device, with stand-in functions for device
  faults.
- `test/test_stream_sndcard_coreaudio.c` tests the CoreAudio backend on a
  stand-in for the audio queue. It is built only on macOS with CoreAudio, and
  it opens no sound device. The cases that depend on real time are judged
  only when the machine kept time, and say so in their output otherwise.
- `tests/rigstreamtest-sndcard.sh` runs rigctld and `rigstreamtest` on ALSA's
  `null` and `file` devices, and with a device that does not exist. It is
  skipped in a build without ALSA.
