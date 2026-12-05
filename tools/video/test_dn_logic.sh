#!/bin/sh
# Host-side test for the day/night decision (dn_logic.h). Needs no camera, no
# cross-compiler: plain gcc, because the state machine is pure.
set -e
cd "$(dirname "$0")"
gcc -std=c99 -Wall -Wextra -Wpedantic -O2 -o /tmp/dn_logic_test dn_logic_test.c
/tmp/dn_logic_test
