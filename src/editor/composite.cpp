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

EL_INIT(init_composite) {
  staticpro(&composition_table);
  defvar_lisp("composition-function-table", make_char_table(Qnil, Qnil));
  defvar_lisp("auto-composition-function", Qnil);
  defvar_lisp("compose-chars-after-function", Q<"compose-chars-after">);
  defvar_lisp("composition-break-at-point", Qnil);
  defvar_lisp("auto-composition-emoji-eligible-codepoints", Qnil);

  DEFUN("clear-composition-cache", () -> Value { return funcall_lisp(Q<"clear-face-cache">, {Qt}); });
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
    if (!find_composition(fixed, to, &start, &end, &prop, string)) return Qnil;
    GcRoot kp(prop);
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
    // Batch frames have no fonts: Emacs signals for a non-font object
    // unless it is a terminal frame (nil), where each char is one glyph.
    int64_t f = xfixnum(from), t = xfixnum(to);
    if (t <= f) error("Attempt to shape zero-length text");
    Value chars = make_vector(t - f, Qnil);
    for (int64_t i = f; i < t; ++i)
      xvector(chars)->items()[i - f] = nilp(string) ? funcall_lisp(Q<"char-after">, {make_fixnum(i)})
                                                    : funcall_lisp(Q<"aref">, {string, make_fixnum(i)});
    Value header = cons(font_object, chars);
    Value glyphs = make_vector(t - f, Qnil);
    for (int64_t i = 0; i < t - f; ++i) {
      Value g = make_vector(10, Qnil);
      Value* it = xvector(g)->items();
      it[0] = make_fixnum(i);
      it[1] = make_fixnum(i);
      it[2] = xvector(chars)->items()[i];
      it[3] = xvector(chars)->items()[i];
      it[4] = funcall_lisp(Q<"char-width">, {xvector(chars)->items()[i]});
      xvector(glyphs)->items()[i] = g;
    }
    Value gs = make_vector(t - f + 2, Qnil);
    xvector(gs)->items()[0] = header;
    xvector(gs)->items()[1] = Qnil;
    for (int64_t i = 0; i < t - f; ++i) xvector(gs)->items()[i + 2] = xvector(glyphs)->items()[i];
    return gs;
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
