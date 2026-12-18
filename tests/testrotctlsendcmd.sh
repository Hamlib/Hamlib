#!/bin/sh

# A send_cmd through the network rotator (model 2) must reach rotctld as one
# command, rotctl must print exactly what the rotator answered, and it must
# exit nonzero when the command fails or its final status never arrives.

set -eu

# Starting and stopping a background daemon from the shell is not reliable
# with native Windows programs
case $(uname -s) in
    MINGW* | MSYS* | CYGWIN*)
        echo "skipped on Windows"
        exit 77
        ;;
esac

# The pseudo terminal rotator and the stand-ins for rotctld need Python
if ! command -v python3 > /dev/null 2>&1
then
    echo "skipped: no python3"
    exit 77
fi

helper="${srcdir:-.}/testrotctlsendcmd.py"
tmp=$(mktemp -d "${TMPDIR:-/tmp}/hamlib-rotctl-send-cmd.XXXXXX")
pids=

cleanup()
{
    for p in $pids
    do
        kill "$p" 2>/dev/null || true
        wait "$p" 2>/dev/null || true
    done

    rm -rf "$tmp"
}

trap cleanup EXIT
trap 'exit 1' HUP INT TERM

fail()
{
    echo "$*" >&2
    exit 1
}

# start_helper NAME MODE ARGS...: sets helper_pid, and started to the port
# or path that the helper prints once it is ready
start_helper()
{
    name=$1
    out="$tmp/$1.out"
    shift
    : > "$out"
    python3 "$helper" "$@" > "$out" &
    helper_pid=$!
    pids="$pids $helper_pid"
    tries=0
    started=

    while test -z "$started"
    do
        kill -0 "$helper_pid" 2>/dev/null || fail "helper $name failed"
        test $tries -lt 100 || fail "helper $name did not start"
        sleep 0.1
        tries=$((tries + 1))
        started=$(sed -n -e 's/^port //p' -e 's/^path //p' "$out")
    done
}

# start_rotctld LOG FIRST_PORT ARGS...: sets port and rotctld_pid.  Only
# rotctld's own "listening" line says that the port is ours: a port that
# another process holds must never get a probe or a command.
start_rotctld()
{
    log=$1
    port=$2
    shift 2
    attempt=0

    while :
    do
        : > "$log"
        ./rotctld -T 127.0.0.1 -t "$port" -vvvvv "$@" 2> "$log" &
        rotctld_pid=$!
        tries=0

        while test $tries -lt 100 && kill -0 "$rotctld_pid" 2>/dev/null
        do
            if grep -q "rotctld listening on port $port\$" "$log"
            then
                pids="$pids $rotctld_pid"
                return 0
            fi

            sleep 0.1
            tries=$((tries + 1))
        done

        # Stop and reap this one before trying the next port
        kill "$rotctld_pid" 2>/dev/null || true
        wait "$rotctld_pid" 2>/dev/null || true
        attempt=$((attempt + 1))
        test $attempt -lt 5 || fail "rotctld did not start"
        port=$((20000 + ($$ + attempt * 7919) % 20000))
    done
}

# check_out NAME STATUS WANT_STATUS WANT_BYTES: rotctl's exit status and its
# whole stdout, saved in $tmp/NAME
check_out()
{
    printf "$4" > "$tmp/$1.want"

    if test "$2" -ne "$3" || ! cmp -s "$tmp/$1" "$tmp/$1.want"
    then
        fail "$1: expected exit $3 and $(od -c "$tmp/$1.want"), got exit $2 and $(od -c "$tmp/$1")"
    fi
}

# check_err NAME STATUS DIAGNOSTIC: a nonzero exit and the diagnostic
check_err()
{
    if test "$2" -eq 0 || ! grep -q "$3" "$tmp/$1"
    then
        fail "$1: expected a nonzero exit and '$3', got exit $2: $(cat "$tmp/$1")"
    fi
}

# check_rx BYTES: all that the rotator got so far
check_rx()
{
    printf "$1" > "$tmp/rx.want"
    cmp -s "$tmp/rx" "$tmp/rx.want" || fail "the rotator got $(od -c "$tmp/rx")"
}

# The rotator: a pseudo terminal that records what it gets and answers its
# commands in turn
start_helper pty pty "$tmp/rx" 'ACK\r' 'RPRT 0\r' '' 'OLD\r'
tty=$started

# A port that is taken, the first one that rotctld tries
start_helper trap trap "$tmp/trap.log"
trap_port=$started

# rotctld waits 3 s for more rotator output, longer than rotctl's own 2 s
start_rotctld "$tmp/rotctld.log" "$trap_port" -m 201 -r "$tty" \
    -C timeout=3000
test "$port" -ne "$trap_port" || fail "rotctld started on a taken port"
rot="./rotctl -m 2 -r 127.0.0.1:$port"

# Exact bytes on both ends
status=0
$rot w 'HE LLO' > "$tmp/ack" 2>/dev/null || status=$?
check_out ack $status 0 'ACK\r\n'
check_rx 'HE LLO\r'

# Rotator output that looks like a status is still rotator output
status=0
$rot w 'X' > "$tmp/rprt" 2>/dev/null || status=$?
check_out rprt $status 0 'RPRT 0\r\n'

# rotctld sends text with a CR: neither binary mode nor another termination
# char can reach the rotator, so nothing may be sent
for t in -1 ';'
do
    status=0
    $rot -t "$t" w '\0x41\0x42' > "$tmp/term" 2>/dev/null || status=$?
    check_err term $status "Invalid parameter"
done

# A literal newline would split the command in two: it must be refused
nl='HE
q'
status=0
$rot w "$nl" > "$tmp/nl" 2>/dev/null || status=$?
check_err nl $status "Invalid parameter"
check_rx 'HE LLO\rX\r'

if grep -q -e 'rotctl(d): .*0x41' -e 'not found' "$tmp/rotctld.log"
then
    fail "rotctld got a refused command: $(grep 'rotctl(d): ' "$tmp/rotctld.log")"
fi

# Interactive input: a 125-char command goes through; a longer line is
# dropped whole rather than run as a prefix and a command of its own ("q"
# would end the session), and the next command still runs
a125=AAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAA
status=0
printf 'w %s\nw %sq\n_\n' "$a125" "$a125" | $rot > "$tmp/long" 2>/dev/null \
    || status=$?
check_err long $status "Invalid parameter"
grep -q "Info: Easycomm" "$tmp/long" || fail "long: _ did not run: $(cat "$tmp/long")"
check_rx "HE LLO\\rX\\r$a125\\r"

# rotctld reads its input the same way
python3 "$helper" send "$port" "w ${a125}q\\n_\\n" > "$tmp/long2"
check_out long2 0 0 'RPRT -1\nEasycommI\n'
check_rx "HE LLO\\rX\\r$a125\\r"

# Plain w, as older clients send it, still gets the rotator output alone
python3 "$helper" send "$port" 'w OLD\n' > "$tmp/plain"
check_out plain 0 0 'OLD\r\n'
check_rx "HE LLO\\rX\\r$a125\\rOLD\\r"

test ! -s "$tmp/trap.log" || fail "the taken port got $(cat "$tmp/trap.log")"

# A rotator that can't be written to: rotctld drops the connection
start_rotctld "$tmp/dummy.log" $((port + 1)) -m 1
status=0
./rotctl -m 2 -r "127.0.0.1:$port" w 'HE LLO' > "$tmp/eio" 2>/dev/null \
    || status=$?
check_err eio $status "IO error"

# A rotctld stand-in answers with each reply in turn, behind a relay that
# splits every request into one TCP segment per byte
start_helper daemon daemon "$tmp/daemon.log" \
    'wait=10\nRPRT -1\n' \
    'wait=10\nRPRT -6\n' \
    'RPRT -2147483648\n' \
    'RPRT 99999999999999999999\n' \
    'RPRT 2147483648\n' \
    'RPRT 1\n' \
    'RPRT -23\n' \
    'RPRT -22\n' \
    'RPRT 0\n' \
    'wait=10\n6\nRPRT 0RPRT 0\n' \
    'wait=10\n4\nACK\r'
daemon_pid=$helper_pid
start_helper split split "$started"
rot="./rotctl -m 2 -r 127.0.0.1:$started"
n=0

for want in "Invalid parameter" "IO error" "Protocol error" "Protocol error" \
    "Protocol error" "Protocol error" "Protocol error" "Access denied"
do
    n=$((n + 1))
    status=0
    $rot w 'HE LLO' > "$tmp/status$n" 2>/dev/null || status=$?
    check_err "status$n" $status "$want"
done

status=0
$rot w 'HE LLO' > "$tmp/ok" 2>/dev/null || status=$?
check_out ok $status 0 ''

status=0
$rot w 'HE LLO' > "$tmp/payload" 2>/dev/null || status=$?
check_out payload $status 0 'RPRT 0\n'

# The final status never comes
status=0
$rot w 'HE LLO' > "$tmp/timeout" 2>/dev/null || status=$?
check_err timeout $status "timed out"

# The stand-in got every request whole and sent every reply in full
kill -0 "$daemon_pid" 2>/dev/null || fail "the rotctld stand-in failed"
req=$(grep -c '^\\send_cmd_framed  HE LLO$' "$tmp/daemon.log" || true)
sent=$(grep -c '^sent ' "$tmp/daemon.log" || true)

if test "$req" -ne 11 || test "$sent" -ne 11
then
    fail "the stand-in got $req of 11 requests and sent $sent replies: $(cat "$tmp/daemon.log")"
fi
