// io/reader.cpp — the Lisp reader.
#include <cmath>
#include <cstring>
#include <unordered_set>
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

// Char index of BYTE, advancing a cache: symbol positions are asked for in
// increasing order while reading, so the whole read stays linear.
int64_t Reader::char_index_at(size_t byte) {
  if (!multibyte_) return int64_t(byte);
  if (byte < cp_byte_) { cp_byte_ = 0; cp_char_ = 0; }
  cp_char_ += count_chars(reinterpret_cast<const uint8_t*>(s_.data()) + cp_byte_, int64_t(byte - cp_byte_));
  cp_byte_ = byte;
  return cp_char_;
}

void Reader::skip_ws() {
  for (;;) {
    int c = peek();
    if (c >= 0 && c <= 32) { ++pos_; continue; }   // lread.c: every char <= 32 is whitespace
    if (c == 0xC2 && pos_ + 1 < s_.size() && (unsigned char)s_[pos_ + 1] == 0xA0) { pos_ += 2; continue; }
    if (c == ';') {
      while (pos_ < s_.size() && s_[pos_] != '\n') ++pos_;
      continue;
    }
    return;
  }
}

// lread.c read0: these end a symbol or number token (`#' too: "a#'b" is
// the symbol `a' followed by #'b).
static bool delimiter(int c) {
  return c <= 32 || c == '(' || c == ')' || c == '[' || c == ']' || c == '"' || c == '\'' || c == ';' ||
         c == '`' || c == ',' || c == '#';
}
// NO-BREAK SPACE (U+00A0, UTF-8 C2 A0) also ends a token.
static bool nbsp_at(std::string_view s, size_t i) {
  return i + 1 < s.size() && (unsigned char)s[i] == 0xC2 && (unsigned char)s[i + 1] == 0xA0;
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
    case '.': {
      // lread.c: a `.' followed by EOF/whitespace or one of "';([#?`, is
      // the dot syntax, invalid outside a list.
      if (pos_ >= s_.size()) invalid(".");
      unsigned char n = (unsigned char)s_[pos_];
      if (n <= 32 || n == '"' || n == '\'' || n == ';' || n == '(' || n == '[' || n == '#' || n == '?' ||
          n == '`' || n == ',' || nbsp_at(s_, pos_))
        invalid(".");
      return read_atom(c);
    }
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
    auto dot_token = [&] {
      // lread.c: `.' is the dot syntax when followed by EOF, whitespace,
      // NBSP or one of "';([#?`, (not `)' or `]': `(a .)' has a symbol `.').
      if (c != '.') return false;
      if (pos_ + 1 >= s_.size()) return true;
      unsigned char n = (unsigned char)s_[pos_ + 1];
      return n <= 32 || n == '"' || n == '\'' || n == ';' || n == '(' || n == '[' || n == '#' || n == '?' ||
             n == '`' || n == ',' || nbsp_at(s_, pos_ + 1);
    };
    if (dot_token() && !nilp(head)) {
      ++pos_;
      Value last = read0();
      xcons(tail)->cdr = last;
      skip_ws();
      if (get() != close) invalid("expected )");
      // lread.c: with load-force-doc-strings, (#$ . POS) is the doc string
      // at byte POS of the file being read (^A-quoted, ended by ^_).
      if (close == ')' && XCDR(head) == last && fixnump(last)) {
        Value lf = find_symbol_value(Qload_file_name);
        if (stringp(lf) && XCAR(head) == lf) {
          Value force = find_symbol_value(Q<"load-force-doc-strings">);
          if (!nilp(force) && !(force == Qunbound)) {
            int64_t p = std::abs(xfixnum(last));
            if (p >= 0 && size_t(p) < s_.size()) {
              std::string out;
              for (size_t i = size_t(p); i < s_.size() && s_[i] != '\037'; ++i) {
                char ch = s_[i];
                if (ch == 1 && i + 1 < s_.size()) {
                  char q = s_[++i];
                  ch = q == 1 ? 1 : q == '0' ? 0 : q == '_' ? 037 : q;
                }
                out.push_back(ch);
              }
              return make_string_auto(out);
            }
          }
        }
      }
      return head;
    }
    if (nilp(head) && dot_token() && pos_ + 1 < s_.size()) {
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

static int64_t character_name_to_code(std::string_view name) {
  Value code;
  bool ok_len = true;
  if (name.size() >= 2 && name[0] == 'U' && name[1] == '+') {
    // Emacs passes "+XXXX" to string_to_number so "U+-0" etc. are rejected.
    std::string_view h = name.substr(2);
    int64_t v = 0;
    bool big = false;
    for (char ch : h) {
      int d = digit_value((unsigned char)ch, 16);
      if (d < 0) { ok_len = false; break; }
      v = v * 16 + d;
      if (v > MAX_UNICODE_CHAR) big = true, v = MAX_UNICODE_CHAR + 1;
    }
    if (h.empty()) ok_len = false;
    code = big ? Qnil : make_fixnum(v);
    if (big) ok_len = true, code = make_fixnum(MAX_UNICODE_CHAR + 1);
  } else {
    code = funcall_lisp(Q<"char-from-name">, {make_string(name, false), Qt});
  }
  if (!fixnump(code) || xfixnum(code) < 0 || xfixnum(code) > MAX_UNICODE_CHAR || !ok_len ||
      (xfixnum(code) >= 0xD800 && xfixnum(code) <= 0xDFFF)) {
    std::string msg = "\\N{";
    msg += name;
    msg += '}';
    xsignal1(Qinvalid_read_syntax, make_string_auto(msg));
  }
  return xfixnum(code);
}

// Mirrors Emacs read_char_escape: C is the char after the backslash.
// Returns the character with modifier bits. Iterative so long chains
// of \M-\M-... don't recurse.
int64_t Reader::read_escape(int64_t c) {
  int64_t modifiers = 0, ncontrol = 0, chr;
  for (;;) {
    switch (c) {
      case -1: eof();
      case 'a': chr = 7; break;
      case 'b': chr = 8; break;
      case 'd': chr = 127; break;
      case 'e': chr = 27; break;
      case 'f': chr = 12; break;
      case 'n': chr = 10; break;
      case 'r': chr = 13; break;
      case 't': chr = 9; break;
      case 'v': chr = 11; break;
      case '\n': error("Invalid escape char syntax: \\<newline>");
      case 'M': case 'S': case 'H': case 'A': case 's': {
        int64_t mod = c == 'M' ? CHAR_META : c == 'S' ? CHAR_SHIFT : c == 'H' ? CHAR_HYPER
                    : c == 'A' ? CHAR_ALT : CHAR_SUPER;
        if (peek() != '-') {
          if (c == 's') { chr = ' '; break; }
          if (peek() >= 0) get_char();
          error("Invalid escape char syntax: \\%c not followed by -", int(c));
        }
        ++pos_;
        modifiers |= mod;
        int64_t c1 = get_char();
        if (c1 == '\\') { c = get_char(); continue; }
        chr = c1;
        break;
      }
      case 'C':
        if (get_char() != '-') error("Invalid escape char syntax: \\%c not followed by -", int(c));
        [[fallthrough]];
      case '^': {
        ++ncontrol;
        int64_t c1 = get_char();
        if (c1 == '\\') { c = get_char(); continue; }
        chr = c1;
        break;
      }
      case '0': case '1': case '2': case '3': case '4': case '5': case '6': case '7': {
        int64_t i = c - '0';
        for (int k = 0; k < 2 && peek() >= '0' && peek() <= '7'; ++k) i = (i << 3) + (get() - '0');
        if (i >= 0x80 && i < 0x100) i = byte8_to_char(int(i));
        chr = i;
        break;
      }
      case 'x': {
        uint64_t i = 0;
        int count = 0;
        for (;;) {
          int d = digit_value(peek(), 16);
          if (d < 0) break;
          ++pos_;
          i = (i << 4) + uint64_t(d);
          if (i > uint64_t(CHAR_META | (CHAR_META - 1))) error("Hex character out of range: \\x%x...", unsigned(i));
          count += count < 3;
        }
        if (count == 0) error("Invalid escape char syntax: \\x not followed by hex digit");
        if (count < 3 && i >= 0x80) i = uint64_t(byte8_to_char(int(i)));
        modifiers |= int64_t(i) & CHAR_MODIFIER_MASK;
        chr = int64_t(i) & ~CHAR_MODIFIER_MASK;
        break;
      }
      case 'U': case 'u': {
        int n = c == 'u' ? 4 : 8;
        unsigned i = 0;
        for (int k = 0; k < n; ++k) {
          int64_t ch = get_char();
          if (ch < 0) error("Malformed Unicode escape: \\%c%x", n == 4 ? 'u' : 'U', i);
          int d = digit_value(int(ch), 16);
          if (d < 0 || ch > 'z') error("Non-hex character used for Unicode escape: %c (%d)", int(ch), int(ch));
          i = (i << 4) + unsigned(d);
        }
        if (i > 0x10FFFF) error("Non-Unicode character: 0x%x", i);
        chr = i;
        break;
      }
      case 'N': {
        if (get_char() != '{') invalid("Expected opening brace after \\N");
        std::string name;
        bool ws = false;
        for (;;) {
          int64_t ch = get_char();
          if (ch < 0) eof();
          if (ch == '}') break;
          if (ch >= 0x80) {
            char buf[64];
            snprintf(buf, sizeof buf, "Invalid character U+%04X in character name", unsigned(ch));
            invalid(buf);
          }
          if (ch == ' ' || (ch >= 9 && ch <= 13)) {
            if (ws) continue;
            ch = ' ';
            ws = true;
          } else ws = false;
          name.push_back(char(ch));
          if (name.size() >= 201) invalid("Character name too long");
        }
        if (name.empty()) invalid("Empty character name");
        chr = character_name_to_code(name);
        break;
      }
      default: chr = c; break;
    }
    break;
  }
  if (chr < 0) eof();
  while (ncontrol > 0) {
    if ((chr >= '@' && chr <= '_') || (chr >= 'a' && chr <= 'z')) chr &= 0x1f;
    else if (chr == '?') chr = 127;
    else modifiers |= CHAR_CTL;
    --ncontrol;
  }
  return chr | modifiers;
}

Value Reader::read_char_literal() {
  int64_t ch = get_char();
  if (ch < 0) eof();
  if (ch == ' ' || ch == '\t') return make_fixnum(ch);
  if (ch == '(' || ch == ')' || ch == '[' || ch == ']' || ch == '"' || ch == ';') {
    Value sym = Q<"lread--unescaped-character-literals">;
    Value l = find_symbol_value(sym);
    if (l == Qunbound) l = Qnil;
    if (!listp(l)) wrong_type(Qlistp, l);
    Value co = make_fixnum(ch);
    bool found = false;
    for (Value t = l; consp(t); t = XCDR(t)) if (XCAR(t) == co) { found = true; break; }
    if (!found) set_default(sym, cons(co, l));
  }
  if (ch == '\\') ch = read_escape(get_char());
  int64_t mods = ch & CHAR_MODIFIER_MASK;
  ch &= ~CHAR_MODIFIER_MASK;
  if (char_byte8_p(ch)) ch = char_to_byte8(ch);
  ch |= mods;
  int nch = peek();
  if (nch <= 32 || nch == '"' || nch == '\'' || nch == ';' || nch == '(' || nch == ')' || nch == '[' ||
      nch == ']' || nch == '#' || nch == '?' || nch == '`' || nch == ',' || nch == '.')
    return make_fixnum(ch);
  invalid("?");
}

Value Reader::read_string() {
  std::string out;
  bool force_mb = false, force_sb = false;
  int64_t nchars = 0;
  for (;;) {
    int64_t ch = get_char();
    if (ch < 0) eof();
    if (ch == '"') break;
    if (ch >= 0x80 && !multibyte_) ch = byte8_to_char(int(ch));
    if (ch == '\\') {
      ch = get_char();
      if (ch == 's') ch = ' ';
      else if (ch == ' ' || ch == '\n') continue;
      else ch = read_escape(ch);
      int64_t modifiers = ch & CHAR_MODIFIER_MASK;
      ch &= ~CHAR_MODIFIER_MASK;
      if (char_byte8_p(ch)) force_sb = true;
      else if (ch >= 0x80) force_mb = true;
      else {
        if (modifiers == CHAR_CTL && ch == ' ') { ch = 0; modifiers = 0; }
        if (modifiers & CHAR_SHIFT) {
          if (ch >= 'A' && ch <= 'Z') modifiers &= ~CHAR_SHIFT;
          else if (ch >= 'a' && ch <= 'z') { ch -= 'a' - 'A'; modifiers &= ~CHAR_SHIFT; }
        }
        if (modifiers & CHAR_META) {
          modifiers &= ~CHAR_META;
          ch = byte8_to_char(int(ch | 0x80));
          force_sb = true;
        }
      }
      if (modifiers) invalid("Invalid modifier in string");
      append_char(out, ch);
    } else {
      append_char(out, ch);
      if (char_byte8_p(ch)) force_sb = true;
      else if (ch >= 0x80) force_mb = true;
    }
    ++nchars;
  }
  if (!force_mb && force_sb) {
    // Raw 8-bit bytes only: convert to unibyte.
    std::string u;
    u.reserve(size_t(nchars));
    const uint8_t* p = reinterpret_cast<const uint8_t*>(out.data());
    size_t i = 0;
    while (i < out.size()) {
      int len;
      int64_t c = string_char(p + i, &len);
      u.push_back(char(char_byte8_p(c) ? char_to_byte8(c) : c));
      i += size_t(len);
    }
    return make_string(u, false);
  }
  return make_string(out, force_mb || int64_t(out.size()) != nchars);
}

Value Reader::read_atom(int first) {
  std::string tok;
  bool escaped = false;
  pos_--;
  size_t start_byte = pos_;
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
    tok = bytes_to_multibyte(tok, &na);
  }
  // lread.c oblookup_considering_shorthand: the first matching
  // (SHORTHAND . LONGHAND) prefix pair of read-symbol-shorthands renames the
  // symbol. Names made only of ^*+-/<=>_| (core operators) are exempt.
  if (!skip_shorthand_) {
    extern bool expand_shorthand(std::string_view name, std::string* out);
    std::string longhand;
    if (expand_shorthand(tok, &longhand)) tok = std::move(longhand);
  }
  skip_shorthand_ = false;
  Value sym = intern(tok);
  if (locate_syms_ && !nilp(sym)) [[unlikely]] {
    extern Value make_symbol_with_pos(Value sym, Value pos);
    return make_symbol_with_pos(sym, make_fixnum(pos_base_ + char_index_at(start_byte)));
  }
  return sym;
}

Value Reader::read_radix(int base) {
  std::string tok;
  while (!delimiter(peek())) tok.push_back(char(get()));
  Value n = parse_number(tok, base, false);
  if (nilp(n)) invalid("integer, radix " + std::to_string(base));
  return n;
}

Value Reader::substitute(Value tree, Value ph, Value obj, int depth) {
  // lread.c substitute_object_recurse: replace PH by OBJ everywhere in TREE,
  // visiting each cons/vector once (TREE may already be circular).
  if (tree == ph) return obj;
  std::unordered_set<uint64_t> seen;
  std::vector<Value> work{tree};
  auto visit = [&](Value& slot) {
    if (slot == ph) { slot = obj; return; }
    if ((consp(slot) || veclikep(slot) || (stringp(slot) && !nilp(xstring(slot)->plist))) &&
        seen.insert(slot.bits).second)
      work.push_back(slot);
  };
  seen.insert(tree.bits);
  while (!work.empty()) {
    Value t = work.back();
    work.pop_back();
    if (consp(t)) {
      visit(xcons(t)->car);
      visit(xcons(t)->cdr);
    } else if (veclikep(t)) {
      VecLike* v = xvec(t);
      if (v->type == PVec::Normal || v->type == PVec::Record || v->type == PVec::Closure) {
        Value* it = v->type == PVec::Closure ? static_cast<Closure*>(v)->slots() : static_cast<Vector*>(v)->items();
        for (uint64_t i = 0; i < v->size; ++i) visit(it[i]);
      } else if (v->type == PVec::HashTable) {
        extern void hash_table_substitute(Value h, Value ph, Value obj);
        hash_table_substitute(t, ph, obj);
      }
    } else if (stringp(t)) {
      visit(xstring(t)->plist);
    }
  }
  (void)depth;
  return tree;
}

Value Reader::read_hash() {
  int c = get();
  switch (c) {
    case '\'': return list2(Qfunction, read0());
    case '(': {
      // Propertized string #("str" START END PROPS ...)
      bool saved = locate_syms_;
      locate_syms_ = false;
      Value l = read_list(')');
      locate_syms_ = saved;
      Value s = car(l);
      check_string(s);
      Value copy = make_string(xstring(s)->sv(), xstring(s)->multibyte());
      xstring(copy)->plist = cdr(l);
      return copy;
    }
    case '[': {
      bool saved = locate_syms_;
      locate_syms_ = false;
      Value v = read_vector_items(']');
      locate_syms_ = saved;
      Vector* vv = xvector(v);
      {
        // lread.c bytecode_from_rev_list: ARGLIST, CODE, CONSTANTS, DEPTH...
        Value* e = vv->items();
        uint64_t n = vv->size;
        auto at = [&](uint64_t i) { return i < n ? e[i] : Qnil; };
        bool ok = n >= 3 && n <= 6 && (fixnump(at(0)) || consp(at(0)) || nilp(at(0))) &&
                  ((stringp(at(1)) && vectorp(at(2)) && n > 3 && fixnump(at(3)) && xfixnum(at(3)) >= 0) ||
                   (consp(at(1)) && (consp(at(2)) || nilp(at(2)))));
        if (!ok) invalid("Invalid byte-code object");
      }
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
      bool saved = locate_syms_;
      locate_syms_ = false;
      Value l = read_list(')');
      locate_syms_ = saved;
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
      bool saved = locate_syms_;
      locate_syms_ = false;
      Value items = read_vector_items(']');
      locate_syms_ = saved;
      return make_char_table_from_vector(items, sub);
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
      int pk = peek();
      if (delimiter(pk) || pk == '#' || nbsp_at(s_, pos_)) return intern("");   // #_ alone: the empty symbol
      int ch = get();
      skip_shorthand_ = true;   // #_SYM: symbol without shorthand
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
      if (digits == "00") { pos_ = s_.size(); return Qnil; }   // #@00: nil, skip to EOF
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
          // lread.c: "#1=#1#" is invalid (the object would be itself).
          if (obj == ph) invalid("nonsensical self-reference");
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
      // lread.c: "#" followed by the offending character (none at EOF).
      if (c < 0) invalid("#");
      {
        // Re-decode a multibyte character (get() returned its lead byte).
        int64_t full = c;
        if (c >= 0x80 && multibyte_) { --pos_; full = get_char(); }
        std::string m = "#";
        append_char(m, full);
        invalid(m);
      }
  }
}

bool Reader::lexical_cookie() const { return lexical_cookie_kind() == 1; }

// lread.c lisp_file_lexical_cookie: 0 none, 1 lexical, 2 dynamic.
int Reader::lexical_cookie_kind() const {
  size_t p = 0, n = s_.size();
  auto readc = [&]() -> int { return p < n ? (unsigned char)s_[p++] : -1; };
  int ch = readc();
  if (ch == '#') {
    ch = readc();
    if (ch != '!') return 0;
    while (ch != '\n' && ch != -1) ch = readc();
    if (ch == '\n') ch = readc();
  }
  if (ch != ';') return 0;
  int rv = 0;
  enum { NOMINAL, AFTER_FIRST_DASH, AFTER_ASTERIX } st = NOMINAL;
  bool in_vars = false;
  auto update = [&](int c) {
    if (st == NOMINAL) st = c == '-' ? AFTER_FIRST_DASH : NOMINAL;
    else if (st == AFTER_FIRST_DASH) st = c == '*' ? AFTER_ASTERIX : NOMINAL;
    else {
      if (c == '-') in_vars = !in_vars;
      st = NOMINAL;
    }
  };
  do {
    ch = readc();
    update(ch);
  } while (!in_vars && ch != '\n' && ch != -1);
  while (in_vars) {
    std::string var, val;
    ch = readc();
    while (ch == ' ' || ch == '\t') ch = readc();
    st = NOMINAL;
    while (ch != ':' && ch != '\n' && ch != -1 && in_vars) {
      if (var.size() < 99) var.push_back(char(ch));
      update(ch);
      ch = readc();
    }
    if (!in_vars || ch == '\n' || ch == -1) break;
    while (!var.empty() && (var.back() == ' ' || var.back() == '\t')) var.pop_back();
    if (ch == ':') {
      ch = readc();
      while (ch == ' ' || ch == '\t') ch = readc();
      st = NOMINAL;
      while (ch != ';' && ch != '\n' && ch != -1 && in_vars) {
        if (val.size() < 99) val.push_back(char(ch));
        update(ch);
        ch = readc();
      }
      if (!in_vars) val.resize(val.size() >= 3 ? val.size() - 3 : 0);
      while (!val.empty() && (val.back() == ' ' || val.back() == '\t')) val.pop_back();
      if (var == "lexical-binding") {
        rv = val != "nil" ? 1 : 2;
        break;
      }
    }
  }
  return rv;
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
    const GcRoot held(s);   // (its bytes are what is read)
    Reader r(s->sv().substr(0, size_t(bb)), s->multibyte(), size_t(ba));
    Value obj = r.read_one();
    int64_t endchar = s->multibyte() ? count_chars(s->data, int64_t(r.pos())) : int64_t(r.pos());
    return cons(obj, make_fixnum(endchar));
  });
  // (lread--substitute-object-in-subtree OBJECT PLACEHOLDER COMPLETED):
  // replace PLACEHOLDER by OBJECT everywhere inside OBJECT.
  // lread.c read-positioning-symbols: like `read', but symbols other than
  // nil come back as symbols with position (offset in a string, buffer
  // position in a buffer).
  DEFUN("read-positioning-symbols", (Opt<Value> stream) -> Value {
    Reader::locate_next = true;
    struct Reset { ~Reset() { Reader::locate_next = false; } } reset;
    return stream ? funcall_lisp(Q<"read">, {*stream}) : funcall_lisp(Q<"read">, {});
  });
  DEFUN("lread--substitute-object-in-subtree", (Value object, Value placeholder, Value completed) -> Value {
    Reader::substitute(object, placeholder, object, 0);
    return Qnil;
  });
  DEFUN("read", (Opt<Value> stream) -> Value {
    Value st = stream ? *stream : find_symbol_value(Q<"standard-input">);
    if (stringp(st)) {
      const GcRoot held(st);
      Reader r(xstring(st)->sv(), xstring(st)->multibyte());
      return r.read_one();
    }
    if (pvecp(st, PVec::Buffer) || pvecp(st, PVec::Marker)) return read_from_buffer(st);
    if (st == Qt || nilp(st)) {
      Value line = read_stdin_line();
      if (nilp(line)) xsignal0(Qend_of_file);
      const GcRoot held(line);
      Reader r(xstring(line)->sv(), xstring(line)->multibyte());
      return r.read_one();
    }
    // Function stream: (FN) returns the next char (nil or negative at end),
    // (FN CHAR) unreads it. Pull chars until the text holds a complete datum
    // followed by one more char (the delimiter, which is unread).
    std::string acc;
    auto try_parse = [&](int mode, Value* out) -> bool {
      // mode 0: need a following char; 1: closing char, EOF = incomplete; 2: input ended.
      try {
        Reader r(acc, true);
        Value v;
        if (r.next(&v) && (mode != 0 || r.pos() < acc.size())) { *out = v; return true; }
      } catch (LispSignal& e) {
        if (!(e.sym == Qend_of_file) || mode == 2) throw;
      }
      return false;
    };
    Value result = Qnil;
    GcRoot keep(result);
    for (;;) {
      Value ch = funcall_lisp(st, {});
      if (nilp(ch) || !fixnump(ch) || xfixnum(ch) < 0) break;
      int64_t c = xfixnum(ch);
      append_char(acc, c);
      // Only a delimiter can complete a datum (or close/quote chars).
      if (c == ')' || c == ']' || c == '"') {
        // A closing char may complete a list/vector/string with no lookahead.
        if (try_parse(1, &result)) return result;
      } else if (c <= ' ' || c == '(' || c == '[' || c == '\'' || c == ';' || c == 0xA0) {
        if (try_parse(0, &result)) {
          funcall_lisp(st, {ch});   // unread the delimiter
          return result;
        }
      }
    }
    if (try_parse(2, &result)) return result;
    xsignal0(Qend_of_file);
  });
}

}  // namespace el
