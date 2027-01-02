// prims/lists.cpp — lists and generic sequence functions.
#include <algorithm>
#include "editor/textprop.hpp"
#include "compiler/compiler.hpp"
#include "prims/tail.hpp"
#include "core/bignum.hpp"
#include "prims/chartab.hpp"
#include "prims/defun.hpp"
#include "prims/strings.hpp"

namespace el {

extern bool symbols_with_pos_enabled_flag;
bool symbols_with_pos_eq(Value a, Value b);
// lisp.h EQ: identity, plus symbols-with-pos equality when enabled.
[[gnu::always_inline]] static inline bool pos_eq(Value a, Value b) {
  return a == b || (symbols_with_pos_enabled_flag && symbols_with_pos_eq(a, b));
}

bool bool_vector_p(Value v);
bool markerp_ext(Value v);
int64_t bool_vector_size(Value v);
bool bool_vector_ref(Value v, int64_t i);
Value make_bool_vector(int64_t n, bool init);
void bool_vector_set(Value v, int64_t i, bool b);
Value copy_char_table(Value ct);

// Visit each element of any sequence, in order.
template <class F>
static void for_each_elt(Value seq, F&& f) {
  match(
      seq,
      [&](Ref<List> l) {
        Value x = l;
        for (TailCheck tc(l); consp(x); x = XCDR(x), tc.step(x)) f(XCAR(x));
        if (!nilp(x)) wrong_type(Qlistp, x);   // fns.c CHECK_LIST_END (tail, tail)
      },
      [&](Ref<Vector> v) {
        for (uint64_t i = 0; i < v->size; ++i) f(v->items()[i]);
      },
      [&](Ref<String> s) {
        for (int64_t c : string_to_chars(s)) f(make_fixnum(c));
      },
      [&](Value other) {
        if (bool_vector_p(other)) {
          for (int64_t i = 0; i < bool_vector_size(other); ++i) f(boolv(bool_vector_ref(other, i)));
        } else if (closurep(other) || recordp(other)) {
          VecLike* x = xvec(other);
          for (uint64_t i = 0; i < x->size; ++i) f(aref_value(other, make_fixnum(int64_t(i))));
        } else {
          wrong_type(Qsequencep, other);
        }
      });
}

Value length_value(Value s) {
  return match(
      s,
      [](Ref<List> l) { return make_fixnum(list_length(l)); },
      [](Ref<String> x) { return make_fixnum(x->size); },
      [](Ref<Vector> v) { return make_fixnum(int64_t(v->size)); },
      [](Value o) -> Value {
        if (bool_vector_p(o)) return make_fixnum(bool_vector_size(o));
        if (closurep(o) || recordp(o)) return make_fixnum(int64_t(xvec(o)->size));
        if (pvecp(o, PVec::CharTable)) return make_fixnum(MAX_CHAR + 1);
        wrong_type(Qsequencep, o);
      });
}

static Value seq_to_list(Value seq) {
  if (listp(seq)) return seq;
  GcVec xs;
  for_each_elt(seq, [&](Value x) { xs.push_back(x); });
  Value r = Qnil;
  for (size_t i = xs.size(); i-- > 0;) r = cons(xs[i], r);
  return r;
}

static Value copy_list(Value l) {
  Value head = Qnil, tail = Qnil;
  for (; consp(l); l = XCDR(l)) {
    Value c = cons(XCAR(l), Qnil);
    if (nilp(head)) head = c;
    else xcons(tail)->cdr = c;
    tail = c;
  }
  if (!nilp(tail)) xcons(tail)->cdr = l;
  return head;
}
// fns.c Fcopy_sequence on a list: a proper list is required.
static Value copy_proper_list(Value l) {
  Value head = Qnil, tail = Qnil;
  GcRoot kh(head);
  Value x = l;
  for (TailCheck tc(l); consp(x); x = XCDR(x), tc.step(x)) {
    Value c = cons(XCAR(x), Qnil);
    if (nilp(head)) head = c;
    else xcons(tail)->cdr = c;
    tail = c;
  }
  if (!nilp(x)) wrong_type(Qlistp, x);   // CHECK_LIST_END (tail, tail)
  return head;
}

static Value copy_sequence(Value s) {
  return match(
      s,
      [](Ref<List> l) { return copy_proper_list(l); },
      [](Ref<String> x) {
        Value r = make_string(x->sv(), x->multibyte());
        xstring(r)->plist = copy_list(x->plist);
        return r;
      },
      [](Ref<Vector> v) {
        Value r = make_vector(int64_t(v->size), Qnil);
        std::copy_n(v->items(), v->size, xvector(r)->items());
        return r;
      },
      [](Value o) -> Value {
        if (recordp(o)) {
          Value r = make_pvec(PVec::Record, int64_t(xvec(o)->size), Qnil);
          std::copy_n(xvector(o)->items(), xvec(o)->size, xvector(r)->items());
          return r;
        }
        if (bool_vector_p(o)) {
          Value r = make_bool_vector(bool_vector_size(o), false);
          for (int64_t i = 0; i < bool_vector_size(o); ++i) bool_vector_set(r, i, bool_vector_ref(o, i));
          return r;
        }
        if (pvecp(o, PVec::CharTable)) return copy_char_table(o);
        wrong_type(Qsequencep, o);
      });
}

// ------------------------------------------------------------ mapping
static Value mapcar_vec(Value fn, Value seq, bool collect);
// Over a list nothing of C++'s is live while FN runs (no vector of results:
// they are consed as they come), so a throw out of FN to a catch outside
// may jump (runtime.hpp): `seq-some', `cl-some', a `catch' around a `mapc'.
static Value mapcar(Value fn, Value seq, bool collect) {
  if (!listp(seq)) return mapcar_vec(fn, seq, collect);
  // fns.c: Flength first (signals on a dotted or circular list), then
  // at most that many elements, tolerating FN modifying the list.
  int64_t n = list_length(seq);
  Value l = seq;
  Value head = Qnil, tail = Qnil;
  GcRoot keep(head);
  for (int64_t k = 0; k < n && consp(l); ++k, l = XCDR(l)) {
    Value arg = XCAR(l);
    Value r = funcall_raw(fn, &arg, 1);
    if (!collect) continue;
    Value c = cons(r, Qnil);
    if (nilp(head)) keep.v = head = c;
    else xcons(tail)->cdr = c;
    tail = c;
  }
  return head;
}
static Value mapcar_vec(Value fn, Value seq, bool collect) {
  GcVec out;
  {
    GcVec elts;
    for_each_elt(seq, [&](Value x) { elts.push_back(x); });
    for (Value x : elts) {
      Value r = funcall_lisp(fn, {x});
      if (collect) out.push_back(r);
    }
  }
  Value r = Qnil;
  for (size_t i = out.size(); i-- > 0;) r = cons(out[i], r);
  return r;
}

// ------------------------------------------------------------ sorting

int compare_strings(Value a, Value b);   // strings.cpp
static int value_cmp(Value a, Value b, int depth);
bool value_less(Value a, Value b) { return value_cmp(a, b, 200) < 0; }

static int value_cmp(Value a, Value b, int depth) {
  extern int arith_cmp(Value, Value);
  if (depth < 0) error("Maximum depth exceeded in comparison");
tail:
  if (a == b) return 0;
  {
    // fns.c value_cmp: two symbols with position compare by their bare
    // symbols; a symbol with position and anything else only when
    // symbols-with-pos-enabled (otherwise type-mismatch).
    extern bool symbol_with_pos_p(Value);
    extern Value symbol_with_pos_sym(Value);
    bool pa = symbol_with_pos_p(a), pb = symbol_with_pos_p(b);
    if ((pa && pb) || symbols_with_pos_enabled_flag) {
      if (pa) a = symbol_with_pos_sym(a);
      if (pb) b = symbol_with_pos_sym(b);
    }
    if (a == b) return 0;
  }
  if (numberp(a) && numberp(b)) {
    int c = arith_cmp(a, b);
    return c == 2 ? 0 : c;  // NaN: unordered
  }
  if (stringp(a) && stringp(b)) return compare_strings(a, b);
  if (symbolp(a)) {
    if (symbolp(b)) return compare_strings(xsymbol(a)->name, xsymbol(b)->name);
    if (consp(b) && nilp(a)) return -1;
  }
  if (consp(a)) {
    TailCheck tc(b);
    while (consp(b)) {
      int c = value_cmp(XCAR(a), XCAR(b), depth - 1);
      if (c) return c;
      a = XCDR(a);
      if (!consp(a)) { b = XCDR(b); goto tail; }
      b = XCDR(b);
      tc.step(b);
    }
    if (nilp(b)) return 1;
  }
  if (veclikep(a) && veclikep(b) && xvec(a)->type == xvec(b)->type) {
    PVec t = xvec(a)->type;
    if (t == PVec::Normal || t == PVec::Record) {
      Vector *x = xvector(a), *y = xvector(b);
      uint64_t n = std::min(x->size, y->size);
      for (uint64_t i = 0; i < n; ++i) {
        int c = value_cmp(x->items()[i], y->items()[i], depth - 1);
        if (c) return c;
      }
      return x->size < y->size ? -1 : x->size > y->size;
    }
    if (t == PVec::BoolVector || t == PVec::Marker || t == PVec::Buffer || t == PVec::Process) {
      if (t == PVec::Marker) {
        Value ba = funcall_lisp(Q<"marker-buffer">, {a}), bb = funcall_lisp(Q<"marker-buffer">, {b});
        if (nilp(ba)) return nilp(bb) ? 0 : -1;
        if (nilp(bb)) return 1;
        int c = value_cmp(ba, bb, depth - 1);
        if (c) return c;
        a = funcall_lisp(Q<"marker-position">, {a}); b = funcall_lisp(Q<"marker-position">, {b});
        goto tail;
      }
      if (t == PVec::Buffer) {
        Value na = funcall_lisp(Q<"buffer-name">, {a}), nb = funcall_lisp(Q<"buffer-name">, {b});
        if (nilp(na)) return nilp(nb) ? 0 : -1;
        if (nilp(nb)) return 1;
        a = na; b = nb; goto tail;
      }
      if (t == PVec::Process) {
        a = funcall_lisp(Q<"process-name">, {a}); b = funcall_lisp(Q<"process-name">, {b});
        goto tail;
      }
      // bool-vector: lexicographic on bits, then length
      Value la = funcall_lisp(Q<"length">, {a}), lb = funcall_lisp(Q<"length">, {b});
      int64_t n = std::min(xfixnum(la), xfixnum(lb));
      for (int64_t i = 0; i < n; ++i) {
        bool x = !nilp(aref_value(a, make_fixnum(i))), y = !nilp(aref_value(b, make_fixnum(i)));
        if (x != y) return x ? 1 : -1;
      }
      return xfixnum(la) < xfixnum(lb) ? -1 : xfixnum(la) > xfixnum(lb);
    }
    return 0;
  }
  xsignal2(Q<"type-mismatch">, a, b);
}

void tim_sort(Value predicate, Value keyfunc, Value* seq, ptrdiff_t length, bool reverse);   // timsort.cpp

// fns.c sort_list / sort_vector: copy into a (rooted) array, tim_sort it
// exactly like sort.c, then write back or build the result.
static Value sort_impl(Value seq, Value pred, Value key, bool reverse, bool in_place) {
  GcVec v;
  for_each_elt(seq, [&](Value x) { v.push_back(x); });
  if (v.size() >= 2) tim_sort(pred, key, v.data(), ptrdiff_t(v.size()), reverse);
  if (listp(seq)) {
    if (in_place) {
      size_t i = 0;
      for (Value l = seq; consp(l); l = XCDR(l)) xcons(l)->car = v[i++];
      return seq;
    }
    Value r = Qnil;
    for (size_t i = v.size(); i-- > 0;) r = cons(v[i], r);
    return r;
  }
  if (vectorp(seq)) {
    Value target = in_place ? seq : make_vector(int64_t(v.size()), Qnil);
    std::copy(v.begin(), v.end(), xvector(target)->items());
    return target;
  }
  wrong_type(Qlistp, seq);
}

bool markerp_ext(Value v) { return pvecp(v, PVec::Marker); }

static int64_t take_count(Value n) {
  if (fixnump(n)) return xfixnum(n);
  if (bignump(n)) return mpz_sgn(xbignum(n)->z) < 0 ? 0 : MOST_POSITIVE_FIXNUM;
  wrong_type(Qintegerp, n);
}

static int64_t length_internal(Value s, int64_t len) {
  if (len < 0xffff) {
    while (consp(s)) { if (--len <= 0) return -1; s = XCDR(s); }
  } else {
    TailCheck tc(s);
    while (consp(s)) { if (--len <= 0) return -1; s = XCDR(s); tc.step(s); }
  }
  return len;
}

// ------------------------------------------------------------ plists
Value plist_get(Value plist, Value prop, Value pred) {   // (also the compiler's inline `plist-get')
  TailCheck tc(plist);
  for (Value l = plist; consp(l) && consp(XCDR(l)); l = XCDR(XCDR(l))) {
    bool hit = nilp(pred) ? pos_eq(XCAR(l), prop) : !nilp(funcall_lisp(pred, {XCAR(l), prop}));
    if (hit) return XCAR(XCDR(l));
    if (tc.cycle(XCDR(XCDR(l)))) break;
  }
  return Qnil;
}

static Value plist_put(Value plist, Value prop, Value val, Value pred) {
  Value prev = Qnil;
  TailCheck tc(plist);
  Value l = plist;
  for (; consp(l) && consp(XCDR(l)); l = XCDR(XCDR(l))) {
    bool hit = nilp(pred) ? pos_eq(XCAR(l), prop) : !nilp(funcall_lisp(pred, {XCAR(l), prop}));
    if (hit) { xcons(XCDR(l))->car = val; return plist; }
    prev = XCDR(l);
    tc.step(XCDR(XCDR(l)));
  }
  if (!nilp(l)) wrong_type(Qplistp, plist);
  Value cell = cons(prop, cons(val, Qnil));
  if (nilp(prev)) return cell;
  xcons(prev)->cdr = cell;
  return plist;
}

// ------------------------------------------------------------ primitives
static bool member_test(Value a, Value b, int kind) {
  return kind == 0 ? a == b : kind == 1 ? eql(a, b) : equal(a, b);
}

EL_INIT(init_lists) {
  // fns.c: Vfeatures = list1 (Qemacs); terminal.c and dispnew.c then
  // unconditionally provide multi-tty and tty-child-frames.
  defvar_lisp("features", list({Q<"tty-child-frames">, Q<"multi-tty">, Q<"emacs">}));
  // fns.c: Fmake_var_non_special (Qfeatures) — a `features' lexical
  // variable (cl-loop for features in ...) stays lexical.
  xsymbol(Qfeatures)->special = false;

  DEFUN("length", (Value s) -> Value { return length_value(s); });
  DEFUN("safe-length", (Value l) -> int64_t {
    int64_t n = 0;
    Value slow = l;
    while (consp(l)) {
      l = XCDR(l);
      ++n;
      if ((n & 1) == 0) { slow = XCDR(slow); if (slow == l) break; }
    }
    return n;
  });
  DEFUN("proper-list-p", (Value l) -> Value {
    int64_t n = 0;
    Value slow = l;
    while (consp(l)) {
      l = XCDR(l);
      ++n;
      if ((n & 1) == 0) { slow = XCDR(slow); if (slow == l) return Qnil; }
    }
    return nilp(l) ? make_fixnum(n) : Qnil;
  });
  DEFUN("length=", (Value s, Int64 n) -> bool {
    if (n < 0) return false;
    if (consp(s)) return length_internal(s, n + 1) == 1;
    return xfixnum(length_value(s)) == n;
  });
  DEFUN("length<", (Value s, Int64 n) -> bool {
    if (consp(s)) return length_internal(s, n) != -1;
    return xfixnum(length_value(s)) < n;
  });
  DEFUN("length>", (Value s, Int64 n) -> bool {
    if (consp(s)) return length_internal(s, n + 1) == -1;
    return xfixnum(length_value(s)) > n;
  });
  DEFUN("list", (Rest r) -> Value {
    Value l = Qnil;
    for (int64_t i = r.n; i-- > 0;) l = cons(r[i], l);
    return l;
  });
  DEFUN("make-list", (Nat n, Value init) -> Value {
    Value l = Qnil;
    for (int64_t i = 0; i < n; ++i) l = cons(init, l);
    return l;
  });
  DEFUN("append", (Rest r) -> Value {
    if (r.n == 0) return Qnil;
    Value result = r[r.n - 1];
    for (int64_t i = r.n - 1; i-- > 0;) {
      Value seq = seq_to_list(r[i]);
      GcVec xs;
      Value l = seq;
      if (consp(seq)) {
        TailCheck tc(seq);
        for (; consp(l); l = XCDR(l)) { xs.push_back(XCAR(l)); tc.step(XCDR(l)); }
        if (!nilp(l)) wrong_type(Qlistp, l);   // CHECK_LIST_END (arg, arg)
      }
      if (!listp(seq)) wrong_type(Qsequencep, r[i]);
      for (size_t k = xs.size(); k-- > 0;) result = cons(xs[k], result);
    }
    return result;
  });
  DEFUN("nconc", (Rest r) -> Value {
    Value result = Qnil, tail = Qnil;
    for (int64_t i = 0; i < r.n; ++i) {
      Value x = r[i];
      if (nilp(x)) continue;
      if (nilp(result)) result = x;
      else xcons(tail)->cdr = x;
      if (i == r.n - 1) break;
      if (!consp(x)) wrong_type(Qconsp, x);
      tail = x;
      TailCheck tc(x);
      while (consp(XCDR(tail))) { tail = XCDR(tail); tc.step(tail); }
    }
    return result;
  });
  DEFUN("reverse", (Value s) -> Value {
    if (listp(s)) {
      Value r = Qnil;
      TailCheck tc(s); Value l = s;
      for (; consp(l); l = XCDR(l)) { r = cons(XCAR(l), r); tc.step(XCDR(l)); }
      if (!nilp(l)) wrong_type(Qlistp, l);   // CHECK_LIST_END (seq, seq)
      return r;
    }
    if (vectorp(s)) {
      Vector* v = xvector(s);
      Value r = make_vector(int64_t(v->size), Qnil);
      std::reverse_copy(v->items(), v->items() + v->size, xvector(r)->items());
      return r;
    }
    if (stringp(s)) {
      std::vector<int64_t> cs = string_to_chars(s);
      std::reverse(cs.begin(), cs.end());
      return chars_to_string(cs);
    }
    if (bool_vector_p(s)) {
      int64_t n = bool_vector_size(s);
      Value r = make_bool_vector(n, false);
      for (int64_t i = 0; i < n; ++i) bool_vector_set(r, n - 1 - i, bool_vector_ref(s, i));
      return r;
    }
    wrong_type(Qsequencep, s);
  });
  DEFUN("nreverse", (Value s) -> Value {
    if (listp(s)) {
      // fns.c: reverse in place, then CHECK_LIST_END (tail, seq) with SEQ
      // (now the last cell of the reversed part); circular lists signal.
      Value prev = Qnil, tail = s;
      while (consp(tail)) {
        Value next = XCDR(tail);
        if (next == s) xsignal1(Qcircular_list, s);
        xcons(tail)->cdr = prev;
        prev = tail;
        tail = next;
      }
      if (!nilp(tail)) wrong_type(Qlistp, s);
      return prev;
    }
    if (vectorp(s)) {
      Vector* v = xvector(s);
      std::reverse(v->items(), v->items() + v->size);
      return s;
    }
    if (stringp(s)) {
      std::vector<int64_t> cs = string_to_chars(s);
      std::reverse(cs.begin(), cs.end());
      for (size_t i = 0; i < cs.size(); ++i) string_set_char(s, int64_t(i), cs[i]);
      return s;
    }
    if (bool_vector_p(s)) {
      int64_t n = bool_vector_size(s);
      for (int64_t i = 0; i < n / 2; ++i) {
        bool a = bool_vector_ref(s, i), b = bool_vector_ref(s, n - 1 - i);
        bool_vector_set(s, i, b);
        bool_vector_set(s, n - 1 - i, a);
      }
      return s;
    }
    wrong_type(Qsequencep, s);
  });
  DEFUN("copy-sequence", (Value s) -> Value { return copy_sequence(s); });
  DEFUN("copy-alist", (Ref<List> a) -> Value {
    Value r = copy_list(a);
    for (Value l = r; consp(l); l = XCDR(l))
      if (consp(XCAR(l))) xcons(l)->car = cons(XCAR(XCAR(l)), XCDR(XCAR(l)));
    return r;
  });
  DEFUN("elt", (Value s, Int64 n) -> Value {
    if (listp(s)) return car(nthcdr_value(n, s));
    return aref_value(s, n);
  });
  DEFUN("member", (Value x, Value l) -> Value {
    TailCheck tc(l); Value t = l;
    // (a number or a symbol is found by `eq' alone; anything else may equal what is not it)
    extern bool symbols_with_pos_enabled_flag;
    const bool plain = fixnump(x) || (symbolp(x) && !symbols_with_pos_enabled_flag);
    for (; consp(t); t = XCDR(t)) { if (XCAR(t) == x || (!plain && equal(XCAR(t), x))) return t; tc.step(XCDR(t)); }
    tc.end(t); return Qnil;
  });
  DEFUN("memql", (Value x, Value l) -> Value {
    TailCheck tc(l); Value t = l;
    for (; consp(t); t = XCDR(t)) { if (eql(XCAR(t), x)) return t; tc.step(XCDR(t)); }
    tc.end(t); return Qnil;
  });
  DEFUN("assoc", (Value k, Value l, Opt<Value> testfn) -> Value {
    TailCheck tc(l); Value t = l;
    for (; consp(t); t = XCDR(t)) {
      Value e = XCAR(t);
      if (consp(e)) {
        bool hit = testfn && !nilp(*testfn) ? !nilp(funcall_lisp(*testfn, {XCAR(e), k})) : (XCAR(e) == k || equal(XCAR(e), k));
        if (hit) return e;
      }
      tc.step(XCDR(t));
    }
    tc.end(t); return Qnil;
  });
  DEFUN("assoc-string", (Value k, Value l, Opt<Value> fold) -> Value {
    if (symbolp(k)) k = xsymbol(k)->name;
    std::vector<int64_t> kc = string_to_chars(k);
    if (fold) for (int64_t& c : kc) c = downcase_char(c);
    for (Value t = l; consp(t); t = XCDR(t)) {
      Value e = XCAR(t);
      Value ek = consp(e) ? XCAR(e) : e;
      if (symbolp(ek)) ek = xsymbol(ek)->name;
      if (!stringp(ek)) continue;
      std::vector<int64_t> ec = string_to_chars(ek);
      if (fold) for (int64_t& c : ec) c = downcase_char(c);
      if (ec == kc) return e;
    }
    return Qnil;
  });
  DEFUN("rassq", (Value k, Value l) -> Value {
    TailCheck tc(l); Value t = l;
    for (; consp(t); t = XCDR(t)) {
      if (consp(XCAR(t)) && pos_eq(XCDR(XCAR(t)), k)) return XCAR(t);
      tc.step(XCDR(t));
    }
    tc.end(t); return Qnil;
  });
  DEFUN("rassoc", (Value k, Value l) -> Value {
    TailCheck tc(l); Value t = l;
    for (; consp(t); t = XCDR(t)) {
      if (consp(XCAR(t)) && equal(XCDR(XCAR(t)), k)) return XCAR(t);
      tc.step(XCDR(t));
    }
    tc.end(t); return Qnil;
  });
  DEFUN("delq", (Value x, Value l) -> Value {
    Value head = l, prev = Qnil;
    TailCheck tc(l); Value t = l;
    for (; consp(t); t = XCDR(t)) {
      if (pos_eq(XCAR(t), x)) {
        if (nilp(prev)) head = XCDR(t);
        else xcons(prev)->cdr = XCDR(t);
      } else prev = t;
      tc.step(XCDR(t));
    }
    tc.end(t);
    return head;
  });
  DEFUN("delete", (Value x, Value s) -> Value {
    if (listp(s)) {
      Value head = s, prev = Qnil;
      TailCheck tc(s); Value t = s;
      for (; consp(t); t = XCDR(t)) {
        if (equal(XCAR(t), x)) {
          if (nilp(prev)) head = XCDR(t);
          else xcons(prev)->cdr = XCDR(t);
        } else prev = t;
        tc.step(XCDR(t));
      }
      tc.end(t);
      return head;
    }
    GcVec keep;
    for_each_elt(s, [&](Value e) { if (!equal(e, x)) keep.push_back(e); });
    if (vectorp(s)) {
      Value r = make_vector(int64_t(keep.size()), Qnil);
      std::copy(keep.begin(), keep.end(), xvector(r)->items());
      return r;
    }
    std::vector<int64_t> cs;
    for (Value c : keep) cs.push_back(xfixnum(c));
    return chars_to_string(cs);
  });
  DEFUN("remq", (Value x, Value l) -> Value {
    bool any = false;
    for (Value t = l; consp(t); t = XCDR(t)) if (pos_eq(XCAR(t), x)) { any = true; break; }
    if (!any) return l;
    GcVec keep;
    for (Value t = l; consp(t); t = XCDR(t)) if (!pos_eq(XCAR(t), x)) keep.push_back(XCAR(t));
    Value r = Qnil;
    for (size_t i = keep.size(); i-- > 0;) r = cons(keep[i], r);
    return r;
  });
  DEFUN("take", (Value n, Value l) -> Value {
    int64_t k = take_count(n);
    if (k <= 0) return Qnil;
    if (!listp(l)) wrong_type(Qlistp, l);
    if (nilp(l)) return Qnil;
    Value ret = cons(XCAR(l), Qnil), prev = ret;
    GcRoot keep(ret);
    --k; l = XCDR(l);
    while (k > 0 && consp(l)) {
      Value p = cons(XCAR(l), Qnil);
      xcons(prev)->cdr = p; prev = p; --k; l = XCDR(l);
    }
    if (k > 0 && !nilp(l)) wrong_type(Qlistp, l);
    return ret;
  });
  DEFUN("ntake", (Value n, Value l) -> Value {
    int64_t k = take_count(n);
    if (k <= 0) return Qnil;
    if (!listp(l)) wrong_type(Qlistp, l);
    Value t = l;
    for (--k; k > 0 && consp(t); --k) t = XCDR(t);
    if (consp(t)) xcons(t)->cdr = Qnil;
    else if (!nilp(t)) wrong_type(Qlistp, l);
    return l;
  });
  DEFUN("mapcar", (Value fn, Value seq) -> Value { return mapcar(fn, seq, true); });
  DEFUN("mapc", (Value fn, Value seq) -> Value { mapcar(fn, seq, false); return seq; });
  xsubr(xsymbol(Q<"mapcar">)->function)->barrier = 0;
  xsubr(xsymbol(Q<"mapc">)->function)->barrier = 0;
  DEFUN("mapcan", (Value fn, Value seq) -> Value {
    Value results = mapcar(fn, seq, true);
    GcRoot keep(results);
    Value head = Qnil, tail = Qnil;
    for (Value l = results; consp(l); l = XCDR(l)) {
      Value x = XCAR(l);
      if (!consp(x)) continue;
      if (nilp(head)) head = x;
      else xcons(tail)->cdr = x;
      tail = x;
      while (consp(XCDR(tail))) tail = XCDR(tail);
    }
    return head;
  });
  DEFUN("mapconcat", (Value fn, Value seq, Opt<Value> sep) -> Value {
    Value parts = mapcar(fn, seq, true);
    GcRoot keep(parts);
    GcVec args;
    Value separator = sep.value_or(make_string("", false));
    bool first = true;
    for (Value l = parts; consp(l); l = XCDR(l)) {
      if (!first) args.push_back(separator);
      args.push_back(XCAR(l));
      first = false;
    }
    return Fconcat(args.data(), int64_t(args.size()));
  });
  DEFUN("vconcat", (Rest r) -> Value {
    GcVec xs;
    for (Value s : r) for_each_elt(s, [&](Value x) { xs.push_back(x); });
    Value v = make_vector(int64_t(xs.size()), Qnil);
    std::copy(xs.begin(), xs.end(), xvector(v)->items());
    return v;
  });
  DEFUN("vector", (Rest r) -> Value {
    Value v = make_vector(r.n, Qnil);
    std::copy(r.begin(), r.end(), xvector(v)->items());
    return v;
  });
  DEFUN("make-vector", (Nat n, Value init) -> Value { return make_vector(n, init); });
  DEFUN("record", (Value type, Rest r) -> Value {
    Value v = make_pvec(PVec::Record, r.n + 1, Qnil);
    xvector(v)->items()[0] = type;
    std::copy(r.begin(), r.end(), xvector(v)->items() + 1);
    return v;
  });
  DEFUN("make-record", (Value type, Nat n, Value init) -> Value {
    Value v = make_pvec(PVec::Record, n + 1, init);
    xvector(v)->items()[0] = type;
    return v;
  });
  DEFUN("fillarray", (Value a, Value x) -> Value {
    if (vectorp(a)) std::fill_n(xvector(a)->items(), xvector(a)->size, x);
    else if (stringp(a)) for (int64_t i = 0; i < xstring(a)->size; ++i) string_set_char(a, i, as<Character>(x));
    else if (bool_vector_p(a)) for (int64_t i = 0; i < bool_vector_size(a); ++i) bool_vector_set(a, i, !nilp(x));
    else if (pvecp(a, PVec::CharTable)) {
      xchartab(a)->set_range(0, MAX_CHAR, x);
    } else wrong_type(Qarrayp, a);
    return a;
  });
  DEFUN("sort", (Value seq, Rest r) -> Value {
    // (sort SEQ PRED) old style, or (sort SEQ &key :key :lessp :reverse :in-place)
    Value key = Qnil, lessp = Qnil;
    bool reverse = false, in_place = false;
    if (r.n == 1) {
      lessp = r[0];
      in_place = true;
    } else if (r.n % 2 == 1) {
      error("Invalid argument list");
    } else {
      for (int64_t i = 0; i + 1 < r.n; i += 2) {
        if (r[i] == Q<":key">) key = r[i + 1];
        else if (r[i] == Q<":lessp">) lessp = r[i + 1];
        else if (r[i] == Q<":reverse">) reverse = !nilp(r[i + 1]);
        else if (r[i] == Q<":in-place">) in_place = !nilp(r[i + 1]);
        else xsignal2(Qerror, make_string_auto("Invalid keyword argument"), r[i]);
      }
    }
    if (!nilp(seq) && !consp(seq) && !vectorp(seq)) wrong_type(Q<"list-or-vector-p">, seq);
    return sort_impl(seq, lessp, key, reverse, in_place);
  });
  DEFUN("value<", (Value a, Value b) -> bool { return value_less(a, b); });
  DEFUN("plist-get", (Value pl, Value prop, Opt<Value> pred) -> Value {
    return plist_get(pl, prop, pred.value_or(Qnil));
  });
  DEFUN("plist-put", (Value pl, Value prop, Value val, Opt<Value> pred) -> Value {
    return plist_put(pl, prop, val, pred.value_or(Qnil));
  });
  DEFUN("plist-member", (Value pl, Value prop, Opt<Value> pred) -> Value {
    TailCheck tc(pl); Value l = pl;
    for (; consp(l); l = XCDR(XCDR(l))) {
      bool hit = pred ? !nilp(funcall_lisp(*pred, {XCAR(l), prop})) : pos_eq(XCAR(l), prop);
      if (hit) return l;
      if (!consp(XCDR(l))) { l = XCDR(l); break; }
      tc.step(XCDR(XCDR(l)));
    }
    if (!nilp(l)) wrong_type(Qplistp, pl);
    return Qnil;
  });
  DEFUN("lax-plist-get", (Value pl, Value prop) -> Value { return plist_get(pl, prop, Qequal); });
  DEFUN("lax-plist-put", (Value pl, Value prop, Value v) -> Value { return plist_put(pl, prop, v, Qequal); });
  DEFUN("equal-including-properties", (Value a, Value b) -> bool {
    if (!equal(a, b)) return false;
    if (stringp(a) && stringp(b)) {
      Value pa = xstring(a)->plist, pb = xstring(b)->plist;
      if (nilp(pa) && nilp(pb)) return true;
      auto sub = [](Value x, Value y) {
        for (Value l = x; consp(l) && consp(XCDR(l)); l = XCDR(XCDR(l))) {
          Value m = y;
          while (consp(m) && consp(XCDR(m)) && !(XCAR(m) == XCAR(l))) m = XCDR(XCDR(m));
          if (!consp(m) || !consp(XCDR(m)) || !equal(XCAR(XCDR(m)), XCAR(XCDR(l)))) return false;
        }
        return true;
      };
      // Stretch by stretch, wherever the runs of each are cut (compare_string_intervals).
      const PropList ra = string_props(a), rb = string_props(b);
      size_t i = 0, j = 0;
      for (int64_t at = 0; at < xstring(a)->size;) {
        while (i < ra.runs.size() && ra.runs.peek(i).end <= at) ++i;
        while (j < rb.runs.size() && rb.runs.peek(j).end <= at) ++j;
        const bool ia = i < ra.runs.size(), ib = j < rb.runs.size();
        const Value x = ia ? ra.runs.peek(i).plist : Qnil, y = ib ? rb.runs.peek(j).plist : Qnil;
        if (!(x == y) && (!sub(x, y) || !sub(y, x))) return false;
        if (!ia && !ib) break;
        at = std::min(ia ? ra.runs.peek(i).end : INT64_MAX, ib ? rb.runs.peek(j).end : INT64_MAX);
      }
      return true;
    }
    return true;
  });
  DEFUN("featurep", (Sym f, Opt<Value> sub) -> bool {
    Value feats = find_symbol_value(Qfeatures);
    Value m = memq_value(f, feats);
    if (nilp(m)) return false;
    if (!sub) return true;
    Value subs = get(f, Q<"subfeatures">);
    for (Value l = subs; consp(l); l = XCDR(l)) if (equal(XCAR(l), *sub)) return true;
    return false;
  });
  DEFUN("provide", (Sym f, Opt<Value> subs) -> Value {
    Value feats = find_symbol_value(Qfeatures);
    extern Value Vautoload_queue;
    if (!nilp(Vautoload_queue)) Vautoload_queue = cons(cons(make_fixnum(0), feats), Vautoload_queue);
    if (nilp(memq_value(f, feats))) set_default(Qfeatures, cons(f, feats));
    if (subs) put(f, Q<"subfeatures">, *subs);
    Value cll = find_symbol_value(Qcurrent_load_list);
    if (!(cll == Qunbound)) set_internal(Qcurrent_load_list, cons(cons(Qprovide, f), cll));
    // fns.c Fprovide: run the feature's eval-after-load functions (file-name
    // regexps are run by do-after-load-evaluation at the end of `load').
    for (Value l = find_symbol_value(Q<"after-load-alist">); consp(l); l = XCDR(l))
      if (consp(XCAR(l)) && XCAR(XCAR(l)) == f.value()) {
        Value fns = XCDR(XCAR(l));
        GcRoot keep(fns);
        for (Value p = fns; consp(p); p = XCDR(p)) funcall_lisp(XCAR(p), {});
        break;
      }
    return f;
  });
  DEFUN("sxhash-eq", (Value x) -> int64_t { return int64_t(sxhash_eq(x) & uint64_t(MOST_POSITIVE_FIXNUM)); });
  DEFUN("sxhash-eql", (Value x) -> int64_t { return int64_t(sxhash_eql(x) & uint64_t(MOST_POSITIVE_FIXNUM)); });
  DEFUN("sxhash-equal", (Value x) -> int64_t { return int64_t(sxhash_equal(x) & uint64_t(MOST_POSITIVE_FIXNUM)); });
  DEFUN("sxhash-equal-including-properties", (Value x) -> int64_t {
    return int64_t(sxhash_equal(x) & uint64_t(MOST_POSITIVE_FIXNUM));
  });
  DEFUN("string-to-list", (Str s) -> Value { return seq_to_list(s); });
  DEFUN("string-to-vector", (Str s) -> Value {
    std::vector<int64_t> cs = string_to_chars(s);
    Value v = make_vector(int64_t(cs.size()), Qnil);
    for (size_t i = 0; i < cs.size(); ++i) xvector(v)->items()[i] = make_fixnum(cs[i]);
    return v;
  });
}

}  // namespace el
