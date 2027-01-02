#!/usr/bin/env python3

"""Helpers for testrotctlsendcmd.sh, one per mode:

pty LOG REPLY...
    A rotator on a pseudo terminal: prints "path <tty>", appends every byte
    it receives to LOG and answers each CR-terminated command with the next
    REPLY (backslash escapes allowed, e.g. 'ACK\\r').
daemon LOG REPLY...
    A rotctld stand-in on a free port: prints "port <n>", answers
    \\dump_state, ends the connection on q, logs each other request line
    to LOG and answers it with the next REPLY in full.
trap LOG
    A listener on a free port that logs every connection it accepts to LOG.
split PORT
    A relay on a free port to 127.0.0.1:PORT that forwards what the client
    sends one byte per TCP segment.
send PORT DATA
    Sends DATA to 127.0.0.1:PORT and prints all it gets back until the
    other end closes.

Errors go to stderr and the exit status is nonzero.
"""

import codecs
import os
import select
import socket
import sys
import time
import tty

DUMP_STATE = (b"1\n2\nmin_az=-180.000000\nmax_az=180.000000\n"
              b"min_el=0.000000\nmax_el=90.000000\nsouth_zero=0\n"
              b"rot_type=AzEl\ndone\n")


def unescape(s):
    return codecs.escape_decode(s.encode())[0]


def listen():
    srv = socket.socket(socket.AF_INET, socket.SOCK_STREAM)
    srv.bind(("127.0.0.1", 0))
    srv.listen(1)
    print("port %d" % srv.getsockname()[1], flush=True)
    return srv


def append(log, data):
    with open(log, "ab") as f:
        f.write(data)


def recv_line(conn, pending):
    """Returns the next complete line and what follows it, or None at EOF."""
    while b"\n" not in pending:
        data = conn.recv(4096)

        if not data:
            return None, pending

        pending += data

    line, rest = pending.split(b"\n", 1)
    return line + b"\n", rest


def pty_mode(log, replies):
    master, slave = os.openpty()
    tty.setraw(slave)
    print("path %s" % os.ttyname(slave), flush=True)
    pending = b""

    while True:
        data = os.read(master, 4096)
        append(log, data)
        pending += data

        while b"\r" in pending:
            pending = pending.split(b"\r", 1)[1]

            if replies:
                os.write(master, replies.pop(0))


def daemon_mode(log, replies):
    srv = listen()

    while True:
        conn, _ = srv.accept()
        pending = b""

        while True:
            line, pending = recv_line(conn, pending)

            if line is None:
                break

            if line == b"\\dump_state\n":
                conn.sendall(DUMP_STATE)
                continue

            # rotctl closing the connection
            if line == b"q\n":
                break

            append(log, line)

            if not replies:
                sys.exit("daemon: no reply left for %r" % line)

            reply = replies.pop(0)
            # sendall() sends all of it or raises
            conn.sendall(reply)
            append(log, b"sent %d\n" % len(reply))

        conn.close()


def trap_mode(log):
    srv = listen()

    while True:
        conn, addr = srv.accept()
        append(log, b"connection from %s\n" % addr[0].encode())
        conn.close()


def split_mode(port):
    srv = listen()

    while True:
        cli, _ = srv.accept()
        up = socket.create_connection(("127.0.0.1", port))
        up.setsockopt(socket.IPPROTO_TCP, socket.TCP_NODELAY, 1)
        open_ = True

        while open_:
            for s in select.select([cli, up], [], [])[0]:
                data = s.recv(4096)

                if not data:
                    open_ = False
                    break

                if s is up:
                    cli.sendall(data)
                    continue

                for i in range(len(data)):
                    up.sendall(data[i:i + 1])
                    time.sleep(0.005)

        cli.close()
        up.close()


def send_mode(port, data):
    conn = socket.create_connection(("127.0.0.1", port), timeout=10)
    conn.sendall(data)
    conn.shutdown(socket.SHUT_WR)

    while True:
        reply = conn.recv(4096)

        if not reply:
            break

        sys.stdout.buffer.write(reply)


def main():
    mode, args = sys.argv[1], sys.argv[2:]

    if mode == "pty":
        pty_mode(args[0], [unescape(r) for r in args[1:]])
    elif mode == "daemon":
        daemon_mode(args[0], [unescape(r) for r in args[1:]])
    elif mode == "trap":
        trap_mode(args[0])
    elif mode == "split":
        split_mode(int(args[0]))
    elif mode == "send":
        send_mode(int(args[0]), unescape(args[1]))
    else:
        sys.exit("unknown mode %s" % mode)


if __name__ == "__main__":
    main()
