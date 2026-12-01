// prims/fns_extra.cpp — remaining fns.c / data.c / editfns.c / casefiddle.c primitives.
#include <sys/stat.h>
#include <unistd.h>
#include <cerrno>
#include <clocale>
#include <cstring>
#include <cwctype>
#include <locale.h>
#include <wchar.h>
#include <string>
#include <algorithm>
#include <unistd.h>
#include <cmath>
#include "core/platform.hpp"
#include "editor/buffer.hpp"
#include "editor/insdel.hpp"
#include "libs/treesit.hpp"
#include "prims/chartab.hpp"
#include "prims/defun.hpp"
#include "prims/strings.hpp"

namespace el {

Value make_bool_vector(int64_t n, bool init);
bool bool_vector_p(Value v);
int64_t bool_vector_size(Value v);
bool bool_vector_ref(Value v, int64_t i);
void bool_vector_set(Value v, int64_t i, bool b);
void replace_range_string(BufferObj* b, int64_t from, int64_t to, Value ins_s, bool run_hooks, bool inherit);
int arith_cmp(Value a, Value b);
int syntax_class_of(int64_t c);

static Value bv_arg(Value v) {
  if (!bool_vector_p(v)) wrong_type(Q<"bool-vector-p">, v);
  return v;
}

// Bool-vector set operations: (OP A B &optional C) stores into C if given.
template <class F>
static Value bv_op(Value a, Value b, Value c, F f) {
  bv_arg(a);
  bv_arg(b);
  int64_t n = bool_vector_size(a);
  if (bool_vector_size(b) != n) xsignal2(Qwrong_length_argument, a, b);
  Value dest = nilp(c) ? make_bool_vector(n, false) : bv_arg(c);
  if (bool_vector_size(dest) != n) xsignal2(Qwrong_length_argument, a, dest);
  bool changed = nilp(c);
  for (int64_t i = 0; i < n; ++i) {
    bool v = f(bool_vector_ref(a, i), bool_vector_ref(b, i));
    if (bool_vector_ref(dest, i) != v) changed = true;
    bool_vector_set(dest, i, v);
  }
  return changed || nilp(c) ? dest : Qnil;
}

// category.c word_boundary_p
bool word_boundary_p(int64_t c1, int64_t c2) {
  Value cst = find_symbol_value(Q<"char-script-table">);
  auto script = [&](int64_t c) { return pvecp(cst, PVec::CharTable) ? aref_value(cst, make_fixnum(c)) : Qnil; };
  Value tail;
  bool dflt;
  if (script(c1) == script(c2)) {
    tail = find_symbol_value(Q<"word-separating-categories">);
    dflt = false;
  } else {
    tail = find_symbol_value(Q<"word-combining-categories">);
    dflt = true;
  }
  if (!consp(tail)) return dflt;
  Value s1 = funcall_lisp(Q<"char-category-set">, {make_fixnum(c1)});
  Value s2 = funcall_lisp(Q<"char-category-set">, {make_fixnum(c2)});
  auto member = [&](Value cat, Value set) {
    return fixnump(cat) && bool_vector_ref(set, xfixnum(cat));
  };
  for (; consp(tail); tail = XCDR(tail)) {
    Value e = XCAR(tail);
    if (!consp(e)) continue;
    Value a = XCAR(e), d = XCDR(e);
    bool ok1 = nilp(a) || (fixnump(a) && member(a, s1) && !member(a, s2));
    bool ok2 = nilp(d) || (fixnump(d) && !member(d, s1) && member(d, s2));
    if (ok1 && ok2) return !dflt;
  }
  return dflt;
}

// syntax.c scan_words: the position COUNT words from FROM, or -1.
int64_t scan_words(int64_t from, int64_t count) {
  BufferObj* b = current_buffer();
  int64_t beg = b->begv, end = b->zv;
  bool wie = !nilp(find_symbol_value(Q<"words-include-escapes">));
  Value fwbt = find_symbol_value(Q<"find-word-boundary-function-table">);
  extern int syntax_class_at(BufferObj* b, int64_t pos, int64_t c, int64_t* done);
  bool lookup = !nilp(find_symbol_value(Q<"parse-sexp-lookup-properties">));
  int64_t done = INT64_MAX;
  auto ch = [&](int64_t p) { return int64_t(b->text[size_t(p - 1)]); };
  auto syn = [&](int64_t p) { return lookup ? syntax_class_at(b, p, ch(p), &done) : syntax_class_of(ch(p)); };
  auto wordish = [&](int code) { return code == 2 || (wie && (code == 9 || code == 10)); };
  auto boundary_fn = [&](int64_t c) {
    Value f = pvecp(fwbt, PVec::CharTable) ? aref_value(fwbt, make_fixnum(c)) : Qnil;
    return symbolp(f) && !nilp(f) && !nilp(xsymbol(f)->function) ? f : Qnil;
  };
  while (count > 0) {
    int64_t ch0;
    for (;;) {
      if (from == end) return -1;
      int code = syn(from);
      ch0 = ch(from);
      ++from;
      if (wordish(code)) break;
    }
    Value func = boundary_fn(ch0);
    if (!nilp(func)) {
      Value pos = funcall_lisp(func, {make_fixnum(from - 1), make_fixnum(end)});
      if (fixnump(pos) && from < xfixnum(pos) && xfixnum(pos) <= b->zv) from = xfixnum(pos);
    } else {
      while (from != end) {
        int64_t ch1 = ch(from);
        int code = syn(from);
        if (!wordish(code) || word_boundary_p(ch0, ch1)) break;
        ++from;
        ch0 = ch1;
      }
    }
    --count;
  }
  while (count < 0) {
    int64_t ch1;
    for (;;) {
      if (from == beg) return -1;
      --from;
      int code = syn(from);
      ch1 = ch(from);
      if (wordish(code)) break;
    }
    Value func = boundary_fn(ch1);
    if (!nilp(func)) {
      Value pos = funcall_lisp(func, {make_fixnum(from), make_fixnum(beg)});
      if (fixnump(pos) && b->begv <= xfixnum(pos) && xfixnum(pos) < from) from = xfixnum(pos);
    } else {
      while (from != beg) {
        --from;
        int64_t ch0 = ch(from);
        int code = syn(from);
        if (!wordish(code) || word_boundary_p(ch0, ch1)) {
          ++from;
          break;
        }
        ch1 = ch0;
      }
    }
    ++count;
  }
  return from;
}

// fns.c/sysdep.c str_collate: wcscoll in LOCALE (or the current LC_COLLATE
// locale), optionally case-folded with towlower.
static int str_collate(Value a, Value b, Value locale, Value ic) {
  if (symbolp(a)) a = xsymbol(a)->name;
  if (symbolp(b)) b = xsymbol(b)->name;
  as<String>(a);
  as<String>(b);
  if (!nilp(locale)) as<String>(locale);
  auto wide = [](Value s) {
    std::wstring w;
    for (int64_t c : string_to_chars(s)) w.push_back(wchar_t(c));
    return w;
  };
  std::wstring p1 = wide(a), p2 = wide(b);
  int res, err;
  if (stringp(locale)) {
    std::string ln(xstring(locale)->sv());
    locale_t loc = newlocale(LC_COLLATE_MASK | LC_CTYPE_MASK, ln.c_str(), locale_t(0));
    if (!loc) error("Invalid locale %s: %s", ln.c_str(), strerror(errno));
    if (!nilp(ic)) {
      for (wchar_t& c : p1) c = wchar_t(towlower_l(wint_t(c), loc));
      for (wchar_t& c : p2) c = wchar_t(towlower_l(wint_t(c), loc));
    }
    errno = 0;
    res = wcscoll_l(p1.c_str(), p2.c_str(), loc);
    err = errno;
    freelocale(loc);
  } else {
    if (!nilp(ic)) {
      for (wchar_t& c : p1) c = wchar_t(towlower(wint_t(c)));
      for (wchar_t& c : p2) c = wchar_t(towlower(wint_t(c)));
    }
    errno = 0;
    res = wcscoll(p1.c_str(), p2.c_str());
    err = errno;
  }
  if (err) error("Invalid string for collation: %s", strerror(err));
  return res;
}

EL_INIT(init_fns_extra) {
  // emacs.c main: the locale comes from the environment (collation, ctype).
  setlocale(LC_ALL, "");
  setlocale(LC_NUMERIC, "C");   // Emacs keeps C numeric formatting
  defvar_lisp("words-include-escapes", Qnil);
  // syntax.c: a char-table of functions finding word boundaries (subword-mode).
  defvar_lisp("find-word-boundary-function-table", make_char_table(Qnil, Qnil));

  DEFUN("car-less-than-car", (Value a, Value b) -> bool { return arith_cmp(car(a), car(b)) == -1; });
  DEFUN("find-buffer", (Sym var, Value value) -> Value {
    for (Value l = funcall_lisp(Q<"buffer-list">, {}); consp(l); l = XCDR(l))
      if (funcall_lisp(Q<"buffer-local-value">, {var, XCAR(l)}) == value ||
          equal(funcall_lisp(Q<"buffer-local-value">, {var, XCAR(l)}), value))
        return XCAR(l);
    return Qnil;
  });
  DEFUN("get-file-buffer", (Str file) -> Value {
    Value f = funcall_lisp(Q<"expand-file-name">, {file});
    for (Value l = funcall_lisp(Q<"buffer-list">, {}); consp(l); l = XCDR(l)) {
      Value bf = funcall_lisp(Q<"buffer-local-value">, {Q<"buffer-file-name">, XCAR(l)});
      if (stringp(bf) && equal(bf, f)) return XCAR(l);
    }
    return Qnil;
  });
  DEFUN("get-truename-buffer", (Str file) -> Value {
    for (Value l = funcall_lisp(Q<"buffer-list">, {}); consp(l); l = XCDR(l)) {
      Value bf = funcall_lisp(Q<"buffer-local-value">, {Q<"buffer-file-truename">, XCAR(l)});
      if (stringp(bf) && equal(bf, file)) return XCAR(l);
    }
    return Qnil;
  });
  // eval.c: the value outside all let-bindings of SYMBOL's local binding in BUFFER.
  DEFUN("set-buffer-local-toplevel-value", (Sym s, Value v, Opt<Value> buf) -> Value {
    extern SpecBinding* local_toplevel_binding(Value sym, Value buf);
    Value b = buf && !nilp(*buf) ? *buf : current_buffer_value();
    if (SpecBinding* sb = local_toplevel_binding(s.value(), b)) { sb->old = v; return Qnil; }
    Value saved = current_buffer_value();
    GcRoot k(saved);
    funcall_lisp(Q<"set-buffer">, {b});
    try {
      funcall_lisp(Q<"set">, {funcall_lisp(Q<"make-local-variable">, {s.value()}), v});
    } catch (...) {
      funcall_lisp(Q<"set-buffer">, {saved});
      throw;
    }
    funcall_lisp(Q<"set-buffer">, {saved});
    return Qnil;
  });
  DEFUN("bufferp", (Value b) -> bool { return pvecp(b, PVec::Buffer); });
  DEFUN("buffer-file-name", (Opt<Value> buf) -> Value {
    return funcall_lisp(Q<"buffer-local-value">, {Q<"buffer-file-name">, buf ? *buf : current_buffer_value()});
  });
  DEFUN("buffer-local-toplevel-value", (Sym s, Opt<Value> buf) -> Value {
    extern SpecBinding* local_toplevel_binding(Value sym, Value buf);
    Value b = buf && !nilp(*buf) ? *buf : current_buffer_value();
    if (nilp(funcall_lisp(Q<"local-variable-p">, {s.value(), b}))) xsignal1(Qvoid_variable, s.value());
    if (SpecBinding* sb = local_toplevel_binding(s.value(), b)) return sb->old;
    return funcall_lisp(Q<"buffer-local-value">, {s.value(), b});
  });

  // bool vectors
  DEFUN("bool-vector-union", (Value a, Value b, Opt<Value> c) -> Value { return bv_op(a, b, c.value_or(Qnil), [](bool x, bool y) { return x || y; }); });
  DEFUN("bool-vector-intersection", (Value a, Value b, Opt<Value> c) -> Value { return bv_op(a, b, c.value_or(Qnil), [](bool x, bool y) { return x && y; }); });
  DEFUN("bool-vector-exclusive-or", (Value a, Value b, Opt<Value> c) -> Value { return bv_op(a, b, c.value_or(Qnil), [](bool x, bool y) { return x != y; }); });
  DEFUN("bool-vector-set-difference", (Value a, Value b, Opt<Value> c) -> Value { return bv_op(a, b, c.value_or(Qnil), [](bool x, bool y) { return x && !y; }); });
  DEFUN("bool-vector-not", (Value a, Opt<Value> b) -> Value {
    bv_arg(a);
    int64_t n = bool_vector_size(a);
    Value dest = b ? bv_arg(*b) : make_bool_vector(n, false);
    for (int64_t i = 0; i < n; ++i) bool_vector_set(dest, i, !bool_vector_ref(a, i));
    return dest;
  });
  DEFUN("bool-vector-subsetp", (Value a, Value b) -> bool {
    bv_arg(a);
    bv_arg(b);
    if (bool_vector_size(a) != bool_vector_size(b)) xsignal2(Qwrong_length_argument, a, b);
    for (int64_t i = 0; i < bool_vector_size(a); ++i)
      if (bool_vector_ref(a, i) && !bool_vector_ref(b, i)) return false;
    return true;
  });
  DEFUN("bool-vector-count-consecutive", (Value a, Value b, Nat i) -> int64_t {
    bv_arg(a);
    bool want = !nilp(b);
    int64_t n = 0;
    for (int64_t k = i.get(); k < bool_vector_size(a) && bool_vector_ref(a, k) == want; ++k) ++n;
    return n;
  });

  // case conversion in buffers
  DEFUN("forward-word", (Opt<Value> n) -> bool {
    BufferObj* b = current_buffer();
    int64_t k = n ? as<Fixnum>(*n).get() : 1;
    int64_t p = scan_words(b->pt, k);
    if (p < 0) { b->pt = k > 0 ? b->zv : b->begv; return false; }
    b->pt = p;
    return true;
  });

  // editfns
  DEFUN("compare-buffer-substrings", (Value b1, Value s1, Value e1, Value b2, Value s2, Value e2) -> int64_t {
    auto get = [](Value buf, Value s, Value e) {
      Value saved = current_buffer_value();
      if (!nilp(buf)) funcall_lisp(Q<"set-buffer">, {funcall_lisp(Q<"get-buffer">, {buf})});
      Value mn = funcall_lisp(Q<"point-min">, {}), mx = funcall_lisp(Q<"point-max">, {});
      Value str = funcall_lisp(Q<"buffer-substring-no-properties">, {nilp(s) ? mn : s, nilp(e) ? mx : e});
      funcall_lisp(Q<"set-buffer">, {saved});
      return string_to_chars(str);
    };
    std::vector<int64_t> x = get(b1, s1, e1), y = get(b2, s2, e2);
    bool fold = !nilp(find_symbol_value(Q<"case-fold-search">));
    size_t n = std::min(x.size(), y.size());
    for (size_t i = 0; i < n; ++i) {
      int64_t p = x[i], q = y[i];
      if (fold) { extern int64_t canon_char(int64_t); p = canon_char(p); q = canon_char(q); }   // case_canon_table
      if (p != q) return p < q ? -int64_t(i + 1) : int64_t(i + 1);
    }
    if (x.size() < y.size()) return -int64_t(n + 1);
    if (x.size() > y.size()) return int64_t(n + 1);
    return 0;
  });
  DEFUN("subst-char-in-region", (Value a, Value b, Char from, Char to, Opt<Value> noundo) -> Value {
    // editfns.c: before-change sees [first match, END) once, every
    // substitution is a record_change, after-change sees the span from the
    // first to the last substituted char. NOUNDO disables undo and locking.
    BufferObj* bo = current_buffer();
    size_t depth = specpdl.size();
    if (noundo && !nilp(*noundo)) {
      specbind(Q<"buffer-undo-list">, Qt);
      specbind(Q<"buffer-file-name">, Qnil);
    }
    bool undo = !noundo || nilp(*noundo);
    int64_t changed = 0, last_changed = 0;
    for (bool restart = true; restart;) {
      restart = false;
      int64_t s = position_arg(a), e = position_arg(b);
      if (s > e) std::swap(s, e);
      if (s < bo->begv || e > bo->zv) args_out_of_range(a, b);
      for (int64_t p = s; p < e; ++p) {
        if (int64_t(bo->text[size_t(p - 1)]) != from.get()) continue;
        if (changed < 0) changed = p;
        else if (!changed) {
          changed = -1;
          modify_begin(bo, p, e);
          ++bo->modiff;
          bo->chars_modiff = bo->modiff;
          bo->modified = true;
          if (!undo) {
            if (bo->save_modiff == bo->modiff - 1) bo->save_modiff = bo->modiff;
            if (bo->autosave_modiff == bo->modiff - 1) bo->autosave_modiff = bo->modiff;
          }
          restart = true;  // the hooks may have changed the buffer
          break;
        }
        buffer_set_char(bo, p, to.get(), undo);
        last_changed = p + 1;
      }
    }
    if (changed > 0) signal_after_change(bo, changed, last_changed, last_changed - changed);
    unbind_to(depth);
    return Qnil;
  });
  DEFUN("translate-region-internal", (Value a, Value b, Value table) -> int64_t {
    // Like editfns.c: TABLE maps a char to a char, a vector of chars
    // (multi-char replacement), or an alist ((FROM-VECTOR . TO) ...) for
    // multi-char sources. Returns the number of characters inserted.
    BufferObj* bo = current_buffer();
    int64_t s = position_arg(a), e = position_arg(b), n = 0;
    if (s > e) std::swap(s, e);
    auto lookup = [&](int64_t c) -> Value {
      if (stringp(table)) return c < xstring(table)->size ? make_fixnum(string_char_at(table, c)) : Qnil;
      return aref_value(table, make_fixnum(c));
    };
    auto replace = [&](int64_t p, int64_t len, Value to) -> int64_t {
      std::vector<int64_t> chars;
      if (fixnump(to)) chars.push_back(xfixnum(to));
      else if (vectorp(to)) for (uint64_t k = 0; k < xvector(to)->size; ++k) chars.push_back(xfixnum(xvector(to)->items()[k]));
      else if (stringp(to)) chars = string_to_chars(to);
      // editfns.c: replace_range (one hooked change; point/markers as insdel.c).
      replace_range_string(bo, p, p + len, chars_to_string(chars), true, false);
      n += int64_t(chars.size());
      return int64_t(chars.size());
    };
    // editfns.c: modify_text on the whole region (before-change once),
    // then each same-length substitution is record_change + after-change.
    modify_begin(bo, s, e);
    ++bo->modiff;
    bo->chars_modiff = bo->modiff;
    bo->modified = true;
    for (int64_t p = s; p < e;) {
      int64_t c = int64_t(bo->text[size_t(p - 1)]);
      Value t = lookup(c);
      if (fixnump(t)) {
        if (xfixnum(t) != c) {
          buffer_set_char(bo, p, xfixnum(t), true);
          signal_after_change(bo, p, p + 1, 1);
          ++n;
        }
        ++p;
        continue;
      }
      if (vectorp(t) || stringp(t)) {
        int64_t len = replace(p, 1, t);
        e += len - 1;
        p += len;
        continue;
      }
      if (consp(t)) {
        bool done = false;
        for (Value l = t; consp(l) && !done; l = XCDR(l)) {
          Value ent = XCAR(l);
          if (!consp(ent) || !vectorp(XCAR(ent))) continue;
          Vector* from = xvector(XCAR(ent));
          int64_t len = int64_t(from->size);
          if (p + len > e) continue;
          bool match = true;
          for (int64_t k = 0; k < len && match; ++k)
            match = fixnump(from->items()[k]) && int64_t(bo->text[size_t(p - 1 + k)]) == xfixnum(from->items()[k]);
          if (!match) continue;
          int64_t ins = replace(p, len, XCDR(ent));
          e += ins - len;
          p += ins;
          done = true;
        }
        if (!done) ++p;
        continue;
      }
      ++p;
    }
    return n;
  });
  DEFUN("char-equal-placeholder", () -> Value { return Qnil; });
  DEFUN("string-collate-lessp", (Value a, Value b, Opt<Value> locale, Opt<Value> ic) -> bool {
    return str_collate(a, b, locale.value_or(Qnil), ic.value_or(Qnil)) < 0;
  });
  DEFUN("string-collate-equalp", (Value a, Value b, Opt<Value> locale, Opt<Value> ic) -> bool {
    return str_collate(a, b, locale.value_or(Qnil), ic.value_or(Qnil)) == 0;
  });
  DEFUN("byte-to-string", (Value b) -> Value {
    int64_t v = as<Fixnum>(b).get();
    if (v < 0 || v > 255) error("Invalid byte");
    char c = char(v);
    return make_string({&c, 1}, false);
  });
  DEFUN("byteorder", () -> int64_t { return 'l'; });
  DEFUN("position-bytes", (Value pos) -> Value {
    BufferObj* b = current_buffer();
    int64_t p = position_arg(pos);
    if (p < 1 || p > b->z()) return Qnil;
    if (!b->multibyte) return make_fixnum(p);   // unibyte: a character is a byte
    int64_t bytes = 1;
    for (int64_t i = 1; i < p; ++i) bytes += char_bytes(int64_t(b->text[size_t(i - 1)]));
    return make_fixnum(bytes);
  });
  DEFUN("byte-to-position", (Int64 byte) -> Value {
    // editfns.c: nil outside [BEG_BYTE, Z_BYTE]; a byte inside a
    // multibyte char maps to that char's position.
    BufferObj* b = current_buffer();
    int64_t target = byte.get();
    if (target < 1) return Qnil;
    if (!b->multibyte) return target > b->z() ? Qnil : make_fixnum(target);
    int64_t bytes = 1, p = 1;
    while (p < b->z()) {
      int64_t nb = bytes + char_bytes(int64_t(b->text[size_t(p - 1)]));
      if (nb > target) break;
      bytes = nb;
      ++p;
    }
    if (p == b->z() && bytes < target) return Qnil;
    return make_fixnum(p);
  });
  DEFUN("get-pos-property-placeholder", () -> Value { return Qnil; });
  DEFUN("ngettext", (Str a, Str b, Int64 n) -> Value { return n.get() == 1 ? a : b; });
  DEFUN("top-level", () -> Value { lisp_throw(Q<"top-level">, Qnil); });
  DEFUN("command-error-default-function", (Value data, Value ctx, Value caller) -> Value {
    extern Value error_message_string(Value);
    Value msg = error_message_string(data);
    std::string out;
    if (stringp(ctx)) out += std::string(xstring(ctx)->sv());
    out += std::string(xstring(msg)->sv());
    funcall_lisp(Q<"message">, {make_string_auto("%s"), make_string_auto(out)});
    return Qnil;
  });
  DEFUN("daemon-initialized", () -> Value { return Qnil; });
  DEFUN("zlib-available-p", () -> bool { return true; });
  DEFUN("access-file", (Str f, Str op) -> Value {
    extern std::string expand_file_name(std::string, std::string);
    std::string p = expand_file_name(std::string(f->sv()), "");
    if (access(p.c_str(), F_OK) != 0)
      xsignal3(Qfile_missing, op, make_string_auto("No such file or directory"), f);
    return Qnil;
  });
  DEFUN("bitmap-spec-p", (Value v) -> bool { return false; });
  DEFUN("clear-buffer-auto-save-failure", () -> Value { return Qnil; });
  DEFUN("combine-after-change-execute", () -> Value { return Qnil; });
  DEFUN("debugger-trap", () -> Value { return Qnil; });
  DEFUN("command-modes", (Value cmd) -> Value { return get(cmd, Q<"command-modes">); });
  // keyboard.c input modes. In batch the selected frame is not a tty frame:
  // flow control and meta mode only apply to tty terminals, so the setters
  // are no-ops there and current-input-mode reports the non-tty values.
  DEFUN("current-input-mode", () -> Value {
    static Value quit = make_fixnum(7);
    return list({Qt, Qnil, Qt, quit});
  });
  DEFUN("set-input-interrupt-mode", (Value interrupt) -> Value { return Qnil; });
  DEFUN("set-output-flow-control", (Value flow, Opt<Value> terminal) -> Value { return Qnil; });
  DEFUN("set-input-meta-mode", (Value meta, Opt<Value> terminal) -> Value { return Qnil; });
  DEFUN("set-quit-char", (Value quit) -> Value {
    // Needs the controlling tty's terminal, which batch Emacs lacks.
    return Qnil;
  });
  DEFUN("set-input-mode", (Value interrupt, Value flow, Value meta, Opt<Value> quit) -> Value { return Qnil; });
  DEFUN("text-quoting-style", () -> Value {
    Value s = find_symbol_value(Q<"text-quoting-style">);
    return nilp(s) || s == Qunbound ? Q<"curve"> : s;
  });
  DEFUN("file-accessible-directory-p", (Str f) -> bool {
    extern std::string expand_file_name(std::string, std::string);
    std::string p = expand_file_name(std::string(f->sv()), "");
    struct stat sb;
    return stat(p.c_str(), &sb) == 0 && S_ISDIR(sb.st_mode) && access(p.c_str(), X_OK) == 0;
  });
  DEFUN("internal-char-font", (Value pos, Opt<Value> c) -> Value { return Qnil; });
  DEFUN("force-window-update", (Opt<Value> obj) -> Value { return Qnil; });
  DEFUN("tty-display-pixel-height", (Opt<Value> t) -> int64_t { return 25; });
  DEFUN("tty-display-pixel-width", (Opt<Value> t) -> int64_t { return 80; });
}

}  // namespace el
