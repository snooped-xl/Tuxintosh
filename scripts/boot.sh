#!/bin/sh
# SPDX-License-Identifier: GPL-3.0-or-later

# Boots launchd of a root under ikernel, in the background:
#   scripts/boot.sh [ikernel args]   start; the log is work/boot/boot.log
#   scripts/boot.sh stop             stop every process of the boot
#   scripts/boot.sh ps               list the guest processes that run
# ROOT names the root (default work/root-intel).
#
# The guest processes are children of ikernel that have sessions of their own, so a signal
# to the first process does not reach them. stop finds them by their program file.
cd "$(dirname "$0")/.."
IKERNEL=$(readlink -f build/kernel/ikernel)
ROOT=${ROOT:-work/root-intel}
guests() {
  for p in /proc/[0-9]*; do
    # A build replaces the file: a guest of an earlier build names it with " (deleted)".
    case "$(readlink "$p/exe" 2>/dev/null)" in
    "$IKERNEL" | "$IKERNEL (deleted)") echo "${p#/proc/}" ;;
    esac
  done
}
case "$1" in
stop)
  for round in 1 2 3 4 5 6 7 8 9 10; do
    pids=$(guests)
    [ -z "$pids" ] && break
    kill -KILL $pids 2>/dev/null
    sleep 0.3
  done
  [ -z "$(guests)" ] || { echo "boot.sh: processes remain: $(guests | tr '\n' ' ')" >&2; exit 1; }
  ;;
ps)
  # The log names each guest program with the host process that runs it.
  for p in $(guests); do
    name=$(grep -a -o "posix_spawn [^ ]* -> pid [0-9]* (host $p," work/boot/boot.log 2>/dev/null | tail -1 | cut -d' ' -f2)
    # The log has that line only if the trace covers the parent (--only). The kernel also
    # gives each host process the short name of its guest program.
    [ -n "$name" ] || name=$(cat "/proc/$p/comm" 2>/dev/null)
    echo "$p ${name:-(first process or fork)}"
  done
  ;;
*)
  [ -x "$IKERNEL" ] || { echo "boot.sh: no build/kernel/ikernel (run scripts/build-kernel.sh)" >&2; exit 1; }
  [ -e "$ROOT/sbin/launchd" ] || { echo "boot.sh: no launchd in $ROOT" >&2; exit 1; }
  "$0" stop || exit 1
  rm -rf work/boot
  mkdir -p work/boot
  setsid "$IKERNEL" --root "$ROOT" --scratch work/boot "$@" /sbin/launchd > work/boot/boot.log 2>&1 < /dev/null &
  echo "boot.sh: started, log in work/boot/boot.log"
  ;;
esac
