// editor/font.cpp — the Lisp-data subset of GNU Emacs font.c: font-spec /
// font-entity / font-object objects, style tables, property validation,
// XLFD and fontconfig name parsing/unparsing, and the batch-mode (no font
// driver) behaviour of the font listing primitives.
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include <strings.h>
#include "gc/heap.hpp"
#include "io/print.hpp"
#include "libs/libobj.hpp"
#include "prims/defun.hpp"

namespace el {

namespace {

// font.h enum font_property_index
enum FontProp {
  FONT_TYPE_INDEX, FONT_FOUNDRY_INDEX, FONT_FAMILY_INDEX, FONT_ADSTYLE_INDEX,
  FONT_REGISTRY_INDEX, FONT_WEIGHT_INDEX, FONT_SLANT_INDEX, FONT_WIDTH_INDEX,
  FONT_SIZE_INDEX, FONT_DPI_INDEX, FONT_SPACING_INDEX, FONT_AVGWIDTH_INDEX,
  FONT_EXTRA_INDEX, FONT_SPEC_MAX,
  FONT_OBJLIST_INDEX = FONT_SPEC_MAX, FONT_ENTITY_MAX,
  FONT_NAME_INDEX = FONT_ENTITY_MAX, FONT_FULLNAME_INDEX, FONT_FILE_INDEX,
  FONT_OBJECT_MAX
};
enum { FONT_SPACING_PROPORTIONAL = 0, FONT_SPACING_DUAL = 90, FONT_SPACING_MONO = 100,
       FONT_SPACING_CHARCELL = 110 };
enum FontKind { KSpec, KEntity, KObject };

Value font_style_symbolic(Value font, int prop, bool for_face);

struct FontObj : LibObj {
  FontKind kind;
  Value props[FONT_OBJECT_MAX];
  explicit FontObj(FontKind k) : kind(k) { for (auto& v : props) v = Qnil; }
  int size() const { return kind == KSpec ? FONT_SPEC_MAX : kind == KEntity ? FONT_ENTITY_MAX : FONT_OBJECT_MAX; }
  void trace(Tracer& t) override { for (int i = 0; i < size(); ++i) t.mark(props[i]); }
  Value type_symbol() const override {
    return kind == KSpec ? Q<"font-spec"> : kind == KEntity ? Q<"font-entity"> : Q<"font-object">;
  }
  // print.c PVEC_FONT
  std::string print_desc() const override;
};

FontObj* xfont(Value v) { return lib_cast<FontObj>(v); }
bool fontp(Value v) { return xfont(v) != nullptr; }
bool font_spec_p(Value v) { auto* f = xfont(v); return f && f->kind == KSpec; }
bool font_entity_p(Value v) { auto* f = xfont(v); return f && f->kind == KEntity; }
bool font_object_p(Value v) { auto* f = xfont(v); return f && f->kind == KObject; }
Value& AREF(Value f, int i) { return xfont(f)->props[i]; }
void check_font(Value v) { if (!fontp(v)) wrong_type(Q<"font">, v); }
void check_font_spec(Value v) { if (!font_spec_p(v)) wrong_type(Q<"font-spec">, v); }

std::string str_of(Value v) { return std::string(xstring(prin1_to_string(v, false))->sv()); }

std::string FontObj::print_desc() const {
  Value me = make_lib(const_cast<FontObj*>(this));
  std::string s;
  if (kind != KObject) {
    s = kind == KSpec ? "#<font-spec" : "#<font-entity";
    for (int i = 0; i < FONT_SPEC_MAX; i++)
      if (i != FONT_EXTRA_INDEX || kind != KEntity) {
        s += ' ';
        if (i < FONT_WEIGHT_INDEX || i > FONT_WIDTH_INDEX) s += str_of(props[i]);
        else s += str_of(font_style_symbolic(me, i, false));
      }
  } else {
    s = "#<font-object ";
    s += str_of(props[FONT_NAME_INDEX]);
  }
  s += '>';
  return s;
}

Value make_font(FontKind k) { return make_lib(new FontObj(k)); }

// font.c signal_error
[[noreturn]] void signal_error(const char* s, Value arg) {
  Value tail = arg;
  while (consp(tail)) tail = XCDR(tail);
  if (!nilp(tail)) arg = list1(arg);
  xsignal(Qerror, cons(make_string_auto(s), arg));
}

// ---------------------------------------------------------------------------
// Style tables (font.c weight_table / slant_table / width_table)
struct table_entry { int numeric; const char* names[6]; };
const table_entry weight_table[] = {
  {0, {"thin"}},
  {40, {"ultra-light", "ultralight", "extra-light", "extralight"}},
  {50, {"light"}},
  {55, {"semi-light", "semilight", "demilight"}},
  {80, {"regular", "normal", "unspecified", "book"}},
  {100, {"medium"}},
  {180, {"semi-bold", "semibold", "demibold", "demi-bold", "demi"}},
  {200, {"bold"}},
  {205, {"extra-bold", "extrabold", "ultra-bold", "ultrabold"}},
  {210, {"black", "heavy"}},
  {250, {"ultra-heavy", "ultraheavy"}}};
const table_entry slant_table[] = {
  {0, {"reverse-oblique", "ro"}},
  {10, {"reverse-italic", "ri"}},
  {100, {"normal", "r", "unspecified"}},
  {200, {"italic", "i", "ot"}},
  {210, {"oblique", "o"}}};
const table_entry width_table[] = {
  {50, {"ultra-condensed", "ultracondensed"}},
  {63, {"extra-condensed", "extracondensed"}},
  {75, {"condensed", "compressed", "narrow"}},
  {87, {"semi-condensed", "semicondensed", "demicondensed"}},
  {100, {"normal", "medium", "regular", "unspecified"}},
  {113, {"semi-expanded", "semiexpanded", "demiexpanded"}},
  {125, {"expanded"}},
  {150, {"extra-expanded", "extraexpanded"}},
  {200, {"ultra-expanded", "ultraexpanded", "wide"}}};

Value font_style_table = Qnil;
const char* const style_var_names[3] = {"font-weight-table", "font-slant-table", "font-width-table"};

// font.c build_style_table
Value build_style_table(const table_entry* entry, int nelement) {
  Value table = make_vector(nelement, Qnil);
  for (int i = 0; i < nelement; i++) {
    int j;
    for (j = 0; entry[i].names[j]; j++) continue;
    Value elt = make_vector(j + 1, Qnil);
    xvector(elt)->items()[0] = make_fixnum(entry[i].numeric);
    for (j = 0; entry[i].names[j]; j++) xvector(elt)->items()[j + 1] = intern(entry[i].names[j]);
    xvector(table)->items()[i] = elt;
  }
  return table;
}

Value VREF(Value v, int64_t i) { return xvector(v)->items()[i]; }
int64_t ASIZE(Value v) { return xvector(v)->size; }
void check_vector(Value v) { if (!vectorp(v)) wrong_type(Q<"vectorp">, v); }

// font.c font_style_to_value
int font_style_to_value(int prop, Value val, bool noerror) {
  Value table = VREF(font_style_table, prop - FONT_WEIGHT_INDEX);
  check_vector(table);
  int len = ASIZE(table);
  if (symbolp(val)) {
    int i, j;
    for (i = 0; i < len; i++) {
      check_vector(VREF(table, i));
      for (j = 1; j < ASIZE(VREF(table, i)); j++)
        if (val == VREF(VREF(table, i), j)) {
          check_fixnum(VREF(VREF(table, i), 0));
          return (xfixnum(VREF(VREF(table, i), 0)) << 8) | (i << 4) | (j - 1);
        }
    }
    std::string s(symbol_name(val));
    for (i = 0; i < len; i++)
      for (j = 1; j < ASIZE(VREF(table, i)); j++) {
        Value elt = VREF(VREF(table, i), j);
        if (strcasecmp(s.c_str(), std::string(symbol_name(elt)).c_str()) == 0) {
          check_fixnum(VREF(VREF(table, i), 0));
          return (xfixnum(VREF(VREF(table, i), 0)) << 8) | (i << 4) | (j - 1);
        }
      }
    if (!noerror) return -1;
    Value elt = make_vector(2, make_fixnum(100));
    xvector(elt)->items()[1] = val;
    Value new_table = make_vector(len + 1, Qnil);
    for (int k = 0; k < len; k++) xvector(new_table)->items()[k] = VREF(table, k);
    xvector(new_table)->items()[len] = elt;
    // Update the corresponding (constant) variable too.
    xsymbol(intern(style_var_names[prop - FONT_WEIGHT_INDEX]))->val = new_table;
    xvector(font_style_table)->items()[prop - FONT_WEIGHT_INDEX] = new_table;
    return (100 << 8) | (i << 4);
  } else {
    int i, last_n;
    int64_t numeric = xfixnum(val);
    for (i = 0, last_n = -1; i < len; i++) {
      check_vector(VREF(table, i));
      check_fixnum(VREF(VREF(table, i), 0));
      int n = xfixnum(VREF(VREF(table, i), 0));
      if (numeric == n) return (n << 8) | (i << 4);
      if (numeric < n) {
        if (!noerror) return -1;
        return ((i == 0 || n - numeric < numeric - last_n) ? (n << 8) | (i << 4)
                                                             : (last_n << 8 | ((i - 1) << 4)));
      }
      last_n = n;
    }
    if (!noerror) return -1;
    return (last_n << 8) | ((i - 1) << 4);
  }
}

// font.c font_style_symbolic
Value font_style_symbolic(Value font, int prop, bool for_face) {
  Value val = AREF(font, prop);
  if (nilp(val)) return Qnil;
  Value table = VREF(font_style_table, prop - FONT_WEIGHT_INDEX);
  check_vector(table);
  int i = xfixnum(val) & 0xFF;
  Value elt = VREF(table, (i >> 4) & 0xF);
  check_vector(elt);
  elt = for_face ? VREF(elt, 1) : VREF(elt, (i & 0xF) + 1);
  check_symbol(elt);
  return elt;
}

int style_name_numeric(int prop, Value name) { return font_style_to_value(prop, name, false) >> 8; }
void font_set_style(Value font, int prop, Value val) {
  AREF(font, prop) = make_fixnum(font_style_to_value(prop, val, true));
}

// font.c font_intern_prop
Value font_intern_prop(const char* str, ptrdiff_t len, bool force_symbol) {
  if (len == 1 && *str == '*') return Qnil;
  if (!force_symbol && 0 < len && '0' <= *str && *str <= '9') {
    ptrdiff_t i;
    for (i = 1; i < len; i++)
      if (!('0' <= str[i] && str[i] <= '9')) break;
    if (i == len) {
      i = 0;
      for (int64_t n = 0; (n += str[i++] - '0') <= MOST_POSITIVE_FIXNUM;) {
        if (i == len) return make_fixnum(n);
        if (__builtin_mul_overflow(n, 10, &n)) break;
      }
      xsignal1(Qoverflow_error, make_string(std::string_view(str, len), false));
    }
  }
  return intern(std::string_view(str, len));
}

Value Fintern_str(Value s) { return intern(xstring(s)->sv()); }
Value Fdowncase(Value s) { return funcall_lisp(Q<"downcase">, {s}); }

// ---------------------------------------------------------------------------
// Property validation (font.c font_prop_validate_*)
Value font_prop_validate_symbol(Value prop, Value val) {
  if (stringp(val)) val = Fintern_str(val);
  if (!symbolp(val)) val = Qerror;
  else if (prop == Q<":registry">) val = Fintern_str(Fdowncase(xsymbol(val)->name));
  return val;
}

Value font_prop_validate_style(Value style, Value val) {
  int prop = style == Q<":weight"> ? FONT_WEIGHT_INDEX : style == Q<":slant"> ? FONT_SLANT_INDEX
                                                                               : FONT_WIDTH_INDEX;
  if (fixnump(val)) {
    int64_t n = xfixnum(val);
    Value tbl = VREF(font_style_table, prop - FONT_WEIGHT_INDEX);
    check_vector(tbl);
    if (((n >> 4) & 0xF) >= ASIZE(tbl)) val = Qerror;
    else {
      Value elt = VREF(tbl, (n >> 4) & 0xF);
      check_vector(elt);
      if ((n & 0xF) + 1 >= ASIZE(elt)) val = Qerror;
      else {
        check_fixnum(VREF(elt, 0));
        if (xfixnum(VREF(elt, 0)) != (n >> 8)) val = Qerror;
      }
    }
  } else if (symbolp(val)) {
    int n = font_style_to_value(prop, val, false);
    val = n >= 0 ? make_fixnum(n) : Qerror;
  } else val = Qerror;
  return val;
}

Value font_prop_validate_non_neg(Value, Value val) {
  return ((fixnump(val) && xfixnum(val) >= 0) || (floatp(val) && xfloat(val) >= 0)) ? val : Qerror;
}

Value font_prop_validate_spacing(Value, Value val) {
  if (nilp(val) || (fixnump(val) && xfixnum(val) >= 0 && xfixnum(val) <= FONT_SPACING_CHARCELL)) return val;
  if (symbolp(val) && symbol_name(val).size() == 1) {
    char spacing = symbol_name(val)[0];
    if (spacing == 'c' || spacing == 'C') return make_fixnum(FONT_SPACING_CHARCELL);
    if (spacing == 'm' || spacing == 'M') return make_fixnum(FONT_SPACING_MONO);
    if (spacing == 'p' || spacing == 'P') return make_fixnum(FONT_SPACING_PROPORTIONAL);
    if (spacing == 'd' || spacing == 'D') return make_fixnum(FONT_SPACING_DUAL);
  }
  return Qerror;
}

Value font_prop_validate_otf(Value, Value val) {
  if (!consp(val)) return Qerror;
  if (!symbolp(XCAR(val))) return Qerror;
  Value tail = XCDR(val);
  if (nilp(tail)) return val;
  if (!consp(tail) || !symbolp(XCAR(val))) return Qerror;
  for (int i = 0; i < 2; i++) {
    tail = XCDR(tail);
    if (nilp(tail)) return val;
    if (!consp(tail)) return Qerror;
    Value tmp;
    for (tmp = XCAR(tail); consp(tmp); tmp = XCDR(tmp))
      if (!symbolp(XCAR(tmp))) return Qerror;
    if (!nilp(tmp)) return Qerror;
  }
  return val;
}

struct PropEntry { const char* key; Value (*validator)(Value, Value); };
// font.c font_property_table; order matches enum font_property_index.
const PropEntry font_property_table[] = {
  {":type", font_prop_validate_symbol},    {":foundry", font_prop_validate_symbol},
  {":family", font_prop_validate_symbol},  {":adstyle", font_prop_validate_symbol},
  {":registry", font_prop_validate_symbol}, {":weight", font_prop_validate_style},
  {":slant", font_prop_validate_style},    {":width", font_prop_validate_style},
  {":size", font_prop_validate_non_neg},   {":dpi", font_prop_validate_non_neg},
  {":spacing", font_prop_validate_spacing}, {":avgwidth", font_prop_validate_non_neg},
  {":lang", font_prop_validate_symbol},    {":script", font_prop_validate_symbol},
  {":otf", font_prop_validate_otf}};
constexpr int NPROPS = sizeof font_property_table / sizeof font_property_table[0];
Value prop_keys[NPROPS];

// font.c get_font_prop_index
int get_font_prop_index(Value key) {
  for (int i = 0; i < NPROPS; i++)
    if (key == prop_keys[i]) return i;
  return -1;
}

// font.c font_prop_validate
Value font_prop_validate(int idx, Value prop, Value val) {
  if (nilp(val)) return val;
  if (nilp(prop)) prop = prop_keys[idx];
  else {
    idx = get_font_prop_index(prop);
    if (idx < 0) return val;
  }
  Value validated = font_property_table[idx].validator(prop, val);
  if (validated == Qerror) signal_error("invalid font property", cons(prop, val));
  return validated;
}

Value assq_no_quit(Value key, Value list) {
  for (; consp(list); list = XCDR(list))
    if (consp(XCAR(list)) && XCAR(XCAR(list)) == key) return XCAR(list);
  return Qnil;
}

}  // namespace

// font.c font_put_extra
Value font_put_extra(Value font, Value prop, Value val) {
  Value extra = AREF(font, FONT_EXTRA_INDEX);
  Value slot = nilp(extra) ? Qnil : assq_no_quit(prop, extra);
  if (nilp(slot)) {
    Value prev = Qnil;
    if (val == Qunbound) return val;
    while (consp(extra) && nilp(funcall_lisp(Q<"string-lessp">, {prop, XCAR(XCAR(extra))})))
      prev = extra, extra = XCDR(extra);
    if (nilp(prev)) AREF(font, FONT_EXTRA_INDEX) = cons(cons(prop, val), extra);
    else xcons(prev)->cdr = cons(cons(prop, val), extra);
    return val;
  }
  xcons(slot)->cdr = val;
  if (val == Qunbound) AREF(font, FONT_EXTRA_INDEX) = funcall_lisp(Q<"delq">, {slot, extra});
  return val;
}

namespace {

// ---------------------------------------------------------------------------
// XLFD (font.c)
enum xlfd_field_index {
  XLFD_FOUNDRY_INDEX, XLFD_FAMILY_INDEX, XLFD_WEIGHT_INDEX, XLFD_SLANT_INDEX,
  XLFD_SWIDTH_INDEX, XLFD_ADSTYLE_INDEX, XLFD_PIXEL_INDEX, XLFD_POINT_INDEX,
  XLFD_RESX_INDEX, XLFD_RESY_INDEX, XLFD_SPACING_INDEX, XLFD_AVGWIDTH_INDEX,
  XLFD_REGISTRY_INDEX, XLFD_ENCODING_INDEX, XLFD_LAST_INDEX
};
enum xlfd_field_mask {
  XLFD_FOUNDRY_MASK = 0x0001, XLFD_FAMILY_MASK = 0x0002, XLFD_WEIGHT_MASK = 0x0004,
  XLFD_SLANT_MASK = 0x0008, XLFD_SWIDTH_MASK = 0x0010, XLFD_ADSTYLE_MASK = 0x0020,
  XLFD_PIXEL_MASK = 0x0040, XLFD_POINT_MASK = 0x0080, XLFD_RESX_MASK = 0x0100,
  XLFD_RESY_MASK = 0x0200, XLFD_SPACING_MASK = 0x0400, XLFD_AVGWIDTH_MASK = 0x0800,
  XLFD_REGISTRY_MASK = 0x1000, XLFD_ENCODING_MASK = 0x2000
};
#define XLFD_SYMBOL_MASK (XLFD_FOUNDRY_MASK | XLFD_FAMILY_MASK | XLFD_ADSTYLE_MASK | XLFD_REGISTRY_MASK)
#define XLFD_NULL_MASK (XLFD_FOUNDRY_MASK | XLFD_ADSTYLE_MASK)
#define XLFD_LARGENUM_MASK (XLFD_POINT_MASK | XLFD_RESX_MASK | XLFD_RESY_MASK | XLFD_AVGWIDTH_MASK)
#define XLFD_REGENC_MASK (XLFD_REGISTRY_MASK | XLFD_ENCODING_MASK)

// font.c parse_matrix
int parse_matrix(const char* p) {
  double matrix[4];
  char* end;
  int i;
  for (i = 0, p++; i < 4 && *p && *p != ']'; i++) {
    if (*p == '~') matrix[i] = -strtod(p + 1, &end);
    else matrix[i] = strtod(p, &end);
    p = end;
  }
  return i == 4 ? (int)matrix[3] : -1;
}

// font.c font_expand_wildcards
int font_expand_wildcards(Value* field, int n) {
  Value tmp[XLFD_LAST_INDEX];
  struct { int from, to, mask; } range[XLFD_LAST_INDEX];
  int i, j;
  int range_from, range_to;
  unsigned range_mask;

  for (i = 0, range_mask = 0; i <= 14 - n; i++) range_mask = (range_mask << 1) | 1;

  for (i = 0, range_from = 0, range_to = 14 - n; i < n; i++, range_from++, range_to++, range_mask <<= 1) {
    Value val = field[i];
    tmp[i] = val;
    if (nilp(val)) {
      range[i].from = range_from;
      range[i].to = range_to;
      range[i].mask = range_mask;
    } else {
      int from, to;
      unsigned mask;
      if (fixnump(val)) {
        int64_t numeric = xfixnum(val);
        if (i + 1 == n) from = to = XLFD_ENCODING_INDEX, mask = XLFD_ENCODING_MASK;
        else if (numeric == 0)
          from = XLFD_PIXEL_INDEX, to = XLFD_AVGWIDTH_INDEX, mask = XLFD_PIXEL_MASK | XLFD_LARGENUM_MASK;
        else if (numeric <= 48) from = to = XLFD_PIXEL_INDEX, mask = XLFD_PIXEL_MASK;
        else from = XLFD_POINT_INDEX, to = XLFD_AVGWIDTH_INDEX, mask = XLFD_LARGENUM_MASK;
      } else if (symbol_name(val).empty())
        from = XLFD_FOUNDRY_INDEX, to = XLFD_ADSTYLE_INDEX, mask = XLFD_NULL_MASK;
      else if (i == 0) from = to = XLFD_FOUNDRY_INDEX, mask = XLFD_FOUNDRY_MASK;
      else if (i + 1 == n) {
        std::string_view name = symbol_name(val);
        if (name.back() == '*') from = XLFD_REGISTRY_INDEX, to = XLFD_ENCODING_INDEX, mask = XLFD_REGENC_MASK;
        else from = to = XLFD_ENCODING_INDEX, mask = XLFD_ENCODING_MASK;
      } else if (range_from <= XLFD_WEIGHT_INDEX && range_to >= XLFD_WEIGHT_INDEX &&
                 style_name_numeric(FONT_WEIGHT_INDEX, val) >= 0)
        from = to = XLFD_WEIGHT_INDEX, mask = XLFD_WEIGHT_MASK;
      else if (range_from <= XLFD_SLANT_INDEX && range_to >= XLFD_SLANT_INDEX &&
               style_name_numeric(FONT_SLANT_INDEX, val) >= 0)
        from = to = XLFD_SLANT_INDEX, mask = XLFD_SLANT_MASK;
      else if (range_from <= XLFD_SWIDTH_INDEX && range_to >= XLFD_SWIDTH_INDEX &&
               style_name_numeric(FONT_WIDTH_INDEX, val) >= 0)
        from = to = XLFD_SWIDTH_INDEX, mask = XLFD_SWIDTH_MASK;
      else {
        if (val == intern("c") || val == intern("m") || val == intern("p") || val == intern("d"))
          from = to = XLFD_SPACING_INDEX, mask = XLFD_SPACING_MASK;
        else from = XLFD_FOUNDRY_INDEX, to = XLFD_ENCODING_INDEX, mask = XLFD_SYMBOL_MASK;
      }

      mask &= range_mask;
      while (from < range_from) mask &= ~(1 << from++);
      while (from < 14 && !(mask & (1 << from))) from++;
      while (to > range_to) mask &= ~(1 << to--);
      while (to >= 0 && !(mask & (1 << to))) to--;
      if (from > to) return -1;
      range[i].from = from;
      range[i].to = to;
      range[i].mask = mask;

      if (from > range_from || to < range_to) {
        range_from = from;
        for (j = i - 1, from--, to--; j >= 0; j--, from--, to--) {
          if (!nilp(tmp[j]) && range[j].from < from) {
            while (range[j].from < from) range[j].mask &= ~(1 << range[j].from++);
            while (from < 14 && !(range[j].mask & (1 << from))) from++;
            range[j].from = from;
          } else from = range[j].from;
          if (range[j].to > to) {
            while (range[j].to > to) range[j].mask &= ~(1 << range[j].to--);
            while (to >= 0 && !(range[j].mask & (1 << to))) to--;
            range[j].to = to;
          } else to = range[j].to;
          if (from > to) return -1;
        }
      }
    }
  }

  for (i = j = 0; i < n; i++) {
    if (j < range[i].from) {
      if (i == 0 || !nilp(tmp[i - 1])) return -1;
      for (; j < range[i].from; j++) field[j] = Qnil;
    }
    field[j++] = tmp[i];
  }
  if (!nilp(tmp[n - 1]) && j < XLFD_REGISTRY_INDEX) return -1;
  for (; j < XLFD_LAST_INDEX; j++) field[j] = Qnil;
  if (fixnump(field[XLFD_ENCODING_INDEX]))
    field[XLFD_ENCODING_INDEX] = intern(std::to_string(xfixnum(field[XLFD_ENCODING_INDEX])));
  return 0;
}

// font.c font_parse_xlfd_1
int font_parse_xlfd_1(char* name, ptrdiff_t len, Value font, int segments) {
  int i, j, n;
  char* f[XLFD_LAST_INDEX + 1];
  Value val;
  char* p;

  if (!len) return -1;
  if (name[0] == '*' && (len == 1 || name[1] == '-')) i = 1, f[XLFD_FOUNDRY_INDEX] = name;
  else i = 0;

  for (p = name + i; *p; p++)
    if (*p == '-') {
      if (segments > XLFD_LAST_INDEX && i == XLFD_WEIGHT_INDEX) segments--;
      else {
        f[i++] = p + 1;
        if (i == XLFD_LAST_INDEX) break;
      }
    }
  f[i] = name + len;

#define INTERN_FIELD(N) font_intern_prop(f[N], f[(N) + 1] - 1 - f[N], 0)
#define INTERN_FIELD_SYM(N) font_intern_prop(f[N], f[(N) + 1] - 1 - f[N], 1)

  if (i == XLFD_LAST_INDEX) {
    int pixel_size;
    AREF(font, FONT_FOUNDRY_INDEX) = INTERN_FIELD_SYM(XLFD_FOUNDRY_INDEX);
    AREF(font, FONT_FAMILY_INDEX) = INTERN_FIELD_SYM(XLFD_FAMILY_INDEX);
    for (i = XLFD_WEIGHT_INDEX, j = FONT_WEIGHT_INDEX; i <= XLFD_SWIDTH_INDEX; i++, j++) {
      val = INTERN_FIELD_SYM(i);
      if (!nilp(val)) {
        if ((n = font_style_to_value(j, INTERN_FIELD_SYM(i), false)) < 0) return -1;
        AREF(font, j) = make_fixnum(n);
      }
    }
    AREF(font, FONT_ADSTYLE_INDEX) = INTERN_FIELD_SYM(XLFD_ADSTYLE_INDEX);
    if (strcmp(f[XLFD_REGISTRY_INDEX], "*-*") == 0) AREF(font, FONT_REGISTRY_INDEX) = Qnil;
    else
      AREF(font, FONT_REGISTRY_INDEX) =
          font_intern_prop(f[XLFD_REGISTRY_INDEX], f[XLFD_LAST_INDEX] - f[XLFD_REGISTRY_INDEX], true);
    p = f[XLFD_PIXEL_INDEX];
    if (*p == '[' && (pixel_size = parse_matrix(p)) >= 0) AREF(font, FONT_SIZE_INDEX) = make_fixnum(pixel_size);
    else {
      val = INTERN_FIELD(XLFD_PIXEL_INDEX);
      if (fixnump(val)) AREF(font, FONT_SIZE_INDEX) = val;
      else if (font_entity_p(font)) return -1;
      else {
        double point_size = -1;
        p = f[XLFD_POINT_INDEX];
        if (*p == '[') point_size = parse_matrix(p);
        else if (*p >= '0' && *p <= '9') point_size = atoi(p), point_size /= 10;
        if (point_size >= 0) AREF(font, FONT_SIZE_INDEX) = make_float(point_size);
      }
    }

    val = INTERN_FIELD(XLFD_RESY_INDEX);
    if (!nilp(val) && !fixnump(val)) return -1;
    AREF(font, FONT_DPI_INDEX) = val;
    val = INTERN_FIELD(XLFD_SPACING_INDEX);
    if (!nilp(val)) {
      val = font_prop_validate_spacing(Q<":spacing">, val);
      if (!fixnump(val)) return -1;
      AREF(font, FONT_SPACING_INDEX) = val;
    }
    p = f[XLFD_AVGWIDTH_INDEX];
    if (*p == '~') p++;
    val = font_intern_prop(p, f[XLFD_REGISTRY_INDEX] - 1 - p, false);
    if (!nilp(val) && !fixnump(val)) return -1;
    AREF(font, FONT_AVGWIDTH_INDEX) = val;
  } else {
    bool wild_card_found = false;
    Value prop[XLFD_LAST_INDEX];

    if (font_entity_p(font)) return -1;
    for (j = 0; j < i; j++) {
      if (*f[j] == '*') {
        if (f[j][1] && f[j][1] != '-') return -1;
        prop[j] = Qnil;
        wild_card_found = true;
      } else if (j + 1 < i) prop[j] = INTERN_FIELD(j);
      else prop[j] = font_intern_prop(f[j], f[i] - f[j], false);
    }
    if (!wild_card_found) return -1;
    if (font_expand_wildcards(prop, i) < 0) return -1;

    AREF(font, FONT_FOUNDRY_INDEX) = prop[XLFD_FOUNDRY_INDEX];
    AREF(font, FONT_FAMILY_INDEX) = prop[XLFD_FAMILY_INDEX];
    for (i = XLFD_WEIGHT_INDEX, j = FONT_WEIGHT_INDEX; i <= XLFD_SWIDTH_INDEX; i++, j++)
      if (!nilp(prop[i])) {
        if ((n = font_style_to_value(j, prop[i], true)) < 0) return -1;
        AREF(font, j) = make_fixnum(n);
      }
    AREF(font, FONT_ADSTYLE_INDEX) = prop[XLFD_ADSTYLE_INDEX];
    val = prop[XLFD_REGISTRY_INDEX];
    if (nilp(val)) {
      val = prop[XLFD_ENCODING_INDEX];
      if (!nilp(val)) val = make_string_auto("*-" + std::string(symbol_name(val)));
    } else if (nilp(prop[XLFD_ENCODING_INDEX]))
      val = make_string_auto(std::string(symbol_name(val)) + "-*");
    else
      val = make_string_auto(std::string(symbol_name(val)) + "-" +
                             std::string(symbol_name(prop[XLFD_ENCODING_INDEX])));
    if (!nilp(val)) AREF(font, FONT_REGISTRY_INDEX) = Fintern_str(val);

    if (fixnump(prop[XLFD_PIXEL_INDEX])) AREF(font, FONT_SIZE_INDEX) = prop[XLFD_PIXEL_INDEX];
    else if (fixnump(prop[XLFD_POINT_INDEX])) {
      double point_size = xfixnum(prop[XLFD_POINT_INDEX]);
      AREF(font, FONT_SIZE_INDEX) = make_float(point_size / 10);
    }

    if (fixnump(prop[XLFD_RESX_INDEX])) AREF(font, FONT_DPI_INDEX) = prop[XLFD_RESY_INDEX];
    if (!nilp(prop[XLFD_SPACING_INDEX])) {
      val = font_prop_validate_spacing(Q<":spacing">, prop[XLFD_SPACING_INDEX]);
      if (!fixnump(val)) return -1;
      AREF(font, FONT_SPACING_INDEX) = val;
    }
    if (fixnump(prop[XLFD_AVGWIDTH_INDEX])) AREF(font, FONT_AVGWIDTH_INDEX) = prop[XLFD_AVGWIDTH_INDEX];
  }
#undef INTERN_FIELD
#undef INTERN_FIELD_SYM
  return 0;
}

// font.c font_parse_xlfd
int font_parse_xlfd(char* name, ptrdiff_t len, Value font) {
  int found = font_parse_xlfd_1(name, len, font, -1);
  if (found > -1) return found;
  int segments = 0;
  for (char* p = name; *p; p++)
    if (*p == '-') segments++;
  if (segments > XLFD_LAST_INDEX) return font_parse_xlfd_1(name, len, font, segments);
  return -1;
}

std::string sym_or_str(Value val) {
  return std::string(symbolp(val) ? symbol_name(val) : xstring(val)->sv());
}

// font.c font_dynamic_unparse_xlfd / font_unparse_xlfd (one builder; the
// fixed-buffer caller checks the length itself).
std::string font_unparse_xlfd_str(Value font, int pixel_size) {
  std::string f[XLFD_REGISTRY_INDEX + 1];
  int i, j;
  for (i = FONT_FOUNDRY_INDEX, j = XLFD_FOUNDRY_INDEX; i <= FONT_REGISTRY_INDEX; i++, j++) {
    if (i == FONT_ADSTYLE_INDEX) j = XLFD_ADSTYLE_INDEX;
    else if (i == FONT_REGISTRY_INDEX) j = XLFD_REGISTRY_INDEX;
    Value val = AREF(font, i);
    if (nilp(val)) f[j] = j == XLFD_REGISTRY_INDEX ? "*-*" : "*";
    else {
      std::string s = sym_or_str(val);
      if (j == XLFD_REGISTRY_INDEX && s.find('-') == std::string::npos)
        // Change "jisx0208*" and "jisx0208" to "jisx0208*-*".
        f[j] = s + (!s.empty() && s.back() == '*' ? "" : "*") + "-*";
      else f[j] = s;
    }
  }
  for (i = FONT_WEIGHT_INDEX, j = XLFD_WEIGHT_INDEX; i <= FONT_WIDTH_INDEX; i++, j++) {
    Value val = font_style_symbolic(font, i, false);
    if (nilp(val)) f[j] = "*";
    else
      for (char c : symbol_name(val))
        if (c != '-' && c != '?' && c != ',' && c != '"') f[j] += c;
  }
  char buf[64];
  Value val = AREF(font, FONT_SIZE_INDEX);
  if (fixnump(val)) {
    int64_t v = xfixnum(val);
    if (!(0 < v)) v = pixel_size;
    if (v > 0) { snprintf(buf, sizeof buf, "%lld-*", (long long)v); f[XLFD_PIXEL_INDEX] = buf; }
    else f[XLFD_PIXEL_INDEX] = "*-*";
  } else if (floatp(val)) {
    double v = xfloat(val) * 10;
    snprintf(buf, sizeof buf, "*-%.0f", v);
    f[XLFD_PIXEL_INDEX] = buf;
  } else f[XLFD_PIXEL_INDEX] = "*-*";

  if (fixnump(AREF(font, FONT_DPI_INDEX))) {
    long long v = xfixnum(AREF(font, FONT_DPI_INDEX));
    snprintf(buf, sizeof buf, "%lld-%lld", v, v);
    f[XLFD_RESX_INDEX] = buf;
  } else f[XLFD_RESX_INDEX] = "*-*";

  if (fixnump(AREF(font, FONT_SPACING_INDEX))) {
    int64_t spacing = xfixnum(AREF(font, FONT_SPACING_INDEX));
    f[XLFD_SPACING_INDEX] = spacing <= FONT_SPACING_PROPORTIONAL ? "p"
                            : spacing <= FONT_SPACING_DUAL       ? "d"
                            : spacing <= FONT_SPACING_MONO       ? "m"
                                                                 : "c";
  } else f[XLFD_SPACING_INDEX] = "*";

  if (fixnump(AREF(font, FONT_AVGWIDTH_INDEX)))
    f[XLFD_AVGWIDTH_INDEX] = std::to_string(xfixnum(AREF(font, FONT_AVGWIDTH_INDEX)));
  else f[XLFD_AVGWIDTH_INDEX] = "*";

  std::string name;
  for (int k : {XLFD_FOUNDRY_INDEX, XLFD_FAMILY_INDEX, XLFD_WEIGHT_INDEX, XLFD_SLANT_INDEX,
                XLFD_SWIDTH_INDEX, XLFD_ADSTYLE_INDEX, XLFD_PIXEL_INDEX, XLFD_RESX_INDEX,
                XLFD_SPACING_INDEX, XLFD_AVGWIDTH_INDEX, XLFD_REGISTRY_INDEX}) {
    name += '-';
    name += f[k];
  }
  return name;
}

// font.c font_parse_fcname
int font_parse_fcname(char* name, ptrdiff_t len, Value font) {
  char *p, *q;
  char *size_beg = nullptr, *size_end = nullptr;
  char *props_beg = nullptr, *family_end = nullptr;

  if (len == 0) return -1;

  for (p = name; *p; p++) {
    if (*p == '\\' && p[1]) p++;
    else if (*p == ':') {
      props_beg = family_end = p;
      break;
    } else if (*p == '-') {
      bool decimal = false, size_found = true;
      for (q = p + 1; *q && *q != ':'; q++)
        if (!(*q >= '0' && *q <= '9')) {
          if (*q != '.' || decimal) {
            size_found = false;
            break;
          }
          decimal = true;
        }
      if (size_found) {
        family_end = p;
        size_beg = p + 1;
        size_end = q;
        break;
      }
    }
  }

  if (family_end) {
    if (family_end > name) AREF(font, FONT_FAMILY_INDEX) = font_intern_prop(name, family_end - name, true);
    if (size_beg) {
      double point_size = strtod(size_beg, &size_end);
      AREF(font, FONT_SIZE_INDEX) = make_float(point_size);
      if (*size_end == ':' && size_end[1]) props_beg = size_end;
    }
    if (props_beg) {
      Value val;
      for (p = props_beg; *p; p = q) {
        for (q = p + 1; *q && *q != '=' && *q != ':'; q++);
        if (*q != '=') {
          // Must be an enumerated value.
          p = p + 1;
          size_t word_len = q - p;
          val = font_intern_prop(p, q - p, true);
#define PROP_MATCH(STR) (word_len == strlen(STR) && memcmp(p, STR, strlen(STR)) == 0)
          if (PROP_MATCH("thin") || PROP_MATCH("ultra-light") || PROP_MATCH("light") ||
              PROP_MATCH("semi-light") || PROP_MATCH("book") || PROP_MATCH("medium") ||
              PROP_MATCH("normal") || PROP_MATCH("semibold") || PROP_MATCH("demibold") ||
              PROP_MATCH("bold") || PROP_MATCH("ultra-bold") || PROP_MATCH("black") ||
              PROP_MATCH("heavy") || PROP_MATCH("ultra-heavy"))
            font_set_style(font, FONT_WEIGHT_INDEX, val);
          else if (PROP_MATCH("roman") || PROP_MATCH("italic") || PROP_MATCH("oblique"))
            font_set_style(font, FONT_SLANT_INDEX, val);
          else if (PROP_MATCH("charcell")) AREF(font, FONT_SPACING_INDEX) = make_fixnum(FONT_SPACING_CHARCELL);
          else if (PROP_MATCH("mono")) AREF(font, FONT_SPACING_INDEX) = make_fixnum(FONT_SPACING_MONO);
          else if (PROP_MATCH("proportional"))
            AREF(font, FONT_SPACING_INDEX) = make_fixnum(FONT_SPACING_PROPORTIONAL);
#undef PROP_MATCH
        } else {
          // KEY=VAL pairs
          int prop;
          if (q - p == 10 && memcmp(p + 1, "pixelsize", 9) == 0) prop = FONT_SIZE_INDEX;
          else {
            Value key = font_intern_prop(p, q - p, true);
            prop = get_font_prop_index(key);
          }
          p = q + 1;
          for (q = p; *q && *q != ':'; q++);
          val = font_intern_prop(p, q - p, false);
          if (prop >= FONT_FOUNDRY_INDEX && prop < FONT_EXTRA_INDEX)
            AREF(font, prop) = font_prop_validate(prop, Qnil, val);
          // Other properties go to font drivers' filter_properties; there
          // are none in batch mode.
        }
        p = q;
      }
    }
  } else {
    // Either a fontconfig-style name with no size and property data, or
    // a GTK-style name.
    Value weight = Qnil, slant = Qnil, width = Qnil, size = Qnil;
    char* word_start;
    size_t word_len;

    for (p = name + len - 1; p >= name; p--)
      if (!(*p >= '0' && *p <= '9')) break;

    if ((p < name + len - 1) && ((p + 1 == name) || *p == ' ')) size = make_float(strtod(p + 1, nullptr));
    else p = name + len;

    for (; p > name; p = q) {
      for (q = p - 1; q >= name; q--) {
        if (q > name && *(q - 1) == '\\') --q;
        else if (*q == ' ') break;
      }
      word_start = q + 1;
      word_len = p - word_start;
#define PROP_MATCH(STR) (word_len == strlen(STR) && memcmp(word_start, STR, strlen(STR)) == 0)
#define PROP_SAVE(VAR, STR) (VAR = nilp(VAR) ? font_intern_prop(STR, strlen(STR), true) : VAR)
      if (PROP_MATCH("Ultra-Light")) PROP_SAVE(weight, "ultra-light");
      else if (PROP_MATCH("Light")) PROP_SAVE(weight, "light");
      else if (PROP_MATCH("Book")) PROP_SAVE(weight, "book");
      else if (PROP_MATCH("Medium")) PROP_SAVE(weight, "medium");
      else if (PROP_MATCH("Semi-Bold")) PROP_SAVE(weight, "semi-bold");
      else if (PROP_MATCH("Bold")) PROP_SAVE(weight, "bold");
      else if (PROP_MATCH("Italic")) PROP_SAVE(slant, "italic");
      else if (PROP_MATCH("Oblique")) PROP_SAVE(slant, "oblique");
      else if (PROP_MATCH("Semi-Condensed")) PROP_SAVE(width, "semi-condensed");
      else if (PROP_MATCH("Condensed")) PROP_SAVE(width, "condensed");
      else {
        family_end = p;
        break;
      }
#undef PROP_MATCH
#undef PROP_SAVE
    }

    if (family_end) AREF(font, FONT_FAMILY_INDEX) = font_intern_prop(name, family_end - name, true);
    if (!nilp(size)) AREF(font, FONT_SIZE_INDEX) = size;
    if (!nilp(weight)) font_set_style(font, FONT_WEIGHT_INDEX, weight);
    if (!nilp(slant)) font_set_style(font, FONT_SLANT_INDEX, slant);
    if (!nilp(width)) font_set_style(font, FONT_WIDTH_INDEX, width);
  }
  return 0;
}

// font.c font_parse_name
int font_parse_name(Value str, Value font) {
  std::string buf(xstring(str)->sv());
  char* name = buf.data();
  if (name[0] == '-' || strchr(name, '*') || strchr(name, '?'))
    return font_parse_xlfd(name, buf.size(), font);
  return font_parse_fcname(name, buf.size(), font);
}

// ---------------------------------------------------------------------------
// Matching (font.c font_score / font_match_p)
int sort_shift_bits[FONT_SIZE_INDEX + 1];

unsigned font_score(Value entity, const Value* spec_prop) {
  unsigned score = 0;
  for (int i = FONT_WEIGHT_INDEX; i <= FONT_WIDTH_INDEX; i++)
    if (!nilp(spec_prop[i]) && AREF(entity, i) != spec_prop[i] && fixnump(AREF(entity, i))) {
      int64_t diff = (xfixnum(AREF(entity, i)) >> 8) - (xfixnum(spec_prop[i]) >> 8);
      score |= std::min<int64_t>(std::llabs(diff), 127) << sort_shift_bits[i];
    }
  // XFIXNUM of a non-fixnum (nil) is 0 in Emacs.
  Value esize = AREF(entity, FONT_SIZE_INDEX);
  if (!nilp(spec_prop[FONT_SIZE_INDEX]) && fixnump(esize) && xfixnum(esize) > 0) {
    int64_t pixel_size = fixnump(spec_prop[FONT_SIZE_INDEX]) ? xfixnum(spec_prop[FONT_SIZE_INDEX]) : 0;
    int64_t entity_size = xfixnum(esize);
    int64_t diff;
    // (face-font-rescale-alist scaling skipped: no font entities in batch)
    if (pixel_size * 2 < entity_size || entity_size * 2 < pixel_size) return 0xFFFFFFFF;
    diff = std::llabs(pixel_size - entity_size) << 1;
    if (!nilp(spec_prop[FONT_DPI_INDEX]) && spec_prop[FONT_DPI_INDEX] != AREF(entity, FONT_DPI_INDEX)) diff |= 1;
    if (!nilp(spec_prop[FONT_AVGWIDTH_INDEX]) && spec_prop[FONT_AVGWIDTH_INDEX] != AREF(entity, FONT_AVGWIDTH_INDEX))
      diff |= 1;
    score |= std::min<int64_t>(diff, 127) << sort_shift_bits[FONT_SIZE_INDEX];
  }
  return score;
}

bool font_match_p(Value spec, Value font) {
  Value prop[FONT_SPEC_MAX];
  for (int i = FONT_FOUNDRY_INDEX; i <= FONT_REGISTRY_INDEX; i++)
    if (!nilp(AREF(spec, i)) && !nilp(AREF(font, i)) && AREF(spec, i) != AREF(font, i)) return false;
  const Value* props = xfont(spec)->props;
  if (floatp(props[FONT_SIZE_INDEX])) {
    for (int i = FONT_FOUNDRY_INDEX; i < FONT_SIZE_INDEX; i++) prop[i] = AREF(spec, i);
    // font_pixel_size on a non-window (batch) frame is 1.
    prop[FONT_SIZE_INDEX] = make_fixnum(1);
    for (int i = FONT_SIZE_INDEX + 1; i < FONT_SPEC_MAX; i++) prop[i] = AREF(spec, i);
    props = prop;
  }
  if (font_score(font, props) > 0) return false;
  Value extra = AREF(spec, FONT_EXTRA_INDEX);
  Value font_extra = AREF(font, FONT_EXTRA_INDEX);
  for (; consp(extra); extra = XCDR(extra)) {
    Value key = XCAR(XCAR(extra));
    Value val = XCDR(XCAR(extra)), val2;
    if (key == Q<":lang">) {
      val2 = assq_no_quit(key, font_extra);
      if (nilp(val2)) return false;
      val2 = XCDR(val2);
      if (consp(val)) {
        if (!consp(val2)) return false;
        // Emacs loops forever here when the memq succeeds; we advance.
        for (; consp(val); val = XCDR(val))
          if (nilp(memq_value(val, val2))) return false;
      } else if (consp(val2) ? nilp(memq_value(val, XCDR(val2))) : val != val2)
        return false;
    } else if (key == Q<":script">) {
      Value rep = find_symbol_value(Q<"script-representative-chars">);
      val2 = assq_no_quit(val, rep == Qunbound ? Qnil : rep);
      if (consp(val2)) {
        val2 = XCDR(val2);
        // Checking characters needs an opened font-object (none in batch).
        if ((consp(val2) || vectorp(val2)) && !font_object_p(font)) return false;
      }
    } else if (key == Q<":otf">) {
      if (!font_object_p(font)) return false;
      return false;
    }
  }
  return true;
}

bool inhibit_compacting_font_caches = false;
bool xft_ignore_color_fonts = true;
bool query_all_font_backends = false;

}  // namespace

// font.c copy_font_spec
Value copy_font_spec(Value font) {
  check_font(font);
  Value new_spec = make_font(KSpec);
  for (int i = 1; i < FONT_EXTRA_INDEX; i++) AREF(new_spec, i) = AREF(font, i);
  Value head = Qnil, tail = Qnil;
  for (Value t = AREF(font, FONT_EXTRA_INDEX); consp(t); t = XCDR(t))
    if (XCAR(XCAR(t)) != Q<":font-entity">) {
      Value c = list1(cons(XCAR(XCAR(t)), cdr(XCAR(t))));
      if (nilp(head)) head = c; else xcons(tail)->cdr = c;
      tail = c;
    }
  AREF(new_spec, FONT_EXTRA_INDEX) = head;
  return new_spec;
}

// font.c merge_font_spec
Value merge_font_spec(Value from, Value to) {
  check_font(from);
  check_font(to);
  to = copy_font_spec(to);
  for (int i = 0; i < FONT_EXTRA_INDEX; i++) AREF(to, i) = AREF(from, i);
  Value extra = AREF(to, FONT_EXTRA_INDEX);
  for (Value tail = AREF(from, FONT_EXTRA_INDEX); consp(tail); tail = XCDR(tail))
    if (XCAR(XCAR(tail)) != Q<"font-entity">) {
      Value slot = assq_no_quit(XCAR(XCAR(tail)), extra);
      if (!nilp(slot)) xcons(slot)->cdr = XCDR(XCAR(tail));
      else extra = cons(cons(XCAR(XCAR(tail)), XCDR(XCAR(tail))), extra);
    }
  AREF(to, FONT_EXTRA_INDEX) = extra;
  return to;
}

// Hook for fns.c internal_equal: font objects compare slot-wise.
const Value* font_equal_slots(Value v, size_t* n) {
  FontObj* f = xfont(v);
  if (!f) return nullptr;
  *n = f->size();
  return f->props;
}

namespace {

Value Ffont_put(Value font, Value prop, Value val);

// font.c Ffont_spec
Value Ffont_spec(Value* args, int64_t nargs) {
  Value spec = make_font(KSpec);
  GcRoot r(spec);
  for (int64_t i = 0; i < nargs; i += 2) {
    Value key = args[i], val;
    check_symbol(key);
    if (i + 1 >= nargs)
      xsignal1(Qerror, funcall_lisp(Q<"format-message">, {make_string_auto("No value for key `%s'"), xsymbol(key)->name}));
    val = args[i + 1];
    if (key == Q<":name">) {
      check_string(val);
      if (font_parse_name(val, spec) < 0) error("Invalid font name: %s", std::string(xstring(val)->sv()).c_str());
      font_put_extra(spec, key, val);
    } else {
      int idx = get_font_prop_index(key);
      if (idx >= 0) {
        val = font_prop_validate(idx, Qnil, val);
        if (idx < FONT_EXTRA_INDEX) AREF(spec, idx) = val;
        else font_put_extra(spec, key, val);
      } else font_put_extra(spec, key, font_prop_validate(0, key, val));
    }
  }
  return spec;
}

// font.c font_spec_from_name
Value font_spec_from_name(Value font_name) {
  Value spec = Ffont_spec(nullptr, 0);
  GcRoot r(spec);
  check_string(font_name);
  if (font_parse_name(font_name, spec) == -1) return Qnil;
  font_put_extra(spec, Q<":name">, font_name);
  font_put_extra(spec, Q<":user-spec">, font_name);
  return spec;
}

// font.c Ffont_get
Value Ffont_get(Value font, Value key) {
  check_font(font);
  check_symbol(key);
  int idx = get_font_prop_index(key);
  if (idx >= FONT_WEIGHT_INDEX && idx <= FONT_WIDTH_INDEX) return font_style_symbolic(font, idx, false);
  if (idx >= 0 && idx < FONT_EXTRA_INDEX) return AREF(font, idx);
  Value val = assq_value(key, AREF(font, FONT_EXTRA_INDEX));
  return cdr(val);
}

// font.c Ffont_put
Value Ffont_put(Value font, Value prop, Value val) {
  int idx = get_font_prop_index(prop);
  if (idx >= 0 && idx < FONT_EXTRA_INDEX) {
    check_font_spec(font);
    AREF(font, idx) = font_prop_validate(idx, Qnil, val);
  } else {
    if (prop == Q<":name"> || prop == Q<":script"> || prop == Q<":lang"> || prop == Q<":otf">)
      check_font_spec(font);
    else check_font(font);
    font_put_extra(font, prop, font_prop_validate(0, prop, val));
  }
  return val;
}

// font.c Flist_fonts — no font driver in batch mode.
Value Flist_fonts(Value font_spec, Value num, Value prefer) {
  check_font_spec(font_spec);
  if (!nilp(num)) {
    check_fixnum(num);
    if (xfixnum(num) <= 0) return Qnil;
  }
  if (!nilp(prefer)) check_font_spec(prefer);
  return Qnil;
}

}  // namespace

// font.c font_parse_family_registry
void font_parse_family_registry(Value family, Value registry, Value font_spec) {
  if (!nilp(family) && nilp(AREF(font_spec, FONT_FAMILY_INDEX))) {
    check_string(family);
    std::string s(xstring(family)->sv());
    size_t dash = s.find('-');
    if (dash != std::string::npos) {
      if (s[0] != '*' && dash > 0 && nilp(AREF(font_spec, FONT_FOUNDRY_INDEX)))
        Ffont_put(font_spec, Q<":foundry">, font_intern_prop(s.data(), dash, true));
      Ffont_put(font_spec, Q<":family">, font_intern_prop(s.data() + dash + 1, s.size() - dash - 1, true));
    } else AREF(font_spec, FONT_FAMILY_INDEX) = Fintern_str(family);
  }
  if (!nilp(registry)) {
    check_string(registry);
    std::string s(xstring(registry)->sv());
    if (s.find('-') == std::string::npos) {
      bool asterisk = !s.empty() && s.back() == '*';
      registry = make_string_auto(s + (asterisk ? "-*" : "*-*"));
    }
    registry = Fdowncase(registry);
    AREF(font_spec, FONT_REGISTRY_INDEX) = Fintern_str(registry);
  }
}

EL_INIT(init_font) {
  // syms_of_font
  sort_shift_bits[FONT_TYPE_INDEX] = 0;
  sort_shift_bits[FONT_SLANT_INDEX] = 2;
  sort_shift_bits[FONT_WEIGHT_INDEX] = 9;
  sort_shift_bits[FONT_SIZE_INDEX] = 16;
  sort_shift_bits[FONT_WIDTH_INDEX] = 23;
  for (int i = 0; i < NPROPS; i++) {
    prop_keys[i] = intern(font_property_table[i].key);
    staticpro(&prop_keys[i]);
  }

  // font.c font-at: the font used at POSITION; a text terminal has none, so
  // nil (posframe and others fall back to default-line-height). POSITION
  // must still be a position in the buffer, or a string index.
  DEFUN("font-at", (Value position, Opt<Value> window, Opt<Value> string) -> Value {
    (void)window;
    if (string && stringp(*string)) {
      const Value len = funcall_lisp(Q<"length">, {*string});
      if (!fixnump(position) || xfixnum(position) < 0 || xfixnum(position) >= xfixnum(len))
        args_out_of_range(*string, position);
      return Qnil;
    }
    funcall_lisp(Q<"char-after">, {position});   // signals for a non-position
    return Qnil;
  });

  DEFUN("fontp", (Value object, Opt<Value> extra_type) -> Value {
    Value et = extra_type.value_or(Qnil);
    if (nilp(et)) return fontp(object) ? Qt : Qnil;
    if (et == Q<"font-spec">) return font_spec_p(object) ? Qt : Qnil;
    if (et == Q<"font-entity">) return font_entity_p(object) ? Qt : Qnil;
    if (et == Q<"font-object">) return font_object_p(object) ? Qt : Qnil;
    wrong_type(Q<"font-extra-type">, et);
  });
  DEFUN("font-spec", (Rest r) -> Value { return Ffont_spec(r.p, r.n); });
  DEFUN("font-get", (Value font, Value key) -> Value { return Ffont_get(font, key); });
  DEFUN("font-put", (Value font, Value prop, Value val) -> Value { return Ffont_put(font, prop, val); });
  DEFUN("font-face-attributes", (Value font, Opt<Value> frame) -> Value {
    if (stringp(font)) {
      Value name = font;
      font = font_spec_from_name(name);
      if (!fontp(font)) signal_error("Invalid font name", name);
    } else if (!fontp(font)) signal_error("Invalid font object", font);
    GcRoot r(font);
    Value plist[10];
    int n = 0;
    Value val = AREF(font, FONT_FAMILY_INDEX);
    if (!nilp(val)) { plist[n++] = Q<":family">; plist[n++] = xsymbol(val)->name; }
    val = AREF(font, FONT_SIZE_INDEX);
    if (fixnump(val)) {
      Value font_dpi = AREF(font, FONT_DPI_INDEX);
      // FRAME_RES of the frame; Emacs crashes here on a batch frame.
      int dpi = fixnump(font_dpi) ? xfixnum(font_dpi) : 96;
      plist[n++] = Q<":height">;
      plist[n++] = make_fixnum((int64_t)(xfixnum(val) * 10 * 72.27 / dpi + 0.5));
    } else if (floatp(val)) {
      plist[n++] = Q<":height">;
      plist[n++] = make_fixnum(10 * (int)xfloat(val));
    }
    static const std::pair<int, const char*> styles[] = {
      {FONT_WEIGHT_INDEX, ":weight"}, {FONT_SLANT_INDEX, ":slant"}, {FONT_WIDTH_INDEX, ":width"}};
    for (auto& [idx, key] : styles) {
      val = font_style_symbolic(font, idx, true);
      if (!nilp(val)) { plist[n++] = intern(key); plist[n++] = val; }
    }
    Value res = Qnil;
    for (int i = n - 1; i >= 0; i--) res = cons(plist[i], res);
    return res;
  });
  DEFUN("font-xlfd-name", (Value font, Opt<Value> fold_wildcards, Opt<Value> long_xlfds) -> Value {
    check_font(font);
    int pixel_size = 0;
    std::string name;
    bool fold = !nilp(fold_wildcards.value_or(Qnil));
    if (font_object_p(font) && stringp(AREF(font, FONT_NAME_INDEX)) &&
        xstring(AREF(font, FONT_NAME_INDEX))->sv().substr(0, 1) == "-") {
      if (!fold) return AREF(font, FONT_NAME_INDEX);
      name = std::string(xstring(AREF(font, FONT_NAME_INDEX))->sv());
    } else {
      name = font_unparse_xlfd_str(font, pixel_size);
      if (nilp(long_xlfds.value_or(Qnil)) && name.size() >= 256) return Qnil;
    }
    if (fold) {
      size_t p0 = 0, p1;
      while ((p1 = name.find("-*-*", p0)) != std::string::npos) {
        name.erase(p1, 2);
        p0 = p1;
      }
    }
    return make_string_auto(name);
  });
  DEFUN("font-match-p", (Value spec, Value font) -> Value {
    check_font_spec(spec);
    check_font(font);
    return font_match_p(spec, font) ? Qt : Qnil;
  });
  DEFUN("list-fonts", (Value font_spec, Opt<Value> frame, Opt<Value> num, Opt<Value> prefer) -> Value {
    return Flist_fonts(font_spec, num.value_or(Qnil), prefer.value_or(Qnil));
  });
  DEFUN("font-family-list", (Opt<Value> frame) -> Value { return Qnil; });
  DEFUN("find-font", (Value font_spec, Opt<Value> frame) -> Value {
    Value val = Flist_fonts(font_spec, make_fixnum(1), Qnil);
    return consp(val) ? XCAR(val) : val;
  });
  DEFUN("clear-font-cache", () -> Value { return Qnil; });

  defvar_lisp("font-encoding-alist", Qnil);
  Value w = build_style_table(weight_table, sizeof weight_table / sizeof weight_table[0]);
  Value s = build_style_table(slant_table, sizeof slant_table / sizeof slant_table[0]);
  Value wd = build_style_table(width_table, sizeof width_table / sizeof width_table[0]);
  defvar_lisp("font-weight-table", w);
  defvar_lisp("font-slant-table", s);
  defvar_lisp("font-width-table", wd);
  for (const char* n : style_var_names) xsymbol(intern(n))->trap = Trap::NoWrite;
  staticpro(&font_style_table);
  // (made here, not with `vconcat': whether that is defined yet depends on
  // the order the files were linked in)
  font_style_table = make_vector(3, Qnil);
  xvector(font_style_table)->items()[0] = w;
  xvector(font_style_table)->items()[1] = s;
  xvector(font_style_table)->items()[2] = wd;
  defvar_lisp("font-log", getenv("EMACS_FONT_LOG") ? Qnil : Qt);
  defvar_bool("inhibit-compacting-font-caches", &inhibit_compacting_font_caches);
  defvar_bool("xft-ignore-color-fonts", &xft_ignore_color_fonts);
  defvar_bool("query-all-font-backends", &query_all_font_backends);
}

}  // namespace el
