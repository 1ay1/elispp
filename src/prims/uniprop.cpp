// prims/uniprop.cpp — Unicode character properties (get-char-code-property).
//
// data/uniprops.tsv holds Emacs's decoded property values as runs (see
// tools/gen-uniprops.el) and is embedded at build time. Each property
// becomes a real char-table on first use (purpose char-code-property-table,
// extra slot 0 = property name), so map-char-table, aref and
// put-char-code-property behave exactly as on Emacs's tables. Properties
// whose identity default (the char itself) was elided are filled back in.
#include <charconv>
#include <string_view>
#include <unordered_map>
#include "io/reader.hpp"
#include "prims/chartab.hpp"
#include "prims/defun.hpp"

namespace el {

static constexpr unsigned char kUniprops_bytes[] = {
#embed "../../data/uniprops.tsv"
    , 0};

struct PropIndex {
  std::unordered_map<std::string_view, std::pair<size_t, size_t>> ranges;   // prop -> byte range
  bool built = false;
};
static PropIndex idx;
static Value tables = Qnil;   // alist (PROP . CHAR-TABLE), built lazily

static void build_index() {
  if (idx.built) return;
  idx.built = true;
  std::string_view all(reinterpret_cast<const char*>(kUniprops_bytes), sizeof kUniprops_bytes - 1);
  size_t i = 0;
  while (i < all.size()) {
    size_t nl = all.find('\n', i);
    if (nl == std::string_view::npos) nl = all.size();
    std::string_view prop = all.substr(i, all.find('\t', i) - i);
    auto it = idx.ranges.find(prop);
    if (it == idx.ranges.end()) idx.ranges.emplace(prop, std::pair<size_t, size_t>{i, nl + 1});
    else it->second.second = nl + 1;
    i = nl + 1;
  }
}

static bool identity_default(std::string_view p) {
  return p == "uppercase" || p == "lowercase" || p == "titlecase" || p == "mirroring" || p == "paired-bracket";
}

static Value table_for(Value prop) {
  Value e = assq_value(prop, tables);
  if (consp(e)) return XCDR(e);
  build_index();
  std::string_view name = symbol_name(prop);
  auto it = idx.ranges.find(name);
  bool known = it != idx.ranges.end() || name == "decomposition" || identity_default(name) ||
               name == "name" || name == "old-name" || name == "iso-10646-comment";
  if (!known) return Qnil;
  put(Q<"char-code-property-table">, Q<"char-table-extra-slots">, make_fixnum(5));
  Value t = make_char_table(Q<"char-code-property-table">, Qnil);
  GcRoot keep(t);
  CharTableObj* ct = xchartab(t);
  ct->extras[0] = prop;
  if (it != idx.ranges.end()) {
    std::string_view all(reinterpret_cast<const char*>(kUniprops_bytes), sizeof kUniprops_bytes - 1);
    size_t i = it->second.first, end = it->second.second;
    while (i < end) {
      size_t nl = all.find('\n', i);
      std::string_view line = all.substr(i, nl - i);
      i = nl + 1;
      size_t t1 = line.find('\t'), t2 = line.find('\t', t1 + 1), t3 = line.find('\t', t2 + 1);
      int64_t from = 0, to = 0;
      std::from_chars(line.data() + t1 + 1, line.data() + t2, from);
      std::from_chars(line.data() + t2 + 1, line.data() + t3, to);
      Value s = make_string_auto(line.substr(t3 + 1));
      Reader r(xstring(s)->sv(), xstring(s)->multibyte());
      Value v = r.read_one();
      ct->set_range(from, to, v);
    }
  }
  tables = cons(cons(prop, t), tables);
  return t;
}

static Value char_code_property(int64_t c, Value prop) {
  Value t = table_for(prop);
  if (nilp(t)) {
    Value plist = get(prop, Q<"char-code-property-table-placeholder">);
    (void)plist;
    return Qnil;
  }
  Value v = xchartab(t)->get(c);
  if (nilp(v)) {
    std::string_view n = symbol_name(prop);
    if (identity_default(n)) return make_fixnum(c);
    if (n == "decomposition") return list1(make_fixnum(c));
    if (n == "general-category") return Q<"Cn">;
    if (n == "bidi-class") return Q<"L">;
    if (n == "canonical-combining-class") return make_fixnum(0);
    if (n == "mirrored") return Q<"N">;
    if (n == "bracket-type") return Q<"n">;
    if (n == "name" || n == "old-name") {
      // Names: loaded from Emacs's uni-name.el on demand via Lisp.
      return Qnil;
    }
  }
  return v;
}

EL_INIT_PRIO(init_uniprop, 140) {
  staticpro(&tables);
  DEFUN("unicode-property-table-internal", (Value prop) -> Value { return table_for(prop); });
  DEFUN("get-unicode-property-internal", (Value table, Value c) -> Value {
    if (!char_table_p(table)) wrong_type(Q<"char-table-p">, table);
    CharTableObj* ct = xchartab(table);
    int64_t ch = as<Character>(c).get();
    if (ct->purpose == Q<"char-code-property-table"> && !ct->extras.empty() && symbolp(ct->extras[0]))
      return char_code_property(ch, ct->extras[0]);
    return ct->get(ch);
  });
  DEFUN("put-unicode-property-internal", (Value table, Value c, Value v) -> Value {
    if (!char_table_p(table)) wrong_type(Q<"char-table-p">, table);
    xchartab(table)->set(as<Character>(c).get(), v);
    return Qnil;
  });
  DEFUN("elispp--char-code-property", (Char c, Value prop) -> Value { return char_code_property(c.get(), prop); });
}

}  // namespace el
