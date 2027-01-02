// data.cpp — type predicates, conses, symbols, arrays, equality, hashing.
#include <cmath>
#include <unordered_map>
#include <vector>
#include "core/bignum.hpp"
#include "core/chars.hpp"
#include "compiler/compiler.hpp"
#include "compiler/nodes.hpp"
#include "editor/buffer.hpp"
#include "prims/strings.hpp"
#include "prims/chartab.hpp"
#include <tuple>
#include "prims/defun.hpp"
#include "prims/tail.hpp"
#include "libs/libobj.hpp"

namespace el {

bool markerp(Value v);
Value marker_position_value(Value v);
bool bufferp(Value v);
Value char_table_ref(Value ct, int64_t c);
Value char_table_set(Value ct, int64_t c, Value v);
bool char_table_p(Value v);
bool bool_vector_p(Value v);
int64_t bool_vector_size(Value v);
bool bool_vector_ref(Value v, int64_t i);
void bool_vector_set(Value v, int64_t i, bool b);
const uint8_t* bool_vector_bytes(Value v);

Value Fdefalias_value(Value sym, Value def, Value doc);

// ---------------------------------------------------------------- equality
bool eql(Value a, Value b) {
  if (a == b) return true;
  if (floatp(a) && floatp(b)) {
    double x = xfloat(a), y = xfloat(b);
    uint64_t bx, by;
    std::memcpy(&bx, &x, 8);
    std::memcpy(&by, &y, 8);
    return bx == by;
  }
  if (bignump(a) && bignump(b)) return mpz_cmp(xbignum(a)->z, xbignum(b)->z) == 0;
  // fns.c Feql falls back to EQ, which (lisp.h) equates a symbol with
  // position and its bare symbol under symbols-with-pos-enabled.
  extern bool symbols_with_pos_enabled_flag;
  if (symbols_with_pos_enabled_flag) [[unlikely]] {
    extern bool symbols_with_pos_eq(Value, Value);
    return symbols_with_pos_eq(a, b);
  }
  return false;
}

// A port of Emacs's internal_equal. Beyond depth 10 every (o1, o2) pair of
// conses/vectors is memoized; meeting a pair again means it is already being
// compared, so it is treated as equal (coinduction). That is what makes
// `equal' terminate on self-referential closures (letrec). Beyond depth 200
// it signals, as Emacs does.
using EqualMemo = std::unordered_map<uint64_t, std::vector<uint64_t>>;

static bool equal_rec(Value a, Value b, int depth, EqualMemo*& memo);

static bool equal_seen(Value a, Value b, int depth, EqualMemo*& memo) {
  if (depth <= 10) return false;
  if (depth > 200) error("Stack overflow in equal");
  if (!consp(a) && !veclikep(a)) return false;
  if (!memo) memo = new EqualMemo;
  auto& seen = (*memo)[a.bits];
  for (uint64_t o : seen) if (o == b.bits) return true;
  seen.push_back(b.bits);
  return false;
}

static bool equal_rec(Value a, Value b, int depth, EqualMemo*& memo) {
  for (;;) {
    if (a == b) return true;
    if ((a.bits & TAG_MASK) != (b.bits & TAG_MASK)) [[unlikely]] {
      // A symbol with position vs a bare symbol: equal only when enabled.
      extern bool symbols_with_pos_eq(Value a, Value b);
      return symbols_with_pos_eq(a, b);
    }
    if (equal_seen(a, b, depth, memo)) return true;
    switch (a.bits & TAG_MASK) {
      case T_CONS: {
        // FOR_EACH_TAIL: walk the spine, signalling on cdr-cycles.
        Value tortoise = a;
        int64_t steps = 0, power = 1;
        for (; consp(a); a = XCDR(a)) {
          if (!consp(b)) return false;
          if (!equal_rec(XCAR(a), XCAR(b), depth + 1, memo)) return false;
          b = XCDR(b);
          if (XCDR(a) == b) return true;
          if (++steps == power) { tortoise = XCDR(a); power <<= 1; steps = 0; }
          else if (XCDR(a) == tortoise) xsignal1(Qcircular_list, tortoise);
        }
        ++depth;
        continue;   // compare the non-list tails
      }
      case T_STRING: {
        String *x = xstring(a), *y = xstring(b);
        if (x->size != y->size) return false;
        if (x->nbytes() == y->nbytes() && std::memcmp(x->data, y->data, size_t(x->nbytes())) == 0) return true;
        if (x->multibyte() == y->multibyte()) return false;
        // fns.c compares SBYTES and the bytes: a unibyte byte >= 0x80 is a
        // raw byte, which is a different character from U+0080..U+00FF.
        {
          String* u = x->multibyte() ? y : x;
          for (int64_t i = 0; i < u->size; ++i)
            if (uint8_t(u->data[i]) >= 0x80) return false;
        }
        return string_to_chars(a) == string_to_chars(b);
      }
      case T_FLOAT: return eql(a, b);
      case T_VEC: {
        VecLike *x = xvec(a), *y = xvec(b);
        if (x->type != y->type) return false;
        switch (x->type) {
          case PVec::Bignum: return eql(a, b);
          case PVec::Normal: case PVec::Record: case PVec::SubCharTable: {
            if (x->size != y->size) return false;
            Value *p = static_cast<Vector*>(x)->items(), *q = static_cast<Vector*>(y)->items();
            for (uint64_t i = 0; i < x->size; ++i)
              if (!equal_rec(p[i], q[i], depth + 1, memo)) return false;
            return true;
          }
          case PVec::Closure: {
            if (x->size != y->size) return false;
            for (uint64_t i = 0; i < x->size; ++i) {
              Value u = i == 2 ? (closurep(a) ? closure_env(a) : Qnil) : static_cast<Closure*>(x)->slots()[i];
              Value w = i == 2 ? (closurep(b) ? closure_env(b) : Qnil) : static_cast<Closure*>(y)->slots()[i];
              if (!equal_rec(u, w, depth + 1, memo)) return false;
            }
            return true;
          }
          case PVec::BoolVector: {
            int64_t n = bool_vector_size(a);
            if (n != bool_vector_size(b)) return false;
            const uint8_t *p = bool_vector_bytes(a), *q = bool_vector_bytes(b);
            int64_t full = n / 8;
            if (std::memcmp(p, q, size_t(full)) != 0) return false;
            if (n % 8) {
              uint8_t mask = uint8_t((1u << (n % 8)) - 1);
              if ((p[full] & mask) != (q[full] & mask)) return false;
            }
            return true;
          }
          case PVec::Marker: {
            MarkerObj* x = native_of<MarkerObj>(a);
            MarkerObj* y = native_of<MarkerObj>(b);
            return x->buf == y->buf && (!x->buf || x->pos() == y->pos());
          }
          case PVec::Overlay: {
            OverlayObj* x = native_of<OverlayObj>(a);
            OverlayObj* y = native_of<OverlayObj>(b);
            if (x->buf != y->buf) return false;
            if (x->buf && (x->start != y->start || x->end != y->end)) return false;
            return equal_rec(x->plist, y->plist, depth + 1, memo);
          }
          case PVec::Lib: {
            // fns.c internal_equal: symbols with position compare their
            // symbol and position (or just the symbol when enabled).
            extern bool symbol_with_pos_p(Value);
            extern Value symbol_with_pos_sym(Value), symbol_with_pos_pos(Value);
            extern bool symbols_with_pos_eq(Value a, Value b);
            if (symbol_with_pos_p(a) && symbol_with_pos_p(b)) {
              if (symbols_with_pos_eq(a, b)) return true;
              return symbol_with_pos_sym(a) == symbol_with_pos_sym(b) &&
                     equal_rec(symbol_with_pos_pos(a), symbol_with_pos_pos(b), depth + 1, memo);
            }
            // PVEC_FONT is >= PVEC_CLOSURE: compared elementwise.
            extern const Value* font_equal_slots(Value, size_t*);
            size_t na, nb;
            const Value* pa = font_equal_slots(a, &na);
            const Value* pb = font_equal_slots(b, &nb);
            if (pa && pb) {
              if (na != nb) return false;
              for (size_t i = 0; i < na; ++i)
                if (!equal_rec(pa[i], pb[i], depth + 1, memo)) return false;
              return true;
            }
            return false;
          }
          case PVec::CharTable: {
            // fns.c compares char-tables element-wise.
            CharTableObj* x = native_of<CharTableObj>(a);
            CharTableObj* y = native_of<CharTableObj>(b);
            if (!equal_rec(x->purpose, y->purpose, depth + 1, memo) ||
                !equal_rec(x->dflt, y->dflt, depth + 1, memo) ||
                !equal_rec(x->parent, y->parent, depth + 1, memo) || x->extras.size() != y->extras.size())
              return false;
            for (size_t i = 0; i < x->extras.size(); ++i)
              if (!equal_rec(x->extras[i], y->extras[i], depth + 1, memo)) return false;
            std::vector<std::tuple<int64_t, int64_t, Value>> rx, ry;
            x->for_each_run([&](int64_t f, int64_t t, Value v) { rx.emplace_back(f, t, v); });
            y->for_each_run([&](int64_t f, int64_t t, Value v) { ry.emplace_back(f, t, v); });
            size_t i = 0, j = 0;
            int64_t c = 0;
            while (i < rx.size() && j < ry.size()) {
              if (!equal_rec(std::get<2>(rx[i]), std::get<2>(ry[j]), depth + 1, memo)) return false;
              int64_t ex = std::get<1>(rx[i]), ey = std::get<1>(ry[j]);
              c = std::min(ex, ey) + 1;
              if (ex < c) ++i;
              if (ey < c) ++j;
            }
            return i == rx.size() && j == ry.size();
          }
          default: return false;
        }
      }
      default: return false;
    }
  }
}
bool equal(Value a, Value b) {
  EqualMemo* memo = nullptr;
  struct Free { EqualMemo*& m; ~Free() { delete m; } } f{memo};
  return equal_rec(a, b, 0, memo);
}

uint64_t sxhash_eq(Value v) {
  uint64_t x = v.bits;
  x ^= x >> 33; x *= 0xff51afd7ed558ccdull; x ^= x >> 33;
  return x;
}
uint64_t sxhash_eql(Value v) {
  if (floatp(v)) {
    double d = xfloat(v);
    uint64_t b;
    std::memcpy(&b, &d, 8);
    return sxhash_eq(Value{b});
  }
  if (bignump(v)) {
    uint64_t h = 0;
    mpz_srcptr z = xbignum(v)->z;
    for (size_t i = 0; i < mpz_size(z); ++i) h = h * 31 + mpz_getlimbn(z, i);
    return sxhash_eq(Value{h ^ uint64_t(mpz_sgn(z))});
  }
  return sxhash_eq(v);
}
uint64_t sxhash_equal(Value v, int depth) {
  if (depth > 3) return 0;
  switch (v.bits & TAG_MASK) {
    case T_STRING: {
      String* s = xstring(v);
      uint64_t h = 1469598103934665603ull;
      // Hash by chars so unibyte/multibyte `equal` strings collide.
      if (s->multibyte()) {
        const uint8_t* p = s->data;
        for (int64_t i = 0, b = 0; i < s->size; ++i) {
          int len;
          int64_t c = string_char(p + b, &len);
          b += len;
          h = (h ^ uint64_t(c)) * 1099511628211ull;
        }
      } else {
        for (int64_t i = 0; i < s->size; ++i) h = (h ^ s->data[i]) * 1099511628211ull;
      }
      return h;
    }
    case T_CONS: {
      uint64_t h = 7;
      int n = 0;
      for (Value l = v; n < 7; ++n) {
        if (!consp(l)) { h = h * 31 + sxhash_equal(l, depth + 1); break; }
        h = h * 31 + sxhash_equal(XCAR(l), depth + 1);
        l = XCDR(l);
      }
      return h;
    }
    case T_FLOAT: return sxhash_eql(v);
    case T_VEC: {
      VecLike* x = xvec(v);
      if (x->type == PVec::Bignum) return sxhash_eql(v);
      if (x->type == PVec::Normal || x->type == PVec::Record) {
        uint64_t h = x->size;
        for (uint64_t i = 0; i < x->size && i < 7; ++i)
          h = h * 31 + sxhash_equal(static_cast<Vector*>(x)->items()[i], depth + 1);
        return h;
      }
      if (x->type == PVec::BoolVector) {
        // fns.c sxhash_bool_vector: the size and the first words of bits.
        int64_t n = bool_vector_size(v);
        uint64_t h = uint64_t(n);
        const uint8_t* p = bool_vector_bytes(v);
        int64_t nbytes = std::min<int64_t>((n + 7) / 8, 7 * 8);
        for (int64_t i = 0; i < nbytes; ++i) {
          uint8_t byte = p[i];
          if (i == (n - 1) / 8 && n % 8) byte &= uint8_t((1u << (n % 8)) - 1);
          h = (h << 4) + (h >> 60) + byte;
        }
        return h;
      }
      if (x->type == PVec::Marker) return 77;
      if (x->type == PVec::Lib) {
        // fns.c sxhash_obj: with symbols-with-pos-enabled a symbol with
        // position hashes as its bare symbol (so it can match `equal').
        extern bool symbols_with_pos_enabled_flag;
        extern bool symbol_with_pos_p(Value);
        extern Value symbol_with_pos_sym(Value);
        if (symbols_with_pos_enabled_flag && symbol_with_pos_p(v)) return sxhash_eq(symbol_with_pos_sym(v));
      }
      if (x->type == PVec::CharTable || x->type == PVec::SubCharTable) {
        // fns.c sxhash_obj: char-tables hash like vectors (first slots).
        extern Value char_table_print_vector(Value ct);
        Value cv = char_table_print_vector(v);
        uint64_t h = 0x63;
        for (uint64_t i = 0; i < xvector(cv)->size && i < 7; ++i)
          h = h * 31 + sxhash_equal(xvector(cv)->items()[i], depth + 1);
        return h;
      }
      return sxhash_eq(v);
    }
    default: return sxhash_eq(v);
  }
}

// ---------------------------------------------------------------- list helpers
Value nthcdr_value(Value n, Value list) {
  bool big = false;
  if (!fixnump(n)) {
    if (!bignump(n)) wrong_type(Qintegerp, n);
    if (mpz_sgn(xbignum(n)->z) < 0) return list;
    big = true;
  }
  int64_t k = big ? INT64_MAX : xfixnum(n);
  if (k <= 1000) [[likely]] {
    Value l = list;
    for (; k > 0 && consp(l); --k) l = XCDR(l);
    if (k > 0 && !nilp(l)) wrong_type(Qlistp, list);
    return k > 0 ? Qnil : l;
  }
  // Long walks: Brent cycle detection; once in a cycle, reduce the
  // remaining count modulo the cycle length (fns.c Fnthcdr).
  Value tail = list, tortoise = list;
  uint64_t power = 1, lam = 0;
  int64_t steps = 0;
  while (consp(tail)) {
    tail = XCDR(tail);
    ++steps;
    if (!big && steps == k) return tail;
    ++lam;
    if (tail == tortoise) {
      // Cycle of length LAM; TAIL is in it, STEPS cdrs from LIST.
      if (big) {
        // remaining = N - steps (mod lam)
        uint64_t r = mpz_fdiv_ui(xbignum(n)->z, lam);
        uint64_t s = uint64_t(steps) % lam;
        uint64_t rem = (r + lam - s) % lam;
        for (; rem > 0; --rem) tail = XCDR(tail);
        return tail;
      }
      for (int64_t rem = (k - steps) % int64_t(lam); rem > 0; --rem) tail = XCDR(tail);
      return tail;
    }
    if (lam == power) { tortoise = tail; power <<= 1; lam = 0; }
  }
  if (!nilp(tail)) wrong_type(Qlistp, list);
  return Qnil;
}
Value nth_value(Value n, Value list) { return car(nthcdr_value(n, list)); }

extern bool symbols_with_pos_enabled_flag;
bool symbols_with_pos_eq(Value a, Value b);
// lisp.h EQ for list searches: plain identity unless symbols-with-pos-enabled.
[[gnu::always_inline]] static inline bool lisp_eq(Value a, Value b) {
  if (a == b) return true;
  return symbols_with_pos_enabled_flag && symbols_with_pos_eq(a, b);
}

Value memq_value(Value x, Value l) {
  TailCheck tc(l);
  Value t = l;
  if (symbols_with_pos_enabled_flag) [[unlikely]] {
    for (; consp(t); t = XCDR(t)) {
      if (lisp_eq(XCAR(t), x)) return t;
      tc.step(XCDR(t));
    }
    tc.end(t);
    return Qnil;
  }
  for (; consp(t); t = XCDR(t)) {
    if (XCAR(t) == x) return t;
    tc.step(XCDR(t));
  }
  tc.end(t);
  return Qnil;
}
Value assq_value(Value x, Value l) {
  TailCheck tc(l);
  Value t = l;
  if (symbols_with_pos_enabled_flag) [[unlikely]] {
    for (; consp(t); t = XCDR(t)) {
      Value e = XCAR(t);
      if (consp(e) && lisp_eq(XCAR(e), x)) return e;
      tc.step(XCDR(t));
    }
    tc.end(t);
    return Qnil;
  }
  for (; consp(t); t = XCDR(t)) {
    Value e = XCAR(t);
    if (consp(e) && XCAR(e) == x) return e;
    tc.step(XCDR(t));
  }
  tc.end(t);
  return Qnil;
}

// ---------------------------------------------------------------- arrays
int64_t string_char_at(Value s, int64_t idx);     // strings.cpp
void string_set_char(Value s, int64_t idx, int64_t c);

Value aref_value(Value a, Value i) {
  if (!fixnump(i)) wrong_type(Qfixnump, i);
  int64_t k = xfixnum(i);
  if (stringp(a)) {
    if (k < 0 || k >= xstring(a)->size) args_out_of_range(a, i);
    return make_fixnum(string_char_at(a, k));
  }
  if (veclikep(a)) {
    VecLike* v = xvec(a);
    switch (v->type) {
      case PVec::Normal:
      case PVec::Record:
        if (k < 0 || uint64_t(k) >= v->size) args_out_of_range(a, i);
        return static_cast<Vector*>(v)->items()[k];
      case PVec::Closure: {
        if (k < 0 || uint64_t(k) >= v->size) args_out_of_range(a, i);
        if (k == CLOSURE_CONSTANTS) return closure_env(a);
        return static_cast<Closure*>(v)->slots()[k];
      }
      case PVec::BoolVector:
        if (k < 0 || k >= bool_vector_size(a)) args_out_of_range(a, i);
        return boolv(bool_vector_ref(a, k));
      case PVec::CharTable:
        if (k < 0 || k > MAX_CHAR) args_out_of_range(a, i);
        return char_table_ref(a, k);
      default: break;
    }
  }
  wrong_type(Qarrayp, a);
}

Value aset_value(Value a, Value i, Value x) {
  if (!fixnump(i)) wrong_type(Qfixnump, i);
  int64_t k = xfixnum(i);
  if (stringp(a)) {
    if (k < 0 || k >= xstring(a)->size) args_out_of_range(a, i);
    if (!fixnump(x) || xfixnum(x) < 0 || xfixnum(x) > MAX_CHAR) wrong_type(Qcharacterp, x);
    int64_t c = xfixnum(x);
    String* s = xstring(a);
    ++string_mutations;
    // Emacs 31 data.c Faset: strings are not resized in place any more.
    if (s->multibyte()) {
      if (c > 0x7f) error("Attempt to store non-ASCII char into multibyte string");
      int64_t b = 0;
      for (int64_t ci = 0; ci < k; ++ci) { int len; string_char(s->data + b, &len); b += len; }
      if (s->data[b] > 0x7f) error("Attempt to replace non-ASCII char in multibyte string");
      s->data[b] = uint8_t(c);
    } else {
      if (c > 0xff) error("Attempt to store non-byte value into unibyte string");
      s->data[k] = uint8_t(c);
    }
    return x;
  }
  if (veclikep(a)) {
    VecLike* v = xvec(a);
    switch (v->type) {
      case PVec::Normal:
      case PVec::Record:
        if (k < 0 || uint64_t(k) >= v->size) args_out_of_range(a, i);
        return static_cast<Vector*>(v)->items()[k] = x;
      case PVec::Closure:
        if (k < 0 || uint64_t(k) >= v->size) args_out_of_range(a, i);
        if (k == CLOSURE_CONSTANTS) closure_env(a);
        static_cast<Closure*>(v)->slots()[k] = x;
        static_cast<Closure*>(v)->code = Qnil;   // force recompilation
        return x;
      case PVec::BoolVector:
        if (k < 0 || k >= bool_vector_size(a)) args_out_of_range(a, i);
        bool_vector_set(a, k, !nilp(x));
        return x;
      case PVec::CharTable:
        if (k < 0 || k > MAX_CHAR) args_out_of_range(a, i);
        char_table_set(a, k, x);
        return x;
      default: break;
    }
  }
  wrong_type(Qarrayp, a);
}

Value type_of(Value v) {
  switch (v.bits & TAG_MASK) {
    case T_SYMBOL: return Qsymbol;
    case T_CONS: return Qcons;
    case T_STRING: return Qstring;
    case T_FLOAT: return Qfloat;
    case T_VEC: {
      VecLike* x = xvec(v);
      switch (x->type) {
        case PVec::Normal: return Qvector;
        case PVec::Record: {
          Value t = static_cast<Vector*>(x)->items()[0];
          if (recordp(t) && xvec(t)->size > 1) return static_cast<Vector*>(xvec(t))->items()[1];
          return t;
        }
        case PVec::Closure:
          return stringp(static_cast<Closure*>(x)->slots()[1]) ? Qbyte_code_function : Qinterpreted_function;
        case PVec::Subr:
          return Qsubr;
        case PVec::HashTable: return Qhash_table;
        case PVec::Bignum: return Qinteger;
        case PVec::BoolVector: return Qbool_vector;
        case PVec::CharTable: return Qchar_table;
        case PVec::SubCharTable: return intern("sub-char-table");
        case PVec::Marker: return Qmarker;
        case PVec::Buffer: return Qbuffer;
        case PVec::Obarray: return intern("obarray");
        case PVec::Overlay: return intern("overlay");
        case PVec::Finalizer: return intern("finalizer");
        case PVec::Process: return intern("process");
        case PVec::Frame: return intern("frame");
        case PVec::Window: return intern("window");
        case PVec::Lib: return native_of<LibObj>(v)->type_symbol();
        default: return intern("compiled-code");
      }
    }
    default: return Qinteger;
  }
}

static bool sequencep(Value v) {
  return listp(v) || stringp(v) || vectorp(v) || bool_vector_p(v) || char_table_p(v);
}



EL_INIT(init_data) {
  DEFUN("eq", (Value a, Value b) -> bool {
    if (a == b) return true;
    extern bool symbols_with_pos_eq(Value a, Value b);
    return symbols_with_pos_eq(a, b);
  });
  DEFUN("eql", (Value a, Value b) -> bool { return eql(a, b); });
  DEFUN("equal", (Value a, Value b) -> bool { return equal(a, b); });
  DEFUN("null", (Value a) -> bool { return nilp(a); });
  DEFUN("not", (Value a) -> bool { return nilp(a); });
  DEFUN("identity", (Value a) -> Value { return a; });
  DEFUN("type-of", (Value a) -> Value { return lisp_symbolp(a) ? Qsymbol : type_of(a); });
  DEFUN("cl-type-of", (Value a) -> Value {
    if (nilp(a)) return intern("null");
    if (a == Qt) return intern("boolean");
    if (symbolp(a)) return xsymbol(a)->interned == 1 && symbol_name(a).starts_with(':') ? intern("keyword") : Qsymbol;
    if (fixnump(a)) return Qfixnum;
    if (bignump(a)) return Qbignum;
    if (subrp(a)) return xsubr(a)->max_args == UNEVALLED ? Qspecial_form : Qprimitive_function;
    return type_of(a);
  });
  DEFUN("consp", (Value a) -> bool { return consp(a); });
  DEFUN("atom", (Value a) -> bool { return !consp(a); });
  DEFUN("listp", (Value a) -> bool { return listp(a); });
  DEFUN("nlistp", (Value a) -> bool { return !listp(a); });
  DEFUN("symbolp", (Value a) -> bool { return lisp_symbolp(a); });
  DEFUN("bare-symbol-p", (Value a) -> bool { return symbolp(a); });

  DEFUN("keywordp", (Value a) -> bool {
    if (!symbolp(a)) {
      extern bool symbol_with_pos_p(Value);
      if (!(symbols_with_pos_enabled_flag && symbol_with_pos_p(a))) return false;
      a = bare_symbol_or_signal(a);
    }
    return xsymbol(a)->interned == 1 && symbol_name(a).starts_with(':');
  });
  DEFUN("stringp", (Value a) -> bool { return stringp(a); });
  DEFUN("vectorp", (Value a) -> bool { return vectorp(a); });
  DEFUN("recordp", (Value a) -> bool { return recordp(a); });
  DEFUN("arrayp", (Value a) -> bool { return stringp(a) || vectorp(a) || bool_vector_p(a) || char_table_p(a); });
  DEFUN("sequencep", (Value a) -> bool { return sequencep(a); });
  DEFUN("integerp", (Value a) -> bool { return integerp(a); });
  DEFUN("fixnump", (Value a) -> bool { return fixnump(a); });
  DEFUN("bignump", (Value a) -> bool { return bignump(a); });
  DEFUN("natnump", (Value a) -> bool {
    return (fixnump(a) && xfixnum(a) >= 0) || (bignump(a) && mpz_sgn(xbignum(a)->z) > 0);
  });
  DEFUN("wholenump", (Value a) -> bool {
    return (fixnump(a) && xfixnum(a) >= 0) || (bignump(a) && mpz_sgn(xbignum(a)->z) > 0);
  });
  DEFUN("floatp", (Value a) -> bool { return floatp(a); });
  DEFUN("numberp", (Value a) -> bool { return numberp(a); });
  DEFUN("number-or-marker-p", (Value a) -> bool { return numberp(a) || markerp(a); });
  DEFUN("integer-or-marker-p", (Value a) -> bool { return integerp(a) || markerp(a); });
  DEFUN("characterp", (Value a, Opt<Value> ignore) -> bool {
    return fixnump(a) && xfixnum(a) >= 0 && xfixnum(a) <= MAX_CHAR;
  });
  DEFUN("char-or-string-p", (Value a) -> bool {
    return stringp(a) || (fixnump(a) && xfixnum(a) >= 0 && xfixnum(a) <= MAX_CHAR);
  });
  DEFUN("subrp", (Value a) -> bool { return subrp(a); });
  DEFUN("primitive-function-p", (Value a) -> bool { return subrp(a) && xsubr(a)->max_args != UNEVALLED; });
  DEFUN("special-form-p", (Value a) -> bool {
    if (symbolp(a)) a = indirect_function(a);
    return subrp(a) && xsubr(a)->max_args == UNEVALLED;
  });
  DEFUN("subr-primitive-p", (Value a) -> bool { return subrp(a); });
  DEFUN("subr-native-elisp-p", (Value a) -> bool { return false; });
  // No dynamic modules or user pointers are ever created by this engine,
  // so these type predicates are false for every object.
  DEFUN("module-function-p", (Value a) -> bool { return false; });
  DEFUN("user-ptrp", (Value a) -> bool { return false; });
  DEFUN("native-comp-function-p", (Value a) -> bool { return false; });
  DEFUN("native-comp-available-p", () -> bool { return false; });
  DEFUN("byte-code-function-p", (Value a) -> bool { return closurep(a) && stringp(xclosure(a)->slots()[1]); });
  DEFUN("compiled-function-p", (Value a) -> bool {
    return subrp(a) || (closurep(a) && stringp(xclosure(a)->slots()[1]));
  });
  DEFUN("interpreted-function-p", (Value a) -> bool { return closurep(a) && !stringp(xclosure(a)->slots()[1]); });
  DEFUN("closurep", (Value a) -> bool { return closurep(a); });
  DEFUN("subr-name", (Value a) -> Value {
    if (!subrp(a)) wrong_type(Qsubrp, a);
    return make_unibyte_string(xsubr(a)->name);
  });
  DEFUN("subr-arity", (Value a) -> Value {
    if (!subrp(a)) wrong_type(Qsubrp, a);
    Subr* s = xsubr(a);
    Value mx = s->max_args == MANY ? Q<"many"> : s->max_args == UNEVALLED ? intern("unevalled") : make_fixnum(s->max_args);
    return cons(make_fixnum(s->min_args), mx);
  });

  // conses
  DEFUN("car", (Value a) -> Value { return car(a); });
  DEFUN("cdr", (Value a) -> Value { return cdr(a); });
  DEFUN("car-safe", (Value a) -> Value { return consp(a) ? XCAR(a) : Qnil; });
  DEFUN("cdr-safe", (Value a) -> Value { return consp(a) ? XCDR(a) : Qnil; });
  DEFUN("setcar", (ConsP c, Value v) -> Value { return c->car = v; });
  DEFUN("setcdr", (ConsP c, Value v) -> Value { return c->cdr = v; });
  DEFUN("cons", (Value a, Value b) -> Value { return cons(a, b); });
  DEFUN("nthcdr", (Value n, Value l) -> Value { return nthcdr_value(n, l); });
  DEFUN("nth", (Value n, Value l) -> Value { return nth_value(n, l); });
  // (nothing in their frames: a type error caught by condition-case may jump; runtime.hpp)
  for (const char* plain : {"car", "cdr", "car-safe", "cdr-safe", "nth", "nthcdr"}) xsubr(xsymbol(intern(plain))->function)->barrier = 0;
  DEFUN("memq", (Value x, Value l) -> Value { return memq_value(x, l); });
  DEFUN("assq", (Value x, Value l) -> Value { return assq_value(x, l); });

  // symbols
  DEFUN("symbol-value", (Sym s) -> Value { return symbol_value(s.value()); });
  DEFUN("symbol-function", (Sym s) -> Value { return s->function; });
  DEFUN("symbol-plist", (Sym s) -> Value { return s->plist; });
  DEFUN("setplist", (Sym s, Value p) -> Value { return s->plist = p; });
  DEFUN("get", (Value s, Value p) -> Value { return get(s, p); });
  DEFUN("put", (Value s, Value p, Value v) -> Value { put(s, p, v); return v; });
  DEFUN("boundp", (Sym s) -> bool { return !(find_symbol_value(s.value()) == Qunbound); });
  DEFUN("fboundp", (Sym s) -> bool { return !nilp(s->function); });
  DEFUN("makunbound", (Sym s) -> Value {
    if (s->trap == Trap::NoWrite) xsignal1(Qsetting_constant, s.value());
    if (s->builtin >= 1 && s->redirect != Redirect::Varalias)
      error("Built-in variable may not be unbound : %s", std::string(symbol_name(s.value())).c_str());
    // data.c: makunbound on an alias undoes the defvaralias.
    if (s->redirect == Redirect::Varalias) {
      s->redirect = Redirect::Plain;
      s->val = Qunbound;
    } else {
      set_internal(s.value(), Qunbound);
    }
    return s.value();
  });
  DEFUN("fmakunbound", (Sym s) -> Value {
    if (nilp(s.value()) || s.value() == Qt) xsignal1(Qsetting_constant, s.value());
    s->function = Qnil;
    extern void function_cell_set(Value);   // runtime/obarray.cpp
    function_cell_set(s.value());
    return s.value();
  });
  DEFUN("fset", (Sym s, Value def) -> Value {
    if (nilp(s.value()) && !nilp(def)) xsignal1(Qsetting_constant, s.value());
    // Detect alias cycles.
    for (Value f = def; symbolp(f) && !nilp(f); f = xsymbol(f)->function)
      if (f == s.value()) xsignal1(Qcyclic_function_indirection, s.value());
    s->function = def;
    extern void function_cell_set(Value);   // runtime/obarray.cpp
    function_cell_set(s.value());
    return def;
  });
  DEFUN("defalias", (Sym s, Value def, Opt<Value> doc) -> Value {
    return Fdefalias_value(s.value(), def, doc.value_or(Qnil));
  });
  DEFUN("set", (Sym s, Value v) -> Value { set_internal(s.value(), v); return v; });
  DEFUN("default-value", (Sym s) -> Value {
    Value v = default_value(s.value());
    if (v == Qunbound) xsignal1(Qvoid_variable, s.value());
    return v;
  });
  DEFUN("default-boundp", (Sym s) -> bool { return !(default_value(s.value()) == Qunbound); });
  DEFUN("set-default", (Sym s, Value v) -> Value { set_default(s.value(), v); return v; });
  DEFUN("default-toplevel-value", (Sym s) -> Value {
    Value v = default_toplevel_value(s);
    if (v == Qunbound) xsignal1(Qvoid_variable, s);
    return v;
  });
  DEFUN("set-default-toplevel-value", (Sym s, Value v) -> Value {
    set_default_toplevel_value(s, v);
    return Qnil;
  });
  DEFUN("special-variable-p", (Sym s) -> bool { return s->special; });
  DEFUN("internal-make-var-non-special", (Sym s) -> Value { s->special = false; return Qnil; });
  DEFUN("internal--define-uninitialized-variable", (Sym s, Opt<Value> doc) -> Value {
    s->special = true;
    if (doc && !nilp(*doc)) put(s.value(), Qvariable_documentation, *doc);
    loadhist_attach(s.value());
    return Qnil;
  });
  DEFUN("defvar-1", (Sym s, Value init, Opt<Value> doc) -> Value {
    loadhist_attach(s.value());
    defvar_runtime(s, init, false);
    if (doc) put(s.value(), Qvariable_documentation, *doc);
    return s.value();
  });
  DEFUN("defconst-1", (Sym s, Value init, Opt<Value> doc) -> Value {
    loadhist_attach(s.value());
    defvar_runtime(s, init, true);
    put(s.value(), Qrisky_local_variable, Qt);
    if (doc) put(s.value(), Qvariable_documentation, *doc);
    return s.value();
  });
  DEFUN("defvaralias", (Sym n, Sym base, Opt<Value> doc) -> Value {
    if (n->trap == Trap::NoWrite) error("Cannot make a constant an alias: %s", std::string(symbol_name(n.value())).c_str());
    for (Value b = base.value();; b = xsymbol(b)->val) {
      if (b == n.value()) xsignal1(Qcyclic_variable_indirection, base.value());
      if (xsymbol(b)->redirect != Redirect::Varalias) break;
    }
    if (n->redirect == Redirect::Forwarded)
      error("Cannot make a built-in variable an alias: %s", std::string(symbol_name(n.value())).c_str());
    if (n->redirect == Redirect::Localized)
      error("Don't know how to make a buffer-local variable an alias: %s", std::string(symbol_name(n.value())).c_str());
    // If NEW is bound but BASE is not, BASE takes NEW's value.
    if (find_symbol_value(base.value()) == Qunbound) {
      set_internal(base.value(), find_symbol_value(n.value()), true);
    } else if (!(find_symbol_value(n.value()) == Qunbound) &&
               !(find_symbol_value(n.value()) == find_symbol_value(base.value()))) {
      funcall_lisp(Q<"display-warning">,
                   {list3(Q<"defvaralias">, Q<"losing-value">, n.value()),
                    funcall_lisp(Q<"format-message">, {make_string_auto("Overwriting value of `%s' by aliasing to `%s'"),
                                                       n.value(), base.value()})});
    }
    for (auto& b : specpdl)
      if ((b.kind == SpecBinding::Let || b.kind == SpecBinding::LetDefault || b.kind == SpecBinding::LetLocal) &&
          b.sym == xsymbol(n.value()))
        error("Don't know how to make a let-bound variable an alias: %s", std::string(symbol_name(n.value())).c_str());
    if (n->trap == Trap::Notify) {
      Value w = get(n.value(), intern("watchers"));
      for (Value l = w; consp(l); l = XCDR(l)) funcall_lisp(XCAR(l), {n.value(), base.value(), Q<"defvaralias">, Qnil});
      // The alias loses its own watchers (eval.c: the trapped flag is the base's).
      put(n.value(), intern("watchers"), Qnil);
    }
    n->special = true;
    base->special = true;
    n->redirect = Redirect::Varalias;
    n->val = base.value();
    n->trap = base->trap;
    // Even if docstring is nil: remove the old docstring.
    loadhist_attach(n.value());
    put(n.value(), Qvariable_documentation, doc.value_or(Qnil));
    return base.value();
  });
  DEFUN("internal-delete-indirect-variable", (Sym n) -> Value {
    if (n->redirect != Redirect::Varalias) wrong_type(Q<"special-variable-p">, n.value());
    n->redirect = Redirect::Plain;
    n->val = Qunbound;
    put(n.value(), Qvariable_documentation, Qnil);
    return Qnil;
  });
  DEFUN("indirect-variable", (Value s) -> Value { return symbolp(s) ? indirect_variable(s) : s; });
  DEFUN("indirect-function", (Value f, Opt<Value> noerr) -> Value { return indirect_function(f); });
  DEFUN("add-variable-watcher", (Sym s, Value fn) -> Value {
    Value sym = indirect_variable(s.value());
    Value w = get(sym, intern("watchers"));
    bool found = false;
    for (Value l = w; consp(l); l = XCDR(l)) if (equal(XCAR(l), fn)) found = true;
    if (!found) put(sym, intern("watchers"), cons(fn, w));
    if (xsymbol(sym)->trap == Trap::None || xsymbol(sym)->trap == Trap::Typed) xsymbol(sym)->trap = Trap::Notify;
    return Qnil;
  });
  DEFUN("remove-variable-watcher", (Sym s, Value fn) -> Value {
    Value sym = indirect_variable(s.value());
    Value w = get(sym, intern("watchers")), out = Qnil;
    for (Value l = w; consp(l); l = XCDR(l)) if (!equal(XCAR(l), fn)) out = cons(XCAR(l), out);
    out = nreverse_list(out);
    put(sym, intern("watchers"), out);
    if (nilp(out) && xsymbol(sym)->trap == Trap::Notify)
      xsymbol(sym)->trap = xsymbol(sym)->builtin >= 2 ? Trap::Typed : Trap::None;
    return Qnil;
  });
  DEFUN("get-variable-watchers", (Sym s) -> Value { return get(indirect_variable(s.value()), intern("watchers")); });

  // arrays
  DEFUN("aref", (Value a, Value i) -> Value { return aref_value(a, i); });
  DEFUN("aset", (Value a, Value i, Value v) -> Value { return aset_value(a, i, v); });

}


}  // namespace el
