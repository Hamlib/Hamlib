#!/bin/sh

set -eu

printf '\n' | ./rigctl -m 1 >/dev/null
printf '\n' | ./rotctl -m 1 >/dev/null
printf '\n' | ./ampctl -m 1 >/dev/null

./rigctl -m 1 3>/dev/null <&3 >/dev/null
./rotctl -m 1 3>/dev/null <&3 >/dev/null
./ampctl -m 1 3>/dev/null <&3 >/dev/null

./rigctl -m 1 w FA >/dev/null
./rigctl -m 1 -t -1 w 'x01 x02' >/dev/null
# The dummy rotator has no port to write to: an IO error, not a crash
for cmd in '\0x01\0x02' '\'
do
    status=0
    ./rotctl -m 1 -t -1 w "$cmd" >/dev/null || status=$?
    test "$status" -eq 2
done

binary_reply='\0x00\0xFF 2'
test "$(./rigctl -m 1 -t -1 w 'x00 xff')" = "$binary_reply"
test "$(./rigctl -m 1 -t -1 w '\0x00\0xff')" = "$binary_reply"
test "$(./rigctl -m 1 -t -1 w 'x00ff')" = "$binary_reply"
test "$(./rigctl -m 1 -t -1 w 'x00xff')" = "$binary_reply"

# Antenna and input numbers are 1-based bits of ant_t. Out-of-range numbers,
# numbers that do not fit an int, and trailing text are rejected before the
# number is narrowed and shifted.
test -z "$(./ampctl -m 1 Y 1 2>/dev/null)"
test -z "$(./ampctl -m 1 I 32 2>/dev/null)"

for bad in 0 33 2147483648 99999999999999999999 1x x; do
    ./ampctl -m 1 Y "$bad" 2>/dev/null | grep -q '^error = '
    ./ampctl -m 1 I "$bad" 2>/dev/null | grep -q '^error = '
done
