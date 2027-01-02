// editor/search.cpp — string-match, buffer searches, match data, replace-match, syntax.
#include <algorithm>
#include <memory>
#include "gc/heap.hpp"
#include "editor/buffer.hpp"
#include "editor/regex.hpp"
#include "prims/defun.hpp"
#include "prims/strings.hpp"

namespace el {

int syntax_class_of(int64_t c);   // prims/unidata.cpp

// ------------------------------------------------------------ syntax
static const char kClassChars[] = " .w_()'\"$\\/<>@!|";

// ------------------------------------------------------------ match data
static std::vector<int64_t> match_regs;   // -1 = unset
static Value match_object = Qnil;         // string, buffer, or nil
static Value match_buffer = Qnil;

void mark_search_roots(Tracer& t) {
  t.mark(match_object);
  t.mark(match_buffer);
}

// Match data is per Lisp thread (runtime/thread.cpp swaps it).
struct MatchState { std::vector<int64_t> regs; Value object = Qnil, buffer = Qnil; };
void save_match_state(MatchState& m) {
  m.regs.swap(match_regs);
  match_regs.clear();
  m.object = match_object;
  m.buffer = match_buffer;
}
void restore_match_state(const MatchState& m) {
  match_regs = m.regs;
  match_object = m.object;
  match_buffer = m.buffer;
}

static bool case_fold() {
  Value v = find_symbol_value(Q<"case-fold-search">);
  return !nilp(v) && !(v == Qunbound);
}

static std::u32string to_u32(Value s) {
  std::u32string out;
  // regex-emacs.c: a unibyte subject's bytes >= 0x80 are raw-byte chars.
  bool uni = !xstring(s)->multibyte();
  for (int64_t c : string_to_chars(s)) out.push_back(char32_t(uni && c >= 0x80 ? c + 0x3FFF00 : c));
  return out;
}

// The last string searched, decoded. split-string, replace-regexp-in-string
// and every tokenizer call string-match on one string with a moving START:
// decoding it each time made those loops quadratic (100k file names took
// minutes). Reused for the same string object while nothing could have
// changed it: no collection since (its address may be reused), no in-place
// write (aset, clear-string: string_mutations), same data and size.
// A long string and a short one are kept apart: a parser that goes through a
// page matches names and numbers in between, and the page stays decoded.
static std::shared_ptr<const std::u32string> subject_of(Value s) {
  struct Kept {
    Value obj = Qnil;
    const uint8_t* data = nullptr;
    int64_t size = -1, size_byte = -2;
    uint64_t gcs = ~0ULL, muts = ~0ULL;
    std::shared_ptr<const std::u32string> text;
  };
  static Kept kept[2];
  const String* st = xstring(s);
  auto& [obj, data, size, size_byte, gcs, muts, text] = kept[st->size > 2000];
  const bool same = text && s == obj && st->data == data && st->size == size && st->size_byte == size_byte &&
                    gc_count == gcs && string_mutations == muts;
  if (!same) {
    text = std::make_shared<const std::u32string>(to_u32(s));
    obj = s;
    data = st->data;
    size = st->size;
    size_byte = st->size_byte;
    gcs = gc_count;
    muts = string_mutations;
  }
  return text;   // shared: a search that runs Lisp (syntax tables) may replace the cache
}

static void set_match(const std::vector<int64_t>& g, int64_t offset, Value obj) {
  match_regs = g;
  for (auto& x : match_regs)
    if (x >= 0) x += offset;
  match_object = obj;
}

static Value string_match(Value re, Value str, Value start, bool modify) {
  check_string(re);
  check_string(str);
  auto rx = Regex::compile(re, case_fold());
  const auto held = subject_of(str);
  const std::u32string& text = *held;
  int64_t n = int64_t(text.size());
  int64_t st = 0;
  if (!nilp(start)) {
    st = as<Fixnum>(start).get();
    if (st < 0) st += n;
    if (st < 0 || st > n) args_out_of_range(str, start);
  }
  Subject s{text};
  std::vector<int64_t> g;
  int64_t pos = rx->search(s, st, n, n, g);
  if (pos < 0) return Qnil;
  if (modify) set_match(g, 0, str);
  return make_fixnum(pos);
}

// Search the accessible region of the current buffer.
// A string looked for as it is written (search-forward, search-backward) is
// found by the far end of the place it is tried at, a pattern's length at a
// time where that character is not in it (Horspool).  As a quoted regexp it
// was tried wherever its first character stood: at every line of a file of
// lines that begin alike.  Returns where it starts (an index into T), or -1.
// Forward: the first start in [START, LIM - length].  Backward: the last in
// [LIM, START - length].
static int64_t literal_find(const TextView& t, const std::u32string& pat, bool fold, int64_t start, int64_t lim, bool forward) {
  extern int64_t canon_char(int64_t);
  const int64_t m = int64_t(pat.size());
  // (the case table's first 256, kept while it is the same table: as the regexp matcher keeps its own)
  extern const void* canon_table_id();
  static char32_t low[256];
  static const void* low_of = reinterpret_cast<const void*>(1);
  if (fold && low_of != canon_table_id()) {
    low_of = canon_table_id();
    for (int c = 0; c < 256; ++c) low[c] = char32_t(canon_char(c));
  }
  const auto canon = [&](char32_t c) -> char32_t { return !fold ? c : c < 256 ? low[c] : char32_t(canon_char(c)); };
  std::u32string p(pat);
  for (char32_t& c : p) c = canon(c);
  int64_t skip[256];
  for (int64_t& k : skip) k = m;
  if (forward) {
    for (int64_t i = 0; i + 1 < m; ++i) skip[p[size_t(i)] & 255] = m - 1 - i;
    // A short string's length is a short step: 32 places at a time are passed
    // over where none has both its first character and its last (or something
    // beyond ASCII, which may fold to either), in the processor's wide registers.
    char32_t first[2], final[2];
    const auto spelled = [&](char32_t c, char32_t* out) {   // the ASCII that reads as C: one, or two cases
      int n = 0;
      out[0] = out[1] = c;
      if (!fold) return true;
      for (int a = 0; a < 128; ++a)
        if (low[a] == c) {
          if (n == 2) return false;
          out[n++] = char32_t(a);
          if (n == 1) out[1] = out[0];
        }
      return true;
    };
    bool wide = m <= 16;
    const uint32_t other = fold ? 1 : 0;
    // the places before this one have been looked at; not made ready for a find close by (`return' again and again)
    int64_t looked = start + 200;
    first[0] = ~char32_t(0);
    int64_t at = start;
    // Where the text lies in one piece (all of it but at the gap), by its own address, in characters of its own
    // width: 1 when P is found, at AT; 0 when it is not in it; -1 when the piece is too short.
    const auto through = [&]<class C>(const C* d, size_t, size_t to) {
      using Is = std::conditional_t<sizeof(C) == 1, uint8_t, uint32_t>;
      const int64_t piece = std::min<int64_t>(int64_t(to), lim);
      if (t.raw == 0 && at + m <= piece) {
        const char32_t want = p[size_t(m - 1)];
        while (at + m <= piece) {
          if (wide && at >= looked) {
            if (first[0] == ~char32_t(0) && !(spelled(p[0], first) && spelled(p[size_t(m - 1)], final))) { wide = false; continue; }
            for (; at + 31 + m <= piece; at += 32) {
              const C *a = d + at, *z = a + (m - 1);
              const C a0 = C(first[0]), a1 = C(first[1]), z0 = C(final[0]), z1 = C(final[1]);
              const auto beyond = [&](C c) { return Is(sizeof(C) > 1 && c > C(0x7f) ? other : 0); };
              Is hit = 0;
              for (int k = 0; k < 32; ++k)
                hit = Is(hit | ((Is(a[k] == a0) | Is(a[k] == a1) | beyond(a[k])) & (Is(z[k] == z0) | Is(z[k] == z1) | beyond(z[k]))));
              if (hit != 0) break;
            }
            looked = at + 32;
          }
          if (at + m > piece) break;
          const char32_t c = char32_t(d[at + m - 1]);
          const char32_t last = !fold ? c : c < 256 ? low[c] : char32_t(canon_char(c));
          if (last == want) {
            int64_t k = m - 2;
            while (k >= 0 && canon(char32_t(d[at + k])) == p[size_t(k)]) --k;
            if (k < 0) return 1;
          }
          at += skip[last & 255];
        }
        return 0;
      }
      return -1;
    };
    while (at + m <= lim) {
      const int hit = t.stretch(size_t(at), through);
      if (hit > 0) return at;
      if (hit == 0) continue;
      const char32_t last = canon(t[size_t(at + m - 1)]);
      if (last == p[size_t(m - 1)]) {
        int64_t k = m - 2;
        while (k >= 0 && canon(t[size_t(at + k)]) == p[size_t(k)]) --k;
        if (k < 0) return at;
      }
      at += skip[last & 255];
    }
    return -1;
  }
  for (int64_t i = m - 1; i >= 1; --i) skip[p[size_t(i)] & 255] = i;
  int64_t at = start - m;
  const auto through = [&](const auto* d, size_t from, size_t) {
    const int64_t piece = std::max<int64_t>(int64_t(from), lim);
    if (t.raw == 0 && at >= piece) {
      while (at >= piece) {
        const char32_t c = char32_t(d[at]);
        const char32_t first = !fold ? c : c < 256 ? low[c] : char32_t(canon_char(c));
        if (first == p[0]) {
          int64_t k = 1;
          while (k < m && canon(char32_t(d[at + k])) == p[size_t(k)]) ++k;
          if (k == m) return 1;
        }
        at -= skip[first & 255];
      }
      return 0;
    }
    return -1;
  };
  while (at >= lim) {
    const int hit = t.stretch(size_t(at + m - 1), through);   // (the piece the place's far end is in)
    if (hit > 0) return at;
    if (hit == 0) continue;
    const char32_t first = canon(t[size_t(at)]);
    if (first == p[0]) {
      int64_t k = 1;
      while (k < m && canon(t[size_t(at + k)]) == p[size_t(k)]) ++k;
      if (k == m) return at;
    }
    at -= skip[first & 255];
  }
  return -1;
}

static Value buffer_search(Value re, Value bound, Value noerror, Value count, bool forward, bool regexp) {
  BufferObj* b = current_buffer();
  int64_t n = count.bits && !nilp(count) ? as<Fixnum>(count).get() : 1;
  if (n < 0) { forward = !forward; n = -n; }
  int64_t lim;
  if (nilp(bound)) lim = forward ? b->zv : b->begv;
  else {
    lim = position_arg(bound);
    if (forward ? lim < b->pt : lim > b->pt) error("Invalid search bound (wrong side of point)");
    lim = std::clamp(lim, b->begv, b->zv);
  }
  // The text where it lies, around the gap. regex-emacs.c: in a unibyte buffer
  // bytes >= 0x80 are raw-byte chars (read as such, not copied to be).
  TextView view = b->text.view(size_t(b->begv - 1), size_t(b->zv - 1));
  if (!b->multibyte) view.raw = 0x3FFF00;
  if (!regexp && xstring(re)->size == 0) {   // search.c search_buffer: nothing to find is found where point is, however often
    set_match({b->pt - b->begv, b->pt - b->begv}, b->begv, current_buffer_value());
    return make_fixnum(b->pt);
  }
  if (!regexp && xstring(re)->size > 0) {
    // (plain characters only: a raw byte in multibyte text is the regexp matcher's to read.
    // A unibyte buffer's are the bytes themselves, and the string's the same, whichever kind it is.)
    std::u32string pat = to_u32(re);
    TextView plain_view = view;
    if (!b->multibyte) plain_view.raw = 0;
    bool plain = true;
    for (char32_t& c : pat) {
      if (c < 0x80) continue;
      if (b->multibyte) plain = plain && xstring(re)->multibyte() && c < 0x3FFF00;
      else if (c >= 0x3FFF80) c &= 0xFF;
      else plain = plain && c < 0x100;
    }
    if (plain) {
      const int64_t origin = b->begv, m = int64_t(pat.size());
      const bool fold = case_fold();
      int64_t pt = b->pt, found = -1;
      for (int64_t k = 0; k < n; ++k) {
        const int64_t last = found;
        found = literal_find(plain_view, pat, fold, pt - origin, lim - origin, forward);
        if (found < 0) {
          // (search.c records each match as it is made: of several asked for, the last one found stays)
          if (k > 0) set_match({last, last + m}, origin, current_buffer_value());
          if (nilp(noerror)) xsignal1(Q<"search-failed">, re);
          if (!(noerror == Qt)) b->pt = lim;
          return Qnil;
        }
        pt = (forward ? found + m : found) + origin;
      }
      set_match({found, found + m}, origin, current_buffer_value());
      b->pt = pt;
      return make_fixnum(pt);
    }
  }
  Value pattern = re;
  if (!regexp) pattern = funcall_lisp(Q<"regexp-quote">, {re});
  auto rx = Regex::compile(pattern, case_fold());
  Subject s{view, b->pt - b->begv, true};
  subject_lookup_props(s, b, b->begv);
  int64_t origin = b->begv;
  std::vector<int64_t> g, made;
  int64_t pt = b->pt;
  for (int64_t k = 0; k < n; ++k) {
    int64_t found;
    if (k > 0) made = g;
    if (forward) {
      found = rx->search(s, pt - origin, lim - origin, lim - origin, g);
      if (found >= 0) {
        pt = g[1] + origin;
        if (g[1] == g[0] && k + 1 < n) ++pt;
      }
    } else {
      // Backward: find a match starting at or before pt that ends <= original pt
      // (places no match can start at are passed without the matcher: Regex::search).
      found = rx->search(s, pt - origin, lim - origin, pt - origin, g);
      if (found >= 0) pt = g[0] + origin;
    }
    if (found < 0) {
      if (k > 0) set_match(made, origin, current_buffer_value());   // (as above: the last one found)
      if (nilp(noerror)) xsignal1(Q<"search-failed">, re);
      if (!(noerror == Qt)) b->pt = lim;
      return Qnil;
    }
  }
  set_match(g, origin, current_buffer_value());
  b->pt = pt;
  return make_fixnum(pt);
}

static Value match_pos(Value n, bool end) {
  int64_t k = as<Natnum>(n).get();
  size_t idx = size_t(2 * k + (end ? 1 : 0));
  if (idx >= match_regs.size() || match_regs[idx] < 0) return Qnil;
  return make_fixnum(match_regs[idx]);
}

// ------------------------------------------------------------ replace-match
static Value substitute_newtext(Value newtext, bool literal, const std::vector<int64_t>& chars_of_subject,
                                bool subject_is_string, Value subject) {
  if (literal) return newtext;
  std::vector<int64_t> in = string_to_chars(newtext), out;
  auto group_text = [&](int g) {
    size_t i = size_t(2 * g);
    if (i + 1 >= match_regs.size() || match_regs[i] < 0) return;
    int64_t a = match_regs[i], e = match_regs[i + 1];
    if (subject_is_string) {
      for (int64_t k = a; k < e; ++k) out.push_back(chars_of_subject[size_t(k)]);
    } else {
      BufferObj* b = current_buffer();
      for (int64_t k = a; k < e; ++k) out.push_back(int64_t(b->text[size_t(k - 1)]));
    }
  };
  for (size_t i = 0; i < in.size(); ++i) {
    if (in[i] != '\\') { out.push_back(in[i]); continue; }
    if (++i >= in.size()) error("Invalid use of `\\' in replacement text");
    int64_t c = in[i];
    // search.c: only \& and \1..\9 are groups; \? is left as is when
    // replacing in a string and rejected when replacing in a buffer.
    if (c == '&') group_text(0);
    else if (c >= '1' && c <= '9') group_text(int(c - '0'));
    else if (c == '\\') out.push_back('\\');
    else if (c == '?' && subject_is_string) { out.push_back('\\'); out.push_back('?'); }
    else error("Invalid use of `\\' in replacement text");
  }
  (void)subject;
  return chars_to_string(out);
}

static int case_action_of(const std::vector<int64_t>& matched) {
  // 0 = none, 1 = all caps, 2 = capitalize initials.
  bool some_lower = false, some_upper = false, some_nonupper_initial = false, some_multi = false;
  int64_t prev = '\n';
  for (int64_t c : matched) {
    bool prev_word = syntax_class_of(prev) == 2;
    if (c != upcase_char(c)) {
      some_lower = true;
      if (!prev_word) some_nonupper_initial = true;
      else some_multi = true;
    } else if (c != downcase_char(c)) {
      some_upper = true;
      if (prev_word) some_multi = true;
    } else if (!prev_word) {
      some_nonupper_initial = true;
    }
    prev = c;
  }
  if (!some_lower && some_multi) return 1;
  if (!some_nonupper_initial && some_multi) return 2;
  if (!some_nonupper_initial && some_upper) return 1;
  return 0;
}

static Value apply_case(Value text, const std::vector<int64_t>& matched) {
  switch (case_action_of(matched)) {
    case 1: return funcall_lisp(Q<"upcase">, {text});
    case 2: return funcall_lisp(Q<"upcase-initials">, {text});
  }
  return text;
}

static Value replace_match(Value newtext, Value fixedcase, Value literal, Value string, Value subexp) {
  check_string(newtext);
  int sub = nilp(subexp) ? 0 : int(as<Natnum>(subexp).get());
  size_t i = size_t(2 * sub);
  if (i + 1 >= match_regs.size() || match_regs[i] < 0) {
    if (sub == 0) error("replace-match called before any match found");
    xsignal2(Qargs_out_of_range, subexp, make_fixnum(int64_t(match_regs.size() / 2)));
  }
  int64_t a = match_regs[i], e = match_regs[i + 1];
  bool is_string = !nilp(string);
  std::vector<int64_t> subj = is_string ? string_to_chars(string) : std::vector<int64_t>{};
  if (is_string && (a > int64_t(subj.size()) || e > int64_t(subj.size()))) args_out_of_range(make_fixnum(a), make_fixnum(e));
  Value rep = substitute_newtext(newtext, !nilp(literal), subj, is_string, string);
  int case_action = 0;
  if (nilp(fixedcase)) {
    std::vector<int64_t> matched;
    if (is_string) matched.assign(subj.begin() + a, subj.begin() + e);
    else {
      BufferObj* b = current_buffer();
      for (int64_t k = a; k < e; ++k) matched.push_back(int64_t(b->text[size_t(k - 1)]));
    }
    if (is_string) rep = apply_case(rep, matched);
    else case_action = case_action_of(matched);
  }
  if (is_string) {
    // search.c: concat3 (before, newtext, after) — keeps text properties
    // and unibyte-ness, and makes unibyte bytes raw bytes when mixed.
    Value parts[3] = {Fsubstring(string, make_fixnum(0), make_fixnum(a)), rep,
                      Fsubstring(string, make_fixnum(e), Qnil)};
    GcRoot k0(parts[0]), k2(parts[2]);
    return Fconcat(parts, 3);
  }
  BufferObj* b = current_buffer();
  int64_t delta = xstring(rep)->size - (e - a);
  extern void replace_range_string(BufferObj* b, int64_t from, int64_t to, Value ins_s, bool run_hooks, bool inherit);
  replace_range_string(b, a, e, rep, true, false);
  int64_t newpoint = a + xstring(rep)->size;
  if (case_action == 1) funcall_lisp(Q<"upcase-region">, {make_fixnum(a), make_fixnum(newpoint), Qnil});
  else if (case_action == 2) funcall_lisp(Q<"upcase-initials-region">, {make_fixnum(a), make_fixnum(newpoint), Qnil});
  // Adjust match data like Emacs's update_search_regs.
  int64_t newend = a + xstring(rep)->size;
  for (size_t k = 0; k + 1 < match_regs.size(); k += 2) {
    int64_t& s = match_regs[k];
    int64_t& en = match_regs[k + 1];
    if (s < 0) continue;
    if (s <= a) ;
    else if (s >= e) s += delta;
    else s = a;
    if (en >= e) en += delta;
    else if (en > a) en = a;
  }
  (void)newend;
  b->pt = a + xstring(rep)->size;
  return Qnil;
}

// ------------------------------------------------------------ skip-chars
struct SkipSet {
  bool neg = false;
  std::vector<std::pair<int64_t, int64_t>> ranges;
  uint32_t classes = 0;   // [:class:] bits (regex.cpp)
  bool test(int64_t c) const {
    extern bool char_class_bit_test(uint32_t bit, int64_t c);
    bool in = false;
    for (auto& [a, b] : ranges) if (c >= a && c <= b) { in = true; break; }
    if (!in && classes)
      for (uint32_t m = classes; m; m &= m - 1)
        if (char_class_bit_test(m & (~m + 1), c)) { in = true; break; }
    return in != neg;
  }
};

static SkipSet parse_skip(Value spec) {
  std::vector<int64_t> s = string_to_chars(spec);
  SkipSet set;
  size_t i = 0;
  if (i < s.size() && s[i] == '^') { set.neg = true; ++i; }
  while (i < s.size()) {
    int64_t c = s[i];
    if (c == '[' && i + 1 < s.size() && s[i + 1] == ':') {
      size_t j = s.size();
      for (size_t k = i + 2; k + 1 < s.size(); ++k) if (s[k] == ':' && s[k + 1] == ']') { j = k; break; }
      if (j < s.size()) {
        std::string name;
        for (size_t k = i + 2; k < j; ++k) name.push_back(char(s[k]));
        // syntax.c skip_chars: classes are those of regex-emacs.c.
        extern uint32_t char_class_bit(std::string_view name);
        uint32_t bit = char_class_bit(name);
        if (!bit) xsignal1(Qerror, make_string_auto("Invalid ISO C character class"));
        set.classes |= bit;
        i = j + 2;
        continue;
      }
    }
    if (c == '\\' && i + 1 < s.size()) { ++i; c = s[i]; }
    if (i + 2 < s.size() && s[i + 1] == '-') {
      int64_t hi = s[i + 2];
      if (hi == '\\' && i + 3 < s.size()) { hi = s[i + 3]; ++i; }
      if (hi >= c) set.ranges.push_back({c, hi});
      i += 3;
      continue;
    }
    set.ranges.push_back({c, c});
    ++i;
  }
  return set;
}

static int64_t skip_chars(Value spec, Value lim, bool forward, bool syntax) {
  BufferObj* b = current_buffer();
  int64_t limit = nilp(lim) ? (forward ? b->zv : b->begv) : std::clamp(position_arg(lim), b->begv, b->zv);
  Subject lp{};
  if (syntax) subject_lookup_props(lp, b, 1);
  // The classes asked for, read once (they were read again for every character passed).
  uint64_t classes = 0;
  bool neg = false;
  if (syntax) {
    const std::vector<int64_t> s = string_to_chars(spec);
    neg = !s.empty() && s[0] == '^';
    for (size_t i = neg ? 1 : 0; i < s.size(); ++i) {
      const char* p = s[i] > 0 && s[i] < 128 ? std::strchr(kClassChars, int(s[i] == '-' ? ' ' : s[i])) : nullptr;
      if (p && p - kClassChars < 64) classes |= uint64_t(1) << (p - kClassChars);
    }
  }
  auto ok = [&](int64_t c, int64_t pos) {
    const int cls = lp.prop_buf ? syntax_class_in(lp, pos - 1, c) : syntax_class_of(c);
    return (cls >= 0 && cls < 64 && ((classes >> cls) & 1)) != neg;
  };
  SkipSet set;
  if (!syntax) set = parse_skip(spec);
  int64_t start = b->pt, p = b->pt;
  if (forward) {
    while (p < limit && (syntax ? ok(int64_t(b->text[size_t(p - 1)]), p) : set.test(int64_t(b->text[size_t(p - 1)])))) ++p;
  } else {
    while (p > limit && (syntax ? ok(int64_t(b->text[size_t(p - 2)]), p - 1) : set.test(int64_t(b->text[size_t(p - 2)])))) --p;
  }
  b->pt = p;
  return p - start;
}

// ------------------------------------------------------------ primitives
EL_INIT(init_search) {
  staticpro(&match_object);
  staticpro(&match_buffer);
  defvar_lisp("inhibit-changing-match-data", Qnil);
  defvar_lisp("search-spaces-regexp", Qnil);
  defvar_lisp("parse-sexp-ignore-comments", Qnil);
  defvar_lisp("parse-sexp-lookup-properties", Qnil);
  defvar_lisp("words-include-escapes", Qnil);
  defvar_lisp("multibyte-syntax-as-symbol", Qnil);
  defvar_lisp("comment-end-can-be-escaped", Qnil);
  defvar_lisp("open-paren-in-column-0-is-defun-start", Qt);

  DEFUN("string-match", (Value re, Value s, Opt<Value> start, Opt<Value> inhibit) -> Value {
    return string_match(re, s, start.value_or(Qnil), !inhibit);
  });
  DEFUN("looking-at", (Str re, Opt<Value> inhibit) -> Value {
    BufferObj* b = current_buffer();
    auto rx = Regex::compile(re, case_fold());
    TextView view = b->text.view(size_t(b->begv - 1), size_t(b->zv - 1));
    if (!b->multibyte) view.raw = 0x3FFF00;
    Subject s{view, b->pt - b->begv, true};
    subject_lookup_props(s, b, b->begv);
    std::vector<int64_t> g;
    if (!rx->match_at(s, b->pt - b->begv, b->zv - b->begv, g)) return Qnil;
    if (!inhibit) set_match(g, b->begv, current_buffer_value());
    return Qt;
  });
  DEFUN("re-search-forward", (Str re, Opt<Value> bound, Opt<Value> noerr, Opt<Value> count) -> Value {
    return buffer_search(re, bound.value_or(Qnil), noerr.value_or(Qnil), count.value_or(Qnil), true, true);
  });
  // search.c posix-*: the same with POSIX longest-match backtracking.
  struct PosixScope {
    bool saved = regex_posix_mode;
    PosixScope() { regex_posix_mode = true; }
    ~PosixScope() { regex_posix_mode = saved; }
  };
  DEFUN("posix-string-match", (Value re, Value s, Opt<Value> start, Opt<Value> inhibit) -> Value {
    PosixScope ps;
    return string_match(re, s, start.value_or(Qnil), !inhibit);
  });
  DEFUN("posix-looking-at", (Value re, Opt<Value> inhibit) -> Value {
    PosixScope ps;
    return funcall_lisp(Q<"looking-at">, {re, inhibit.value_or(Qnil)});
  });
  DEFUN("posix-search-forward", (Str re, Opt<Value> bound, Opt<Value> noerr, Opt<Value> count) -> Value {
    PosixScope ps;
    return buffer_search(re, bound.value_or(Qnil), noerr.value_or(Qnil), count.value_or(Qnil), true, true);
  });
  DEFUN("posix-search-backward", (Str re, Opt<Value> bound, Opt<Value> noerr, Opt<Value> count) -> Value {
    PosixScope ps;
    return buffer_search(re, bound.value_or(Qnil), noerr.value_or(Qnil), count.value_or(Qnil), false, true);
  });
  DEFUN("re-search-backward", (Str re, Opt<Value> bound, Opt<Value> noerr, Opt<Value> count) -> Value {
    return buffer_search(re, bound.value_or(Qnil), noerr.value_or(Qnil), count.value_or(Qnil), false, true);
  });
  DEFUN("search-forward", (Str s, Opt<Value> bound, Opt<Value> noerr, Opt<Value> count) -> Value {
    return buffer_search(s, bound.value_or(Qnil), noerr.value_or(Qnil), count.value_or(Qnil), true, false);
  });
  DEFUN("search-backward", (Str s, Opt<Value> bound, Opt<Value> noerr, Opt<Value> count) -> Value {
    return buffer_search(s, bound.value_or(Qnil), noerr.value_or(Qnil), count.value_or(Qnil), false, false);
  });
  DEFUN("match-beginning", (Value n) -> Value { return match_pos(n, false); });
  DEFUN("match-end", (Value n) -> Value { return match_pos(n, true); });
  DEFUN("match-data", (Opt<Value> integers, Opt<Value> reuse, Opt<Value> reseat) -> Value {
    // Trailing unset groups are dropped; inner unset groups are nil.
    size_t n = match_regs.size();
    while (n >= 2 && match_regs[n - 2] < 0) n -= 2;
    bool markers = !integers && pvecp(match_object, PVec::Buffer);
    // search.c: RESEAT frees REUSE's markers first.
    if (reuse && consp(*reuse) && reseat && !nilp(*reseat))
      for (Value l = *reuse; consp(l); l = XCDR(l))
        if (pvecp(XCAR(l), PVec::Marker)) {
          auto* m = native_of<MarkerObj>(XCAR(l));
          m->detach();
        }
    GcVec items;
    for (size_t i = 0; i < n; ++i) {
      if (match_regs[i] < 0) { items.push_back(Qnil); continue; }
      if (markers) {
        Value m = funcall_lisp(Q<"make-marker">, {});
        funcall_lisp(Q<"set-marker">, {m, make_fixnum(match_regs[i]), match_object});
        items.push_back(m);
      } else items.push_back(make_fixnum(match_regs[i]));
    }
    Value r = Qnil;
    if (integers && pvecp(match_object, PVec::Buffer)) r = list1(match_object);
    for (size_t i = items.size(); i-- > 0;) r = cons(items[i], r);
    return r;
  });
  DEFUN("set-match-data", (Value list, Opt<Value> reseat) -> Value {
    match_regs.clear();
    match_object = Qnil;
    for (Value l = list; consp(l); l = XCDR(l)) {
      Value x = XCAR(l);
      if (pvecp(x, PVec::Buffer)) { match_object = x; break; }
      if (nilp(x)) { match_regs.push_back(-1); continue; }
      if (pvecp(x, PVec::Marker)) {
        Value buf = funcall_lisp(Q<"marker-buffer">, {x});
        if (nilp(buf)) { match_regs.clear(); break; }
        match_object = buf;
        match_regs.push_back(position_arg(x));
        continue;
      }
      match_regs.push_back(as<Fixnum>(x).get());
    }
    if (match_regs.size() & 1) match_regs.push_back(-1);
    // search.c: with RESEAT, markers in LIST point nowhere afterwards (they
    // were made by match-data for save-match-data; left live, every later
    // insertion and deletion would have to adjust them until the GC).
    if (reseat && !nilp(*reseat))
      for (Value l = list; consp(l); l = XCDR(l))
        if (pvecp(XCAR(l), PVec::Marker)) {
          auto* m = native_of<MarkerObj>(XCAR(l));
          m->detach();
          xcons(l)->car = Qnil;   // search.c: XSETCAR (list, Qnil)
        }
    return Qnil;
  });
  DEFUN("match-data--translate", (Int64 n) -> Value {
    for (auto& x : match_regs) if (x >= 0) x += n;
    return Qnil;
  });
  DEFUN("replace-match", (Value newtext, Opt<Value> fixedcase, Opt<Value> literal, Opt<Value> string, Opt<Value> subexp) -> Value {
    return replace_match(newtext, fixedcase.value_or(Qnil), literal.value_or(Qnil), string.value_or(Qnil),
                         subexp.value_or(Qnil));
  });
  DEFUN("regexp-quote", (Str s) -> Value {
    std::vector<int64_t> out;
    for (int64_t c : string_to_chars(s)) {
      if (c == '[' || c == '*' || c == '.' || c == '\\' || c == '?' || c == '+' || c == '^' || c == '$')
        out.push_back('\\');
      out.push_back(c);
    }
    return chars_to_string(out);
  });
  DEFUN("skip-chars-forward", (Str s, Opt<Value> lim) -> int64_t { return skip_chars(s, lim.value_or(Qnil), true, false); });
  DEFUN("skip-chars-backward", (Str s, Opt<Value> lim) -> int64_t { return skip_chars(s, lim.value_or(Qnil), false, false); });
  DEFUN("skip-syntax-forward", (Str s, Opt<Value> lim) -> int64_t { return skip_chars(s, lim.value_or(Qnil), true, true); });
  DEFUN("skip-syntax-backward", (Str s, Opt<Value> lim) -> int64_t { return skip_chars(s, lim.value_or(Qnil), false, true); });
  DEFUN("string-to-syntax", (Str s) -> Value {
    std::vector<int64_t> cs = string_to_chars(s);
    if (cs.empty()) return Qnil;
    const char* p = std::strchr(kClassChars, int(cs[0] == '-' ? ' ' : cs[0]));
    if (!p) error("Invalid syntax description letter: %c", char(cs[0]));
    int64_t code = p - kClassChars;
    Value match = cs.size() > 1 && cs[1] != ' ' ? make_fixnum(cs[1]) : Qnil;
    for (size_t i = 2; i < cs.size(); ++i) {
      switch (cs[i]) {
        case '1': code |= 1 << 16; break;
        case '2': code |= 1 << 17; break;
        case '3': code |= 1 << 18; break;
        case '4': code |= 1 << 19; break;
        case 'p': code |= 1 << 20; break;
        case 'b': code |= 1 << 21; break;
        case 'n': code |= 1 << 22; break;
        case 'c': code |= 1 << 23; break;
      }
    }
    return cons(make_fixnum(code), match);
  });
  DEFUN("modify-syntax-entry", (Value c, Str newentry, Opt<Value> table) -> Value {
    Value t = table ? *table : funcall_lisp(Q<"syntax-table">, {});
    Value entry = funcall_lisp(Q<"string-to-syntax">, {newentry});
    funcall_lisp(Q<"set-char-table-range">, {t, c, entry});
    return Qnil;
  });
  DEFUN("matching-paren", (Char c) -> Value {
    extern Value syntax_entry_of(int64_t);
    Value e = syntax_entry_of(c.get());
    if (!consp(e) || !fixnump(XCAR(e))) return Qnil;
    int64_t cls = xfixnum(XCAR(e)) & 0xFFFF;
    return cls == 4 || cls == 5 ? XCDR(e) : Qnil;
  });
  DEFUN("matching-paren-old-placeholder", (Char c) -> Value {
    switch (c.get()) {
      case '(': return make_fixnum(')');
      case ')': return make_fixnum('(');
      case '[': return make_fixnum(']');
      case ']': return make_fixnum('[');
      case '{': return make_fixnum('}');
      case '}': return make_fixnum('{');
      default: return Qnil;
    }
  });
  DEFUN("internal-describe-syntax-value", (Value s) -> Value { return Qnil; });
  DEFUN("syntax-ppss-flush-cache", (Value beg, Rest r) -> Value { return Qnil; });
}

}  // namespace el
