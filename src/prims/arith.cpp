// arith.cpp — numeric tower: fixnum → bignum (GMP) → float contagion.
#include <cfloat>
#include <climits>
#include <cmath>
#include <ctime>
#include <limits>
#include <cstdio>
#include <unistd.h>
#include "prims/arith.hpp"
#include "core/bignum.hpp"
#include "prims/defun.hpp"

namespace el {

Value check_number(Value a) {
  if (!numberp(a)) {
    extern bool markerp(Value);
    extern Value marker_position_value(Value);
    if (markerp(a)) return marker_position_value(a);
    wrong_type(Qnumber_or_marker_p, a);
  }
  return a;
}
static Value check_integer(Value a) {
  if (!integerp(a)) {
    extern bool markerp(Value);
    extern Value marker_position_value(Value);
    if (markerp(a)) return marker_position_value(a);
    wrong_type(Qinteger_or_marker_p, a);
  }
  return a;
}

static double to_double(Value a) {
  if (fixnump(a)) return double(xfixnum(a));
  if (floatp(a)) return xfloat(a);
  return mpz_get_d_rounded(xbignum(a)->z);
}

struct Mpz {
  mpz_t z;
  Mpz() { mpz_init(z); }
  explicit Mpz(Value v) { mpz_init(z); integer_to_mpz(v, z); }
  ~Mpz() { mpz_clear(z); }
  Value value() const { return make_bignum_from_mpz(z); }
};

enum Op { ADD, SUB, MUL, DIV, LOGAND, LOGIOR, LOGXOR, MAX, MIN };

static Value arith2(Op op, Value a, Value b) {
  a = check_number(a);
  b = check_number(b);
  if (floatp(a) || floatp(b)) {
    double x = to_double(a), y = to_double(b);
    switch (op) {
      case ADD: return make_float(x + y);
      case SUB: return make_float(x - y);
      case MUL: return make_float(x * y);
      case DIV: return make_float(x / y);
      default: break;
    }
  }
  if (fixnump(a) && fixnump(b)) {
    int64_t x = xfixnum(a), y = xfixnum(b), r;
    switch (op) {
      case ADD: return make_integer(x + y);
      case SUB: return make_integer(x - y);
      case MUL:
        if (!__builtin_mul_overflow(x, y, &r)) return make_integer(r);
        break;
      case DIV:
        if (y == 0) xsignal0(Qarith_error);
        if (!(x == MOST_NEGATIVE_FIXNUM && y == -1)) return make_fixnum(x / y);
        break;
      default: break;
    }
  }
  Mpz x(a), y(b), r;
  switch (op) {
    case ADD: mpz_add(r.z, x.z, y.z); break;
    case SUB: mpz_sub(r.z, x.z, y.z); break;
    case MUL: mpz_mul(r.z, x.z, y.z); break;
    case DIV:
      if (mpz_sgn(y.z) == 0) xsignal0(Qarith_error);
      mpz_tdiv_q(r.z, x.z, y.z);
      break;
    default: break;
  }
  return r.value();
}

Value arith_add2(Value a, Value b) { return arith2(ADD, a, b); }
Value arith_sub2(Value a, Value b) { return arith2(SUB, a, b); }
Value arith_mul2(Value a, Value b) {
  if (fixnump(a) && fixnump(b)) {
    int64_t r;
    if (!__builtin_mul_overflow(xfixnum(a), xfixnum(b), &r) && fixnum_in_range(r)) return make_fixnum(r);
  }
  return arith2(MUL, a, b);
}
Value arith_neg(Value a) {
  a = check_number(a);
  if (fixnump(a)) return make_integer(-xfixnum(a));
  if (floatp(a)) return make_float(-xfloat(a));
  Mpz r;
  mpz_neg(r.z, xbignum(a)->z);
  return r.value();
}

int arith_cmp(Value a, Value b) {
  a = check_number(a);
  b = check_number(b);
  if (fixnump(a) && fixnump(b)) return xfixnum(a) < xfixnum(b) ? -1 : xfixnum(a) > xfixnum(b) ? 1 : 0;
  if (floatp(a) || floatp(b)) {
    if (floatp(a) && floatp(b)) {
      double x = xfloat(a), y = xfloat(b);
      if (std::isnan(x) || std::isnan(y)) return 2;
      return x < y ? -1 : x > y ? 1 : 0;
    }
    // Exact comparison between integer and float.
    double d = floatp(a) ? xfloat(a) : xfloat(b);
    if (std::isnan(d)) return 2;
    Value i = floatp(a) ? b : a;
    int c;
    if (std::isinf(d)) c = d > 0 ? -1 : 1;
    else {
      Mpz zi(i);
      c = -mpz_cmp_d(zi.z, d) ;  // c = cmp(d, i)
      c = c < 0 ? -1 : c > 0 ? 1 : 0;
      c = -c;                    // cmp(i, d)
    }
    return floatp(a) ? -c : c;
  }
  Mpz x(a), y(b);
  int c = mpz_cmp(x.z, y.z);
  return c < 0 ? -1 : c > 0 ? 1 : 0;
}

static Value arith_many(Op op, Rest args) {
  if (args.n == 0) return make_fixnum(op == MUL ? 1 : 0);
  // (+ a b c ...) of small integers, as nearly all are: the tagged words add
  // and subtract as they are; the first that is no fixnum, or an overflow,
  // goes on below from where this stopped.
  if (args.n >= 2 && fixnump(args[0]) && (op == ADD || op == SUB)) {
    int64_t acc = int64_t(args[0].bits);
    int64_t i = 1;
    for (; i < args.n; ++i) {
      const Value v = args[i];
      int64_t r;
      if (!fixnump(v) || (op == ADD ? __builtin_add_overflow(acc, int64_t(v.bits), &r)
                                    : __builtin_sub_overflow(acc, int64_t(v.bits), &r)))
        break;
      acc = r;
    }
    if (i == args.n) return Value{uint64_t(acc)};
    Value rest = Value{uint64_t(acc)};
    for (; i < args.n; ++i) rest = arith2(op, rest, args[i]);
    return rest;
  }
  Value acc = check_number(args[0]);
  if (args.n == 1) {
    if (op == SUB) return arith_neg(acc);
    if (op == DIV) return arith2(DIV, make_fixnum(1), acc);
    return acc;
  }
  // Emacs: if any arg is a float, (/ ...) is float division throughout.
  if (op == DIV) {
    bool anyf = false;
    for (Value v : args) if (floatp(check_number(v))) anyf = true;
    if (anyf) {
      double r = to_double(args[0]);
      for (int64_t i = 1; i < args.n; ++i) r /= to_double(args[i]);
      return make_float(r);
    }
  }
  for (int64_t i = 1; i < args.n; ++i) acc = arith2(op, acc, args[i]);
  return acc;
}

static Value int_logop(Op op, Rest args) {
  int64_t acc = op == LOGAND ? -1 : 0;
  bool big = false;
  for (Value v : args) {
    v = check_integer(v);
    if (!fixnump(v)) big = true;
  }
  if (!big) {
    for (Value v : args) {
      int64_t x = xfixnum(check_integer(v));
      acc = op == LOGAND ? (acc & x) : op == LOGIOR ? (acc | x) : (acc ^ x);
    }
    return make_fixnum(acc);
  }
  Mpz r;
  mpz_set_si(r.z, op == LOGAND ? -1 : 0);
  for (Value v : args) {
    Mpz x(check_integer(v));
    if (op == LOGAND) mpz_and(r.z, r.z, x.z);
    else if (op == LOGIOR) mpz_ior(r.z, r.z, x.z);
    else mpz_xor(r.z, r.z, x.z);
  }
  return r.value();
}

static bool cmp_chain(Rest args, bool (*ok)(int)) {
  if (args.n == 0) xsignal2(Qwrong_number_of_arguments, intern("<"), make_fixnum(0));
  check_number(args[0]);
  for (int64_t i = 0; i + 1 < args.n; ++i) {
    check_number(args[i + 1]);
    if (!ok(arith_cmp(args[i], args[i + 1]))) return false;
  }
  return true;
}

static double float_arg(Value v) { return to_double(check_number(v)); }

// Rounding with an optional divisor, matching Emacs's integer semantics.
enum RoundMode { R_FLOOR, R_CEIL, R_TRUNC, R_ROUND };
static Value rounding(Value arg, Value divisor, RoundMode m) {
  arg = check_number(arg);
  if (nilp(divisor)) {
    if (integerp(arg)) return arg;
    double d = xfloat(arg);
    double r = m == R_FLOOR ? std::floor(d) : m == R_CEIL ? std::ceil(d) : m == R_TRUNC ? std::trunc(d)
                                                                                        : std::nearbyint(d);
    if (!std::isfinite(r)) xsignal1(Qoverflow_error, arg);
    return double_to_integer(r);
  }
  divisor = check_number(divisor);
  // floatfns.c rounding_driver: with a float operand, scale both operands
  // to exact integers (double_integer_scale) and divide exactly.
  auto scale_of = [](double d) -> int {
    int e = std::ilogb(d);
    return DBL_MIN_EXP - 1 <= e && e < INT_MAX ? DBL_MANT_DIG - 1 - e
                                               : DBL_MANT_DIG - DBL_MIN_EXP + (std::isnan(d) ? 2 : e == INT_MAX);
  };
  int dscale = 0, nscale = 0;
  if (floatp(divisor)) {
    if (xfloat(divisor) == 0) xsignal0(Qarith_error);
    dscale = scale_of(xfloat(divisor));
  }
  if (floatp(arg)) nscale = scale_of(xfloat(arg));
  if (dscale == DBL_MANT_DIG - DBL_MIN_EXP + 1 && nscale < dscale) return make_fixnum(0);
  auto rescale = [&](Value n, Mpz& t, int ns, int ds) {
    if (floatp(n)) {
      if (DBL_MANT_DIG - DBL_MIN_EXP < ns) xsignal0(Qoverflow_error);
      mpz_set_d(t.z, std::scalbn(xfloat(n), ns));
    } else {
      integer_to_mpz(n, t.z);
    }
    if (ns < ds) mpz_mul_2exp(t.z, t.z, mp_bitcnt_t(ds - ns));
  };
  if (floatp(arg) || floatp(divisor)) {
    Mpz x, y;
    rescale(arg, x, nscale, dscale);
    rescale(divisor, y, dscale, nscale);
    arg = x.value();
    divisor = y.value();
  }
  Mpz x(arg), y(divisor), q;
  if (mpz_sgn(y.z) == 0) xsignal0(Qarith_error);
  switch (m) {
    case R_FLOOR: mpz_fdiv_q(q.z, x.z, y.z); break;
    case R_CEIL: mpz_cdiv_q(q.z, x.z, y.z); break;
    case R_TRUNC: mpz_tdiv_q(q.z, x.z, y.z); break;
    case R_ROUND: {
      Mpz r, twice;
      mpz_fdiv_qr(q.z, r.z, x.z, y.z);
      mpz_mul_2exp(twice.z, r.z, 1);
      int c = mpz_cmpabs(twice.z, y.z);
      if (c > 0 || (c == 0 && mpz_odd_p(q.z))) mpz_add_ui(q.z, q.z, 1);
      break;
    }
  }
  return q.value();
}

EL_INIT(init_arith) {
  defvar_lisp("most-positive-fixnum", make_fixnum(MOST_POSITIVE_FIXNUM));
  defvar_lisp("most-negative-fixnum", make_fixnum(MOST_NEGATIVE_FIXNUM));
  xsymbol(intern("most-positive-fixnum"))->trap = Trap::NoWrite;
  xsymbol(intern("most-negative-fixnum"))->trap = Trap::NoWrite;
  defvar_lisp("float-pi", make_float(M_PI));
  defvar_lisp("float-e", make_float(M_E));
  defvar_lisp("integer-width", make_fixnum(65536));

  DEFUN("+", (Rest a) -> Value { return arith_many(ADD, a); });
  DEFUN("-", (Rest a) -> Value { return arith_many(SUB, a); });
  DEFUN("*", (Rest a) -> Value { return arith_many(MUL, a); });
  DEFUN("/", (Value a, Rest r) -> Value {
    Value buf[64];
    if (r.n + 1 <= 64) {
      buf[0] = a;
      for (int64_t i = 0; i < r.n; ++i) buf[i + 1] = r[i];
      return arith_many(DIV, Rest{buf, r.n + 1});
    }
    Value acc = a;
    for (Value v : r) acc = arith2(DIV, acc, v);
    return acc;
  });
  DEFUN("%", (Value a, Value b) -> Value {
    a = check_integer(a);
    b = check_integer(b);
    if (fixnump(a) && fixnump(b)) {
      if (xfixnum(b) == 0) xsignal0(Qarith_error);
      return make_fixnum(xfixnum(a) % xfixnum(b));
    }
    Mpz x(a), y(b), r;
    if (mpz_sgn(y.z) == 0) xsignal0(Qarith_error);
    mpz_tdiv_r(r.z, x.z, y.z);
    return r.value();
  });
  DEFUN("mod", (Value a, Value b) -> Value {
    a = check_number(a);
    b = check_number(b);
    if (floatp(a) || floatp(b)) {
      double x = to_double(a), y = to_double(b);
      double r = std::fmod(x, y);
      if (y < 0 ? r > 0 : r < 0) r += y;
      return make_float(r);
    }
    if (fixnump(a) && fixnump(b)) {
      int64_t y = xfixnum(b);
      if (y == 0) xsignal0(Qarith_error);
      int64_t r = xfixnum(a) % y;
      if (r != 0 && ((r < 0) != (y < 0))) r += y;
      return make_fixnum(r);
    }
    Mpz x(a), y(b), r;
    if (mpz_sgn(y.z) == 0) xsignal0(Qarith_error);
    mpz_fdiv_r(r.z, x.z, y.z);
    return r.value();
  });
  DEFUN("1+", (Value a) -> Value { return fast_add1(check_number(a)); });
  DEFUN("1-", (Value a) -> Value { return fast_sub1(check_number(a)); });
  DEFUN("=", (Value a, Rest r) -> bool {
    check_number(a);
    Value prev = a;
    bool ok = true;
    for (Value v : r) { check_number(v); if (arith_cmp(prev, v) != 0) return false; prev = v; }
    return ok;
  });
  DEFUN("<", (Rest r) -> bool { return cmp_chain(r, [](int c) { return c == -1; }); });
  DEFUN(">", (Rest r) -> bool { return cmp_chain(r, [](int c) { return c == 1; }); });
  DEFUN("<=", (Rest r) -> bool { return cmp_chain(r, [](int c) { return c == -1 || c == 0; }); });
  DEFUN(">=", (Rest r) -> bool { return cmp_chain(r, [](int c) { return c == 1 || c == 0; }); });
  DEFUN("/=", (Value a, Value b) -> bool { return arith_cmp(a, b) != 0; });
  DEFUN("max", (Value a, Rest r) -> Value {
    Value m = check_number(a);
    bool nan = floatp(m) && std::isnan(xfloat(m));
    for (Value v : r) {
      v = check_number(v);
      if (floatp(v) && std::isnan(xfloat(v))) { m = v; nan = true; }
      if (!nan && arith_cmp(v, m) == 1) m = v;
    }
    return m;
  });
  DEFUN("min", (Value a, Rest r) -> Value {
    Value m = check_number(a);
    bool nan = floatp(m) && std::isnan(xfloat(m));
    for (Value v : r) {
      v = check_number(v);
      if (floatp(v) && std::isnan(xfloat(v))) { m = v; nan = true; }
      if (!nan && arith_cmp(v, m) == -1) m = v;
    }
    return m;
  });
  DEFUN("abs", (Value a) -> Value {
    a = check_number(a);
    if (floatp(a)) return make_float(std::fabs(xfloat(a)));
    if (fixnump(a)) return make_integer(std::llabs(xfixnum(a)));
    Mpz r;
    mpz_abs(r.z, xbignum(a)->z);
    return r.value();
  });
  DEFUN("logand", (Rest a) -> Value { return int_logop(LOGAND, a); });
  DEFUN("logior", (Rest a) -> Value { return int_logop(LOGIOR, a); });
  DEFUN("logxor", (Rest a) -> Value { return int_logop(LOGXOR, a); });
  DEFUN("lognot", (Value a) -> Value {
    a = check_integer(a);
    if (fixnump(a)) return make_fixnum(~xfixnum(a));
    Mpz r;
    mpz_com(r.z, xbignum(a)->z);
    return r.value();
  });
  DEFUN("logcount", (Value a) -> Value {
    a = check_integer(a);
    if (fixnump(a)) {
      int64_t x = xfixnum(a);
      return make_fixnum(__builtin_popcountll(uint64_t(x < 0 ? ~x : x)));
    }
    Mpz x(a);
    if (mpz_sgn(x.z) < 0) mpz_com(x.z, x.z);
    return make_fixnum(int64_t(mpz_popcount(x.z)));
  });
  DEFUN("ash", (Value a, Value c) -> Value {
    a = check_integer(a);
    c = check_integer(c);
    if (!fixnump(c)) {
      if (a == make_fixnum(0)) return a;
      if (mpz_sgn(xbignum(c)->z) < 0) return make_fixnum(fixnump(a) ? (xfixnum(a) < 0 ? -1 : 0) : (mpz_sgn(xbignum(a)->z) < 0 ? -1 : 0));
      xsignal0(Qoverflow_error);
    }
    int64_t n = xfixnum(c);
    if (fixnump(a) && n <= 0) {
      if (n <= -63) return make_fixnum(xfixnum(a) < 0 ? -1 : 0);
      return make_fixnum(xfixnum(a) >> -n);
    }
    Mpz x(a), r;
    if (n >= 0) mpz_mul_2exp(r.z, x.z, mp_bitcnt_t(n));
    else mpz_fdiv_q_2exp(r.z, x.z, mp_bitcnt_t(-n));
    return r.value();
  });
  DEFUN("floor", (Value a, Opt<Value> d) -> Value { return rounding(a, d.value_or(Qnil), R_FLOOR); });
  DEFUN("ceiling", (Value a, Opt<Value> d) -> Value { return rounding(a, d.value_or(Qnil), R_CEIL); });
  DEFUN("truncate", (Value a, Opt<Value> d) -> Value { return rounding(a, d.value_or(Qnil), R_TRUNC); });
  DEFUN("round", (Value a, Opt<Value> d) -> Value { return rounding(a, d.value_or(Qnil), R_ROUND); });
  DEFUN("float", (Value a) -> Value { a = check_number(a); return floatp(a) ? a : make_float(to_double(a)); });
  DEFUN("ffloor", (Value a) -> double { if (!floatp(a)) wrong_type(Qfloatp, a); return std::floor(xfloat(a)); });
  DEFUN("fceiling", (Value a) -> double { if (!floatp(a)) wrong_type(Qfloatp, a); return std::ceil(xfloat(a)); });
  DEFUN("ftruncate", (Value a) -> double { if (!floatp(a)) wrong_type(Qfloatp, a); return std::trunc(xfloat(a)); });
  DEFUN("fround", (Value a) -> double { if (!floatp(a)) wrong_type(Qfloatp, a); return std::nearbyint(xfloat(a)); });
  DEFUN("sqrt", (Value a) -> double { return std::sqrt(float_arg(a)); });
  DEFUN("exp", (Value a) -> double { return std::exp(float_arg(a)); });
  DEFUN("log", (Value a, Opt<Value> b) -> double {
    double x = float_arg(a);
    if (!b) return std::log(x);
    double y = float_arg(*b);
    if (y == 10.0) return std::log10(x);
    if (y == 2.0) return std::log2(x);
    return std::log(x) / std::log(y);
  });
  DEFUN("sin", (Value a) -> double { return std::sin(float_arg(a)); });
  DEFUN("cos", (Value a) -> double { return std::cos(float_arg(a)); });
  DEFUN("tan", (Value a) -> double { return std::tan(float_arg(a)); });
  DEFUN("asin", (Value a) -> double { return std::asin(float_arg(a)); });
  DEFUN("acos", (Value a) -> double { return std::acos(float_arg(a)); });
  DEFUN("atan", (Value a, Opt<Value> b) -> double {
    return b ? std::atan2(float_arg(a), float_arg(*b)) : std::atan(float_arg(a));
  });
  DEFUN("isnan", (Value a) -> bool { if (!floatp(a)) wrong_type(Qfloatp, a); return std::isnan(xfloat(a)); });
  DEFUN("copysign", (Value a, Value b) -> double {
    if (!floatp(a)) wrong_type(Qfloatp, a);
    if (!floatp(b)) wrong_type(Qfloatp, b);
    return std::copysign(xfloat(a), xfloat(b));
  });
  DEFUN("frexp", (Value a) -> Value {
    int e;
    double m = std::frexp(float_arg(a), &e);
    return cons(make_float(m), make_fixnum(e));
  });
  DEFUN("ldexp", (Value m, Value e) -> double { check_fixnum(e); return std::ldexp(float_arg(m), int(xfixnum(e))); });
  DEFUN("logb", (Value a) -> Value {
    a = check_number(a);
    if (fixnump(a)) {
      int64_t x = std::llabs(xfixnum(a));
      if (x == 0) return make_float(-INFINITY);
      return make_fixnum(63 - __builtin_clzll(uint64_t(x)));
    }
    if (bignump(a)) return make_fixnum(int64_t(mpz_sizeinbase(xbignum(a)->z, 2)) - 1);
    double d = xfloat(a);
    if (d == 0) return make_float(-INFINITY);
    if (!std::isfinite(d)) return make_float(std::fabs(d));
    return make_fixnum(std::ilogb(d));
  });
  DEFUN("expt", (Value a, Value b) -> Value {
    a = check_number(a);
    b = check_number(b);
    if (integerp(a) && fixnump(b) && xfixnum(b) >= 0) {
      Mpz x(a), r;
      mpz_pow_ui(r.z, x.z, (unsigned long)xfixnum(b));
      return r.value();
    }
    return make_float(std::pow(to_double(a), to_double(b)));
  });
  DEFUN("random", (Opt<Value> lim) -> Value {
    // xoshiro256** state; fns.c Frandom semantics: t reseeds from entropy, a
    // string reseeds deterministically from its bytes, an integer LIMIT
    // returns [0, LIMIT) (signalling for LIMIT <= 0), else any fixnum.
    static uint64_t st[4] = {0x9E3779B97F4A7C15ull, 0xBF58476D1CE4E5B9ull, 0x94D049BB133111EBull, 0x2545F4914F6CDD1Dull};
    auto rotl = [](uint64_t x, int k) { return (x << k) | (x >> (64 - k)); };
    auto next = [&]() {
      uint64_t r = rotl(st[1] * 5, 7) * 9, t = st[1] << 17;
      st[2] ^= st[0]; st[3] ^= st[1]; st[1] ^= st[2]; st[0] ^= st[3]; st[2] ^= t; st[3] = rotl(st[3], 45);
      return r;
    };
    auto seed = [&](uint64_t x) {
      for (auto& s : st) {   // splitmix64
        x += 0x9E3779B97F4A7C15ull;
        uint64_t z = x;
        z = (z ^ (z >> 30)) * 0xBF58476D1CE4E5B9ull;
        z = (z ^ (z >> 27)) * 0x94D049BB133111EBull;
        s = z ^ (z >> 31);
      }
    };
    static bool seeded = false;
    if (!seeded) {
      seeded = true;
      seed(uint64_t(time(nullptr)) ^ (uint64_t(getpid()) << 32));
    }
    if (lim && *lim == Qt) {
      uint64_t e = 0;
      FILE* f = fopen("/dev/urandom", "rb");
      if (f) { if (fread(&e, sizeof e, 1, f) != 1) e = 0; fclose(f); }
      seed(e ^ uint64_t(time(nullptr)) ^ uint64_t(clock()));
    } else if (lim && stringp(*lim)) {
      uint64_t h = 1469598103934665603ull;   // FNV-1a of the bytes
      String* s = xstring(*lim);
      for (int64_t i = 0; i < s->nbytes(); ++i) h = (h ^ s->data[i]) * 1099511628211ull;
      seed(h);
    }
    if (lim && fixnump(*lim)) {
      int64_t l = xfixnum(*lim);
      if (l <= 0) xsignal1(Qargs_out_of_range, *lim);
      uint64_t ul = uint64_t(l), limit = UINT64_MAX - UINT64_MAX % ul, r;
      do r = next(); while (r >= limit);   // no modulo bias
      return make_fixnum(int64_t(r % ul));
    }
    if (lim && bignump(*lim)) {
      if (mpz_sgn(xbignum(*lim)->z) <= 0) xsignal1(Qargs_out_of_range, *lim);
      // Uniform in [0, LIMIT): draw enough random bits, reduce.
      mpz_t r;
      mpz_init(r);
      size_t bits = mpz_sizeinbase(xbignum(*lim)->z, 2) + 64;
      for (size_t k = 0; k < bits; k += 64) {
        mpz_mul_2exp(r, r, 64);
        mpz_add_ui(r, r, next());
      }
      mpz_mod(r, r, xbignum(*lim)->z);
      Value v = make_bignum_from_mpz(r);
      mpz_clear(r);
      return v;
    }
    return make_fixnum(int64_t(next() >> 2) & MOST_POSITIVE_FIXNUM);
  });
}

}  // namespace el
