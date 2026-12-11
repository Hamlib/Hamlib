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
proxy=

cleanup()
{
    if test -n "$pid"
    then
        kill "$pid" 2>/dev/null || true
        wait "$pid" 2>/dev/null || true
    fi

    if test -n "$proxy"
    then
        kill "$proxy" 2>/dev/null || true
        wait "$proxy" 2>/dev/null || true
    fi

    rm -f "$log" "$log.proxy"
}

trap cleanup EXIT HUP INT TERM

attempt=0

while :
do
    port=$((20000 + ($$ + attempt * 7919) % 20000))
    ./rotctld -m 1 -T 127.0.0.1 -t "$port" -vvvvv 2> "$log" &
    pid=$!
    tries=0
    ready=0

    # Wait until rotctld answers a get_info
    while test $tries -lt 50 && kill -0 "$pid" 2>/dev/null
    do
        if ./rotctl -m 2 -r "127.0.0.1:$port" _ > /dev/null 2>&1
        then
            ready=1
            break
        fi

        sleep 0.1
        tries=$((tries + 1))
    done

    if test $ready -eq 1
    then
        break
    fi

    kill "$pid" 2>/dev/null || true
    wait "$pid" 2>/dev/null || true
    pid=
    attempt=$((attempt + 1))

    if test $attempt -ge 5
    then
        echo "rotctld did not become ready" >&2
        exit 1
    fi
done

./rotctl -m 2 -r "127.0.0.1:$port" w 'HE LLO' > /dev/null

# A literal newline would split the command in two: it must be refused
nl='HE
q'

if ./rotctl -m 2 -r "127.0.0.1:$port" w "$nl" > /dev/null 2>&1
then
    echo "send_cmd with a literal newline was not refused" >&2
    exit 1
fi

# An "RPRT <status>" reply from rotctld is a failure, not device output.
# A small proxy in front of rotctld answers the w command with RPRT -1.
if command -v perl > /dev/null 2>&1
then
    pport=$((20000 + (port - 20000 + 10007) % 20000))
    perl -MIO::Socket::INET -MIO::Select -e '
        my ($listen, $daemon) = @ARGV;
        my $srv = IO::Socket::INET->new(LocalAddr => "127.0.0.1",
            LocalPort => $listen, Listen => 1, ReuseAddr => 1) or exit 1;
        $| = 1;
        print STDOUT "ready\n";
        my $cli = $srv->accept or exit 1;
        my $up = IO::Socket::INET->new("127.0.0.1:$daemon") or exit 1;
        my $sel = IO::Select->new($cli, $up);
        while (my @r = $sel->can_read) {
            for my $fh (@r) {
                sysread($fh, my $buf, 4096) or exit 0;
                if ($fh == $cli && $buf =~ /^w /) {
                    print STDOUT "answered\n";
                    syswrite($cli, "RPRT -1\n");
                }
                elsif ($fh == $cli) { syswrite($up, $buf); }
                else { syswrite($cli, $buf); }
            }
        }' "$pport" "$port" > "$log.proxy" &
    proxy=$!
    tries=0

    while test $tries -lt 50 && ! grep -q ready "$log.proxy" 2>/dev/null
    do
        sleep 0.1
        tries=$((tries + 1))
    done

    # Without the proxy (its port may be taken) there is nothing to check
    if grep -q ready "$log.proxy" 2>/dev/null
    then
        status=0
        out=$(./rotctl -m 2 -r "127.0.0.1:$pport" w 'HE LLO' 2>/dev/null) \
            || status=$?

        if ! grep -q answered "$log.proxy"
        then
            echo "send_cmd did not reach the proxy as a w command" >&2
            exit 1
        fi

        if test $status -eq 0 || echo "$out" | grep -q RPRT
        then
            echo "an RPRT error from rotctld was not reported (exit $status): $out" >&2
            exit 1
        fi
    else
        echo "RPRT check skipped: the proxy did not start" >&2
    fi

    kill "$proxy" 2>/dev/null || true
    wait "$proxy" 2>/dev/null || true
    proxy=
else
    echo "RPRT check skipped: no perl" >&2
fi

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

if grep -q "rotctl(d): w 'HE'" "$log"
then
    echo "rotctld got the part of the command before the newline" >&2
    exit 1
fi
