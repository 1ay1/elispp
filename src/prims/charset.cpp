// prims/charset.cpp — charsets: code spaces, offset/map/subset/superset
// methods, unification, map files from etc/charsets (like charset.c).
#include "prims/charset.hpp"
#include <cstdio>
#include <fstream>
#include <sstream>
#include "core/chars.hpp"
#include "gc/heap.hpp"
#include "prims/defun.hpp"
#include "prims/strings.hpp"

namespace el {

static std::vector<std::unique_ptr<Charset>> charsets;
static std::unordered_map<uint64_t, Charset*> charset_index;   // symbol bits -> charset (aliases too)
static Value charset_priority = Qnil;
Value nconc_append(Value list, Value x);

void mark_charset_roots(Tracer& t) {
  for (auto& c : charsets) {
    t.mark(c->name); t.mark(c->plist); t.mark(c->map_name); t.mark(c->unify_map);
    t.mark(c->subset); t.mark(c->superset);
  }
  t.mark(charset_priority);
}

Charset* find_charset(Value sym) {
  if (!symbolp(sym)) return nullptr;
  auto it = charset_index.find(sym.bits);
  return it == charset_index.end() ? nullptr : it->second;
}

Charset& check_charset(Value sym) {
  Charset* c = find_charset(sym);
  if (!c) wrong_type(Q<"charsetp">, sym);
  return *c;
}

// ------------------------------------------------------------ code space
bool Charset::in_code_space(int64_t code) const {
  if (code < min_code || code > max_code) return false;
  for (int64_t d = 0; d < dimension; ++d) {
    int64_t b = (code >> (8 * d)) & 0xFF;
    if (b < code_space[2 * d] || b > code_space[2 * d + 1]) return false;
  }
  return true;
}

int64_t Charset::code_index(int64_t code) const {
  int64_t idx = 0, mul = 1;
  for (int64_t d = 0; d < dimension; ++d) {
    int64_t b = (code >> (8 * d)) & 0xFF;
    idx += (b - code_space[2 * d]) * mul;
    mul *= code_space[2 * d + 1] - code_space[2 * d] + 1;
  }
  return idx;
}

int64_t Charset::code_count() const {
  int64_t n = 1;
  for (int64_t d = 0; d < dimension; ++d) n *= code_space[2 * d + 1] - code_space[2 * d] + 1;
  return n;
}

int64_t Charset::index_to_code(int64_t idx) const {
  int64_t code = 0;
  for (int64_t d = 0; d < dimension; ++d) {
    int64_t len = code_space[2 * d + 1] - code_space[2 * d] + 1;
    code |= (code_space[2 * d] + idx % len) << (8 * d);
    idx /= len;
  }
  return code;
}

// ------------------------------------------------------------ map files
// Format: lines "0xCODE[-0xCODE2] 0xCHAR" ('#' comments). A range maps
// consecutive codes to consecutive chars.
static bool load_map_file(Value name, std::unordered_map<int64_t, int64_t>& dec,
                          std::unordered_map<int64_t, int64_t>& enc) {
  if (!stringp(name)) return false;
  std::vector<std::string> dirs;
  for (Value l = find_symbol_value(Q<"charset-map-path">); consp(l); l = XCDR(l))
    if (stringp(XCAR(l))) dirs.push_back(std::string(xstring(XCAR(l))->sv()));
  Value dd = find_symbol_value(Q<"data-directory">);
  if (stringp(dd)) dirs.push_back(std::string(xstring(dd)->sv()) + "charsets");
  std::string base(xstring(name)->sv());
  for (auto& d : dirs) {
    std::ifstream in(d + "/" + base + ".map");
    if (!in) continue;
    std::string line;
    while (std::getline(in, line)) {
      if (line.empty() || line[0] == '#') continue;
      unsigned long long a = 0, b = 0, c = 0;
      if (std::sscanf(line.c_str(), "0x%llx-0x%llx 0x%llx", &a, &b, &c) == 3) {}
      else if (std::sscanf(line.c_str(), "0x%llx 0x%llx", &a, &c) == 2) b = a;
      else continue;
      for (unsigned long long k = a; k <= b; ++k) {
        int64_t ch = int64_t(c + (k - a));
        dec[int64_t(k)] = ch;
        enc.emplace(ch, int64_t(k));
      }
    }
    return true;
  }
  return false;
}

static void ensure_map(Charset& cs) {
  if (cs.map_loaded) return;
  cs.map_loaded = true;
  load_map_file(cs.map_name, cs.decode_map, cs.encode_map);
}

static void ensure_unify(Charset& cs) {
  if (cs.unify_loaded) return;
  cs.unify_loaded = true;
  if (stringp(cs.unify_map)) load_map_file(cs.unify_map, cs.unify_decode, cs.unify_encode);
  else if (vectorp(cs.unify_map)) {
    Vector* v = xvector(cs.unify_map);
    for (uint64_t i = 0; i + 1 < v->size; i += 2)
      if (fixnump(v->items()[i]) && fixnump(v->items()[i + 1])) {
        cs.unify_decode[xfixnum(v->items()[i])] = xfixnum(v->items()[i + 1]);
        cs.unify_encode.emplace(xfixnum(v->items()[i + 1]), xfixnum(v->items()[i]));
      }
  }
}

// ------------------------------------------------------------ decode / encode
Value decode_char(Charset& cs, int64_t code) {
  if (!cs.in_code_space(code)) return Qnil;
  switch (cs.method) {
    case CharsetMethod::Offset: {
      if (cs.unified) {
        ensure_unify(cs);
        auto it = cs.unify_decode.find(code);
        if (it != cs.unify_decode.end()) return make_fixnum(it->second);
      }
      int64_t c = cs.code_offset + cs.code_index(code);
      return c >= 0 && c <= MAX_CHAR ? make_fixnum(c) : Qnil;
    }
    case CharsetMethod::Map: {
      ensure_map(cs);
      auto it = cs.decode_map.find(code);
      return it == cs.decode_map.end() ? Qnil : make_fixnum(it->second);
    }
    case CharsetMethod::Subset: {
      Value l = cs.subset;
      Charset* parent = find_charset(car(l));
      int64_t mn = xfixnum(car(cdr(l))), mx = xfixnum(car(cdr(cdr(l)))), off = xfixnum(car(cdr(cdr(cdr(l)))));
      if (!parent || code < mn || code > mx) return Qnil;
      return decode_char(*parent, code + off);
    }
    case CharsetMethod::Superset:
      for (Value l = cs.superset; consp(l); l = XCDR(l)) {
        Value e = XCAR(l);
        Charset* sub = find_charset(consp(e) ? XCAR(e) : e);
        int64_t off = consp(e) ? xfixnum(XCDR(e)) : 0;
        if (!sub) continue;
        Value r = decode_char(*sub, code - off);
        if (!nilp(r)) return r;
      }
      return Qnil;
  }
  return Qnil;
}

Value encode_char(Charset& cs, int64_t c) {
  switch (cs.method) {
    case CharsetMethod::Offset: {
      if (cs.unified) {
        ensure_unify(cs);
        auto it = cs.unify_encode.find(c);
        if (it != cs.unify_encode.end()) return make_fixnum(it->second);
      }
      int64_t idx = c - cs.code_offset;
      if (idx < 0 || idx >= cs.code_count()) return Qnil;
      int64_t code = cs.index_to_code(idx);
      return cs.in_code_space(code) ? make_fixnum(code) : Qnil;
    }
    case CharsetMethod::Map: {
      ensure_map(cs);
      auto it = cs.encode_map.find(c);
      return it == cs.encode_map.end() ? Qnil : make_fixnum(it->second);
    }
    case CharsetMethod::Subset: {
      Value l = cs.subset;
      Charset* parent = find_charset(car(l));
      if (!parent) return Qnil;
      Value pc = encode_char(*parent, c);
      if (nilp(pc)) return Qnil;
      int64_t mn = xfixnum(car(cdr(l))), mx = xfixnum(car(cdr(cdr(l)))), off = xfixnum(car(cdr(cdr(cdr(l)))));
      int64_t code = xfixnum(pc);
      return code >= mn && code <= mx ? make_fixnum(code - off) : Qnil;
    }
    case CharsetMethod::Superset:
      for (Value l = cs.superset; consp(l); l = XCDR(l)) {
        Value e = XCAR(l);
        Charset* sub = find_charset(consp(e) ? XCAR(e) : e);
        int64_t off = consp(e) ? xfixnum(XCDR(e)) : 0;
        if (!sub) continue;
        Value r = encode_char(*sub, c);
        if (!nilp(r)) return make_fixnum(xfixnum(r) + off);
      }
      return Qnil;
  }
  return Qnil;
}

Value char_charset(int64_t c, Value restriction) {
  if (consp(restriction) || pvecp(restriction, PVec::Normal)) {
    for (Value l = restriction; consp(l); l = XCDR(l))
      if (Charset* cs = find_charset(XCAR(l)); cs && !nilp(encode_char(*cs, c))) return XCAR(l);
    return Qnil;
  }
  if (c < 0x80) return Q<"ascii">;
  if (char_byte8_p(c)) return Q<"eight-bit">;
  for (Value l = charset_priority; consp(l); l = XCDR(l)) {
    Charset* cs = find_charset(XCAR(l));
    if (!cs || XCAR(l) == Q<"ascii"> || XCAR(l) == Q<"eight-bit">) continue;
    if (!nilp(encode_char(*cs, c))) return XCAR(l);
  }
  return c <= MAX_UNICODE_CHAR ? Q<"unicode"> : Q<"emacs">;
}

// ------------------------------------------------------------ definition
static void define(Value name, Value* a) {
  // a: dimension code-space min-code max-code iso-final iso-revision emacs-mule-id
  //    ascii-compatible-p supplementary-p invalid-code code-offset map subset
  //    superset unify-map plist
  Charset* cs = find_charset(name);
  bool fresh = !cs || !(cs->name == name);
  if (fresh) {
    charsets.push_back(std::make_unique<Charset>());
    cs = charsets.back().get();
    cs->id = int64_t(charsets.size() - 1);
    cs->name = name;
    charset_index[name.bits] = cs;
    set_default(Q<"charset-list">, cons(name, default_value(Q<"charset-list">)));
  }
  cs->dimension = fixnump(a[0]) ? xfixnum(a[0]) : 1;
  if (vectorp(a[1])) {
    Vector* v = xvector(a[1]);
    for (uint64_t i = 0; i < 8 && i < v->size; ++i) cs->code_space[i] = fixnump(v->items()[i]) ? xfixnum(v->items()[i]) : 0;
  }
  int64_t mn = 0, mx = 0;
  for (int64_t d = 0; d < cs->dimension; ++d) {
    mn |= cs->code_space[2 * d] << (8 * d);
    mx |= cs->code_space[2 * d + 1] << (8 * d);
  }
  cs->min_code = fixnump(a[2]) ? xfixnum(a[2]) : mn;
  cs->max_code = fixnump(a[3]) ? xfixnum(a[3]) : mx;
  cs->ascii_compatible = !nilp(a[7]);
  cs->supplementary = !nilp(a[8]);
  if (!nilp(a[10])) { cs->method = CharsetMethod::Offset; cs->code_offset = xfixnum(a[10]); }
  else if (!nilp(a[11])) { cs->method = CharsetMethod::Map; cs->map_name = a[11]; cs->map_loaded = false; }
  else if (!nilp(a[12])) { cs->method = CharsetMethod::Subset; cs->subset = a[12]; }
  else if (!nilp(a[13])) { cs->method = CharsetMethod::Superset; cs->superset = a[13]; }
  cs->unify_map = a[14];
  cs->plist = a[15];
  if (fresh && !(name == Q<"ascii">) && !(name == Q<"eight-bit">))
    charset_priority = nconc_append(charset_priority, name);
}

static void builtin(const char* n, int64_t dim, std::initializer_list<int64_t> space, int64_t offset,
                    const char* doc, bool ascii_compat) {
  Value name = intern(n);
  Value a[16];
  for (Value& x : a) x = Qnil;
  a[0] = make_fixnum(dim);
  Value cs = make_vector(8, make_fixnum(0));
  int i = 0;
  for (int64_t s : space) xvector(cs)->items()[i++] = make_fixnum(s);
  a[1] = cs;
  a[7] = boolv(ascii_compat);
  a[10] = make_fixnum(offset);
  a[15] = list({Q<":name">, name, Q<":dimension">, make_fixnum(dim), Q<":code-space">, cs, Q<":code-offset">,
                make_fixnum(offset), Q<":docstring">, make_string_auto(doc), Q<":short-name">,
                make_string_auto(n), Q<":long-name">, make_string_auto(doc)});
  define(name, a);
}

EL_INIT_PRIO(init_charsets, 38) {
  staticpro(&charset_priority);
  defvar_lisp("charset-list", Qnil);
  defvar_lisp("charset-map-path", Qnil);
  defvar_lisp("inhibit-load-charset-map", Qnil);
  defvar_lisp("current-iso639-language", Qnil);
  defvar_lisp("emacs-mule-charset-table", make_vector(256, Qnil));
  builtin("ascii", 1, {0, 127}, 0, "ASCII (ISO646 IRV)", true);
  builtin("iso-8859-1", 1, {0, 255}, 0, "Latin-1 (ISO/IEC 8859-1)", true);
  builtin("unicode", 3, {0, 255, 0, 255, 0, 16}, 0, "Unicode (ISO10646)", true);
  builtin("emacs", 3, {0, 255, 0, 255, 0, 63}, 0, "Full Emacs character set", true);
  builtin("eight-bit", 1, {128, 255}, 0x3FFF00, "Raw bytes 128-255", false);

  DEFUN("define-charset-internal", (Rest r) -> Value {
    if (r.n != 17) xsignal2(Qwrong_number_of_arguments, Q<"define-charset-internal">, make_fixnum(r.n));
    define(r[0], r.p + 1);
    return Qnil;
  });
  DEFUN("define-charset-alias", (Sym alias, Value cs) -> Value {
    charset_index[alias.value().bits] = &check_charset(cs);
    set_default(Q<"charset-list">, cons(alias, default_value(Q<"charset-list">)));
    return Qnil;
  });
  DEFUN("charsetp", (Value c) -> bool { return find_charset(c) != nullptr; });
  DEFUN("charset-plist", (Value c) -> Value { return check_charset(c).plist; });
  DEFUN("set-charset-plist", (Value c, Value pl) -> Value { check_charset(c).plist = pl; return pl; });
  DEFUN("charset-id-internal", (Opt<Value> c) -> int64_t { return check_charset(c.value_or(Qnil)).id; });
  DEFUN("charset-priority-list", (Opt<Value> highest) -> Value {
    Value l = cons(Q<"ascii">, charset_priority);
    if (highest) return Q<"ascii">;
    return funcall_lisp(Q<"copy-sequence">, {l});
  });
  DEFUN("set-charset-priority", (Rest cs) -> Value {
    Value front = Qnil;
    for (int64_t i = cs.n; i-- > 0;) {
      Charset& c = check_charset(cs[i]);
      if (!(c.name == Q<"ascii">)) front = cons(c.name, front);
    }
    Value rest = Qnil;
    for (Value l = charset_priority; consp(l); l = XCDR(l))
      if (nilp(memq_value(XCAR(l), front))) rest = cons(XCAR(l), rest);
    charset_priority = funcall_lisp(Q<"nconc">, {front, nreverse_list(rest)});
    return Qnil;
  });
  DEFUN("char-charset", (Char c, Opt<Value> restriction) -> Value { return char_charset(c.get(), restriction.value_or(Qnil)); });
  DEFUN("charset-after", (Opt<Value> pos) -> Value {
    Value ch = funcall_lisp(Q<"char-after">, {pos.value_or(Qnil)});
    return fixnump(ch) ? char_charset(xfixnum(ch), Qnil) : Qnil;
  });
  DEFUN("split-char", (Char c) -> Value {
    Value cs = char_charset(c.get(), Qnil);
    Charset& s = check_charset(cs);
    Value code = encode_char(s, c.get());
    int64_t k = fixnump(code) ? xfixnum(code) : c.get();
    Value out = Qnil;
    for (int64_t d = 0; d < s.dimension; ++d) out = cons(make_fixnum((k >> (8 * d)) & 0xFF), out);
    return cons(cs, out);
  });
  DEFUN("encode-char", (Char c, Value cs) -> Value { return encode_char(check_charset(cs), c.get()); });
  DEFUN("decode-char", (Value cs, Value code) -> Value {
    if (cs == Q<"ucs">) cs = Q<"unicode">;
    return decode_char(check_charset(cs), as<Natnum>(code).get());
  });
  DEFUN("make-char", (Value cs, Opt<Value> c1, Opt<Value> c2, Opt<Value> c3, Opt<Value> c4) -> Value {
    Charset& s = check_charset(cs);
    int64_t code = 0;
    Value bytes[4] = {c1.value_or(Qnil), c2.value_or(Qnil), c3.value_or(Qnil), c4.value_or(Qnil)};
    for (int64_t d = 0; d < s.dimension; ++d) {
      int64_t b = fixnump(bytes[d]) ? xfixnum(bytes[d]) : s.code_space[2 * (s.dimension - 1 - d)];
      code = (code << 8) | b;
    }
    Value r = decode_char(s, code);
    if (nilp(r)) args_out_of_range(cs, make_fixnum(code));
    return r;
  });
  DEFUN("map-charset-chars", (Value fn, Value cs, Opt<Value> arg, Opt<Value> from, Opt<Value> to) -> Value {
    Charset& s = check_charset(cs);
    int64_t lo = from ? xfixnum(*from) : s.min_code, hi = to ? xfixnum(*to) : s.max_code;
    // Collect decoded characters in code order, then report maximal runs.
    std::vector<int64_t> chars;
    int64_t n = s.code_count();
    if (s.method == CharsetMethod::Offset && !s.unified) {
      int64_t a = s.code_offset + s.code_index(std::max(lo, s.min_code));
      int64_t b = s.code_offset + std::min(s.code_index(std::min(hi, s.max_code)), n - 1);
      if (a <= b) funcall_lisp(fn, {cons(make_fixnum(a), make_fixnum(std::min<int64_t>(b, MAX_CHAR))), arg.value_or(Qnil)});
      return Qnil;
    }
    for (int64_t i = 0; i < n; ++i) {
      int64_t code = s.index_to_code(i);
      if (code < lo || code > hi) continue;
      Value c = decode_char(s, code);
      if (fixnump(c)) chars.push_back(xfixnum(c));
    }
    std::sort(chars.begin(), chars.end());
    for (size_t i = 0; i < chars.size();) {
      size_t j = i;
      while (j + 1 < chars.size() && chars[j + 1] <= chars[j] + 1) ++j;
      funcall_lisp(fn, {cons(make_fixnum(chars[i]), make_fixnum(chars[j])), arg.value_or(Qnil)});
      i = j + 1;
    }
    return Qnil;
  });
  DEFUN("unify-charset", (Value cs, Opt<Value> map, Opt<Value> deunify) -> Value {
    Charset& s = check_charset(cs);
    if (deunify) { s.unified = false; return Qnil; }
    if (map && !nilp(*map)) { s.unify_map = *map; s.unify_loaded = false; }
    s.unified = !nilp(s.unify_map);
    return Qnil;
  });
  DEFUN("get-unused-iso-final-char", (Value dim, Value chars) -> Value { return Qnil; });
  DEFUN("declare-equiv-charset", (Value dim, Value chars, Value final, Value cs) -> Value { return Qnil; });
  DEFUN("iso-charset", (Value dim, Value chars, Value final) -> Value { return Qnil; });
  DEFUN("clear-charset-maps", () -> Value {
    for (auto& c : charsets) {
      c->map_loaded = c->unify_loaded = false;
      c->decode_map.clear(); c->encode_map.clear(); c->unify_decode.clear(); c->unify_encode.clear();
    }
    return Qnil;
  });
  DEFUN("charset-id-placeholder", () -> Value { return Qnil; });
  DEFUN("find-charset-string", (Str s, Opt<Value> table) -> Value {
    Value out = Qnil;
    for (int64_t c : string_to_chars(s)) {
      Value cs = char_charset(c, Qnil);
      if (nilp(memq_value(cs, out))) out = cons(cs, out);
    }
    return nreverse_list(out);
  });
  DEFUN("find-charset-region", (Value a, Value b, Opt<Value> table) -> Value {
    return funcall_lisp(Q<"find-charset-string">, {funcall_lisp(Q<"buffer-substring-no-properties">, {a, b})});
  });
  DEFUN("max-char", (Opt<Value> unicode) -> int64_t { return unicode ? MAX_UNICODE_CHAR : MAX_CHAR; });
}

}  // namespace el
