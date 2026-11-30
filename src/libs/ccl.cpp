// libs/ccl.cpp — ccl.c: the CCL (Code Conversion Language) interpreter.
// The opcode definitions and ccl_driver are GNU Emacs's own code, included
// verbatim from libs/ccl_driver.inc (regenerate with tools/gen-ccl.py);
// this file supplies the small Emacs-API shim they use, plus the Lisp
// entry points: ccl-program-p, ccl-execute, ccl-execute-on-string,
// register-ccl-program and register-code-conversion-map.
#include <algorithm>
#include <climits>
#include <cstdio>
#include <cstring>
#include <string>
#include <vector>
#include "core/chars.hpp"
#include "prims/charset.hpp"
#include "prims/chartab.hpp"
#include "prims/defun.hpp"
#include "prims/strings.hpp"

namespace el {

namespace {

// ------------------------------------------------------------ Emacs shim
using Lisp_Object = Value;
using EMACS_INT = int64_t;

#define XFIXNUM(x) xfixnum(x)
#define XFIXNAT(x) xfixnum(x)
#define FIXNUMP(x) fixnump(x)
#define VECTORP(x) vectorp(x)
#define CONSP(x) consp(x)
#define SYMBOLP(x) symbolp(x)
#define NILP(x) nilp(x)
#define EQ(a, b) ((a) == (b))
#define AREF(v, i) (xvector(v)->items()[i])
#define ASIZE(v) (int64_t(xvector(v)->size))
#define Qlambda Q<"lambda">
#define TYPE_RANGED_FIXNUMP(type, x) (fixnump(x) && IN_INT_RANGE(xfixnum(x)))
#define FIXNUM_OVERFLOW_P(i) false   // an int always fits a fixnum here
#define CHARACTERP(x) (fixnump(x) && xfixnum(x) >= 0 && xfixnum(x) <= MAX_CHAR)
#define INT_DIVIDE_OVERFLOW(a, b) ((b) == -1 && (a) == INT_MIN)
#define INT_WIDTH 32
#define UINT_WIDTH 32
#define ckd_add(r, a, b) __builtin_add_overflow(a, b, r)
#define ckd_sub(r, a, b) __builtin_sub_overflow(a, b, r)
#define ckd_mul(r, a, b) __builtin_mul_overflow(a, b, r)
using std::min;
// No asynchronous quit while a CCL program runs.
#define Vquit_flag Qnil
#define Vinhibit_quit Qt

#define Vcode_conversion_map_vector find_symbol_value(Q<"code-conversion-map-vector">)
#define Vtranslation_hash_table_vector find_symbol_value(Q<"translation-hash-table-vector">)
#define Vtranslation_table_vector find_symbol_value(Q<"translation-table-vector">)
Value Vccl_program_table = Qnil;

// coding.h
#define SJIS_TO_JIS(code)                                 \
  do {                                                    \
    int s1, s2, j1, j2;                                   \
    s1 = (code) >> 8, s2 = (code) & 0xFF;                 \
    if (s2 >= 0x9F)                                       \
      (j1 = s1 * 2 - (s1 >= 0xE0 ? 0x160 : 0xE0),         \
       j2 = s2 - 0x7E);                                   \
    else                                                  \
      (j1 = s1 * 2 - ((s1 >= 0xE0) ? 0x161 : 0xE1),       \
       j2 = s2 - ((s2 >= 0x7F) ? 0x20 : 0x1F));           \
    (code) = (j1 << 8) | j2;                              \
  } while (false)
#define JIS_TO_SJIS(code)                                 \
  do {                                                    \
    int s1, s2, j1, j2;                                   \
    j1 = (code) >> 8, j2 = (code) & 0xFF;                 \
    if (j1 & 1)                                           \
      (s1 = j1 / 2 + ((j1 < 0x5F) ? 0x71 : 0xB1),         \
       s2 = j2 + ((j2 >= 0x60) ? 0x20 : 0x1F));           \
    else                                                  \
      (s1 = j1 / 2 + ((j1 < 0x5F) ? 0x70 : 0xB0),         \
       s2 = j2 + 0x7E);                                   \
    (code) = (s1 << 8) | s2;                              \
  } while (false)

// charset.h
#define CHARSET_FROM_ID(id) charset_from_id(id)
#define CHARSET_ID(cs) (int((cs)->id))
int DECODE_CHAR(Charset* cs, int code) {
  if (!cs) return -1;
  Value v = decode_char(*cs, int64_t(unsigned(code)));
  return fixnump(v) ? int(xfixnum(v)) : -1;
}
// charset.c char_charset: the first charset of LIST (the priority list
// when nil) that encodes C.
Charset* char_charset(int c, Value list, unsigned* code) {
  Charset* cs = nullptr;
  if (nilp(list)) {
    Value sym = el::char_charset(c, Qnil);
    if (nilp(sym) || !(cs = find_charset(sym))) return nullptr;
    Value v = encode_char(*cs, c);
    if (!fixnump(v)) return nullptr;
    *code = unsigned(xfixnum(v));
    return cs;
  }
  int64_t n = 0;
  cs = char_charset_in(c, list, &n);
  if (cs) *code = unsigned(n);
  return cs;
}
int charset_unicode_id() { return int(check_charset(Q<"unicode">).id); }
#define charset_unicode charset_unicode_id()

// character.c translate_char
int translate_char(Value table, int c) {
  if (char_table_p(table)) {
    Value ch = xchartab(table)->get(c);
    if (CHARACTERP(ch)) c = int(xfixnum(ch));
  } else {
    for (; consp(table); table = XCDR(table)) c = translate_char(XCAR(table), c);
  }
  return c;
}

// Hash tables: the driver only does hash_find + HASH_VALUE on the hit.
Value hash_hit = Qnil;
#define GET_HASH_TABLE(id) XCDR(AREF(Vtranslation_hash_table_vector, id))
ptrdiff_t hash_find(Value h, Value key) {
  Value v = funcall_lisp(Q<"gethash">, {key, h, Qunbound});
  if (v == Qunbound) return -1;
  hash_hit = v;
  return 0;
}
#define HASH_VALUE(h, i) hash_hit

// ccl.h
struct ccl_program {
  ptrdiff_t idx;       // index in Vccl_program_table, -1 for a bare vector
  int size;            // size of the compiled code
  Value* prog;         // pointer into the compiled code (GC is non-moving)
  int ic;              // instruction counter
  int eof_ic;          // instruction counter for end-of-file processing
  int reg[8];          // registers; reg[7] is the condition flag
  int status;
  int buf_magnification;
  int stack_idx;       // CCL_Call nesting depth
  int consumed;
  int produced;
  bool last_block;
  bool quit_silently;
};
#define CCL_STAT_SUCCESS 0
#define CCL_STAT_SUSPEND_BY_SRC 1
#define CCL_STAT_SUSPEND_BY_DST 2
#define CCL_STAT_INVALID_CMD 3
#define CCL_STAT_QUIT 4

bool setup_ccl_program(ccl_program* ccl, Value ccl_prog);

#pragma clang diagnostic push
#pragma clang diagnostic ignored "-Wshorten-64-to-32"
#pragma clang diagnostic ignored "-Wimplicit-fallthrough"
#pragma clang diagnostic ignored "-Wsign-compare"
#pragma clang diagnostic ignored "-Wunused-variable"
#pragma clang diagnostic ignored "-Wunused-macros"
#include "libs/ccl_driver.inc"
#pragma clang diagnostic pop
#undef rrr
#undef RRR
#undef Rrr
#undef ADDR
#undef EXCMD

// ------------------------------------------------------------ programs
Value copy_vector(Value v) {
  Value r = make_vector(ASIZE(v), Qnil);
  for (int64_t i = 0; i < ASIZE(v); ++i) AREF(r, i) = AREF(v, i);
  return r;
}

// Resolve the symbols embedded in CCL (translation tables, code
// conversion maps, called programs) to their ids: a new vector, t if some
// symbol is unresolved, nil if CCL is invalid.
Value resolve_symbol_ccl_program(Value ccl) {
  if (!(CCL_HEADER_MAIN < ASIZE(ccl) && ASIZE(ccl) <= INT_MAX)) return Qnil;
  Value result = copy_vector(ccl);
  GcRoot keep(result);
  int64_t veclen = ASIZE(result);
  bool unresolved = false;
  auto index_p = [](Value v) { return fixnump(v) && xfixnum(v) >= 0 && xfixnum(v) <= INT_MAX; };
  for (int64_t i = 0; i < veclen; i++) {
    Value contents = AREF(result, i);
    if (TYPE_RANGED_FIXNUMP(int, contents)) continue;
    if (consp(contents) && symbolp(XCAR(contents)) && symbolp(XCDR(contents))) {
      // New style: (SYMBOL . PROPERTY), (get SYMBOL PROPERTY) is the index.
      Value val = get(XCAR(contents), XCDR(contents));
      if (index_p(val)) AREF(result, i) = val;
      else unresolved = true;
      continue;
    }
    if (symbolp(contents)) {
      // Old style: try each kind of id property in turn.
      Value val = get(contents, Q<"translation-table-id">);
      if (!index_p(val)) val = get(contents, Q<"code-conversion-map-id">);
      if (!index_p(val)) val = get(contents, Q<"ccl-program-idx">);
      if (index_p(val)) AREF(result, i) = val;
      else unresolved = true;
      continue;
    }
    return Qnil;
  }
  if (!(fixnump(AREF(result, CCL_HEADER_BUF_MAG)) && fixnump(AREF(result, CCL_HEADER_EOF)) &&
        0 <= xfixnum(AREF(result, CCL_HEADER_BUF_MAG)) &&
        ASCENDING_ORDER(0, xfixnum(AREF(result, CCL_HEADER_EOF)), ASIZE(ccl))))
    return Qnil;
  return unresolved ? Qt : result;
}

// The compiled code (vector) of CCL_PROG (a registered name or code),
// resolving symbols if needed; nil on failure.
Value ccl_get_compiled_code(Value ccl_prog, ptrdiff_t* idx) {
  if (vectorp(ccl_prog)) {
    Value val = resolve_symbol_ccl_program(ccl_prog);
    *idx = -1;
    return vectorp(val) ? val : Qnil;
  }
  if (!symbolp(ccl_prog)) return Qnil;
  Value val = get(ccl_prog, Q<"ccl-program-idx">);
  if (!fixnump(val) || xfixnum(val) < 0 || xfixnum(val) >= ASIZE(Vccl_program_table)) return Qnil;
  Value slot = AREF(Vccl_program_table, xfixnum(val));
  if (!vectorp(slot) || ASIZE(slot) != 4 || !vectorp(AREF(slot, 1))) return Qnil;
  *idx = xfixnum(val);
  if (nilp(AREF(slot, 2))) {
    val = resolve_symbol_ccl_program(AREF(slot, 1));
    if (!vectorp(val)) return Qnil;
    AREF(slot, 1) = val;
    AREF(slot, 2) = Qt;
  }
  return AREF(slot, 1);
}

// The compiled vector must stay reachable while the driver runs: it is
// referenced from Vccl_program_table, or rooted by the caller (see Prog).
Value last_setup_code = Qnil;

bool setup_ccl_program(ccl_program* ccl, Value ccl_prog) {
  if (!nilp(ccl_prog)) {
    ccl_prog = ccl_get_compiled_code(ccl_prog, &ccl->idx);
    if (!vectorp(ccl_prog)) return false;
    last_setup_code = ccl_prog;
    ccl->size = int(ASIZE(ccl_prog));
    ccl->prog = xvector(ccl_prog)->items();
    ccl->eof_ic = int(xfixnum(ccl->prog[CCL_HEADER_EOF]));
    ccl->buf_magnification = int(xfixnum(ccl->prog[CCL_HEADER_BUF_MAG]));
    if (ccl->idx >= 0) AREF(AREF(Vccl_program_table, ccl->idx), 3) = Qnil;
  }
  ccl->ic = CCL_HEADER_MAIN;
  std::memset(ccl->reg, 0, sizeof ccl->reg);
  ccl->last_block = false;
  ccl->status = 0;
  ccl->stack_idx = 0;
  ccl->quit_silently = false;
  return true;
}

// Sets up CCL for PROG and roots the compiled vector for this scope.
struct Prog {
  ccl_program ccl{};
  GcRoot code{Qnil};
  explicit Prog(Value prog) {
    if (!setup_ccl_program(&ccl, prog)) error("Invalid CCL program");
    code.v = last_setup_code;
  }
};

int int_or_zero(Value v) {
  return fixnump(v) && IN_INT_RANGE(xfixnum(v)) ? int(xfixnum(v)) : 0;
}

// character.c char_resolve_modifier_mask.
int64_t resolve_modifier_mask(int64_t c) {
  constexpr int64_t SHIFT = 0x2000000, CTL = 0x4000000, MASK = 0xFC00000;
  if ((c & ~MASK) >= 0x80) return c;
  if (c & SHIFT) {
    if ((c & 0377) >= 'A' && (c & 0377) <= 'Z') c &= ~SHIFT;
    else if ((c & 0377) >= 'a' && (c & 0377) <= 'z') c = (c & ~SHIFT) - ('a' - 'A');
    else if ((c & ~MASK) <= 0x20) c &= ~SHIFT;
  }
  if (c & CTL) {
    if ((c & 0377) == ' ') c &= ~0177 & ~CTL;
    else if ((c & 0377) == '?') c = 0177 | (c & ~0177 & ~CTL);
    else if ((c & 0137) >= 0101 && (c & 0137) <= 0132) c &= (037 | (~0177 & ~CTL));
    else if ((c & 0177) >= 0100 && (c & 0177) <= 0137) c &= (037 | (~0177 & ~CTL));
  }
  return c;
}

// character.h CHAR_STRING on a CCL output word: a negative int takes the
// one-byte path (its low byte, raw when >= 0x80), modifier bits are
// resolved and stripped (char_string), anything still above MAX_CHAR is
// an error.
void ccl_char_string(std::string& out, int c) {
  if (c <= 0x7F) {
    if (c >= 0) out.push_back(char(c));
    else if ((c & 0xFF) < 0x80) out.push_back(char(c & 0xFF));
    else append_char(out, byte8_to_char(c & 0xFF));
    return;
  }
  int64_t u = int64_t(unsigned(c));
  if (u > 0xFFFF && (u & 0xFC00000)) u = resolve_modifier_mask(u) & ~int64_t(0xFC00000);
  if (u > MAX_CHAR) error("Invalid character: %x", unsigned(u));
  append_char(out, u);
}

}  // namespace

// coding.c decode_coding_ccl over the whole input as the last block:
// SRC chars (bytes) in, decoded chars out. False if PROG is invalid.
bool ccl_decode(Value prog, const std::vector<int64_t>& src, Value charset_list, std::vector<int64_t>& out) {
  ccl_program ccl{};
  if (!setup_ccl_program(&ccl, prog)) return false;
  GcRoot keep(last_setup_code);
  constexpr int BUF = 1024;
  std::vector<int> in(BUF), dst;
  size_t pos = 0;
  for (;;) {
    int i = 0;
    while (i < BUF && pos < src.size()) in[size_t(i++)] = int(src[pos++]);
    if (pos == src.size()) ccl.last_block = true;
    // Emacs sizes the char buffer from the input; grow until it fits.
    int room = std::max(BUF, i * std::max(1, ccl.buf_magnification) + 256);
    int* s = in.data();
    int n = i;
    for (;;) {
      dst.assign(size_t(room), 0);
      ccl_driver(&ccl, s, dst.data(), n, room, charset_list);
      for (int k = 0; k < ccl.produced; ++k) out.push_back(dst[size_t(k)]);
      s += ccl.consumed;
      n -= ccl.consumed;
      if (ccl.status != CCL_STAT_SUSPEND_BY_DST) break;
    }
    if (pos == src.size() || ccl.status != CCL_STAT_SUSPEND_BY_SRC) break;
  }
  return true;
}

// coding.c encode_coding_ccl: chars in, the low byte of each produced
// word out.
bool ccl_encode(Value prog, const std::vector<int64_t>& src, Value charset_list, std::string& out) {
  ccl_program ccl{};
  if (!setup_ccl_program(&ccl, prog)) return false;
  GcRoot keep(last_setup_code);
  ccl.last_block = true;
  constexpr int BUF = 1024;
  std::vector<int> in(src.size()), dst(BUF);
  for (size_t k = 0; k < src.size(); ++k) in[k] = int(src[k]);
  int* s = in.data();
  int n = int(in.size());
  do {
    ccl_driver(&ccl, s, dst.data(), n, BUF, charset_list);
    for (int k = 0; k < ccl.produced; ++k) out.push_back(char(dst[size_t(k)] & 0xFF));
    s += ccl.consumed;
    n -= ccl.consumed;
    if (ccl.status == CCL_STAT_QUIT || ccl.status == CCL_STAT_INVALID_CMD) break;
  } while (n > 0);
  return true;
}

EL_INIT_PRIO(init_ccl, 60) {
  staticpro(&Vccl_program_table);
  staticpro(&hash_hit);
  staticpro(&last_setup_code);
  Vccl_program_table = make_vector(32, Qnil);
  defvar_lisp("code-conversion-map-vector", make_vector(16, Qnil));
  defvar_lisp("translation-hash-table-vector", Qnil);

  DEFUN("ccl-program-p", (Value object) -> Value {
    if (vectorp(object)) return vectorp(resolve_symbol_ccl_program(object)) ? Qt : Qnil;
    if (!symbolp(object)) return Qnil;
    Value val = get(object, Q<"ccl-program-idx">);
    return !fixnump(val) || xfixnum(val) < 0 || xfixnum(val) >= ASIZE(Vccl_program_table) ? Qnil : Qt;
  });

  DEFUN("ccl-execute", (Value ccl_prog, Value reg) -> Value {
    Prog p(ccl_prog);
    if (!vectorp(reg)) wrong_type(Qvectorp, reg);
    if (ASIZE(reg) != 8) error("Length of vector REGISTERS is not 8");
    for (int i = 0; i < 8; i++) p.ccl.reg[i] = int_or_zero(AREF(reg, i));
    ccl_driver(&p.ccl, nullptr, nullptr, 0, 0, Qnil);
    if (p.ccl.status != CCL_STAT_SUCCESS) error("Error in CCL program at %dth code", p.ccl.ic);
    for (int i = 0; i < 8; i++) AREF(reg, i) = make_fixnum(p.ccl.reg[i]);
    return Qnil;
  });

  DEFUN("ccl-execute-on-string", (Value ccl_prog, Value status, Value str, Opt<Value> contin,
                                  Opt<Value> unibyte_p) -> Value {
    Prog p(ccl_prog);
    ccl_program& ccl = p.ccl;
    if (!vectorp(status)) wrong_type(Qvectorp, status);
    if (ASIZE(status) != 9) error("Length of vector STATUS is not 9");
    check_string(str);
    bool unibyte = unibyte_p && !nilp(*unibyte_p);
    for (int i = 0; i < 8; i++) {
      if (nilp(AREF(status, i))) AREF(status, i) = make_fixnum(0);
      if (fixnump(AREF(status, i)) && IN_INT_RANGE(xfixnum(AREF(status, i))))
        ccl.reg[i] = int(xfixnum(AREF(status, i)));
    }
    if (fixnump(AREF(status, 8))) {
      int64_t ic = xfixnum(AREF(status, 8));
      if (ccl.ic < ic && ic < ccl.size) ccl.ic = int(ic);
    }
    constexpr int BUF = 1024;   // CCL_EXECUTE_BUF_SIZE
    std::vector<int64_t> chars = string_to_chars(str);
    std::vector<int> source(BUF), destination(BUF);
    std::string out;
    size_t consumed_chars = 0;
    int64_t produced_chars = 0;
    for (;;) {
      int j = 0;
      while (j < BUF && consumed_chars < chars.size()) source[size_t(j++)] = int(chars[consumed_chars++]);
      if (consumed_chars == chars.size()) ccl.last_block = !contin || nilp(*contin);
      int* src = source.data();
      int src_size = j;
      for (;;) {
        ccl_driver(&ccl, src, destination.data(), src_size, BUF, Qnil);
        produced_chars += ccl.produced;
        for (int k = 0; k < ccl.produced; k++) {
          if (unibyte) out.push_back(char(destination[size_t(k)]));
          else ccl_char_string(out, destination[size_t(k)]);
        }
        src += ccl.consumed;
        src_size -= ccl.consumed;
        if (ccl.status != CCL_STAT_SUSPEND_BY_DST) break;
      }
      if (ccl.status != CCL_STAT_SUSPEND_BY_SRC || consumed_chars == chars.size()) break;
    }
    if (ccl.status == CCL_STAT_INVALID_CMD) error("Error in CCL program at %dth code", ccl.ic);
    if (ccl.status == CCL_STAT_QUIT) error("CCL program interrupted at %dth code", ccl.ic);
    for (int i = 0; i < 8; i++) AREF(status, i) = make_fixnum(ccl.reg[i]);
    AREF(status, 8) = make_fixnum(ccl.ic);
    (void)produced_chars;
    return make_string(out, !unibyte);
  });

  DEFUN("register-ccl-program", (Value name, Value ccl_prog) -> Value {
    check_symbol(name);
    Value resolved = Qnil;
    GcRoot k1(ccl_prog), k2(resolved);
    if (!nilp(ccl_prog)) {
      if (!vectorp(ccl_prog)) wrong_type(Qvectorp, ccl_prog);
      resolved = resolve_symbol_ccl_program(ccl_prog);
      if (nilp(resolved)) error("Error in CCL program");
      if (vectorp(resolved)) {
        ccl_prog = resolved;
        resolved = Qt;
      } else {
        resolved = Qnil;
      }
    }
    int64_t len = ASIZE(Vccl_program_table), idx;
    for (idx = 0; idx < len; idx++) {
      Value slot = AREF(Vccl_program_table, idx);
      if (!vectorp(slot)) break;   // first unused slot
      if (name == AREF(slot, 0)) {
        AREF(slot, 1) = ccl_prog;
        AREF(slot, 2) = resolved;
        AREF(slot, 3) = Qt;
        return make_fixnum(idx);
      }
    }
    if (idx == len) {
      Value bigger = make_vector(len + std::max<int64_t>(1, len >> 1), Qnil);   // larger_vector
      for (int64_t i = 0; i < len; ++i) AREF(bigger, i) = AREF(Vccl_program_table, i);
      Vccl_program_table = bigger;
    }
    Value slot = make_vector(4, Qnil);
    AREF(slot, 0) = name;
    AREF(slot, 1) = ccl_prog;
    AREF(slot, 2) = resolved;
    AREF(slot, 3) = Qt;
    AREF(Vccl_program_table, idx) = slot;
    put(name, Q<"ccl-program-idx">, make_fixnum(idx));
    return make_fixnum(idx);
  });

  DEFUN("register-code-conversion-map", (Value symbol, Value map) -> Value {
    check_symbol(symbol);
    if (!vectorp(map)) wrong_type(Qvectorp, map);
    Value vec = Vcode_conversion_map_vector;
    if (!vectorp(vec)) error("Invalid code-conversion-map-vector");
    int64_t len = ASIZE(vec), i;
    for (i = 0; i < len; i++) {
      Value slot = AREF(vec, i);
      if (!consp(slot)) break;
      if (symbol == XCAR(slot)) {
        Value idx = make_fixnum(i);
        xcons(slot)->cdr = map;
        put(symbol, Q<"code-conversion-map">, map);
        put(symbol, Q<"code-conversion-map-id">, idx);
        return idx;
      }
    }
    if (i == len) {
      Value bigger = make_vector(len + std::max<int64_t>(1, len >> 1), Qnil);   // larger_vector
      for (int64_t k = 0; k < len; ++k) AREF(bigger, k) = AREF(vec, k);
      set_internal(Q<"code-conversion-map-vector">, bigger);
      vec = bigger;
    }
    Value idx = make_fixnum(i);
    put(symbol, Q<"code-conversion-map">, map);
    put(symbol, Q<"code-conversion-map-id">, idx);
    AREF(vec, i) = cons(symbol, map);
    return idx;
  });
}

}  // namespace el
