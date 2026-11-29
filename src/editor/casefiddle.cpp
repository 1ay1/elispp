// editor/casefiddle.cpp — casefiddle.c: upcase, downcase, capitalize,
// upcase-initials (characters and strings) and the region/word commands.
//
// A port of GNU Emacs's casing context: word tracking by syntax (with
// case-symbols-as-words), Unicode special casing (ß -> SS, ﬁ -> FI) through
// the special-uppercase/-lowercase/-titlecase property tables, title case
// for capitalization (ǆ -> ǅ), the final-sigma rule, and the unibyte
// conventions for bytes and unibyte strings/buffers.
#include <string>
#include <vector>
#include "editor/buffer.hpp"
#include "editor/insdel.hpp"
#include "prims/chartab.hpp"
#include "prims/defun.hpp"
#include "prims/strings.hpp"
#include "prims/tail.hpp"

namespace el {

int64_t downcase_char(int64_t c);
int64_t upcase_char(int64_t c);
int syntax_class_of(int64_t c);
Value char_table_ref_value(Value ct, int64_t c);
Value syntax_entry_of(int64_t c);
void replace_buffer_chars(BufferObj* b, int64_t from, int64_t to, const std::vector<int64_t>& cs,
                          int64_t rstart = 0, int64_t rend = 0);
void casify_unchanged(BufferObj* b, int64_t start, int64_t end);
int64_t scan_words(int64_t from, int64_t count);   // prims/fns_extra.cpp (-1: none)

namespace {

enum case_action { CASE_UP, CASE_DOWN, CASE_CAPITALIZE, CASE_CAPITALIZE_UP };

constexpr int64_t GREEK_CAPITAL_LETTER_SIGMA = 0x03A3;
constexpr int64_t GREEK_SMALL_LETTER_FINAL_SIGMA = 0x03C2;

Value uniprop_table(const char* prop) {
  return funcall_lisp(Q<"unicode-property-table-internal">, {intern(prop)});
}

bool case_symbols_as_words() {
  Value v = find_symbol_value(Q<"case-symbols-as-words">);
  return !nilp(v) && !(v == Qunbound);
}

bool case_ch_is_word(int64_t ch) {
  int s = syntax_class_of(ch);
  return s == 2 || (case_symbols_as_words() && s == 3);
}

// syntax_prefix_flag_p: the char's syntax has the `p' (prefix) flag.
bool syntax_prefix_flag_p(int64_t ch) {
  Value e = syntax_entry_of(ch);
  return consp(e) && fixnump(XCAR(e)) && ((xfixnum(XCAR(e)) >> 20) & 1);
}

struct casing_context {
  Value titlecase_char_table = Qnil;
  Value specialcase_char_tables[3] = {Qnil, Qnil, Qnil};
  case_action flag;
  bool inbuffer;
  bool inword = false;
  bool downcase_last = false;
};

void prepare_casing_context(casing_context* ctx, case_action flag, bool inbuffer) {
  ctx->flag = flag;
  ctx->inbuffer = inbuffer;
  ctx->inword = false;
  ctx->titlecase_char_table = flag < CASE_CAPITALIZE ? Qnil : uniprop_table("titlecase");
  ctx->specialcase_char_tables[CASE_UP] = flag == CASE_DOWN ? Qnil : uniprop_table("special-uppercase");
  ctx->specialcase_char_tables[CASE_DOWN] = flag == CASE_UP ? Qnil : uniprop_table("special-lowercase");
  ctx->specialcase_char_tables[CASE_CAPITALIZE] = flag < CASE_CAPITALIZE ? Qnil : uniprop_table("special-titlecase");
}

// The result of casing one character: one or more characters.
struct casing_buf {
  std::vector<int64_t> chars;
};

Value prop_at(Value table, int64_t ch) {
  if (!pvecp(table, PVec::CharTable)) return Qnil;
  return funcall_lisp(Q<"get-unicode-property-internal">, {table, make_fixnum(ch)});
}

// case_character_impl: BUF null means "return the cased char".
int64_t case_character_impl(casing_buf* buf, casing_context* ctx, int64_t ch) {
  case_action flag;
  int64_t cased;
  bool was_inword = ctx->inword;
  ctx->inword = case_ch_is_word(ch) && (!ctx->inbuffer || was_inword || !syntax_prefix_flag_p(ch));

  // Normalize flag so it is one of CASE_UP, CASE_DOWN or CASE_CAPITALIZE.
  if (ctx->flag == CASE_CAPITALIZE)
    flag = case_action(ctx->flag - (was_inword ? 1 : 0));
  else if (ctx->flag != CASE_CAPITALIZE_UP)
    flag = ctx->flag;
  else if (!was_inword)
    flag = CASE_CAPITALIZE;
  else {
    cased = ch;
    goto done;
  }

  // Look through the special casing entries.
  if (buf && !nilp(ctx->specialcase_char_tables[flag])) {
    Value prop = prop_at(ctx->specialcase_char_tables[flag], ch);
    if (stringp(prop)) {
      buf->chars = string_to_chars(prop);
      return 1;
    }
  }

  // Handle simple, one-to-one case.
  if (flag == CASE_DOWN) {
    cased = downcase_char(ch);
    ctx->downcase_last = true;
  } else {
    bool cased_is_set = false;
    ctx->downcase_last = false;
    if (!nilp(ctx->titlecase_char_table)) {
      Value prop = prop_at(ctx->titlecase_char_table, ch);
      if (fixnump(prop) && xfixnum(prop) >= 0 && xfixnum(prop) <= 0x3FFFFF) {
        cased = xfixnum(prop);
        cased_is_set = true;
      }
    }
    if (!cased_is_set) cased = upcase_char(ch);
  }

done:
  if (!buf) return cased;
  buf->chars.assign(1, cased);
  return cased != ch;
}

int64_t case_single_character(casing_context* ctx, int64_t ch) { return case_character_impl(nullptr, ctx, ch); }

// case_character: with the final-sigma rule. NEXT is the following char or -1.
bool case_character(casing_buf* buf, casing_context* ctx, int64_t ch, int64_t next) {
  bool was_inword = ctx->inword;
  bool changed = case_character_impl(buf, ctx, ch);
  if (was_inword && ch == GREEK_CAPITAL_LETTER_SIGMA && changed && (next < 0 || !case_ch_is_word(next)))
    buf->chars.assign(1, GREEK_SMALL_LETTER_FINAL_SIGMA);
  return changed;
}

int64_t make_char_multibyte(int64_t c) { return c < 0x80 ? c : c + 0x3FFF00; }
int64_t make_char_unibyte(int64_t c) { return c < 0x80 ? c : (c >= 0x3FFF80 ? c - 0x3FFF00 : c & 0xff); }
bool single_byte_char_p(int64_t c) { return c < 0x100; }

Value do_casify_natnum(casing_context* ctx, Value obj) {
  constexpr int64_t flagbits = (int64_t(1) << 22) | (int64_t(1) << 23) | (int64_t(1) << 24) | (int64_t(1) << 25) |
                               (int64_t(1) << 26) | (int64_t(1) << 27);
  int64_t ch = xfixnum(obj);
  // If the character has higher bits set above the flags, return it unchanged.
  if (!(0 <= ch && ch <= flagbits + 0x3FFFFF)) return obj;
  int64_t flags = ch & flagbits;
  ch = ch & ~flagbits;
  bool multibyte = ch >= 256 || current_buffer()->multibyte;
  if (!multibyte) ch = make_char_multibyte(ch);
  int64_t cased = case_single_character(ctx, ch);
  if (cased == ch) return obj;
  if (!multibyte) cased = make_char_unibyte(cased);
  return make_fixnum(cased | flags);
}

Value do_casify_multibyte_string(casing_context* ctx, Value obj) {
  std::vector<int64_t> src = string_to_chars(obj);
  std::string out;
  out.reserve(src.size() + 8);
  casing_buf buf;
  for (size_t i = 0; i < src.size(); ++i) {
    case_character(&buf, ctx, src[i], i + 1 < src.size() ? src[i + 1] : -1);
    for (int64_t c : buf.chars) append_char(out, c);
  }
  return make_string(out, true);
}

int64_t ascii_casify_character(bool down, int64_t c) {
  Value cased = prop_at(uniprop_table(down ? "lowercase" : "uppercase"), c);
  return fixnump(cased) && xfixnum(cased) >= 0 ? xfixnum(cased) : c;
}

Value do_casify_unibyte_string(casing_context* ctx, Value obj) {
  String* s = xstring(obj);
  std::string bytes(reinterpret_cast<const char*>(s->data), size_t(s->size));
  for (size_t i = 0; i < bytes.size(); ++i) {
    int64_t ch = make_char_multibyte(uint8_t(bytes[i]));
    int64_t cased = case_single_character(ctx, ch);
    if (ch == cased) continue;
    // If down/upcasing changed an ASCII character into a non-ASCII character
    // (this can happen in some locales, like the Turkish "I"), downcase
    // using the ASCII char table.
    if (ch < 0x80 && !single_byte_char_p(cased)) cased = ascii_casify_character(ctx->downcase_last, ch);
    bytes[i] = char(make_char_unibyte(cased));
  }
  return make_string(bytes, false);
}

Value casify_object(case_action flag, Value obj) {
  casing_context ctx;
  prepare_casing_context(&ctx, flag, false);
  if (fixnump(obj) && xfixnum(obj) >= 0) return do_casify_natnum(&ctx, obj);
  if (!stringp(obj)) wrong_type(Q<"char-or-string-p">, obj);
  if (xstring(obj)->size == 0) return obj;
  if (xstring(obj)->multibyte()) return do_casify_multibyte_string(&ctx, obj);
  return do_casify_unibyte_string(&ctx, obj);
}

// casify_region: returns the end of the region after changes.
int64_t casify_region(case_action flag, Value b, Value e) {
  BufferObj* buf = current_buffer();
  int64_t start = position_arg(b), end = position_arg(e);
  if (start > end) std::swap(start, end);
  if (start < buf->begv || end > buf->zv) args_out_of_range(b, e);
  if (start == end) return end;
  casing_context ctx;
  prepare_casing_context(&ctx, flag, true);
  // Compute the new text first; then replace only the changed span so that
  // modification hooks, undo and markers see exactly Emacs's change.
  std::vector<int64_t> src;
  src.reserve(size_t(end - start));
  for (int64_t p = start; p < end; ++p) src.push_back(int64_t(buf->text[size_t(p - 1)]));
  std::vector<int64_t> out;
  out.reserve(src.size());
  int64_t first = -1, last = -1;   // change span in the new text (0-based)
  casing_buf cb;
  if (!buf->multibyte) {
    // Unibyte buffer text holds bytes 0..255 (do_casify_unibyte_region).
    for (size_t i = 0; i < src.size(); ++i) {
      int64_t ch = make_char_multibyte(src[i] & 0xff);
      int64_t cased = case_single_character(&ctx, ch);
      if (cased == ch) { out.push_back(src[i]); continue; }
      int64_t nc = make_char_unibyte(cased);
      if (first < 0) first = int64_t(out.size());
      out.push_back(nc);
      last = int64_t(out.size());
    }
  } else {
    for (size_t i = 0; i < src.size(); ++i) {
      if (!case_character(&cb, &ctx, src[i], i + 1 < src.size() ? src[i + 1] : -1)) {
        out.push_back(src[i]);
        continue;
      }
      if (first < 0) first = int64_t(out.size());
      for (int64_t c : cb.chars) out.push_back(c);
      last = int64_t(out.size());
    }
  }
  int64_t added = int64_t(out.size()) - int64_t(src.size());
  if (first < 0) {
    // casify_region: modify_text and the undo records happen regardless.
    casify_unchanged(buf, start, end);
    return end;
  }
  // The changed span [start+first, start+last) in the new text corresponds
  // to [start+first, start+last-added) in the old.
  int64_t old_from = start + first, old_to = start + last - added;
  std::vector<int64_t> repl(out.begin() + first, out.begin() + last);
  replace_buffer_chars(buf, old_from, old_to, repl, start, end);
  return end + added;
}

Value casify_pnc_region(case_action flag, Value beg, Value end, Value noncontiguous) {
  if (!nilp(noncontiguous)) {
    Value bounds = funcall_lisp(find_symbol_value(Q<"region-extract-function">), {Q<"bounds">});
    GcRoot kb(bounds);
    Value l = bounds;
    for (TailCheck tc(bounds); consp(l); l = XCDR(l), tc.step(l)) {
      if (!consp(XCAR(l))) wrong_type(Qconsp, XCAR(l));
      casify_region(flag, XCAR(XCAR(l)), XCDR(XCAR(l)));
    }
    if (!nilp(l)) wrong_type(Qlistp, bounds);
  } else {
    casify_region(flag, beg, end);
  }
  return Qnil;
}

Value casify_word(case_action flag, Value arg) {
  int64_t n = as<Fixnum>(arg).get();
  BufferObj* b = current_buffer();
  int64_t farend = scan_words(b->pt, n);
  if (farend < 0) farend = n <= 0 ? b->begv : b->zv;
  // casefiddle.c: SET_PT (casify_region (...)), i.e. the end of the region.
  int64_t newpt = casify_region(flag, make_fixnum(b->pt), make_fixnum(farend));
  b->pt = std::clamp(newpt, b->begv, b->zv);
  return Qnil;
}

}  // namespace

EL_INIT(init_casefiddle) {
  defvar_lisp("region-extract-function", Qnil);
  defvar_lisp("case-symbols-as-words", Qnil);
  funcall_lisp(Q<"make-variable-buffer-local">, {Q<"case-symbols-as-words">});

  DEFUN("upcase", (Value obj) -> Value { return casify_object(CASE_UP, obj); });
  DEFUN("downcase", (Value obj) -> Value { return casify_object(CASE_DOWN, obj); });
  DEFUN("capitalize", (Value obj) -> Value { return casify_object(CASE_CAPITALIZE, obj); });
  DEFUN("upcase-initials", (Value obj) -> Value { return casify_object(CASE_CAPITALIZE_UP, obj); });
  DEFUN("upcase-region", (Value b, Value e, Opt<Value> nc) -> Value { return casify_pnc_region(CASE_UP, b, e, nc.value_or(Qnil)); });
  DEFUN("downcase-region", (Value b, Value e, Opt<Value> nc) -> Value { return casify_pnc_region(CASE_DOWN, b, e, nc.value_or(Qnil)); });
  DEFUN("capitalize-region", (Value b, Value e, Opt<Value> nc) -> Value {
    return casify_pnc_region(CASE_CAPITALIZE, b, e, nc.value_or(Qnil));
  });
  DEFUN("upcase-initials-region", (Value b, Value e, Opt<Value> nc) -> Value {
    return casify_pnc_region(CASE_CAPITALIZE_UP, b, e, nc.value_or(Qnil));
  });
  DEFUN("upcase-word", (Value arg) -> Value { return casify_word(CASE_UP, arg); });
  DEFUN("downcase-word", (Value arg) -> Value { return casify_word(CASE_DOWN, arg); });
  DEFUN("capitalize-word", (Value arg) -> Value { return casify_word(CASE_CAPITALIZE, arg); });
}

}  // namespace el
