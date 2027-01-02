// prims/chartab.cpp — char-table implementation and primitives.
#include "prims/chartab.hpp"
#include "prims/defun.hpp"

namespace el {

static Value list_to_vector(std::initializer_list<Value> xs) {
  Value v = make_vector(int64_t(xs.size()), Qnil);
  int64_t i = 0;
  for (Value x : xs) xvector(v)->items()[i++] = x;
  return v;
}

CharTableObj::CharTableObj() {
  purpose = dflt = parent = Qnil;
  for (Top& t : top) t.uniform = Qnil;
}

Value CharTableObj::get_own(int64_t c) const {
  if (c < 0 || c > 0x3FFFFF) return Qnil;
  const Top& t = top[c >> 16];
  if (!t.mid) return t.uniform;
  int j = int((c >> 8) & 255);
  const Leaf* l = t.mid->leaf[j].get();
  if (!l) return t.mid->uniform[j];
  return l->v[c & 255];
}

Value CharTableObj::get(int64_t c) const {
  for (const CharTableObj* t = this;;) {
    Value v = t->get_own(c);
    if (!nilp(v)) return v;
    if (!nilp(t->dflt)) return t->dflt;
    if (!pvecp(t->parent, PVec::CharTable)) return Qnil;
    t = xchartab(t->parent);
  }
}

uint64_t char_table_writes = 0;

bool CharTableObj::Filler::run(int64_t n, Value v) {
  if (n < 1 || n > 0x400000 - at_) return false;
  for (const int64_t end = at_ + n; at_ < end;) {
    Top& t = t_.top[at_ >> 16];
    if ((at_ & 0xFFFF) == 0 && end - at_ >= 0x10000) { t.mid.reset(); t.uniform = v; at_ += 0x10000; continue; }
    if ((at_ & 0xFFFF) == 0) t.mid = std::make_unique<Mid>();
    const size_t j = size_t(at_ >> 8) & 255;
    if ((at_ & 255) == 0 && end - at_ >= 256) { t.mid->uniform[j] = v; at_ += 256; continue; }
    if ((at_ & 255) == 0) {
      t.mid->uniform[j] = Qnil;
      leaf_ = (t.mid->leaf[j] = std::make_unique_for_overwrite<Leaf>()).get();
    }
    const int64_t to = std::min(end, (at_ | 255) + 1);
    std::fill(leaf_->v + (at_ & 255), leaf_->v + ((to - 1) & 255) + 1, v);
    at_ = to;
  }
  return true;
}

void CharTableObj::set_range(int64_t from, int64_t to, Value v) {
  ++char_table_writes;
  from = std::max<int64_t>(from, 0);
  to = std::min<int64_t>(to, 0x3FFFFF);
  for (int i = int(from >> 16); i <= int(to >> 16); ++i) {
    int64_t base = int64_t(i) << 16;
    int64_t a = std::max(from, base), b = std::min(to, base + 0xFFFF);
    Top& t = top[i];
    if (a == base && b == base + 0xFFFF) { t.mid.reset(); t.uniform = v; continue; }
    if (!t.mid) {
      t.mid = std::make_unique<Mid>();
      for (Value& u : t.mid->uniform) u = t.uniform;
    }
    for (int j = int((a >> 8) & 255); j <= int((b >> 8) & 255); ++j) {
      int64_t mbase = base + (int64_t(j) << 8);
      int64_t ma = std::max(a, mbase), mb = std::min(b, mbase + 255);
      if (ma == mbase && mb == mbase + 255) { t.mid->leaf[j].reset(); t.mid->uniform[j] = v; continue; }
      if (!t.mid->leaf[j]) {
        t.mid->leaf[j] = std::make_unique<Leaf>();
        for (Value& x : t.mid->leaf[j]->v) x = t.mid->uniform[j];
      }
      for (int64_t c = ma; c <= mb; ++c) t.mid->leaf[j]->v[c & 255] = v;
    }
  }
}

std::unique_ptr<CharTableObj> CharTableObj::clone() const {
  auto n = std::make_unique<CharTableObj>();
  n->purpose = purpose;
  n->dflt = dflt;
  n->parent = parent;
  n->extras = extras;
  for (int i = 0; i < 64; ++i) {
    n->top[i].uniform = top[i].uniform;
    if (!top[i].mid) continue;
    n->top[i].mid = std::make_unique<Mid>();
    for (int j = 0; j < 256; ++j) {
      n->top[i].mid->uniform[j] = top[i].mid->uniform[j];
      if (top[i].mid->leaf[j]) n->top[i].mid->leaf[j] = std::make_unique<Leaf>(*top[i].mid->leaf[j]);
    }
  }
  return n;
}

void CharTableObj::trace(Tracer& t) {
  t.mark(purpose);
  t.mark(dflt);
  t.mark(parent);
  t.mark_range(extras.data(), extras.size());
  for (Top& tp : top) {
    t.mark(tp.uniform);
    if (!tp.mid) continue;
    t.mark_range(tp.mid->uniform, 256);
    for (auto& l : tp.mid->leaf)
      if (l) t.mark_range(l->v, 256);
  }
}

Value make_char_table(Value purpose, Value init) {
  auto* ct = new CharTableObj;
  int64_t extra = 0;
  if (!symbolp(purpose)) wrong_type(Qsymbolp, purpose);
  if (!nilp(purpose)) {
    Value n = get(purpose, Q<"char-table-extra-slots">);
    if (!nilp(n)) {
      if (!fixnump(n) || xfixnum(n) < 0) wrong_type(Q<"wholenump">, n);
      extra = xfixnum(n);
      // chartab.c: the extra slots must fit in a pseudovector.
      if (extra > 4095 - 68) args_out_of_range(n, Qnil);
    }
  }
  ct->purpose = purpose;
  // chartab.c Fmake_char_table builds the table with make_vector (SIZE,
  // INIT): the default slot holds INIT too, so a char later set to nil
  // still reads as INIT.
  ct->dflt = init;
  ct->extras.assign(size_t(extra), init);
  ct->set_range(0, 0x3FFFFF, init);
  return make_native(PVec::CharTable, ct);
}

// Engine-wide accessors (aref/aset on char-tables, printing, copying).
bool char_table_p(Value v) { return pvecp(v, PVec::CharTable); }
Value char_table_ref(Value ct, int64_t c) { return xchartab(ct)->get(c); }
Value char_table_set(Value ct, int64_t c, Value v) { xchartab(ct)->set(c, v); return v; }
Value copy_char_table(Value ct) { return make_native(PVec::CharTable, xchartab(ct)->clone().release()); }
// lread.c: #^^[DEPTH MIN-CHAR CONTENTS...] is a sub-char-table, kept as
// the printer's [elispp--sub-char-table DEPTH MIN-CHAR CONTENTS...] vector
// until the enclosing #^[DEFAULT PARENT PURPOSE ASCII 64-SLOTS EXTRAS...]
// is assembled into a char-table.
[[noreturn]] static void invalid_read(const char* what) { xsignal1(Qinvalid_read_syntax, make_string_auto(what)); }
static void fill_char_table_block(CharTableObj* c, Value v, int depth, int64_t min_char) {
  static const int64_t slot_chars[4] = {65536, 4096, 128, 1};
  if (vectorp(v) && xvector(v)->size >= 3 && xvector(v)->items()[0] == intern("elispp--sub-char-table")) {
    Value* it = xvector(v)->items();
    int d = fixnump(it[1]) ? int(xfixnum(it[1])) : depth + 1;
    int64_t m = fixnump(it[2]) ? xfixnum(it[2]) : min_char;
    if (d < 1 || d > 3) invalid_read("Invalid size char-table");
    for (uint64_t i = 3; i < xvector(v)->size; ++i)
      fill_char_table_block(c, it[i], d, m + int64_t(i - 3) * slot_chars[d]);
    return;
  }
  int64_t to = std::min<int64_t>(min_char + slot_chars[depth] - 1, 0x3FFFFF);
  if (!nilp(v)) c->set_range(min_char, to, v);
}
Value make_char_table_from_vector(Value v, bool sub) {
  Vector* vec = xvector(v);
  if (sub) {
    // DEPTH MIN-CHAR CONTENTS...
    if (vec->size < 2 || !fixnump(vec->items()[0]) || !fixnump(vec->items()[1])) invalid_read("Invalid size char-table");
    int64_t depth = xfixnum(vec->items()[0]);
    static const uint64_t nslots[4] = {0, 16, 32, 128};
    if (depth < 1 || depth > 3 || vec->size != 2 + nslots[depth]) invalid_read("Invalid size char-table");
    Value out = make_vector(int64_t(vec->size) + 1, Qnil);
    xvector(out)->items()[0] = intern("elispp--sub-char-table");
    for (uint64_t i = 0; i < vec->size; ++i) xvector(out)->items()[i + 1] = vec->items()[i];
    return out;
  }
  if (vec->size < 4 + 64) invalid_read("Invalid size char-table");
  Value ct = make_char_table(Qnil, Qnil);
  GcRoot keep(ct);
  CharTableObj* c = xchartab(ct);
  Value* it = vec->items();
  c->dflt = it[0];
  c->parent = it[1];
  c->purpose = it[2];
  for (int i = 0; i < 64; ++i) fill_char_table_block(c, it[4 + i], 0, int64_t(i) * 65536);
  c->extras.assign(it + 68, it + vec->size);
  return ct;
}
Value char_table_header(Value ct) {
  CharTableObj* c = xchartab(ct);
  return list_to_vector({c->dflt, c->parent, c->purpose, c->get_own(0)});
}

// Emacs's char-table shape (chartab.c): 64 top slots of 65536 chars, then
// depth 1: 16 x 4096, depth 2: 32 x 128, depth 3: 128 chars. A block whose
// chars all hold one value is that value; otherwise a sub-char-table,
// represented for the printer as a record-like vector
// [elispp--sub-char-table DEPTH MIN-CHAR CONTENTS...].
static Value sub_block(CharTableObj* c, int depth, int64_t min_char) {
  // depth D block covers block_chars[D] chars in nslots[D] slots of slot_chars[D].
  static const int64_t block_chars[4] = {0, 65536, 4096, 128};
  static const int64_t slot_chars[4] = {0, 4096, 128, 1};
  static const int nslots[4] = {0, 16, 32, 128};
  int64_t span = block_chars[depth];
  Value first = Qnil;
  bool uniform = true, have = false;
  c->for_each_run_in(min_char, min_char + span - 1, [&](int64_t, int64_t, Value v) {
    if (!have) { first = v; have = true; }
    else if (!(v == first)) uniform = false;
  });
  if (uniform) return first;
  int n = nslots[depth];
  Value vec = make_vector(n + 3, Qnil);
  Value* it = xvector(vec)->items();
  it[0] = intern("elispp--sub-char-table");
  it[1] = make_fixnum(depth);
  it[2] = make_fixnum(min_char);
  GcRoot keep(vec);
  for (int i = 0; i < n; ++i) {
    int64_t m = min_char + int64_t(i) * slot_chars[depth];
    xvector(vec)->items()[3 + i] = depth == 3 ? c->get_own(m) : sub_block(c, depth + 1, m);
  }
  return vec;
}

Value char_table_print_vector(Value ct) {
  CharTableObj* c = xchartab(ct);
  size_t n = 4 + 64 + c->extras.size();
  Value vec = make_vector(int64_t(n), Qnil);
  GcRoot keep(vec);
  Value* it = xvector(vec)->items();
  it[0] = c->dflt;
  it[1] = c->parent;
  it[2] = c->purpose;
  for (int i = 0; i < 64; ++i) xvector(vec)->items()[4 + i] = sub_block(c, 1, int64_t(i) * 65536);
  // The ascii slot is the depth-3 block for 0..127 (or a uniform value).
  Value a = xvector(vec)->items()[4];
  for (int d = 0; d < 2 && vectorp(a) && xvector(a)->size > 3; ++d) a = xvector(a)->items()[3];
  xvector(vec)->items()[3] = a;
  for (size_t i = 0; i < c->extras.size(); ++i) xvector(vec)->items()[68 + i] = c->extras[i];
  return vec;
}

using CT = Ref<CharTableObj>;

// CHAR_TABLE_REF for C++ callers (with defaults and parents).
Value char_table_ref_value(Value ct, int64_t c) { return xchartab(ct)->get(c); }

EL_INIT(init_chartab) {
  DEFUN("make-char-table", (Value purpose, Opt<Value> init) -> Value {
    return make_char_table(purpose, init.value_or(Qnil));
  });
  DEFUN("char-table-p", (Value v) -> bool { return char_table_p(v); });
  DEFUN("char-table-subtype", (CT ct) -> Value { return ct->purpose; });
  DEFUN("char-table-parent", (CT ct) -> Value { return ct->parent; });
  DEFUN("set-char-table-parent", (CT ct, Value p) -> Value {
    if (!nilp(p)) as<CharTableObj>(p);
    for (Value q = p; char_table_p(q); q = xchartab(q)->parent)
      if (q == ct.value()) error("Attempt to make a chartable be its own parent");
    ct->parent = p;
    ++char_table_writes;
    return p;
  });
  DEFUN("char-table-extra-slot", (CT ct, Nat n) -> Value {
    if (size_t(n.get()) >= ct->extras.size()) args_out_of_range(ct, n);
    return ct->extras[size_t(n.get())];
  });
  DEFUN("set-char-table-extra-slot", (CT ct, Nat n, Value v) -> Value {
    if (size_t(n.get()) >= ct->extras.size()) args_out_of_range(ct, n);
    return ct->extras[size_t(n.get())] = v;
  });
  DEFUN("char-table-range", (CT ct, Value range) -> Value {
    if (nilp(range)) return ct->dflt;
    if (fixnump(range)) return ct->get(xfixnum(range));
    if (consp(range)) return ct->get(as<Character>(XCAR(range)).get());
    error("Invalid RANGE argument to `char-table-range'");
  });
  DEFUN("set-char-table-range", (CT ct, Value range, Value v) -> Value {
    if (nilp(range)) ct->dflt = v, ++char_table_writes;
    else if (range == Qt) ct->set_range(0, 0x3FFFFF, v);
    else if (fixnump(range)) ct->set(as<Character>(range).get(), v);
    else if (consp(range)) ct->set_range(as<Character>(XCAR(range)).get(), as<Character>(XCDR(range)).get(), v);
    else error("Invalid RANGE argument to `set-char-table-range'");
    return v;
  });
  DEFUN("map-char-table", (Value fn, CT ct) -> Value {
    // Like map_char_table: runs of `eq' values (default filled in for
    // unset chars); keys are a char or (FROM . TO); nil runs are skipped.
    struct Run { int64_t a, b; Value v; };
    std::vector<Run> runs;
    Value dflt = ct->dflt;
    ct->for_each_run([&](int64_t a, int64_t b, Value v) {
      Value eff = nilp(v) ? dflt : v;
      if (!runs.empty() && runs.back().v == eff && runs.back().b + 1 == a) runs.back().b = b;
      else runs.push_back({a, b, eff});
    });
    GcVec keep;
    for (Run& r : runs) keep.push_back(r.v);
    // chartab.c: a char-code-property table whose values are indexes into the
    // vector in extra slot 4 is mapped with decoded values (uniprop decoder).
    Value decoder = Qnil;
    if (ct->purpose == Q<"char-code-property-table"> && ct->extras.size() >= 5 && vectorp(ct->extras[4]))
      decoder = ct->extras[4];
    keep.push_back(decoder);
    for (Run& r : runs) {
      if (nilp(r.v)) continue;
      Value v = r.v;
      if (!nilp(decoder) && fixnump(v) && xfixnum(v) >= 0 && uint64_t(xfixnum(v)) < xvector(decoder)->size)
        v = xvector(decoder)->items()[xfixnum(v)];
      Value key = r.a == r.b ? make_fixnum(r.a) : cons(make_fixnum(r.a), make_fixnum(r.b));
      funcall_lisp(fn, {key, v});
    }
    return Qnil;
  });
  DEFUN("optimize-char-table", (CT ct, Opt<Value> test) -> Value { return Qnil; });
}

}  // namespace el
