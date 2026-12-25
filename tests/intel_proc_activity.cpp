// SPDX-License-Identifier: GPL-3.0-or-later
// Apfelkern: exercise the decision table without signalling host processes.
#include <cassert>
#include "../kernel/proc_activity.h"

using A = idroid::proc::Activity;
namespace d = idroid::darwin;

int main() {
  for (unsigned f = 0; f < 64; ++f) {
    A a{};
    const bool invalid = ((f & 10) && !(f & 1)) ||
        ((f & 20) && !(f & 2)) || (f & 20) == 20;
    const auto result = a.control(A::Enroll, f, true);
    assert(result.error == (invalid ? d::EINVAL_ : 0));
    assert(a.control(A::Get, 0, true).value == (invalid ? 0 : (f & 11)));
    assert(result.signal == ((!invalid && (f & 33) == 33) ? 9 : 0));
  }
  for (unsigned mask = 0; mask < 8; ++mask) {
    A a{};
    assert(!a.control(A::Enroll, 11, true).error);
    assert(!a.control(A::Clear, 8, true).error);
    if (mask & 1) assert(!a.control(A::Set, 1, true).error);
    if (mask & 2) assert(!a.control(A::Set, 1, false).error);
    assert(a.control(A::Get, 0, true).value == ((mask & 1) ? 7 : 3));
    assert(a.terminate(mask & 4).signal == ((mask >= 1 && mask <= 3) ? 15 : 9));
    assert(a.control(A::Set, 1, true).error == d::EBUSY_);
    assert(a.control(A::Enroll, 1, true).error == d::EBUSY_);
    if (mask & 2) assert(a.control(A::Set, 0, false).signal == ((mask & 1) ? 0 : 9));
    if (mask & 1) assert(a.control(A::Set, 0, true).signal == 9);
  }
  A a{};
  assert(a.control(A::Set, 1, true).error == d::EINVAL_);
  assert(a.control(A::Clear, A::Launch, true).error == d::EINVAL_);
  assert(a.control(A::Clear, 2, true).error == d::EINVAL_);
  assert(!a.control(A::Enroll, 7, true).error);
  assert(!a.control(A::Clear, 16, true).error && a.options == 3);
  assert(a.control(A::Set, 0, false).error == d::EALREADY_);
  assert(!a.control(A::Set, 1, false).error);
  assert(a.control(A::Set, 1, false).error == d::EALREADY_);
  assert(a.control(A::Set, 0, false).signal == 9);
  a = {};
  assert(a.terminate(false).signal == 15);
  a = {};
  assert(!a.control(A::Enroll, 1, true).error);
  assert(!a.control(A::Set, 1, true).error);
  assert(!a.control(A::Enroll, 32, false).signal);
  assert(a.control(A::Set, 0, true).signal == 9);
}
