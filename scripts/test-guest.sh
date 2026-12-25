#!/bin/sh
# SPDX-License-Identifier: GPL-3.0-or-later

# Runs the guest test programs of build/guest under ikernel: scripts/test-guest.sh [test...]
# A test passes when it ends with status 0. Build first: scripts/build-kernel.sh and
# scripts/build-guest.sh. The tests are static programs and need no firmware: they run in
# an empty root (work/testroot).
cd "$(dirname "$0")/.."
IKERNEL=build/kernel/ikernel
[ -x "$IKERNEL" ] || { echo "test-guest.sh: no $IKERNEL (run scripts/build-kernel.sh)" >&2; exit 1; }
ROOT=work/testroot
mkdir -p "$ROOT"
[ $# -gt 0 ] || set -- $(ls build/guest)
failed=0
for t in "$@"; do
  cp "build/guest/$t" "$ROOT/$t" || { failed=1; continue; }
  timeout 30 "$IKERNEL" --root "$ROOT" --scratch "$ROOT/.scratch" "/$t" > "$ROOT/$t.out" 2>&1
  status=$?
  if [ "$status" = 0 ]; then
    echo "PASS $t"
  else
    echo "FAIL $t (status $status)"
    sed 's/^/     /' "$ROOT/$t.out" | tail -8
    failed=1
  fi
done
exit $failed
