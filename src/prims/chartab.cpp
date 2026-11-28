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

void CharTableObj::set_range(int64_t from, int64_t to, Value v) {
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
  if (symbolp(purpose) && !nilp(purpose)) {
    Value n = get(purpose, Q<"char-table-extra-slots">);
    if (fixnump(n)) extra = xfixnum(n);
    if (extra > 10) args_out_of_range(n, Qnil);
  }
  ct->purpose = purpose;
  ct->extras.assign(size_t(extra), init);
  ct->set_range(0, 0x3FFFFF, init);
  return make_native(PVec::CharTable, ct);
}

// Engine-wide accessors (aref/aset on char-tables, printing, copying).
bool char_table_p(Value v) { return pvecp(v, PVec::CharTable); }
Value char_table_ref(Value ct, int64_t c) { return xchartab(ct)->get(c); }
Value char_table_set(Value ct, int64_t c, Value v) { xchartab(ct)->set(c, v); return v; }
Value copy_char_table(Value ct) { return make_native(PVec::CharTable, xchartab(ct)->clone().release()); }
Value make_char_table_from_vector(Value v, bool sub) { return make_char_table(Qnil, Qnil); }
Value char_table_header(Value ct) {
  CharTableObj* c = xchartab(ct);
  return list_to_vector({c->dflt, c->parent, c->purpose, c->get_own(0)});
}

using CT = Ref<CharTableObj>;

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
    if (nilp(range)) ct->dflt = v;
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
    for (Run& r : runs) {
      if (nilp(r.v)) continue;
      Value key = r.a == r.b ? make_fixnum(r.a) : cons(make_fixnum(r.a), make_fixnum(r.b));
      funcall_lisp(fn, {key, r.v});
    }
    return Qnil;
  });
  DEFUN("optimize-char-table", (CT ct, Opt<Value> test) -> Value { return Qnil; });
  DEFUN("unicode-property-table-internal", (Value p) -> Value { return Qnil; });
  DEFUN("get-unicode-property-internal", (Value table, Value c) -> Value {
    return char_table_p(table) ? xchartab(table)->get(as<Character>(c).get()) : Qnil;
  });
  DEFUN("put-unicode-property-internal", (Value table, Value c, Value v) -> Value {
    if (char_table_p(table)) xchartab(table)->set(as<Character>(c).get(), v);
    return Qnil;
  });
}

}  // namespace el
