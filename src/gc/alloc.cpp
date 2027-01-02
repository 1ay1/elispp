// alloc.cpp — object constructors and per-type finalization.
#include "core/bignum.hpp"
#include "core/chars.hpp"
#include "gc/heap.hpp"
#include "editor/buffer.hpp"
#include "runtime/runtime.hpp"
#include <cfloat>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <sys/mman.h>

namespace el {

#ifdef sym_nil
[[gnu::constructor(101)]] static void place_static_symbols() {
#ifndef MAP_FIXED_NOREPLACE
#define MAP_FIXED_NOREPLACE 0x100000
#endif
  void* const want = reinterpret_cast<void*>(STATIC_SYMBOLS_AT);
  if (mmap(want, 4096, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED_NOREPLACE, -1, 0) == want) return;
  std::fprintf(stderr, "elispp: no memory at %p, where nil lives\n", want);
  std::_Exit(70);
}
#else
alignas(16) Symbol sym_nil;
alignas(16) Symbol sym_t;
#endif

Value cons(Value a, Value d) {
  Cons* c = static_cast<Cons*>(fast_alloc(fast_cons_pool));
  c->car = a;
  c->cdr = d;
  return make_cons_value(c);
}

Value make_float(double d) {
  Float* f = static_cast<Float*>(fast_alloc(fast_float_pool));
  f->d = d;
  return tag(f, T_FLOAT);
}

Value make_string(std::string_view bytes, bool multibyte) {
  String* s = static_cast<String*>(gc_alloc_pool(P_STRING, sizeof(String)));
  s->data = static_cast<uint8_t*>(std::malloc(bytes.size() + 1));
  if (!bytes.empty()) std::memcpy(s->data, bytes.data(), bytes.size());
  s->data[bytes.size()] = 0;
  s->plist = Qnil;
  if (multibyte) {
    s->size_byte = int64_t(bytes.size());
    s->size = count_chars(s->data, s->size_byte);
  } else {
    s->size_byte = -1;
    s->size = int64_t(bytes.size());
  }
  gc_bytes_since += bytes.size();
  return make_string_value(s);
}

// A then B as one string of NCHARS characters: copied once, not counted again.
Value make_string_joined(std::string_view a, std::string_view b, int64_t nchars, bool multibyte) {
  String* s = static_cast<String*>(gc_alloc_pool(P_STRING, sizeof(String)));
  const size_t n = a.size() + b.size();
  s->data = static_cast<uint8_t*>(std::malloc(n + 1));
  if (!a.empty()) std::memcpy(s->data, a.data(), a.size());
  if (!b.empty()) std::memcpy(s->data + a.size(), b.data(), b.size());
  s->data[n] = 0;
  s->plist = Qnil;
  s->size_byte = multibyte ? int64_t(n) : -1;
  s->size = nchars;
  gc_bytes_since += n;
  return make_string_value(s);
}

// A string of NBYTES bytes and NCHARS characters for the caller to write:
// *DATA is where (a buffer's text encoded straight into its string).
Value make_string_raw(size_t nbytes, int64_t nchars, bool multibyte, uint8_t** data) {
  String* s = static_cast<String*>(gc_alloc_pool(P_STRING, sizeof(String)));
  s->data = static_cast<uint8_t*>(std::malloc(nbytes + 1));
  s->data[nbytes] = 0;
  s->plist = Qnil;
  s->size_byte = multibyte ? int64_t(nbytes) : -1;
  s->size = nchars;
  gc_bytes_since += nbytes;
  *data = s->data;
  return make_string_value(s);
}

Value make_unibyte_string(std::string_view bytes) { return make_string(bytes, false); }

Value make_string_auto(std::string_view b) {
  for (unsigned char c : b)
    if (c >= 0x80) return make_string(b, true);
  return make_string(b, false);
}

Value make_pvec(PVec type, int64_t nslots, Value init) {
  size_t bytes = sizeof(VecLike) + size_t(nslots) * sizeof(Value);
  Vector* v = static_cast<Vector*>(gc_alloc_pool(P_VEC_FIRST, bytes));
  v->type = type;
  v->size = uint64_t(nslots);
  Value* it = v->items();
  for (int64_t i = 0; i < nslots; ++i) it[i] = init;
  return make_vec_value(v);
}

Value make_vector(int64_t n, Value init) { return make_pvec(PVec::Normal, n, init); }

Value make_closure(int64_t nslots, int64_t ncaps) {
  size_t bytes = sizeof(Closure) + size_t(nslots + ncaps) * sizeof(Value);
  Closure* c = static_cast<Closure*>(gc_alloc_pool(P_VEC_FIRST, bytes));
  c->type = PVec::Closure;
  c->size = uint64_t(nslots);
  c->extra = uint32_t(ncaps);
  c->code = Qnil;
  Value* s = c->slots();
  for (int64_t i = 0; i < nslots + ncaps; ++i) s[i] = Qnil;
  return make_vec_value(c);
}

Value make_native(PVec type, NativeObj* obj) {
  NativeBox* b = static_cast<NativeBox*>(gc_alloc_pool(P_VEC_FIRST, sizeof(NativeBox)));
  b->type = type;
  b->size = 0;
  b->obj = obj;
  return make_vec_value(b);
}

Value list(std::initializer_list<Value> xs) {
  Value r = Qnil;
  for (auto it = std::rbegin(xs); it != std::rend(xs); ++it) r = cons(*it, r);
  return r;
}

// ---------------------------------------------------------------- bignums
static Bignum* alloc_bignum() {
  Bignum* b = static_cast<Bignum*>(gc_alloc_pool(P_VEC_FIRST, sizeof(Bignum)));
  b->type = PVec::Bignum;
  b->size = 0;
  mpz_init(b->z);
  return b;
}

Value make_bignum_from_mpz(const mpz_t z) {
  if (mpz_fits_slong_p(z)) {
    long l = mpz_get_si(z);
    if (fixnum_in_range(l)) return make_fixnum(l);
  }
  size_t bits = mpz_sizeinbase(z, 2);
  if (bits > 16 * 1024 * 1024) xsignal0(Qoverflow_error);
  Bignum* b = alloc_bignum();
  mpz_set(b->z, z);
  return make_vec_value(b);
}

Value make_integer(int64_t i) {
  if (fixnum_in_range(i)) return make_fixnum(i);
  Bignum* b = alloc_bignum();
  mpz_set_si(b->z, i);
  return make_vec_value(b);
}

void integer_to_mpz(Value v, mpz_t out) {
  if (fixnump(v)) mpz_set_si(out, xfixnum(v));
  else mpz_set(out, xbignum(v)->z);
}

// bignum.c mpz_get_d_rounded: convert to the nearest double (ties to even);
// mpz_get_d truncates.
double mpz_get_d_rounded(const mpz_t num) {
  size_t nlimbs = mpz_size(num);
  if (nlimbs == 0) return 0;
  size_t nbits = mpz_sizeinbase(num, 2);
  if (nbits > size_t(DBL_MAX_EXP)) return mpz_sgn(num) < 0 ? -HUGE_VAL : HUGE_VAL;
  double d = mpz_get_d(num);
  long ulp_idx = long(nbits) - DBL_MANT_DIG, roundbit_idx = ulp_idx - 1;
  // mpz_tstbit works on two's complement for negatives; use |num|.
  mpz_t a;
  mpz_init(a);
  mpz_abs(a, num);
  bool up = roundbit_idx >= 0 && mpz_tstbit(a, mp_bitcnt_t(roundbit_idx)) &&
            (mpz_tstbit(a, mp_bitcnt_t(ulp_idx)) || long(mpz_scan1(a, 0)) < roundbit_idx);
  mpz_clear(a);
  return up ? d + std::ldexp(d < 0 ? -1 : 1, int(ulp_idx)) : d;
}

double integer_to_double(Value v) {
  if (fixnump(v)) return double(xfixnum(v));
  return mpz_get_d_rounded(xbignum(v)->z);
}

Value double_to_integer(double d) {
  if (!std::isfinite(d)) xsignal1(Qoverflow_error, make_float(d));
  d = std::trunc(d);
  if (d >= -4.0e18 && d <= 4.0e18) return make_integer(int64_t(d));
  mpz_t z;
  mpz_init_set_d(z, d);
  Value r = make_bignum_from_mpz(z);
  mpz_clear(z);
  return r;
}

std::string bignum_to_string(Value v, int base) {
  char* s = mpz_get_str(nullptr, base, xbignum(v)->z);
  std::string r(s);
  std::free(s);
  return r;
}

// Dead markers found by a sweep: unlinked from their buffers in one pass per
// buffer (finalize_flush), not one O(markers) erase each.
static std::vector<MarkerObj*> dying_markers;

void finalize_vec(VecLike* v) {
  switch (v->type) {
    case PVec::Bignum: mpz_clear(static_cast<Bignum*>(v)->z); break;
    case PVec::Normal: case PVec::Record: case PVec::Closure: case PVec::Subr:
    case PVec::BoolVector: case PVec::SubCharTable:
      break;
    case PVec::Marker: {
      NativeBox* b = static_cast<NativeBox*>(v);
      auto* m = static_cast<MarkerObj*>(b->obj);
      b->obj = nullptr;
      if (!m) break;
      if (!m->buf) { delete m; break; }
      m->dying = true;
      dying_markers.push_back(m);
      break;
    }
    default: {
      NativeBox* b = static_cast<NativeBox*>(v);
      delete b->obj;
      b->obj = nullptr;
    }
  }
}

void finalize_flush() {
  if (dying_markers.empty()) return;
  for (MarkerObj* m : dying_markers)
    if (BufferObj* buf = m->buf) {
      buf->markers.drop_dying();   // once per buffer:
      for (MarkerObj* x : dying_markers) if (x->buf == buf) x->buf = nullptr;   // later ones skip it
    }
  for (MarkerObj* m : dying_markers) delete m;
  dying_markers.clear();
}

// ---------------------------------------------------------------- chars
std::string bytes_to_multibyte(std::string_view in, bool* any_nonascii) {
  std::string out;
  out.reserve(in.size());
  bool na = false;
  const uint8_t* p = reinterpret_cast<const uint8_t*>(in.data());
  size_t n = in.size(), i = 0;
  while (i < n) {
    uint8_t c = p[i];
    if (c < 0x80) {
      // Copy the whole ASCII run at once (8 bytes per step).
      size_t j = i + 1;
      while (j + 8 <= n) {
        uint64_t w;
        std::memcpy(&w, p + j, 8);
        if (w & 0x8080808080808080ull) break;
        j += 8;
      }
      while (j < n && p[j] < 0x80) ++j;
      out.append(reinterpret_cast<const char*>(p + i), j - i);
      i = j;
      continue;
    }
    na = true;
    int len = head_len(c);
    bool ok = c >= 0xC0 && i + len <= n && c != 0xC0 && c != 0xC1 ? true : false;
    if (ok && c >= 0xF8 && c != 0xF8) ok = false;
    for (int k = 1; ok && k < len; ++k) if ((p[i + k] & 0xC0) != 0x80) ok = false;
    if (ok) {
      out.append(reinterpret_cast<const char*>(p + i), len);
      i += len;
    } else {
      append_char(out, byte8_to_char(c));
      ++i;
    }
  }
  if (any_nonascii) *any_nonascii = na;
  return out;
}

bool valid_multibyte(std::string_view in) {
  bool na;
  return bytes_to_multibyte(in, &na) == in;
}

}  // namespace el
