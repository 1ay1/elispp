// editor/regex.cpp — Emacs regular expressions as a backtracking VM.
//
// Syntax follows Emacs exactly: \( \) \| \{m,n\} \N backrefs, shy and
// explicitly-numbered groups, [[:class:]], \w \W \sC \SC \cC, \` \' \= \b
// \B \< \> \_< \_>, greedy and lazy repetition, and the context rules for
// when ^ $ * + ? are special. Matching is leftmost-first like Emacs, with
// Emacs's empty-loop rule (one empty iteration is allowed, then exit).
//
// Beyond Emacs, where these are errors: \(?=X\) \(?!X\) what follows here is
// (is not) an X, \(?<=X\) \(?<!X\) what is before here ends in one (in none).
#include "editor/regex.hpp"
#include <algorithm>
#include <bit>
#include <unordered_map>
#include <utility>
#include "prims/defun.hpp"
#include "prims/strings.hpp"

namespace el {

int syntax_class_of(int64_t c);   // prims/unidata.cpp: 0 ws,1 punct,2 word,3 symbol,4 open,5 close,...
bool char_has_category(int64_t c, int64_t cat);

enum Op : uint8_t {
  CHAR, ANY, SET, NSET, SPLIT, JMP, SAVE, MATCH, BOL, EOL, BUFBEG, BUFEND, POINT,
  WORDB, NWORDB, WORDBEG, WORDEND, SYMBEG, SYMEND, SYNTAX, NSYNTAX, CATEGORY, NCATEGORY,
  BACKREF, LOOP_MARK, LOOP_CHECK, LOOK, AT_LIMIT
};

struct Regex::Inst {
  Op op;
  int32_t a = 0, b = 0;   // SPLIT: a preferred, b alternate; JMP: a; SAVE: a=slot; CHAR: a=char; LOOK: a=index into looks_
};

struct Regex::Look {
  Regex re;
  bool behind = false, negated = false;
  int64_t reach = 0;   // behind: how far back an X can begin
};

struct Regex::CharSet {
  std::vector<std::pair<int64_t, int64_t>> ranges;
  uint32_t classes = 0;   // bitmask of [:class:]
  uint64_t ascii[2] = {};   // the ASCII characters in it, whatever the buffer's tables say (settle)
  void settle();
  bool test(int64_t c, bool fold) const;
};

enum Cls : uint32_t {
  C_ALPHA = 1, C_ALNUM = 2, C_DIGIT = 4, C_XDIGIT = 8, C_SPACE = 16, C_WORD = 32, C_PUNCT = 64,
  C_UPPER = 128, C_LOWER = 256, C_BLANK = 512, C_GRAPH = 1024, C_PRINT = 2048, C_CNTRL = 4096,
  C_ASCII = 8192, C_NONASCII = 16384, C_MULTIBYTE = 32768, C_UNIBYTE = 65536
};

// character.c: classification by Unicode general category (unidata indexes
// in unicode-category-table: Lu 1 Ll 2 Lt 3 Lm 4 Lo 5 Mn 6 Mc 7 Me 8 Nd 9
// Nl 10 ... Zs 23 Zl 24 Zp 25 Cc 26 Cf 27 Cs 28 Co 29 Cn 30).
static int gen_cat(int64_t c) {
  static Value tbl_sym = intern("unicode-category-table");
  Value t = find_symbol_value(tbl_sym);
  if (!pvecp(t, PVec::CharTable)) return -1;
  extern Value char_table_ref_value(Value ct, int64_t c);
  Value v = char_table_ref_value(t, c);
  return fixnump(v) ? int(xfixnum(v)) : -1;
}
static bool alphabeticp(int64_t c) { int g = gen_cat(c); return (g >= 1 && g <= 8) || g == 10; }
static bool alphanumericp(int64_t c) { int g = gen_cat(c); return (g >= 1 && g <= 10); }
static bool graphicp(int64_t c) { int g = gen_cat(c); return g > 0 && !(g == 23 || g == 24 || g == 25 || g == 26 || g == 28 || g == 30); }
static bool printablep(int64_t c) { int g = gen_cat(c); return g > 0 && !(g == 26 || g == 28 || g == 30); }
static bool blankp(int64_t c) { return gen_cat(c) == 23; }
static bool single_byte_char_p(int64_t c) { return c < 0x100; }

// regex-emacs.c ISxxx macros, one class bit at a time.
static bool class_bit_test(uint32_t bit, int64_t c) {
  bool ascii = c < 0x80;
  switch (bit) {
    case C_ALPHA: return ascii ? ((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z')) : alphabeticp(c);
    case C_ALNUM: return ascii ? ((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9')) : alphanumericp(c);
    case C_DIGIT: return c >= '0' && c <= '9';
    case C_XDIGIT: return (c >= '0' && c <= '9') || (c >= 'a' && c <= 'f') || (c >= 'A' && c <= 'F');
    case C_CNTRL: return c < ' ';
    case C_BLANK: return ascii ? (c == ' ' || c == '\t') : blankp(c);
    case C_GRAPH: return single_byte_char_p(c) ? (c > ' ' && !(c >= 0177 && c <= 0240)) : graphicp(c);
    case C_PRINT: return single_byte_char_p(c) ? (c >= ' ' && !(c >= 0177 && c <= 0237)) : printablep(c);
    case C_LOWER: return downcase_char(c) == c && upcase_char(c) != c;
    case C_UPPER: return downcase_char(c) != c;
    case C_PUNCT: return ascii ? (c > ' ' && c < 0177 && !((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9')))
                               : syntax_class_of(c) != 2;
    case C_SPACE: return syntax_class_of(c) == 0;
    case C_WORD: return syntax_class_of(c) == 2;
    case C_ASCII: return ascii;
    // regex-emacs.c, multibyte matching: a non-ASCII character matches
    // [:nonascii:] and [:multibyte:] through BIT_MULTIBYTE; a raw byte
    // (0x3FFF80..) matches none of nonascii/multibyte/unibyte.
    case C_NONASCII: return !ascii && !(c >= 0x3FFF80);
    case C_UNIBYTE: return ascii;
    case C_MULTIBYTE: return !ascii && !(c >= 0x3FFF80);
  }
  return false;
}

static const std::pair<const char*, uint32_t> class_names[] = {
    {"alpha", C_ALPHA}, {"alnum", C_ALNUM}, {"digit", C_DIGIT}, {"xdigit", C_XDIGIT}, {"space", C_SPACE},
    {"word", C_WORD}, {"punct", C_PUNCT}, {"upper", C_UPPER}, {"lower", C_LOWER}, {"blank", C_BLANK},
    {"graph", C_GRAPH}, {"print", C_PRINT}, {"cntrl", C_CNTRL}, {"ascii", C_ASCII}, {"nonascii", C_NONASCII},
    {"multibyte", C_MULTIBYTE}, {"unibyte", C_UNIBYTE}};

// Class bit for a [:NAME:] name (0 if unknown).
uint32_t char_class_bit(std::string_view name) {
  for (auto& [n, bit] : class_names) if (name == n) return bit;
  return 0;
}
bool char_class_bit_test(uint32_t bit, int64_t c) { return class_bit_test(bit, c); }

static bool class_test(uint32_t cl, int64_t c) {
  for (uint32_t m = cl; m; m &= m - 1)
    if (class_bit_test(m & (~m + 1), c)) return true;
  return false;
}

// The classes whose ASCII members a buffer's syntax or case table decides.
constexpr uint32_t kTableClasses = C_SPACE | C_WORD | C_UPPER | C_LOWER;

void Regex::CharSet::settle() {
  for (auto& [lo, hi] : ranges)
    for (int64_t c = std::max<int64_t>(lo, 0); c <= std::min<int64_t>(hi, 127); ++c) ascii[c >> 6] |= uint64_t(1) << (c & 63);
  if (const uint32_t fixed = classes & ~kTableClasses)
    for (int64_t c = 0; c < 128; ++c)
      if (class_test(fixed, c)) ascii[c >> 6] |= uint64_t(1) << (c & 63);
}

bool Regex::CharSet::test(int64_t c, bool fold) const {
  auto in = [&](int64_t x) {
    if (x >= 0 && x < 128) return ((ascii[x >> 6] >> (x & 63)) & 1) != 0 || ((classes & kTableClasses) && class_test(classes & kTableClasses, x));
    for (auto& [lo, hi] : ranges) if (x >= lo && x <= hi) return true;
    return classes && class_test(classes, x);
  };
  if (in(c)) return true;
  if (fold) {
    // regex-emacs.c: a translated charset matches C if any member of C's
    // case equivalence class (the eqv cycle) is in the set.
    extern int64_t eqv_next_char(int64_t);
    int n = 0;
    for (int64_t x = eqv_next_char(c); x != c && n < 8; x = eqv_next_char(x), ++n)
      if (in(x)) return true;
  }
  return false;
}

[[noreturn]] static void bad(const char* msg) { xsignal1(Qinvalid_regexp, make_string_auto(msg)); }

// The case table patterns are folded by, for the characters under 256: one for
// all patterns (each worked it out for itself: most of what its first match cost).
struct Folding {
  const void* table = reinterpret_cast<const void*>(1);
  uint64_t gcs = ~0ULL;   // (after a collection another table may be where it was)
  uint64_t gen = 0;       // counts the foldings there were: what is made of one holds while this does
  int64_t canon[256] = {};
  uint64_t same[256][4];   // by canonical form: the characters that have it
  uint64_t beyond[4];      // those whose canonical form is no such character
};
static const Folding& folding() {
  extern int64_t canon_char(int64_t);
  extern const void* canon_table_id();
  static Folding f;
  if (const void* id = canon_table_id(); f.table != id || f.gcs != gc_count) {
    f.table = id;
    f.gcs = gc_count;
    bool other = f.gen == 0;
    for (int c = 0; c < 256; ++c)
      if (const int64_t k = canon_char(c); f.canon[c] != k) f.canon[c] = k, other = true;
    if (!other) return f;
    ++f.gen;
    std::fill_n(&f.same[0][0], 256 * 4, 0);
    std::fill_n(f.beyond, 4, 0);
    for (int c = 0; c < 256; ++c) {
      const int64_t k = f.canon[c];
      (k >= 0 && k < 256 ? f.same[k] : f.beyond)[c >> 6] |= uint64_t(1) << (c & 63);
    }
  }
  return f;
}

// ------------------------------------------------------------ compiler
struct RegexCompiler {
  Regex& re;
  const std::vector<int64_t>& p;
  size_t i = 0;
  int next_group = 1;
  std::vector<int> open_groups;   // compile_stack: groups whose \) hasn't been seen

  using Prog = std::vector<Regex::Inst>;

  bool at(int64_t c) const { return i < p.size() && p[i] == c; }
  bool at2(int64_t a, int64_t b) const { return i + 1 < p.size() && p[i] == a && p[i + 1] == b; }

  // Alternation: a\|b → SPLIT L1 L2; L1: a; JMP end; L2: b
  Prog alt(bool top) {
    std::vector<Prog> branches;
    branches.push_back(seq());
    while (at2('\\', '|')) {
      i += 2;
      branches.push_back(seq());
    }
    if (!top && !at2('\\', ')')) bad("Unmatched ( or \\(");
    if (branches.size() == 1) return std::move(branches[0]);
    // each but the last: SPLIT to it or past it, and a JMP over all the rest
    size_t rest = branches.back().size();
    for (size_t k = 0; k + 1 < branches.size(); ++k) rest += branches[k].size() + 2;
    Prog out;
    out.reserve(rest);
    for (size_t k = 0; k + 1 < branches.size(); ++k) {
      const Prog& b = branches[k];
      rest -= b.size() + 2;
      out.push_back({SPLIT, 1, int32_t(b.size()) + 2});
      out.insert(out.end(), b.begin(), b.end());
      out.push_back({JMP, int32_t(rest) + 1, 0});
    }
    out.insert(out.end(), branches.back().begin(), branches.back().end());
    return out;
  }

  // Does what is at K repeat the atom before it?
  bool postfix_at(size_t k) const {
    return k < p.size() && (p[k] == '*' || p[k] == '+' || p[k] == '?' || (p[k] == '\\' && k + 1 < p.size() && p[k + 1] == '{'));
  }

  // Jumps inside programs are relative to the instruction, so programs are
  // put one after another as they are.
  Prog seq() {
    Prog out;
    out.reserve(16);
    bool start = true;    // laststart unset: postfix operators are literal
    bool begline = true;  // at_begline_loc_p: ^ is an anchor here
    while (i < p.size()) {
      if (at2('\\', '|') || at2('\\', ')')) break;
      int64_t c = p[i];
      // most of a pattern: a character that is itself, once
      if (c != '\\' && c != '[' && c != '.' && c != '^' && c != '$' && c != '*' && c != '+' && c != '?' && !postfix_at(i + 1)) {
        out.push_back({CHAR, int32_t(c)});
        ++i;
        start = begline = false;
        continue;
      }
      Prog atom;
      if (c == '^' && begline) {
        ++i;
        atom.push_back({BOL});
        out.insert(out.end(), atom.begin(), atom.end());
        begline = false;
        continue;
      }
      begline = false;
      if (c == '$' && dollar_special()) { ++i; atom.push_back({EOL}); out.insert(out.end(), atom.begin(), atom.end()); start = false; continue; }
      if ((c == '*' || c == '+' || c == '?') && start) { ++i; atom.push_back({CHAR, int32_t(c)}); }
      else if (start && at2('\\', '{')) {
        // regex-emacs.c unfetch_interval: an interval with no preceding
        // expression is parsed (and must be valid), then "\{" matches a
        // literal `{' and the rest is reparsed.
        size_t beg = i;
        i += 2;
        int64_t lo, hi;
        parse_interval(lo, hi);
        i = beg + 2;
        atom.push_back({CHAR, '{'});
      }
      else if (at2('\\', '`')) {
        // regex-emacs.c: like ^, \` leaves laststart unset, so a postfix
        // operator right after it is an ordinary character.
        i += 2;
        atom.push_back({BUFBEG});
        out.insert(out.end(), atom.begin(), atom.end());
        start = true;
        continue;
      }
      else if (!parse_atom(atom)) break;
      start = false;
      // Postfix operators.
      for (;;) {
        if (at('*') || at('+') || at('?')) {
          int64_t op = p[i++];
          bool lazy = false;
          if (at('?')) { ++i; lazy = true; }
          atom = repeat(atom, op == '+' ? 1 : 0, op == '?' ? 1 : -1, lazy);
          continue;
        }
        if (at2('\\', '{')) {
          i += 2;
          int64_t lo, hi;
          parse_interval(lo, hi);
          atom = repeat(atom, lo, hi, false);
          continue;
        }
        break;
      }
      out.insert(out.end(), atom.begin(), atom.end());
    }
    return out;
  }

  // regex-emacs.c `\{': parse "N", "N,", "N,M" or ",M" up to and
  // including the closing "\}" (i is just past "\{"); HI = -1 means no
  // upper bound.
  void parse_interval(int64_t& lo, int64_t& hi) {
    constexpr int64_t kReDupMax = 0xFFFF;
    int64_t c = 0;
    // GET_INTERVAL_COUNT
    auto count = [&](int64_t& num) {
      if (i >= p.size()) bad("Unmatched \\{");
      c = p[i++];
      while ('0' <= c && c <= '9') {
        if (num < 0) num = 0;
        if (kReDupMax / 10 - (kReDupMax % 10 < c - '0') < num) bad("Invalid content of \\{\\}");
        num = num * 10 + c - '0';
        if (i >= p.size()) bad("Unmatched \\{");
        c = p[i++];
      }
    };
    lo = 0;
    hi = -1;
    count(lo);
    if (c == ',') count(hi);
    else hi = lo;
    if (lo < 0 || (0 <= hi && hi < lo) || c != '\\') bad("Invalid content of \\{\\}");
    if (i >= p.size()) bad("Trailing backslash");
    if (p[i++] != '}') bad("Invalid content of \\{\\}");
  }

  bool dollar_special() const {
    return i + 1 == p.size() || (i + 2 < p.size() + 0 && p[i + 1] == '\\' && i + 2 < p.size() && (p[i + 2] == ')' || p[i + 2] == '|'));
  }

  // Program jumps use relative offsets (target = pc + a), so fragments can be
  // concatenated and duplicated freely.
  Prog repeat(const Prog& body, int64_t lo, int64_t hi, bool lazy) {
    Prog out;
    for (int64_t k = 0; k < lo; ++k) out.insert(out.end(), body.begin(), body.end());
    if (hi < 0) {
      // L: SPLIT +1 / exit ; MARK ; body ; CHECK ; JMP L
      int32_t blen = int32_t(body.size());
      int32_t total = 1 + 1 + blen + 1 + 1;
      int32_t reg = re.nregs_++;
      out.push_back(lazy ? Regex::Inst{SPLIT, total, 1} : Regex::Inst{SPLIT, 1, total});
      out.push_back({LOOP_MARK, reg, 0});
      out.insert(out.end(), body.begin(), body.end());
      out.push_back({LOOP_CHECK, reg, 2});     // if no progress: skip the back-jump (exit)
      out.push_back({JMP, -(total - 1), 0});
      return out;
    }
    // The optional copies nest, x(x(x)?)?)?: skipping one skips all the rest.
    // (Flat copies, each skippable alone, give C(n,k) ways to match k chars:
    // cc-mode's [[:alnum:]_$]\{,1000\} then never finishes failing.)
    const int64_t n = hi - lo;
    const int32_t step = int32_t(body.size()) + 1;
    for (int64_t k = 0; k < n; ++k) {
      const int32_t to_end = int32_t((n - k) * step);   // from this SPLIT past the last copy
      out.push_back(lazy ? Regex::Inst{SPLIT, to_end, 1} : Regex::Inst{SPLIT, 1, to_end});
      out.insert(out.end(), body.begin(), body.end());
    }
    return out;
  }

  bool parse_atom(Prog& out) {
    int64_t c = p[i];
    if (c == '.') { ++i; out.push_back({ANY}); return true; }
    if (c == '[') { ++i; parse_set(out); return true; }
    if (c != '\\') { ++i; out.push_back({CHAR, int32_t(c)}); return true; }
    if (i + 1 >= p.size()) bad("Trailing backslash");
    int64_t d = p[i + 1];
    i += 2;
    switch (d) {
      case '(': {
        int group = 0;
        bool shy = false;
        if (at('?') && i + 1 < p.size()) {
          ++i;
          if (at(':')) { ++i; shy = true; }
          else if (at('=') || at('!') || at2('<', '=') || at2('<', '!')) { look(out); return true; }
          else {
            // Only (?:...) and (?N:...) with N not starting with 0.
            int n = 0;
            for (;;) {
              if (i >= p.size()) bad("Premature end of regular expression");
              int64_t ch = p[i++];
              if (ch == ':') break;
              if (ch < '0' || ch > '9' || (ch == '0' && n == 0)) bad("Invalid regular expression");
              n = n * 10 + int(ch - '0');
            }
            if (n == 0) bad("Invalid regular expression");
            // regex-emacs.c: an explicitly numbered group still open is invalid.
            if (std::find(open_groups.begin(), open_groups.end(), n) != open_groups.end())
              bad("Invalid regular expression");
            group = n;
            if (n >= next_group) next_group = n + 1;
          }
        }
        if (!shy && group == 0) group = next_group++;
        if (group >= re.ngroups_) re.ngroups_ = group + 1;
        if (!shy) open_groups.push_back(group);
        Prog inner = alt(false);
        if (!shy) open_groups.pop_back();
        i += 2;   // skip \)
        if (!shy) out.push_back({SAVE, 2 * group});
        out.insert(out.end(), inner.begin(), inner.end());
        if (!shy) out.push_back({SAVE, 2 * group + 1});
        if (inner.empty() && shy) {}
        return true;
      }
      case ')': bad("Unmatched ) or \\)");
      case '`': out.push_back({BUFBEG}); return true;
      case '\'': out.push_back({BUFEND}); return true;
      case '=': out.push_back({POINT}); return true;
      case 'b': out.push_back({WORDB}); return true;
      case 'B': out.push_back({NWORDB}); return true;
      case '<': out.push_back({WORDBEG}); return true;
      case '>': out.push_back({WORDEND}); return true;
      case '_':
        if (i >= p.size()) bad("Premature end of regular expression");
        if (at('<')) { ++i; out.push_back({SYMBEG}); return true; }
        if (at('>')) { ++i; out.push_back({SYMEND}); return true; }
        bad("Invalid regular expression");
      case 'w': out.push_back({SYNTAX, 2}); return true;
      case 'W': out.push_back({NSYNTAX, 2}); return true;
      case 's':
      case 'S': {
        if (i >= p.size()) bad("Premature end of regular expression");
        int cls = syntax_code(p[i++]);
        out.push_back({d == 's' ? SYNTAX : NSYNTAX, cls});
        return true;
      }
      case 'c':
      case 'C': {
        if (i >= p.size()) bad("Premature end of regular expression");
        out.push_back({d == 'c' ? CATEGORY : NCATEGORY, int32_t(p[i++])});
        return true;
      }
      default:
        if (d >= '1' && d <= '9') {
          int g = int(d - '0');
          // regex-emacs.c: no such group yet, or one that is still open.
          if (g >= next_group || std::find(open_groups.begin(), open_groups.end(), g) != open_groups.end())
            bad("Invalid back reference");
          out.push_back({BACKREF, g});
          return true;
        }
        out.push_back({CHAR, int32_t(d)});
        return true;
    }
  }

  // \(?= \(?! \(?<= \(?<!: what is in it is a program of its own (i is past the "?").
  void look(Prog& out) {
    auto lk = std::make_shared<Regex::Look>();
    if (at('<')) { ++i; lk->behind = true; }
    lk->negated = p[i++] == '!';
    Prog inner = alt(false);
    i += 2;   // skip \)
    lk->reach = 0;
    for (const auto& in : inner) {
      if (in.op == LOOP_MARK || in.op == BACKREF) { lk->reach = 1000; break; }
      if (in.op == CHAR || in.op == ANY || in.op == SET || in.op == NSET || in.op == SYNTAX || in.op == NSYNTAX ||
          in.op == CATEGORY || in.op == NCATEGORY)
        ++lk->reach;
    }
    if (lk->behind) inner.push_back({AT_LIMIT});
    inner.push_back({MATCH});
    lk->re.prog_ = std::move(inner);
    lk->re.sets_ = re.sets_;
    lk->re.looks_ = re.looks_;
    lk->re.ngroups_ = re.ngroups_;
    lk->re.nregs_ = re.nregs_;
    lk->re.fold_ = re.fold_;
    re.looks_.push_back(std::move(lk));
    out.push_back({LOOK, int32_t(re.looks_.size() - 1)});
  }

  static int syntax_code(int64_t c) {
    switch (c) {
      case '-': case ' ': return 0;
      case '.': return 1;
      case 'w': return 2;
      case '_': return 3;
      case '(': return 4;
      case ')': return 5;
      case '"': return 7;
      case '\\': return 9;
      case '<': return 11;
      case '>': return 12;
      case '\'': return 6;
      case '$': return 8;
      case '/': return 10;
      case '@': return 13;
      case '!': return 14;
      case '|': return 15;
      // syntax.c syntax_spec_code: 0377 for anything else, a class no
      // character has.
      default: return 0377;
    }
  }

  void parse_set(Prog& out) {
    Regex::CharSet cs;
    bool neg = false;
    if (at('^')) { ++i; neg = true; }
    bool first = true;
    for (;;) {
      if (i >= p.size()) bad("Unmatched [ or [^");
      int64_t c = p[i];
      if (c == ']' && !first) { ++i; break; }
      first = false;
      if (c == '[' && i + 1 < p.size() && p[i + 1] == ':') {
        size_t j = i + 2;
        std::string name;
        while (j < p.size() && p[j] != ':') name.push_back(char(p[j++]));
        if (j + 1 < p.size() && p[j + 1] == ']') {
          static const std::pair<const char*, uint32_t> names[] = {
              {"alpha", C_ALPHA}, {"alnum", C_ALNUM}, {"digit", C_DIGIT}, {"xdigit", C_XDIGIT},
              {"space", C_SPACE}, {"word", C_WORD}, {"punct", C_PUNCT}, {"upper", C_UPPER},
              {"lower", C_LOWER}, {"blank", C_BLANK}, {"graph", C_GRAPH}, {"print", C_PRINT},
              {"cntrl", C_CNTRL}, {"ascii", C_ASCII}, {"nonascii", C_NONASCII},
              {"multibyte", C_MULTIBYTE}, {"unibyte", C_UNIBYTE}};
          bool ok = false;
          for (auto& [n, bit] : names) if (name == n) { cs.classes |= bit; ok = true; }
          if (!ok) bad("Invalid character class name");
          i = j + 2;
          continue;
        }
      }
      ++i;
      if (at('-') && i + 1 < p.size() && p[i + 1] != ']') {
        int64_t hi = p[i + 1];
        i += 2;
        // regex-emacs.c: a range from a (non-ASCII) multibyte char to a
        // raw-byte char is empty; an ASCII..raw-byte range covers ASCII
        // up to 127 and then the raw bytes from 128.
        auto byte8 = [](int64_t x) { return x >= 0x3FFF80 && x <= 0x3FFFFF; };
        if (byte8(hi) && c >= 0x80 && !byte8(c)) continue;
        if (c <= hi) {
          if (c < 128) {
            int64_t ch = std::min<int64_t>(127, hi);
            cs.ranges.push_back({c, ch});
            c = byte8(hi) ? 0x3FFF80 : ch + 1;
          }
          if (c <= hi) cs.ranges.push_back({c, hi});
        }
        continue;
      }
      cs.ranges.push_back({c, c});
    }
    cs.settle();
    re.sets_.push_back(std::move(cs));
    out.push_back({neg ? NSET : SET, int32_t(re.sets_.size() - 1)});
  }
};

// regex-emacs.c regex_compile with WHITESPACE_REGEXP (search-spaces-regexp):
// each run of literal spaces in the pattern -- not inside a bracket
// expression, not part of an escape such as "\\s ", and not followed by a
// repetition operator -- is replaced by the whitespace regexp's text.
static std::vector<int64_t> substitute_spaces(const std::vector<int64_t>& p, const std::vector<int64_t>& ws) {
  std::vector<int64_t> out;
  size_t i = 0, n = p.size();
  while (i < n) {
    int64_t c = p[i];
    if (c == '\\') {
      out.push_back(c);
      if (i + 1 < n) {
        int64_t d = p[i + 1];
        out.push_back(d);
        i += 2;
        // \sC \SC \cC \CC take one more char, which may be a space.
        if ((d == 's' || d == 'S' || d == 'c' || d == 'C') && i < n) out.push_back(p[i++]);
      } else {
        ++i;
      }
      continue;
    }
    if (c == '[') {
      // Copy the bracket expression verbatim.
      out.push_back(p[i++]);
      if (i < n && p[i] == '^') out.push_back(p[i++]);
      if (i < n && p[i] == ']') out.push_back(p[i++]);
      while (i < n && p[i] != ']') {
        if (p[i] == '[' && i + 1 < n && p[i + 1] == ':') {
          size_t j = i + 2;
          while (j + 1 < n && !(p[j] == ':' && p[j + 1] == ']')) ++j;
          if (j + 1 < n) {
            for (; i <= j + 1; ++i) out.push_back(p[i]);
            continue;
          }
        }
        out.push_back(p[i++]);
      }
      if (i < n) out.push_back(p[i++]);
      continue;
    }
    if (c == ' ') {
      size_t j = i;
      while (j < n && p[j] == ' ') ++j;
      bool rep = j < n && (p[j] == '*' || p[j] == '+' || p[j] == '?' ||
                           (p[j] == '\\' && j + 1 < n && p[j + 1] == '{'));
      if (rep) {
        for (; i < j; ++i) out.push_back(' ');
      } else {
        out.insert(out.end(), ws.begin(), ws.end());
        i = j;
      }
      continue;
    }
    out.push_back(p[i++]);
  }
  return out;
}

std::shared_ptr<Regex> Regex::compile(Value pattern, bool fold) {
  using Cache = std::unordered_map<std::string, std::shared_ptr<Regex>>;
  static Cache cache[2];
  const String* ps = xstring(pattern);
  const std::string_view pv = ps->sv();
  const char kind = ps->multibyte() ? 'M' : 'U';   // same bytes, different chars
  Value wsv = find_symbol_value(Q<"search-spaces-regexp">);
  bool ws = stringp(wsv) && pv.find(' ') != std::string_view::npos;
  // The patterns asked for over and over are the same strings: where one was
  // found last time is looked at first, and compared, not copied and hashed.
  static const Cache::value_type* recent[2][1024];
  const auto at = reinterpret_cast<uintptr_t>(pv.data());
  const Cache::value_type*& last = recent[fold ? 1 : 0][((at >> 3) ^ (at >> 13) ^ pv.size()) & 1023];
  if (!ws && last && last->first.size() == pv.size() + 1 && last->first.back() == kind && last->first.starts_with(pv)) return last->second;
  std::string key(pv);
  key.push_back(kind);
  if (ws) {
    key.push_back('\0');
    key.append(xstring(wsv)->sv());
  }
  auto& c = cache[fold ? 1 : 0];
  if (auto it = c.find(key); it != c.end()) {
    if (!ws) last = &*it;
    return it->second;
  }
  auto re = std::make_shared<Regex>();
  re->fold_ = fold;
  std::vector<int64_t> chars = string_to_chars(pattern);
  // A unibyte pattern's bytes >= 0x80 stand for raw-byte chars.
  if (!xstring(pattern)->multibyte())
    for (int64_t& c : chars) if (c >= 0x80) c += 0x3FFF00;
  if (ws) chars = substitute_spaces(chars, string_to_chars(wsv));
  RegexCompiler rc{*re, chars};
  auto prog = rc.alt(true);
  if (rc.i < chars.size()) bad("Unmatched ) or \\)");
  re->prog_ = std::move(prog);
  re->prog_.push_back({MATCH});
  re->anchored_start_ = !re->prog_.empty() && re->prog_[0].op == BUFBEG;
  re->anchored_point_ = !re->prog_.empty() && re->prog_[0].op == POINT;
  re->compute_fastmap();
  if (c.size() > 4096) {
    c.clear();
    std::fill_n(recent[fold ? 1 : 0], 1024, nullptr);
  }
  const auto put = c.emplace(std::move(key), re).first;
  if (!ws) last = &*put;
  return re;
}

// ------------------------------------------------------------ matcher
static inline int syn_at(const Subject& s, int64_t i) {
  int64_t c = s.text[size_t(i)];
  if (s.prop_buf) [[unlikely]] return syntax_class_in(s, i, c);
  return syntax_class_of(c);
}
static bool word_at(const Subject& s, int64_t i) {
  return i >= 0 && i < int64_t(s.text.size()) && syn_at(s, i) == 2;
}
static bool symc_at(const Subject& s, int64_t i) {
  if (i < 0 || i >= int64_t(s.text.size())) return false;
  int k = syn_at(s, i);
  return k == 2 || k == 3;
}

// regex-emacs.c posix_backtracking: in POSIX mode keep backtracking after a
// match and return the longest one (the first found among equal lengths).
bool regex_posix_mode = false;

bool Regex::match_at(const Subject& s, int64_t start, int64_t limit, std::vector<int64_t>& groups) const {
  struct Choice { int32_t pc; int64_t pos; int32_t undo_reg; int64_t undo_val; };
  // Scratch reused across calls (a search tries thousands of positions).
  // One set per nesting depth: syntax-propertize can run Lisp that searches.
  struct Scratch { std::vector<int64_t> regs; std::vector<Choice> stack; };
  static thread_local std::vector<std::unique_ptr<Scratch>> pool;
  static thread_local size_t depth = 0;
  struct Lease {
    Scratch* s;
    Lease() {
      if (depth == pool.size()) pool.push_back(std::make_unique<Scratch>());
      s = pool[depth++].get();
    }
    ~Lease() { --depth; }
  } lease;
  // Registers: 2*ngroups capture slots, then loop marks.
  int nreg = 2 * ngroups_ + nregs_;
  std::vector<int64_t>& regs = lease.s->regs;
  regs.assign(size_t(nreg), -1);
  std::vector<Choice>& stack = lease.s->stack;
  stack.clear();
  stack.push_back({0, start, -1, 0});
  bool posix = regex_posix_mode, found = false;
  int64_t best_end = -1;
  const auto& text = s.text;
  const Folding* const fd = fold_ ? &folding() : nullptr;
  auto eqc = [&](int64_t a, int64_t b) {
    extern int64_t canon_char(int64_t);
    if (a == b) return true;
    if (!fd) return false;
    return (uint64_t(a) < 256 ? fd->canon[a] : canon_char(a)) == (uint64_t(b) < 256 ? fd->canon[b] : canon_char(b));
  };
  int64_t steps = 0;
  while (!stack.empty()) {
    Choice ch = stack.back();
    stack.pop_back();
    if (ch.pc < 0) {   // undo record
      regs[size_t(ch.undo_reg)] = ch.undo_val;
      continue;
    }
    int32_t pc = ch.pc;
    int64_t pos = ch.pos;
    for (;;) {
      if (++steps > 200000000) xsignal1(Qerror, make_string_auto("Stack overflow in regexp matcher"));
      const Inst& in = prog_[size_t(pc)];
      bool ok = true;
      switch (in.op) {
        case CHAR:
          if (pos < limit && eqc(text[size_t(pos)], in.a)) { ++pos; ++pc; } else ok = false;
          break;
        case ANY:
          if (pos < limit && text[size_t(pos)] != U'\n') { ++pos; ++pc; } else ok = false;
          break;
        case SET:
          if (pos < limit && sets_[size_t(in.a)].test(text[size_t(pos)], fold_)) { ++pos; ++pc; } else ok = false;
          break;
        case NSET:
          if (pos < limit && !sets_[size_t(in.a)].test(text[size_t(pos)], fold_)) { ++pos; ++pc; } else ok = false;
          break;
        case SPLIT:
          stack.push_back({pc + in.b, pos, -1, 0});
          pc += in.a;
          break;
        case JMP: pc += in.a; break;
        case SAVE:
          stack.push_back({-1, 0, in.a, regs[size_t(in.a)]});
          regs[size_t(in.a)] = pos;
          ++pc;
          break;
        case LOOP_MARK: {
          int r = 2 * ngroups_ + in.a;
          stack.push_back({-1, 0, r, regs[size_t(r)]});
          regs[size_t(r)] = pos;
          ++pc;
          break;
        }
        case LOOP_CHECK: {
          int r = 2 * ngroups_ + in.a;
          pc += regs[size_t(r)] == pos ? in.b : 1;   // empty iteration: leave the loop
          break;
        }
        case BOL:
          if (pos == 0 || text[size_t(pos - 1)] == U'\n') ++pc; else ok = false;
          break;
        // regex-emacs.c AT_STRINGS_END is the end of the text (end2), not
        // the stop position that bounds how far a match may extend.
        case EOL:
          if (pos == int64_t(text.size()) || text[size_t(pos)] == U'\n') ++pc; else ok = false;
          break;
        case BUFBEG: if (pos == 0) ++pc; else ok = false; break;
        case BUFEND: if (pos == int64_t(text.size())) ++pc; else ok = false; break;
        case POINT: if (pos == s.point) ++pc; else ok = false; break;
        case WORDB:
        case NWORDB: {
          // Case 1: at the beginning or end of the subject \b matches.
          bool at_edge = pos == 0 || pos == int64_t(text.size());
          bool w1 = !at_edge && word_at(s, pos - 1), w2 = !at_edge && word_at(s, pos);
          extern bool word_boundary_p(int64_t c1, int64_t c2);   // prims/fns_extra.cpp
          // Case 3: two word chars of different scripts (WORD_BOUNDARY_P).
          bool bound = at_edge || w1 != w2 ||
                       (w1 && text[size_t(pos - 1)] >= 0x80 && text[size_t(pos)] >= 0x80 &&
                        word_boundary_p(text[size_t(pos - 1)], text[size_t(pos)]));
          if (bound == (in.op == WORDB)) ++pc; else ok = false;
          break;
        }
        case WORDBEG:
          if (!word_at(s, pos - 1) && word_at(s, pos)) ++pc; else ok = false;
          break;
        case WORDEND:
          if (word_at(s, pos - 1) && !word_at(s, pos)) ++pc; else ok = false;
          break;
        case SYMBEG:
          if (!symc_at(s, pos - 1) && symc_at(s, pos)) ++pc; else ok = false;
          break;
        case SYMEND:
          if (symc_at(s, pos - 1) && !symc_at(s, pos)) ++pc; else ok = false;
          break;
        case SYNTAX:
          if (pos < limit && syn_at(s, pos) == in.a) { ++pos; ++pc; } else ok = false;
          break;
        case NSYNTAX:
          if (pos < limit && syn_at(s, pos) != in.a) { ++pos; ++pc; } else ok = false;
          break;
        case CATEGORY:
        case NCATEGORY: {
          if (pos >= limit) { ok = false; break; }
          int64_t c = text[size_t(pos)];
          bool hit = char_has_category(c, in.a);
          if (hit == (in.op == CATEGORY)) { ++pos; ++pc; } else ok = false;
          break;
        }
        case BACKREF: {
          int64_t b = regs[size_t(2 * in.a)], e = regs[size_t(2 * in.a + 1)];
          if (b < 0 || e < 0) { ok = false; break; }
          int64_t len = e - b;
          if (pos + len > limit) { ok = false; break; }
          for (int64_t k = 0; k < len && ok; ++k) ok = eqc(text[size_t(b + k)], text[size_t(pos + k)]);
          if (ok) { pos += len; ++pc; }
          break;
        }
        case AT_LIMIT: if (pos == limit) ++pc; else ok = false; break;
        case LOOK: {
          const Look& lk = *looks_[size_t(in.a)];
          const bool was = std::exchange(regex_posix_mode, false);
          std::vector<int64_t> got;
          bool hit = false;
          if (!lk.behind) hit = lk.re.match_at(s, pos, int64_t(text.size()), got);
          else
            for (int64_t b = pos; !hit && b >= std::max<int64_t>(0, pos - lk.reach); --b) hit = lk.re.match_at(s, b, pos, got);
          regex_posix_mode = was;
          if (hit == lk.negated) { ok = false; break; }
          if (hit)   // the groups in it are the pattern's
            for (size_t g = 2; g < got.size(); ++g)
              if (got[g] >= 0) {
                stack.push_back({-1, 0, int32_t(g), regs[g]});
                regs[g] = got[g];
              }
          ++pc;
          break;
        }
        case MATCH:
          if (!posix || pos > best_end) {
            groups.assign(regs.begin(), regs.begin() + 2 * ngroups_);
            groups[0] = start;
            groups[1] = pos;
            best_end = pos;
            found = true;
          }
          if (!posix || pos == limit) return true;   // nothing can be longer
          ok = false;
          break;
      }
      if (!ok) break;
    }
  }
  return found;
}

// regex-emacs.c re_compile_fastmap: the characters a match can start with.
// Conservative: anything syntax- or category-dependent, a back reference,
// or a possible empty match turns the map off (every position is tried).
void Regex::compute_fastmap() {
  // the second of two literal characters a match begins with, when it does
  lit2_ = -1;
  {
    size_t i = 0;
    while (i < prog_.size() && prog_[i].op == SAVE) ++i;
    if (i + 1 < prog_.size() && prog_[i].op == CHAR && prog_[i + 1].op == CHAR) lit2_ = prog_[i + 1].a;
  }
  fast_all_ = false;
  fast_high_ = false;
  for (auto& w : fast_lo_) w = 0;
  auto add = [&](int64_t c) {
    if (c >= 0 && c < 256) fast_lo_[c >> 6] |= uint64_t(1) << (c & 63);
    else fast_high_ = true;
  };
  constexpr uint32_t kSyntaxClasses = C_SPACE | C_WORD | C_PUNCT;
  std::vector<char> seen(prog_.size(), 0);
  std::vector<int32_t> todo{0};
  while (!todo.empty() && !fast_all_) {
    int32_t pc = todo.back();
    todo.pop_back();
    if (pc < 0 || size_t(pc) >= prog_.size() || seen[size_t(pc)]) continue;
    seen[size_t(pc)] = 1;
    const Inst& in = prog_[size_t(pc)];
    switch (in.op) {
      case CHAR:
        add(in.a);
        if (in.a >= 256) high_char_ = true;   // folded, it may equal a low char (K-sign ~ k)
        break;
      case ANY:
        for (int c = 0; c < 256; ++c) if (c != '\n') add(c);
        fast_high_ = true;
        break;
      case SET:
      case NSET: {
        const CharSet& cs = sets_[size_t(in.a)];
        if (cs.classes & kSyntaxClasses) { fast_all_ = true; break; }
        for (int c = 0; c < 256; ++c)
          if (cs.test(c, fold_) == (in.op == SET)) add(c);
        fast_high_ = true;
        break;
      }
      case SPLIT: todo.push_back(pc + in.a); todo.push_back(pc + in.b); break;
      case JMP: todo.push_back(pc + in.a); break;
      case LOOP_CHECK: todo.push_back(pc + 1); todo.push_back(pc + in.b); break;
      case SAVE: case LOOP_MARK: case BOL: case EOL: case BUFBEG: case BUFEND: case POINT:
      case WORDB: case NWORDB: case WORDBEG: case WORDEND: case SYMBEG: case SYMEND: case LOOK: case AT_LIMIT:
        todo.push_back(pc + 1);   // zero width
        break;
      case SYNTAX: case NSYNTAX: case CATEGORY: case NCATEGORY: case BACKREF: case MATCH:
        fast_all_ = true;
        break;
    }
  }
}

int64_t Regex::match_any(const Subject& s, int64_t start, int64_t last_start, int64_t limit,
                         std::vector<int64_t>& groups) const {
  if (start <= last_start) {
    for (int64_t p = start; p <= last_start; ++p)
      if (match_at(s, p, limit, groups)) return p;
  } else {
    for (int64_t p = start; p >= last_start; --p)
      if (match_at(s, p, limit, groups)) return p;
  }
  return -1;
}

int64_t Regex::search(const Subject& s, int64_t start, int64_t last_start, int64_t limit,
                      std::vector<int64_t>& groups) const {
  const auto& text = s.text;
  if (start <= last_start) {
    // \` or \= first: one place can match, whatever else is true of the
    // pattern (regex-emacs.c re_search_2's begbuf case). Without this a folded
    // pattern with a non-ASCII first character was tried at every position:
    // auto-coding-regexp-alist's seven, over all of a 23 MB file at each save.
    if (anchored_start_) return start == 0 && match_at(s, 0, limit, groups) ? 0 : -1;
    if (anchored_point_) {
      if (s.point < start || s.point > last_start) return -1;
      return match_at(s, s.point, limit, groups) ? s.point : -1;
    }
  }
  if (!fast_all_ && fold_ && high_char_) return match_any(s, start, last_start, limit, groups);
  if (!fast_all_ && fold_) {
    // Folded: a char may start a match if its canonical form does. The
    // canon table is the current buffer's; the folded map is cached per
    // table (rebuilt only when a buffer with another table searches).
    if (const Folding& f = folding(); fold_gen_ != f.gen) {
      fold_gen_ = f.gen;
      for (int w = 0; w < 4; ++w) fold_lo_[w] = fast_lo_[w] | f.beyond[w];
      for (int w = 0; w < 4; ++w)
        for (uint64_t m = fast_lo_[w]; m != 0; m &= m - 1)
          if (const int64_t k = f.canon[w * 64 + std::countr_zero(m)]; k >= 0 && k < 256)
            for (int j = 0; j < 4; ++j) fold_lo_[j] |= f.same[k][j];
    }
  }
  const uint64_t* lo = fold_ ? fold_lo_ : fast_lo_;
  const bool high = fast_high_ || fold_;   // non-ASCII case pairs: always tried
  auto may_start = [&](int64_t p) {
    if (fast_all_) return true;
    if (p >= limit) return false;   // a match needs a character
    const uint64_t c = uint64_t(text[size_t(p)]);
    return c < 256 ? ((lo[c >> 6] >> (c & 63)) & 1) != 0 : high;
  };
  if (start <= last_start) {
    if (fast_all_) return match_any(s, start, last_start, limit, groups);
    // A pattern that begins with two literal characters (every plain search
    // does): a place whose next character cannot be the second is passed
    // without starting the matcher. "</head>" in C++ met every `<'.
    uint64_t sec[4] = {};
    const bool use2 = lit2_ >= 0;
    if (use2 && !fold_) {
      if (lit2_ < 256) sec[lit2_ >> 6] |= uint64_t(1) << (lit2_ & 63);
    } else if (use2) {
      extern int64_t canon_char(int64_t);
      if (const Folding& f = folding(); second_gen_ != f.gen) {
        second_gen_ = f.gen;
        const int64_t want = canon_char(lit2_);
        for (int w = 0; w < 4; ++w) second_lo_[w] = 0;
        for (int c = 0; c < 256; ++c)
          if (c == lit2_ || f.canon[c] == want) second_lo_[c >> 6] |= uint64_t(1) << (c & 63);
      }
      for (int w = 0; w < 4; ++w) sec[w] = second_lo_[w];
    }
    // Skip positions no match can start at with a tight scan over the map.
    const int64_t end = std::min(last_start, limit - 1);
    // Four or fewer characters can start a match (a literal, folded or not;
    // most keywords): blocks with none of them are passed over 32 at a step,
    // compared in the processor's wide registers, not looked up one by one.
    // (With the second character known too, a place must have both: " \n" is
    // not in a block for having a space. What is not ASCII counts as a hit
    // wherever it may be one; the loop below looks properly.)
    const auto few_of = [](const uint64_t* set, char32_t* out) {
      int k = 0;
      for (int w = 0; w < 4; ++w)
        for (uint64_t m = set[w]; m != 0; m &= m - 1, ++k) {
          if (k == 4) return 5;
          out[k] = char32_t(w * 64 + std::countr_zero(m));
        }
      for (int j = k; j < 4; ++j) out[j] = k > 0 ? out[0] : ~char32_t(0);
      return k;
    };
    char32_t few[4] = {}, few2[4] = {};
    const int nfirst = end - start >= 32 ? few_of(lo, few) : 5;   // (a short text has no such block)
    const bool skip = nfirst <= 4 && (nfirst >= 1 || high);
    const bool pairs = skip && use2 && few_of(sec, few2) <= 4;
    const uint32_t other = high ? 1 : 0;
    int64_t p = start;
    const auto through = [&]<class C>(const C* t, size_t, size_t to) {   // the piece P is in: true when something matched
      // (in bytes of the text's own width, as many as a register holds of them: what is not ASCII is no byte of the text)
      using Is = std::conditional_t<sizeof(C) == 1, uint8_t, uint32_t>;
      const auto as = [](const char32_t* s, C* o) { for (int k = 0; k < 4; ++k) o[k] = C(s[k]); };
      C want[4], want2[4];
      as(few, want), as(few2, want2);
      const Is odd = Is(other);
      const int64_t stop = std::min<int64_t>(end, int64_t(to) - 1);
      while (p <= stop) {
        int64_t upto = stop;
        if (skip) {
          const auto in = [](C c, const C* set) { return Is(Is(c == set[0]) | Is(c == set[1]) | Is(c == set[2]) | Is(c == set[3])); };
          const auto beyond = [](C c) { return Is(sizeof(C) > 1 && c > C(0x7f)); };
          while (stop - p >= 32) {
            Is hit = 0;
            if (pairs)
              for (int k = 0; k < 32; ++k) {
                const C c = t[p + k], d = t[p + k + 1];
                hit = Is(hit | ((in(c, want) | (odd & beyond(c))) & (in(d, want2) | beyond(d))));
              }
            else
              for (int k = 0; k < 32; ++k) {
                const C c = t[p + k];
                hit = Is(hit | in(c, want) | (odd & beyond(c)));
              }
            if (hit != 0) break;
            p += 32;
          }
          upto = std::min<int64_t>(stop, p + 31);
        }
        for (; p <= upto; ++p) {
          uint64_t c = uint64_t(t[p]);
          if (text.raw != 0 && c - 0x80 < 0x80) c += text.raw;
          if (c < 256 ? !((lo[c >> 6] >> (c & 63)) & 1) : !high) continue;
          if (use2 && p + 1 < limit) {
            const uint64_t c2 = uint64_t(text[size_t(p + 1)]);
            if (c2 < 256 && !((sec[c2 >> 6] >> (c2 & 63)) & 1)) continue;
          }
          if (match_at(s, p, limit, groups)) return true;
        }
      }
      return false;
    };
    while (p <= end)
      if (text.stretch(size_t(p), through)) return p;
  } else {
    for (int64_t p = start; p >= last_start; --p)
      if (may_start(p) && match_at(s, p, limit, groups)) return p;
  }
  return -1;
}

}  // namespace el
