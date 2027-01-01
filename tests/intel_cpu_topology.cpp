// SPDX-License-Identifier: GPL-3.0-or-later
// Host-only regression for the CPU counts reported to macOS userspace.
// c++ -std=c++20 -O2 tests/intel_cpu_topology.cpp -o build/host/intel-cpu-topology
#include "../kernel/arch/x86_64/pc_hardware.h"

#include <cassert>
#include <cstdio>

namespace pc = tuxintosh::pc;

static void expect(unsigned cores, int logical, int physical) {
  pc::cores = cores;
  const int reported = pc::physical(logical);
  assert(reported == physical);
  assert(reported > 0 && logical % reported == 0);
  if (cores && cores <= static_cast<unsigned>(logical))
    assert(static_cast<unsigned>(reported) <= cores);
}

int main() {
  // Regular SMT, non-SMT and unknown inventory counts keep existing behavior.
  expect(6, 12, 6);
  expect(8, 8, 8);
  expect(0, 12, 12);
  expect(32, 16, 16);
  expect(1, 1, 1);

  // Hybrid CPUs have SMT P-cores and non-SMT E-cores, so the logical count is
  // not a multiple of the configured physical count. Report the largest
  // supported divisor instead of a value macOS cannot reconcile.
  expect(8, 12, 6);   // 4 P-cores with SMT and 4 E-cores
  expect(10, 16, 8);
  expect(12, 18, 9);  // 6 P-cores with SMT and 6 E-cores
  expect(14, 20, 10);
  expect(24, 32, 16); // 8 P-cores with SMT and 16 E-cores
  expect(8, 17, 1);   // fallback divisor for an odd non-composite count

  pc::cores = 8;
  assert(pc::physical(0) == 1);
  assert(pc::physical(-4) == 1);
  puts("PASS hybrid CPU physical count is a divisor of logical CPUs and controls keep existing counts");
}
