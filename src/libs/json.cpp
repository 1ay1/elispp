// libs/json.cpp — json.c: json-serialize, json-insert, json-parse-string,
// json-parse-buffer.  A hand-written byte-level parser/serializer mirroring
// Emacs 30's json.c semantics (error symbols, error data (LINE nil POS),
// depth limits, keyword arguments).
#include <cerrno>
#include <cmath>
#include <cstring>
#include <string>
#include "core/bignum.hpp"
#include "core/chars.hpp"
#include "editor/buffer.hpp"
#include "gc/heap.hpp"
#include "io/print.hpp"
#include "prims/defun.hpp"

namespace el {

Value make_equal_hash_table();
void hash_table_put(Value h, Value k, Value v);
void hash_table_each(Value hv, void (*fn)(void*, Value, Value), void* ctx);

namespace {

enum class ObjType { Hash, Alist, Plist };
enum class ArrType { Array, List };
struct Conf {
  ObjType obj = ObjType::Hash;
  ArrType arr = ArrType::Array;
  Value null_obj = Q<":null">, false_obj = Q<":false">;
};

[[noreturn]] void wrong_choice(Value choices, Value v) {
  std::string m = "One of ";
  int n = 0;
  for (Value l = choices; consp(l); l = XCDR(l)) ++n;
  int i = 0;
  for (Value l = choices; consp(l); l = XCDR(l), ++i) {
    if (i) m += (i == n - 1) ? " or " : ", ";
    m += std::string(symbol_name(XCAR(l)));
  }
  m += " should be specified";
  xsignal2(Qerror, make_string_auto(m), v);
}

void parse_args(const Value* a, int64_t n, Conf& c, bool obj_types) {
  if (n % 2) {
    Value l = Qnil;
    for (int64_t i = n; i > 0; --i) l = cons(a[i - 1], l);
    wrong_type(Qplistp, l);
  }
  for (int64_t i = n; i > 0; i -= 2) {
    Value k = a[i - 2], v = a[i - 1];
    if (obj_types && k == Q<":object-type">) {
      if (v == Q<"hash-table">) c.obj = ObjType::Hash;
      else if (v == Q<"alist">) c.obj = ObjType::Alist;
      else if (v == Q<"plist">) c.obj = ObjType::Plist;
      else wrong_choice(list3(Q<"hash-table">, Q<"alist">, Q<"plist">), v);
    } else if (obj_types && k == Q<":array-type">) {
      if (v == Q<"array">) c.arr = ArrType::Array;
      else if (v == Q<"list">) c.arr = ArrType::List;
      else wrong_choice(list2(Q<"array">, Q<"list">), v);
    } else if (k == Q<":null-object">) c.null_obj = v;
    else if (k == Q<":false-object">) c.false_obj = v;
    else if (obj_types)
      wrong_choice(list({Q<":object-type">, Q<":array-type">, Q<":null-object">, Q<":false-object">}), v);
    else
      wrong_choice(list2(Q<":null-object">, Q<":false-object">), v);
  }
}

// 1 for printable ASCII + DEL except " and backslash.
constexpr bool plain(unsigned char c) { return c >= 0x20 && c < 0x80 && c != '"' && c != '\\'; }
struct PlainTab {
  bool t[256];
  constexpr PlainTab() : t{} { for (int i = 0; i < 256; ++i) t[i] = plain(uint8_t(i)); }
};
constexpr PlainTab kPlain;

// ------------------------------------------------------------ serializer
struct Out {
  std::string buf;
  int64_t chars_delta = 0;
  int depth = 50;
  Conf conf;

  [[noreturn]] void not_unicode(Value s) { wrong_type(Q<"json-value-p">, s); }

  void string(Value s, int skip = 0) {
    String* st = xstring(s);
    const uint8_t* p = st->data + skip;
    const uint8_t* end = st->data + st->nbytes();
    buf.reserve(buf.size() + size_t(end - p) + 2);
    buf += '"';
    static const char hex[] = "0123456789ABCDEF";
    while (p < end) {
      const uint8_t* run = p;
      while (p < end && kPlain.t[*p]) ++p;
      if (p > run) { buf.append(reinterpret_cast<const char*>(run), size_t(p - run)); continue; }
      uint8_t c = *p;
      if (c > 0x7f) {
        if (!st->multibyte()) not_unicode(s);
        int n;
        if (c <= 0xc1) not_unicode(s);
        if (c <= 0xdf) n = 2;
        else if (c <= 0xef) {
          int v = ((c & 0x0f) << 12) + ((p[1] & 0x3f) << 6) + (p[2] & 0x3f);
          if (v >= 0xd800 && v <= 0xdfff) not_unicode(s);
          n = 3;
        } else if (c <= 0xf7) {
          int v = ((c & 7) << 18) + ((p[1] & 0x3f) << 12) + ((p[2] & 0x3f) << 6) + (p[3] & 0x3f);
          if (v > 0x10ffff) not_unicode(s);
          n = 4;
        } else not_unicode(s);
        buf.append(reinterpret_cast<const char*>(p), size_t(n));
        chars_delta += n - 1;
        p += n;
      } else {
        buf += '\\';
        switch (c) {
          case '"': case '\\': buf += char(c); break;
          case '\b': buf += 'b'; break;
          case '\t': buf += 't'; break;
          case '\n': buf += 'n'; break;
          case '\f': buf += 'f'; break;
          case '\r': buf += 'r'; break;
          default: buf += "u00"; buf += hex[c >> 4]; buf += hex[c & 15];
        }
        ++p;
      }
    }
    buf += '"';
  }

  void nest() { if (--depth < 0) error("Maximum JSON serialization depth exceeded"); }

  void object_cons(Value obj) {
    nest();
    buf += '{';
    bool is_alist = consp(XCAR(obj));
    bool first = true;
    std::vector<Value> seen;   // symbol identity set (small objects: linear scan)
    Value slow = obj;
    int64_t steps = 0;
    Value tail = obj;
    for (; consp(tail); tail = XCDR(tail)) {
      Value key, value;
      if (is_alist) {
        Value pair = XCAR(tail);
        if (!consp(pair)) wrong_type(Qconsp, pair);
        key = XCAR(pair);
        value = XCDR(pair);
      } else {
        key = XCAR(tail);
        tail = XCDR(tail);
        if (!consp(tail)) wrong_type(Qconsp, tail);
        value = XCAR(tail);
      }
      if (!symbolp(key)) wrong_type(Qsymbolp, key);
      bool dup = false;
      for (Value s : seen) if (s == key) { dup = true; break; }
      if (!dup) {
        seen.push_back(key);
        if (!first) buf += ',';
        first = false;
        Value name = xsymbol(key)->name;
        std::string_view sv = xstring(name)->sv();
        int skip = !is_alist && sv.size() > 1 && sv[0] == ':' ? 1 : 0;
        string(name, skip);
        buf += ':';
        something(value);
      }
      // Circularity check (Brent-style, like FOR_EACH_TAIL).
      if (++steps % 2 == 0) {
        slow = XCDR(slow);
        if (!is_alist && consp(slow)) slow = XCDR(slow);
        if (slow == XCDR(tail)) xsignal1(Qcircular_list, obj);
      }
    }
    if (!nilp(tail)) wrong_type(Qlistp, obj);
    buf += '}';
    ++depth;
  }

  void something(Value obj) {
    if (obj == conf.null_obj) buf += "null";
    else if (obj == conf.false_obj) buf += "false";
    else if (obj == Qt) buf += "true";
    else if (nilp(obj)) buf += "{}";
    else if (fixnump(obj)) {
      char tmp[24];
      int n = snprintf(tmp, sizeof tmp, "%lld", static_cast<long long>(xfixnum(obj)));
      buf.append(tmp, size_t(n));
    } else if (stringp(obj)) string(obj);
    else if (consp(obj)) object_cons(obj);
    else if (floatp(obj)) {
      double x = xfloat(obj);
      if (!std::isfinite(x)) xsignal2(Qerror, make_string_auto("JSON does not allow Inf or NaN"), obj);
      buf += float_to_string(x);
    } else if (hashtablep(obj)) {
      nest();
      buf += '{';
      struct Ctx { Out* o; bool first; } ctx{this, true};
      hash_table_each(obj, [](void* c, Value k, Value v) {
        Ctx* x = static_cast<Ctx*>(c);
        if (!x->first) x->o->buf += ',';
        x->first = false;
        if (!stringp(k)) wrong_type(Qstringp, k);
        x->o->string(k);
        x->o->buf += ':';
        x->o->something(v);
      }, &ctx);
      buf += '}';
      ++depth;
    } else if (vectorp(obj)) {
      nest();
      buf += '[';
      Vector* v = xvector(obj);
      for (int64_t i = 0; i < int64_t(v->size); ++i) {
        if (i) buf += ',';
        something(v->items()[i]);
      }
      buf += ']';
      ++depth;
    } else if (bignump(obj)) buf += bignum_to_string(obj, 10);
    else wrong_type(Q<"json-value-p">, obj);
  }
};

void serialize(Out& o, Rest r) {
  parse_args(r.p + 1, r.n - 1, o.conf, false);
  size_t spec = specpdl_depth();
  if (!nilp(find_symbol_value(Qfloat_output_format))) specbind(Qfloat_output_format, Qnil);
  o.something(r[0]);
  unbind_to(spec);
}

// ------------------------------------------------------------ parser
struct Parser {
  const uint8_t *begin, *cur, *end;
  int depth = 10000;
  Conf conf;
  std::string ws;   // byte workspace
  Value src;        // string being parsed (for positions) or nil (buffer)
  bool src_multibyte = true;
  int64_t pos_base = 0;   // added to computed position (buffer: 0, relative to point)

  [[noreturn]] void fail(Value err) {
    int64_t byte = cur - begin;
    int64_t pos = 0, nl = 0;
    for (const uint8_t* p = begin; p < cur; ++p) {
      if (!src_multibyte || (*p & 0xc0) != 0x80) ++pos;
      nl += *p == '\n';
    }
    (void)byte;
    xsignal3(err, make_integer(nl + 1), Qnil, make_integer(pos + pos_base));
  }

  int get() {
    if (cur < end) return *cur++;
    fail(Q<"json-end-of-file">);
  }
  int get_if() { return cur < end ? *cur++ : -1; }
  static bool white(int c) { return c == ' ' || c == '\t' || c == '\n' || c == '\r'; }
  int skip_ws() {
    for (;;) { int c = get(); if (!white(c)) return c; }
  }
  int skip_ws_if() {
    for (;;) { int c = get_if(); if (c < 0 || !white(c)) return c; }
  }
  static int hexv(int c) {
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'A' && c <= 'F') return c - 'A' + 10;
    if (c >= 'a' && c <= 'f') return c - 'a' + 10;
    return -1;
  }
  int unicode() {
    int v = 0;
    for (int i = 0; i < 4; ++i) {
      int h = hexv(get());
      if (h < 0) fail(Q<"json-escape-sequence-error">);
      v = v << 4 | h;
    }
    return v;
  }
  void put_utf8(int num) {
    if (num < 0x80) ws += char(num);
    else if (num < 0x800) { ws += char(0xc0 | num >> 6); ws += char(0x80 | (num & 0x3f)); }
    else if (num < 0x10000) {
      ws += char(0xe0 | num >> 12); ws += char(0x80 | ((num >> 6) & 0x3f)); ws += char(0x80 | (num & 0x3f));
    } else {
      ws += char(0xf0 | num >> 18); ws += char(0x80 | ((num >> 12) & 0x3f));
      ws += char(0x80 | ((num >> 6) & 0x3f)); ws += char(0x80 | (num & 0x3f));
    }
  }

  // Reads a string after the opening quote into ws.  Returns whether any
  // non-ASCII byte was seen.
  bool read_string() {
    ws.clear();
    bool nonascii = false;
    for (;;) {
      const uint8_t* run = cur;
      while (cur < end && kPlain.t[*cur]) ++cur;
      if (cur > run) ws.append(reinterpret_cast<const char*>(run), size_t(cur - run));
      int c = get();
      if (c == '"') return nonascii;
      if (c & 0x80) {
        nonascii = true;
        const uint8_t* start = cur - 1;
        int c1 = get();
        if ((c1 & 0xc0) != 0x80 || c <= 0xc1) fail(Q<"json-utf8-decode-error">);
        if (c <= 0xdf) {
        } else if (c <= 0xef) {
          int c2 = get();
          if ((c2 & 0xc0) != 0x80) fail(Q<"json-utf8-decode-error">);
          int v = ((c & 0x0f) << 12) + ((c1 & 0x3f) << 6) + (c2 & 0x3f);
          if (v < 0x800 || (v >= 0xd800 && v <= 0xdfff)) fail(Q<"json-utf8-decode-error">);
        } else if (c <= 0xf7) {
          int c2 = get(), c3 = get();
          if ((c2 & 0xc0) != 0x80 || (c3 & 0xc0) != 0x80) fail(Q<"json-utf8-decode-error">);
          int v = ((c & 7) << 18) + ((c1 & 0x3f) << 12) + ((c2 & 0x3f) << 6) + (c3 & 0x3f);
          if (v < 0x10000 || v > 0x10ffff) fail(Q<"json-utf8-decode-error">);
        } else fail(Q<"json-utf8-decode-error">);
        ws.append(reinterpret_cast<const char*>(start), size_t(cur - start));
        continue;
      }
      if (c == '\\') {
        c = get();
        switch (c) {
          case '"': case '\\': case '/': ws += char(c); break;
          case 'b': ws += '\b'; break;
          case 'f': ws += '\f'; break;
          case 'n': ws += '\n'; break;
          case 'r': ws += '\r'; break;
          case 't': ws += '\t'; break;
          case 'u': {
            int num = unicode();
            if (num >= 0xd800 && num < 0xdc00) {
              if (get() != '\\') fail(Q<"json-invalid-surrogate-error">);
              if (get() != 'u') fail(Q<"json-invalid-surrogate-error">);
              int n2 = unicode();
              if (n2 < 0xdc00 || n2 >= 0xe000) fail(Q<"json-invalid-surrogate-error">);
              num = 0x10000 + ((num - 0xd800) << 10 | (n2 - 0xdc00));
            } else if (num >= 0xdc00 && num < 0xe000) fail(Q<"json-invalid-surrogate-error">);
            if (num >= 0x80) nonascii = true;
            put_utf8(num);
            break;
          }
          default: fail(Q<"json-escape-sequence-error">);
        }
        continue;
      }
      fail(Q<"json-parse-error">);
    }
  }

  Value string_value() {
    bool na = read_string();
    return make_string(ws, na);
  }

  Value number(int c) {
    const uint8_t* start = cur - 1;
    bool neg = c == '-';
    if (neg) c = get();
    if (c < '0' || c > '9') fail(Q<"json-parse-error">);
    bool is_float = false;
    if (c != '0') {
      while (cur < end && *cur >= '0' && *cur <= '9') ++cur;
    }
    if (cur < end && *cur == '.') {
      is_float = true;
      ++cur;
      c = get();
      if (c < '0' || c > '9') fail(Q<"json-parse-error">);
      while (cur < end && *cur >= '0' && *cur <= '9') ++cur;
    }
    if (cur < end && (*cur == 'e' || *cur == 'E')) {
      is_float = true;
      ++cur;
      c = get();
      if (c == '-' || c == '+') c = get();
      if (c < '0' || c > '9') fail(Q<"json-parse-error">);
      while (cur < end && *cur >= '0' && *cur <= '9') ++cur;
    }
    std::string s(reinterpret_cast<const char*>(start), size_t(cur - start));
    if (is_float) {
      errno = 0;
      double v = strtod(s.c_str(), nullptr);
      if (errno && (v == HUGE_VAL || v == -HUGE_VAL)) fail(Q<"json-number-out-of-range">);
      return make_float(v);
    }
    size_t nd = s.size() - neg;
    if (nd <= 18) return make_integer(strtoll(s.c_str(), nullptr, 10));
    mpz_t z;
    mpz_init_set_str(z, s.c_str(), 10);
    Value r = make_bignum_from_mpz(z);
    mpz_clear(z);
    return r;
  }

  Value array() {
    if (--depth < 0) fail(Q<"json-object-too-deep">);
    GcVec elems;
    Value result = Qnil, last = Qnil;
    GcRoot rr(Qnil);
    int c = skip_ws();
    if (c != ']') {
      for (;;) {
        Value e = value(c);
        if (conf.arr == ArrType::Array) elems.push_back(e);
        else {
          Value nc = cons(e, Qnil);
          if (nilp(last)) rr.v = result = nc; else xcons(last)->cdr = nc;
          last = nc;
        }
        c = skip_ws();
        if (c == ']') break;
        if (c != ',') fail(Q<"json-parse-error">);
        c = skip_ws();
      }
    }
    ++depth;
    if (conf.arr == ArrType::List) return result;
    Value v = make_vector(int64_t(elems.size()), Qnil);
    for (size_t i = 0; i < elems.size(); ++i) xvector(v)->items()[i] = elems[i];
    return v;
  }

  Value key_symbol(bool colon) {
    bool na = read_string();
    if (colon) ws.insert(ws.begin(), ':');
    (void)na;
    return intern(ws);
  }

  Value object() {
    if (--depth < 0) fail(Q<"json-object-too-deep">);
    GcRoot res(conf.obj == ObjType::Hash ? make_equal_hash_table() : Qnil);
    Value last = Qnil;
    auto append = [&](Value x) {
      Value nc = cons(x, Qnil);
      if (nilp(last)) res.v = nc; else xcons(last)->cdr = nc;
      last = nc;
    };
    int c = skip_ws();
    if (c != '}') {
      for (;;) {
        if (c != '"') fail(Q<"json-parse-error">);
        switch (conf.obj) {
          case ObjType::Hash: {
            GcRoot k(string_value());
            Value v = member_value();
            hash_table_put(res.v, k.v, v);
            break;
          }
          case ObjType::Alist: {
            GcRoot k(key_symbol(false));
            Value v = member_value();
            append(cons(k.v, v));
            break;
          }
          case ObjType::Plist: {
            GcRoot k(key_symbol(true));
            Value v = member_value();
            append(k.v);
            append(v);
            break;
          }
        }
        c = skip_ws();
        if (c == '}') break;
        if (c != ',') fail(Q<"json-parse-error">);
        c = skip_ws();
      }
    }
    ++depth;
    return res.v;
  }

  Value member_value() {
    if (skip_ws() != ':') fail(Q<"json-parse-error">);
    return value(skip_ws());
  }

  static bool token_char(int c) {
    return (c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') || c == '-';
  }
  bool word(const char* rest) {
    for (const char* p = rest; *p; ++p)
      if (get_if() != *p) return false;
    int c2 = get_if();
    if (token_char(c2)) return false;
    if (c2 >= 0) --cur;
    return true;
  }

  Value value(int c) {
    switch (c) {
      case '{': return object();
      case '[': return array();
      case '"': return string_value();
      case '0': case '1': case '2': case '3': case '4': case '5': case '6': case '7': case '8': case '9':
      case '-': return number(c);
      case 't': if (word("rue")) return Qt; break;
      case 'f': if (word("alse")) return conf.false_obj; break;
      case 'n': if (word("ull")) return conf.null_obj; break;
    }
    fail(Q<"json-parse-error">);
  }
};

}  // namespace

EL_INIT(init_json) {
  DEFUN("json-serialize", (Rest r) -> Value {
    if (r.n < 1) xsignal2(Qwrong_number_of_arguments, Q<"json-serialize">, make_fixnum(r.n));
    Out o;
    serialize(o, r);
    return make_unibyte_string(o.buf);
  });
  DEFUN("json-insert", (Rest r) -> Value {
    if (r.n < 1) xsignal2(Qwrong_number_of_arguments, Q<"json-insert">, make_fixnum(r.n));
    Out o;
    serialize(o, r);
    if (o.buf.empty()) return Qnil;
    funcall_lisp(Q<"insert">, {make_string(o.buf, current_buffer()->multibyte && o.chars_delta != 0)});
    return Qnil;
  });
  DEFUN("json-parse-string", (Rest r) -> Value {
    if (r.n < 1) xsignal2(Qwrong_number_of_arguments, Q<"json-parse-string">, make_fixnum(r.n));
    Value s = r[0];
    if (!stringp(s)) wrong_type(Qstringp, s);
    Parser p;
    parse_args(r.p + 1, r.n - 1, p.conf, true);
    String* st = xstring(s);
    p.begin = p.cur = st->data;
    p.end = st->data + st->nbytes();
    p.src = s;
    p.src_multibyte = st->multibyte();
    GcRoot keep(s);
    Value v = p.value(p.skip_ws());
    if (p.skip_ws_if() >= 0) p.fail(Q<"json-trailing-content">);
    return v;
  });
  DEFUN("json-parse-buffer", (Rest r) -> Value {
    Parser p;
    parse_args(r.p, r.n, p.conf, true);
    BufferObj* b = current_buffer();
    std::string text;
    text.reserve(size_t(b->zv - b->pt));
    for (int64_t i = b->pt - 1; i < b->zv - 1; ++i) {
      char32_t c = b->text[size_t(i)];
      // (Unibyte buffers holding chars >= 0x100 — set-buffer-multibyte not
      // converting — are treated as their UTF-8 bytes.)
      if (c < 0x80 || (!b->multibyte && c < 0x100)) text += char(c);
      else if (char_byte8_p(c)) text += char(char_to_byte8(c));
      else append_char(text, c);
    }
    p.begin = p.cur = reinterpret_cast<const uint8_t*>(text.data());
    p.end = p.begin + text.size();
    p.src = Qnil;
    p.src_multibyte = b->multibyte;
    Value v = p.value(p.skip_ws());
    int64_t consumed = 0;
    for (const uint8_t* q = p.begin; q < p.cur; ++q)
      if (!b->multibyte || (*q & 0xc0) != 0x80) ++consumed;
    b->pt += consumed;
    return v;
  });
}

}  // namespace el
