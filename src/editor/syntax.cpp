// editor/syntax.cpp — syntax.c's scanners: forward-comment, scan-lists,
// scan-sexps, parse-partial-sexp, backward-prefix-chars.
//
// A line-by-line port of GNU Emacs's syntax.c (back_comment, forw_comment,
// Fforward_comment, scan_lists, scan_sexps_forward, internalize_parse_state)
// so that every edge case — two-character comment delimiters, comment styles
// a/b/c, nested comments, comment/string fences, escapes,
// comment-end-can-be-escaped, syntax-table text properties — behaves exactly
// as in Emacs. Positions are 1-based character positions in the buffer.
//
// Syntax entries are looked up per position: the `syntax-table' text
// property when parse-sexp-lookup-properties is non-nil, otherwise the
// buffer's syntax table (UPDATE_SYNTAX_TABLE in syntax.c caches the same).
#include <algorithm>
#include <cstring>
#include <vector>
#include "editor/buffer.hpp"
#include "editor/regex.hpp"
#include "editor/textprop.hpp"
#include "gc/heap.hpp"
#include "prims/chartab.hpp"
#include "prims/defun.hpp"

namespace el {

Value syntax_entry_of(int64_t c);
Value standard_syntax_table();   // unidata.cpp

namespace {

enum syntaxcode {
  Swhitespace, Spunct, Sword, Ssymbol, Sopen, Sclose, Squote, Sstring, Smath, Sescape, Scharquote,
  Scomment, Sendcomment, Sinherit, Scomment_fence, Sstring_fence, Smax
};

constexpr int ST_COMMENT_STYLE = 256 + 1;
constexpr int ST_STRING_STYLE = 256 + 2;

// syntax.c flag accessors (flags live in bits 16+ of the syntax code).
inline bool COMSTART_FIRST(int f) { return (f >> 16) & 1; }
inline bool COMSTART_SECOND(int f) { return (f >> 17) & 1; }
inline bool COMEND_FIRST(int f) { return (f >> 18) & 1; }
inline bool COMEND_SECOND(int f) { return (f >> 19) & 1; }
inline bool COMSTARTEND_FIRST(int f) { return (f & 0x50000) != 0; }
inline bool PREFIX(int f) { return (f >> 20) & 1; }
inline bool COMMENT_STYLEB(int f) { return (f >> 21) & 1; }
inline bool COMMENT_STYLEC(int f) { return (f >> 23) & 1; }
inline int COMMENT_STYLEC2(int f) { return (f >> 22) & 2; }
inline bool COMMENT_NESTED(int f) { return (f >> 22) & 1; }
// FLAGS of the main char of the comment marker; OTHER_FLAGS the other one.
inline int COMMENT_STYLE(int flags, int other_flags) {
  return COMMENT_STYLEB(flags) | COMMENT_STYLEC2(flags) | COMMENT_STYLEC2(other_flags);
}

struct Ctx {
  BufferObj* b;
  bool lookup_props;
  bool comment_end_can_be_escaped;
  bool multibyte_syntax_as_symbol;
  bool words_include_escapes;
  mutable TextView text;   // the buffer's, taken again whenever Lisp ran

  explicit Ctx(BufferObj* buf) : b(buf), text(buf->text.view()) {
    auto truthy = [](Value v) { return !nilp(v) && !(v == Qunbound); };
    lookup_props = truthy(find_symbol_value(Q<"parse-sexp-lookup-properties">));
    comment_end_can_be_escaped = truthy(find_symbol_value(Q<"comment-end-can-be-escaped">));
    multibyte_syntax_as_symbol = truthy(find_symbol_value(Q<"multibyte-syntax-as-symbol">));
    words_include_escapes = truthy(find_symbol_value(Q<"words-include-escapes">));
    if (lookup_props) read_done();
  }

  // syntax.c parse_sexp_propertize: before a scan looks at the properties
  // of a char at or beyond `syntax-propertize--done', have
  // internal--syntax-propertize fill them in (errors are ignored, as
  // safe_calln does). DONE caches the variable between calls.
  mutable int64_t done = INT64_MAX;
  void read_done() const {
    Value d = find_symbol_value(Q<"syntax-propertize--done">);
    done = fixnump(d) ? xfixnum(d) : INT64_MAX;
  }
  [[gnu::noinline]] void propertize(int64_t charpos) const {
    if (charpos < done || done >= b->zv) return;
    if (nilp(xsymbol(Q<"internal--syntax-propertize">)->function)) { done = INT64_MAX; return; }
    int64_t before = done;
    HandlerState hs;
    try {
      funcall_lisp(Q<"internal--syntax-propertize">, {make_fixnum(std::min(b->zv, charpos + 1))});
    } catch (const LispSignal&) {
      hs.restore();
    }
    read_done();
    invalidate_caches();
    // Never retry a propertizer that did not move (syntax.c signals).
    if (done <= before) done = INT64_MAX;
  }

  int64_t BEGV() const { return b->begv; }
  int64_t ZV() const { return b->zv; }
  int FETCH(int64_t pos) const { return int(text[size_t(pos - 1)]); }

  // SYNTAX_WITH_FLAGS of the character at POS (honoring syntax-table props).
  // Like gl_state, the property interval around the last position looked
  // at is cached, so a scan does one run lookup per interval, not per char;
  // plain ASCII syntax codes are cached too. Both are dropped whenever
  // Lisp runs (propertize), which may change properties or the table.
  mutable int64_t run_lo = 1, run_hi = 0;   // [lo, hi) in 0-based offsets
  mutable Value run_prop = Qnil;
  mutable int ascii_swf[128];
  mutable bool ascii_valid = false;
  mutable const unsigned char* kinds = nullptr;   // (fill_ascii's)
  void invalidate_caches() const { run_lo = 1; run_hi = 0; ascii_valid = false; text = b->text.view(); }
  Value prop_at(int64_t pos) const {
    int64_t off = pos - 1;
    if (off < run_lo || off >= run_hi) [[unlikely]] {
      int64_t i = b->props.index_at(off);
      if (i < 0) {
        const size_t next = b->props.runs.first_end_after(off);
        run_lo = off; run_hi = next < b->props.runs.size() ? b->props.runs[next].start : INT64_MAX; run_prop = Qnil;
      }
      else {
        const auto& r = b->props.runs[size_t(i)];
        run_lo = r.start; run_hi = r.end;
        run_prop = textget(r.plist, Q<"syntax-table">);
      }
    }
    return run_prop;
  }
  int plain_swf(int c) const {
    if (c < 128) [[likely]] {
      if (!ascii_valid) [[unlikely]] fill_ascii();
      return ascii_swf[c];
    }
    return entry_code(syntax_entry_of(c));
  }
  // The ASCII codes of the current syntax table, shared by every scan
  // until a table is modified or another table is current (a Ctx is
  // built per primitive call: filling 128 entries each time dominated
  // short scans like forward-comment over one character).
  void fill_ascii() const {
    struct Shared {
      Value table = Qnil, std = Qnil;
      uint64_t writes = ~uint64_t(0);
      int codes[128];
      unsigned char kinds[256];
      Shared() { staticpro(&table); staticpro(&std); }   // rooted: an address is never reused under us
    };
    static Shared sh;
    const Value t = char_table_p(b->syntax_table) ? b->syntax_table : Qnil;
    const Value st = standard_syntax_table();
    if (!(sh.table == t) || !(sh.std == st) || sh.writes != char_table_writes) {
      std::memset(sh.kinds, kAny, sizeof sh.kinds);
      for (int i = 0; i < 128; ++i) sh.kinds[i] = kind_of(sh.codes[i] = entry_code(syntax_entry_of(i)));
      sh.table = t;
      sh.std = st;
      sh.writes = char_table_writes;
    }
    std::memcpy(ascii_swf, sh.codes, sizeof ascii_swf);
    kinds = sh.kinds;
    ascii_valid = true;
  }
  static int entry_code(Value e) { return consp(e) && fixnump(XCAR(e)) ? int(xfixnum(XCAR(e))) : Swhitespace; }
  int SWF(int64_t pos) const {
    int c = FETCH(pos);
    if (lookup_props) {
      if (pos >= done) [[unlikely]] propertize(pos);
      if (!b->props.empty()) {
        Value p = prop_at(pos);
        if (!nilp(p)) {
          if (consp(p)) return entry_code(p);
          if (pvecp(p, PVec::CharTable)) {
            Value e = funcall_lisp(Q<"aref">, {p, make_fixnum(c)});
            if (!nilp(e)) return entry_code(e);
          }
        }
      }
    }
    return plain_swf(c);
  }
  int SYN(int64_t pos) const { return SWF(pos) & 0xff; }

  // What a scan has to look at, by where it is; any other character leaves it as
  // it was, and is passed over with no more than a look at its kind.
  enum Kind : unsigned char {
    kWord = 1,       // of a word or a symbol
    kCode = 2,       // going forward, outside of strings and comments
    kInString = 4,
    kInComment = 8,
    kBack = 16,      // going backward, outside
    kAny = 0xFE,     // not ASCII: all of them
  };
  static unsigned char kind_of(int f) {
    const int code = f & 0xff;
    const bool word = code == Sword || code == Ssymbol, escape = code == Sescape || code == Scharquote;
    const bool still = (word || code == Swhitespace || code == Spunct) && !PREFIX(f);
    int k = word ? kWord : 0;
    if (!(still || (code == Sendcomment && !PREFIX(f))) || COMSTART_FIRST(f)) k |= kCode;
    if (escape || code == Sstring || code == Sstring_fence) k |= kInString;
    if (escape || code == Sendcomment || code == Scomment || code == Scomment_fence || COMSTARTEND_FIRST(f)) k |= kInComment;
    if (!still || COMEND_SECOND(f)) k |= kBack;
    return static_cast<unsigned char>(k);
  }
  // The first place from FROM, before END, that a scan for WHAT has to look at; END; or
  // where the properties of the text say what its syntax is, or are not known yet.
  int64_t skip(int64_t from, int64_t end, Kind what) const {
    if (!ascii_valid) [[unlikely]] fill_ascii();
    if (lookup_props) end = std::min(end, done);
    while (from < end) {
      int64_t to = end;
      if (lookup_props && !b->props.empty()) {
        if (!nilp(prop_at(from))) return from;
        if (run_hi < to) to = run_hi + 1;
      }
      const int64_t at = text.stretch(size_t(from - 1), [&](const auto* t, size_t, size_t stop) {
        size_t i = size_t(from - 1);
        const size_t n = std::min(stop, size_t(to - 1));
        while (i < n && !(kind(t[i]) & what)) ++i;
        return int64_t(i) + 1;
      });
      if (at == from) return from;
      from = at;
      if (from < to && kind(text[size_t(from - 1)]) & what) return from;
    }
    return from;
  }
  // The same going backward: the characters from there up to FROM are passed over.
  int64_t skip_back(int64_t from, int64_t stop, Kind what) const {
    if (!ascii_valid) [[unlikely]] fill_ascii();
    const auto escapes = [&](int64_t p) { const int c = SYN(p); return c == Sescape || c == Scharquote; };
    const int64_t was = from;
    while (from > stop && from - 1 < done) {
      if (kind(text[size_t(from - 2)]) & what) break;
      if (lookup_props && !b->props.empty() && !nilp(prop_at(from - 1))) break;
      --from;
    }
    return from < was && from > stop && escapes(from - 1) ? from + 1 : from;   // (it says what the one after it is)
  }
  bool word_at(int64_t pos) const { return kind(text[size_t(pos - 1)]) & kWord; }   // (of one passed over)
  template <class C> unsigned char kind(C c) const {
    if constexpr (sizeof(C) == 1) return kinds[static_cast<unsigned char>(c)];
    else return c < 128 ? kinds[c] : static_cast<unsigned char>(kAny);
  }
  int64_t MATCH(int64_t pos) const {
    Value e = syntax_entry_of(FETCH(pos));
    if (lookup_props) {
      if (pos >= done) [[unlikely]] propertize(pos);
      if (!b->props.empty()) {
        Value p = prop_at(pos);
        if (consp(p)) e = p;
      }
    }
    return consp(e) && fixnump(XCDR(e)) ? xfixnum(XCDR(e)) : -1;
  }
  int syntax_multibyte(int64_t pos, bool multibyte_symbol_p) const {
    return FETCH(pos) < 0x80 || !multibyte_symbol_p ? SYN(pos) : Ssymbol;
  }

  [[noreturn]] void xsignal_scan(const char* msg, int64_t a, int64_t b2) const {
    xsignal_lisp(Q<"scan-error">, list3(make_string_auto(msg), make_fixnum(a), make_fixnum(b2)));
  }

  // syntax.c char_quoted: is the char at POS quoted by escapes before it?
  bool char_quoted(int64_t pos) const {
    bool quoted = false;
    while (pos > BEGV()) {
      --pos;
      int code = SYN(pos);
      if (!(code == Scharquote || code == Sescape)) break;
      quoted = !quoted;
    }
    return quoted;
  }

  bool prev_char_comend_first(int64_t pos) const { return COMEND_FIRST(SWF(pos - 1)); }

  // ------------------------------------------------------------ back_comment
  bool back_comment(int64_t from, int64_t stop, bool comnested, int comstyle, int64_t* charpos_ptr);

  // ------------------------------------------------------------ forw_comment
  bool forw_comment(int64_t from, int64_t stop, int64_t nesting, int style, int prev_syntax, int64_t* charpos_ptr,
                    int64_t* incomment_ptr, int* last_syntax_ptr);

  Value scan_lists(int64_t from0, int64_t count, int64_t depth, bool sexpflag);
};

// syntax.c find_defun_start: a place before POS, not too far, that is outside of
// every string and comment or where the one POS is in begins.
struct DefunStart {
  int64_t buffer = -1, modiff = 0, begv = 0, pos = 0, value = 0;   // (the buffer's serial: it may be gone)
};
static DefunStart g_start;
static int64_t find_defun_start(const Ctx& c, int64_t pos) {
  BufferObj* b = c.b;
  if (g_start.buffer == int64_t(b->serial) && pos <= g_start.pos + 1000 && pos >= g_start.value && b->begv == g_start.begv &&
      b->modiff == g_start.modiff)
    return g_start.value;
  const auto truthy = [](Value v) { return !nilp(v) && !(v == Qunbound); };
  int64_t at = c.BEGV();
  if (truthy(find_symbol_value(Q<"comment-use-syntax-ppss">)) && !nilp(xsymbol(Q<"syntax-ppss">)->function)) {
    const int64_t opoint = b->pt, modiffs = b->chars_modiff;
    const Value ppss = funcall_lisp(Q<"syntax-ppss">, {make_fixnum(pos)});
    if (modiffs != b->chars_modiff) error("syntax-ppss modified the buffer!");
    b->pt = opoint;
    c.invalidate_caches();
    if (c.lookup_props) c.read_done();
    Value l = ppss;
    for (int k = 0; k < 8 && consp(l); ++k) l = XCDR(l);
    at = consp(l) && fixnump(XCAR(l)) ? xfixnum(XCAR(l)) : pos;
  } else if (truthy(find_symbol_value(Q<"open-paren-in-column-0-is-defun-start">))) {
    // back to an open paren at the beginning of a line
    for (at = pos;;) {
      while (at > c.BEGV() && c.FETCH(at - 1) != '\n') --at;
      if (at <= c.BEGV() || c.SYN(at) == Sopen) break;
      --at;
    }
  }
  g_start = {int64_t(b->serial), b->modiff, b->begv, pos, at};
  return at;
}

struct lisp_parse_state {
  int64_t depth = 0;
  int instring = -1;
  int64_t incomment = 0;
  int comstyle = 0;
  bool quoted = false;
  int64_t mindepth = 0;
  int64_t thislevelstart = -1;
  int64_t prevlevelstart = -1;
  int64_t location = 0;
  int64_t comstr_start = -1;
  Value levelstarts = Qnil;
  int prev_syntax = Smax;
};

static void scan_sexps_forward(Ctx& c, lisp_parse_state* state, int64_t from, int64_t end, int64_t targetdepth,
                               bool stopbefore, int commentstop);

bool Ctx::back_comment(int64_t from, int64_t stop, bool comnested, int comstyle, int64_t* charpos_ptr) {
  // Look back, counting the parity of string-quotes, and recording the
  // comment-starters seen. When we reach a safe place, assume that's not
  // in a string; then step the main scan to the earliest comment-starter
  // seen an even number of string quotes away from the safe place.
  int string_style = -1;      // Presumed outside of any string.
  bool string_lossage = false;
  // Not a real lossage: indicates that we have passed a matching comment
  // starter plus a non-matching comment-ender, meaning that any matching
  // comment-starter we might see later could be a false positive.
  bool comment_lossage = false;
  int64_t comment_end = from;
  int64_t comstart_pos = 0;
  int64_t defun_start = 0;
  int64_t nesting = 1;   // Current comment nesting.
  int c2;
  int syntax = 0;

  // At beginning of range to scan, we're outside of strings; that
  // determines quote parity to the comment-end.
  while (from != stop) {
    int c1, code, prev_syntax;
    bool com2start, com2end, comstart;

    // Move back and examine a character.
    --from;
    prev_syntax = syntax;
    c2 = FETCH(from);
    syntax = SWF(from);
    code = syntax & 0xff;

    // Check for 2-char comment markers.
    com2start = (COMSTART_FIRST(syntax) && COMSTART_SECOND(prev_syntax) &&
                 comstyle == COMMENT_STYLE(prev_syntax, syntax) &&
                 (COMMENT_NESTED(prev_syntax) || COMMENT_NESTED(syntax)) == comnested);
    com2end = (COMEND_FIRST(syntax) && COMEND_SECOND(prev_syntax));
    comstart = (com2start || code == Scomment);

    // Nasty cases with overlapping 2-char comment markers:
    // - snmp-mode: -- c -- foo -- c --
    //              --- c --
    //              ------ c --
    // - c-mode:    *||*
    //              |* *|* *|
    //              |*| |* |*|
    //              ///   */

    // If a 2-char comment sequence partly overlaps with another, we don't
    // try to be clever. E.g. |*| in C, or }% in modes that have %..\n and
    // %{..}%.
    if (from > stop && (com2end || comstart)) {
      int64_t next = from - 1;
      int next_c = FETCH(next);
      int next_syntax = SWF(next);
      if (((comstart || comnested) && COMEND_SECOND(syntax) && COMEND_FIRST(next_syntax)) ||
          ((com2end || comnested) && COMSTART_SECOND(syntax) &&
           comstyle == COMMENT_STYLE(syntax, prev_syntax) && COMSTART_FIRST(next_syntax)))
        goto lossage;
      (void)next_c;
    }

    if (com2start && comstart_pos == 0)
      // We're looking at a comment starter. But it might be a comment
      // ender as well (see snmp-mode). The first time we see one, we
      // need to consider it as a comment starter, and the subsequent
      // times as a comment ender.
      com2end = false;

    // Turn a 2-char comment sequences into the appropriate syntax.
    if (com2end) code = Sendcomment;
    else if (com2start) code = Scomment;
    // Ignore comment starters of a different style.
    else if (code == Scomment && (comstyle != COMMENT_STYLE(syntax, 0) || COMMENT_NESTED(syntax) != comnested))
      continue;

    // Ignore escaped characters, except comment-enders which cannot be
    // escaped.
    if ((comment_end_can_be_escaped || code != Sendcomment) && char_quoted(from)) continue;

    switch (code) {
      case Sstring_fence:
      case Scomment_fence:
        c2 = (code == Sstring_fence ? ST_STRING_STYLE : ST_COMMENT_STYLE);
        [[fallthrough]];
      case Sstring:
        // Track parity of quotes.
        if (string_style == -1)
          // Entering a string.
          string_style = c2;
        else if (string_style == c2)
          // Leaving the string.
          string_style = -1;
        else
          // If we have two kinds of string delimiters. There's no way to
          // grok this scanning backwards.
          string_lossage = true;
        break;

      case Scomment:
        // We've already checked that it is the relevant comstyle.
        if (string_style != -1 || comment_lossage || string_lossage)
          // There are odd string quotes involved, so let's be careful.
          // Test case in Pascal: " { " a { " } */
          goto lossage;

        if (!comnested) {
          // Record best comment-starter so far.
          comstart_pos = from;
        } else if (--nesting <= 0)
          // nested comments have to be balanced, so we don't need to keep
          // looking for earlier ones. We use here the same (slightly
          // incorrect) reasoning as below: since it is followed by
          // uniform paired string quotes, this comment-start has to be
          // outside of strings, else the comment-end itself would be
          // inside a string.
          goto done;
        break;

      case Sendcomment:
        if (COMMENT_STYLE(syntax, 0) == comstyle &&
            ((com2end && COMMENT_NESTED(prev_syntax)) || COMMENT_NESTED(syntax)) == comnested) {
          // This is the same style of comment ender as ours.
          if (comnested)
            nesting++;
          else
            // Anything before that can't count because it would match
            // this comment-ender rather than ours.
            from = stop;   // Break out of the loop.
        } else if (comstart_pos != 0 || c2 != '\n')
          // We're mixing comment styles here, so we'd better be careful.
          // The (comstart_pos != 0 || c != '\n') check is not quite
          // correct (we should just always set comment_lossage), but
          // removing it would imply that any multiline comment in C would
          // go through lossage, which seems overkill. But note that this
          // does mean that we can't handle mixed comment styles in
          // all cases.
          comment_lossage = true;
        break;

      case Sopen:
        // Assume a defun-start point is outside of strings.
        {
          Value v = find_symbol_value(Q<"open-paren-in-column-0-is-defun-start">);
          if (!nilp(v) && !(v == Qunbound) && nilp(find_symbol_value(Q<"comment-use-syntax-ppss">)) && (from == stop || FETCH(from - 1) == '\n')) {
            defun_start = from;
            from = stop;   // Break out of the loop.
          }
        }
        break;

      default:
        break;
    }
    (void)c1;
  }

  if (comstart_pos == 0) {
    from = comment_end;
  }
  // If comstart_pos is set and we get here (ie. didn't jump to `lossage'
  // or `done'), then we've found the beginning of the non-nested comment.
  else
    from = comstart_pos;
  goto done;

lossage: {
  // We had two kinds of string delimiters mixed up together. Decode this
  // going forwards. Scan fwd from a known safe place (beginning-of-defun)
  // to the one in question; this records where we last passed a comment
  // starter.
  lisp_parse_state state;
  bool adjusted = true;
  // If we did not already find the defun start, find it now.
  if (defun_start == 0) {
    defun_start = find_defun_start(*this, comment_end);
    adjusted = defun_start > BEGV();
  }
  do {
    state = lisp_parse_state{};
    scan_sexps_forward(*this, &state, defun_start, comment_end, INT64_MIN, false, 0);
    defun_start = comment_end;
    if (!adjusted) {
      adjusted = true;
      if (consp(state.levelstarts)) g_start.value = xfixnum(XCAR(state.levelstarts));
      else if (state.thislevelstart >= 0) g_start.value = state.thislevelstart;
    }
    if (state.incomment == (comnested ? 1 : -1) && state.comstyle == comstyle)
      from = state.comstr_start;
    else {
      from = comment_end;
      if (state.incomment)
        // If comment_end is inside some other comment, maybe ours is
        // nested, so we need to try again from within the surrounding
        // comment.
        {
          // FIXME: We should advance by one or two chars.
          defun_start = state.comstr_start + 2;
        }
    }
  } while (defun_start < comment_end);
}

done:
  *charpos_ptr = from;
  return from != comment_end;
}

bool Ctx::forw_comment(int64_t from, int64_t stop, int64_t nesting, int style, int prev_syntax, int64_t* charpos_ptr,
                       int64_t* incomment_ptr, int* last_syntax_ptr) {
  int c, c1;
  int code;
  int syntax, other_syntax;

  if (nesting <= 0) nesting = -1;

  // Enter the loop in the middle so that we find a 2-char comment ender
  // if we start in the middle of it.
  syntax = prev_syntax;
  code = syntax & 0xff;
  if (syntax != 0 && from < stop) goto forw_incomment;

  while (true) {
    if (from == stop) {
      *incomment_ptr = nesting;
      *charpos_ptr = from;
      *last_syntax_ptr = (code == Sescape || code == Scharquote || COMEND_FIRST(syntax) ||
                          (nesting > 0 && COMSTART_FIRST(syntax)))
                             ? syntax
                             : Smax;
      return false;
    }
    if (const int64_t on = skip(from, stop, kInComment); on > from) {
      from = on;
      syntax = SWF(from - 1);
      code = syntax & 0xff;
      continue;
    }
    c = FETCH(from);
    prev_syntax = syntax;
    syntax = SWF(from);
    code = syntax & 0xff;
    if (code == Sendcomment && COMMENT_STYLE(syntax, 0) == style &&
        (COMMENT_NESTED(syntax) ? nesting > 0 && --nesting == 0 : nesting < 0) &&
        !(comment_end_can_be_escaped && ((prev_syntax & 0xff) == Sescape || (prev_syntax & 0xff) == Scharquote)))
      // We have encountered a comment end of the same style as the
      // comment sequence which began this comment section.
      break;
    if (code == Scomment_fence && style == ST_COMMENT_STYLE)
      // We have encountered a comment end of the same style as the
      // comment sequence which began this comment section.
      break;
    if (nesting > 0 && code == Scomment && COMMENT_NESTED(syntax) && COMMENT_STYLE(syntax, 0) == style)
      // We have encountered a nested comment of the same style as the
      // comment sequence which began this comment section.
      nesting++;
    if (comment_end_can_be_escaped && (code == Sescape || code == Scharquote)) {
      ++from;
      if (from == stop) continue;   // Failure
      c = FETCH(from);
      prev_syntax = syntax;
      syntax = Smax;
      code = syntax;
    }
    ++from;

  forw_incomment:
    if (from < stop && COMEND_FIRST(syntax) && (c1 = FETCH(from), other_syntax = SWF(from), COMEND_SECOND(other_syntax)) &&
        COMMENT_STYLE(syntax, other_syntax) == style &&
        ((COMMENT_NESTED(syntax) || COMMENT_NESTED(other_syntax)) ? nesting > 0 : nesting < 0)) {
      syntax = Smax;   // So that "|#" (lisp) can not return the syntax of "#" that is part of "|#".
      if (--nesting <= 0)
        // We have encountered a comment end of the same style as the
        // comment sequence which began this comment section.
        break;
      else {
        ++from;
      }
    }
    if (nesting > 0 && from < stop && COMSTART_FIRST(syntax) &&
        (c1 = FETCH(from), other_syntax = SWF(from),
         COMMENT_STYLE(other_syntax, syntax) == style && COMSTART_SECOND(other_syntax)) &&
        ((COMMENT_NESTED(syntax) || COMMENT_NESTED(other_syntax)) ? nesting > 0 : nesting < 0)) {
      syntax = Smax;   // So that "#|#" isn't also a comment ender.
      ++from;
      nesting++;
    }
    (void)c1;
  }
  *charpos_ptr = from;
  return true;
}

Value Ctx::scan_lists(int64_t from0, int64_t count, int64_t depth, bool sexpflag) {
  int64_t stop = count > 0 ? ZV() : BEGV();
  int c, c1;
  int stringterm;
  bool quoted;
  bool mathexit = false;
  int code;
  int64_t min_depth = depth;   // Err out if depth gets less than this.
  int comstyle = 0;            // Style of comment encountered.
  bool comnested = false;      // Whether the comment is nestable or not.
  int64_t temp_pos;
  int64_t last_good = from0;
  bool found;
  int64_t out_charpos;
  int64_t dummy;
  int dummy2;
  bool multibyte_symbol_p = sexpflag && multibyte_syntax_as_symbol;

  if (depth > 0) min_depth = 0;

  int64_t from = std::clamp(from0, BEGV(), ZV());

  while (count > 0) {
    while (from < stop) {
      bool comstart_first, prefix;
      int syntax, other_syntax;
      if (depth || !sexpflag)
        if (const int64_t on = skip(from, stop, kCode); on > from) {
          from = on;
          if (depth == min_depth) last_good = from - 1;
          continue;
        }
      c = FETCH(from);
      syntax = SWF(from);
      code = syntax_multibyte(from, multibyte_symbol_p);
      comstart_first = COMSTART_FIRST(syntax);
      comnested = COMMENT_NESTED(syntax);
      comstyle = COMMENT_STYLE(syntax, 0);
      prefix = PREFIX(syntax);
      if (depth == min_depth) last_good = from;
      ++from;
      if (from < stop && comstart_first && (c = FETCH(from), other_syntax = SWF(from), COMSTART_SECOND(other_syntax)) &&
          !nilp(find_symbol_value(Q<"parse-sexp-ignore-comments">))) {
        // We have encountered a comment start sequence and we are
        // ignoring all text inside comments. We must record the comment
        // style this sequence begins so that later, only a comment end
        // of the same style actually ends the comment section.
        code = Scomment;
        comstyle = COMMENT_STYLE(other_syntax, syntax);
        comnested |= COMMENT_NESTED(other_syntax);
        ++from;
      }

      if (prefix) continue;

      switch (code) {
        case Sescape:
        case Scharquote:
          if (from == stop) goto lose;
          ++from;
          // Treat following character as a word constituent.
          [[fallthrough]];
        case Sword:
        case Ssymbol:
          if (depth || !sexpflag) break;
          // This word counts as a sexp; return at end of it.
          while (from < stop) {
            c = FETCH(from);
            switch (syntax_multibyte(from, multibyte_symbol_p)) {
              case Scharquote:
              case Sescape:
                ++from;
                if (from == stop) goto lose;
                break;
              case Sword:
              case Ssymbol:
              case Squote:
                break;
              default:
                goto done;
            }
            ++from;
          }
          goto done;

        case Scomment_fence:
          comstyle = ST_COMMENT_STYLE;
          [[fallthrough]];
        case Scomment:
          if (nilp(find_symbol_value(Q<"parse-sexp-ignore-comments">))) break;
          found = forw_comment(from, stop, comnested, comstyle, 0, &out_charpos, &dummy, &dummy2);
          from = out_charpos;
          if (!found) {
            if (depth == 0) goto done;
            goto lose;
          }
          ++from;
          break;

        case Smath:
          if (!sexpflag) break;
          if (from != stop && c == FETCH(from)) ++from;
          if (mathexit) {
            mathexit = false;
            goto close1;
          }
          mathexit = true;
          [[fallthrough]];
        case Sopen:
          if (!++depth) goto done;
          break;

        case Sclose:
        close1:
          if (!--depth) goto done;
          if (depth < min_depth)
            xsignal_scan("Containing expression ends prematurely", last_good, from);
          break;

        case Sstring:
        case Sstring_fence:
          temp_pos = from - 1;
          stringterm = FETCH(temp_pos);
          while (true) {
            int c_code;
            from = skip(from, stop, kInString);
            if (from >= stop) goto lose;
            c = FETCH(from);
            c_code = syntax_multibyte(from, multibyte_symbol_p);
            if (code == Sstring ? c == stringterm && c_code == Sstring : c_code == Sstring_fence) break;
            if (c_code == Scharquote || c_code == Sescape) ++from;
            ++from;
          }
          ++from;
          if (!depth && sexpflag) goto done;
          break;
        default:
          // Ignore whitespace, punctuation, quote, endcomment.
          break;
      }
    }

    // Reached end of buffer. Error if within object, return nil if
    // between.
    if (depth) goto lose;
    return Qnil;

  // End of object reached.
  done:
    count--;
  }

  while (count < 0) {
    while (from > stop) {
      int syntax;
      if (depth || !sexpflag)
        if (const int64_t on = skip_back(from, stop, kBack); on < from) {
          from = on;
          if (depth == min_depth) last_good = from;
          continue;
        }
      --from;
      c = FETCH(from);
      syntax = SWF(from);
      code = syntax_multibyte(from, multibyte_symbol_p);
      if (depth == min_depth) last_good = from;
      comstyle = 0;
      comnested = COMMENT_NESTED(syntax);
      if (code == Sendcomment) comstyle = COMMENT_STYLE(syntax, 0);
      if (from > stop && COMEND_SECOND(syntax) && prev_char_comend_first(from) &&
          !nilp(find_symbol_value(Q<"parse-sexp-ignore-comments">))) {
        // We must record the comment style encountered so that later, we
        // can match only the proper comment begin sequence of the same
        // style.
        int other_syntax;
        --from;
        other_syntax = SWF(from);
        code = Sendcomment;
        comstyle = COMMENT_STYLE(other_syntax, syntax);
        comnested |= COMMENT_NESTED(other_syntax);
      }

      // Quoting turns anything except a comment-ender into a word
      // character. Note that this cannot be true if we decremented FROM
      // in the if-statement above.
      if (code != Sendcomment && char_quoted(from)) {
        --from;
        code = Sword;
      } else if (PREFIX(syntax))
        continue;

      switch (code) {
        case Sword:
        case Ssymbol:
        case Sescape:
        case Scharquote:
          if (depth || !sexpflag) break;
          // This word counts as a sexp; count object finished after
          // passing it.
          while (from > stop) {
            temp_pos = from - 1;
            // Don't allow comment-end to be quoted.
            if (syntax_multibyte(temp_pos, multibyte_symbol_p) == Sendcomment) goto done2;
            quoted = char_quoted(temp_pos);
            if (quoted) {
              --from;
              --temp_pos;
            }
            c1 = FETCH(temp_pos);
            if (!quoted) switch (syntax_multibyte(temp_pos, multibyte_symbol_p)) {
                case Sword:
                case Ssymbol:
                case Squote:
                  break;
                default:
                  goto done2;
              }
            --from;
          }
          goto done2;

        case Smath:
          if (!sexpflag) break;
          if (from > stop) {
            temp_pos = from - 1;
            if (FETCH(temp_pos) == c) from = temp_pos;
          }
          if (mathexit) {
            mathexit = false;
            goto open2;
          }
          mathexit = true;
          [[fallthrough]];
        case Sclose:
          if (!++depth) goto done2;
          break;

        case Sopen:
        open2:
          if (!--depth) goto done2;
          if (depth < min_depth)
            xsignal_scan("Containing expression ends prematurely", last_good, from);
          break;

        case Sendcomment:
          if (nilp(find_symbol_value(Q<"parse-sexp-ignore-comments">))) break;
          found = back_comment(from, stop, comnested, comstyle, &out_charpos);
          // FIXME: if !found, it really wasn't a comment-end. For
          // single-char Sendcomment, we can't do much about it apart from
          // skipping the char. For 2-char endcomments, we could try again,
          // taking both chars as separate entities, but it's a lot of
          // trouble. We could also always just skip the entire comment-end.
          if (found) from = out_charpos;
          break;

        case Scomment_fence:
        case Sstring_fence:
          while (true) {
            if (from == stop) goto lose;
            --from;
            if (!char_quoted(from)) {
              c = FETCH(from);
              if (syntax_multibyte(from, multibyte_symbol_p) == code) break;
            }
          }
          if (code == Sstring_fence && !depth && sexpflag) goto done2;
          break;

        case Sstring:
          stringterm = FETCH(from);
          while (true) {
            if (from == stop) goto lose;
            --from;
            if (!char_quoted(from)) {
              c = FETCH(from);
              if (c == stringterm && (syntax_multibyte(from, multibyte_symbol_p) == Sstring)) break;
            }
          }
          if (!depth && sexpflag) goto done2;
          break;
        default:
          // Ignore whitespace, punctuation, quote, endcomment.
          break;
      }
    }

    // Reached start of buffer. Error if within object, return nil if
    // between.
    if (depth) goto lose;
    return Qnil;

  done2:
    count++;
  }

  return make_fixnum(from);

lose:
  xsignal_scan("Unbalanced parentheses", last_good, from);
}

// syntax.c in_2char_comment_start: does the char at PREV_FROM (with syntax
// PREV_FROM_SYNTAX) and the one at FROM start a 2-char comment?
static bool in_2char_comment_start(Ctx& c, lisp_parse_state* state, int prev_from_syntax, int64_t prev_from,
                                   int64_t from) {
  int c1, syntax;
  if (COMSTART_FIRST(prev_from_syntax) && (c1 = c.FETCH(from), syntax = c.SWF(from), COMSTART_SECOND(syntax))) {
    // Record the comment style we have entered so that only the
    // comment-end sequence of the same style actually terminates the
    // comment section.
    state->comstyle = COMMENT_STYLE(syntax, prev_from_syntax);
    bool comnested = COMMENT_NESTED(prev_from_syntax) || COMMENT_NESTED(syntax);
    state->incomment = comnested ? 1 : -1;
    state->comstr_start = prev_from;
    (void)c1;
    return true;
  }
  return false;
}

static void scan_sexps_forward(Ctx& c, lisp_parse_state* state, int64_t from, int64_t end, int64_t targetdepth,
                               bool stopbefore, int commentstop) {
  int code;
  struct level {
    int64_t last, prev;
  };
  level levelstart[100];
  level* curlevel = levelstart;
  level* endlevel = levelstart + 100;
  int64_t depth;        // Paren depth of current scanning location.
  int64_t mindepth;     // Lowest DEPTH value seen.
  bool start_quoted;    // True means starting after a char quote.
  Value tem;
  int64_t prev_from;    // Keep one character before FROM.
  int prev_from_syntax, prev_prev_from_syntax;
  bool boundary_stop = commentstop == -1;
  bool nofence;
  bool found;
  int64_t out_charpos;

  prev_from = from;
  if (from != c.BEGV()) --prev_from;

  // Use this instead of `from++'.
  auto INC_FROM = [&] {
    prev_from = from;
    prev_prev_from_syntax = prev_from_syntax;
    prev_from_syntax = c.SWF(prev_from);
    ++from;
  };

  depth = state->depth;
  start_quoted = state->quoted;
  prev_prev_from_syntax = Smax;
  prev_from_syntax = state->prev_syntax;

  tem = state->levelstarts;
  while (!nilp(tem)) {   // >= second enclosing sexps.
    Value temhd = car(tem);
    if (fixnump(temhd)) curlevel->last = xfixnum(temhd);
    if (++curlevel == endlevel) curlevel--;   // error ("Nesting too deep for parser");
    curlevel->prev = -1;
    curlevel->last = -1;
    tem = cdr(tem);
  }
  curlevel->prev = -1;
  curlevel->last = -1;

  state->quoted = false;
  mindepth = depth;

  // Enter the loop at a place appropriate for initial state.
  if (state->incomment) goto startincomment;
  if (state->instring >= 0) {
    nofence = state->instring != ST_STRING_STYLE;
    if (start_quoted) goto startquotedinstring;
    goto startinstring;
  } else if (start_quoted)
    goto startquoted;
  else if (from < end && in_2char_comment_start(c, state, prev_from_syntax, prev_from, from)) {
    INC_FROM();
    prev_from_syntax = Smax;   // the syntax has already been "used up".
    goto atcomment;
  }

  while (from < end) {
    if (!stopbefore)
      if (const int64_t on = c.skip(from, end, Ctx::kCode); on > from) {
        // of what was passed over, only where the last word began is told
        int64_t word = on;
        while (word > from && !c.word_at(word - 1)) --word;
        const bool inside = word == on;   // (it may go on)
        if (word > from) {
          while (word > from && c.word_at(word - 1)) --word;
          curlevel->last = word;
          if (inside) {   // (then the one before it is the last that is over)
            int64_t w = word;
            while (w > from && !c.word_at(w - 1)) --w;
            if (w > from) {
              while (w > from && c.word_at(w - 1)) --w;
              curlevel->prev = w;
            }
          } else {
            curlevel->prev = word;
          }
        }
        from = on;
        prev_from = from - 1;
        prev_from_syntax = c.SWF(prev_from);
        if (inside) goto symstarted;
        continue;
      }
    INC_FROM();

    if (from < end && in_2char_comment_start(c, state, prev_from_syntax, prev_from, from)) {
      INC_FROM();
      prev_from_syntax = Smax;   // the syntax has already been "used up".
      goto atcomment;
    }

    if (PREFIX(prev_from_syntax)) continue;
    code = prev_from_syntax & 0xff;
    switch (code) {
      case Sescape:
      case Scharquote:
        if (stopbefore) goto stop;   // this arg means stop at sexp start
        curlevel->last = prev_from;
      startquoted:
        if (from == end) goto endquoted;
        INC_FROM();
        goto symstarted;
        // treat following character as a word constituent
      case Sword:
      case Ssymbol:
        if (stopbefore) goto stop;   // this arg means stop at sexp start
        curlevel->last = prev_from;
      symstarted:
        while (from < end) {
          if (in_2char_comment_start(c, state, prev_from_syntax, prev_from, from)) {
            INC_FROM();
            prev_from_syntax = Smax;   // the syntax has already been "used up".
            goto atcomment;
          }
          switch (c.SYN(from)) {
            case Scharquote:
            case Sescape:
              INC_FROM();
              if (from == end) goto endquoted;
              break;
            case Sword:
            case Ssymbol:
            case Squote:
              break;
            default:
              goto symdone;
          }
          INC_FROM();
        }
      symdone:
        curlevel->prev = curlevel->last;
        break;

      case Scomment_fence:
        // Record the comment style we have entered so that only the
        // comment-end sequence of the same style actually terminates the
        // comment section.
        state->comstyle = ST_COMMENT_STYLE;
        state->incomment = -1;
        state->comstr_start = prev_from;
        goto atcomment;
      case Scomment:
        state->comstyle = COMMENT_STYLE(prev_from_syntax, 0);
        state->incomment = (COMMENT_NESTED(prev_from_syntax) ? 1 : -1);
        state->comstr_start = prev_from;
      atcomment:
        if (commentstop || boundary_stop) goto done;
      startincomment:
        // The (from == BEGV) test was to enter the loop in the middle so
        // that we find a 2-char comment ender even if we start in the
        // middle of it. We don't want to do that if we're just at the
        // beginning of the comment (think of (*) ... (*)).
        found = c.forw_comment(from, end, state->incomment, state->comstyle, from == c.BEGV() ? 0 : prev_from_syntax,
                               &out_charpos, &state->incomment, &prev_from_syntax);
        from = out_charpos;
        // Beware! prev_from and friends (except prev_from_syntax) are
        // invalid now. Luckily, the `done' doesn't use them and the
        // INC_FROM sets them to a sane value without looking at them.
        if (!found) {
          if ((prev_from_syntax & 0xff) == Sescape || (prev_from_syntax & 0xff) == Scharquote)
            goto endquoted;
          else
            goto done;
        }
        INC_FROM();
        state->incomment = 0;
        state->comstyle = 0;       // reset the comment style
        prev_from_syntax = Smax;   // For the comment closer
        if (boundary_stop) goto done;
        break;

      case Sopen:
        if (stopbefore) goto stop;   // this arg means stop at sexp start
        depth++;
        curlevel->last = prev_from;
        if (++curlevel == endlevel) curlevel--;   // error ("Nesting too deep for parser");
        curlevel->prev = -1;
        curlevel->last = -1;
        if (targetdepth == depth) goto done;
        break;

      case Sclose:
        depth--;
        if (depth < mindepth) mindepth = depth;
        if (curlevel != levelstart) curlevel--;
        curlevel->prev = curlevel->last;
        if (targetdepth == depth) goto done;
        break;

      case Sstring:
      case Sstring_fence:
        state->comstr_start = from - 1;
        if (stopbefore) goto stop;   // this arg means stop at sexp start
        curlevel->last = prev_from;
        state->instring = (code == Sstring ? c.FETCH(prev_from) : ST_STRING_STYLE);
        if (boundary_stop) goto done;
      startinstring : {
        nofence = state->instring != ST_STRING_STYLE;
        while (true) {
          int ch;
          int c_code;
          if (const int64_t on = c.skip(from, end, Ctx::kInString); on > from) {
            from = on;
            prev_from = from - 1;
            prev_from_syntax = c.SWF(prev_from);
          }
          if (from >= end) goto done;
          ch = c.FETCH(from);
          c_code = c.SYN(from);
          // Check C_CODE here so that if the char has a syntax-table
          // property which says it is NOT a string character, it does not
          // end the string.
          if (nofence && ch == state->instring && c_code == Sstring) break;
          switch (c_code) {
            case Sstring_fence:
              if (!nofence) goto string_end;
              break;
            case Scharquote:
            case Sescape:
              INC_FROM();
            startquotedinstring:
              if (from >= end) goto endquoted;
              break;
            default:
              break;
          }
          INC_FROM();
        }
      }
      string_end:
        state->instring = -1;
        curlevel->prev = curlevel->last;
        INC_FROM();
        if (boundary_stop) goto done;
        break;

      case Smath:
        // FIXME: We should do something with it.
        break;
      default:
        // Ignore whitespace, punctuation, quote, endcomment.
        break;
    }
  }
  goto done;

stop:   // Here if stopping before start of sexp.
  from = prev_from;   // We have just fetched the char that starts it;
  prev_from_syntax = prev_prev_from_syntax;
  goto done;   // but return the position before it.

endquoted:
  state->quoted = true;
done:
  state->depth = depth;
  state->mindepth = mindepth;
  state->thislevelstart = curlevel->prev;
  state->prevlevelstart = (curlevel == levelstart) ? -1 : (curlevel - 1)->last;
  state->location = from;
  state->levelstarts = Qnil;
  while (curlevel > levelstart) state->levelstarts = cons(make_fixnum((--curlevel)->last), state->levelstarts);
  state->prev_syntax = (COMSTARTEND_FIRST(prev_from_syntax) || state->quoted) ? prev_from_syntax : Smax;
}

// Convert a (lisp) parse state to the internal form used in
// scan_sexps_forward.
static void internalize_parse_state(Value external, lisp_parse_state* state) {
  Value tem;
  if (nilp(external)) {
    *state = lisp_parse_state{};
    return;
  }
  tem = car(external);
  state->depth = fixnump(tem) ? xfixnum(tem) : 0;

  external = cdr(external);
  external = cdr(external);
  external = cdr(external);
  tem = car(external);
  // Check whether we are inside string_fence-style string:
  state->instring =
      (!nilp(tem) ? (fixnump(tem) && xfixnum(tem) >= 0 && xfixnum(tem) <= 0x3FFFFF ? int(xfixnum(tem)) : ST_STRING_STYLE)
                  : -1);

  external = cdr(external);
  tem = car(external);
  state->incomment = (!nilp(tem) ? (fixnump(tem) ? xfixnum(tem) : -1) : 0);

  external = cdr(external);
  tem = car(external);
  state->quoted = !nilp(tem);

  // if the eighth element of the list is nil, we are in comment style a.
  // If it is non-nil, we are in comment style b
  external = cdr(external);
  external = cdr(external);
  tem = car(external);
  state->comstyle =
      (nilp(tem) ? 0 : (fixnump(tem) && xfixnum(tem) >= 0 && xfixnum(tem) <= ST_COMMENT_STYLE ? int(xfixnum(tem)) : ST_COMMENT_STYLE));

  external = cdr(external);
  tem = car(external);
  state->comstr_start = fixnump(tem) ? xfixnum(tem) : -1;
  external = cdr(external);
  tem = car(external);
  state->levelstarts = tem;

  external = cdr(external);
  tem = car(external);
  state->prev_syntax = nilp(tem) ? Smax : int(xfixnum(tem));
}

}  // namespace

// regex-emacs.c / skip_syntaxes with gl_state: a `syntax-table' property
// (a cons or a syntax table) overrides the char's class, and positions not
// yet propertized are first handed to internal--syntax-propertize.
int syntax_class_of(int64_t c);
int syntax_class_at(BufferObj* b, int64_t pos, int64_t c, int64_t* done) {
  if (pos >= *done) [[unlikely]] {
    Ctx ctx(b);
    ctx.propertize(pos);
    *done = ctx.done;
  }
  if (!b->props.empty()) {
    Value p = textget(b->props.plist_at(pos - 1), Q<"syntax-table">);
    if (pvecp(p, PVec::CharTable)) p = funcall_lisp(Q<"aref">, {p, make_fixnum(c)});
    if (consp(p) && fixnump(XCAR(p))) return int(xfixnum(XCAR(p)) & 0xFFFF);
  }
  return syntax_class_of(c);
}
int syntax_class_in(const Subject& s, int64_t i, int64_t c) {
  BufferObj* b = s.prop_buf;
  const int64_t pos = s.origin + i;
  if (pos >= s.done) [[unlikely]] {
    Ctx ctx(b);
    ctx.propertize(pos);
    s.done = ctx.done;
    s.run_hi = 0;   // (what it just wrote is to be read)
  }
  if (!b->props.empty()) {
    const int64_t off = pos - 1;
    if (off < s.run_lo || off >= s.run_hi) [[unlikely]] {
      const int64_t k = b->props.index_at(off);
      if (k < 0) {
        s.run_lo = off, s.run_hi = off + 1, s.run_prop = Qnil;
      } else {
        const PropRun r = b->props.runs.peek(size_t(k));
        s.run_lo = r.start, s.run_hi = r.end;
        s.run_prop = textget(r.plist, Q<"syntax-table">);
      }
    }
    Value p = s.run_prop;
    if (!nilp(p)) [[unlikely]] {
      if (pvecp(p, PVec::CharTable)) p = funcall_lisp(Q<"aref">, {p, make_fixnum(c)});
      if (consp(p) && fixnump(XCAR(p))) return int(xfixnum(XCAR(p)) & 0xFFFF);
    }
  }
  return syntax_class_of(c);
}
void subject_lookup_props(Subject& s, BufferObj* b, int64_t origin) {
  Value v = find_symbol_value(Q<"parse-sexp-lookup-properties">);
  if (nilp(v) || v == Qunbound) return;
  s.prop_buf = b;
  s.origin = origin;
  Value d = find_symbol_value(Q<"syntax-propertize--done">);
  s.done = fixnump(d) ? xfixnum(d) : INT64_MAX;
}

EL_INIT(init_syntax) {
  defvar_lisp("parse-sexp-ignore-comments", Qnil);
  defvar_lisp("parse-sexp-lookup-properties", Qnil);
  defvar_lisp("comment-end-can-be-escaped", Qnil);
  defvar_lisp("syntax-propertize--done", make_fixnum(-1));
  defvar_lisp("comment-use-syntax-ppss", Qt);
  defvar_lisp("multibyte-syntax-as-symbol", Qnil);
  defvar_lisp("open-paren-in-column-0-is-defun-start", Qt);
  defvar_lisp("words-include-escapes", Qnil);
  set_default(Q<"syntax-propertize--done">, make_fixnum(-1));
  // syntax.c: Fmake_variable_buffer_local. Without it a buffer that never
  // made it local (pp's temp buffer) sets the default, and every later
  // buffer thinks it was already propertized up to that position.
  extern void make_variable_buffer_local(Value);
  make_variable_buffer_local(Q<"syntax-propertize--done">);

  DEFUN("scan-lists", (Value from, Int64 count, Int64 depth) -> Value {
    Ctx c(current_buffer());
    return c.scan_lists(position_arg(from), count.get(), depth.get(), false);
  });
  // syntax.c Fbackward_prefix_chars: back over chars of class ' or with
  // the p flag that are not themselves quoted (syntax-table properties
  // apply, as gl_state does).
  DEFUN("backward-prefix-chars", () -> Value {
    BufferObj* b = current_buffer();
    Ctx c(b);
    int64_t beg = b->begv, opoint = b->pt, pos = b->pt;
    if (pos <= beg) return Qnil;
    --pos;
    while (!c.char_quoted(pos)) {
      int swf = c.SWF(pos);
      if ((swf & 0xff) != Squote && !PREFIX(swf)) break;
      opoint = pos;
      if (pos <= beg) break;
      --pos;
    }
    b->pt = opoint;
    return Qnil;
  });
  DEFUN("scan-sexps", (Value from, Int64 count) -> Value {
    Ctx c(current_buffer());
    return c.scan_lists(position_arg(from), count.get(), 0, true);
  });
  // (their frames are numbers and a Ctx of numbers: an unbalanced paren caught by
  // condition-case, which every show-paren and every indent asks, may jump; runtime.hpp)
  xsubr(xsymbol(Q<"scan-lists">)->function)->barrier = 0;
  xsubr(xsymbol(Q<"scan-sexps">)->function)->barrier = 0;
  // syntax.c Fforward_comment.
  DEFUN("forward-comment", (Value count) -> Value {
    BufferObj* b = current_buffer();
    Ctx cx(b);
    int64_t count1 = as<Fixnum>(count).get();
    int64_t from = b->pt;
    int64_t stop = count1 > 0 ? cx.ZV() : cx.BEGV();
    int c, c1;
    int code;
    int comstyle = 0;    // style of comment encountered
    bool comnested = false;   // whether the comment is nestable or not
    bool found;
    int64_t out_charpos;
    int64_t dummy;
    int dummy2;

    while (count1 > 0) {
      do {
        bool comstart_first;
        int syntax, other_syntax;
        if (from == stop) {
          b->pt = from;
          return Qnil;
        }
        c = cx.FETCH(from);
        syntax = cx.SWF(from);
        code = syntax & 0xff;
        comstart_first = COMSTART_FIRST(syntax);
        comnested = COMMENT_NESTED(syntax);
        comstyle = COMMENT_STYLE(syntax, 0);
        ++from;
        if (from < stop && comstart_first && (c1 = cx.FETCH(from), other_syntax = cx.SWF(from), COMSTART_SECOND(other_syntax))) {
          // We have encountered a comment start sequence and we are
          // ignoring all text inside comments. We must record the
          // comment style this sequence begins so that later, only a
          // comment end of the same style actually ends the comment
          // section.
          code = Scomment;
          comstyle = COMMENT_STYLE(other_syntax, syntax);
          comnested |= COMMENT_NESTED(other_syntax);
          ++from;
        }
      } while (code == Swhitespace || (code == Sendcomment && c == '\n'));

      if (code == Scomment_fence)
        comstyle = ST_COMMENT_STYLE;
      else if (code != Scomment) {
        b->pt = from - 1;
        return Qnil;
      }
      // We're at the start of a comment.
      found = cx.forw_comment(from, stop, comnested, comstyle, 0, &out_charpos, &dummy, &dummy2);
      from = out_charpos;
      if (!found) {
        b->pt = from;
        return Qnil;
      }
      ++from;
      // We have skipped one comment.
      count1--;
    }

    while (count1 < 0) {
      while (true) {
        int syntax;
        if (from <= stop) {
          b->pt = cx.BEGV();
          return Qnil;
        }
        --from;
        // char_quoted does UPDATE_SYNTAX_TABLE_BACKWARD (from).
        bool quoted = cx.char_quoted(from);
        c = cx.FETCH(from);
        syntax = cx.SWF(from);
        code = syntax & 0xff;
        comstyle = 0;
        comnested = COMMENT_NESTED(syntax);
        if (code == Sendcomment) comstyle = COMMENT_STYLE(syntax, 0);
        if (from > stop && COMEND_SECOND(syntax) && cx.prev_char_comend_first(from) && !cx.char_quoted(from - 1)) {
          int other_syntax;
          // We must record the comment style encountered so that later,
          // we can match only the proper comment begin sequence of the
          // same style.
          --from;
          other_syntax = cx.SWF(from);
          code = Sendcomment;
          comstyle = COMMENT_STYLE(other_syntax, syntax);
          comnested |= COMMENT_NESTED(other_syntax);
        }

        if (code == Scomment_fence) {
          // Skip until first preceding unquoted comment_fence.
          bool fence_found = false;
          int64_t ini = from;
          while (true) {
            if (from == stop) break;
            --from;
            c = cx.FETCH(from);
            if (cx.SYN(from) == Scomment_fence && !cx.char_quoted(from)) {
              fence_found = true;
              break;
            }
          }
          if (!fence_found) {
            from = ini;   // Set point to ini + 1.
            goto leave;
          } else
            // We have skipped one comment.
            break;
        } else if (code == Sendcomment) {
          found = cx.back_comment(from, stop, comnested, comstyle, &out_charpos);
          if (!found) {
            if (c == '\n')
              // This end-of-line is not an end-of-comment. Treat it like
              // a whitespace.
              continue;
            else {
              // Failure: we should go back to the end of this
              // not-quite-endcomment.
              if (cx.SYN(from) != code)
                // It was a two-char Sendcomment.
                ++from;
              goto leave;
            }
          } else {
            // We have skipped one comment.
            from = out_charpos;
            break;
          }
        } else if (code != Swhitespace || quoted) {
        leave:
          b->pt = from + 1;
          return Qnil;
        }
      }
      count1++;
    }
    b->pt = from;
    return Qt;
  });
  DEFUN("parse-partial-sexp", (Value from, Value to, Opt<Value> targetdepth, Opt<Value> stopbefore,
                               Opt<Value> oldstate, Opt<Value> commentstop) -> Value {
    BufferObj* b = current_buffer();
    Ctx c(b);
    int64_t target = INT64_MIN;
    if (targetdepth && !nilp(*targetdepth)) target = as<Fixnum>(*targetdepth).get();
    int64_t f = position_arg(from), t = position_arg(to);
    if (t < f) error("End position is smaller than start position");
    if (f < b->begv || t > b->zv) args_out_of_range(from, to);
    lisp_parse_state state;
    internalize_parse_state(oldstate.value_or(Qnil), &state);
    Value cs = commentstop.value_or(Qnil);
    scan_sexps_forward(c, &state, f, t, target, stopbefore && !nilp(*stopbefore),
                       nilp(cs) ? 0 : (cs == Q<"syntax-table"> ? -1 : 1));
    b->pt = state.location;
    GcRoot keep(state.levelstarts);
    return list({make_fixnum(state.depth), state.prevlevelstart < 0 ? Qnil : make_fixnum(state.prevlevelstart),
                 state.thislevelstart < 0 ? Qnil : make_fixnum(state.thislevelstart),
                 state.instring >= 0 ? (state.instring == ST_STRING_STYLE ? Qt : make_fixnum(state.instring)) : Qnil,
                 state.incomment < 0 ? Qt : (state.incomment == 0 ? Qnil : make_fixnum(state.incomment)),
                 boolv(state.quoted), make_fixnum(state.mindepth),
                 state.comstyle ? (state.comstyle == ST_COMMENT_STYLE ? Q<"syntax-table"> : make_fixnum(state.comstyle)) : Qnil,
                 (state.incomment || state.instring >= 0) ? make_fixnum(state.comstr_start) : Qnil, state.levelstarts,
                 state.prev_syntax == Smax ? Qnil : make_fixnum(state.prev_syntax)});
  });
}

}  // namespace el
