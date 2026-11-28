// io/reader.cpp — the Lisp reader.
#include <cmath>
#include <vector>
#include "compiler/compiler.hpp"
#include "core/bignum.hpp"
#include "core/chars.hpp"
#include "io/reader.hpp"
#include "prims/defun.hpp"
#include "prims/strings.hpp"

namespace el {

Value make_hash_table_from_read(Value plist);   // prims/hash.cpp
Value make_bool_vector_from_bytes(int64_t n, std::string_view bits);
Value make_char_table_from_vector(Value v, bool sub);

constexpr int64_t CHAR_ALT = 0x0400000, CHAR_SUPER = 0x0800000, CHAR_HYPER = 0x1000000,
                  CHAR_SHIFT = 0x2000000, CHAR_CTL = 0x4000000, CHAR_META = 0x8000000;
constexpr int64_t CHAR_MODIFIER_MASK = CHAR_ALT | CHAR_SUPER | CHAR_HYPER | CHAR_SHIFT | CHAR_CTL | CHAR_META;

// ------------------------------------------------------------ numbers
static int digit_value(int c, int base) {
  int d = c >= '0' && c <= '9' ? c - '0' : c >= 'a' && c <= 'z' ? c - 'a' + 10 : c >= 'A' && c <= 'Z' ? c - 'A' + 10 : 99;
  return d < base ? d : -1;
}

static Value make_int_from_digits(std::string_view digits, int base, bool neg) {
  if (digits.size() <= 15 || (base <= 10 && digits.size() <= 17)) {
    int64_t v = 0;
    for (char c : digits) v = v * base + digit_value(c, base);
    return make_integer(neg ? -v : v);
  }
  std::string tmp(digits);
  mpz_t z;
  mpz_init_set_str(z, tmp.c_str(), base);
  if (neg) mpz_neg(z, z);
  Value r = make_bignum_from_mpz(z);
  mpz_clear(z);
  return r;
}

// Parse a number. lax=false: the whole string must be a number (reader);
// returns nil if it isn't. lax=true: longest numeric prefix, 0 if none.
Value parse_number(std::string_view s, int base, bool lax) {
  size_t i = 0, n = s.size();
  bool neg = false;
  if (i < n && (s[i] == '+' || s[i] == '-')) { neg = s[i] == '-'; ++i; }
  size_t int_start = i;
  if (base == 10) {
    while (i < n && s[i] >= '0' && s[i] <= '9') ++i;
    size_t int_end = i;
    bool has_int = int_end > int_start;
    bool dot = false, frac = false, expo = false;
    size_t frac_end = i;
    if (i < n && s[i] == '.') {
      dot = true;
      ++i;
      while (i < n && s[i] >= '0' && s[i] <= '9') ++i;
      frac = i > int_end + 1;
      frac_end = i;
    }
    size_t exp_end = i;
    if ((has_int || frac) && i < n && (s[i] == 'e' || s[i] == 'E')) {
      size_t j = i + 1;
      if (j < n && (s[j] == '+' || s[j] == '-')) ++j;
      size_t ds = j;
      while (j < n && s[j] >= '0' && s[j] <= '9') ++j;
      if (j > ds) { expo = true; exp_end = j; }
      else if (s.substr(i + 1).starts_with("+INF") || s.substr(i + 1).starts_with("+NaN")) {
        // 1.0e+INF, 0.0e+NaN
        bool inf = s[i + 2] == 'I';
        size_t end = i + 5;
        if (!lax && end != n) return Qnil;
        double mant = std::strtod(std::string(s.substr(0, i)).c_str(), nullptr);
        if (inf) return make_float(neg ? -INFINITY : INFINITY);
        double nan = std::nan("");
        (void)mant;
        return make_float(neg ? -nan : nan);
      }
    }
    if (expo) i = exp_end;
    else if (dot) i = frac_end;
    bool is_float = frac || expo;
    if (!has_int && !frac) {
      if (lax) return make_fixnum(0);
      return Qnil;
    }
    if (!lax && i != n) return Qnil;
    if (is_float) {
      double d = std::strtod(std::string(s.substr(0, i)).c_str(), nullptr);
      return make_float(d);
    }
    if (!has_int) return lax ? make_fixnum(0) : Qnil;
    return make_int_from_digits(s.substr(int_start, int_end - int_start), 10, neg);
  }
  while (i < n && digit_value((unsigned char)s[i], base) >= 0) ++i;
  if (i == int_start) return lax ? make_fixnum(0) : Qnil;
  if (!lax && i != n) return Qnil;
  return make_int_from_digits(s.substr(int_start, i - int_start), base, neg);
}

// ------------------------------------------------------------ reader core
void Reader::invalid(std::string_view what) { xsignal1(Qinvalid_read_syntax, make_string_auto(what)); }
void Reader::eof() { xsignal0(Qend_of_file); }

int64_t Reader::get_char() {
  int c = get();
  if (c < 0x80 || !multibyte_) return c;
  int len = head_len(uint8_t(c));
  if (pos_ - 1 + size_t(len) > s_.size()) return c;
  int l2;
  int64_t ch = string_char(reinterpret_cast<const uint8_t*>(s_.data()) + pos_ - 1, &l2);
  pos_ += size_t(l2 - 1);
  return ch;
}

int64_t Reader::char_pos() const {
  if (!multibyte_) return int64_t(pos_);
  return count_chars(reinterpret_cast<const uint8_t*>(s_.data()), int64_t(pos_));
}

void Reader::skip_ws() {
  for (;;) {
    int c = peek();
    if (c == ' ' || c == '\t' || c == '\n' || c == '\r' || c == '\f') { ++pos_; continue; }
    if (c == 0xC2 && pos_ + 1 < s_.size() && (unsigned char)s_[pos_ + 1] == 0xA0) { pos_ += 2; continue; }
    if (c == ';') {
      while (pos_ < s_.size() && s_[pos_] != '\n') ++pos_;
      continue;
    }
    return;
  }
}

static bool delimiter(int c) {
  return c < 0 || c == ' ' || c == '\t' || c == '\n' || c == '\r' || c == '\f' || c == '(' || c == ')' ||
         c == '[' || c == ']' || c == '"' || c == '\'' || c == ';' || c == '`' || c == ',';
}

bool Reader::next(Value* out) {
  skip_ws();
  if (peek() < 0) return false;
  std::vector<Label> labels;
  labels_ = &labels;
  GcVec roots;
  *out = read0();
  labels_ = nullptr;
  return true;
}

Value Reader::read_one() {
  Value v;
  if (!next(&v)) eof();
  return v;
}

Value Reader::read0() {
  skip_ws();
  int c = get();
  switch (c) {
    case -1: eof();
    case '(': return read_list(')');
    case '[': return read_vector_items(']');
    case ')': case ']': invalid(c == ')' ? ")" : "]");
    case '"': return read_string();
    case '?': return read_char_literal();
    case '\'': return list2(Qquote, read0());
    case '`': return list2(Qbackquote, read0());
    case ',':
      if (peek() == '@') { ++pos_; return list2(Qcomma_at, read0()); }
      return list2(Qcomma, read0());
    case '#': return read_hash();
    default: return read_atom(c);
  }
}

Value Reader::read_list(char close) {
  Value head = Qnil, tail = Qnil;
  GcRoot keep(head);
  for (;;) {
    skip_ws();
    int c = peek();
    if (c < 0) eof();
    if (c == close) { ++pos_; return head; }
    if (c == ')' || c == ']') invalid(c == ')' ? ")" : "]");
    if (c == '.' && pos_ + 1 <= s_.size() && delimiter(pos_ + 1 < s_.size() ? (unsigned char)s_[pos_ + 1] : -1) &&
        !nilp(head)) {
      ++pos_;
      Value last = read0();
      xcons(tail)->cdr = last;
      skip_ws();
      if (get() != close) invalid(". in wrong context");
      return head;
    }
    if (c == '.' && nilp(head) && pos_ + 1 < s_.size() && delimiter((unsigned char)s_[pos_ + 1])) {
      invalid(".");
    }
    Value x = read0();
    Value cell = cons(x, Qnil);
    if (nilp(head)) { head = cell; keep.v = head; }
    else xcons(tail)->cdr = cell;
    tail = cell;
  }
}

Value Reader::read_vector_items(char close) {
  GcVec items;
  for (;;) {
    skip_ws();
    int c = peek();
    if (c < 0) eof();
    if (c == close) { ++pos_; break; }
    if (c == ')' || c == ']') invalid(c == ')' ? ")" : "]");
    items.push_back(read0());
  }
  Value v = make_vector(int64_t(items.size()), Qnil);
  for (size_t i = 0; i < items.size(); ++i) xvector(v)->items()[i] = items[i];
  return v;
}

static int64_t apply_ctrl(int64_t c) {
  int64_t base = c & ~CHAR_MODIFIER_MASK, mods = c & CHAR_MODIFIER_MASK;
  if (base == '?') return 0177 | mods;
  if (base >= 0x80) return c | CHAR_CTL;
  if ((c & 0137) >= 0101 && (c & 0137) <= 0132) return c & (037 | ~int64_t(0177));
  if ((c & 0177) >= 0100 && (c & 0177) <= 0137) return c & (037 | ~int64_t(0177));
  return c | CHAR_CTL;
}

int64_t Reader::read_escape(bool in_string, bool* force_mb, bool* force_sb, bool* ignore) {
  *ignore = false;
  int64_t c = get_char();
  if (c < 0) eof();
  auto modifier = [&](int64_t bit) -> int64_t {
    if (get() != '-') invalid("Invalid escape character syntax");
    int64_t ch = get_char();
    if (ch < 0) eof();
    if (ch == '\\') {
      bool ig;
      ch = read_escape(in_string, force_mb, force_sb, &ig);
    }
    return ch | bit;
  };
  switch (c) {
    case 'a': return 7;
    case 'b': return 8;
    case 'd': return 127;
    case 'e': return 27;
    case 'f': return 12;
    case 'n': return 10;
    case 'r': return 13;
    case 't': return 9;
    case 'v': return 11;
    case '\n':
      if (in_string) { *ignore = true; return 0; }
      return '\n';
    case ' ':
      if (in_string) { *ignore = true; return 0; }
      return ' ';
    case 's':
      if (!in_string && peek() == '-') return modifier(CHAR_SUPER);
      return ' ';
    case 'M': return modifier(CHAR_META);
    case 'S': return modifier(CHAR_SHIFT);
    case 'H': return modifier(CHAR_HYPER);
    case 'A': return modifier(CHAR_ALT);
    case 'C':
      if (get() != '-') invalid("Invalid escape character syntax");
      [[fallthrough]];
    case '^': {
      int64_t ch = get_char();
      if (ch < 0) eof();
      if (ch == '\\') {
        bool ig;
        ch = read_escape(in_string, force_mb, force_sb, &ig);
      }
      return apply_ctrl(ch);
    }
    case 'x': {
      int64_t v = 0;
      int count = 0;
      while (digit_value(peek(), 16) >= 0) { v = v * 16 + digit_value(get(), 16); ++count; if (v > MAX_CHAR) invalid("Hex character out of range"); }
      if (count == 0 && in_string) invalid("Invalid escape character syntax");
      if (in_string && v >= 0x80 && v < 0x100 && count <= 2) *force_sb = true;
      else if (v >= 0x80) *force_mb = true;
      return v;
    }
    case 'u':
    case 'U': {
      int need = c == 'u' ? 4 : 8;
      int64_t v = 0;
      for (int k = 0; k < need; ++k) {
        int d = digit_value(get(), 16);
        if (d < 0) invalid("Non-hex character used for Unicode escape");
        v = v * 16 + d;
      }
      if (v > 0x10FFFF) invalid("Non-Unicode character");
      *force_mb = true;
      return v;
    }
    case 'N': {
      if (get() != '{') invalid("Expected opening brace after \\N");
      std::string name;
      int ch;
      while ((ch = get()) != '}' && ch >= 0) name.push_back(char(ch));
      *force_mb = true;
      if (name.starts_with("U+")) return int64_t(std::strtoll(name.c_str() + 2, nullptr, 16));
      extern int64_t lookup_char_name(std::string_view);
      int64_t r = lookup_char_name(name);
      if (r < 0) invalid("\\N{" + name + "}");
      return r;
    }
    case '0': case '1': case '2': case '3': case '4': case '5': case '6': case '7': {
      int64_t v = c - '0';
      for (int k = 0; k < 2 && peek() >= '0' && peek() <= '7'; ++k) v = v * 8 + (get() - '0');
      if (in_string && v >= 0x80 && v < 0x100) *force_sb = true;
      return v;
    }
    default: return c;
  }
}

Value Reader::read_char_literal() {
  int64_t c = get_char();
  if (c < 0) eof();
  if (c == '\\') {
    bool mb, sb, ig;
    c = read_escape(false, &mb, &sb, &ig);
  }
  return make_fixnum(c);
}

Value Reader::read_string() {
  std::string out;
  bool force_mb = false, force_sb = false;
  bool any_nonascii = false;
  // Collect as a sequence of (char, is_raw_byte) then encode.
  std::vector<int64_t> chars;
  std::vector<uint8_t> raw;
  for (;;) {
    int64_t c = get_char();
    if (c < 0) eof();
    if (c == '"') break;
    if (c == '\\') {
      bool ig;
      bool mb = false, sb = false;
      c = read_escape(true, &mb, &sb, &ig);
      if (ig) continue;
      if (c & CHAR_MODIFIER_MASK) {
        if ((c & CHAR_MODIFIER_MASK) == CHAR_META && (c & ~CHAR_MODIFIER_MASK) < 0x80) {
          c = (c & ~CHAR_MODIFIER_MASK) | 0x80;
          sb = true;
        } else if ((c & CHAR_MODIFIER_MASK) == CHAR_CTL && (c & ~CHAR_MODIFIER_MASK) < 0x80) {
          c &= 037;
        } else if ((c & CHAR_MODIFIER_MASK) == CHAR_SHIFT) {
          c &= ~CHAR_SHIFT;
        } else invalid("Invalid modifier in string");
      }
      force_mb |= mb;
      force_sb |= sb;
      chars.push_back(c);
      raw.push_back(sb ? 1 : 0);
      if (c >= 0x80 && !sb) any_nonascii = true;
      continue;
    }
    if (c >= 0x80) { any_nonascii = true; force_mb = true; }
    chars.push_back(c);
    raw.push_back(0);
  }
  (void)any_nonascii;
  if (!force_mb) {
    out.reserve(chars.size());
    for (int64_t c : chars) out.push_back(char(c));
    return make_string(out, false);
  }
  for (size_t i = 0; i < chars.size(); ++i) {
    int64_t c = chars[i];
    if (raw[i] && c >= 0x80 && c < 0x100) append_char(out, byte8_to_char(int(c)));
    else append_char(out, c);
  }
  return make_string(out, true);
}

Value Reader::read_atom(int first) {
  std::string tok;
  bool escaped = false;
  pos_--;
  for (;;) {
    int c = peek();
    if (delimiter(c)) break;
    if (c == '\\') {
      ++pos_;
      if (peek() < 0) eof();
      escaped = true;
    }
    if (c == 0xC2 && pos_ + 1 < s_.size() && (unsigned char)s_[pos_ + 1] == 0xA0 && c != '\\') break;
    int len = multibyte_ && peek() >= 0x80 ? head_len(uint8_t(peek())) : 1;
    tok.append(s_.substr(pos_, size_t(len)));
    pos_ += size_t(len);
  }
  (void)first;
  if (!escaped) {
    char c0 = tok.empty() ? 0 : tok[0];
    if ((c0 >= '0' && c0 <= '9') || c0 == '-' || c0 == '+' || c0 == '.') {
      Value n = parse_number(tok, 10, false);
      if (!nilp(n)) return n;
    }
  }
  if (!multibyte_) {
    bool na;
    std::string m = bytes_to_multibyte(tok, &na);
    return intern(m);
  }
  return intern(tok);
}

Value Reader::read_radix(int base) {
  std::string tok;
  while (!delimiter(peek())) tok.push_back(char(get()));
  Value n = parse_number(tok, base, false);
  if (nilp(n)) invalid("integer, radix " + std::to_string(base));
  return n;
}

Value Reader::substitute(Value tree, Value ph, Value obj, int depth) {
  if (tree == ph) return obj;
  if (depth > 100000) return tree;
  if (consp(tree)) {
    // Iterate along the spine to avoid deep recursion on long lists.
    for (Value l = tree; consp(l); l = XCDR(l)) {
      xcons(l)->car = substitute(XCAR(l), ph, obj, depth + 1);
      if (XCDR(l) == ph) { xcons(l)->cdr = obj; break; }
      if (!consp(XCDR(l))) { xcons(l)->cdr = substitute(XCDR(l), ph, obj, depth + 1); break; }
    }
    return tree;
  }
  if (veclikep(tree)) {
    VecLike* v = xvec(tree);
    if (v->type == PVec::Normal || v->type == PVec::Record || v->type == PVec::Closure) {
      Value* it = v->type == PVec::Closure ? static_cast<Closure*>(v)->slots() : static_cast<Vector*>(v)->items();
      for (uint64_t i = 0; i < v->size; ++i) it[i] = substitute(it[i], ph, obj, depth + 1);
    }
    return tree;
  }
  if (stringp(tree) && !nilp(xstring(tree)->plist)) {
    xstring(tree)->plist = substitute(xstring(tree)->plist, ph, obj, depth + 1);
  }
  return tree;
}

Value Reader::read_hash() {
  int c = get();
  switch (c) {
    case '\'': return list2(Qfunction, read0());
    case '(': {
      // Propertized string #("str" START END PROPS ...)
      Value l = read_list(')');
      Value s = car(l);
      check_string(s);
      Value copy = make_string(xstring(s)->sv(), xstring(s)->multibyte());
      xstring(copy)->plist = cdr(l);
      return copy;
    }
    case '[': {
      Value v = read_vector_items(']');
      Vector* vv = xvector(v);
      if (vv->size < 3 && !(vv->size >= 2)) invalid("Invalid byte-code object");
      Value c2 = make_closure(int64_t(vv->size), 0);
      for (uint64_t i = 0; i < vv->size; ++i) xclosure(c2)->slots()[i] = vv->items()[i];
      Value* s = xclosure(c2)->slots();
      // Interpreted closure syntax uses a list body; bytecode a unibyte string.
      if (vv->size > 1 && stringp(s[1]) && xstring(s[1])->multibyte()) {
        std::string bytes;
        for (int64_t ch : string_to_chars(s[1])) bytes.push_back(char(char_byte8_p(ch) ? char_to_byte8(ch) : ch));
        s[1] = make_string(bytes, false);
      }
      return c2;
    }
    case 's': {
      if (get() != '(') invalid("#s");
      Value l = read_list(')');
      if (car(l) == Qhash_table) return make_hash_table_from_read(cdr(l));
      int64_t n = list_length(l);
      if (n == 0) invalid("#s");
      Value r = make_pvec(PVec::Record, n, Qnil);
      int64_t i = 0;
      for (Value x = l; consp(x); x = XCDR(x)) xvector(r)->items()[i++] = XCAR(x);
      return r;
    }
    case '&': {
      std::string digits;
      while (peek() >= '0' && peek() <= '9') digits.push_back(char(get()));
      if (get() != '"') invalid("#&");
      --pos_;
      ++pos_;
      Value s = read_string();
      std::string bytes;
      if (xstring(s)->multibyte())
        for (int64_t ch : string_to_chars(s)) bytes.push_back(char(char_byte8_p(ch) ? char_to_byte8(ch) : ch));
      else bytes = std::string(xstring(s)->sv());
      return make_bool_vector_from_bytes(std::stoll(digits.empty() ? "0" : digits), bytes);
    }
    case '^': {
      bool sub = false;
      if (peek() == '^') { ++pos_; sub = true; }
      if (get() != '[') invalid("#^");
      return make_char_table_from_vector(read_vector_items(']'), sub);
    }
    case ':': {
      std::string tok;
      for (;;) {
        int ch = peek();
        if (delimiter(ch)) break;
        if (ch == '\\') { ++pos_; ch = peek(); }
        tok.push_back(char(get()));
      }
      return make_uninterned_symbol(make_string_auto(tok));
    }
    case '_': {
      int ch = get();
      return read_atom(ch);
    }
    case '#': return intern("");
    case '$': {
      Value f = find_symbol_value(Qload_file_name);
      return f == Qunbound ? Qnil : f;
    }
    case '@': {
      // #@NUMBER: skip NUMBER bytes (doc strings in .elc). #@00: skip to EOF.
      std::string digits;
      while (peek() >= '0' && peek() <= '9') digits.push_back(char(get()));
      if (digits == "00") { pos_ = s_.size(); eof(); }
      size_t n = digits.empty() ? 0 : size_t(std::stoll(digits));
      if (n > 0) pos_ += n - 1 + 1;
      pos_ = std::min(pos_, s_.size());
      return read0();
    }
    case '!': {
      while (pos_ < s_.size() && s_[pos_] != '\n') ++pos_;
      return read0();
    }
    case 'x': case 'X': return read_radix(16);
    case 'o': case 'O': return read_radix(8);
    case 'b': case 'B': return read_radix(2);
    case '<': invalid("#<");
    default:
      if (c >= '0' && c <= '9') {
        int64_t n = c - '0';
        while (peek() >= '0' && peek() <= '9') n = n * 10 + (get() - '0');
        int d = get();
        if (d == 'r') return read_radix(int(n));
        if (d == '=' && labels_) {
          Value ph = cons(Qnil, Qnil);
          labels_->push_back({n, ph, Qnil, false});
          size_t idx = labels_->size() - 1;
          Value obj = read0();
          if (consp(obj)) {
            xcons(ph)->car = XCAR(obj);
            xcons(ph)->cdr = XCDR(obj);
            obj = ph;
          } else {
            obj = substitute(obj, ph, obj, 0);
          }
          (*labels_)[idx].obj = obj;
          (*labels_)[idx].done = true;
          return obj;
        }
        if (d == '#' && labels_) {
          for (auto it = labels_->rbegin(); it != labels_->rend(); ++it)
            if (it->n == n) return it->done ? it->obj : it->placeholder;
          invalid("#" + std::to_string(n) + "#");
        }
      }
      invalid(std::string("#") + char(c));
  }
}

bool Reader::lexical_cookie() const {
  size_t e = s_.find('\n');
  std::string_view line = s_.substr(0, e);
  size_t a = line.find("-*-");
  if (a == std::string_view::npos) return false;
  size_t b = line.find("-*-", a + 3);
  std::string_view body = line.substr(a + 3, b == std::string_view::npos ? std::string_view::npos : b - a - 3);
  size_t k = body.find("lexical-binding:");
  if (k == std::string_view::npos) return false;
  k += 16;
  while (k < body.size() && body[k] == ' ') ++k;
  return !body.substr(k).starts_with("nil");
}

// ------------------------------------------------------------ primitives
int64_t lookup_char_name(std::string_view name) {
  static const std::pair<std::string_view, int64_t> names[] = {
      {"SPACE", 0x20}, {"NO-BREAK SPACE", 0xA0}, {"LATIN SMALL LETTER E WITH ACUTE", 0xE9},
      {"GREEK SMALL LETTER LAMBDA", 0x3BB}, {"GREEK SMALL LETTER LAMDA", 0x3BB}, {"EM DASH", 0x2014},
      {"EN DASH", 0x2013}, {"RIGHT SINGLE QUOTATION MARK", 0x2019}, {"LEFT SINGLE QUOTATION MARK", 0x2018},
      {"HORIZONTAL ELLIPSIS", 0x2026}, {"ZERO WIDTH SPACE", 0x200B}, {"BULLET", 0x2022},
      {"NULL", 0}, {"LINE FEED", 10}, {"CHARACTER TABULATION", 9}, {"DELETE", 127}};
  for (auto& [n, c] : names) if (n == name) return c;
  return -1;
}

Value read_from_buffer(Value buf);   // editor/buffer.cpp
Value read_stdin_line();

EL_INIT(init_reader) {
  defvar_lisp("standard-input", Qt);
  defvar_lisp("read-symbol-shorthands", Qnil);
  defvar_lisp("read-circle", Qt);
  defvar_lisp("load-read-function", Q<"read">);
  DEFUN("read-from-string", (Str s, Opt<Value> start, Opt<Value> end) -> Value {
    int64_t a = start ? as<Fixnum>(*start).get() : 0;
    int64_t b = end ? as<Fixnum>(*end).get() : s->size;
    if (a < 0) a += s->size;
    if (b < 0) b += s->size;
    if (a < 0 || b > s->size || a > b) args_out_of_range(s, start ? *start : Qnil);
    int64_t ba = string_char_to_byte(s, a), bb = string_char_to_byte(s, b);
    Reader r(s->sv().substr(0, size_t(bb)), s->multibyte(), size_t(ba));
    Value obj = r.read_one();
    int64_t endchar = s->multibyte() ? count_chars(s->data, int64_t(r.pos())) : int64_t(r.pos());
    return cons(obj, make_fixnum(endchar));
  });
  DEFUN("read", (Opt<Value> stream) -> Value {
    Value st = stream ? *stream : find_symbol_value(Q<"standard-input">);
    if (stringp(st)) {
      Reader r(xstring(st)->sv(), xstring(st)->multibyte());
      return r.read_one();
    }
    if (pvecp(st, PVec::Buffer) || pvecp(st, PVec::Marker)) return read_from_buffer(st);
    if (st == Qt || nilp(st)) {
      Value line = read_stdin_line();
      if (nilp(line)) xsignal0(Qend_of_file);
      Reader r(xstring(line)->sv(), xstring(line)->multibyte());
      return r.read_one();
    }
    // Function stream: pull chars until a complete datum parses.
    std::string acc;
    for (;;) {
      Value ch = funcall_lisp(st, {});
      if (nilp(ch)) break;
      append_char(acc, xfixnum(ch));
      bool na;
      std::string m = bytes_to_multibyte(acc, &na);
      try {
        Reader r(m, true);
        Value v;
        if (r.next(&v) && r.pos() < m.size()) {
          funcall_lisp(st, {ch});   // unread the delimiter
          return v;
        }
      } catch (LispSignal& e) {
        if (!(e.sym == Qend_of_file)) throw;
      }
    }
    bool na;
    std::string m = bytes_to_multibyte(acc, &na);
    Reader r(m, true);
    return r.read_one();
  });
}

}  // namespace el
