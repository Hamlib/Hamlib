#!/bin/sh
# System test for the sound card stream source (src/stream_sndcard.c,
# src/stream_sndcard_alsa.c): rigctld serves a model without streams from
# ALSA's own null and file devices, and rigstreamtest is the client. No sound
# hardware and no radio are needed.
#
# Skipped (exit 77) in a build without ALSA and where alsa-lib has no null
# device. Where ALSA's configuration is not in /usr/share/alsa/alsa.conf, the
# part with the tone is left out and says so.
#
# Part of "make check". The programs are taken from the current directory,
# which is the build tree's tests/, unless RIGCTL, RIGCTLD and RIGSTREAMTEST name them.

RIGCTL=${RIGCTL:-./rigctl}
RIGCTLD=${RIGCTLD:-./rigctld}
RIGSTREAMTEST=${RIGSTREAMTEST:-./rigstreamtest}

# Model 6, "Dummy No VFO": opens without a device and has no streams
MODEL=6

if [ ! -x "$RIGCTL" ] || [ ! -x "$RIGCTLD" ] || [ ! -x "$RIGSTREAMTEST" ]; then
    echo "FAIL: rigctl, rigctld or rigstreamtest not found in the current directory"
    exit 1
fi

config=${HAMLIB_CONFIG_H:-../include/hamlib/config.h}

if ! grep -q '^#define HAVE_ALSA 1' "$config" 2>/dev/null; then
    echo "SKIP: built without ALSA"
    exit 77
fi

if command -v aplay >/dev/null 2>&1 && ! aplay -L 2>/dev/null | grep -q '^null$'
then
    echo "SKIP: ALSA has no null device here"
    exit 77
fi

if ! command -v python3 >/dev/null 2>&1; then
    echo "SKIP: python3 (the TCP client of this test) not found"
    exit 77
fi

tmp_dir=$(mktemp -d "${TMPDIR:-/tmp}/rigstreamtest-sndcard.XXXXXX") || exit 1
server=

stop_server()
{
    if [ -n "$server" ]; then
        kill "$server" 2>/dev/null
        wait "$server" 2>/dev/null
        server=
    fi
}

trap 'stop_server; rm -rf "$tmp_dir"' 0
trap 'exit 1' 1 2 3 15

fail()
{
    echo "FAIL ($1): $2"
    test -f "$tmp_dir/out" && cat "$tmp_dir/out"
    echo "--- rigctld:"
    test -f "$tmp_dir/log" && tail -40 "$tmp_dir/log"
    exit 1
}

# Sends the lines of $1 on one connection and prints what comes back.
ask()
{
    python3 - "$port" "$1" <<'PY'
import socket, sys
s = socket.create_connection(("127.0.0.1", int(sys.argv[1])), 5)
s.settimeout(5)
for line in sys.argv[2].split("|"):
    s.sendall(line.encode() + b"\n")
    reply = b""
    while b"RPRT " not in reply or not reply.endswith(b"\n"):
        part = s.recv(4096)
        if not part:
            sys.exit("connection closed after " + line)
        reply += part
    sys.stdout.write(reply.decode())
PY
}

# start_server <model> <capture> <playback>
start_server()
{
    stop_server
    port=$(python3 -c 'import socket
s = socket.socket(); s.bind(("127.0.0.1", 0)); print(s.getsockname()[1])')
    "$RIGCTLD" -m "$1" -T 127.0.0.1 -t "$port" -vvvvv \
        -C "stream_sndcard_capture=$2,stream_sndcard_playback=$3" \
        >"$tmp_dir/log" 2>&1 &
    server=$!
    tries=0

    until ask '+\get_freq' >/dev/null 2>&1; do
        tries=$((tries + 1))

        if [ $tries -ge 50 ] || ! kill -0 "$server" 2>/dev/null; then
            fail "start" "rigctld -m $1 does not answer"
        fi

        sleep 0.1
    done
}

# stream <description> <rigstreamtest options...>
stream()
{
    desc=$1
    shift
    attempt=1

    while :; do
        reason=
        "$RIGSTREAMTEST" -m 2 -r "127.0.0.1:$port" -s 48000 -c 1 "$@" \
            >"$tmp_dir/out" 2>&1 || reason="non-zero exit"

        grep -q 'Done (result=0)\.' "$tmp_dir/out" ||
            reason="missing clean-shutdown marker"

        # Audio losses are in the last progress line.
        last=$(tr '\r' '\n' <"$tmp_dir/out" | grep 'gaps=' | tail -1)

        case $desc in
        audio_rx*)
            case "$last " in
            *overruns=0[!0-9]*) ;;
            *) reason="overruns: $last" ;;
            esac

            case "$last " in
            *gaps=0[!0-9]*) ;;
            *) reason="gaps: $last" ;;
            esac
            ;;
        esac

        if [ -z "$reason" ]; then
            echo "ok: $desc"
            return
        fi

        # As in rigstreamtest-dummy.sh: an oversubscribed CI runner gets one
        # more try, a local run does not.
        if [ -z "$CI" ] || [ $attempt -ne 1 ]; then
            fail "$desc" "$reason"
        fi

        echo "Retrying $desc once (CI runner timing): $reason"
        attempt=2
    done
}

# What the server says it has
start_server $MODEL null null
ask '+\stream_caps' >"$tmp_dir/out"

for type in AUDIO_RX AUDIO_TX; do
    grep "$type" "$tmp_dir/out" | grep 48000 | grep -q PCM_S16 ||
        fail "stream_caps" "no $type at 48000 Hz"
done

"$RIGSTREAMTEST" -m 2 -r "127.0.0.1:$port" -s 48000 -c 1 -t audio_rx \
    --format s16 --require-native -d 1 >"$tmp_dir/out" 2>&1
grep -q 'Done (result=0)\.' "$tmp_dir/out" ||
    fail "native" "PCM_S16, one channel, 48000 Hz is not native"
echo "ok: stream_caps"

# ... and what a network client's dump of the open rig shows
"$RIGCTL" -m 2 -r "127.0.0.1:$port" 1 >"$tmp_dir/out" 2>&1
grep -q '^Has data streaming support: Y' "$tmp_dir/out" &&
    grep -q 'type=AUDIO_TX' "$tmp_dir/out" ||
    fail "state dump" "a network client sees no streams"
echo "ok: state dump of a network client"

stream "audio_rx null" -t audio_rx -d 3
stream "audio_tx null" -t audio_tx -d 3

# rigctld cuts a value at a space and a comma; %XX stands for such a character,
# here for the last one of "null".
start_server $MODEL 'nul%6C' 'nul%6C'
stream "audio_rx decoded name" -t audio_rx -d 1

# peak <file> <bytes to skip>: the largest S16 sample, as a part of full scale
peak()
{
    od -An -v -td2 -j "$2" "$1" | awk '
        { for (i = 1; i <= NF; i++) { v = $i < 0 ? -$i : $i; if (v > m) m = v } }
        END { printf "%.3f\n", m / 32768 }'
}

# A tone through ALSA's file device, in both directions. The two devices are
# added to ALSA's own configuration, which has to be named.
tone_cases()
{
    # A 1 kHz tone, amplitude 0.5, that the file device reads as its capture:
    # one period is 48 samples, doubled 14 times to 16 s of raw S16_LE.
    tone=$(awk 'BEGIN { for (i = 0; i < 48; i++) {
        v = int(16384 * sin(i * 3.14159265358979 / 24)); if (v < 0) v += 65536
        printf "\\%03o\\%03o", v % 256, int(v / 256) } }')
    printf "$tone" >"$tmp_dir/tone.raw"
    i=0

    while [ $i -lt 14 ]; do
        cat "$tmp_dir/tone.raw" "$tmp_dir/tone.raw" >"$tmp_dir/twice"
        mv "$tmp_dir/twice" "$tmp_dir/tone.raw"
        i=$((i + 1))
    done

    cat >"$tmp_dir/asound.conf" <<CONF
pcm.hamlib_test_tone {
    type file
    slave.pcm "null"
    file "/dev/null"
    infile "$tmp_dir/tone.raw"
    format "raw"
}
pcm.hamlib_test_out {
    type file
    slave.pcm "null"
    file "$tmp_dir/played.raw"
    format "raw"
}
CONF

    ALSA_CONFIG_PATH="$alsa_conf:$tmp_dir/asound.conf"
    export ALSA_CONFIG_PATH

    start_server $MODEL hamlib_test_tone hamlib_test_out
    stream "audio_rx tone" -t audio_rx -d 2 -w "$tmp_dir/rx.wav"
    level=$(peak "$tmp_dir/rx.wav" 44)
    awk "BEGIN { exit !($level > 0.4 && $level < 0.6) }" ||
        fail "tone" "received peak is $level, not 0.5"
    echo "ok: received peak $level"

    stream "audio_tx file" -t audio_tx -d 2
    stop_server
    level=$(peak "$tmp_dir/played.raw" 0)
    awk "BEGIN { exit !($level > 0.1) }" || fail "tone" "played peak is $level"
    echo "ok: played peak $level"
}

alsa_conf=/usr/share/alsa/alsa.conf

if [ -r "$alsa_conf" ]; then
    tone_cases
else
    echo "skipped: the tone through ALSA's file device: no $alsa_conf here"
fi

# A device that does not exist: the stream is refused, the radio stays open.
start_server $MODEL no_such_pcm null
ask '+\stream_open AUDIO_RX PCM_S16 48000 channels=1|+\get_freq' \
    >"$tmp_dir/out" 2>&1 || fail "no such device" "the connection ended"
grep -q 'RPRT -11' "$tmp_dir/out" ||
    fail "no such device" "the open is not refused with -11"
[ "$(tail -1 "$tmp_dir/out")" = "RPRT 0" ] ||
    fail "no such device" "get_freq does not answer after the refusal"
sleep 1.5
opened=$(grep -c 'rig_open_with_thread_start entered' "$tmp_dir/log")
[ "$opened" -eq 1 ] || fail "no such device" "rig_open ran $opened times"
grep -q 'rig_close retcode\|rig_open retcode' "$tmp_dir/log" &&
    fail "no such device" "rigctld reopened the radio"
echo "ok: no such device"

# A model with streams of its own keeps all of them.
start_server 1 null null
ask '+\stream_caps' >"$tmp_dir/out"

for type in AUDIO_RX AUDIO_TX IQ_RX IQ_TX; do
    grep -q "$type" "$tmp_dir/out" ||
        fail "own streams" "the dummy radio has no $type any more"
done

echo "ok: a model's own streams"
echo "All rigstreamtest sound card tests passed."
