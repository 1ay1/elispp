// prims/uniprop.cpp — Unicode character properties (get-char-code-property).
//
// data/uniprops.tsv holds Emacs's decoded property values as runs (see
// tools/gen-uniprops.el) and is embedded at build time. Each property
// becomes a real char-table on first use (purpose char-code-property-table,
// extra slot 0 = property name), so map-char-table, aref and
// put-char-code-property behave exactly as on Emacs's tables. Properties
// whose identity default (the char itself) was elided are filled back in.
#include <charconv>
#include <tuple>
#include <string_view>
#include <unordered_map>
#include <vector>
#include <cstdio>
#include <string>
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
static void share_decomposition_tails(CharTableObj* ct);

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
      std::string_view lit = line.substr(t3 + 1);
      if (lit == "<self>") {   // explicit identity mapping (e.g. titlecase of ǅ)
        for (int64_t ch = from; ch <= to; ++ch) ct->set(ch, make_fixnum(ch));
        continue;
      }
      Value s = make_string_auto(lit);
      const GcRoot held(s);   // (its bytes are what is read)
      Reader r(xstring(s)->sv(), xstring(s)->multibyte());
      Value v = r.read_one();
      // Emacs decodes each char's list value (decomposition) to a fresh
      // list, so map-char-table never sees such chars as one run.
      if (consp(v) && to > from && to - from < 4096) {
        GcRoot kv(v);
        for (int64_t ch = from; ch <= to; ++ch) ct->set(ch, funcall_lisp(Q<"copy-sequence">, {v}));
        continue;
      }
      ct->set_range(from, to, v);
    }
    if (name == "decomposition") share_decomposition_tails(ct);
  }
  tables = cons(cons(prop, t), tables);
  // unidata-gen.el: extra slot 1 is the value decoder (FN CHAR VAL TABLE)
  // and slot 2 the encoder. elispp's tables are decoded up front, so the
  // decoder just looks the property up; Lisp (char-fold) calls it to make
  // sure a range is populated.
  ct->extras[1] = xsymbol(Q<"elispp--uniprop-decode">)->function;
  ct->extras[2] = xsymbol(Q<"elispp--uniprop-encode">)->function;
  // unidata-gen.el: extra slot 3 is a function describing a value
  // (char-code-property-description).
  {
    static const char* describers =
        "((general-category . (lambda (val) (cdr (assq val '((nil . \"Unknown\") (Lu . \"Letter, Uppercase\") "
        "(Ll . \"Letter, Lowercase\") (Lt . \"Letter, Titlecase\") (Lm . \"Letter, Modifier\") "
        "(Lo . \"Letter, Other\") (Mn . \"Mark, Nonspacing\") (Mc . \"Mark, Spacing Combining\") "
        "(Me . \"Mark, Enclosing\") (Nd . \"Number, Decimal Digit\") (Nl . \"Number, Letter\") "
        "(No . \"Number, Other\") (Pc . \"Punctuation, Connector\") (Pd . \"Punctuation, Dash\") "
        "(Ps . \"Punctuation, Open\") (Pe . \"Punctuation, Close\") (Pi . \"Punctuation, Initial quote\") "
        "(Pf . \"Punctuation, Final quote\") (Po . \"Punctuation, Other\") (Sm . \"Symbol, Math\") "
        "(Sc . \"Symbol, Currency\") (Sk . \"Symbol, Modifier\") (So . \"Symbol, Other\") "
        "(Zs . \"Separator, Space\") (Zl . \"Separator, Line\") (Zp . \"Separator, Paragraph\") "
        "(Cc . \"Other, Control\") (Cf . \"Other, Format\") (Cs . \"Other, Surrogate\") "
        "(Co . \"Other, Private Use\") (Cn . \"Other, Not Assigned\"))))))"
        " (canonical-combining-class . (lambda (val) (cdr (assq val '((0 . \"Spacing, split, enclosing, reordrant, and Tibetan subjoined\") "
        "(1 . \"Overlays and interior\") (7 . \"Nuktas\") (8 . \"Hiragana/Katakana voicing marks\") "
        "(9 . \"Viramas\") (10 . \"Start of fixed position classes\") (199 . \"End of fixed position classes\") "
        "(200 . \"Below left attached\") (202 . \"Below attached\") (204 . \"Below right attached\") "
        "(208 . \"Left attached (reordrant around single base character)\") (210 . \"Right attached\") "
        "(212 . \"Above left attached\") (214 . \"Above attached\") (216 . \"Above right attached\") "
        "(218 . \"Below left\") (220 . \"Below\") (222 . \"Below right\") "
        "(224 . \"Left (reordrant around single base character)\") (226 . \"Right\") (228 . \"Above left\") "
        "(230 . \"Above\") (232 . \"Above right\") (233 . \"Double below\") (234 . \"Double above\") "
        "(240 . \"Below (iota subscript)\"))))))"
        " (bidi-class . (lambda (val) (cdr (assq val '((L . \"Left-to-Right\") (LRE . \"Left-to-Right Embedding\") "
        "(LRO . \"Left-to-Right Override\") (R . \"Right-to-Left\") (AL . \"Right-to-Left Arabic\") "
        "(RLE . \"Right-to-Left Embedding\") (RLO . \"Right-to-Left Override\") (PDF . \"Pop Directional Format\") "
        "(LRI . \"Left-to-Right Isolate\") (RLI . \"Right-to-Left Isolate\") (FSI . \"First Strong Isolate\") "
        "(PDI . \"Pop Directional Isolate\") (EN . \"European Number\") (ES . \"European Number Separator\") "
        "(ET . \"European Number Terminator\") (AN . \"Arabic Number\") (CS . \"Common Number Separator\") "
        "(NSM . \"Non-Spacing Mark\") (BN . \"Boundary Neutral\") (B . \"Paragraph Separator\") "
        "(S . \"Segment Separator\") (WS . \"Whitespace\") (ON . \"Other Neutrals\"))))))"
        " (decomposition . (lambda (val) (mapconcat (lambda (x) (if (symbolp x) (symbol-name x) "
        "(concat (string ?') (compose-string (string x) 0 1 (string ?\\t x ?\\t)) (string ?')))) val \" \")))"
        " (bracket-type . (lambda (val) (cdr (assq val '((n . \"Not a paired bracket character.\") "
        "(o . \"Opening paired bracket character.\") (c . \"Closing paired bracket character.\")))))))";
    static Value alist = [] {
      Value a = Reader(std::string_view(describers), true).read_one();
      staticpro(new Value(a));
      return a;
    }();
    Value e = funcall_lisp(Q<"assq">, {prop, alist});
    if (consp(e)) {
      if (ct->extras.size() < 4) ct->extras.resize(4, Qnil);
      ct->extras[3] = eval_form(XCDR(e), Qt);
    }
  }
  // unidata-gen: general-category values are stored as indexes into the
  // vector in extra slot 4 (unicode-category-table exposes the integers).
  if (name == "general-category") {
    static const char* cats[] = {"Lu", "Ll", "Lt", "Lm", "Lo", "Mn", "Mc", "Me", "Nd", "Nl",
                                 "No", "Pc", "Pd", "Ps", "Pe", "Pi", "Pf", "Po", "Sm", "Sc",
                                 "Sk", "So", "Zs", "Zl", "Zp", "Cc", "Cf", "Cs", "Co", "Cn"};
    Value names = make_vector(31, Qnil);
    for (int k = 0; k < 30; ++k) xvector(names)->items()[k + 1] = intern(cats[k]);
    if (ct->extras.size() < 5) ct->extras.resize(5, Qnil);
    ct->extras[4] = names;
    // Re-encode every run: symbol -> its index; unset chars are Cn (30).
    std::vector<std::tuple<int64_t, int64_t, Value>> runs;
    ct->for_each_run([&](int64_t from, int64_t to, Value v) { runs.emplace_back(from, to, v); });
    for (auto& [from, to, v] : runs) {
      Value nv = make_fixnum(30);
      if (symbolp(v) && !nilp(v))
        for (int k = 0; k < 30; ++k) if (symbol_name(v) == cats[k]) nv = make_fixnum(k + 1);
      ct->set_range(from, to, nv);
    }
  }
  return t;
}

static constexpr unsigned char kUninames_bytes[] = {
#embed "../../data/uninames.tsv"
    , 0};

// data/uninames.tsv (tools/gen-uninames.el): PROP \t HEX[-HEX] \t NAME.
// Range lines carry a prefix to which the hex code is appended.
struct NameIndex {
  std::unordered_map<int, std::string_view> single[2];
  struct Range { int from, to; std::string_view prefix; };
  std::vector<Range> ranges[2];
  bool built = false;
};
static NameIndex nidx;

static Value unicode_name(int64_t c, bool old) {
  if (!nidx.built) {
    nidx.built = true;
    std::string_view all(reinterpret_cast<const char*>(kUninames_bytes), sizeof(kUninames_bytes) - 1);
    size_t p = 0;
    while (p < all.size()) {
      size_t e = all.find('\n', p);
      if (e == std::string_view::npos) e = all.size();
      std::string_view line = all.substr(p, e - p);
      p = e + 1;
      size_t t1 = line.find('\t'), t2 = line.find('\t', t1 + 1);
      if (t1 == std::string_view::npos || t2 == std::string_view::npos) continue;
      int k = line.substr(0, t1) == "old-name";
      std::string_view code = line.substr(t1 + 1, t2 - t1 - 1), name = line.substr(t2 + 1);
      int a = 0, b = 0;
      size_t dash = code.find('-');
      std::from_chars(code.data(), code.data() + (dash == std::string_view::npos ? code.size() : dash), a, 16);
      if (dash == std::string_view::npos) nidx.single[k].emplace(a, name);
      else {
        std::from_chars(code.data() + dash + 1, code.data() + code.size(), b, 16);
        nidx.ranges[k].push_back({a, b, name});
      }
    }
  }
  int k = old;
  if (auto it = nidx.single[k].find(int(c)); it != nidx.single[k].end()) return make_string_auto(it->second);
  for (auto& r : nidx.ranges[k])
    if (c >= r.from && c <= r.to) {
      char buf[16];
      std::snprintf(buf, sizeof buf, "%04X", unsigned(c));
      std::string s(r.prefix);
      s += buf;
      return make_string_auto(s);
    }
  return Qnil;
}

static Value char_code_property(int64_t c, Value prop) {
  Value t = table_for(prop);
  if (nilp(t)) {
    Value plist = get(prop, Q<"char-code-property-table-placeholder">);
    (void)plist;
    return Qnil;
  }
  Value v = xchartab(t)->get(c);
  // Index-encoded tables decode through the vector in extra slot 4.
  if (fixnump(v) && symbol_name(prop) == "general-category") {
    CharTableObj* ct = xchartab(t);
    if (ct->extras.size() >= 5 && vectorp(ct->extras[4]) && xfixnum(v) >= 0 &&
        uint64_t(xfixnum(v)) < xvector(ct->extras[4])->size)
      return xvector(ct->extras[4])->items()[xfixnum(v)];
  }
  if (nilp(v)) {
    std::string_view n = symbol_name(prop);
    // uppercase/lowercase/titlecase/mirroring/paired-bracket: nil when unmapped.
    if (n == "decomposition") return list1(make_fixnum(c));
    if (n == "general-category") return Q<"Cn">;
    if (n == "bidi-class") return Q<"L">;
    if (n == "canonical-combining-class") return make_fixnum(0);
    if (n == "mirrored") return Q<"N">;
    if (n == "bracket-type") return Q<"n">;
    if (n == "name" || n == "old-name") return unicode_name(c, n == "old-name");
  }
  return v;
}

// unidata-gen.el stores each 128-char block of `decomposition' as diffs
// against the previous non-nil list (unidata-word-list-compress), and
// unidata-get-decomposition rebuilds the block with the common tail shared
// with that previous list (visible to print-circle and `eq').
static void share_decomposition_tails(CharTableObj* ct) {
  std::vector<Value> l1, l2;
  for (int64_t base = 0; base < 0x110000; base += 128) {
    Value last = Qnil;
    for (int64_t c = base; c < base + 128; ++c) {
      Value v = ct->get(c);
      if (!consp(v)) continue;
      if (consp(last)) {
        l1.clear(); l2.clear();
        for (Value x = last; consp(x); x = XCDR(x)) l1.push_back(XCAR(x));
        for (Value x = v; consp(x); x = XCDR(x)) l2.push_back(XCAR(x));
        size_t beg = 0, end = 0;
        if (l1.size() < 16) {   // unidata-word-list-diff
          while (beg < l1.size() && beg < l2.size() && l1[beg] == l2[beg]) ++beg;
          size_t r1 = l1.size() - beg, r2 = l2.size() - beg;
          while (end < r1 && end < r2 && l1[l1.size() - 1 - end] == l2[l2.size() - 1 - end]) ++end;
        }
        if (beg + end > 0) {
          Value out = last;
          for (size_t i = 0; i < l1.size() - end; ++i) out = XCDR(out);
          for (size_t i = l2.size() - end; i-- > 0;) out = cons(l2[i], out);
          v = out;
          ct->set(c, v);
        }
      }
      last = v;
    }
  }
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
  DEFUN("elispp--uniprop-decode", (Value c, Value val, Value table) -> Value {
    if (!fixnump(c) || !char_table_p(table)) return val;
    CharTableObj* ct = xchartab(table);
    if (ct->extras.empty() || !symbolp(ct->extras[0])) return val;
    return char_code_property(xfixnum(c), ct->extras[0]);
  });
  DEFUN("elispp--uniprop-encode", (Value c, Value val, Value table) -> Value { return val; });
}

}  // namespace el
