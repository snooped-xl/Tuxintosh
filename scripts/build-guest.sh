#!/bin/sh
# SPDX-License-Identifier: GPL-3.0-or-later

# Builds the guest test programs that need no macOS SDK (tests/guest/*.S) into build/guest:
# static x86_64 Mach-O files. clang assembles the code and scripts/mkmacho.py wraps it (the
# LLVM linker makes no static Mach-O executables).
set -e
cd "$(dirname "$0")/.."
mkdir -p build/guest
for src in tests/guest/*.S; do
  name="$(basename "$src" .S)"
  clang --target=x86_64-apple-macos11 -c "$src" -o "build/guest/$name.o"
  llvm-objcopy --dump-section "__TEXT,__text=build/guest/$name.bin" "build/guest/$name.o"
  scripts/mkmacho.py "build/guest/$name.bin" "build/guest/$name"
  rm "build/guest/$name.o" "build/guest/$name.bin"
done
