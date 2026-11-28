// core/symbols.hpp — compile-time symbol literals.
//
//   Q<"car">   is a Value naming the interned symbol `car`.
//
// Each distinct literal instantiates one `SymSlot` that links itself into a
// registry during static initialization; `init_symbols()` interns them all
// before any Lisp runs. Access is a single load from a global — no lookups,
// no string hashing, no hand-maintained symbol tables.
#pragma once
#include <cstddef>
#include <string_view>

namespace el {

template <size_t N>
struct FixedString {
  char s[N]{};
  constexpr FixedString(const char (&a)[N]) {
    for (size_t i = 0; i < N; ++i) s[i] = a[i];
  }
  constexpr std::string_view sv() const { return {s, N - 1}; }
};

struct SymSlot {
  std::string_view name;
  Value v{0};
  SymSlot* next;
  explicit SymSlot(std::string_view n);
};
extern constinit SymSlot* sym_slot_head;
inline SymSlot::SymSlot(std::string_view n) : name(n), next(sym_slot_head) { sym_slot_head = this; }

template <FixedString S>
inline SymSlot sym_slot{S.sv()};

template <FixedString S>
inline Value& Q = sym_slot<S>.v;

// The void-value marker is an uninterned symbol.
extern Value Qunbound;

// Conventional names for the symbols the runtime uses most.
#define X(c, n) inline Value& c = Q<n>;
#include "core/symbols.def"
#undef X

void init_symbols();

}  // namespace el
