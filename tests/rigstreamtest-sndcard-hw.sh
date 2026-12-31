#!/bin/sh
# Runs of the sound card stream source on real devices, started by hand. Not
# part of "make check": it needs sound hardware, and somebody who knows what is
# connected to it.
#
# Usage: rigstreamtest-sndcard-hw.sh record
#        rigstreamtest-sndcard-hw.sh loopback
#        rigstreamtest-sndcard-hw.sh analyse LOOP.wav [QUIET.wav]
#
# Exit status: 0 for PASS, 1 for FAIL, 2 for a usage error.
#
# record    Starts rigctld with the capture device, records SNDCARD_SECS
#           seconds through it and reports the level. It passes when nothing
#           was lost and the recording is not silence. It plays nothing.
#
# loopback  First records 2 to 3 s with nothing played, which shows the device's
#           own silence; the first half second of that is not judged, because a
#           loopback device may still hold the end of what was played into it
#           before. Then it PLAYS A 1 kHz TONE AT HALF OF FULL SCALE INTO THE
#           PLAYBACK DEVICE and looks for the tone in what comes back through
#           the capture device (a loopback device, or a cable). Name a radio's
#           sound card as SNDCARD_PLAYBACK only if you mean to send audio into
#           the radio: a radio that transmits on audio (VOX), or that is
#           already transmitting, sends the tone out.
#
# analyse   The verdict of "loopback" on a kept recording (16 bit, one channel,
#           48000 Hz, as this script records them): the tone must be there in
#           every window of 10 ms, one every 5 ms, above the level of QUIET.wav
#           if one is given, so that a hole longer than about 2 ms fails. The
#           level that was sent is not expected back. QUIET.wav itself must be
#           quiet after its first half second: an rms level above 0.002 of full
#           scale fails. No device is opened.
#
# The script never keys a radio: it sends no PTT command. Opening a serial port
# can raise its RTS and DTR lines, though, and some radios and interfaces key on
# them; where SNDCARD_RIGCTLD_ARGS names a port, switch the lines off as in the
# example below.
#
# On macOS a device is named by its identifier or its name. Naming a device
# that does not exist lists the devices with their identifiers, and opens none.
# The program that starts the script needs permission to use the microphone.
#
# Environment:
#   SNDCARD_CAPTURE        capture device, plain name or identifier
#                          (record, loopback)
#   SNDCARD_PLAYBACK       playback device (loopback)
#   SNDCARD_SECS           seconds of audio (10; loopback needs at least 3). A run,
#                          and the tone with it, lasts up to a second longer
#   SNDCARD_RIGCTLD_ARGS   arguments for rigctld in place of "-m 6", a dummy
#                          model without streams and without a CAT port; split
#                          at spaces
#   SNDCARD_ALLOW_SILENCE  record: a recording of only zeros is not a failure
#   SNDCARD_OUT            directory for recordings and logs, which are kept (a
#                          new one under $TMPDIR or /tmp, printed)
#   RIGCTLD, RIGSTREAMTEST the programs (./ first, then the script's directory,
#                          then PATH)
#
# Write device names as the system shows them, without %XX: the script writes
# every character but letters, digits and - . _ ~ that way itself. rigctld
# takes at most 99 characters of the result; a device's name is usually shorter
# than its identifier.
#
# Examples, with made-up names:
#
#   SNDCARD_CAPTURE='Example USB Audio' rigstreamtest-sndcard-hw.sh record
#
#   # receive audio and CAT through one rigctld, RTS and DTR off
#   SNDCARD_CAPTURE='Example Transceiver' \
#   SNDCARD_RIGCTLD_ARGS='-m 2057 -r /dev/ttyEXAMPLE -C rts_state=OFF,dtr_state=OFF' \
#       rigstreamtest-sndcard-hw.sh record
#
#   SNDCARD_CAPTURE='Example Loopback' SNDCARD_PLAYBACK='Example Loopback' \
#       rigstreamtest-sndcard-hw.sh loopback
#
#   rigstreamtest-sndcard-hw.sh analyse loop.wav quiet.wav

usage()
{
    # The comment above, up to the first empty line
    sed -n '2,/^$/s/^# \{0,1\}//p' "$0" >&2
    exit 2
}

# samples <wav>: its samples as decimal numbers, after the 44-byte header
samples()
{
    od -An -v -td2 -j 44 "$1"
}

# frames <wav>: how many frames of one 16-bit channel it holds
frames()
{
    bytes=$(wc -c <"$1" 2>/dev/null) || bytes=0
    echo $((bytes > 44 ? (bytes - 44) / 2 : 0))
}

# levels <wav>: "peak rms", both as parts of full scale
levels()
{
    samples "$1" | awk '
        {
            for (i = 1; i <= NF; i++)
            {
                v = $i / 32768
                sum += v * v
                n++

                if (v < 0) v = -v

                if (v > peak) peak = v
            }
        }
        END { printf "%.6f %.6f\n", peak, n ? sqrt(sum / n) : 0 }'
}

# The quiet recording's first frames are not judged: half a second
QUIET_SKIP=24000
# Its rms level after them is at most this part of full scale. A tone has to be
# above ten times the quiet level (the floor below). The tone is sent at 0.5,
# and a loopback device with a level of its own returned it at 0.0406, which is
# 21.8 dB down: with 0.002 the floor is about half of that, 0.0205. Silence
# recorded from the two loopback devices tried was 0.
QUIET_MAX=0.002

# quiet_level <wav>: the rms level of the quiet recording after its first half
# second, as a part of full scale; nothing when there is no audio to judge
quiet_level()
{
    samples "$1" 2>/dev/null | awk -v skip=$QUIET_SKIP '
        {
            for (i = 1; i <= NF; i++)
            {
                if (++n > skip)
                {
                    v = $i / 32768
                    sum += v * v
                }
            }
        }
        END { if (n >= skip + 4800) printf "%.6f\n", sqrt(sum / (n - skip)) }'
}

# analyse <loop.wav> [quiet.wav]: prints the verdict, returns 0 for PASS
analyse()
{
    quiet_rms=0

    if [ -n "${2:-}" ]; then
        if [ ! -r "$2" ]; then
            echo "FAIL: the quiet recording $2 cannot be read"
            return 1
        fi

        quiet_rms=$(quiet_level "$2")

        if [ -z "$quiet_rms" ]; then
            echo "FAIL: the quiet recording $2 is too short to judge: $(frames "$2") frames, of which the first $QUIET_SKIP are left out"
            return 1
        fi

        if awk -v q="$quiet_rms" -v max=$QUIET_MAX 'BEGIN { exit !(q > max) }'
        then
            echo "FAIL: the quiet recording is not quiet: rms level $quiet_rms of full scale after its first half second, at most $QUIET_MAX allowed; something plays into the capture device, or a loopback device still holds old audio"
            return 1
        fi
    fi

    # The first second and the last half second are left out. The windows are
    # 480 samples, ten cycles of the tone, and each starts 240 after the one
    # before: the sums are taken over blocks of 240 and two blocks make a
    # window.
    samples "$1" | awk -v total="$(frames "$1")" -v q="$quiet_rms" '
        BEGIN {
            w = 2 * 3.14159265358979 * 1000 / 48000
            step = 240
            size = 2 * step
            first = 48000
            last = total - 24000
        }
        {
            for (f = 1; f <= NF; f++)
            {
                if (n >= first && n < last)
                {
                    v = $f / 32768
                    c += v * cos(w * n)
                    d += v * sin(w * n)
                    p += v * v

                    if (++i == step)
                    {
                        if (blocks++)
                        {
                            amp[++windows] = 2 * sqrt((c + c0) * (c + c0) \
                                             + (d + d0) * (d + d0)) / size
                            power[windows] = (p + p0) / size
                        }

                        c0 = c
                        d0 = d
                        p0 = p
                        c = d = p = i = 0
                    }
                }

                n++
            }
        }
        END {
            if (!windows)
            {
                print "FAIL: the recording is too short to judge"
                exit 1
            }

            for (k = 1; k <= windows; k++)
            {
                sorted[k] = amp[k]
            }

            # Shell sort: a long recording has too many windows for a
            # simpler one
            for (gap = int(windows / 2); gap > 0; gap = int(gap / 2))
            {
                for (k = gap + 1; k <= windows; k++)
                {
                    v = sorted[k]

                    for (j = k - gap; j >= 1 && sorted[j] > v; j -= gap)
                    {
                        sorted[j + gap] = sorted[j]
                    }

                    sorted[j + gap] = v
                }
            }

            median = (sorted[int((windows + 1) / 2)] \
                      + sorted[int(windows / 2) + 1]) / 2
            floor = 10 * q + 0.0005

            for (k = 1; k <= windows; k++)
            {
                a = amp[k]
                why = ""

                if (a <= 0.0005)
                {
                    why = sprintf("no tone: level %.4f, needed above %.4f",
                                  a, floor)
                }
                else if (a <= floor)
                {
                    why = sprintf("the tone is not above the noise: level %.4f, needed above %.4f, which is ten times the quiet recording\047s rms level %.6f", \
                                  a, floor, q)
                }
                else if (a < 0.8 * median)
                {
                    why = sprintf("a hole: level %.4f, median %.4f", a, median)
                }
                else if (a * a / 2 < 0.5 * power[k])
                {
                    why = sprintf("the tone holds only %.0f %% of the power",
                                  100 * a * a / 2 / power[k])
                }

                if (why != "")
                {
                    printf "FAIL: tone 1000 Hz, window %d of %d (at %.3f s): %s\n",
                           k, windows, (first + (k - 1) * step) / 48000, why
                    exit 1
                }
            }

            printf "PASS: tone 1000 Hz in %d windows, level %.4f (%.1f dB against the 0.5 sent), quiet %.6f\n",
                   windows, median, 20 * log(median / 0.5) / log(10), q
        }'
}

mode=${1:-}

case $mode in
analyse)
    [ $# -ge 2 ] && [ $# -le 3 ] || usage

    if [ ! -r "$2" ]; then
        echo "Error: cannot read $2" >&2
        exit 2
    fi

    analyse "$2" "${3:-}"
    exit
    ;;
record | loopback)
    [ $# -eq 1 ] || usage
    ;;
*)
    usage
    ;;
esac

# encode <option variable> <device>: the value as "rigctld -C" takes it. Every
# byte but a letter, a digit and - . _ ~ is written as %XX, so that no space,
# comma, tab or other character can cut the value. A shell variable holds no
# NUL byte, so there is never a %00, which would not be decoded.
encode()
{
    value=$(printf '%s' "$2" | od -An -v -tx1 | awk '
        BEGIN {
            hex = "0123456789abcdef"
            keep = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz" \
                   "0123456789-._~"
        }
        {
            for (i = 1; i <= NF; i++)
            {
                code = 16 * (index(hex, substr($i, 1, 1)) - 1) \
                       + index(hex, substr($i, 2, 1)) - 1
                c = sprintf("%c", code)
                printf "%s", (code < 128 && index(keep, c) \
                              ? c : "%" toupper($i))
            }
        }')

    if [ "$(printf '%s' "$value" | wc -c)" -gt 99 ]; then
        echo "Error: $1 is longer than the 99 characters that rigctld -C takes, once every character but letters, digits and - . _ ~ is written as %XX; use the device's name or a shorter identifier" >&2
        exit 2
    fi

    printf '%s' "$value"
}

[ -n "${SNDCARD_CAPTURE:-}" ] || usage
conf="stream_sndcard_capture=$(encode SNDCARD_CAPTURE "$SNDCARD_CAPTURE")" || exit 2
min_secs=1

if [ "$mode" = loopback ]; then
    [ -n "${SNDCARD_PLAYBACK:-}" ] || usage
    playback=$(encode SNDCARD_PLAYBACK "$SNDCARD_PLAYBACK") || exit 2
    conf="$conf,stream_sndcard_playback=$playback"
    min_secs=3
fi

secs=${SNDCARD_SECS:-10}

case $secs in
*[!0-9]* | 0*) usage ;;
esac

[ "$secs" -ge $min_secs ] || usage

# find_program <name>
find_program()
{
    script_dir=$(dirname "$0")

    if [ -x "./$1" ]; then
        echo "./$1"
    elif [ -x "$script_dir/$1" ]; then
        echo "$script_dir/$1"
    else
        echo "$1"
    fi
}

RIGCTLD=${RIGCTLD:-$(find_program rigctld)}
RIGSTREAMTEST=${RIGSTREAMTEST:-$(find_program rigstreamtest)}

for program in "$RIGCTLD" "$RIGSTREAMTEST" python3; do
    if ! command -v "$program" >/dev/null 2>&1; then
        echo "Error: $program not found" >&2
        exit 2
    fi
done

if [ -n "${SNDCARD_OUT:-}" ]; then
    out=$SNDCARD_OUT
    mkdir -p "$out" || exit 2
else
    out=$(mktemp -d "${TMPDIR:-/tmp}/rigstreamtest-sndcard-hw.XXXXXX") || exit 2
fi

echo "recordings and logs: $out"
log=$out/rigctld.log
server=
client=

# The client first: it is what plays the tone. One that has not ended 3 s
# after it was asked to is killed.
stop_all()
{
    for pid in $client $server; do
        kill "$pid" 2>/dev/null
        (sleep 3; kill -9 "$pid") >/dev/null 2>&1 &
        watch=$!
        wait "$pid" 2>/dev/null
        kill "$watch" 2>/dev/null
        wait "$watch" 2>/dev/null
    done

    client=
    server=
}

trap stop_all 0
trap 'exit 1' 1 2 3 13 15

# Prints what the log says about the sound devices, then the verdict.
fail()
{
    test -f "$log" && grep 'sound device "' "$log" | awk '!seen[$0]++'
    echo "FAIL: $1"
    exit 1
}

# Sends one command to rigctld and prints the answer.
ask()
{
    python3 - "$port" "$1" <<'PY'
import socket, sys
s = socket.create_connection(("127.0.0.1", int(sys.argv[1])), 5)
s.settimeout(5)
s.sendall(sys.argv[2].encode() + b"\n")
reply = b""
while b"RPRT " not in reply or not reply.endswith(b"\n"):
    part = s.recv(4096)
    if not part:
        sys.exit(1)
    reply += part
sys.stdout.write(reply.decode(errors="replace"))
PY
}

start_server()
{
    port=$(python3 -c 'import socket
s = socket.socket(); s.bind(("127.0.0.1", 0)); print(s.getsockname()[1])') ||
        fail "no free TCP port"

    set -f
    # shellcheck disable=SC2086 # the arguments are split on purpose
    "$RIGCTLD" ${SNDCARD_RIGCTLD_ARGS:--m 6} -T 127.0.0.1 -t "$port" -vvvv \
        -C "$conf" >"$log" 2>&1 &
    server=$!
    set +f
    tries=0

    until ask '+\get_freq' >/dev/null 2>&1; do
        tries=$((tries + 1))

        if [ $tries -ge 150 ] || ! kill -0 "$server" 2>/dev/null; then
            tail -20 "$log"
            fail "rigctld does not answer; its log is $log"
        fi

        sleep 0.2
    done
}

# client <output file> <rigstreamtest options...>: one channel at 48000 Hz. It
# runs in the background so that a signal stops it at once.
client()
{
    client_out=$1
    shift
    "$RIGSTREAMTEST" -m 2 -r "127.0.0.1:$port" -s 48000 -c 1 "$@" \
        >"$client_out" 2>&1 &
    client=$!
    wait "$client"
    client_rc=$?
    client=
}

# frames_needed <seconds>: how many frames a run of that length must record.
# rigstreamtest counts whole seconds of the clock, so a run of N lasts between
# N - 1 and N seconds or so. It is therefore asked for one second more than
# asked here, and half a second is left for the device to start.
frames_needed()
{
    echo $(($1 * 48000 - 24000))
}

# check_frames <wav> <needed>: sets reason when the recording ends early
check_frames()
{
    got=$(frames "$1")

    if [ "$got" -lt "$2" ] || [ "$got" -eq 0 ]; then
        reason="only $got frames recorded, needed $2"
    fi
}

# record <wav> <seconds>: sets reason, empty when nothing was lost
record()
{
    rm -f "$1"
    client "${1%.wav}.out" -t audio_rx -d $(($2 + 1)) -w "$1"
    reason=

    if [ $client_rc -ne 0 ] || ! grep -q 'Done (result=0)\.' "${1%.wav}.out"
    then
        tail -15 "${1%.wav}.out"
        reason="rigstreamtest did not end with Done (result=0)."
        return
    fi

    # Audio losses are in the last progress line.
    last=$(tr '\r' '\n' <"${1%.wav}.out" | grep 'gaps=' | tail -1)

    case "$last " in
    *overruns=0[!0-9]*) ;;
    *) reason="overruns: $last"; return ;;
    esac

    case "$last " in
    *gaps=0[!0-9]*) ;;
    *) reason="gaps: $last"; return ;;
    esac

    check_frames "$1" "$(frames_needed "$2")"
}

start_server
ask '+\stream_caps'
ask '+\get_freq'

if [ "$mode" = record ]; then
    record "$out/record.wav" "$secs"
    [ -z "$reason" ] || fail "record: $reason"

    set -- $(levels "$out/record.wav")

    if [ -z "${SNDCARD_ALLOW_SILENCE:-}" ] &&
            awk -v peak="$1" 'BEGIN { exit !(peak == 0) }'; then
        fail "only silence: no signal, a muted input, or on macOS no microphone permission for the program that started this"
    fi

    echo "PASS: record: $(frames "$out/record.wav") frames, peak $1, rms $2"
    exit 0
fi

record "$out/quiet.wav" 2
[ -z "$reason" ] || fail "loopback, the recording of the silence: $reason"
set -- $(levels "$out/quiet.wav")
echo "quiet: peak $1, rms $2"

echo "playing a 1 kHz tone into the playback device for $secs s"
rm -f "$out/loop.wav"
client "$out/loop.out" --full-duplex -d $((secs + 1)) -w "$out/loop.wav"

if [ $client_rc -ne 0 ] || ! grep -q 'Done (result=0)\.' "$out/loop.out"; then
    grep -E '^(RX:|TX:|issues:|TOTAL ISSUES)|Done \(result=' "$out/loop.out" ||
        tail -15 "$out/loop.out"
    fail "loopback: rigstreamtest did not end with Done (result=0)."
fi

grep 'Done (result=0)\.' "$out/loop.out"

# A device that stops delivering does not make rigstreamtest fail, and the tone
# verdict sees only what was recorded.
reason=
check_frames "$out/loop.wav" "$(frames_needed "$secs")"
[ -z "$reason" ] || fail "loopback: $reason"

verdict=$(analyse "$out/loop.wav" "$out/quiet.wav") || fail "${verdict#FAIL: }"
echo "$verdict"
