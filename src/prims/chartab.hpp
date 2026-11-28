// prims/chartab.hpp — char-tables: a 3-level trie over the 22-bit char space.
//
// Level sizes 64 × 256 × 256. Every slot holds either a uniform value for
// its whole block or a child; set-char-table-range on an aligned block is
// O(1) and collapses the child, so tables built by characters.el (thousands
// of ranges) stay small. nil means "unset": lookups fall back to the
// default value, then to the parent table, exactly like Emacs.
#pragma once
#include <memory>
#include <vector>
#include "core/types.hpp"
#include "gc/heap.hpp"

namespace el {

struct CharTableObj final : NativeObj {
  struct Leaf { Value v[256]; };
  struct Mid {
    Value uniform[256];
    std::unique_ptr<Leaf> leaf[256];
  };
  struct Top {
    Value uniform = Value{0};
    std::unique_ptr<Mid> mid;
  };

  Value purpose = Value{0}, dflt = Value{0}, parent = Value{0};
  std::vector<Value> extras;
  Top top[64];

  CharTableObj();
  Value get_own(int64_t c) const;                  // nil if unset at this level
  Value get(int64_t c) const;                      // with default + parent
  void set(int64_t c, Value v) { set_range(c, c, v); }
  void set_range(int64_t from, int64_t to, Value v);
  // Calls f(from, to, value) for maximal runs of `eq' own values (nil included).
  template <class F> void for_each_run(F&& f) const;
  std::unique_ptr<CharTableObj> clone() const;
  void trace(Tracer& t) override;
};

template <> struct TypeTraits<CharTableObj> {
  static bool test(Value v) { return pvecp(v, PVec::CharTable); }
  static Value predicate() { return Q<"char-table-p">; }
  static CharTableObj* unbox(Value v) { return native_of<CharTableObj>(v); }
  static constexpr bool is_fixnum = false;
};

inline CharTableObj* xchartab(Value v) { return native_of<CharTableObj>(v); }
Value make_char_table(Value purpose, Value init);
bool char_table_p(Value v);
Value copy_char_table(Value ct);

template <class F>
void CharTableObj::for_each_run(F&& f) const {
  int64_t run_start = 0;
  Value run_val = Value{0};
  bool have = false;
  auto feed = [&](int64_t a, int64_t b, Value v) {
    if (have && v == run_val) return;
    if (have) f(run_start, a - 1, run_val);
    run_start = a;
    run_val = v;
    have = true;
    (void)b;
  };
  for (int i = 0; i < 64; ++i) {
    int64_t base = int64_t(i) << 16;
    const Top& t = top[i];
    if (!t.mid) { feed(base, base + 0xFFFF, t.uniform); continue; }
    for (int j = 0; j < 256; ++j) {
      int64_t mbase = base + (int64_t(j) << 8);
      const Leaf* l = t.mid->leaf[j].get();
      if (!l) { feed(mbase, mbase + 255, t.mid->uniform[j]); continue; }
      for (int k = 0; k < 256; ++k) feed(mbase + k, mbase + k, l->v[k]);
    }
  }
  if (have) f(run_start, 0x3FFFFF, run_val);
}

}  // namespace el
