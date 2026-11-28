// editor/syntax.cpp — the syntax scanner (syntax.c): scan-lists, scan-sexps,
// parse-partial-sexp, forward-comment.
//
// Entries come from the buffer's syntax table (with `syntax-table' text
// properties when parse-sexp-lookup-properties is set). Supports the full
// class set (strings, escapes, char quotes, paired delimiters, generic
// string/comment fences, prefix flag) and two-character comment
// delimiters with styles a/b/c and nesting, like GNU Emacs.
#include <algorithm>
#include "editor/buffer.hpp"
#include "editor/textprop.hpp"
#include "prims/defun.hpp"

namespace el {

Value syntax_entry_of(int64_t c);

enum Cls {
  S_WS, S_PUNCT, S_WORD, S_SYMBOL, S_OPEN, S_CLOSE, S_QUOTE, S_STRING, S_MATH, S_ESCAPE, S_CHARQUOTE,
  S_COMMENT, S_ENDCOMMENT, S_INHERIT, S_COMMENT_FENCE, S_STRING_FENCE
};

constexpr int64_t F1 = 1 << 16, F2 = 1 << 17, F3 = 1 << 18, F4 = 1 << 19, FP = 1 << 20, FB = 1 << 21,
                  FN = 1 << 22, FC = 1 << 23;

struct Syn {
  int cls;
  int64_t flags;
  int64_t match;   // -1 if none
};

struct Scanner {
  BufferObj* b;
  bool lookup_props, ignore_comments;

  explicit Scanner(BufferObj* buf) : b(buf) {
    lookup_props = !nilp(find_symbol_value(Q<"parse-sexp-lookup-properties">));
    Value ic = find_symbol_value(Q<"parse-sexp-ignore-comments">);
    ignore_comments = !nilp(ic) && !(ic == Qunbound);
  }

  int64_t ch(int64_t pos) const { return int64_t(b->text[size_t(pos - 1)]); }

  Syn syn(int64_t pos) const {
    Value e = Qnil;
    if (lookup_props && !b->props.empty()) {
      Value p = textget(b->props.plist_at(pos - 1), Q<"syntax-table">);
      if (consp(p)) e = p;
      else if (pvecp(p, PVec::CharTable)) e = funcall_lisp(Q<"aref">, {p, make_fixnum(ch(pos))});
    }
    if (nilp(e)) e = syntax_entry_of(ch(pos));
    if (!consp(e) || !fixnump(XCAR(e))) return {S_WORD, 0, -1};
    int64_t code = xfixnum(XCAR(e));
    return {int(code & 0xFFFF), code & ~int64_t(0xFFFF), fixnump(XCDR(e)) ? xfixnum(XCDR(e)) : -1};
  }

  // Comment style of a comment-starter (1-char or 2-char): 0=a, 1=b, 2=c.
  static int style_of(int64_t flags_second_or_single) {
    return ((flags_second_or_single & FB) ? 1 : 0) | ((flags_second_or_single & FC) ? 2 : 0);
  }

  // Is there a comment start at POS? Returns its length (1 or 2), style, nesting.
  int comment_start_at(int64_t pos, int64_t end, int* style, bool* nested) const {
    if (pos >= end) return 0;
    Syn s = syn(pos);
    if ((s.flags & F1) && pos + 1 < end) {
      Syn t = syn(pos + 1);
      if (t.flags & F2) {
        *style = style_of(t.flags) | ((s.flags & FC) ? 2 : 0);
        *nested = (s.flags & FN) || (t.flags & FN);
        return 2;
      }
    }
    if (s.cls == S_COMMENT) {
      *style = style_of(s.flags);
      *nested = (s.flags & FN) != 0;
      return 1;
    }
    if (s.cls == S_COMMENT_FENCE) { *style = 3; *nested = false; return 1; }   // ST_COMMENT_STYLE
    return 0;
  }

  // Scan forward over a comment body starting at POS (after the starter).
  // Returns position after the comment end, or -1 if unterminated before END.
  int64_t forw_comment(int64_t pos, int64_t end, int style, bool nested, int depth) const {
    while (pos < end) {
      Syn s = syn(pos);
      int64_t c = ch(pos);
      if (style == 3) {
        if (s.cls == S_COMMENT_FENCE) return pos + 1;
        ++pos;
        continue;
      }
      if (s.cls == S_ENDCOMMENT && style_of(s.flags) == style && !((s.flags & FN) == 0 && nested && false)) {
        if (!nested || --depth == 0) return pos + 1;
        ++pos;
        continue;
      }
      if (s.cls == S_ESCAPE || s.cls == S_CHARQUOTE) {
        Value esc = find_symbol_value(Q<"comment-end-can-be-escaped">);
        if (!nilp(esc) && !(esc == Qunbound)) { pos += 2; continue; }
      }
      if ((s.flags & F3) && pos + 1 < end) {
        Syn t = syn(pos + 1);
        if ((t.flags & F4) && style_of(t.flags) == style) {
          if (!nested || --depth == 0) return pos + 2;
          pos += 2;
          continue;
        }
      }
      if (nested) {
        int st;
        bool n2;
        int len = comment_start_at(pos, end, &st, &n2);
        if (len && st == style) { ++depth; pos += len; continue; }
      }
      (void)c;
      ++pos;
    }
    return -1;
  }

  [[noreturn]] void scan_error(const char* msg, int64_t a, int64_t e) const {
    xsignal3(Q<"scan-error">, make_string_auto(msg), make_fixnum(a), make_fixnum(e));
  }

  // Skip a string starting at POS (the opening delimiter). Returns position after.
  int64_t skip_string(int64_t pos, int64_t end, int64_t start_for_err) const {
    Syn open = syn(pos);
    int64_t term = ch(pos);
    bool fence = open.cls == S_STRING_FENCE;
    ++pos;
    while (pos < end) {
      Syn s = syn(pos);
      if (fence ? s.cls == S_STRING_FENCE : (ch(pos) == term && s.cls == S_STRING)) return pos + 1;
      if (s.cls == S_ESCAPE || s.cls == S_CHARQUOTE) ++pos;
      ++pos;
    }
    scan_error("Unbalanced parentheses", start_for_err, end);
  }

  // Backward: POS is just after the closing delimiter.
  int64_t skip_string_back(int64_t pos, int64_t start, int64_t from_for_err) const {
    Syn close = syn(pos - 1);
    int64_t term = ch(pos - 1);
    bool fence = close.cls == S_STRING_FENCE;
    pos -= 1;
    while (pos > start) {
      Syn s = syn(pos - 1);
      bool quoted = pos - 1 > start && char_quoted(pos - 1, start);
      if (!quoted && (fence ? s.cls == S_STRING_FENCE : (ch(pos - 1) == term && s.cls == S_STRING))) return pos - 1;
      --pos;
    }
    scan_error("Unbalanced parentheses", start, from_for_err);
  }

  bool char_quoted(int64_t pos, int64_t start) const {
    bool q = false;
    while (pos > start) {
      Syn s = syn(pos - 1);
      if (s.cls != S_ESCAPE && s.cls != S_CHARQUOTE) break;
      q = !q;
      --pos;
    }
    return q;
  }

  // Skip whitespace and (if ignoring) comments forward. Returns new pos.
  int64_t skip_ws_comments(int64_t pos, int64_t end) const {
    while (pos < end) {
      Syn s = syn(pos);
      if (s.cls == S_WS || (s.cls == S_ENDCOMMENT && ignore_comments)) { ++pos; continue; }
      if (ignore_comments) {
        int st;
        bool nested;
        int len = comment_start_at(pos, end, &st, &nested);
        if (len) {
          int64_t e = forw_comment(pos + len, end, st, nested, 1);
          if (e < 0) return end;
          pos = e;
          continue;
        }
      }
      break;
    }
    return pos;
  }

  // scan_lists: COUNT sexps (or lists if sexpflag false) from FROM, at DEPTH.
  int64_t scan_lists(int64_t from, int64_t count, int64_t depth, bool sexpflag) {
    int64_t min_depth = std::min<int64_t>(depth, 0);
    int64_t start = b->begv, end = b->zv;
    int64_t from0 = from;
    int64_t last_good = from;
    while (count > 0) {
      bool done_one = false;
      while (from < end) {
        if (depth == min_depth) last_good = from;
        Syn s = syn(from);
        int64_t here = from;
        if (ignore_comments) {
          int st;
          bool nested;
          int len = comment_start_at(from, end, &st, &nested);
          if (len) {
            int64_t e = forw_comment(from + len, end, st, nested, 1);
            if (e < 0) { if (depth == 0) goto done; scan_error("Unbalanced parentheses", here, end); }
            from = e;
            continue;
          }
        }
        if (s.flags & FP && sexpflag) { ++from; continue; }
        switch (s.cls) {
          case S_ESCAPE:
          case S_CHARQUOTE:
            if (from + 1 >= end) scan_error("Containing expression ends prematurely", from, from);
            from += 2;
            [[fallthrough]];
          case S_WORD:
          case S_SYMBOL:
            if (s.cls == S_WORD || s.cls == S_SYMBOL) ++from;
            if (depth || !sexpflag) break;
            // Continue over the rest of the symbol.
            while (from < end) {
              Syn t = syn(from);
              if (t.cls == S_ESCAPE || t.cls == S_CHARQUOTE) {
                if (from + 1 >= end) scan_error("Containing expression ends prematurely", from, from);
                from += 2;
                continue;
              }
              if (t.cls != S_WORD && t.cls != S_SYMBOL && t.cls != S_QUOTE) break;
              ++from;
            }
            done_one = true;
            break;
          case S_COMMENT_FENCE:
          case S_COMMENT:
            if (!ignore_comments) { ++from; break; }
            ++from;
            break;
          case S_MATH:
            ++from;
            if (!sexpflag) break;
            if (from < end && ch(from) == ch(here)) ++from;
            break;
          case S_OPEN:
            ++from;
            if (++depth == 0) done_one = true;   // closed back to the starting level
            break;
          case S_CLOSE:
            ++from;
            if (--depth == 0) { done_one = true; break; }
            if (depth < min_depth)
              xsignal3(Q<"scan-error">, make_string_auto("Containing expression ends prematurely"),
                       make_fixnum(here), make_fixnum(from));
            break;
          case S_STRING:
          case S_STRING_FENCE:
            from = skip_string(from, end, last_good);
            if (!depth && sexpflag) done_one = true;
            break;
          default:
            ++from;
            break;
        }
        if (done_one) break;
      }
      if (!done_one) {
        if (depth) scan_error("Unbalanced parentheses", last_good, end);
        return -1;
      }
      --count;
    }
    while (count < 0) {
      bool done_one = false;
      while (from > start) {
        int64_t p = from - 1;
        Syn s = syn(p);
        bool quoted = char_quoted(p, start);
        if (quoted) {
          from = p - 1;
          // An escaped char is part of a symbol: continue over the symbol.
          if (!depth && sexpflag) {
            while (from > start) {
              Syn t = syn(from - 1);
              bool q = char_quoted(from - 1, start);
              if (!q && t.cls != S_WORD && t.cls != S_SYMBOL && t.cls != S_QUOTE) break;
              from -= q ? 2 : 1;
            }
            done_one = true;
          }
          if (done_one) break;
          continue;
        }
        if (ignore_comments) {
          // Comment end: skip back over the whole comment.
          if (s.cls == S_ENDCOMMENT || ((s.flags & F4) && p > start && (syn(p - 1).flags & F3))) {
            int64_t cstart = back_comment(p + 1);
            if (cstart > 0) { from = cstart; continue; }
          }
        }
        switch (s.cls) {
          case S_WORD:
          case S_SYMBOL:
          case S_ESCAPE:
          case S_CHARQUOTE:
            from = p;
            if (depth || !sexpflag) break;
            while (from > start) {
              Syn t = syn(from - 1);
              bool q = char_quoted(from - 1, start);
              if (q) { from -= 2; continue; }
              if (t.cls != S_WORD && t.cls != S_SYMBOL && t.cls != S_QUOTE) break;
              --from;
            }
            done_one = true;
            break;
          case S_MATH:
            from = p;
            if (!sexpflag) break;
            if (from > start && ch(from - 1) == ch(p)) --from;
            break;
          case S_CLOSE:
            from = p;
            if (++depth == 0) done_one = true;
            break;
          case S_OPEN:
            from = p;
            if (--depth == 0) { done_one = true; break; }
            if (depth < min_depth)
              xsignal3(Q<"scan-error">, make_string_auto("Containing expression ends prematurely"),
                       make_fixnum(p), make_fixnum(p + 1));
            break;
          case S_STRING:
          case S_STRING_FENCE:
            from = skip_string_back(from, start, from0);
            if (!depth && sexpflag) done_one = true;
            break;
          default:
            from = p;
            break;
        }
        if (done_one) break;
      }
      if (!done_one) {
        if (depth) scan_error("Unbalanced parentheses", start, from0);
        return -1;
      }
      ++count;
    }
  done:
    return from;
  }

  // Find the start of a comment ending just before END. Returns -1 if none.
  // Like Emacs's back_comment, done by parsing forward from a safe position.
  int64_t back_comment(int64_t end) const {
    int64_t start = b->begv;
    // Parse forward from the beginning of the line block until END.
    int64_t pos = start, cstart = -1;
    while (pos < end) {
      Syn s = syn(pos);
      if (s.cls == S_STRING || s.cls == S_STRING_FENCE) {
        int64_t e;
        try { e = skip_string(pos, end, pos); } catch (LispSignal&) { return -1; }
        pos = e;
        continue;
      }
      if (s.cls == S_ESCAPE || s.cls == S_CHARQUOTE) { pos += 2; continue; }
      int st;
      bool nested;
      int len = comment_start_at(pos, end, &st, &nested);
      if (len) {
        int64_t e = forw_comment(pos + len, end + 1 <= b->zv ? end : end, st, nested, 1);
        if (e == end) cstart = pos;
        if (e < 0 || e > end) return -1;
        pos = e;
        continue;
      }
      ++pos;
    }
    return cstart;
  }
};

// ------------------------------------------------------------ parse-partial-sexp
struct ParseState {
  int64_t depth = 0;
  Value innermost = Qnil;     // start of innermost containing list
  int64_t last_sexp = -1;
  Value in_string = Qnil;     // char, t (fence), or nil
  Value in_comment = Qnil;    // nil, t, or nesting depth
  bool quoted = false;
  int64_t min_depth = 0;
  Value comment_style = Qnil; // nil (a), 1 (b), 2 (c), syntax-table (generic)
  int64_t string_comment_start = -1;
  std::vector<int64_t> open_parens;
  int64_t two_char = -1;
  int64_t stop = 0;           // where parsing stopped (becomes point)
};

static Value state_to_lisp(const ParseState& s) {
  Value opens = Qnil;
  for (auto it = s.open_parens.rbegin(); it != s.open_parens.rend(); ++it) opens = cons(make_fixnum(*it), opens);
  return list({make_fixnum(s.depth), s.open_parens.empty() ? Qnil : make_fixnum(s.open_parens.back()),
               s.last_sexp < 0 ? Qnil : make_fixnum(s.last_sexp), s.in_string, s.in_comment, boolv(s.quoted),
               make_fixnum(s.min_depth), s.comment_style,
               s.string_comment_start < 0 ? Qnil : make_fixnum(s.string_comment_start), opens,
               s.two_char < 0 ? Qnil : make_fixnum(s.two_char)});
}

static ParseState state_from_lisp(Value v) {
  ParseState s;
  if (!consp(v)) return s;
  s.depth = fixnump(car(v)) ? xfixnum(car(v)) : 0;
  Value l = nthcdr_value(make_fixnum(2), v);
  s.last_sexp = fixnump(car(l)) ? xfixnum(car(l)) : -1;
  s.in_string = car(cdr(l));
  s.in_comment = car(cdr(cdr(l)));
  s.quoted = !nilp(car(cdr(cdr(cdr(l)))));
  s.comment_style = nth_value(make_fixnum(7), v);
  Value scs = nth_value(make_fixnum(8), v);
  s.string_comment_start = fixnump(scs) ? xfixnum(scs) : -1;
  for (Value o = nth_value(make_fixnum(9), v); consp(o); o = XCDR(o))
    if (fixnump(XCAR(o))) s.open_parens.push_back(xfixnum(XCAR(o)));
  s.min_depth = s.depth;
  return s;
}

static ParseState parse_partial(Scanner& sc, int64_t from, int64_t end, int64_t targetdepth, bool stopbefore,
                                Value oldstate, Value commentstop) {
  ParseState st = state_from_lisp(oldstate);
  st.min_depth = st.depth;
  int64_t pos = from;
  auto stop_target = [&]() { return targetdepth != INT64_MIN && st.depth == targetdepth; };
  auto finish_comment = [&](int style, bool nested, int64_t cs_start) -> bool {
    int64_t e = sc.forw_comment(pos, end, style, nested, 1);
    if (e < 0) {
      st.in_comment = nested ? make_fixnum(1) : Qt;
      st.comment_style = style == 3 ? Q<"syntax-table"> : style == 0 ? Qnil : make_fixnum(style);
      st.string_comment_start = cs_start;
      pos = end;
      return false;
    }
    pos = e;
    st.in_comment = Qnil;
    st.comment_style = Qnil;
    st.string_comment_start = -1;
    return true;
  };
  // Resume inside a string/comment from OLDSTATE.
  if (!nilp(st.in_comment)) {
    int style = nilp(st.comment_style) ? 0 : st.comment_style == Q<"syntax-table"> ? 3 : int(xfixnum(st.comment_style));
    if (!finish_comment(style, fixnump(st.in_comment), st.string_comment_start)) { st.stop = pos; return st; }
  } else if (!nilp(st.in_string)) {
    while (pos < end) {
      Syn s = sc.syn(pos);
      if (st.in_string == Qt ? s.cls == S_STRING_FENCE : (s.cls == S_STRING && fixnump(st.in_string) && sc.ch(pos) == xfixnum(st.in_string))) {
        ++pos;
        st.in_string = Qnil;
        st.string_comment_start = -1;
        break;
      }
      if (s.cls == S_ESCAPE || s.cls == S_CHARQUOTE) ++pos;
      ++pos;
    }
    if (!nilp(st.in_string)) { st.stop = pos; return st; }
  }
  while (pos < end) {
    Syn s = sc.syn(pos);
    int64_t here = pos;
    // Comment start.
    {
      int style;
      bool nested;
      int len = sc.comment_start_at(pos, end, &style, &nested);
      if (len) {
        if (!nilp(commentstop)) { if (commentstop == Q<"syntax-table"> || true) {} }
        pos += len;
        if (!nilp(commentstop)) {
          st.in_comment = nested ? make_fixnum(1) : Qt;
          st.comment_style = style == 3 ? Q<"syntax-table"> : style == 0 ? Qnil : make_fixnum(style);
          st.string_comment_start = here;
          { st.stop = pos; return st; }
        }
        if (!finish_comment(style, nested, here)) { st.stop = pos; return st; }
        continue;
      }
    }
    if (stopbefore && (s.cls == S_WORD || s.cls == S_SYMBOL || s.cls == S_OPEN || s.cls == S_STRING ||
                       s.cls == S_STRING_FENCE || s.cls == S_QUOTE || (s.flags & FP)))
      break;
    switch (s.cls) {
      case S_ESCAPE:
      case S_CHARQUOTE:
        st.last_sexp = here;
        if (pos + 1 >= end) { st.quoted = true; pos = end; { st.stop = pos; return st; } }
        pos += 2;
        goto symbol_tail;
      case S_WORD:
      case S_SYMBOL:
        st.last_sexp = here;
        ++pos;
      symbol_tail:
        while (pos < end) {
          Syn t = sc.syn(pos);
          if (t.cls == S_ESCAPE || t.cls == S_CHARQUOTE) {
            if (pos + 1 >= end) { st.quoted = true; pos = end; { st.stop = pos; return st; } }
            pos += 2;
            continue;
          }
          if (t.cls != S_WORD && t.cls != S_SYMBOL && t.cls != S_QUOTE) break;
          ++pos;
        }
        break;
      case S_OPEN:
        st.open_parens.push_back(here);
        ++st.depth;
        st.last_sexp = -1;
        ++pos;
        if (stop_target()) { st.stop = pos; return st; }
        break;
      case S_CLOSE:
        --st.depth;
        if (st.depth < st.min_depth) st.min_depth = st.depth;
        st.last_sexp = st.open_parens.empty() ? -1 : st.open_parens.back();
        if (!st.open_parens.empty()) st.open_parens.pop_back();
        ++pos;
        if (stop_target()) { st.stop = pos; return st; }
        break;
      case S_STRING:
      case S_STRING_FENCE: {
        // Element 2 is the last *complete* sexp: a string counts once closed.
        st.string_comment_start = here;
        st.in_string = s.cls == S_STRING_FENCE ? Qt : make_fixnum(sc.ch(here));
        ++pos;
        bool closed = false;
        while (pos < end) {
          Syn t = sc.syn(pos);
          if (s.cls == S_STRING_FENCE ? t.cls == S_STRING_FENCE : (t.cls == S_STRING && sc.ch(pos) == sc.ch(here))) {
            ++pos;
            closed = true;
            break;
          }
          if (t.cls == S_ESCAPE || t.cls == S_CHARQUOTE) {
            if (pos + 1 >= end) { st.quoted = true; pos = end; break; }
            ++pos;
          }
          ++pos;
        }
        if (!closed) { st.stop = pos; return st; }
        st.last_sexp = here;
        st.in_string = Qnil;
        st.string_comment_start = -1;
        if (!nilp(commentstop) && commentstop == Q<"syntax-table">) { st.stop = pos; return st; }
        break;
      }
      default:
        ++pos;
        break;
    }
  }
  st.stop = pos;
  return st;
}

EL_INIT(init_syntax) {
  defvar_lisp("parse-sexp-ignore-comments", Qnil);
  defvar_lisp("parse-sexp-lookup-properties", Qnil);
  defvar_lisp("comment-end-can-be-escaped", Qnil);
  defvar_lisp("syntax-propertize--done", make_fixnum(-1));
  defvar_lisp("comment-use-syntax-ppss", Qt);
  set_default(Q<"syntax-propertize--done">, make_fixnum(-1));

  DEFUN("scan-lists", (Value from, Int64 count, Int64 depth) -> Value {
    Scanner sc(current_buffer());
    int64_t r = sc.scan_lists(position_arg(from), count.get(), depth.get(), false);
    return r < 0 ? Qnil : make_fixnum(r);
  });
  DEFUN("scan-sexps", (Value from, Int64 count) -> Value {
    Scanner sc(current_buffer());
    int64_t r = sc.scan_lists(position_arg(from), count.get(), 0, true);
    return r < 0 ? Qnil : make_fixnum(r);
  });
  DEFUN("forward-comment", (Value count) -> bool {
    BufferObj* b = current_buffer();
    Scanner sc(b);
    sc.ignore_comments = true;
    int64_t n = as<Fixnum>(count).get();
    while (n > 0) {
      int64_t p = b->pt;
      while (p < b->zv && sc.syn(p).cls == S_WS) ++p;
      int st;
      bool nested;
      int len = sc.comment_start_at(p, b->zv, &st, &nested);
      if (!len) {
        // An end-comment char that is whitespace-like (newline) counts too.
        b->pt = p;
        if (p < b->zv && sc.syn(p).cls == S_ENDCOMMENT) { b->pt = p + 1; --n; continue; }
        return false;
      }
      int64_t e = sc.forw_comment(p + len, b->zv, st, nested, 1);
      if (e < 0) { b->pt = b->zv; return false; }
      b->pt = e;
      --n;
    }
    while (n < 0) {
      int64_t p = b->pt;
      while (p > b->begv && (sc.syn(p - 1).cls == S_WS ||
                             (sc.syn(p - 1).cls == S_ENDCOMMENT && sc.back_comment(p) < 0)))
        --p;
      if (p <= b->begv) { b->pt = p; return false; }
      int64_t cstart = sc.back_comment(p);
      if (cstart < 0) { b->pt = p; return false; }
      b->pt = cstart;
      ++n;
    }
    return true;
  });
  DEFUN("parse-partial-sexp", (Value from, Value to, Opt<Value> target, Opt<Value> stopbefore,
                               Opt<Value> oldstate, Opt<Value> commentstop) -> Value {
    BufferObj* b = current_buffer();
    Scanner sc(b);
    sc.ignore_comments = true;
    int64_t a = position_arg(from), e = position_arg(to);
    if (e < a) error("End position is smaller than start position");
    a = std::clamp(a, b->begv, b->zv);
    e = std::clamp(e, b->begv, b->zv);
    int64_t td = target && fixnump(*target) ? xfixnum(*target) : INT64_MIN;
    // Track the stop position by re-scanning: parse_partial advances `pos'
    // internally; we recompute by scanning again with the same state.
    ParseState st = parse_partial(sc, a, e, td, bool(stopbefore), oldstate.value_or(Qnil), commentstop.value_or(Qnil));
    b->pt = st.stop;
    return state_to_lisp(st);
  });
}

}  // namespace el
