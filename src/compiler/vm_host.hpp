// compiler/vm_host.hpp — operations a host puts into the byte-code machine.
//
// eemacs compiles JavaScript to byte-code; what a script does all the time
// (is it true, read a property, add) would be a call of a function by its
// symbol each time. These opcodes (184-189, unused by Emacs) do it at once:
// the machine does the plain cases itself (small integers, symbols) and
// calls the host's function, set here, for the rest.
//
//   184        a -> t/nil        is it true, as a script sees it
//   185 K K    o -> o.K          K: a constant's index, two bytes
//   186 K K    o v -> v          o.K = v
//   187 N      a b -> r          one of Op2
//   188 N      a -> r            one of Op1
//   189 N      a b c -> r        one of Op3
#pragma once
#include <cstdint>
#include "core/types.hpp"

namespace el {

struct VmHost {
  static constexpr int Add = 0, Sub = 1, Mul = 2, Div = 3, Rem = 4, Lt = 5, Gt = 6, Le = 7, Ge = 8, Same = 9, Equal = 10, And = 11, Or = 12, Xor = 13, Shl = 14, Shr = 15,
                       Ushr = 16, GetEl = 17, In = 18, InstanceOf = 19, NOp2 = 32;                                   // of two
  static constexpr int Typeof = 0, Inc = 1, Dec = 2, ToNumber = 3, Number = 4, GlobalRef = 5, NOp1 = 16;   // of one
  static constexpr int PutEl = 0, NOp3 = 4;                                                                // of three
  bool (*truth)(Value) = nullptr;
  Value (*get)(Value o, Value k) = nullptr;
  Value (*put)(Value o, Value k, Value v) = nullptr;
  Value (*op2[NOp2])(Value, Value) = {};
  Value (*op1[NOp1])(Value) = {};
  Value (*op3[NOp3])(Value, Value, Value) = {};
  Value no = Qnil, null = Qnil;   // the host's false and null (symbols): never true
  int64_t whole = 0;              // integers past this (either way) are the host's to add
};
extern VmHost vm_host;

}  // namespace el
