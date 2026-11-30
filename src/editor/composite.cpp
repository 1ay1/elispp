// editor/composite.cpp — composite.c: static compositions.
//
// A static composition is the `composition' text property in Form-A
//   ((LENGTH . COMPONENTS) . MODIFICATION-FUNC)
// which, when first examined, is registered and rewritten in place to
// Form-B (ID LENGTH COMPONENTS-VEC . MODIFICATION-FUNC), exactly as
// composite.c's get_composition_id does. Automatic (font-driven)
// compositions belong to the display; in batch Emacs they never apply.
#include <algorithm>
#include <vector>
#include "editor/buffer.hpp"
#include "dump/dump.hpp"
#include "prims/chartab.hpp"
#include "prims/defun.hpp"

namespace el {

static Value composition_table = Qnil;   // equal hash table: COMPONENTS-VEC -> ID
static int64_t n_compositions = 0;
struct Comp { Value key; int method; int64_t width; };
static std::vector<Comp> comps;   // keys rooted through composition_table

enum { RELATIVE = 0, WITH_ALTCHARS = 1, WITH_RULE_ALTCHARS = 2 };

// get_composition_id: register PROP (Form-A) covering NCHARS chars starting
// at START of STRING (or the buffer); rewrite PROP to Form-B. -1 if invalid.
static int64_t get_composition_id(int64_t start, int64_t nchars, Value prop, Value string) {
  if (nchars == 0 || !consp(prop)) return -1;
  Value id = XCAR(prop);
  if (fixnump(id)) return xfixnum(id) >= 0 && xfixnum(id) < n_compositions ? xfixnum(id) : -1;
  if (!consp(id)) return -1;
  Value length = XCAR(id);
  if (!fixnump(length) || xfixnum(length) != nchars) return -1;
  Value components = XCDR(id);
  Value key;
  if (fixnump(components)) key = make_vector(1, components);
  else if (stringp(components) || consp(components)) key = funcall_lisp(Q<"vconcat">, {components});
  else if (vectorp(components)) key = components;
  else if (nilp(components)) {
    key = make_vector(nchars, Qnil);
    for (int64_t i = 0; i < nchars; ++i)
      xvector(key)->items()[i] = nilp(string) ? funcall_lisp(Q<"char-after">, {make_fixnum(start + i)})
                                              : funcall_lisp(Q<"aref">, {string, make_fixnum(start + i)});
  } else {
    return -1;
  }
  GcRoot kk(key);
  if (nilp(composition_table)) composition_table = funcall_lisp(Q<"make-hash-table">, {Qktest, Qequal});
  Value found = funcall_lisp(Q<"gethash">, {key, composition_table});
  if (fixnump(found)) {
    int64_t n = xfixnum(found);
    xcons(prop)->car = found;
    xcons(prop)->cdr = cons(make_fixnum(nchars), cons(comps[size_t(n)].key, XCDR(prop)));
    return n;
  }
  // Validate component vectors: odd length, all integers (char rule char ...).
  uint64_t len = xvector(key)->size;
  if (vectorp(components) && len >= 2 && vectorp(xvector(components)->items()[0])) {
    for (uint64_t i = 1; i < len; ++i) if (!vectorp(xvector(key)->items()[i])) return -1;
  } else if (vectorp(components) || consp(components)) {
    if (len % 2 == 0) return -1;
    for (uint64_t i = 0; i < len; ++i) if (!fixnump(xvector(key)->items()[i])) return -1;
  }
  int method = nilp(components) ? RELATIVE
               : (fixnump(components) || stringp(components)) ? WITH_ALTCHARS : WITH_RULE_ALTCHARS;
  int64_t glyph_len = method == WITH_RULE_ALTCHARS ? int64_t((len + 1) / 2) : int64_t(len);
  // Width: in batch every character is one column wide except wide ones.
  int64_t width = 0;
  for (int64_t i = 0; i < glyph_len; ++i) {
    Value c = xvector(key)->items()[method == WITH_RULE_ALTCHARS ? i * 2 : i];
    if (fixnump(c)) {
      int64_t w = xfixnum(funcall_lisp(Q<"char-width">, {c}));
      if (method == RELATIVE || method == WITH_ALTCHARS) width = std::max<int64_t>(width, w);
      else width = std::max<int64_t>(width, w);
    }
  }
  if (method == RELATIVE) {
    width = 0;
    for (uint64_t i = 0; i < len; ++i)
      if (fixnump(xvector(key)->items()[i]))
        width = std::max<int64_t>(width, xfixnum(funcall_lisp(Q<"char-width">, {xvector(key)->items()[i]})));
  }
  int64_t n = n_compositions++;
  comps.push_back({key, method, width});
  funcall_lisp(Q<"puthash">, {key, make_fixnum(n), composition_table});
  xcons(prop)->car = make_fixnum(n);
  xcons(prop)->cdr = cons(make_fixnum(nchars), cons(key, XCDR(prop)));
  return n;
}

// composition_valid_p: the property covers exactly its recorded length.
static bool composition_valid_p(int64_t start, int64_t end, Value prop) {
  if (!consp(prop)) return false;
  Value id = XCAR(prop);
  if (fixnump(id)) {
    Value rest = XCDR(prop);
    return consp(rest) && fixnump(XCAR(rest)) && xfixnum(XCAR(rest)) == end - start;
  }
  return consp(id) && fixnump(XCAR(id)) && xfixnum(XCAR(id)) == end - start;
}

// find_composition: the composition property run around POS.
static bool find_composition(int64_t pos, int64_t limit, int64_t* start, int64_t* end, Value* prop,
                             Value string) {
  Value p = make_fixnum(pos);
  Value v = funcall_lisp(Q<"get-text-property">, {p, Q<"composition">, string});
  if (nilp(v)) {
    // Look for one between POS and LIMIT.
    if (limit < 0) return false;
    Value next = limit > pos ? funcall_lisp(Q<"next-single-property-change">, {p, Q<"composition">, string, make_fixnum(limit)})
                             : funcall_lisp(Q<"previous-single-property-change">, {p, Q<"composition">, string, make_fixnum(limit)});
    if (nilp(next) || next == make_fixnum(limit)) return false;
    pos = limit > pos ? xfixnum(next) : xfixnum(next) - 1;
    p = make_fixnum(pos);
    v = funcall_lisp(Q<"get-text-property">, {p, Q<"composition">, string});
    if (nilp(v)) return false;
  }
  Value s = funcall_lisp(Q<"previous-single-property-change">,
                         {make_fixnum(pos + 1), Q<"composition">, string});
  Value e = funcall_lisp(Q<"next-single-property-change">, {p, Q<"composition">, string});
  int64_t lo = nilp(string) ? current_buffer()->begv : 0;
  int64_t hi = nilp(string) ? current_buffer()->zv : xstring(string)->size;
  *start = nilp(s) ? lo : xfixnum(s);
  *end = nilp(e) ? hi : xfixnum(e);
  *prop = v;
  return true;
}

static void compose_text(int64_t start, int64_t end, Value components, Value modfunc, Value string) {
  Value prop = cons(cons(make_fixnum(end - start), components), modfunc);
  funcall_lisp(Q<"put-text-property">, {make_fixnum(start), make_fixnum(end), Q<"composition">, prop, string});
}


// ------------------------------------------------------------ automatic
// composite.c: glyph strings for automatic compositions. Without fonts
// (batch / tty frames) the header's font slot is the terminal coding
// system and every glyph is [FROM TO CHAR CODE WIDTH LBEARING RBEARING
// ASCENT DESCENT ADJUSTMENT] with the char's own width.
static Value gstring_hash_table = Qnil, gstring_work = Qnil;

static Value gstring_cache() {
  if (nilp(gstring_hash_table))
    gstring_hash_table = funcall_lisp(Q<"make-hash-table">, {Q<":test">, Qequal, Q<":size">, make_fixnum(311)});
  return gstring_hash_table;
}

static Value composition_get_gstring(Value from, Value to, Value font_object, Value string) {
  if (nilp(font_object) || !nilp(funcall_lisp(Q<"framep">, {font_object})) || !nilp(funcall_lisp(Q<"terminal-live-p">, {font_object})))
    font_object = funcall_lisp(Q<"terminal-coding-system">, {});
  int64_t f, t;
  if (nilp(string)) {
    if (!current_buffer()->multibyte) error("Attempt to shape unibyte text");
    f = position_arg(from);
    t = position_arg(to);
    if (f > t) std::swap(f, t);
    if (f < current_buffer()->begv || t > current_buffer()->zv) args_out_of_range(from, to);
  } else {
    check_string(string);
    int64_t n = xstring(string)->size;
    f = nilp(from) ? 0 : xfixnum(from);
    t = nilp(to) ? n : xfixnum(to);
    if (f < 0) f += n;
    if (t < 0) t += n;
    if (!(0 <= f && f <= t && t <= n)) args_out_of_range(string, cons(from, to));
  }
  int64_t len = t - f;
  if (len == 0) error("Attempt to shape zero-length text");
  Value header = make_vector(len + 1, Qnil);
  GcRoot kh(header);
  xvector(header)->items()[0] = font_object;
  for (int64_t i = 0; i < len; ++i)
    xvector(header)->items()[i + 1] = nilp(string) ? make_fixnum(int64_t(current_buffer()->text[size_t(f + i - 1)]))
                                                   : funcall_lisp(Q<"aref">, {string, make_fixnum(f + i)});
  Value cached = funcall_lisp(Q<"gethash">, {header, gstring_cache(), Qnil});
  if (!nilp(cached)) return cached;
  // fill_gstring_body
  // composite.c reuses one gstring_work vector (initially 10 slots,
  // grown as needed); its glyph vectors are reused too and unused glyph
  // slots are nil.
  if (nilp(gstring_work)) gstring_work = make_vector(10, Qnil);
  if (int64_t(xvector(gstring_work)->size) - 2 < len) gstring_work = make_vector(len + 2, Qnil);
  Value gs = gstring_work;
  xvector(gs)->items()[0] = header;
  xvector(gs)->items()[1] = Qnil;
  for (int64_t i = 0; i < len; ++i) {
    Value c = xvector(header)->items()[i + 1];
    Value w = funcall_lisp(Q<"char-width">, {c});
    Value g = xvector(gs)->items()[i + 2];
    if (nilp(g)) { g = make_vector(10, Qnil); xvector(gs)->items()[i + 2] = g; }
    Value* it = xvector(g)->items();
    it[0] = make_fixnum(i); it[1] = make_fixnum(i); it[2] = c; it[3] = c;
    it[4] = w; it[5] = make_fixnum(0); it[6] = w; it[7] = make_fixnum(1); it[8] = make_fixnum(0);
    it[9] = Qnil;
  }
  for (int64_t i = len + 2; i < int64_t(xvector(gs)->size); ++i) xvector(gs)->items()[i] = Qnil;
  return gs;
}

// composition_gstring_put_cache.
static Value gstring_put_cache(Value gstring) {
  Vector* v = xvector(gstring);
  int64_t len = 0;
  while (len < int64_t(v->size) - 2 && !nilp(v->items()[len + 2])) ++len;
  Value copy = make_vector(len + 2, Qnil);
  GcRoot kc(copy);
  xvector(copy)->items()[0] = funcall_lisp(Q<"copy-sequence">, {v->items()[0]});
  for (int64_t i = 0; i < len; ++i) xvector(copy)->items()[i + 2] = funcall_lisp(Q<"copy-sequence">, {v->items()[i + 2]});
  Value h = gstring_cache();
  int64_t id = xfixnum(funcall_lisp(Q<"hash-table-count">, {h}));
  funcall_lisp(Q<"puthash">, {xvector(copy)->items()[0], copy, h});
  xvector(copy)->items()[1] = make_fixnum(id);
  return copy;
}

static bool inhibit_auto_composition() {
  Value v = find_symbol_value(Q<"auto-composition-mode">);
  if (nilp(v)) return true;
  if (stringp(v)) {
    Value name = funcall_lisp(Q<"tty-type">, {});
    if (stringp(name) && !nilp(funcall_lisp(Q<"string=">, {v, name}))) return true;
  }
  return false;
}

// char_composable_p: Z?/C? categories are not composable except ZWNJ,
// ZWJ, Zs and emoji tag characters.
static bool char_composable_p(int64_t c) {
  if (c < ' ') return false;
  if (c == 0x200C || c == 0x200D || (0xE0020 <= c && c <= 0xE007F)) return true;
  Value t = find_symbol_value(Q<"unicode-category-table">);
  if (!char_table_p(t)) return false;
  Value v = xchartab(t)->get(c);
  return fixnump(v) && xfixnum(v) <= 23;   // UNICODE_CATEGORY_Zs
}

static int64_t char_at(Value string, int64_t pos) {
  return nilp(string) ? int64_t(current_buffer()->text[size_t(pos - 1)]) : xfixnum(funcall_lisp(Q<"aref">, {string, make_fixnum(pos)}));
}

// autocmp_chars: try RULE ([PATTERN PREV-CHARS FUNC]) at CHARPOS.
static Value autocmp_chars(Value rule, int64_t charpos, int64_t limit, Value string) {
  size_t depth = specpdl.size();
  Value md = funcall_lisp(Q<"match-data">, {});
  GcRoot kmd(md);
  Value re = xvector(rule)->items()[0];
  int64_t len;
  if (nilp(re)) len = 1;
  else if (!stringp(re)) return Qnil;
  else {
    // fast_looking_at (re, charpos, ..., limit)
    len = 0;
    Value m;
    {
      if (nilp(string)) limit = std::min(limit, current_buffer()->zv);
      if (charpos >= limit) return Qnil;
      Value sub = nilp(string) ? funcall_lisp(Q<"buffer-substring-no-properties">, {make_fixnum(charpos), make_fixnum(limit)})
                               : funcall_lisp(Q<"substring-no-properties">, {string, make_fixnum(charpos), make_fixnum(limit)});
      GcRoot ks(sub);
      // A match must start at CHARPOS (fast_looking_at).
      m = funcall_lisp(Q<"string-match">, {re, sub});
      if (fixnump(m) && xfixnum(m) == 0) len = xfixnum(funcall_lisp(Q<"match-end">, {make_fixnum(0)}));
    }
  }
  funcall_lisp(Q<"set-match-data">, {md, Qt});
  if (len <= 0) return Qnil;
  int64_t to = charpos + len;
  Value font_object = funcall_lisp(Q<"selected-frame">, {});
  Value lgstring = composition_get_gstring(make_fixnum(charpos), make_fixnum(to), font_object, string);
  GcRoot kl(lgstring);
  if (nilp(xvector(lgstring)->items()[1])) {
    Value pt = make_fixnum(current_buffer()->pt);
    Value fn = find_symbol_value(Q<"auto-composition-function">);
    HandlerState hs;
    try {
      lgstring = funcall_lisp(fn, {xvector(rule)->items()[2], make_fixnum(charpos), make_fixnum(to), font_object, string, Qnil});
    } catch (LispSignal&) {
      hs.restore();   // safe_calln
      lgstring = Qnil;
    }
    if (nilp(string)) current_buffer()->pt = std::clamp(xfixnum(pt), current_buffer()->begv, current_buffer()->zv);
  }
  unbind_to(depth);
  return lgstring;
}

static int64_t lgstring_char_len(Value gs) {
  return int64_t(xvector(xvector(gs)->items()[0])->size) - 1;
}

// find_automatic_composition (composite.c), cases (1)-(4).
static bool find_automatic_composition(int64_t pos, int64_t limit, int64_t backlim, int64_t* start, int64_t* end,
                                       Value* gstring, Value string) {
  constexpr int64_t MAX_AUTO_COMPOSITION_LOOKBACK = 3;
  if (nilp(funcall_lisp(Q<"get-buffer-window">, {current_buffer_value(), Qnil}))) return false;
  int64_t head, tail;
  if (nilp(string)) {
    BufferObj* b = current_buffer();
    if (backlim < 0) {
      head = pos;
      while (head > b->begv && b->text[size_t(head - 2)] != U'\n') --head;
    } else {
      head = backlim;
    }
    tail = b->zv;
  } else {
    head = std::max<int64_t>(backlim, 0);
    tail = xstring(string)->size;
  }
  if (limit < 0) limit = pos;
  int64_t fore_check_limit =
      limit <= pos ? std::min(tail, pos + 1 + MAX_AUTO_COMPOSITION_LOOKBACK) : std::min(tail, limit + MAX_AUTO_COMPOSITION_LOOKBACK);
  int64_t cur = pos, prev;
  if (cur >= tail) return false;
  Value table = find_symbol_value(Q<"composition-function-table">);
  for (;;) {
    int64_t c = char_at(string, cur);
    bool skip_rewind = false;
    if (!char_composable_p(c)) {
      if (limit <= pos) {
        do {
          if (cur <= limit) return false;
          --cur;
          c = char_at(string, cur);
        } while (!char_composable_p(c));
        fore_check_limit = cur + 1;
      } else {
        skip_rewind = true;
      }
    }
    if (!skip_rewind) {
      while (head < cur) {
        prev = cur;
        --cur;
        c = char_at(string, cur);
        if (!char_composable_p(c)) { cur = prev; break; }
      }
    }
    // search_forward
    *gstring = Qnil;
    prev = cur;
    while (cur < fore_check_limit) {
      c = char_at(string, cur);
      Value val = char_table_p(table) ? xchartab(table)->get(c) : Qnil;
      bool found = false;
      for (; consp(val); val = XCDR(val)) {
        Value elt = XCAR(val);
        if (!(vectorp(elt) && xvector(elt)->size == 3 && fixnump(xvector(elt)->items()[1]) && xfixnum(xvector(elt)->items()[1]) >= 0))
          continue;
        int64_t check_pos = cur - xfixnum(xvector(elt)->items()[1]);
        if (check_pos < head || (limit <= pos ? pos < check_pos : limit <= check_pos)) continue;
        *gstring = autocmp_chars(elt, check_pos, tail, string);
        if (!nilp(*gstring) && vectorp(*gstring)) {
          *start = check_pos;
          *end = check_pos + lgstring_char_len(*gstring);
          if (pos < limit ? pos < *end : *start <= pos && pos < *end) return true;
          cur = *end;
          found = true;
          break;
        }
        *gstring = Qnil;
      }
      if (!found) ++cur;
    }
    if (pos < limit) return false;
    if (!nilp(*gstring)) return true;
    if (prev == head) return false;
    cur = prev - 1;
  }
}

EL_INIT(init_composite) {
  register_dump_module({"compositions",
    [](DumpOut& o) {
      o.i64(n_compositions);
      o.u64(comps.size());
      for (auto& c : comps) { o.val(c.key); o.i64(c.method); o.i64(c.width); }
    },
    [](DumpIn& in) {
      n_compositions = in.i64();
      comps.clear();
      uint64_t n = in.u64();
      for (uint64_t i = 0; i < n && !in.bad; ++i) {
        Comp c;
        c.key = in.val(); c.method = int(in.i64()); c.width = in.i64();
        comps.push_back(c);
      }
    }});
  staticpro(&composition_table);
  staticpro(&gstring_hash_table);
  staticpro(&gstring_work);
  defvar_lisp("composition-function-table", make_char_table(Qnil, Qnil));
  defvar_lisp("auto-composition-function", Qnil);
  defvar_lisp("compose-chars-after-function", Q<"compose-chars-after">);
  defvar_lisp("composition-break-at-point", Qnil);
  defvar_lisp("auto-composition-emoji-eligible-codepoints", Qnil);

  DEFUN("clear-composition-cache", () -> Value {
    gstring_hash_table = Qnil;
    return funcall_lisp(Q<"clear-face-cache">, {Qt});
  });
  DEFUN("compose-region-internal", (Value start, Value end, Opt<Value> components, Opt<Value> modfunc) -> Value {
    Value c = components.value_or(Qnil);
    if (!nilp(c) && !fixnump(c) && !consp(c) && !stringp(c) && !vectorp(c)) wrong_type(Qvectorp, c);
    int64_t s = xfixnum(funcall_lisp(Q<"min">, {start, end})), e = xfixnum(funcall_lisp(Q<"max">, {start, end}));
    BufferObj* b = current_buffer();
    if (s < b->begv || e > b->zv) args_out_of_range(start, end);
    compose_text(s, e, c, modfunc.value_or(Qnil), Qnil);
    return Qnil;
  });
  DEFUN("compose-string-internal", (Ref<String> string, Value start, Value end, Opt<Value> components,
                                    Opt<Value> modfunc) -> Value {
    int64_t n = string->size;
    int64_t s = nilp(start) ? 0 : xfixnum(start), e = nilp(end) ? n : xfixnum(end);
    if (s < 0) s += n;
    if (e < 0) e += n;
    if (s < 0 || e > n || s > e) args_out_of_range(string.value(), cons(start, end));
    compose_text(s, e, components.value_or(Qnil), modfunc.value_or(Qnil), string.value());
    return string.value();
  });
  DEFUN("find-composition-internal", (Value pos, Value limit, Value string, Value detail_p) -> Value {
    if (!fixnump(pos)) pos = funcall_lisp(Q<"marker-position">, {pos});
    int64_t fixed = xfixnum(pos);
    int64_t to = -1;
    if (!nilp(limit)) to = std::min<int64_t>(xfixnum(limit), nilp(string) ? current_buffer()->zv : INT64_MAX);
    if (!nilp(string)) {
      as<String>(string);
      if (fixed < 0 || fixed > xstring(string)->size) args_out_of_range(string, pos);
    } else if (fixed < current_buffer()->begv || fixed > current_buffer()->zv) {
      args_out_of_range(current_buffer_value(), pos);
    }
    int64_t start, end;
    Value prop;
    Value gstring = Qnil;
    GcRoot kg(gstring);
    bool multibyte = nilp(string) ? current_buffer()->multibyte : xstring(string)->multibyte();
    if (!find_composition(fixed, to, &start, &end, &prop, string)) {
      if (multibyte && !inhibit_auto_composition() &&
          find_automatic_composition(fixed, to, -1, &start, &end, &gstring, string))
        return list3(make_fixnum(start), make_fixnum(end), gstring);
      return Qnil;
    }
    GcRoot kp(prop);
    if (!(start <= fixed && fixed < end)) {
      int64_t s2, e2;
      if (find_automatic_composition(fixed, to, -1, &s2, &e2, &gstring, string) && (e2 <= fixed ? e2 > end : s2 < start))
        return list3(make_fixnum(s2), make_fixnum(e2), gstring);
    }
    if (!composition_valid_p(start, end, prop)) return list3(make_fixnum(start), make_fixnum(end), Qnil);
    if (nilp(detail_p)) return list3(make_fixnum(start), make_fixnum(end), Qt);
    int64_t id = get_composition_id(start, end - start, prop, string);
    Value tail = Qnil;
    if (id >= 0) {
      const Comp& c = comps[size_t(id)];
      Value components = funcall_lisp(Q<"copy-sequence">, {c.key});
      Value relative_p = c.method == WITH_RULE_ALTCHARS ? Qnil : Qt;
      Value modfunc = cdr(cdr(cdr(prop)));
      tail = cons(components, list3(relative_p, modfunc, make_fixnum(c.width)));
    }
    return cons(make_fixnum(start), cons(make_fixnum(end), tail));
  });
  DEFUN("composition-get-gstring", (Value from, Value to, Value font_object, Value string) -> Value {
    return composition_get_gstring(from, to, font_object, string);
  });
  DEFUN("composition-sort-rules", (Value rules) -> Value {
    std::vector<Value> v;
    for (Value l = rules; !nilp(l); l = cdr(l)) {
      Value e = car(l);
      if (!vectorp(e) || xvector(e)->size != 3 || !fixnump(xvector(e)->items()[1]) || xfixnum(xvector(e)->items()[1]) < 0)
        error("Invalid composition rule in RULES argument");
      v.push_back(e);
    }
    if (v.size() <= 1) return rules;
    std::stable_sort(v.begin(), v.end(), [](Value a, Value b) {
      return xfixnum(xvector(a)->items()[1]) > xfixnum(xvector(b)->items()[1]);
    });
    Value out = Qnil;
    for (size_t i = v.size(); i-- > 0;) out = cons(v[i], out);
    return out;
  });
}

}  // namespace el
