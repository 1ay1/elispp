// prims/charset.cpp — charsets: code spaces, offset/map/subset/superset
// methods, unification, map files from etc/charsets (like charset.c).
#include "prims/charset.hpp"
#include "dump/dump.hpp"
#include <cstdio>
#include <fstream>
namespace el { bool read_file(const std::string& path, std::string* out); }   // io/load.cpp
#include <sstream>
#include "core/chars.hpp"
#include "gc/heap.hpp"
#include "prims/defun.hpp"
#include "prims/strings.hpp"

namespace el {

static std::vector<std::unique_ptr<Charset>> charsets;
static std::unordered_map<uint64_t, Charset*> charset_index;   // symbol bits -> charset (aliases too)
static Value charset_priority = Qnil;
static Value charset_non_preferred_head = Qnil;   // charset.c Vcharset_non_preferred_head
Value nconc_append(Value list, Value x);

void mark_charset_roots(Tracer& t) {
  for (auto& c : charsets) {
    t.mark(c->name); t.mark(c->plist); t.mark(c->map_name); t.mark(c->unify_map);
    t.mark(c->subset); t.mark(c->superset);
  }
  t.mark(charset_priority);
  t.mark(charset_non_preferred_head);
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

// ------------------------------------------------------------ code maps
// charset.c load_charset_map: the decoder is filled in definition order
// (a later entry overwrites an index), the encoder keeps the first entry
// for each char. Runs are sorted by start with prefix-max ends, so all
// runs covering a point are found by scanning back until the prefix max
// falls below it.
void CodeMap::finish() {
  if (sorted) return;
  sorted = true;
  std::stable_sort(by_idx.begin(), by_idx.end(), [](const Run& a, const Run& b) { return a.idx_from < b.idx_from; });
  std::stable_sort(by_char.begin(), by_char.end(), [](const Run& a, const Run& b) { return a.char_from < b.char_from; });
  idx_reach.resize(by_idx.size());
  char_reach.resize(by_char.size());
  int64_t m = INT64_MIN;
  for (size_t i = 0; i < by_idx.size(); ++i) idx_reach[i] = m = std::max(m, by_idx[i].idx_to);
  m = INT64_MIN;
  for (size_t i = 0; i < by_char.size(); ++i)
    char_reach[i] = m = std::max(m, by_char[i].char_from + (by_char[i].idx_to - by_char[i].idx_from));
}
int64_t CodeMap::decode(int64_t idx) const {
  size_t i = size_t(std::upper_bound(by_idx.begin(), by_idx.end(), idx,
                                     [](int64_t v, const Run& r) { return v < r.idx_from; }) - by_idx.begin());
  int64_t best = -1, best_order = -1;
  while (i > 0 && idx_reach[i - 1] >= idx) {
    const Run& r = by_idx[--i];
    if (idx <= r.idx_to && r.order > best_order) {
      best_order = r.order;
      best = r.char_from + (idx - r.idx_from);
    }
  }
  return best;
}
int64_t CodeMap::encode(int64_t c) const {
  size_t i = size_t(std::upper_bound(by_char.begin(), by_char.end(), c,
                                     [](int64_t v, const Run& r) { return v < r.char_from; }) - by_char.begin());
  int64_t best = -1, best_order = INT64_MAX;
  while (i > 0 && char_reach[i - 1] >= c) {
    const Run& r = by_char[--i];
    if (c <= r.char_from + (r.idx_to - r.idx_from) && r.order < best_order) {
      best_order = r.order;
      best = r.idx_from + (c - r.char_from);
    }
  }
  return best;
}

// ------------------------------------------------------------ map files
// Format: lines "0xCODE[-0xCODE2] 0xCHAR" ('#' comments). A range maps
// consecutive code *indices* of the charset's code space to consecutive
// chars (charset.c load_charset_map); codes outside the space are skipped.
static bool load_map_file(Charset& cs, Value name, CodeMap& map) {
  if (!stringp(name)) return false;
  std::vector<std::string> dirs;
  for (Value l = find_symbol_value(Q<"charset-map-path">); consp(l); l = XCDR(l))
    if (stringp(XCAR(l))) dirs.push_back(std::string(xstring(XCAR(l))->sv()));
  Value dd = find_symbol_value(Q<"data-directory">);
  if (stringp(dd)) dirs.push_back(std::string(xstring(dd)->sv()) + "charsets");
  std::string base(xstring(name)->sv());
  auto hex = [](const char*& p, const char* e, unsigned long long* out) {
    if (e - p < 3 || p[0] != '0' || (p[1] != 'x' && p[1] != 'X')) return false;
    p += 2;
    unsigned long long v = 0;
    const char* s = p;
    for (; p < e; ++p) {
      char ch = *p;
      int d = ch >= '0' && ch <= '9' ? ch - '0' : ch >= 'a' && ch <= 'f' ? ch - 'a' + 10 : ch >= 'A' && ch <= 'F' ? ch - 'A' + 10 : -1;
      if (d < 0) break;
      v = v * 16 + unsigned(d);
    }
    *out = v;
    return p > s;
  };
  for (auto& d : dirs) {
    std::string text;
    if (!read_file(d + "/" + base + ".map", &text)) continue;
    const char* p = text.data();
    const char* end = p + text.size();
    while (p < end) {
      const char* eol = static_cast<const char*>(std::memchr(p, '\n', size_t(end - p)));
      if (!eol) eol = end;
      const char* q = p;
      p = eol + 1;
      if (q == eol || *q == '#') continue;
      unsigned long long a = 0, b = 0, c = 0;
      if (!hex(q, eol, &a)) continue;
      if (q < eol && *q == '-') {
        ++q;
        if (!hex(q, eol, &b)) continue;
      } else {
        b = a;
      }
      while (q < eol && (*q == ' ' || *q == '\t')) ++q;
      if (!hex(q, eol, &c)) continue;
      if (!cs.in_code_space(int64_t(a)) || !cs.in_code_space(int64_t(b))) continue;
      int64_t ia = cs.code_index(int64_t(a)), ib = cs.code_index(int64_t(b));
      if (ib < ia) continue;
      map.add(ia, ib, int64_t(c));
    }
    map.finish();
    return true;
  }
  return false;
}

static void ensure_map(Charset& cs) {
  if (cs.map_loaded) return;
  cs.map_loaded = true;
  load_map_file(cs, cs.map_name, cs.code_map);
  if (vectorp(cs.map_name)) {
    // :map [CODE CHAR ...]
    Vector* v = xvector(cs.map_name);
    for (uint64_t i = 0; i + 1 < v->size; i += 2)
      if (fixnump(v->items()[i]) && fixnump(v->items()[i + 1]) && cs.in_code_space(xfixnum(v->items()[i]))) {
        int64_t ix = cs.code_index(xfixnum(v->items()[i]));
        cs.code_map.add(ix, ix, xfixnum(v->items()[i + 1]));
      }
    cs.code_map.finish();
  }
}

static void ensure_unify(Charset& cs) {
  if (cs.unify_loaded) return;
  cs.unify_loaded = true;
  if (stringp(cs.unify_map)) load_map_file(cs, cs.unify_map, cs.unify_code_map);
  else if (vectorp(cs.unify_map)) {
    Vector* v = xvector(cs.unify_map);
    for (uint64_t i = 0; i + 1 < v->size; i += 2)
      if (fixnump(v->items()[i]) && fixnump(v->items()[i + 1]) && cs.in_code_space(xfixnum(v->items()[i]))) {
        int64_t ix = cs.code_index(xfixnum(v->items()[i]));
        cs.unify_code_map.add(ix, ix, xfixnum(v->items()[i + 1]));
      }
    cs.unify_code_map.finish();
  }
}

// ------------------------------------------------------------ decode / encode
Value decode_char(Charset& cs, int64_t code) {
  if (!cs.in_code_space(code)) return Qnil;
  switch (cs.method) {
    case CharsetMethod::Offset: {
      if (cs.unified) {
        ensure_unify(cs);
        int64_t ch = cs.unify_code_map.decode(cs.code_index(code));
        if (ch >= 0) return make_fixnum(ch);
      }
      int64_t c = cs.code_offset + cs.code_index(code);
      return c >= 0 && c <= MAX_CHAR ? make_fixnum(c) : Qnil;
    }
    case CharsetMethod::Map: {
      ensure_map(cs);
      int64_t ch = cs.code_map.decode(cs.code_index(code));
      return ch < 0 ? Qnil : make_fixnum(ch);
    }
    case CharsetMethod::Subset: {
      Value l = cs.subset;
      Charset* parent = find_charset(car(l));
      int64_t mn = xfixnum(car(cdr(l))), mx = xfixnum(car(cdr(cdr(l)))), off = xfixnum(car(cdr(cdr(cdr(l)))));
      // charset.c decode_char: CODE - OFFSET is the parent's code, which
      // must be within [MIN, MAX].
      int64_t pcode = code - off;
      if (!parent || pcode < mn || pcode > mx) return Qnil;
      return decode_char(*parent, pcode);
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
        int64_t ix = cs.unify_code_map.encode(c);
        if (ix >= 0) return make_fixnum(cs.index_to_code(ix));
      }
      int64_t idx = c - cs.code_offset;
      if (idx < 0 || idx >= cs.code_count()) return Qnil;
      int64_t code = cs.index_to_code(idx);
      return cs.in_code_space(code) ? make_fixnum(code) : Qnil;
    }
    case CharsetMethod::Map: {
      ensure_map(cs);
      int64_t ix = cs.code_map.encode(c);
      return ix < 0 ? Qnil : make_fixnum(cs.index_to_code(ix));
    }
    case CharsetMethod::Subset: {
      Value l = cs.subset;
      Charset* parent = find_charset(car(l));
      if (!parent) return Qnil;
      Value pc = encode_char(*parent, c);
      if (nilp(pc)) return Qnil;
      int64_t mn = xfixnum(car(cdr(l))), mx = xfixnum(car(cdr(cdr(l)))), off = xfixnum(car(cdr(cdr(cdr(l)))));
      int64_t code = xfixnum(pc);
      // charset.c encode_char: the parent's code plus OFFSET.
      return code >= mn && code <= mx ? make_fixnum(code + off) : Qnil;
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
  // charset.c char_charset over the ordered list: once the non-preferred
  // head is reached, a Unicode char is attributed to `unicode'.
  for (Value l = charset_priority; consp(l); l = XCDR(l)) {
    if (c <= MAX_UNICODE_CHAR && l == charset_non_preferred_head) return Q<"unicode">;
    Charset* cs = find_charset(XCAR(l));
    if (cs && !nilp(encode_char(*cs, c))) return XCAR(l);
  }
  return c <= 0x3FFF7F ? Q<"emacs"> : Q<"eight-bit">;
}
Charset* char_charset_in(int64_t c, Value list, int64_t* code) {
  for (Value l = list; consp(l); l = XCDR(l))
    if (Charset* cs = find_charset(XCAR(l))) {
      Value v = encode_char(*cs, c);
      if (fixnump(v)) {
        if (code) *code = xfixnum(v);
        return cs;
      }
    }
  return nullptr;
}
Value charset_ordered_list() { return charset_priority; }
Charset* charset_from_id(int64_t id) {
  return id >= 0 && id < int64_t(charsets.size()) ? charsets[size_t(id)].get() : nullptr;
}
Charset* iso_charset_table[3][2][128];
Charset* emacs_mule_charset[256];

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
  // charset.c: ISO-2022 and emacs-mule attributes, and the per-dimension
  // ISO_CHARSET_TABLE / emacs_mule_charset lookups.
  cs->iso_final = fixnump(a[4]) ? xfixnum(a[4]) : -1;
  cs->iso_revision = fixnump(a[5]) ? xfixnum(a[5]) : -1;
  cs->emacs_mule_id = fixnump(a[6]) ? xfixnum(a[6]) : -1;
  cs->iso_chars_96 = cs->code_space[1] - cs->code_space[0] + 1 == 96;
  if (cs->iso_final >= 0 && cs->dimension >= 1 && cs->dimension <= 3)
    iso_charset_table[cs->dimension - 1][cs->iso_chars_96][cs->iso_final & 127] = cs;
  if (cs->emacs_mule_id >= 0 && cs->emacs_mule_id < 256) emacs_mule_charset[cs->emacs_mule_id] = cs;
  if (fresh) {
    // charset.c: a new non-supplementary charset goes before the first
    // supplementary one in the ordered list; supplementary ones go last.
    Value cell = list1(name);
    if (cs->supplementary || nilp(charset_priority)) {
      charset_priority = nconc_append(charset_priority, name);
    } else {
      Value prev = Qnil, tail = charset_priority;
      for (; consp(tail); prev = tail, tail = XCDR(tail)) {
        Charset* o = find_charset(XCAR(tail));
        if (o && o->supplementary) break;
      }
      if (nilp(prev)) {
        xcons(cell)->cdr = charset_priority;
        charset_priority = cell;
      } else {
        xcons(cell)->cdr = tail;
        xcons(prev)->cdr = cell;
      }
    }
  }
}

static void builtin(const char* n, int64_t dim, std::initializer_list<int64_t> space, int64_t offset,
                    const char* doc, bool ascii_compat, bool supplementary = false, int64_t max_code = -1,
                    int64_t iso_final = -1, int64_t mule_id = -1) {
  Value name = intern(n);
  Value a[16];
  for (Value& x : a) x = Qnil;
  a[0] = make_fixnum(dim);
  Value cs = make_vector(8, make_fixnum(0));
  int i = 0;
  for (int64_t s : space) xvector(cs)->items()[i++] = make_fixnum(s);
  a[1] = cs;
  a[7] = boolv(ascii_compat);
  a[8] = boolv(supplementary);
  if (max_code >= 0) a[3] = make_fixnum(max_code);
  if (iso_final >= 0) a[4] = make_fixnum(iso_final);
  if (mule_id >= 0) a[6] = make_fixnum(mule_id);
  a[10] = make_fixnum(offset);
  // charset.c define_charset_internal's plist.
  a[15] = list({Q<":name">, name, Q<":dimension">, make_fixnum(dim), Q<":code-space">, cs,
                Q<":iso-final-char">, iso_final >= 0 ? make_fixnum(iso_final) : Qnil,
                Q<":emacs-mule-id">, mule_id >= 0 ? make_fixnum(mule_id) : Qnil,
                Q<":ascii-compatible-p">, boolv(ascii_compat), Q<":code-offset">,
                make_fixnum(offset), Q<":docstring">, make_string_auto(doc), Q<":short-name">,
                make_string_auto(n), Q<":long-name">, make_string_auto(doc)});
  define(name, a);
}

EL_INIT_PRIO(init_charsets, 38) {
  // Snapshot: charsets (in id order), the symbol index (aliases), the
  // iso/emacs-mule tables, priorities. Maps reload lazily on demand.
  register_dump_module({"charsets",
    [](DumpOut& o) {
      o.u64(charsets.size());
      for (auto& c : charsets) {
        o.val(c->name); o.val(c->plist);
        o.i64(c->id); o.i64(c->dimension);
        for (int64_t x : c->code_space) o.i64(x);
        o.i64(c->min_code); o.i64(c->max_code); o.i64(c->code_offset);
        o.u8(uint8_t(c->ascii_compatible | c->supplementary << 1 | c->unified << 2 | c->iso_chars_96 << 3));
        o.i64(c->iso_final); o.i64(c->iso_revision); o.i64(c->emacs_mule_id);
        o.u8(uint8_t(c->method));
        o.val(c->map_name); o.val(c->unify_map); o.val(c->subset); o.val(c->superset);
      }
      std::vector<std::pair<Value, size_t>> idx;
      for (auto& [bits, cs] : charset_index)
        for (size_t i = 0; i < charsets.size(); ++i)
          if (charsets[i].get() == cs) idx.push_back({Value{bits}, i});
      o.u64(idx.size());
      for (auto& [sym, i] : idx) { o.val(sym); o.u64(i); }
      o.val(charset_priority);
      o.val(charset_non_preferred_head);
    },
    [](DumpIn& in) {
      charsets.clear();
      charset_index.clear();
      std::memset(iso_charset_table, 0, sizeof iso_charset_table);
      std::memset(emacs_mule_charset, 0, sizeof emacs_mule_charset);
      uint64_t n = in.u64();
      for (uint64_t i = 0; i < n && !in.bad; ++i) {
        auto c = std::make_unique<Charset>();
        c->name = in.val(); c->plist = in.val();
        c->id = in.i64(); c->dimension = in.i64();
        for (int64_t& x : c->code_space) x = in.i64();
        c->min_code = in.i64(); c->max_code = in.i64(); c->code_offset = in.i64();
        uint8_t fl = in.u8();
        c->ascii_compatible = fl & 1; c->supplementary = fl & 2; c->unified = fl & 4; c->iso_chars_96 = fl & 8;
        c->iso_final = in.i64(); c->iso_revision = in.i64(); c->emacs_mule_id = in.i64();
        c->method = CharsetMethod(in.u8());
        c->map_name = in.val(); c->unify_map = in.val(); c->subset = in.val(); c->superset = in.val();
        Charset* cs = c.get();
        charsets.push_back(std::move(c));
        if (cs->iso_final >= 0 && cs->dimension >= 1 && cs->dimension <= 3)
          iso_charset_table[cs->dimension - 1][cs->iso_chars_96][cs->iso_final & 127] = cs;
        if (cs->emacs_mule_id >= 0 && cs->emacs_mule_id < 256) emacs_mule_charset[cs->emacs_mule_id] = cs;
      }
      uint64_t ni = in.u64();
      for (uint64_t i = 0; i < ni && !in.bad; ++i) {
        Value sym = in.val();
        uint64_t k = in.u64();
        if (k < charsets.size()) charset_index[sym.bits] = charsets[k].get();
      }
      charset_priority = in.val();
      charset_non_preferred_head = in.val();
    }});
  staticpro(&charset_priority);
  defvar_lisp("charset-list", Qnil);
  defvar_lisp("charset-map-path", Qnil);
  defvar_lisp("inhibit-load-charset-map", Qnil);
  defvar_lisp("current-iso639-language", Qnil);
  defvar_lisp("emacs-mule-charset-table", make_vector(256, Qnil));
  builtin("ascii", 1, {0, 127}, 0, "ASCII (ISO646 IRV)", true, false, -1, 'B', 0);
  builtin("iso-8859-1", 1, {0, 255}, 0, "Latin-1 (ISO/IEC 8859-1)", true);
  builtin("unicode", 3, {0, 255, 0, 255, 0, 16}, 0, "Unicode (ISO10646)", true, false, 0x10FFFF);
  // charset.c syms_of_charset: emacs and eight-bit are supplementary;
  // eight-bit's code 128 is char MAX_5_BYTE_CHAR + 1.
  builtin("emacs", 3, {0, 255, 0, 255, 0, 63}, 0, "Full Emacs character set", true, true, 0x3FFF7F);
  builtin("eight-bit", 1, {128, 255}, 0x3FFF80, "Raw bytes 128-255", false, true);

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
    if (highest && !nilp(*highest)) return car(charset_priority);
    return funcall_lisp(Q<"copy-sequence">, {charset_priority});
  });
  DEFUN("set-charset-priority", (Rest cs) -> Value {
    // charset.c Fset_charset_priority: the given charsets move to the
    // front in order; the remainder is the non-preferred head.
    Value old_list = funcall_lisp(Q<"copy-sequence">, {charset_priority});
    Value new_head = Qnil;
    GcRoot k1(old_list), k2(new_head);
    for (int64_t i = 0; i < cs.n; ++i) {
      Charset& c = check_charset(cs[i]);
      if (!nilp(memq_value(c.name, old_list))) {
        old_list = funcall_lisp(Q<"delq">, {c.name, old_list});
        new_head = cons(c.name, new_head);
      }
    }
    charset_non_preferred_head = old_list;
    charset_priority = funcall_lisp(Q<"nconc">, {nreverse_list(new_head), old_list});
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
    Charset& s = check_charset(cs);
    // charset.c: cons_to_unsigned (CODE, UINT_MAX) — an integer, an
    // integral float or (HIGH . LOW16) / (HIGH MID24 . LOW16).
    auto bad = [] { error("Not an in-range integer, integral float, or cons of integers"); };
    uint64_t v = 0;
    if (floatp(code)) {
      double d = xfloat(code);
      if (!(d >= 0 && d < 4294967296.0) || double(uint64_t(d)) != d) bad();
      v = uint64_t(d);
    } else {
      Value hi = consp(code) ? XCAR(code) : code;
      if (!fixnump(hi) || xfixnum(hi) < 0) bad();
      v = uint64_t(xfixnum(hi));
      if (consp(code)) {
        Value rest = XCDR(code);
        if (consp(rest) && fixnump(XCAR(rest)) && fixnump(XCDR(rest)) && xfixnum(XCAR(rest)) >= 0 &&
            xfixnum(XCAR(rest)) < (1 << 24) && xfixnum(XCDR(rest)) >= 0 && xfixnum(XCDR(rest)) < (1 << 16)) {
          v = v << 40 | uint64_t(xfixnum(XCAR(rest))) << 16 | uint64_t(xfixnum(XCDR(rest)));
        } else {
          if (consp(rest)) rest = XCAR(rest);
          if (!fixnump(rest) || xfixnum(rest) < 0 || xfixnum(rest) >= (1 << 16)) bad();
          v = v << 16 | uint64_t(xfixnum(rest));
        }
      }
    }
    if (v > 0xFFFFFFFFu) bad();
    return decode_char(s, int64_t(v));
  });
  DEFUN("make-char", (Value cs, Opt<Value> c1, Opt<Value> c2, Opt<Value> c3, Opt<Value> c4) -> Value {
    Charset& s = check_charset(cs);
    int64_t code = 0;
    Value bytes[4] = {c1.value_or(Qnil), c2.value_or(Qnil), c3.value_or(Qnil), c4.value_or(Qnil)};
    for (int64_t d = 0; d < s.dimension; ++d) {
      int64_t b = fixnump(bytes[d]) ? xfixnum(bytes[d]) : s.code_space[2 * (s.dimension - 1 - d)];
      code = (code << 8) | b;
    }
    if (s.iso_final >= 0) code &= 0x7F7F7F7F;   // charset.c Fmake_char: an ISO charset's codes may come with the 8th bit set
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
    if (s.method == CharsetMethod::Offset) {
      bool partial = lo > s.min_code || hi < s.max_code;
      if (s.unified) {
        // charset.c: map the deunifier table (the unify map's Unicode chars)
        // through one reused range cons, as map_char_table_for_charset does,
        // then report the whole upper offset range below.
        ensure_unify(s);
        std::vector<int64_t> uni;
        for (const CodeMap::Run& r : s.unify_code_map.by_char)
          for (int64_t k = 0; k <= r.idx_to - r.idx_from; ++k) {
            int64_t code = s.index_to_code(r.idx_from + k);
            if (partial && (code < lo || code > hi)) continue;
            uni.push_back(r.char_from + k);
          }
        std::sort(uni.begin(), uni.end());
        uni.erase(std::unique(uni.begin(), uni.end()), uni.end());
        Value range = cons(Qnil, Qnil);
        GcRoot keep(range);
        for (size_t i = 0; i < uni.size();) {
          size_t j = i;
          while (j + 1 < uni.size() && uni[j + 1] == uni[j] + 1) ++j;
          xcons(range)->car = make_fixnum(uni[i]);
          xcons(range)->cdr = make_fixnum(uni[j]);
          funcall_lisp(fn, {range, arg.value_or(Qnil)});
          xcons(range)->car = Qnil;
          i = j + 1;
        }
      }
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
      c->code_map.clear(); c->unify_code_map.clear();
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
