// prims/unidata.cpp — case tables, char widths, syntax tables, categories.
//
// data/unidata.tsv is dumped from GNU Emacs by tools/gen-unidata.el and
// embedded at build time, so the *standard* tables are identical to Emacs's.
// They are real char-tables: Lisp may modify them (characters.el does) and
// the engine's case conversion, regexps and syntax scanning see the change.
#include <charconv>
#include <string_view>
#include "editor/buffer.hpp"
#include "prims/chartab.hpp"
#include "prims/defun.hpp"
#include "prims/strings.hpp"

namespace el {

static constexpr unsigned char kUnidata_bytes[] = {
#embed "../../data/unidata.tsv"
    , 0};

Value make_bool_vector(int64_t n, bool init);
bool bool_vector_ref(Value v, int64_t i);
void bool_vector_set(Value v, int64_t i, bool b);

static Value std_case = Qnil, std_syntax = Qnil, std_category = Qnil, width_table = Qnil;
static Value syntax_entries[16];   // shared (CODE) cons per plain class, like Emacs

template <class F>
static void each_record(char tag, F&& f) {
  std::string_view all(reinterpret_cast<const char*>(kUnidata_bytes), sizeof kUnidata_bytes - 1);
  size_t i = 0;
  while (i < all.size()) {
    size_t nl = all.find('\n', i);
    if (nl == std::string_view::npos) nl = all.size();
    std::string_view line = all.substr(i, nl - i);
    i = nl + 1;
    if (line.empty() || line[0] != tag) continue;
    int64_t v[4] = {0, 0, 0, 0};
    const char* p = line.data() + 2;
    const char* end = line.data() + line.size();
    for (int k = 0; k < 4 && p < end; ++k) {
      auto r = std::from_chars(p, end, v[k]);
      p = r.ptr;
      while (p < end && *p == ' ') ++p;
    }
    f(v[0], v[1], v[2], v[3]);
  }
}

// ------------------------------------------------------------ case
static CharTableObj* case_table_of_buffer() {
  BufferObj* b = current_buffer();
  Value t = b ? b->locals_case_table() : Qnil;
  return xchartab(char_table_p(t) ? t : std_case);
}

int64_t downcase_char(int64_t c) {
  if (nilp(std_case)) return c >= 'A' && c <= 'Z' ? c + 32 : c;
  Value v = case_table_of_buffer()->get(c);
  return fixnump(v) ? xfixnum(v) : c;
}

int64_t upcase_char(int64_t c) {
  if (nilp(std_case)) return c >= 'a' && c <= 'z' ? c - 32 : c;
  CharTableObj* ct = case_table_of_buffer();
  Value up = ct->extras.empty() ? Qnil : ct->extras[0];
  if (!char_table_p(up)) return c;
  Value v = xchartab(up)->get(c);
  return fixnump(v) ? xfixnum(v) : c;
}

// The current buffer's case canonicalization (canon) table, as search.c
// passes it to the regex engine as TRANSLATE.
int64_t canon_char(int64_t c) {
  if (nilp(std_case)) return c >= 'A' && c <= 'Z' ? c + 32 : c;
  CharTableObj* ct = case_table_of_buffer();
  Value canon = ct->extras.size() > 1 ? ct->extras[1] : Qnil;
  if (!char_table_p(canon)) return downcase_char(c);
  Value v = xchartab(canon)->get(c);
  return fixnump(v) ? xfixnum(v) : c;
}
// Identity of the table canon_char consults now (caches keyed on it).
const void* canon_table_id() {
  if (nilp(std_case)) return nullptr;
  CharTableObj* ct = case_table_of_buffer();
  Value canon = ct->extras.size() > 1 ? ct->extras[1] : Qnil;
  return char_table_p(canon) ? static_cast<const void*>(xchartab(canon)) : static_cast<const void*>(ct);
}

// Next member of C's case equivalence class (eqv table cycle).
int64_t eqv_next_char(int64_t c) {
  if (nilp(std_case)) return c;
  CharTableObj* ct = case_table_of_buffer();
  Value eqv = ct->extras.size() > 2 ? ct->extras[2] : Qnil;
  if (!char_table_p(eqv)) return c;
  Value v = xchartab(eqv)->get(c);
  return fixnump(v) ? xfixnum(v) : c;
}

// casetab.c map_char_table callbacks: call F(c, elt) for every char whose
// own entry in T is a natural number, in increasing order.
template <class F> static void map_case_entries(Value t, F&& f) {
  std::vector<std::pair<int64_t, int64_t>> es;
  xchartab(t)->for_each_run([&](int64_t from, int64_t to, Value v) {
    if (!fixnump(v) || xfixnum(v) < 0) return;
    for (int64_t c = from; c <= to; ++c) es.push_back({c, xfixnum(v)});
  });
  for (auto [c, e] : es) f(c, e);
}
// set_identity then shuffle: TABLE gets one cycle per equivalence class
// induced by SRC.
static Value permutation_of(Value src) {
  Value table = make_char_table(Q<"case-table">, Qnil);
  GcRoot keep(table);
  CharTableObj* t = xchartab(table);
  map_case_entries(src, [&](int64_t c, int64_t) { t->set(c, make_fixnum(c)); });
  map_case_entries(src, [&](int64_t c, int64_t e) {
    Value tem = t->get(e);
    t->set(e, make_fixnum(c));
    t->set(c, tem);
  });
  return table;
}

// casetab.c set_case_table: fill in a missing up, canon or eqv table.
static Value set_case_table(Value table, bool standard) {
  GcRoot keep(table);
  CharTableObj* down = xchartab(table);
  if (down->extras.size() < 3) down->extras.resize(3, Qnil);
  if (nilp(down->extras[0])) down->extras[0] = permutation_of(table);
  if (nilp(down->extras[1])) {
    Value canon = make_char_table(Q<"case-table">, Qnil);
    down->extras[1] = canon;
    CharTableObj* up = xchartab(down->extras[0]);
    // set_canon: canon[c] = down[up[elt]].
    map_case_entries(table, [&](int64_t c, int64_t e) {
      Value u = up->get(e);
      xchartab(canon)->set(c, down->get(fixnump(u) ? xfixnum(u) : e));
    });
  }
  if (nilp(down->extras[2])) down->extras[2] = permutation_of(down->extras[1]);
  // So set_image_of_range_1 can find the EQV table.
  CharTableObj* canon = xchartab(down->extras[1]);
  if (canon->extras.size() < 3) canon->extras.resize(3, Qnil);
  canon->extras[2] = down->extras[2];
  if (standard) std_case = table;
  else current_buffer()->case_table = table;
  return table;
}

// casetab.c init_casetab_once: ASCII only; characters.el fills in the rest.
// buffer.c reset_buffer_local_variables: if the standard case table has
// been altered and invalidated (extra slots cleared), fix up its insides.
void fixup_standard_case_table() {
  if (nilp(std_case)) return;
  CharTableObj* d = xchartab(std_case);
  if (d->extras.size() >= 3 && char_table_p(d->extras[0]) && char_table_p(d->extras[1]) &&
      char_table_p(d->extras[2]))
    return;
  set_case_table(std_case, true);
}

static void build_case_table() {
  put(Q<"case-table">, Q<"char-table-extra-slots">, make_fixnum(3));
  Value down = make_char_table(Q<"case-table">, Qnil);
  std_case = down;
  CharTableObj* d = xchartab(down);
  for (int64_t c = 0; c < 128; ++c) d->set(c, make_fixnum(c >= 'A' && c <= 'Z' ? c + 32 : c));
  d->extras[1] = copy_char_table(down);
  Value up = make_char_table(Q<"case-table">, Qnil);
  d->extras[0] = up;
  for (int64_t c = 0; c < 128; ++c) xchartab(up)->set(c, make_fixnum(c >= 'a' && c <= 'z' ? c - 32 : c));
  Value eqv = make_char_table(Q<"case-table">, Qnil);
  for (int64_t c = 0; c < 128; ++c)
    xchartab(eqv)->set(c, make_fixnum(c >= 'A' && c <= 'Z' ? c + 32 : c >= 'a' && c <= 'z' ? c - 32 : c));
  d->extras[2] = eqv;
  set_case_table(down, true);
}

static bool case_table_p(Value t) {
  if (!char_table_p(t) || !(xchartab(t)->purpose == Q<"case-table">)) return false;
  for (Value e : xchartab(t)->extras)
    if (!nilp(e) && !(char_table_p(e) && xchartab(e)->purpose == Q<"case-table">)) return false;
  return true;
}

// ------------------------------------------------------------ width
int64_t char_width(int64_t c) {
  if (c == '\t') {
    Value tw = find_symbol_value(Q<"tab-width">);
    return fixnump(tw) ? xfixnum(tw) : 8;
  }
  if (c < 0x20 || c == 0x7F) return 2;           // ^X
  if (c < 0x7F) return 1;
  if (c > 0x3FFF7F) return 4;                    // raw byte: \NNN
  Value v = xchartab(width_table)->get(c);
  return fixnump(v) ? xfixnum(v) : 1;
}

// ------------------------------------------------------------ syntax
// Class codes: 0 ws 1 punct 2 word 3 symbol 4 open 5 close 6 quote 7 string
// 8 math 9 escape 10 charquote 11 comment 12 endcomment 13 inherit
// 14 generic-comment 15 generic-string.
static Value syntax_entry(int64_t code, int64_t match) {
  if (match < 0 && code < 16) return syntax_entries[code];
  return cons(make_fixnum(code), match < 0 ? Qnil : make_fixnum(match));
}

static void build_syntax_table() {
  put(Q<"syntax-table">, Q<"char-table-extra-slots">, make_fixnum(1));
  for (int64_t k = 0; k < 16; ++k) syntax_entries[k] = list1(make_fixnum(k));
  std_syntax = make_char_table(Q<"syntax-table">, syntax_entries[2]);
  CharTableObj* st = xchartab(std_syntax);
  each_record('S', [&](int64_t a, int64_t b, int64_t code, int64_t match) {
    if (match < 0) st->set_range(a, b, syntax_entry(code, -1));
    else for (int64_t c = a; c <= b; ++c) st->set(c, syntax_entry(code, match));
  });
  st->set_range(0x3FFF80, 0x3FFFFF, syntax_entries[1]);   // raw bytes: punctuation
  // syntax.c: Fmake_char_table (Qsyntax_table, whitespace); every char's
  // entry is set explicitly, the default slot stays whitespace.
  st->dflt = syntax_entries[0];
}

Value standard_syntax_table() { return std_syntax; }

// The syntax entry of C in the current buffer's syntax table.
Value syntax_entry_of(int64_t c) {
  BufferObj* b = current_buffer();
  Value t = b && char_table_p(b->syntax_table) ? b->syntax_table : std_syntax;
  Value e = xchartab(t)->get(c);
  if (consp(e) && fixnump(XCAR(e)) && (xfixnum(XCAR(e)) & 0xFFFF) == 13)   // inherit
    e = xchartab(std_syntax)->get(c);
  return e;
}

int syntax_class_of(int64_t c) {
  if (nilp(std_syntax)) return c < 128 && ((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9')) ? 2 : 1;
  // ASCII, which nearly all of a file is: its classes in this buffer's table,
  // kept while no char-table is written (a regexp's \\s- asked the table, and
  // its parent's, for every character it passed).
  if (c >= 0 && c < 128) [[likely]] {
    struct Kept {
      int8_t ascii[128];
      Value of = Qnil, of_std = Qnil;
      uint64_t writes = ~uint64_t(0);
      Kept() { staticpro(&of); staticpro(&of_std); }   // rooted: an address is never reused under us
    };
    static Kept k;
    BufferObj* b = current_buffer();
    const Value t = b && char_table_p(b->syntax_table) ? b->syntax_table : std_syntax;
    if (!(k.of == t) || !(k.of_std == std_syntax) || k.writes != char_table_writes) [[unlikely]] {
      for (int i = 0; i < 128; ++i) {
        Value e = syntax_entry_of(i);
        k.ascii[i] = int8_t(!consp(e) || !fixnump(XCAR(e)) ? 2 : int(xfixnum(XCAR(e)) & 0xFFFF) & 127);
      }
      k.of = t, k.of_std = std_syntax, k.writes = char_table_writes;
    }
    return k.ascii[c];
  }
  Value e = syntax_entry_of(c);
  if (!consp(e) || !fixnump(XCAR(e))) return 2;
  return int(xfixnum(XCAR(e)) & 0xFFFF);
}

// ------------------------------------------------------------ categories
// Category table: char-table whose values are 128-bit bool-vectors.
// Extra slot 0: vector of 95 docstrings (categories ' '..'~').
static Value category_table_arg(Value t) {
  if (nilp(t)) {
    Value c = current_buffer() ? current_buffer()->category_table : Qnil;
    return char_table_p(c) ? c : std_category;
  }
  if (!char_table_p(t) || !(xchartab(t)->purpose == Q<"category-table">)) wrong_type(Q<"category-table-p">, t);
  return t;
}

static Value empty_category_set() { return make_bool_vector(128, false); }

static void build_category_table() {
  put(Q<"category-table">, Q<"char-table-extra-slots">, make_fixnum(2));
  std_category = make_char_table(Q<"category-table">, Qnil);
  xchartab(std_category)->extras[0] = make_vector(95, Qnil);
  xchartab(std_category)->dflt = empty_category_set();
}

bool char_has_category(int64_t c, int64_t cat) {
  Value set = xchartab(category_table_arg(Qnil))->get(c);
  return pvecp(set, PVec::BoolVector) && cat >= 0 && cat < 128 && bool_vector_ref(set, cat);
}

static Value case_or_buffer_table(Value t) { return t; }

EL_INIT_PRIO(init_unidata, 25) {
  // Extra-slot counts the C core gives char-table purposes (character.c, disptab.h).
  put(Q<"translation-table">, Q<"char-table-extra-slots">, make_fixnum(2));
  put(Q<"keyboard-translate-table">, Q<"char-table-extra-slots">, make_fixnum(0));
  staticpro(&std_case);
  staticpro(&std_syntax);
  staticpro(&std_category);
  staticpro(&width_table);
  for (Value& v : syntax_entries) staticpro(&v);
  build_case_table();
  build_syntax_table();
  build_category_table();
  width_table = make_char_table(Qnil, Qnil);
  each_record('W', [&](int64_t a, int64_t b, int64_t w, int64_t) { xchartab(width_table)->set_range(a, b, make_fixnum(w)); });
  defvar_lisp("char-width-table", width_table);
  set_default(Q<"char-width-table">, width_table);
  defvar_lisp("ambiguous-width-chars", make_char_table(Qnil, Qnil));
  defvar_lisp("printable-chars", make_char_table(Qnil, Qt));
  {
    // character.c: auto-fill-chars has SPC and newline set.
    Value afc = make_char_table(intern("auto-fill-chars"), Qnil);
    xchartab(afc)->set_range(' ', ' ', Qt);
    xchartab(afc)->set_range('\n', '\n', Qt);
    defvar_lisp("auto-fill-chars", afc);
  }
  defvar_lisp("word-combining-categories", Qnil);
  defvar_lisp("word-separating-categories", Qnil);

  DEFUN("standard-case-table", () -> Value { return std_case; });
  DEFUN("current-case-table", () -> Value {
    Value t = current_buffer()->locals_case_table();
    return char_table_p(t) ? t : std_case;
  });
  DEFUN("case-table-p", (Value t) -> bool { return case_table_p(t); });
  DEFUN("set-case-table", (Value t) -> Value {
    if (!case_table_p(t)) wrong_type(Q<"case-table-p">, t);
    return set_case_table(t, false);
  });
  DEFUN("set-standard-case-table", (Value t) -> Value {
    if (!case_table_p(t)) wrong_type(Q<"case-table-p">, t);
    return set_case_table(t, true);
  });
  DEFUN("char-width", (Char c) -> int64_t { return char_width(c.get()); });
  DEFUN("string-width", (Str s, Opt<Value> from, Opt<Value> to) -> int64_t {
    std::vector<int64_t> cs = string_to_chars(s);
    int64_t n = int64_t(cs.size());
    // fns.c validate_subarray: FROM/TO are fixnums or nil, negative counts
    // from the end, 0 <= FROM <= TO <= SIZE.
    auto idx = [&](Opt<Value>& v, int64_t dflt) -> int64_t {
      if (!v || nilp(*v)) return dflt;
      if (!fixnump(*v)) wrong_type(Qintegerp, *v);
      int64_t k = xfixnum(*v);
      return k < 0 ? k + n : k;
    };
    int64_t a = idx(from, 0), b = idx(to, n);
    if (!(0 <= a && a <= b && b <= n)) args_out_of_range(s.value(), cons(from ? *from : Qnil, to ? *to : Qnil));
    Value tw = find_symbol_value(Q<"tab-width">);
    int64_t tab = fixnump(tw) && xfixnum(tw) > 0 && xfixnum(tw) <= 1000 ? xfixnum(tw) : 8;
    int64_t w = 0;
    for (int64_t i = a; i < b; ++i) w += cs[size_t(i)] == '\t' ? tab : char_width(cs[size_t(i)]);
    return w;
  });

  // syntax tables
  DEFUN("standard-syntax-table", () -> Value { return std_syntax; });
  DEFUN("syntax-table", () -> Value {
    BufferObj* b = current_buffer();
    return char_table_p(b->syntax_table) ? b->syntax_table : std_syntax;
  });
  DEFUN("set-syntax-table", (Value t) -> Value {
    if (!char_table_p(t) || !(xchartab(t)->purpose == Q<"syntax-table">)) wrong_type(Q<"syntax-table-p">, t);
    current_buffer()->syntax_table = t;
    return t;
  });
  DEFUN("syntax-table-p", (Value t) -> bool {
    return char_table_p(t) && xchartab(t)->purpose == Q<"syntax-table">;
  });
  DEFUN("copy-syntax-table", (Opt<Value> table) -> Value {
    extern Value copy_char_table(Value);
    Value src = table ? *table : std_syntax;
    if (!char_table_p(src) || !(xchartab(src)->purpose == Q<"syntax-table">)) wrong_type(Q<"syntax-table-p">, src);
    Value c = copy_char_table(src);
    // syntax.c: only the standard syntax table has a default element;
    // copies inherit from a parent instead (the standard table if none).
    xchartab(c)->dflt = Qnil;
    if (nilp(xchartab(c)->parent)) xchartab(c)->parent = std_syntax;
    return c;
  });
  DEFUN("char-syntax", (Char c) -> int64_t {
    static const char cls[] = " .w_()'\"$\\/<>@!|";
    // syntax.c: in a unibyte buffer, bytes 128..255 mean raw-byte chars.
    int64_t ch = c.get();
    BufferObj* b = current_buffer();
    if (b && !b->multibyte && ch >= 0x80 && ch < 0x100) ch = 0x3FFF00 + ch;
    int k = syntax_class_of(ch);
    return cls[k & 15];
  });
  DEFUN("syntax-class-to-char", (Nat n) -> int64_t {
    static const char cls[] = " .w_()'\"$\\/<>@!|";
    if (n.get() > 15) args_out_of_range(n, make_fixnum(15));
    return cls[n.get()];
  });
  DEFUN("internal--syntax-entry", (Char c) -> Value { return syntax_entry_of(c); });

  // categories
  DEFUN("standard-category-table", () -> Value { return std_category; });
  DEFUN("category-table", () -> Value { return category_table_arg(Qnil); });
  DEFUN("category-table-p", (Value t) -> bool { return char_table_p(t) && xchartab(t)->purpose == Q<"category-table">; });
  DEFUN("set-category-table", (Value t) -> Value {
    current_buffer()->category_table = category_table_arg(t);
    return t;
  });
  DEFUN("make-category-table", () -> Value {
    Value t = make_char_table(Q<"category-table">, Qnil);
    xchartab(t)->extras[0] = make_vector(95, Qnil);
    xchartab(t)->dflt = empty_category_set();
    return t;
  });
  DEFUN("copy-category-table", (Opt<Value> t) -> Value {
    extern Value copy_char_table(Value);
    Value c = copy_char_table(category_table_arg(t.value_or(Qnil)));
    Value docs = xchartab(c)->extras[0];
    if (vectorp(docs)) xchartab(c)->extras[0] = funcall_lisp(Q<"copy-sequence">, {docs});
    return c;
  });
  DEFUN("define-category", (Char cat, Str doc, Opt<Value> table) -> Value {
    Value t = category_table_arg(table.value_or(Qnil));
    if (cat.get() < ' ' || cat.get() > '~') error("Invalid category character");
    Value docs = xchartab(t)->extras[0];
    if (!nilp(xvector(docs)->items()[cat.get() - ' '])) error("Category `%c' is already defined", char(cat.get()));
    xvector(docs)->items()[cat.get() - ' '] = doc;
    return Qnil;
  });
  DEFUN("category-docstring", (Char cat, Opt<Value> table) -> Value {
    Value t = category_table_arg(table.value_or(Qnil));
    if (cat.get() < ' ' || cat.get() > '~') return Qnil;
    return xvector(xchartab(t)->extras[0])->items()[cat.get() - ' '];
  });
  DEFUN("get-unused-category", (Opt<Value> table) -> Value {
    Value t = category_table_arg(table.value_or(Qnil));
    Value docs = xchartab(t)->extras[0];
    for (int64_t i = 0; i < 95; ++i)
      if (nilp(xvector(docs)->items()[i])) return make_fixnum(i + ' ');
    return Qnil;
  });
  DEFUN("modify-category-entry", (Value range, Char cat, Opt<Value> table, Opt<Value> reset) -> Value {
    Value t = category_table_arg(table.value_or(Qnil));
    CharTableObj* ct = xchartab(t);
    int64_t from, to;
    if (consp(range)) { from = as<Character>(XCAR(range)).get(); to = as<Character>(XCDR(range)).get(); }
    else from = to = as<Character>(range).get();
    // category.c: walk the runs, copy each set that lacks/has CATEGORY,
    // and intern it in the table's `equal' hash table (extra slot 1) so
    // equal sets are shared table-wide (hash_get_category_set).
    if (ct->extras.size() < 2) ct->extras.resize(2, Qnil);
    extern Value make_equal_hash_table();
    extern Value hash_table_get(Value h, Value k, Value dflt);
    extern void hash_table_put(Value h, Value k, Value v);
    if (nilp(ct->extras[1])) ct->extras[1] = make_equal_hash_table();
    Value h = ct->extras[1];
    GcRoot kh(h);
    auto intern_set = [&](Value old) {
      Value nv = make_bool_vector(128, false);
      if (pvecp(old, PVec::BoolVector))
        for (int64_t i = 0; i < 128; ++i) bool_vector_set(nv, i, bool_vector_ref(old, i));
      bool_vector_set(nv, cat.get(), !reset);
      Value found = hash_table_get(h, nv, Qunbound);
      if (found == Qunbound) hash_table_put(h, nv, nv);
      else nv = found;
      return nv;
    };
    if (from == to) {   // common case: one character
      Value v = ct->get_own(from);
      Value old = nilp(v) ? ct->dflt : v;
      if (pvecp(old, PVec::BoolVector) && bool_vector_ref(old, cat.get()) == !reset) return Qnil;
      ct->set(from, intern_set(old));
      return Qnil;
    }
    std::vector<std::pair<Value, Value>> memo;   // old set -> new set, this call
    GcVec keep;
    std::vector<std::tuple<int64_t, int64_t, Value>> runs;
    ct->for_each_run_in(from, to, [&](int64_t a, int64_t b, Value v) { runs.push_back({a, b, v}); });
    for (auto& [a, b, v] : runs) {
      Value old = nilp(v) ? ct->dflt : v;
      if (pvecp(old, PVec::BoolVector) && bool_vector_ref(old, cat.get()) == !reset) continue;
      Value nv = Qnil;
      for (auto& [o, n] : memo) if (o == old) { nv = n; break; }
      if (nilp(nv)) {
        nv = intern_set(old);
        if (memo.size() < 64) memo.push_back({old, nv});
        keep.push_back(nv);
      }
      ct->set_range(a, b, nv);
    }
    return Qnil;
  });
  DEFUN("char-category-set", (Char c) -> Value {
    Value s = xchartab(category_table_arg(Qnil))->get(c.get());
    return pvecp(s, PVec::BoolVector) ? s : empty_category_set();
  });
  DEFUN("category-set-mnemonics", (Value set) -> Value {
    std::string out;
    for (int64_t i = ' '; i <= '~'; ++i)
      if (bool_vector_ref(set, i)) out.push_back(char(i));
    return make_string_auto(out);
  });
  DEFUN("make-category-set", (Str cats) -> Value {
    Value s = empty_category_set();
    for (int64_t c : string_to_chars(cats)) if (c >= 0 && c < 128) bool_vector_set(s, c, true);
    return s;
  });
  (void)case_or_buffer_table;
}

}  // namespace el
