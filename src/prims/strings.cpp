// strings.cpp — string primitives and `format`.
#include "gc/heap.hpp"
#include <algorithm>
#include <charconv>
#include <cmath>
#include <cstdio>
#include "core/bignum.hpp"
#include "compiler/compiler.hpp"
#include "io/print.hpp"
#include "prims/strings.hpp"
#include "prims/defun.hpp"
#include "prims/tail.hpp"

namespace el {

void wrong_length_signal(Value v);

std::vector<int64_t> string_to_chars(Value v) {
  String* s = xstring(v);
  std::vector<int64_t> out;
  out.reserve(size_t(s->size));
  if (!s->multibyte()) {
    for (int64_t i = 0; i < s->size; ++i) out.push_back(s->data[i]);
    return out;
  }
  for (int64_t b = 0; b < s->size_byte;) {
    int len;
    out.push_back(string_char(s->data + b, &len));
    b += len;
  }
  return out;
}

Value chars_to_string(const std::vector<int64_t>& cs) {
  bool mb = false;
  for (int64_t c : cs) if (c >= 0x80) { mb = true; break; }
  std::string out;
  out.reserve(cs.size());
  if (!mb) { for (int64_t c : cs) out.push_back(char(c)); return make_string(out, false); }
  for (int64_t c : cs) append_char(out, c);
  return make_string(out, true);
}

Value char_to_string(int64_t c) {
  if (c < 0x80) { char ch = char(c); return make_string({&ch, 1}, false); }
  std::string s;
  append_char(s, c);
  return make_string(s, true);
}

uint64_t string_mutations = 0;

// Byte offset of char index. The last places asked for are remembered, a few
// strings' worth: going through a text (or two at once) starts from the
// nearest one, whichever way it goes. A place is good until a collection (the
// string's memory may be another's by then) or a write into a string.
namespace {
struct StringPlace { const String* s = nullptr; int64_t ci = 0, bi = 0; uint64_t stamp = 0; };
StringPlace string_places[8];
unsigned next_place = 0;
uint64_t places_stamp() { return string_mutations + (gc_count << 40); }
}  // namespace

void note_string_position(Value v, int64_t ci, int64_t bi) {
  const String* s = xstring(v);
  const uint64_t now = places_stamp();
  for (StringPlace& p : string_places)
    if (p.s == s) { p = {s, ci, bi, now}; return; }
  string_places[next_place++ % 8] = {s, ci, bi, now};
}

int64_t string_char_to_byte(Value v, int64_t idx) {
  String* s = xstring(v);
  if (!s->multibyte() || s->size == s->size_byte) return idx;
  int64_t ci = 0, bi = 0, away = idx;
  if (s->size - idx < away) { ci = s->size; bi = s->size_byte; away = s->size - idx; }
  const uint64_t now = places_stamp();
  for (const StringPlace& p : string_places)
    if (p.s == s && p.stamp == now && std::abs(p.ci - idx) < away) { ci = p.ci; bi = p.bi; away = std::abs(p.ci - idx); }
  while (ci < idx) { bi += head_len(s->data[bi]); ++ci; }
  while (ci > idx) { do --bi; while ((s->data[bi] & 0xC0) == 0x80); --ci; }
  if (s->size > 64) note_string_position(v, ci, bi);
  return bi;
}

namespace {
/// A string's characters one after another from IDX on (nothing may run or
/// be allocated between two of them).
struct CharCursor {
  const String* s;
  int64_t at;   // a byte offset when multibyte, else an index
  CharCursor(Value v, int64_t idx) : s(xstring(v)), at(string_char_to_byte(v, idx)) {}
  int64_t next() {
    if (!s->multibyte()) return s->data[at++];
    int len;
    const int64_t c = string_char(s->data + at, &len);
    at += len;
    return c;
  }
};
}  // namespace

int64_t string_char_at(Value v, int64_t idx) {
  String* s = xstring(v);
  if (!s->multibyte()) return s->data[idx];
  int64_t b = string_char_to_byte(v, idx);
  int len;
  return string_char(s->data + b, &len);
}

void string_set_char(Value v, int64_t idx, int64_t c) {
  String* s = xstring(v);
  ++string_mutations;
  if (!s->multibyte()) {
    if (c < 0x100 && (c < 0x80 || true) && c < 256) { s->data[idx] = uint8_t(c); return; }
    // Convert to multibyte.
    std::vector<int64_t> cs = string_to_chars(v);
    cs[size_t(idx)] = c;
    std::string out;
    for (int64_t ch : cs) append_char(out, ch < 0x80 ? ch : (ch < 0x100 ? byte8_to_char(int(ch)) : ch));
    free_string_bytes(s->data);
    s->data = static_cast<uint8_t*>(std::malloc(out.size() + 1));
    std::memcpy(s->data, out.data(), out.size() + 1);
    s->size_byte = int64_t(out.size());
    return;
  }
  int64_t b = string_char_to_byte(v, idx);
  int oldlen = head_len(s->data[b]);
  uint8_t buf[5];
  int newlen = char_string(c, buf);
  if (oldlen == newlen) { std::memcpy(s->data + b, buf, size_t(newlen)); return; }
  std::string out(reinterpret_cast<char*>(s->data), size_t(b));
  out.append(reinterpret_cast<char*>(buf), size_t(newlen));
  out.append(reinterpret_cast<char*>(s->data + b + oldlen), size_t(s->size_byte - b - oldlen));
  free_string_bytes(s->data);
  s->data = static_cast<uint8_t*>(std::malloc(out.size() + 1));
  std::memcpy(s->data, out.data(), out.size() + 1);
  s->size_byte = int64_t(out.size());
}

void append_as_multibyte(std::string& out, Value v) {
  String* s = xstring(v);
  if (s->multibyte()) { out.append(s->sv()); return; }
  for (int64_t i = 0; i < s->size; ++i) {
    uint8_t c = s->data[i];
    if (c < 0x80) out.push_back(char(c));
    else append_char(out, byte8_to_char(c));
  }
}

Value build_string(std::string_view bytes, bool multibyte) { return make_string(bytes, multibyte); }
std::string to_std(Value s) { return std::string(xstring(s)->sv()); }


// ---------------------------------------------------------------- concat / substring
static void append_seq_chars(std::string& out, bool& mb, Value x) {
  if (stringp(x)) {
    if (xstring(x)->multibyte()) mb = true;
    return;
  }
  (void)out;
}

// textprop.c add_properties on a fresh interval conses each new property
// onto the front: copying a plist this way reverses its pairs (a repeated
// property keeps its first position with the last value).
Value readd_plist_order(Value pl) {
  Value outp = Qnil;
  for (Value l = pl; consp(l) && consp(XCDR(l)); l = XCDR(XCDR(l))) {
    bool seen = false;
    for (Value m = outp; consp(m) && consp(XCDR(m)); m = XCDR(XCDR(m)))
      if (XCAR(m) == XCAR(l)) { xcons(XCDR(m))->car = XCAR(XCDR(l)); seen = true; break; }
    if (!seen) outp = cons(XCAR(l), cons(XCAR(XCDR(l)), outp));
  }
  return outp;
}

Value Fconcat(Value* args, int64_t n) {
  bool mb = false;
  for (int64_t i = 0; i < n; ++i) {
    Value a = args[i];
    if (stringp(a)) { if (xstring(a)->multibyte()) mb = true; }
    else if (consp(a) || vectorp(a)) {
      auto chk = [&](Value c) {
        if (!fixnump(c) || xfixnum(c) < 0 || xfixnum(c) > MAX_CHAR) wrong_type(Qcharacterp, c);
        // fns.c concat_to_string: raw-byte chars don't force a multibyte result.
        if (xfixnum(c) >= 0x80 && !char_byte8_p(xfixnum(c))) mb = true;
      };
      if (consp(a)) {
        Value l = a;
        for (TailCheck tc(a); consp(l); l = XCDR(l), tc.step(l)) chk(XCAR(l));
        if (!nilp(l)) wrong_type(Qlistp, l);   // CHECK_LIST_END (tail, tail)
      } else for (uint64_t k = 0; k < xvector(a)->size; ++k) chk(xvector(a)->items()[k]);
    } else if (!nilp(a)) wrong_type(Qsequencep, a);
  }
  std::string out;
  Value props = Qnil;
  int64_t charpos = 0;
  for (int64_t i = 0; i < n; ++i) {
    Value a = args[i];
    if (stringp(a)) {
      String* s = xstring(a);
      if (!nilp(s->plist)) {
        // Shift text properties: plist is (START END PLIST ...)
        for (Value l = s->plist; consp(l); l = XCDR(XCDR(XCDR(l))))
          props = cons(list3(make_fixnum(xfixnum(XCAR(l)) + charpos),
                             make_fixnum(xfixnum(XCAR(XCDR(l))) + charpos), XCAR(XCDR(XCDR(l)))), props);
      }
      if (mb) append_as_multibyte(out, a);
      else out.append(s->sv());
      charpos += s->size;
    } else {
      auto put = [&](Value c) {
        if (mb) append_char(out, xfixnum(c));
        else out.push_back(char(char_byte8_p(xfixnum(c)) ? char_to_byte8(xfixnum(c)) : xfixnum(c)));
        ++charpos;
      };
      if (consp(a)) for (Value l = a; consp(l); l = XCDR(l)) put(XCAR(l));
      else if (vectorp(a)) for (uint64_t k = 0; k < xvector(a)->size; ++k) put(xvector(a)->items()[k]);
    }
  }
  Value r = make_string(out, mb);
  if (!nilp(props)) {
    // fns.c concat copies properties with add_text_properties_from_list:
    // each interval's plist is added to a fresh interval, which conses the
    // pairs in reverse order. Reproduce that order exactly.
    auto reversed_pairs = [](Value pl) { return readd_plist_order(pl); };
    Value flat = Qnil;
    for (Value l = props; consp(l); l = XCDR(l)) {
      Value e = XCAR(l);
      Value pl = reversed_pairs(XCAR(XCDR(XCDR(e))));
      if (nilp(pl)) continue;
      flat = cons(XCAR(e), cons(XCAR(XCDR(e)), cons(pl, flat)));
    }
    xstring(r)->plist = flat;
  }
  return r;
}

static int64_t clip_index(Value seq, Value idx, int64_t len, int64_t dflt) {
  if (nilp(idx)) return dflt;
  if (!fixnump(idx)) wrong_type(Qintegerp, idx);
  int64_t i = xfixnum(idx);
  if (i < 0) i += len;
  return i;
}

Value Fsubstring(Value s, Value from, Value to) {
  int64_t len;
  if (stringp(s)) len = xstring(s)->size;
  else if (vectorp(s)) len = int64_t(xvector(s)->size);
  else wrong_type(Qarrayp, s);
  int64_t a = clip_index(s, from, len, 0), b = clip_index(s, to, len, len);
  if (a < 0 || b > len || a > b) xsignal3(Qargs_out_of_range, s, from.bits ? from : Qnil, to);
  if (vectorp(s)) {
    Value v = make_vector(b - a, Qnil);
    for (int64_t i = a; i < b; ++i) xvector(v)->items()[i - a] = xvector(s)->items()[i];
    return v;
  }
  String* str = xstring(s);
  int64_t ba = string_char_to_byte(s, a), bb = string_char_to_byte(s, b);
  Value r = make_string({reinterpret_cast<char*>(str->data) + ba, size_t(bb - ba)}, str->multibyte());
  if (!nilp(str->plist)) {
    // Keep the intervals in ascending order (text-property-any and friends
    // walk them in order, as with an interval tree).
    Value out = Qnil, tail = Qnil;
    for (Value l = str->plist; consp(l); l = XCDR(XCDR(XCDR(l)))) {
      int64_t st = xfixnum(XCAR(l)), en = xfixnum(XCAR(XCDR(l)));
      st = std::max(st, a); en = std::min(en, b);
      if (st < en) {
        // fns.c substring copies properties with add_text_properties,
        // which conses each interval's pairs in reverse order.
        extern Value readd_plist_order(Value pl);
        Value last = cons(readd_plist_order(XCAR(XCDR(XCDR(l)))), Qnil);
        Value seg = cons(make_fixnum(st - a), cons(make_fixnum(en - a), last));
        if (nilp(tail)) out = seg; else xcons(tail)->cdr = seg;
        tail = last;
      }
    }
    xstring(r)->plist = out;
  }
  return r;
}

// ---------------------------------------------------------------- format
static void pad_field(std::string& out, const std::string& body, int64_t body_chars, int64_t width, bool minus,
                      bool zero) {
  int64_t pad = width - body_chars;
  if (pad <= 0) { out += body; return; }
  if (minus) { out += body; out.append(size_t(pad), ' '); return; }
  if (zero) {
    size_t signpos = (!body.empty() && (body[0] == '-' || body[0] == '+' || body[0] == ' ')) ? 1 : 0;
    out += body.substr(0, signpos);
    out.append(size_t(pad), '0');
    out += body.substr(signpos);
    return;
  }
  out.append(size_t(pad), ' ');
  out += body;
}

Value Fformat(Value* args, int64_t n, bool message) {
  if (n < 1) xsignal2(Qwrong_number_of_arguments, intern("format"), make_fixnum(n));
  Value fmt = args[0];
  check_string(fmt);
  String* fs = xstring(fmt);
  std::vector<int64_t> fc = string_to_chars(fmt);
  std::string out;
  bool mb = fs->multibyte();
  int64_t argi = 1;
  int64_t out_chars = 0;
  // Text-property bookkeeping (Emacs's info[] in styled_format): output
  // char positions for format-string positions, and argument string spans.
  bool fmt_props = !nilp(fs->plist);
  bool want_props = fmt_props;
  std::vector<int64_t> pos_start, pos_end;
  struct ArgSpan { int64_t off; Value s; int64_t rpad; };
  std::vector<ArgSpan> arg_spans;
  auto mark = [&](size_t from, size_t to, int64_t s, int64_t e) {
    if (!fmt_props) return;
    if (pos_start.size() < to + 1) { pos_start.resize(to + 1, -1); pos_end.resize(to + 1, -1); }
    for (size_t k = from; k <= to; ++k) { pos_start[k] = s; pos_end[k] = e; }
  };
  auto emit_str = [&](Value s) {
    if (xstring(s)->multibyte() && !mb) {
      // Convert existing output to multibyte (it is ASCII or raw bytes).
      std::string conv;
      for (unsigned char c : out) {
        if (c < 0x80) conv.push_back(char(c));
        else append_char(conv, byte8_to_char(c));
      }
      out.swap(conv);
      mb = true;
    }
    if (mb) append_as_multibyte(out, s);
    else out.append(xstring(s)->sv());
    out_chars += xstring(s)->size;
  };
  for (size_t i = 0; i < fc.size(); ++i) {
    size_t spec_begin = i;
    int64_t chars_before = out_chars;
    struct Mark { decltype(mark)& m; size_t& i; size_t b; int64_t& oc; int64_t cb;
      ~Mark() { m(b, i, cb, oc); } } mk{mark, i, spec_begin, out_chars, chars_before};
    int64_t c = fc[i];
    if (message && (c == '`' || c == '\'')) {
      // text-quoting-style `curve' (the default): ` → ‘ and ' → ’
      Value style = find_symbol_value(Q<"text-quoting-style">);
      if (nilp(style) || style == Qunbound || style == Q<"curve">) {
        std::string q;
        append_char(q, c == '`' ? 0x2018 : 0x2019);
        emit_str(make_string(q, true));
        continue;
      }
      if (style == Q<"straight"> && c == '`') c = '\'';
    }
    if (c != '%') {
      if (mb) append_char(out, c);
      else out.push_back(char(c));
      ++out_chars;
      continue;
    }
    ++i;
    if (i >= fc.size()) error("Format string ends in middle of format specifier");
    // %N$
    size_t save = i;
    int64_t field = 0;
    while (i < fc.size() && fc[i] >= '0' && fc[i] <= '9') field = field * 10 + (fc[i++] - '0');
    if (i < fc.size() && fc[i] == '$' && field > 0) { argi = field; ++i; }
    else i = save;
    bool minus = false, plus = false, space = false, zero = false, sharp = false;
    for (; i < fc.size(); ++i) {
      if (fc[i] == '-') minus = true;
      else if (fc[i] == '+') plus = true;
      else if (fc[i] == ' ') space = true;
      else if (fc[i] == '0') zero = true;
      else if (fc[i] == '#') sharp = true;
      else break;
    }
    int64_t width = 0;
    while (i < fc.size() && fc[i] >= '0' && fc[i] <= '9') width = width * 10 + (fc[i++] - '0');
    int64_t prec = -1;
    if (i < fc.size() && fc[i] == '.') {
      ++i;
      prec = 0;
      while (i < fc.size() && fc[i] >= '0' && fc[i] <= '9') prec = prec * 10 + (fc[i++] - '0');
    }
    if (i >= fc.size()) error("Format string ends in middle of format specifier");
    int64_t conv = fc[i];
    if (conv == '%') {
      out.push_back('%');
      ++out_chars;
      continue;
    }
    if (argi >= n) error("Not enough arguments for format string");
    Value arg = args[argi++];
    std::string body;
    switch (conv) {
      case 's':
      case 'S': {
        // editfns.c styled_format: %s of a symbol is its name, unaffected by
        // print-gensym. SYMBOLP covers a symbol with position when
        // symbols-with-pos-enabled (no printing, so print-circle numbering
        // is left alone).
        if (conv == 's') arg = maybe_bare_symbol(arg);
        Value s = (conv == 's' && stringp(arg)) ? arg
                  : (conv == 's' && symbolp(arg)) ? xsymbol(arg)->name
                                                    : prin1_to_string(arg, conv == 's');
        if (prec >= 0 && prec < xstring(s)->size) s = Fsubstring(s, make_fixnum(0), make_fixnum(prec));
        int64_t w = xstring(s)->size;
        if (width > w && !minus) { out.append(size_t(width - w), ' '); out_chars += width - w; }
        int64_t rpad = width > w && minus ? width - w : 0;
        if (!nilp(xstring(s)->plist)) { want_props = true; arg_spans.push_back({out_chars, s, rpad}); }
        emit_str(s);
        if (rpad) { out.append(size_t(rpad), ' '); out_chars += rpad; }
        continue;
      }
      case 'c': {
        if (!fixnump(arg)) wrong_type(Qcharacterp, arg);
        Value s = char_to_string(xfixnum(arg));
        if (width > 1 && !minus) out.append(size_t(width - 1), ' '), out_chars += width - 1;
        emit_str(s);
        if (width > 1 && minus) out.append(size_t(width - 1), ' '), out_chars += width - 1;
        continue;
      }
      case 'd':
      case 'i':
      case 'o':
      case 'b':
      case 'B':
      case 'x':
      case 'X': {
        extern bool markerp(Value);
        extern Value marker_position_value(Value);
        if (markerp(arg)) arg = marker_position_value(arg);
        if (floatp(arg)) arg = double_to_integer(xfloat(arg));
        if (!integerp(arg)) error("Format specifier doesn’t match argument type");
        int base = conv == 'o' ? 8 : (conv == 'x' || conv == 'X') ? 16 : (conv == 'b' || conv == 'B') ? 2 : 10;
        std::string digits;
        bool neg, is_zero, big = !fixnump(arg);
        if (fixnump(arg)) {
          int64_t v = xfixnum(arg);
          neg = v < 0;
          is_zero = v == 0;
          uint64_t u = neg ? uint64_t(-v) : uint64_t(v);
          if (base == 2) {
            do { digits.insert(digits.begin(), char('0' + (u & 1))); u >>= 1; } while (u);
          } else {
            char buf[32];
            snprintf(buf, sizeof buf, base == 8 ? "%llo" : base == 16 ? "%llx" : "%llu", (unsigned long long)u);
            digits = buf;
          }
        } else {
          is_zero = false;
          neg = mpz_sgn(xbignum(arg)->z) < 0;
          mpz_t a;
          mpz_init(a);
          mpz_abs(a, xbignum(arg)->z);
          char* s = mpz_get_str(nullptr, base, a);
          digits = s;
          std::free(s);
          mpz_clear(a);
        }
        if (conv == 'X') for (char& ch : digits) ch = char(std::toupper(ch));
        // C semantics: precision is a minimum digit count (zero with .0
        // prints no digits); for bignums Emacs counts the minus sign too.
        if (prec == 0 && is_zero) digits.clear();
        int64_t want = prec - (big && neg ? 1 : 0);
        if (prec >= 0 && int64_t(digits.size()) < want) digits.insert(0, size_t(want - int64_t(digits.size())), '0');
        std::string prefix = neg ? "-" : plus ? "+" : space ? " " : "";
        if (sharp && base != 10 && !is_zero)
          prefix += base == 8 ? "0" : base == 2 ? (conv == 'B' ? "0B" : "0b") : conv == 'X' ? "0X" : "0x";
        int64_t before = int64_t(out.size());
        int64_t len = int64_t(prefix.size() + digits.size());
        if (zero && !minus && prec < 0 && width > len) {
          out += prefix;
          out.append(size_t(width - len), '0');
          out += digits;
        } else {
          pad_field(out, prefix + digits, len, width, minus, false);
        }
        out_chars += int64_t(out.size()) - before;
        continue;
      }
      case 'e':
      case 'f':
      case 'g': {
        extern bool markerp(Value);
        if (!numberp(arg)) error("Format specifier doesn’t match argument type");
        double d = fixnump(arg) ? double(xfixnum(arg)) : floatp(arg) ? xfloat(arg) : integer_to_double(arg);
        char spec[16], buf[512];
        snprintf(spec, sizeof spec, "%%%s%s%s%s.*%c", plus ? "+" : "", space ? " " : "", sharp ? "#" : "", "",
                 char(conv));
        if (std::isnan(d)) body = std::signbit(d) ? "-nan" : (plus ? "+nan" : "nan");
        else if (std::isinf(d)) body = d < 0 ? "-inf" : (plus ? "+inf" : "inf");
        else {
          snprintf(buf, sizeof buf, spec, int(prec < 0 ? 6 : prec), d);
          body = buf;
        }
        break;
      }
      default: error("Invalid format operation %%%c", char(conv));
    }
    int64_t before = int64_t(out.size());
    pad_field(out, body, int64_t(body.size()), width, minus, zero && !minus && conv != 's');
    out_chars += int64_t(out.size()) - before;
  }
  (void)message;
  Value result = make_string(out, mb);
  if (!want_props) return result;
  GcRoot keep(result);
  mark(fc.size(), fc.size(), out_chars, out_chars);
  auto add = [&](int64_t s, int64_t e, Value plist) {
    if (s < e && !nilp(plist))
      funcall_lisp(Q<"add-text-properties">, {make_fixnum(s), make_fixnum(e), plist, result});
  };
  for (Value l = fs->plist; consp(l); l = XCDR(XCDR(XCDR(l)))) {
    int64_t s = xfixnum(XCAR(l)), e = xfixnum(XCAR(XCDR(l)));
    if (s < 0 || e > int64_t(fc.size()) || s >= e) continue;
    add(pos_start[size_t(s)], pos_end[size_t(e - 1)], XCAR(XCDR(XCDR(l))));
  }
  // A range ending at the end of the argument also covers its right padding.
  for (auto& [off, s, rpad] : arg_spans)
    for (Value l = xstring(s)->plist; consp(l); l = XCDR(XCDR(XCDR(l)))) {
      int64_t e = xfixnum(XCAR(XCDR(l)));
      add(off + xfixnum(XCAR(l)), off + e + (e == xstring(s)->size ? rpad : 0), XCAR(XCDR(XCDR(l))));
    }
  return result;
}

// ---------------------------------------------------------------- primitives
// By their characters' codes. The bytes of internal multibyte text are in the
// same order as its characters, all but the raw bytes (led by C0 and C1), so
// two strings are compared where they lie; only what has those, or one kind
// of string against the other beyond ASCII, is taken apart.
int compare_strings(Value a, Value b) {
  {
    const std::string_view s = xstring(a)->sv(), t = xstring(b)->sv();
    const size_t n = std::min(s.size(), t.size());
    size_t i = 0;
    unsigned char high = 0;
    while (i < n && s[i] == t[i]) high |= static_cast<unsigned char>(s[i++]);
    const bool multi = xstring(a)->multibyte();
    if (multi == xstring(b)->multibyte() || high < 0x80) {
      if (i == n) return s.size() < t.size() ? -1 : s.size() > t.size() ? 1 : 0;
      const auto x = static_cast<unsigned char>(s[i]), y = static_cast<unsigned char>(t[i]);
      if ((x < 0x80 && y < 0x80) || (multi == xstring(b)->multibyte() && x != 0xC0 && x != 0xC1 && y != 0xC0 && y != 0xC1))
        return x < y ? -1 : 1;
    }
  }
  std::vector<int64_t> x = string_to_chars(a), y = string_to_chars(b);
  size_t n = std::min(x.size(), y.size());
  for (size_t i = 0; i < n; ++i)
    if (x[i] != y[i]) return x[i] < y[i] ? -1 : 1;
  return x.size() < y.size() ? -1 : x.size() > y.size() ? 1 : 0;
}

static Value string_or_symbol(Value v) {
  if (symbolp(v)) return xsymbol(v)->name;
  check_string(v);
  return v;
}

EL_INIT(init_strings) {
  DEFUN("char-equal", (Char a, Char b) -> bool {
    if (a.get() == b.get()) return true;
    Value cfs = find_symbol_value(Q<"case-fold-search">);
    if (nilp(cfs) || cfs == Qunbound) return false;
    return downcase_char(a.get()) == downcase_char(b.get());
  });
  DEFUN("concat", (Rest r) -> Value { return Fconcat(r.p, r.n); });
  DEFUN("substring", (Value s, Opt<Value> a, Opt<Value> b) -> Value {
    return Fsubstring(s, a.value_or(Qnil), b.value_or(Qnil));
  });
  DEFUN("substring-no-properties", (Value s, Opt<Value> a, Opt<Value> b) -> Value {
    Value r = Fsubstring(s, a.value_or(Qnil), b.value_or(Qnil));
    if (stringp(r)) {
      if (r == s) r = make_string(xstring(s)->sv(), xstring(s)->multibyte());
      xstring(r)->plist = Qnil;
    }
    return r;
  });
  DEFUN("format", (Rest r) -> Value { return Fformat(r.p, r.n, false); });
  DEFUN("format-message", (Rest r) -> Value { return Fformat(r.p, r.n, true); });
  DEFUN("string-equal", (Value a, Value b) -> bool {
    a = string_or_symbol(a);
    b = string_or_symbol(b);
    return equal(a, b) || (xstring(a)->size == xstring(b)->size && compare_strings(a, b) == 0);
  });
  DEFALIAS("string=", "string-equal");
  DEFUN("string-lessp", (Value a, Value b) -> bool { return compare_strings(string_or_symbol(a), string_or_symbol(b)) < 0; });
  DEFALIAS("string<", "string-lessp");
  DEFUN("string-greaterp", (Value a, Value b) -> bool { return compare_strings(string_or_symbol(a), string_or_symbol(b)) > 0; });
  DEFALIAS("string>", "string-greaterp");
  DEFUN("string-version-lessp", (Value a, Value b) -> bool {
    std::vector<int64_t> x = string_to_chars(string_or_symbol(a)), y = string_to_chars(string_or_symbol(b));
    size_t i = 0, j = 0;
    while (i < x.size() && j < y.size()) {
      if (x[i] >= '0' && x[i] <= '9' && y[j] >= '0' && y[j] <= '9') {
        size_t i2 = i, j2 = j;
        while (i2 < x.size() && x[i2] >= '0' && x[i2] <= '9') ++i2;
        while (j2 < y.size() && y[j2] >= '0' && y[j2] <= '9') ++j2;
        // Compare numerically.
        size_t si = i, sj = j;
        while (si < i2 && x[si] == '0') ++si;
        while (sj < j2 && y[sj] == '0') ++sj;
        if (i2 - si != j2 - sj) return i2 - si < j2 - sj;
        for (; si < i2; ++si, ++sj) if (x[si] != y[sj]) return x[si] < y[sj];
        i = i2; j = j2;
        continue;
      }
      if (x[i] != y[j]) return x[i] < y[j];
      ++i; ++j;
    }
    return x.size() - i < y.size() - j;
  });
  DEFUN("string-prefix-p", (Str p, Str s, Opt<Value> ic) -> bool {
    if (p->size > s->size) return false;
    CharCursor a(p.value(), 0), b(s.value(), 0);
    for (int64_t i = 0; i < p->size; ++i) {
      int64_t x = a.next(), y = b.next();
      if (ic) { x = downcase_char(x); y = downcase_char(y); }
      if (x != y) return false;
    }
    return true;
  });
  DEFUN("compare-strings", (Str a, Value s1, Value e1, Str b, Value s2, Value e2, Opt<Value> ic) -> Value {
    const int64_t xn = a->size, yn = b->size;
    // fns.c: too-large positive ends are clamped, then validate_subarray.
    if (fixnump(e1) && xn < xfixnum(e1)) e1 = make_fixnum(xn);
    if (fixnump(e2) && yn < xfixnum(e2)) e2 = make_fixnum(yn);
    auto validate = [](Value arr, Value from, Value to, int64_t size, int64_t* f, int64_t* t) {
      if (fixnump(from)) { *f = xfixnum(from); if (*f < 0) *f += size; }
      else if (nilp(from)) *f = 0;
      else wrong_type(Qintegerp, from);
      if (fixnump(to)) { *t = xfixnum(to); if (*t < 0) *t += size; }
      else if (nilp(to)) *t = size;
      else wrong_type(Qintegerp, to);
      if (!(0 <= *f && *f <= *t && *t <= size)) xsignal3(Qargs_out_of_range, arr, from, to);
    };
    int64_t a0, a1, b0, b1;
    validate(a.value(), s1, e1, xn, &a0, &a1);
    validate(b.value(), s2, e2, yn, &b0, &b1);
    bool fold = ic && !nilp(*ic);
    int64_t i = a0, j = b0;
    // As multibyte: a unibyte string's bytes >= 0x80 are raw bytes. Only what is
    // compared is decoded, so a look at a long text's beginning stays cheap.
    CharCursor x(a.value(), a0), y(b.value(), b0);
    const auto raw = [](const String* s, int64_t c) { return !s->multibyte() && c >= 0x80 ? c + 0x3FFF00 : c; };
    while (i < a1 && j < b1) {
      int64_t p = raw(a.operator->(), x.next()), q = raw(b.operator->(), y.next());
      ++i; ++j;
      if (p == q) continue;
      if (fold) { p = upcase_char(p); q = upcase_char(q); }
      if (p == q) continue;
      return make_fixnum(p < q ? -(i - a0) : (i - a0));
    }
    if (i < a1) return make_fixnum(i - a0 + 1);
    if (j < b1) return make_fixnum(-(i - a0 + 1));
    return Qt;
  });
  DEFUN("string-distance", (Str a, Str b, Opt<Value> bytecomp) -> int64_t {
    // fns.c: compare bytes when asked, or when both strings are unibyte.
    bool bytes = (bytecomp && !nilp(*bytecomp)) || (!a->multibyte() && !b->multibyte());
    std::vector<int64_t> x, y;
    if (bytes) {
      for (int64_t k = 0; k < a->nbytes(); ++k) x.push_back(a->data[k]);
      for (int64_t k = 0; k < b->nbytes(); ++k) y.push_back(b->data[k]);
    } else {
      x = string_to_chars(a.value());
      y = string_to_chars(b.value());
      if (!a->multibyte()) for (int64_t& c : x) if (c >= 0x80) c += 0x3FFF00;
      if (!b->multibyte()) for (int64_t& c : y) if (c >= 0x80) c += 0x3FFF00;
    }
    std::vector<int64_t> prev(y.size() + 1), cur(y.size() + 1);
    for (size_t j = 0; j <= y.size(); ++j) prev[j] = int64_t(j);
    for (size_t i = 1; i <= x.size(); ++i) {
      cur[0] = int64_t(i);
      for (size_t j = 1; j <= y.size(); ++j)
        cur[j] = std::min({prev[j] + 1, cur[j - 1] + 1, prev[j - 1] + int64_t(x[i - 1] != y[j - 1])});
      std::swap(prev, cur);
    }
    return prev[y.size()];
  });
  DEFUN("string-bytes", (Str s) -> int64_t { return s->nbytes(); });
  DEFUN("multibyte-string-p", (Value s) -> bool { return stringp(s) && xstring(s)->multibyte(); });
  DEFUN("string-to-multibyte", (Str s) -> Value {
    if (s->multibyte()) return s.value();
    std::string out;
    append_as_multibyte(out, s.value());
    return make_string(out, true);
  });
  DEFUN("string-to-unibyte", (Str s) -> Value {
    if (!s->multibyte()) return s.value();
    std::string out;
    for (int64_t c : string_to_chars(s.value())) {
      if (c < 0x80) out.push_back(char(c));
      else if (char_byte8_p(c)) out.push_back(char(char_to_byte8(c)));
      else error("Cannot convert character to unibyte");
    }
    return make_string(out, false);
  });
  DEFUN("string-as-unibyte", (Str s) -> Value { return make_string(s->sv(), false); });
  DEFUN("string-as-multibyte", (Str s) -> Value {
    if (s->multibyte()) return s.value();
    bool na;
    std::string m = bytes_to_multibyte(s->sv(), &na);
    return make_string(m, true);
  });
  DEFUN("string-make-unibyte", (Str s) -> Value {
    if (!s->multibyte()) return s.value();
    std::string out;
    for (int64_t c : string_to_chars(s.value())) out.push_back(char(char_byte8_p(c) ? char_to_byte8(c) : c & 0xFF));
    return make_string(out, false);
  });
  DEFUN("string-make-multibyte", (Str s) -> Value {
    if (s->multibyte()) return s.value();
    std::string out;
    for (int64_t i = 0; i < s->size; ++i) append_char(out, s->data[i]);
    return make_string(out, true);
  });
  DEFUN("unibyte-char-to-multibyte", (Char c) -> int64_t { return c.get() >= 0x80 && c.get() < 0x100 ? byte8_to_char(int(c.get())) : c.get(); });
  DEFUN("multibyte-char-to-unibyte", (Char c) -> int64_t {
    // character.c: a char < 256 may be a byte from a unibyte buffer.
    if (c.get() < 256) return c.get();
    if (char_byte8_p(c.get())) return char_to_byte8(c.get());
    return -1;
  });
  DEFUN("char-to-string", (Char c) -> Value { return char_to_string(c.get()); });
  DEFUN("string-to-char", (Str s) -> int64_t { return s->size ? string_char_at(s.value(), 0) : 0; });
  DEFUN("string", (Rest r) -> Value {
    std::vector<int64_t> cs;
    for (Value c : r) cs.push_back(as<Character>(c).get());
    return chars_to_string(cs);
  });
  DEFUN("unibyte-string", (Rest r) -> Value {
    std::string s;
    for (Value c : r) {
      if (!fixnump(c) || xfixnum(c) < 0 || xfixnum(c) > 255) args_out_of_range(c, make_fixnum(255));
      s.push_back(char(xfixnum(c)));
    }
    return make_string(s, false);
  });
  DEFUN("make-string", (Nat n, Char c, Opt<Value> mb) -> Value {
    if (c.get() < 0x80 && !mb) return make_string(std::string(size_t(n.get()), char(c.get())), false);
    std::string one;
    append_char(one, c.get());
    std::string s;
    s.reserve(one.size() * size_t(n.get()));
    for (int64_t i = 0; i < n.get(); ++i) s += one;
    return make_string(s, true);
  });
  DEFUN("string-to-number", (Str s, Opt<Value> base) -> Value {
    extern Value parse_number(std::string_view s, int base, bool lax);
    int b = base ? int(xfixnum(*base)) : 10;
    std::string_view v = s->sv();
    size_t i = 0;
    while (i < v.size() && (v[i] == ' ' || v[i] == '\t' || v[i] == '\n' || v[i] == '\r' || v[i] == '\f')) ++i;
    return parse_number(v.substr(i), b, true);
  });
  DEFUN("number-to-string", (Num n) -> Value {
    // data.c: fixnums and floats format directly (no print variables apply).
    Value v = n.value();
    if (fixnump(v)) {
      char buf[24];
      auto r = std::to_chars(buf, buf + sizeof buf, xfixnum(v));
      return make_string(std::string_view(buf, size_t(r.ptr - buf)), false);
    }
    if (floatp(v)) {
      extern std::string float_to_string(double);
      return make_string(float_to_string(xfloat(v)), false);
    }
    return prin1_to_string(v, false);
  });
  DEFUN("string-search", (Str needle, Str hay, Opt<Value> start) -> Value {
    int64_t st = start ? as<Fixnum>(*start).get() : 0;
    if (st < 0 || st > hay->size) args_out_of_range(hay, *start);
    // The same kind of text on both sides (or plain ASCII, which is the same in
    // either): the bytes are searched, from where START is. Decoding the whole
    // of HAY for each call made a scan of a long text quadratic.
    const auto ascii = [](String* s) { return s->multibyte() && s->size == s->size_byte; };
    if (needle->multibyte() == hay->multibyte() || ascii(xstring(needle.value())) ||
        (!needle->multibyte() && std::none_of(needle->sv().begin(), needle->sv().end(), [](char c) { return uint8_t(c) >= 0x80; }))) {
      const int64_t from = string_char_to_byte(hay.value(), st);
      const std::string_view text = hay->sv(), what = needle->sv();
      const size_t at = text.find(what, size_t(from));
      if (at == std::string_view::npos) return Qnil;
      if (!hay->multibyte() || hay->size == hay->size_byte) return make_fixnum(int64_t(at));
      int64_t ci = st;
      for (size_t i = size_t(from); i < at; ++i) ci += (uint8_t(text[i]) & 0xC0) != 0x80;
      note_string_position(hay.value(), ci, int64_t(at));
      return make_fixnum(ci);
    }
    std::vector<int64_t> n = string_to_chars(needle), h = string_to_chars(hay);
    // fns.c: a unibyte string's bytes >= 0x80 are raw bytes ("\377" does not
    // match "ÿ" in a multibyte string).
    if (needle->multibyte() != hay->multibyte()) {
      if (!needle->multibyte()) for (int64_t& c : n) if (c >= 0x80) c += 0x3FFF00;
      if (!hay->multibyte()) for (int64_t& c : h) if (c >= 0x80) c += 0x3FFF00;
    }
    auto it = std::search(h.begin() + st, h.end(), n.begin(), n.end());
    if (it == h.end() && !n.empty()) return Qnil;
    return make_fixnum(int64_t(it - h.begin()));
  });
  DEFUN("clear-string", (Str s) -> Value {
    ++string_mutations;
    std::memset(s->data, 0, size_t(s->nbytes()));
    return Qnil;
  });
  DEFUN("string-replace", (Str from, Str to, Str in) -> Value {
    if (from->size == 0) wrong_length_signal(from.value());
    std::string f, t, s;
    append_as_multibyte(f, from.value());
    append_as_multibyte(t, to.value());
    append_as_multibyte(s, in.value());
    std::string out;
    size_t pos = 0;
    for (;;) {
      size_t p = s.find(f, pos);
      if (p == std::string::npos) { out.append(s, pos); break; }
      out.append(s, pos, p - pos);
      out += t;
      pos = p + f.size();
    }
    bool mb = from->multibyte() || to->multibyte() || in->multibyte();
    if (!mb) return make_string(out, false);
    return make_string(out, true);
  });
}

void wrong_length_signal(Value v) { xsignal1(Qwrong_length_argument, v); }

}  // namespace el
