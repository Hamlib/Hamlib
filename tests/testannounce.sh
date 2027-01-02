#!/bin/sh

# Start each network daemon with --announce on the loopback address: it must
# say in one line why nothing is announced, and serve as usual.

set -eu

# On Windows ./rigctld is libtool's wrapper program: kill ends the wrapper only,
# and the daemon behind it stays alive.
case $(uname -s) in
MSYS*|MINGW*|CYGWIN*)
    exit 77
    ;;
esac

tmp_dir=$(mktemp -d "${TMPDIR:-/tmp}/testannounce.XXXXXX")
daemon_pid=

stop_daemon()
{
    test -n "$daemon_pid" || return 0

    kill "$daemon_pid" 2>/dev/null || :
    tries=0

    while kill -0 "$daemon_pid" 2>/dev/null
    do
        tries=$((tries + 1))

        if test "$tries" -gt 15
        then
            kill -9 "$daemon_pid" 2>/dev/null || :
            break
        fi

        sleep 1
    done

    wait "$daemon_pid" 2>/dev/null || :
    daemon_pid=
}

clean_up()
{
    stop_daemon
    rm -f "$tmp_dir/client" "$tmp_dir/stderr"
    rmdir "$tmp_dir"
}

trap clean_up 0
trap 'exit 1' 1 2 3 15

fail()
{
    printf '%s %s: %s\n' "$daemon" "$option" "$1" >&2
    cat "$tmp_dir/stderr" >&2
    exit 1
}

# Does anything answer the read command on the port?
answers()
{
    if test "$client" = tcp
    then
        perl -MIO::Socket::INET -e '
            $s = IO::Socket::INET->new("127.0.0.1:$ARGV[0]") or exit 1;
            alarm 5;
            print $s "$ARGV[1]\n";
            defined(<$s>) or exit 1;
        ' "$port" "$command" >"$tmp_dir/client" 2>&1
    else
        "./$client" -m 2 -r "127.0.0.1:$port" "$command" \
            >"$tmp_dir/client" 2>&1
    fi
}

# Start the daemon on a free port and wait until it answers.
start_daemon()
{
    port=$((46000 + $$ % 900))
    last_port=$((port + 20))

    while test "$port" -lt "$last_port"
    do
        port=$((port + 1))

        if answers
        then
            continue
        fi

        # not quoted: "--announce Shack" is two arguments
        "./$daemon" -m 1 -T 127.0.0.1 -t "$port" $option \
            >/dev/null 2>"$tmp_dir/stderr" &
        daemon_pid=$!
        tries=0

        while kill -0 "$daemon_pid" 2>/dev/null
        do
            if answers
            then
                return 0
            fi

            tries=$((tries + 1))
            test "$tries" -le 15 || fail "no answer on port $port"
            sleep 1
        done

        # it has exited, most likely because the port was taken meanwhile
        stop_daemon
    done

    fail "did not start"
}

unavailable="not available, this Hamlib was built without DNS-SD"
unavailable="$unavailable (Bonjour, Avahi, Windows) support"

# The daemon's --announce lines.  Only printable characters are looked at:
# rigctld's stderr buffer is local to its main(), so what it prints while it
# exits can come out as stray bytes, and grep gives no lines of a binary file.
report_lines()
{
    LC_ALL=C tr -cd '\11\12\40-\176' <"$tmp_dir/stderr" | grep "^$prefix" || :
}

# Exactly one --announce line, and one of those a loopback start can give.  A
# name given after a space has a line of its own before it.
check_report()
{
    prefix="$daemon: --announce: "
    expected=1

    if test "$option" = "--announce Shack"
    then
        expected=2
        line=$(report_lines | sed 1q)
        hint='"Shack" is not taken as the name, write --announce=Shack'
        test "$line" = "$prefix$hint" || fail "no line about the name"
    fi

    count=$(report_lines | grep -c "^$prefix") || :
    test "$count" -eq "$expected" \
        || fail "expected $expected --announce line(s), got $count"

    line=$(report_lines | sed -n '$p')

    case ${line#"$prefix"} in
    "$unavailable")
        ;;
    "not announced, the daemon listens on a loopback address only")
        ;;
    *)
        fail "unexpected --announce line"
        ;;
    esac
}

check_daemon()
{
    daemon=$1
    client=$2
    command=$3
    option=$4

    start_daemon
    # the line must be out while the daemon runs, not only when it exits
    check_report
    stop_daemon
    check_report
}

check_daemon rigctld rigctl f --announce
check_daemon rigctld rigctl f --announce=Shack
check_daemon rigctld rigctl f "--announce Shack"
# With a password.  On loopback no TXT record is built, so this shows only that
# rigctld starts with both options, answers and prints its one line.
check_daemon rigctld rigctl f "--announce -A throwaway"
check_daemon rotctld rotctl p --announce

# "ampctl -m 2" cannot open against ampctld: it waits for more \dump_state lines
# than ampctld sends.  So the read is sent over plain TCP.
if command -v perl >/dev/null 2>&1
then
    check_daemon ampctld tcp f --announce
else
    echo "ampctld not checked: perl not found" >&2
fi
