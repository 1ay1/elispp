// Emacs FOR_EACH_TAIL equivalent: Brent's cycle detection while walking a list.
#pragma once
#include "runtime/runtime.hpp"

namespace el {

struct TailCheck {
  Value list, tortoise;
  uint64_t n = 2, q = 2;
  explicit TailCheck(Value l) : list(l), tortoise(l) {}
  // Call after advancing to `tail`; returns true if a cycle was detected.
  bool cycle(Value tail) {
    if (--q == 0) { n <<= 1; q = n; tortoise = tail; return false; }
    return tail == tortoise;
  }
  // Advance with a circular-list signal on cycle.
  void step(Value tail) { if (cycle(tail)) xsignal1(Qcircular_list, list); }
  // CHECK_LIST_END: tail must be nil.
  void end(Value tail) { if (!nilp(tail)) wrong_type(Qlistp, list); }
};

}  // namespace el
