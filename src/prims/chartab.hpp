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
  // Fills a whole table from its first character to its last, a run after the
  // other (for_each_run's). Not counted in char_table_writes: whoever fills a
  // table that was read before counts that himself.
  class Filler {
    CharTableObj& t_;
    int64_t at_ = 0;
    Leaf* leaf_ = nullptr;
   public:
    explicit Filler(CharTableObj& t) : t_(t) {}
    bool run(int64_t n, Value v);   // false: past the last character
    bool whole() const { return at_ == 0x400000; }
  };
  // Calls f(from, to, value) for maximal runs of `eq' own values (nil included).
  template <class F> void for_each_run(F&& f) const { for_each_run_in(0, 0x3FFFFF, f); }
  // Same, restricted to [lo, hi]: only touches the trie blocks it overlaps.
  template <class F> void for_each_run_in(int64_t lo, int64_t hi, F&& f) const;
  std::unique_ptr<CharTableObj> clone() const;
  void trace(Tracer& t) override;
};

template <> struct TypeTraits<CharTableObj> {
  static bool test(Value v) { return pvecp(v, PVec::CharTable); }
  static Value predicate() { return Q<"char-table-p">; }
  static CharTableObj* unbox(Value v) { return native_of<CharTableObj>(v); }
  static constexpr bool is_fixnum = false;
};

// Bumped by every char-table write (caches of table lookups check it).
extern uint64_t char_table_writes;

inline CharTableObj* xchartab(Value v) { return native_of<CharTableObj>(v); }
Value make_char_table(Value purpose, Value init);
bool char_table_p(Value v);
Value copy_char_table(Value ct);

template <class F>
void CharTableObj::for_each_run_in(int64_t lo, int64_t hi, F&& f) const {
  lo = lo < 0 ? 0 : lo;
  hi = hi > 0x3FFFFF ? 0x3FFFFF : hi;
  if (lo > hi) return;
  int64_t run_start = lo;
  Value run_val = Value{0};
  bool have = false;
  auto feed = [&](int64_t a, int64_t b, Value v) {
    a = a < lo ? lo : a;
    b = b > hi ? hi : b;
    if (a > b) return;
    if (have && v == run_val) return;
    if (have) f(run_start, a - 1, run_val);
    run_start = a;
    run_val = v;
    have = true;
  };
  for (int i = int(lo >> 16); i <= int(hi >> 16); ++i) {
    int64_t base = int64_t(i) << 16;
    const Top& t = top[i];
    if (!t.mid) { feed(base, base + 0xFFFF, t.uniform); continue; }
    int j0 = base < lo ? int((lo >> 8) & 255) : 0;
    int j1 = base + 0xFFFF > hi ? int((hi >> 8) & 255) : 255;
    for (int j = j0; j <= j1; ++j) {
      int64_t mbase = base + (int64_t(j) << 8);
      const Leaf* l = t.mid->leaf[j].get();
      if (!l) { feed(mbase, mbase + 255, t.mid->uniform[j]); continue; }
      int k0 = mbase < lo ? int(lo & 255) : 0, k1 = mbase + 255 > hi ? int(hi & 255) : 255;
      for (int k = k0; k <= k1; ++k) feed(mbase + k, mbase + k, l->v[k]);
    }
  }
  if (have) f(run_start, hi, run_val);
}

}  // namespace el
