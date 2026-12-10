#!/bin/sh

# A send_cmd through the network rotator (model 2) must reach rotctld as one
# "w" command, not as raw bytes that rotctld parses as commands of its own.

set -eu

# Starting and stopping a background daemon from the shell is not reliable
# with native Windows programs
case $(uname -s) in
    MINGW* | MSYS* | CYGWIN*)
        echo "skipped on Windows"
        exit 77
        ;;
esac

log=$(mktemp "${TMPDIR:-/tmp}/hamlib-rotctl-send-cmd.XXXXXX")
pid=

cleanup()
{
    if test -n "$pid"
    then
        kill "$pid" 2>/dev/null || true
        wait "$pid" 2>/dev/null || true
    fi

    rm -f "$log"
}

trap cleanup EXIT HUP INT TERM

attempt=0

while :
do
    port=$((20000 + ($$ + attempt * 7919) % 20000))
    ./rotctld -m 1 -T 127.0.0.1 -t "$port" -vvvvv 2> "$log" &
    pid=$!
    tries=0

    # Wait until rotctld answers a get_info
    while test $tries -lt 50 && kill -0 "$pid" 2>/dev/null \
        && ! ./rotctl -m 2 -r "127.0.0.1:$port" _ > /dev/null 2>&1
    do
        sleep 0.1
        tries=$((tries + 1))
    done

    if kill -0 "$pid" 2>/dev/null
    then
        break
    fi

    wait "$pid" 2>/dev/null || true
    pid=
    attempt=$((attempt + 1))

    if test $attempt -ge 5
    then
        echo "rotctld did not start" >&2
        exit 1
    fi
done

./rotctl -m 2 -r "127.0.0.1:$port" w 'HE LLO' > /dev/null

kill "$pid"
wait "$pid" 2>/dev/null || true
pid=

if grep -q "not found" "$log"
then
    echo "rotctld parsed the send_cmd argument as commands:" >&2
    grep "not found" "$log" >&2
    exit 1
fi

grep -q "rotctl(d): w 'HE LLO'" "$log"
