// prims/fns_extra.cpp — remaining fns.c / data.c / editfns.c / casefiddle.c primitives.
#include <sys/stat.h>
#include <unistd.h>
#include <grp.h>
#include <algorithm>
#include <unistd.h>
#include <cmath>
#include "editor/buffer.hpp"
#include "prims/defun.hpp"
#include "prims/strings.hpp"

namespace el {

// editfns.c find_field.
static void find_field(Value pos, Value merge, Value beg_limit, int64_t* beg, Value end_limit, int64_t* end) {
  BufferObj* bo = current_buffer();
  int64_t p = nilp(pos) ? bo->pt : position_arg(pos);
  pos = make_fixnum(p);
  Value qf = Q<"field">;
  Value after = p < bo->zv ? funcall_lisp(Q<"get-char-property">, {pos, qf}) : Qnil;
  Value before = p > bo->begv ? funcall_lisp(Q<"get-char-property">, {make_fixnum(p - 1), qf}) : Qnil;
  bool at_start = false, at_end = false;
  if (nilp(merge)) {
    Value field = funcall_lisp(Q<"get-pos-property">, {pos, qf});
    if (!(field == after)) at_end = true;
    if (!(field == before)) at_start = true;
    if (nilp(field) && at_start && at_end) at_start = at_end = false;
  }
  Value qb = Q<"boundary">;
  if (beg) {
    if (at_start) *beg = p;
    else {
      Value q = pos;
      if (!nilp(merge) && (before == qb))
        q = funcall_lisp(Q<"previous-single-char-property-change">, {q, qf, Qnil, beg_limit});
      q = funcall_lisp(Q<"previous-single-char-property-change">, {q, qf, Qnil, beg_limit});
      *beg = nilp(q) ? bo->begv : xfixnum(q);
    }
  }
  if (end) {
    if (at_end) *end = p;
    else {
      Value q = pos;
      if (!nilp(merge) && (after == qb))
        q = funcall_lisp(Q<"next-single-char-property-change">, {q, qf, Qnil, end_limit});
      q = funcall_lisp(Q<"next-single-char-property-change">, {q, qf, Qnil, end_limit});
      *end = nilp(q) ? bo->zv : xfixnum(q);
    }
  }
}

Value make_bool_vector(int64_t n, bool init);
bool bool_vector_p(Value v);
int64_t bool_vector_size(Value v);
bool bool_vector_ref(Value v, int64_t i);
void bool_vector_set(Value v, int64_t i, bool b);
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

static Value casify_region(Value beg, Value end, int mode) {
  BufferObj* b = current_buffer();
  int64_t s = position_arg(beg), e = position_arg(end);
  if (s > e) std::swap(s, e);
  Value text = funcall_lisp(Q<"buffer-substring">, {make_fixnum(s), make_fixnum(e)});
  Value conv = funcall_lisp(mode == 0 ? Q<"downcase"> : mode == 1 ? Q<"upcase"> : mode == 2 ? Q<"capitalize"> : Q<"upcase-initials">, {text});
  if (equal(conv, text)) return Qnil;
  int64_t pt = b->pt;
  funcall_lisp(Q<"goto-char">, {make_fixnum(s)});
  funcall_lisp(Q<"delete-region">, {make_fixnum(s), make_fixnum(e)});
  funcall_lisp(Q<"insert">, {conv});
  funcall_lisp(Q<"goto-char">, {make_fixnum(pt)});
  return Qnil;
}

static int64_t scan_words(int64_t from, int64_t count) {
  BufferObj* b = current_buffer();
  auto word = [&](int64_t p) { return syntax_class_of(int64_t(b->text[size_t(p - 1)])) == 2; };
  int64_t p = from;
  while (count > 0) {
    while (p < b->zv && !word(p)) ++p;
    if (p >= b->zv) return -1;
    while (p < b->zv && word(p)) ++p;
    --count;
  }
  while (count < 0) {
    while (p > b->begv && !word(p - 1)) --p;
    if (p <= b->begv) return -1;
    while (p > b->begv && word(p - 1)) --p;
    ++count;
  }
  return p;
}

static Value casify_word(Value n, int mode) {
  BufferObj* b = current_buffer();
  int64_t k = as<Fixnum>(n).get();
  int64_t end = scan_words(b->pt, k);
  if (end < 0) end = k > 0 ? b->zv : b->begv;
  int64_t s = std::min(b->pt, end), e = std::max(b->pt, end);
  casify_region(make_fixnum(s), make_fixnum(e), mode);
  b->pt = std::max(b->pt, end);
  if (k < 0) b->pt = current_buffer()->pt;
  current_buffer()->pt = k > 0 ? e : b->pt;
  return Qnil;
}

EL_INIT(init_fns_extra) {
  defvar_lisp("words-include-escapes", Qnil);

  DEFUN("backward-prefix-chars", () -> Value {
    // Move back over chars with expression-prefix syntax (class quote or flag p).
    extern Value syntax_entry_of(int64_t);
    BufferObj* b = current_buffer();
    while (b->pt > b->begv) {
      Value e = syntax_entry_of(int64_t(b->text[size_t(b->pt - 2)]));
      int64_t code = consp(e) && fixnump(XCAR(e)) ? xfixnum(XCAR(e)) : 2;
      if ((code & 0xFFFF) == 6 || (code & (1 << 20))) --b->pt;
      else break;
    }
    return Qnil;
  });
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
  DEFUN("lock-buffer", (Opt<Value> f) -> Value { return Qnil; });
  DEFUN("unlock-buffer", () -> Value { return Qnil; });
  DEFUN("set-buffer-auto-saved", () -> Value { current_buffer()->autosave_modiff = current_buffer()->modiff; return Qnil; });
  DEFUN("set-buffer-local-toplevel-value", (Sym s, Value v, Opt<Value> buf) -> Value {
    funcall_lisp(Q<"set">, {s, v});
    return v;
  });
  DEFUN("describe-buffer-bindings", (Value buf, Opt<Value> prefix, Opt<Value> menus) -> Value { return Qnil; });
  DEFUN("bufferp", (Value b) -> bool { return pvecp(b, PVec::Buffer); });
  DEFUN("buffer-file-name", (Opt<Value> buf) -> Value {
    return funcall_lisp(Q<"buffer-local-value">, {Q<"buffer-file-name">, buf ? *buf : current_buffer_value()});
  });
  DEFUN("buffer-local-toplevel-value", (Sym s, Opt<Value> buf) -> Value {
    return funcall_lisp(Q<"buffer-local-value">, {s, buf ? *buf : current_buffer_value()});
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
  DEFUN("upcase-region", (Value a, Value b, Opt<Value> nc) -> Value { return casify_region(a, b, 1); });
  DEFUN("downcase-region", (Value a, Value b, Opt<Value> nc) -> Value { return casify_region(a, b, 0); });
  DEFUN("capitalize-region", (Value a, Value b, Opt<Value> nc) -> Value { return casify_region(a, b, 2); });
  DEFUN("upcase-initials-region", (Value a, Value b, Opt<Value> nc) -> Value { return casify_region(a, b, 3); });
  DEFUN("upcase-word", (Value n) -> Value { return casify_word(n, 1); });
  DEFUN("downcase-word", (Value n) -> Value { return casify_word(n, 0); });
  DEFUN("capitalize-word", (Value n) -> Value { return casify_word(n, 2); });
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
      if (fold) { p = downcase_char(p); q = downcase_char(q); }
      if (p != q) return p < q ? -int64_t(i + 1) : int64_t(i + 1);
    }
    if (x.size() < y.size()) return -int64_t(n + 1);
    if (x.size() > y.size()) return int64_t(n + 1);
    return 0;
  });
  DEFUN("subst-char-in-region", (Value a, Value b, Char from, Char to, Opt<Value> noundo) -> Value {
    BufferObj* bo = current_buffer();
    int64_t s = position_arg(a), e = position_arg(b);
    for (int64_t p = s; p < e; ++p)
      if (int64_t(bo->text[size_t(p - 1)]) == from.get()) bo->text[size_t(p - 1)] = char32_t(to.get());
    ++bo->modiff;
    bo->chars_modiff = bo->modiff;
    return Qnil;
  });
  DEFUN("translate-region-internal", (Value a, Value b, Value table) -> int64_t {
    // Like editfns.c: TABLE maps a char to a char, a vector of chars
    // (multi-char replacement), or an alist ((FROM-VECTOR . TO) ...) for
    // multi-char sources. Returns the number of characters inserted.
    BufferObj* bo = current_buffer();
    int64_t s = position_arg(a), e = position_arg(b), n = 0;
    if (s > e) std::swap(s, e);
    int64_t saved_pt = bo->pt;
    auto lookup = [&](int64_t c) -> Value {
      if (stringp(table)) return c < xstring(table)->size ? make_fixnum(string_char_at(table, c)) : Qnil;
      return aref_value(table, make_fixnum(c));
    };
    auto replace = [&](int64_t p, int64_t len, Value to) -> int64_t {
      std::vector<int64_t> chars;
      if (fixnump(to)) chars.push_back(xfixnum(to));
      else if (vectorp(to)) for (uint64_t k = 0; k < xvector(to)->size; ++k) chars.push_back(xfixnum(xvector(to)->items()[k]));
      else if (stringp(to)) chars = string_to_chars(to);
      bo->pt = p;
      funcall_lisp(Q<"delete-region">, {make_fixnum(p), make_fixnum(p + len)});
      bo->pt = p;
      funcall_lisp(Q<"insert">, {chars_to_string(chars)});
      n += int64_t(chars.size());
      return int64_t(chars.size());
    };
    for (int64_t p = s; p < e;) {
      int64_t c = int64_t(bo->text[size_t(p - 1)]);
      Value t = lookup(c);
      if (fixnump(t)) {
        if (xfixnum(t) != c) { bo->text[size_t(p - 1)] = char32_t(xfixnum(t)); ++n; ++bo->modiff; bo->chars_modiff = bo->modiff; }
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
    bo->pt = std::min(saved_pt, bo->zv);
    return n;
  });
  DEFUN("char-equal-placeholder", () -> Value { return Qnil; });
  DEFUN("string-collate-lessp", (Value a, Value b, Opt<Value> locale, Opt<Value> ic) -> bool {
    return !nilp(funcall_lisp(Q<"string-lessp">, {a, b}));
  });
  DEFUN("string-collate-equalp", (Value a, Value b, Opt<Value> locale, Opt<Value> ic) -> bool {
    return !nilp(funcall_lisp(Q<"string-equal">, {a, b}));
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
    int64_t bytes = 1;
    for (int64_t i = 1; i < p; ++i) bytes += char_bytes(int64_t(b->text[size_t(i - 1)]));
    return make_fixnum(bytes);
  });
  DEFUN("byte-to-position", (Int64 byte) -> Value {
    BufferObj* b = current_buffer();
    int64_t bytes = 1, p = 1;
    while (p < b->z() && bytes < byte.get()) { bytes += char_bytes(int64_t(b->text[size_t(p - 1)])); ++p; }
    return bytes >= byte.get() ? make_fixnum(p) : Qnil;
  });
  DEFUN("get-pos-property-placeholder", () -> Value { return Qnil; });
  DEFUN("field-beginning", (Opt<Value> pos, Opt<Value> esc, Opt<Value> lim) -> int64_t {
    int64_t b, e;
    find_field(pos ? *pos : Qnil, esc ? *esc : Qnil, lim ? *lim : Qnil, &b, Qnil, nullptr);
    return b;
  });
  DEFUN("field-end", (Opt<Value> pos, Opt<Value> esc, Opt<Value> lim) -> int64_t {
    int64_t e;
    find_field(pos ? *pos : Qnil, esc ? *esc : Qnil, Qnil, nullptr, lim ? *lim : Qnil, &e);
    return e;
  });
  DEFUN("field-string", (Opt<Value> pos) -> Value {
    int64_t b, e;
    find_field(pos ? *pos : Qnil, Qnil, Qnil, &b, Qnil, &e);
    return funcall_lisp(Q<"buffer-substring">, {make_fixnum(b), make_fixnum(e)});
  });
  DEFUN("field-string-no-properties", (Opt<Value> pos) -> Value {
    int64_t b, e;
    find_field(pos ? *pos : Qnil, Qnil, Qnil, &b, Qnil, &e);
    return funcall_lisp(Q<"buffer-substring-no-properties">, {make_fixnum(b), make_fixnum(e)});
  });
  DEFUN("delete-field", (Opt<Value> pos) -> Value {
    int64_t b, e;
    find_field(pos ? *pos : Qnil, Qnil, Qnil, &b, Qnil, &e);
    if (b < e) funcall_lisp(Q<"delete-region">, {make_fixnum(b), make_fixnum(e)});
    return Qnil;
  });
  DEFUN("constrain-to-field", (Value newpos, Value oldpos, Opt<Value> esc, Opt<Value> only, Opt<Value> inhibit) -> Value {
    BufferObj* bo = current_buffer();
    int64_t orig_point = 0;
    if (nilp(newpos)) { orig_point = bo->pt; newpos = make_fixnum(bo->pt); }
    int64_t np = position_arg(newpos), op = position_arg(oldpos);
    newpos = make_fixnum(np);
    oldpos = make_fixnum(op);
    bool fwd = np > op;
    auto gcp = [&](int64_t p, Value prop) { return funcall_lisp(Q<"get-char-property">, {make_fixnum(p), prop}); };
    Value ic = inhibit ? *inhibit : Qnil;
    Value qf = Q<"field">;
    if (nilp(symbol_value(Q<"inhibit-field-text-motion">)) && np != op &&
        (!nilp(gcp(np, qf)) || !nilp(gcp(op, qf)) || (np > bo->begv && !nilp(gcp(np - 1, qf))) ||
         (op > bo->begv && !nilp(gcp(op - 1, qf)))) &&
        (nilp(ic) || (nilp(funcall_lisp(Q<"get-pos-property">, {oldpos, ic})) &&
                      (op <= bo->begv || nilp(gcp(op, ic)) || nilp(gcp(op - 1, ic)))))) {
      int64_t fb;
      Value e = esc ? *esc : Qnil;
      if (fwd) find_field(oldpos, e, Qnil, nullptr, newpos, &fb);
      else find_field(oldpos, e, newpos, &fb, Qnil, nullptr);
      if (fwd ? fb < np : fb > np) {
        bool nl = false;
        if (only && !nilp(*only))
          for (int64_t p = std::min(fb, np); p < std::max(fb, np) && !nl; ++p) nl = bo->text[size_t(p - 1)] == U'\n';
        if (!nl) np = fb;
      }
      if (orig_point && np != orig_point) bo->pt = np;
    }
    return make_fixnum(np);
  });
  DEFUN("group-gid", () -> int64_t { return int64_t(getegid()); });
  DEFUN("group-real-gid", () -> int64_t { return int64_t(getgid()); });
  DEFUN("group-name", (Value gid) -> Value {
    if (!integerp(gid) && !floatp(gid)) wrong_type(Q<"integerp">, gid);
    if (!fixnump(gid) || xfixnum(gid) < 0 || xfixnum(gid) > 0xffffffffLL) return Qnil;
    struct group* g = getgrgid(gid_t(xfixnum(gid)));
    return g && g->gr_name ? make_string_auto(g->gr_name) : Qnil;
  });
  DEFUN("ngettext", (Str a, Str b, Int64 n) -> Value { return n.get() == 1 ? a : b; });
  DEFUN("abort-recursive-edit", () -> Value { lisp_throw(Q<"exit">, Qt); });
  DEFUN("exit-recursive-edit", () -> Value { lisp_throw(Q<"exit">, Qnil); });
  DEFUN("top-level", () -> Value { lisp_throw(Q<"top-level">, Qnil); });
  DEFUN("recursion-depth", () -> int64_t { return 0; });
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
  DEFUN("clear-this-command-keys", (Opt<Value> keep) -> Value { return Qnil; });
  DEFUN("command-modes", (Value cmd) -> Value { return get(cmd, Q<"command-modes">); });
  DEFUN("current-input-mode", () -> Value { return list({Qnil, Qnil, Qt, make_fixnum(7)}); });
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
  DEFUN("treesit-available-p", () -> bool { return false; });
  DEFUN("internal-char-font", (Value pos, Opt<Value> c) -> Value { return Qnil; });
  DEFUN("force-window-update", (Opt<Value> obj) -> Value { return Qnil; });
  DEFUN("tty-display-pixel-height", (Opt<Value> t) -> int64_t { return 25; });
  DEFUN("tty-display-pixel-width", (Opt<Value> t) -> int64_t { return 80; });
}

}  // namespace el
