#!/bin/sh
# SPDX-License-Identifier: GPL-3.0-or-later

# Runs programs of the firmware under ikernel and compares what they print:
# scripts/test-root.sh [ROOT]. ROOT is a root that fwprep install made (default work/root).
# Each line of the table below is: the expected last line of output, then the command.
cd "$(dirname "$0")/.."
IKERNEL=build/kernel/ikernel
ROOT=${1:-work/root}
[ -x "$IKERNEL" ] || { echo "test-root.sh: no $IKERNEL (run scripts/build-kernel.sh)" >&2; exit 1; }
[ -e "$ROOT/usr/lib/dyld" ] || { echo "test-root.sh: no firmware in $ROOT (run fwprep install)" >&2; exit 1; }
SCRATCH=work/scratch
mkdir -p "$SCRATCH"
failed=0
check() {
  want=$1
  shift
  got=$(timeout 60 "$IKERNEL" --root "$ROOT" --scratch "$SCRATCH" "$@" 2>/dev/null | tail -1)
  if [ "$got" = "$want" ]; then
    echo "PASS $1 $2"
  else
    echo "FAIL $*"
    echo "     expected: $want"
    echo "     got:      $got"
    failed=1
  fi
}
check ""            /usr/bin/true
check "hello"       /bin/echo hello
check "x86_64"      /usr/bin/uname -m
check "x86_64"      /usr/bin/arch
check "usr"         /bin/sh -c 'ls / | grep -x usr'
check "3"           /bin/zsh -c 'printf "a\nb\nc\n" | wc -l | tr -d " "'
check "child 7"     /bin/zsh -c '(exit 7); echo "child $?"'
check "got usr1"    /bin/zsh -c 'trap "echo got usr1" USR1; kill -USR1 $$'
check "done"        /bin/bash -c 'for i in 1 2 3; do (true) & done; wait; echo done'
check "perl 42"     /usr/bin/perl -e 'print "perl ", 6*7, "\n"'
check "/bin/ls"     /usr/bin/env /usr/bin/command -v ls   # a "#!" script: the kernel starts /bin/sh
check "79999600010" /usr/bin/ruby -e 't=(1..4).map{|i| Thread.new{ s=0; 200000.times{|k| s+=k}; s+i }}; puts t.map(&:value).sum'
check "alarm after" /usr/bin/perl -e '$SIG{ALRM}=sub{print "alarm "}; alarm 1; select(undef,undef,undef,1.5); print "after\n"'
check "n=8"         /usr/bin/perl -e 'use Time::HiRes qw(setitimer ITIMER_REAL); $SIG{ALRM}=sub{$n++}; setitimer(ITIMER_REAL,0.1,0.1); for(1..8){select(undef,undef,undef,0.1)}; setitimer(ITIMER_REAL,0); print "n=$n\n"'
check "hw.machine: x86_64" /usr/sbin/sysctl hw.machine
check "42"          /usr/bin/sqlite3 :memory: 'select 6*7;'
check "1.41421"     /usr/bin/awk 'BEGIN{print sqrt(2)}'
check "1267650600228229401496703205376" /usr/bin/bc -e '2^100'
check "LibreSSL 3.3.6" /usr/bin/openssl version
check "ok"          /bin/sh -c 'tar -cjf /tmp/t.tbz -C /etc shells && tar -xjOf /tmp/t.tbz | cmp -s - /etc/shells && echo ok'
check "189"         /usr/bin/curl -s file:///etc/shells -o /dev/null -w '%{size_download}\n'
exit $failed
