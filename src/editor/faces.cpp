// editor/faces.cpp — the Lisp face store (xfaces.c's Lisp-visible half).
//
// A Lisp face is a vector [face FAMILY FOUNDRY WIDTH HEIGHT WEIGHT SLANT
// UNDERLINE INVERSE FG BG STIPPLE OVERLINE STRIKE BOX FONT INHERIT FONTSET
// DISTANT-FG EXTEND], kept globally in `face--new-frame-defaults' (face ->
// (ID . VECTOR)) and per frame in the frame's face hash table. Realizing
// faces into fonts/colors is the display's job: every change is reported
// through Host::face_changed.
#include <cmath>
#include <cstring>
#include "elispp/elispp.hpp"
#include "host/frame.hpp"
#include "prims/defun.hpp"
#include "dump/dump.hpp"

namespace el {

static constexpr int LFACE_SIZE = 20;
static const char* const kAttrs[LFACE_SIZE] = {
    nullptr,         ":family",   ":foundry", ":width",       ":height", ":weight",  ":slant",
    ":underline",    ":inverse-video", ":foreground", ":background", ":stipple", ":overline",
    ":strike-through", ":box",    ":font",    ":inherit",     ":fontset", ":distant-foreground", ":extend"};

static Value global_faces() { return find_symbol_value(Q<"face--new-frame-defaults">); }
static int64_t next_face_id = 0;

static int attr_index(Value kw) {
  if (symbolp(kw))
    for (int i = 1; i < LFACE_SIZE; ++i)
      if (symbol_name(kw) == kAttrs[i]) return i;
  if (kw == Q<":bold">) return -2;
  if (kw == Q<":italic">) return -3;
  return -1;
}

static Value new_lface() {
  Value v = make_vector(LFACE_SIZE, Q<"unspecified">);
  xvector(v)->items()[0] = Q<"face">;
  return v;
}

static Value frame_table(Value frame) { return live_frame(frame)->faces; }

static Value lface_in(Value table, Value face, bool global) {
  Value e = funcall_lisp(Q<"gethash">, {face, table});
  if (global) return consp(e) ? XCDR(e) : Qnil;
  return e;
}

// Resolve face aliases (`face-alias' property chains), like resolve_face_name.
static Value resolve_face(Value face) {
  if (stringp(face)) face = intern(xstring(face)->sv());
  for (int guard = 0; guard < 10 && symbolp(face); ++guard) {
    Value alias = get(face, Q<"face-alias">);
    if (nilp(alias)) break;
    face = alias;
  }
  return face;
}

static Value lface(Value face, Value frame, bool signal) {
  face = resolve_face(face);
  Value v = frame == Qt ? lface_in(global_faces(), face, true) : lface_in(frame_table(frame), face, false);
  if (nilp(v) && signal) xsignal2(Qerror, make_string_auto("Invalid face"), face);
  return v;
}

static void changed(Value face, Value frame) {
  set_internal(Q<"face-change-count-placeholder">, Qt);
  elispp::host().face_changed(face, frame);
}

static Value make_lisp_face(Value face, Value frame) {
  check_symbol(face);
  face = resolve_face(face);
  Value g = global_faces();
  Value ge = funcall_lisp(Q<"gethash">, {face, g});
  if (!consp(ge)) {
    put(face, Q<"face">, make_fixnum(next_face_id));
    ge = cons(make_fixnum(next_face_id++), new_lface());
    funcall_lisp(Q<"puthash">, {face, ge, g});
  } else if (nilp(frame)) {
    Value v = XCDR(ge);
    for (int i = 1; i < LFACE_SIZE; ++i) xvector(v)->items()[i] = Q<"unspecified">;
  }
  if (frame == Qt) return XCDR(ge);
  // nil: every frame; otherwise just FRAME.
  Value frames = nilp(frame) ? funcall_lisp(Q<"frame-list">, {}) : list1(frame);
  Value result = Qnil;
  for (Value l = frames; consp(l); l = XCDR(l)) {
    Value tab = frame_table(XCAR(l));
    Value v = funcall_lisp(Q<"gethash">, {face, tab});
    if (!vectorp(v)) {
      v = new_lface();
      funcall_lisp(Q<"puthash">, {face, v, tab});
    } else {
      for (int i = 1; i < LFACE_SIZE; ++i) xvector(v)->items()[i] = Q<"unspecified">;
    }
    result = v;
  }
  changed(face, nilp(frame) ? Qt : frame);
  return nilp(result) ? XCDR(ge) : result;
}

static bool unspecifiedp(Value v) { return v == Q<"unspecified"> || v == Q<":ignore-defface">; }

static void check_attr_value(int idx, Value attr, Value v) {
  if (unspecifiedp(v) || v == Q<"reset"> || v == Q<"relative">) return;
  switch (idx) {
    case 1: case 2: case 9: case 10: case 18:      // family foundry fg bg distant-fg
      if (!stringp(v) && !nilp(v)) wrong_type(Qstringp, v);
      break;
    case 3: case 5: case 6:                        // width weight slant
      if (!symbolp(v)) wrong_type(Qsymbolp, v);
      break;
    case 4:                                         // height
      if (!(fixnump(v) && xfixnum(v) > 0) && !floatp(v) && !(symbolp(v) && !nilp(v)) && !consp(v) &&
          !closurep(v))
        error("Invalid face height");
      break;
    case 8: case 19:                               // inverse-video extend
      if (!(v == Qt || nilp(v))) wrong_type(Q<"booleanp">, v);
      break;
    default: break;
  }
  (void)attr;
}

// face_inheritance_cycle: would FACE (an :inherit value) reach CHILD?
static bool inheritance_cycle(Value frame, Value face, Value child, int depth = 0) {
  if (depth > 100) return true;
  if (consp(face)) {
    for (Value t = face; consp(t); t = XCDR(t)) {
      Value p = XCAR(t);
      if (p == child) return true;
      if (!nilp(p) && !unspecifiedp(p) && p != Q<"reset"> && inheritance_cycle(frame, p, child, depth + 1))
        return true;
    }
    return false;
  }
  if (!symbolp(face) || nilp(face)) return false;
  Value v = lface(face, frame, false);
  if (!vectorp(v)) return false;
  Value parent = xvector(v)->items()[16];
  if (parent == face || parent == child) return true;
  if (!nilp(parent) && !unspecifiedp(parent) && parent != Q<"reset">)
    return inheritance_cycle(frame, parent, child, depth + 1);
  return false;
}

// ---- colors (xfaces.c parse_color_spec / tty_defined_color)
struct Rgb { long r = 0, g = 0, b = 0; };
static bool parse_hex_comp(const char* s, const char* e, long& dst) {
  int n = int(e - s);
  if (n <= 0 || n > 4) return false;
  long val = 0;
  for (; s < e; ++s) {
    int d;
    if (*s >= '0' && *s <= '9') d = *s - '0';
    else if (*s >= 'A' && *s <= 'F') d = *s - 'A' + 10;
    else if (*s >= 'a' && *s <= 'f') d = *s - 'a' + 10;
    else return false;
    val = (val << 4) | d;
  }
  long maxval = (1L << (n * 4)) - 1;
  dst = (unsigned long)val * 65535 / maxval;
  return true;
}
static bool parse_float_comp(const char* s, const char* e, long& dst) {
  for (const char* p = s; p < e; ++p)
    if (!((*p >= '0' && *p <= '9') || *p == '.' || *p == '+' || *p == '-' || *p == 'e' || *p == 'E')) return false;
  char* end;
  double x = strtod(s, &end);
  if (end == e && 0 <= x && x <= 1) { dst = lrint(x * 65535); return true; }
  return false;
}
static bool parse_color_spec(const char* spec, Rgb& c) {
  int len = int(strlen(spec));
  if (spec[0] == '#') {
    if ((len - 1) % 3 == 0) {
      int n = (len - 1) / 3;
      return parse_hex_comp(spec + 1, spec + 1 + n, c.r) && parse_hex_comp(spec + 1 + n, spec + 1 + 2 * n, c.g) &&
             parse_hex_comp(spec + 1 + 2 * n, spec + 1 + 3 * n, c.b);
    }
    return false;
  }
  bool rgbi = strncmp(spec, "rgbi:", 5) == 0;
  if (!rgbi && strncmp(spec, "rgb:", 4) != 0) return false;
  const char* s1 = spec + (rgbi ? 5 : 4);
  const char* e1 = strchr(s1, '/');
  if (!e1) return false;
  const char* s2 = e1 + 1;
  const char* e2 = strchr(s2, '/');
  if (!e2) return false;
  const char* s3 = e2 + 1;
  const char* e3 = spec + len;
  auto f = rgbi ? parse_float_comp : parse_hex_comp;
  return f(s1, e1, c.r) && f(s2, e2, c.g) && f(s3, e3, c.b);
}
static bool parse_rgb_list(Value l, Rgb& c) {
  long* f[3] = {&c.r, &c.g, &c.b};
  for (int i = 0; i < 3; ++i) {
    if (!consp(l) || !fixnump(XCAR(l))) return false;
    *f[i] = long(xfixnum(XCAR(l)));
    l = XCDR(l);
  }
  return true;
}
// tty_lookup_color + tty_defined_color in batch (the initial terminal).
static bool tty_defined_color(Value color, Rgb& c) {
  if (!stringp(color)) return false;
  std::string s(xstring(color)->sv());
  if (s == "unspecified-fg" || s == "unspecified-bg") return true;
  if (nilp(funcall_lisp(Q<"fboundp">, {Q<"tty-color-desc">}))) return false;
  Value d = funcall_lisp(Q<"tty-color-desc">, {color, Qnil});
  if (consp(d) && consp(XCDR(d))) {
    if (!fixnump(XCAR(XCDR(d)))) return false;
    return parse_rgb_list(XCDR(XCDR(d)), c);
  }
  if (nilp(find_symbol_value(Q<"tty-defined-color-alist">))) return parse_color_spec(s.c_str(), c);
  return false;
}

static Value set_lface_attr(Value face, Value attr, Value value, Value frame) {
  face = resolve_face(face);
  int idx = attr_index(attr);
  if (idx == -2) { attr = Q<":weight">; idx = 5; value = nilp(value) ? Q<"normal"> : Q<"bold">; }
  else if (idx == -3) { attr = Q<":slant">; idx = 6; value = nilp(value) ? Q<"normal"> : Q<"italic">; }
  if (idx < 0) xsignal2(Qerror, make_string_auto("Invalid face attribute name"), attr);
  check_attr_value(idx, attr, value);
  if (idx == 16 && !unspecifiedp(value) && value != Q<"reset">) {
    Value cf = (frame == Qt || fixnump(frame)) ? Qt : frame;
    if (value == face || inheritance_cycle(cf, value, face))
      xsignal2(Qerror, make_string_auto("Face inheritance results in inheritance cycle"), value);
  }
  auto set_in = [&](Value v) { if (vectorp(v)) xvector(v)->items()[idx] = value; };
  if (frame == Qt) {
    Value v = lface(face, Qt, false);
    if (nilp(v)) v = make_lisp_face(face, Qt);
    set_in(v);
  } else if (fixnump(frame) && xfixnum(frame) == 0) {
    if (nilp(lface(face, Qt, false))) make_lisp_face(face, Qnil);
    set_in(lface(face, Qt, false));
    for (Value l = funcall_lisp(Q<"frame-list">, {}); consp(l); l = XCDR(l)) {
      Value v = lface(face, XCAR(l), false);
      if (nilp(v)) v = make_lisp_face(face, XCAR(l));
      set_in(v);
    }
  } else {
    Value v = lface(face, frame, false);
    if (nilp(v)) v = make_lisp_face(face, frame);
    set_in(v);
  }
  changed(face, frame);
  return face;
}

static Value merge_attr(Value attr, Value v1, Value v2) {
  if (unspecifiedp(v1)) return v2;
  if (attr == Q<":height">) {
    if (fixnump(v1) && !consp(v2)) return v1;
    if (floatp(v1)) {
      if (fixnump(v2)) return make_fixnum(int64_t(xfloat(v1) * double(xfixnum(v2))));
      if (floatp(v2)) return make_float(xfloat(v1) * xfloat(v2));
      return v1;
    }
    if (closurep(v1) || (symbolp(v1) && !nilp(v1))) return funcall_lisp(v1, {v2});
  }
  return v1;
}

EL_INIT_PRIO(init_faces, 130) {
  register_dump_module({"faces",
    [](DumpOut& o) { o.i64(next_face_id); },
    [](DumpIn& in) { next_face_id = in.i64(); }});
  defvar_lisp("face--new-frame-defaults", funcall_lisp(Q<"make-hash-table">, {Qktest, Qeq}));
  defvar_lisp("face-remapping-alist", Qnil);
  defvar_lisp("face-font-rescale-alist", Qnil);
  defvar_lisp("face-ignored-fonts", Qnil);
  defvar_lisp("face-default-stipple", make_string_auto("gray3"));
  defvar_lisp("face-near-same-color-threshold", make_fixnum(30000));
  defvar_lisp("face-font-lax-matched-attributes", Qt);
  defvar_lisp("scalable-fonts-allowed", Qt);
  defvar_lisp("tty-defined-color-alist", Qnil);
  defvar_lisp("face-change-count-placeholder", Qnil);
  defvar_lisp("face-filters-always-match", Qnil);

  DEFUN("internal-lisp-face-p", (Value face, Opt<Value> frame) -> Value {
    Value f = frame.value_or(Qnil);
    if (f == Qt) wrong_type(Q<"frame-live-p">, f);
    return symbolp(face) || stringp(face) ? lface(face, f, false) : Qnil;
  });
  DEFUN("internal-make-lisp-face", (Value face, Opt<Value> frame) -> Value {
    return make_lisp_face(face, frame.value_or(Qnil));
  });
  DEFUN("internal-copy-lisp-face", (Value from, Value to, Value frame, Value new_frame) -> Value {
    Value src = lface(from, frame, true);
    Value dst = lface(to, nilp(new_frame) ? frame : new_frame, false);
    if (nilp(dst)) dst = make_lisp_face(to, frame == Qt ? Qt : (nilp(new_frame) ? frame : new_frame));
    for (int i = 1; i < LFACE_SIZE; ++i) xvector(dst)->items()[i] = xvector(src)->items()[i];
    changed(to, frame);
    return to;
  });
  DEFUN("internal-set-lisp-face-attribute", (Value face, Value attr, Value value, Opt<Value> frame) -> Value {
    return set_lface_attr(face, attr, value, frame.value_or(Qnil));
  });
  DEFUN("internal-get-lisp-face-attribute", (Value face, Value attr, Opt<Value> frame) -> Value {
    Value v = lface(face, frame.value_or(Qnil), true);
    int idx = attr_index(attr);
    if (idx < 0) xsignal2(Qerror, make_string_auto("Invalid face attribute name"), attr);
    return xvector(v)->items()[idx];
  });
  DEFUN("internal-lisp-face-attribute-values", (Value attr) -> Value {
    int idx = attr_index(attr);
    if (idx == 7 || idx == 8 || idx == 12 || idx == 13 || idx == 19) return list2(Qt, Qnil);
    return Qnil;
  });
  DEFUN("internal-lisp-face-equal-p", (Value a, Value b, Opt<Value> frame) -> bool {
    Value fa = lface(a, frame.value_or(Qnil), true), fb = lface(b, frame.value_or(Qnil), true);
    for (int i = 1; i < LFACE_SIZE; ++i)
      if (!equal(xvector(fa)->items()[i], xvector(fb)->items()[i])) return false;
    return true;
  });
  DEFUN("internal-lisp-face-empty-p", (Value face, Opt<Value> frame) -> bool {
    Value v = lface(face, frame.value_or(Qnil), true);
    for (int i = 1; i < LFACE_SIZE; ++i)
      if (!unspecifiedp(xvector(v)->items()[i])) return false;
    return true;
  });
  DEFUN("internal-merge-in-global-face", (Value face, Value frame) -> Value {
    Value g = lface(face, Qt, true);
    Value v = lface(face, frame, false);
    if (nilp(v)) v = make_lisp_face(face, frame);
    for (int i = 1; i < LFACE_SIZE; ++i) {
      Value gv = xvector(g)->items()[i];
      if (!unspecifiedp(gv)) xvector(v)->items()[i] = gv;
    }
    changed(face, frame);
    return Qnil;
  });
  DEFUN("face-attribute-relative-p", (Value attr, Value v) -> bool {
    if (unspecifiedp(v)) return true;
    if (attr == Q<":height">) return !fixnump(v);
    return false;
  });
  DEFUN("merge-face-attribute", (Value attr, Value v1, Value v2) -> Value { return merge_attr(attr, v1, v2); });
  DEFUN("face-attributes-as-vector", (Value plist) -> Value {
    Value v = new_lface();
    for (Value l = plist; consp(l) && consp(XCDR(l)); l = XCDR(XCDR(l))) {
      int idx = attr_index(XCAR(l));
      if (idx > 0) xvector(v)->items()[idx] = XCAR(XCDR(l));
    }
    return v;
  });
  DEFUN("face-font", (Value face, Opt<Value> frame, Opt<Value> c) -> Value { return Qnil; });
  DEFUN("internal-face-x-get-resource", (Value r, Value c, Opt<Value> f) -> Value { return Qnil; });
  DEFUN("internal-set-lisp-face-attribute-from-resource", (Value face, Value attr, Value v, Opt<Value> f) -> Value { return face; });
  DEFUN("display-supports-face-attributes-p", (Value attrs, Opt<Value> display) -> bool { return false; });
  DEFUN("clear-face-cache", (Opt<Value> all) -> Value { elispp::host().face_changed(Qnil, Qt); return Qnil; });
  DEFUN("x-list-fonts", (Value pattern, Rest r) -> Value { error("Window system is not in use or not initialized"); });
  DEFUN("x-family-fonts", (Opt<Value> family, Opt<Value> frame) -> Value { return Qnil; });
  DEFUN("color-gray-p", (Str color, Opt<Value> frame) -> bool {
    Rgb c;
    if (!tty_defined_color(color, c)) return false;
    auto ab = [](long x) { return x < 0 ? -x : x; };
    return (c.r < 5000 && c.g < 5000 && c.b < 5000) ||
           (ab(c.r - c.g) < std::max(c.r, c.g) / 20 && ab(c.g - c.b) < std::max(c.g, c.b) / 20 &&
            ab(c.b - c.r) < std::max(c.b, c.r) / 20);
  });
  DEFUN("color-supported-p", (Str color, Opt<Value> frame, Opt<Value> bg) -> bool {
    Rgb c;
    return tty_defined_color(color, c);
  });
  DEFUN("color-distance", (Value a, Value b, Opt<Value> frame, Opt<Value> metric) -> Value {
    Rgb x, y;
    auto get = [](Value v, Rgb& c) {
      if (consp(v)) return parse_rgb_list(v, c);
      if (stringp(v)) return tty_defined_color(v, c);
      wrong_type(Qstringp, v);
    };
    if (!get(a, x)) xsignal2(Qerror, make_string_auto("Invalid color"), a);
    if (!get(b, y)) xsignal2(Qerror, make_string_auto("Invalid color"), b);
    if (metric && !nilp(*metric))
      return funcall_lisp(*metric, {list3(make_fixnum(x.r), make_fixnum(x.g), make_fixnum(x.b)),
                                    list3(make_fixnum(y.r), make_fixnum(y.g), make_fixnum(y.b))});
    long long r = x.r - y.r, g = x.g - y.g, bb = x.b - y.b, rm = (x.r + y.r) >> 1;
    return make_fixnum(((((2 * 65536 + rm) * r * r) >> 16) + 4 * g * g +
                        (((2 * 65536 + 65535 - rm) * bb * bb) >> 16)) >> 16);
  });
  DEFUN("color-values-from-color-spec", (Str spec) -> Value {
    Rgb c;
    std::string s(spec->sv());
    if (!parse_color_spec(s.c_str(), c)) return Qnil;
    return list3(make_fixnum(c.r), make_fixnum(c.g), make_fixnum(c.b));
  });
  DEFUN("tty-color-alist-internal-placeholder", () -> Value { return Qnil; });
}

}  // namespace el
