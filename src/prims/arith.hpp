#pragma once
// Arithmetic core shared by primitives and inlined compiler nodes.
#include "core/value.hpp"

namespace el {

Value arith_add2(Value a, Value b);
Value arith_sub2(Value a, Value b);
Value arith_mul2(Value a, Value b);
Value arith_neg(Value a);
// -1, 0, 1, or 2 if unordered (NaN). Signals on non-numbers.
int arith_cmp(Value a, Value b);
Value check_number(Value a);

inline Value fast_add2(Value a, Value b) {
  int64_t r;
  if (fixnump(a) && fixnump(b) && !__builtin_add_overflow(int64_t(a.bits), int64_t(b.bits), &r))
    return Value{uint64_t(r)};
  return arith_add2(a, b);
}
inline Value fast_sub2(Value a, Value b) {
  int64_t r;
  if (fixnump(a) && fixnump(b) && !__builtin_sub_overflow(int64_t(a.bits), int64_t(b.bits), &r))
    return Value{uint64_t(r)};
  return arith_sub2(a, b);
}
inline Value fast_add1(Value a) {
  if (fixnump(a) && a.bits != make_fixnum(MOST_POSITIVE_FIXNUM).bits) return Value{a.bits + 4};
  return arith_add2(a, make_fixnum(1));
}
inline Value fast_sub1(Value a) {
  if (fixnump(a) && a.bits != make_fixnum(MOST_NEGATIVE_FIXNUM).bits) return Value{a.bits - 4};
  return arith_sub2(a, make_fixnum(1));
}
inline bool fast_lt(Value a, Value b) {
  if (fixnump(a) && fixnump(b)) return int64_t(a.bits) < int64_t(b.bits);
  return arith_cmp(a, b) == -1;
}
inline bool fast_gt(Value a, Value b) {
  if (fixnump(a) && fixnump(b)) return int64_t(a.bits) > int64_t(b.bits);
  return arith_cmp(a, b) == 1;
}
inline bool fast_le(Value a, Value b) {
  if (fixnump(a) && fixnump(b)) return int64_t(a.bits) <= int64_t(b.bits);
  int c = arith_cmp(a, b);
  return c == -1 || c == 0;
}
inline bool fast_ge(Value a, Value b) {
  if (fixnump(a) && fixnump(b)) return int64_t(a.bits) >= int64_t(b.bits);
  int c = arith_cmp(a, b);
  return c == 1 || c == 0;
}
inline bool fast_numeq(Value a, Value b) {
  if (fixnump(a) && fixnump(b)) return a.bits == b.bits;
  return arith_cmp(a, b) == 0;
}

}  // namespace el
