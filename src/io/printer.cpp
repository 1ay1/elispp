// io/printer.cpp — print.c's print_object: the object printer proper.
//
// A port of GNU Emacs's print.c printing rules: print-circle numbering with
// print-number-table/print-continuous-numbering, print-level/print-length,
// all print-escape-* variables, print-integers-as-characters,
// print-charset-text-property pruning, print-unreadable-function, symbols
// with position, hash tables, records, char-tables (including the exact
// #^[...] / #^^[...] layout), bool-vectors and closures.
//
// Output goes into a std::string holding Emacs-internal multibyte text
// (raw bytes in their two-byte C0/C1 form), which print.cpp hands to the
// destination.
#include <charconv>
#include <cstdio>
#include <string>
#include <unordered_map>
#include <vector>
#include "compiler/compiler.hpp"
#include "core/bignum.hpp"
#include "core/chars.hpp"
#include "editor/buffer.hpp"
#include "io/print.hpp"
#include "libs/libobj.hpp"
#include "prims/chartab.hpp"
#include "prims/defun.hpp"
#include "prims/strings.hpp"

namespace el {

Value parse_number(std::string_view s, int base, bool lax);   // reader.cpp
std::string float_to_string(double d);                        // print.cpp
std::string buffer_print_name(Value b);
std::string marker_print_desc(Value m);
std::string overlay_print_desc(Value o);
std::string frame_print_desc(Value f);
std::string window_print_desc(Value w);
std::string process_print_desc(Value p);
Value process_name_value(Value p);
std::string window_config_print_desc(Value c);
bool bool_vector_p(Value v);
int64_t bool_vector_size(Value v);
bool bool_vector_ref(Value v, int64_t i);
void hash_table_each(Value hv, void (*fn)(void*, Value, Value), void* ctx);
Value hash_table_test_name(Value h);
Value hash_table_weakness_of(Value h);
int64_t hash_table_count_of(Value h);
Value obarray_count(Value ob);
Value make_eq_hash_table();
Value hash_table_get(Value h, Value k, Value dflt);
void hash_table_put(Value h, Value k, Value v);
void hash_table_remove(Value h, Value k);

Value current_buffer_value();
void set_current_buffer_internal(Value b);
bool symbol_with_pos_p(Value v);
Value symbol_with_pos_sym(Value v);
Value symbol_with_pos_pos(Value v);

// State that print.c keeps in file-scope statics.
static int64_t print_number_index = 0;

static bool truthy(Value v) { return !nilp(v) && !(v == Qunbound); }
static Value sv(Value sym) {
  Value v = find_symbol_value(sym);
  return v == Qunbound ? Qnil : v;
}

namespace {

struct Printer {
  std::string& out;
  bool escapeflag;
  int64_t depth = 0;                 // print_depth
  std::vector<Value> being;          // being_printed (no print-circle)
  Value number_table = Qnil;         // Vprint_number_table during this print
  bool circle, gensym, quoted, escape_newlines, escape_control, escape_nonascii, escape_multibyte;
  bool ints_as_chars, symbols_bare, charset_prop_nil;
  Value plength, plevel, unreadable_fn;
  bool to_multibyte_buffer;          // destination is a multibyte buffer (print_prepare)
  bool in_char_table = false;
  int64_t new_backquote_output = 0;   // print.c: reset per print()
  Value callback_buffer = Qnil;

  void str(std::string_view s) { out.append(s); }
  void ch(int64_t c) { append_char(out, c); }

  // ---------------------------------------------------------------- print-circle
  static bool circle_candidate(Value obj, bool gensym) {
    if (consp(obj)) return true;
    if (stringp(obj)) return xstring(obj)->size > 0;
    if (symbolp(obj)) return gensym && xsymbol(obj)->interned == 0;
    if (veclikep(obj)) {
      VecLike* v = xvec(obj);
      switch (v->type) {
        case PVec::Normal: return v->size > 0;
        case PVec::Closure: case PVec::CharTable: case PVec::SubCharTable: case PVec::HashTable:
        case PVec::Record: return true;
        default: return false;
      }
    }
    return false;
  }

  Value nt_get(Value k) { return hash_table_get(number_table, k, Qnil); }

  // print_preprocess: give every object seen twice a negative number.
  void preprocess(Value root) {
    std::vector<Value> stack{root};
    while (!stack.empty()) {
      Value obj = stack.back();
      stack.pop_back();
      if (!circle_candidate(obj, gensym)) continue;
      Value num = nt_get(obj);
      bool cont_gensym = truthy(sv(Q<"print-continuous-numbering">)) && symbolp(obj) && xsymbol(obj)->interned == 0;
      if (!nilp(num) || cont_gensym) {
        if (symbolp(num)) {   // nil or t: seen once before
          ++print_number_index;
          hash_table_put(number_table, obj, make_fixnum(-print_number_index));
        }
        continue;
      }
      hash_table_put(number_table, obj, Qt);
      if (consp(obj)) {
        stack.push_back(XCDR(obj));
        stack.push_back(XCAR(obj));
      } else if (stringp(obj)) {
        // Text property plists.
        for (Value l = xstring(obj)->plist; consp(l); l = XCDR(XCDR(XCDR(l))))
          stack.push_back(car(XCDR(XCDR(l))));
      } else if (veclikep(obj)) {
        VecLike* v = xvec(obj);
        if (v->type == PVec::HashTable) {
          std::vector<Value> kv;
          hash_table_each(obj, [](void* c, Value k, Value x) {
            auto* p = static_cast<std::vector<Value>*>(c);
            p->push_back(k);
            p->push_back(x);
          }, &kv);
          for (size_t i = kv.size(); i-- > 0;) stack.push_back(kv[i]);
        } else if (v->type == PVec::CharTable || v->type == PVec::SubCharTable) {
          // Char-table contents are not traversed (they are printed via the
          // header vector below, whose elements we do visit).
          Value h = char_table_vector(obj);
          for (uint64_t i = xvector(h)->size; i-- > 0;) stack.push_back(xvector(h)->items()[i]);
        } else {
          Value* it = v->type == PVec::Closure ? static_cast<Closure*>(v)->slots() : static_cast<Vector*>(v)->items();
          for (uint64_t i = v->size; i-- > 0;) {
            if (v->type == PVec::Closure && i == 2) { stack.push_back(closure_env(obj)); continue; }
            stack.push_back(it[i]);
          }
        }
      }
    }
  }

  // Char-table as print.c lays it out: #^[DEFAULT PARENT PURPOSE ASCII
  // CONTENTS(64)... EXTRAS...]; elispp's trie is flattened into Emacs's
  // 64 top-level slots, each a value or a sub-char-table.
  // The flattened layout is built once per char-table per print, so
  // print-circle sees the same sub-table objects in preprocess and print
  // (the ASCII slot shares the 0..127 sub-char-table, as in Emacs).
  std::vector<std::pair<Value, Value>> ct_cache;
  GcVec ct_cache_roots;
  Value char_table_vector(Value ct) {
    for (auto& [k, v] : ct_cache) if (k == ct) return v;
    Value v = char_table_vector_fresh(ct);
    ct_cache.push_back({ct, v});
    ct_cache_roots.push_back(v);
    return v;
  }
  static Value char_table_vector_fresh(Value ct);

  // Returns true if handled (printed a #N# reference).
  bool circle_prefix(Value obj) {
    if (!circle) {
      if (depth >= 200) error("Apparently circular structure being printed");
      for (int64_t i = 0; i < int64_t(being.size()); ++i)
        if (being[size_t(i)] == obj) { str("#" + std::to_string(i)); return true; }
      return false;
    }
    if (!circle_candidate(obj, gensym)) return false;
    Value num = nt_get(obj);
    if (fixnump(num)) {
      int64_t n = xfixnum(num);
      if (n < 0) {
        str("#" + std::to_string(-n) + "=");
        hash_table_put(number_table, obj, make_fixnum(-n));
        return false;
      }
      str("#" + std::to_string(n) + "#");
      return true;
    }
    if (stringp(num)) {   // print-number-table may map objects to strings
      print_string_raw(num);
      return true;
    }
    return false;
  }

  // ---------------------------------------------------------------- strings
  // print_string_1 for princ: raw text (escape_nonascii: raw bytes as \ooo).
  void print_string_raw(Value s) {
    String* x = xstring(s);
    const uint8_t* p = x->data;
    bool esc8 = escape_nonascii || to_multibyte_buffer;
    if (x->multibyte()) {
      if (!esc8) { out.append(x->sv()); return; }
      for (int64_t b = 0; b < x->size_byte;) {
        int len;
        int64_t c = string_char(p + b, &len);
        if (char_byte8_p(c)) {
          char buf[8];
          snprintf(buf, sizeof buf, "\\%03o", char_to_byte8(c));
          str(buf);
        } else out.append(reinterpret_cast<const char*>(p + b), size_t(len));
        b += len;
      }
      return;
    }
    for (int64_t b = 0; b < x->size; ++b) {
      uint8_t c = p[b];
      if (c < 0x80) out.push_back(char(c));
      else if (esc8) {
        char buf[8];
        snprintf(buf, sizeof buf, "\\%03o", c);
        str(buf);
      } else append_char(out, byte8_to_char(c));
    }
  }

  // print.c octalout: as few digits as unambiguous.
  void octalout(unsigned c, const uint8_t* data, int64_t i, int64_t size) {
    int digits = (c > 077 || (i < size && data[i] >= '0' && data[i] <= '7')) ? 3 : c > 07 ? 2 : 1;
    out.push_back('\\');
    do out.push_back(char('0' + ((c >> (3 * --digits)) & 7)));
    while (digits != 0);
  }

  // print_prune_string_charset: drop `charset' properties unless needed.
  Value prune_charset(Value s) {
    String* x = xstring(s);
    if (nilp(x->plist)) return s;
    bool non_charset = false, unsafe = false;
    for (Value l = x->plist; consp(l); l = XCDR(XCDR(XCDR(l)))) {
      int64_t from = xfixnum(XCAR(l)), to = xfixnum(car(XCDR(l)));
      Value plist = car(XCDR(XCDR(l)));
      if (nilp(plist)) continue;
      Value v = plist;
      while (consp(v) && !(XCAR(v) == Q<"charset">)) v = cdr(XCDR(v));
      if (!consp(v)) { non_charset = true; continue; }
      if (!(v == plist) || consp(cdr(XCDR(v)))) non_charset = true;
      if (!unsafe) {
        Value cs = car(XCDR(v));
        for (int64_t i = from; i < to; ++i) {
          int64_t c = string_char_at(s, i);
          if (c >= 0x80 && !(funcall_lisp(Q<"char-charset">, {make_fixnum(c)}) == cs)) { unsafe = true; break; }
        }
      }
    }
    if (charset_prop_nil || !unsafe) {
      Value copy = funcall_lisp(Q<"copy-sequence">, {s});
      Value len = make_fixnum(xstring(copy)->size);
      if (non_charset) funcall_lisp(Q<"remove-text-properties">, {make_fixnum(0), len, list2(Q<"charset">, Qnil), copy});
      else funcall_lisp(Q<"set-text-properties">, {make_fixnum(0), len, Qnil, copy});
      return copy;
    }
    return s;
  }

  static int64_t string_char_at(Value s, int64_t idx) {
    String* x = xstring(s);
    if (!x->multibyte()) return x->data[idx];
    const uint8_t* p = x->data;
    int64_t b = 0;
    for (int64_t i = 0; i < idx; ++i) { int len; string_char(p + b, &len); b += len; }
    int len;
    return string_char(p + b, &len);
  }

  void print_string_escaped(Value obj) {
    if (!nilp(xstring(obj)->plist) && !(sv(Q<"print-charset-text-property">) == Qt)) obj = prune_charset(obj);
    String* x = xstring(obj);
    GcRoot keep(obj);
    bool props = !nilp(x->plist);
    if (props) str("#(");
    out.push_back('"');
    const uint8_t* p = x->data;
    bool multibyte = x->multibyte();
    int64_t size_byte = x->nbytes();
    bool need_nonhex = false;
    for (int64_t b = 0; b < size_byte;) {
      int64_t c;
      int len = 1;
      if (multibyte) c = string_char(p + b, &len);
      else c = p[b];
      b += len;
      if (multibyte ? char_byte8_p(c) : (c >= 0x80 && c < 0x100 && escape_nonascii)) {
        // A raw byte in a multibyte string, or (when requested) a non-ASCII
        // byte of a unibyte string: octal escape.
        unsigned byte = multibyte ? unsigned(char_to_byte8(c)) : unsigned(c);
        octalout(byte, p, b, size_byte);
        need_nonhex = false;
      } else if (multibyte && c >= 0x80 && escape_multibyte) {
        char buf[16];
        snprintf(buf, sizeof buf, "\\x%04x", unsigned(c));
        str(buf);
        need_nonhex = true;
      } else {
        bool hexdigit = (c >= '0' && c <= '9') || (c >= 'a' && c <= 'f') || (c >= 'A' && c <= 'F');
        if (hexdigit) {
          if (need_nonhex) str("\\ ");
          out.push_back(char(c));
        } else if (c == '\n' && escape_newlines) str("\\n");
        else if (c == '\f' && escape_newlines) str("\\f");
        else if (c == '"' || c == '\\') { out.push_back('\\'); out.push_back(char(c)); }
        else if (escape_control && (c < 0x20 || c == 0x7f)) octalout(unsigned(c), p, b, size_byte);
        else if (!multibyte && c >= 0x80) append_char(out, byte8_to_char(int(c)));
        else if (multibyte) out.append(reinterpret_cast<const char*>(p + b - len), size_t(len));
        else out.push_back(char(c));
        need_nonhex = false;
      }
    }
    out.push_back('"');
    if (props) {
      for (Value l = x->plist; consp(l); l = XCDR(XCDR(XCDR(l)))) {
        out.push_back(' ');
        print(XCAR(l), true);
        out.push_back(' ');
        print(car(XCDR(l)), true);
        out.push_back(' ');
        print(car(XCDR(XCDR(l))), true);
      }
      out.push_back(')');
    }
  }

  // ---------------------------------------------------------------- symbols
  void print_symbol(Value obj) {
    std::string_view name = symbol_name(obj);
    if (!escapeflag) {
      // print.c: the #: and ## prefixes do not depend on escaping.
      if (gensym && xsymbol(obj)->interned != 1) str("#:");
      else if (name.empty()) { str("##"); return; }
      // Unibyte symbol names print their bytes as raw-byte chars.
      String* ns = xstring(xsymbol(obj)->name);
      if (!ns->multibyte()) {
        for (unsigned char c : name) {
          if (c < 0x80) out.push_back(char(c));
          else append_char(out, byte8_to_char(c));
        }
      } else out.append(name);
      return;
    }
    const char* p = name.data();
    size_t n = name.size();
    bool signedp = n > 0 && (p[0] == '-' || p[0] == '+');
    bool confusing = false;
    if (n > size_t(signedp) && ((p[signedp] >= '0' && p[signedp] <= '9') || p[signedp] == '.')) {
      Value num = parse_number(name, 10, false);
      confusing = !nilp(num);
    }
    if (n > 0 && p[0] == '?') confusing = true;
    if (n > 0 && p[0] == '.' && !(n > 1 && std::isalpha((unsigned char)p[1]))) confusing = true;
    if (gensym && xsymbol(obj)->interned != 1) str("#:");
    else if (n == 0) { str("##"); return; }
    String* ns = xstring(xsymbol(obj)->name);
    bool mb = ns->multibyte();
    const uint8_t* q = reinterpret_cast<const uint8_t*>(p);
    for (size_t i = 0; i < n;) {
      int64_t c;
      int len = 1;
      if (mb) c = string_char(q + i, &len);
      else c = q[i] < 0x80 ? q[i] : byte8_to_char(q[i]);
      if (c == '"' || c == '\\' || c == '\'' || c == ';' || c == '#' || c == '(' || c == ')' || c == ',' ||
          c == '`' || c == '[' || c == ']' || c <= 040 || c == 0xA0 || confusing) {
        out.push_back('\\');
        confusing = false;
      }
      if (mb) out.append(p + i, size_t(len));
      else append_char(out, c);
      i += size_t(len);
    }
  }

  // ---------------------------------------------------------------- integers
  static char named_escape(int64_t i) {
    switch (i) {
      case '\b': return 'b';
      case '\t': return 't';
      case '\n': return 'n';
      case '\f': return 'f';
      case '\r': return 'r';
      case ' ': return 's';
    }
    return 0;
  }
  static bool graphic_base_p(int64_t c) {
    static Value tbl = Qnil;
    Value t = sv(Q<"unicode-category-table">);
    if (!char_table_p(t)) return c >= 0x21 && c != 0x7f && !(c >= 0x80 && c < 0xa0);
    (void)tbl;
    Value cat = xchartab(t)->get(c);
    if (!fixnump(cat)) return false;
    int64_t g = xfixnum(cat);
    // Mn Mc Me Zs Zl Zp Cc Cf Cs Cn (unidata indexes)
    return !(g == 6 || g == 7 || g == 8 || g == 23 || g == 24 || g == 25 || g == 26 || g == 27 || g == 28 || g == 30);
  }

  void print_integer(Value obj) {
    int64_t i = xfixnum(obj);
    char esc;
    if (ints_as_chars && i >= 0 && i <= 0x10FFFF && ((esc = named_escape(i)) || graphic_base_p(i))) {
      out.push_back('?');
      if (esc) {
        out.push_back('\\');
        out.push_back(esc);
        return;
      }
      if (escapeflag && (i == ';' || i == '"' || i == '\'' || i == '\\' || i == '(' || i == ')' || i == '{' ||
                         i == '}' || i == '[' || i == ']'))
        out.push_back('\\');
      ch(i);
      return;
    }
    char buf[32];
    auto r = std::to_chars(buf, buf + 32, i);
    out.append(buf, size_t(r.ptr - buf));
  }

  // ---------------------------------------------------------------- unreadable
  // print_vectorlike_unreadable: print-unreadable-function first.
  bool unreadable_hook(Value obj) {
    if (nilp(unreadable_fn) || !truthy(funcall_lisp(Q<"functionp">, {unreadable_fn}))) return false;
    size_t count = specpdl.size();
    Value fn = unreadable_fn;
    GcRoot k(fn);
    specbind(Q<"print-unreadable-function">, Qnil);
    unreadable_fn = Qnil;
    // print_vectorlike_unreadable: the callback runs in the buffer that was
    // current when printing started (print--unreadable-callback-buffer).
    Value cb = callback_buffer;
    Value saved_buf = current_buffer_value();
    GcRoot kb(saved_buf);
    if (pvecp(cb, PVec::Buffer) && native_of<BufferObj>(cb)->live) set_current_buffer_internal(cb);
    Value result;
    try {
      result = funcall_lisp(fn, {obj, escapeflag ? Qt : Qnil});
    } catch (...) {
      if (native_of<BufferObj>(saved_buf)->live) set_current_buffer_internal(saved_buf);
      unreadable_fn = fn;
      unbind_to(count);
      throw;
    }
    if (native_of<BufferObj>(saved_buf)->live) set_current_buffer_internal(saved_buf);
    unreadable_fn = fn;
    unbind_to(count);
    if (nilp(result)) return false;
    if (stringp(result)) print_string_raw(result);
    return true;
  }

  void print_unreadable_vec(Value obj) {
    if (unreadable_hook(obj)) return;
    VecLike* x = xvec(obj);
    switch (x->type) {
      case PVec::Subr: str("#<subr "); str(static_cast<Subr*>(x)->name); out.push_back('>'); return;
      case PVec::Buffer: {
        // print.c: without escaping, a live buffer prints as its bare name.
        BufferObj* bo = native_of<BufferObj>(obj);
        if (!escapeflag && bo->live && stringp(bo->name)) { print_string_raw(bo->name); return; }
        str(buffer_print_name(obj));
        return;
      }
      case PVec::Marker: str(marker_print_desc(obj)); return;
      case PVec::Overlay: str(overlay_print_desc(obj)); return;
      case PVec::Frame: str(frame_print_desc(obj)); return;
      case PVec::Window: str(window_print_desc(obj)); return;
      case PVec::Process:
        // print.c: without escaping, a process prints as its bare name.
        if (!escapeflag) {
          print_string_raw(process_name_value(obj));
          return;
        }
        str(process_print_desc(obj));
        return;
      case PVec::Lib: str(native_of<LibObj>(obj)->print_desc()); return;
      case PVec::Obarray: str("#<obarray n=" + std::to_string(xfixnum(obarray_count(obj))) + ">"); return;
      default: {
        std::string d = window_config_print_desc(obj);
        str(d.empty() ? "#<compiled-code>" : d);
        return;
      }
    }
  }

  // ---------------------------------------------------------------- vectors
  void print_items(const Value* it, uint64_t n, const char* end, Value self = Qnil) {
    int64_t lim = fixnump(plength) && xfixnum(plength) >= 0 ? xfixnum(plength) : -1;
    uint64_t shown = lim >= 0 && uint64_t(lim) < n ? uint64_t(lim) : n;
    for (uint64_t i = 0; i < shown; ++i) {
      if (i) out.push_back(' ');
      if (closurep(self) && i == 2) print(closure_env(self), escapeflag);
      else print(it[i], escapeflag);
    }
    if (shown < n) {
      if (shown > 0) out.push_back(' ');
      str("...");
    }
    str(end);
  }

  void print_hash_table(Value obj) {
    str("#s(hash-table");
    Value test = hash_table_test_name(obj);
    if (!(test == Q<"eql">)) {
      str(" test ");
      print(test, escapeflag);
    }
    Value weak = hash_table_weakness_of(obj);
    if (!nilp(weak)) {
      str(" weakness ");
      print(weak, escapeflag);
    }
    int64_t count = hash_table_count_of(obj);
    if (count == 0) { out.push_back(')'); return; }
    str(" data (");
    int64_t size = count;
    if (fixnump(plength) && xfixnum(plength) >= 0 && xfixnum(plength) < size) size = xfixnum(plength);
    std::vector<Value> kv;
    hash_table_each(obj, [](void* c, Value k, Value x) {
      auto* p = static_cast<std::vector<Value>*>(c);
      p->push_back(k);
      p->push_back(x);
    }, &kv);
    GcVec keep;
    for (Value v : kv) keep.push_back(v);
    for (int64_t i = 0; i < size * 2 && size_t(i) < kv.size(); ++i) {
      if (i) out.push_back(' ');
      print(kv[size_t(i)], escapeflag);
    }
    if (size < count) {
      out.push_back(' ');
      str("...");
    }
    str("))");
  }

  void print_bool_vector(Value obj) {
    int64_t n = bool_vector_size(obj);
    str("#&" + std::to_string(n) + "\"");
    int64_t nbytes = (n + 7) / 8;
    int64_t lim = nbytes;
    if (fixnump(plength) && xfixnum(plength) >= 0 && xfixnum(plength) < nbytes) lim = xfixnum(plength);
    for (int64_t i = 0; i < lim; ++i) {
      int byte = 0;
      for (int k = 0; k < 8 && i * 8 + k < n; ++k) if (bool_vector_ref(obj, i * 8 + k)) byte |= 1 << k;
      if (byte == '\n' && escape_newlines) str("\\n");
      else if (byte == '\f' && escape_newlines) str("\\f");
      else if (byte > 0x7f && escape_nonascii) {
        char buf[8];
        snprintf(buf, sizeof buf, "\\%o", byte);
        str(buf);
      } else if (byte < 0x20 && escape_control) {
        char buf[8];
        snprintf(buf, sizeof buf, "\\%o", byte);
        str(buf);
      } else {
        if (byte == '"' || byte == '\\') out.push_back('\\');
        if (byte >= 0x80) append_char(out, byte8_to_char(byte));
        else out.push_back(char(byte));
      }
    }
    if (lim < nbytes) str("...");
    out.push_back('"');
  }

  // ---------------------------------------------------------------- lists
  void print_list(Value obj) {
    // print-quoted shorthands.
    if (quoted && consp(XCDR(obj)) && nilp(XCDR(XCDR(obj)))) {
      Value h = XCAR(obj);
      if (h == Qquote || h == Qfunction) {
        str(h == Qquote ? "'" : "#'");
        --depth;   // tail recursion in print.c doesn't count a level
        print(XCAR(XCDR(obj)), escapeflag);
        ++depth;
        return;
      }
      // print.c: `X raises new_backquote_output; ,X and ,@X use the comma
      // syntax only inside a backquote (and lower it while printing X).
      if (h == Qbackquote) {
        out.push_back('`');
        ++new_backquote_output;
        print(XCAR(XCDR(obj)), escapeflag);
        --new_backquote_output;
        return;
      }
      if ((h == Qcomma || h == Qcomma_at) && new_backquote_output > 0) {
        str(h == Qcomma ? "," : ",@");
        --new_backquote_output;
        print(XCAR(XCDR(obj)), escapeflag);
        ++new_backquote_output;
        return;
      }
    }
    out.push_back('(');
    int64_t maxlen = fixnump(plength) && xfixnum(plength) >= 0 ? xfixnum(plength) : INT64_MAX;
    if (maxlen == 0) { str("...)"); return; }
    print(XCAR(obj), escapeflag);
    Value last = obj;
    Value tortoise = obj;
    int64_t n = 2, m = 2, tortoise_idx = 0;
    --maxlen;
    for (;;) {
      Value next = XCDR(last);
      if (nilp(next)) break;
      if (!consp(next)) {
        str(" . ");
        print(next, escapeflag);
        break;
      }
      if (circle) {
        Value num = nt_get(next);
        if (!(nilp(num) || num == Qt)) {
          str(" . ");
          print(next, escapeflag);
          break;
        }
      }
      out.push_back(' ');
      if (maxlen <= 0) { str("..."); break; }
      --maxlen;
      last = next;
      if (--n == 0) {
        tortoise_idx += m;
        m <<= 1;
        n = m;
        tortoise = next;
      } else if (next == tortoise) {
        str(". #" + std::to_string(tortoise_idx));
        break;
      }
      print(XCAR(next), escapeflag);
    }
    out.push_back(')');
  }

  // ---------------------------------------------------------------- dispatch
  void print(Value obj, bool esc) {
    bool saved = escapeflag;
    escapeflag = esc;
    print1(obj);
    escapeflag = saved;
  }

  void print1(Value obj) {
    switch (obj.bits & TAG_MASK) {
      case T_SYMBOL:
        if (circle && circle_prefix(obj)) return;
        print_symbol(obj);
        return;
      case T_FLOAT: str(float_to_string(xfloat(obj))); return;
      case T_STRING:
        if (!escapeflag) { print_string_raw(obj); return; }
        if (circle && circle_prefix(obj)) return;
        print_string_escaped(obj);
        return;
      case T_CONS: case T_VEC: break;
      default: print_integer(obj); return;
    }
    if (veclikep(obj)) {
      PVec t = xvec(obj)->type;
      if (t == PVec::Bignum) { str(bignum_to_string(obj, 10)); return; }
      if (t == PVec::Lib && symbol_with_pos_p(obj)) {
        if (symbols_bare) { print(symbol_with_pos_sym(obj), escapeflag); return; }
        str("#<symbol ");
        print(symbol_with_pos_sym(obj), escapeflag);
        str(" at ");
        print(symbol_with_pos_pos(obj), escapeflag);
        out.push_back('>');
        return;
      }
      if (t != PVec::Normal && t != PVec::Record && t != PVec::Closure && t != PVec::HashTable &&
          t != PVec::CharTable && t != PVec::SubCharTable && t != PVec::BoolVector) {
        print_unreadable_vec(obj);
        return;
      }
    }
    if (circle_prefix(obj)) return;
    if (!circle) being.push_back(obj);
    ++depth;
    struct Pop {
      Printer* p;
      bool c;
      ~Pop() { --p->depth; if (!c) p->being.pop_back(); }
    } pop{this, circle};
    if (consp(obj)) {
      if (fixnump(plevel) && depth > xfixnum(plevel)) { str("..."); return; }
      print_list(obj);
      return;
    }
    VecLike* x = xvec(obj);
    switch (x->type) {
      case PVec::Normal: {
        Vector* vv = static_cast<Vector*>(x);
        static Value sub_tag = intern("elispp--sub-char-table");
        if (in_char_table && vv->size >= 3 && vv->items()[0] == sub_tag) {
          str("#^^[");
          str(std::to_string(xfixnum(vv->items()[1])) + " " + std::to_string(xfixnum(vv->items()[2])));
          if (vv->size > 3) out.push_back(' ');
          print_items(vv->items() + 3, vv->size - 3, "]");
          return;
        }
        out.push_back('[');
        print_items(vv->items(), x->size, "]");
        return;
      }
      case PVec::Record: str("#s("); print_items(static_cast<Vector*>(x)->items(), x->size, ")"); return;
      case PVec::Closure:
        str("#[");
        print_items(static_cast<Closure*>(x)->slots(), x->size, "]", obj);
        return;
      case PVec::HashTable: print_hash_table(obj); return;
      case PVec::BoolVector: print_bool_vector(obj); return;
      case PVec::CharTable:
      case PVec::SubCharTable: {
        Value v = char_table_vector(obj);
        GcRoot keep(v);
        str(x->type == PVec::CharTable ? "#^[" : "#^^[");
        bool saved_ct = in_char_table;
        in_char_table = true;
        print_items(xvector(v)->items(), xvector(v)->size, "]");
        in_char_table = saved_ct;
        return;
      }
      default: print_unreadable_vec(obj); return;
    }
  }
};

}  // namespace

Value char_table_print_vector(Value ct);   // prims/chartab.cpp
Value Printer::char_table_vector_fresh(Value ct) { return char_table_print_vector(ct); }

// print.c print(): set up print-circle numbering, then print OBJ.
void print_object_full(std::string& out, Value obj, bool escape, bool to_multibyte_buffer) {
  // print.c Fprinc: a plain string (no text properties) without
  // print-continuous-numbering goes straight to print_string, skipping
  // print() and so leaving print_number_index alone.
  if (!escape && stringp(obj) && nilp(xstring(obj)->plist) && nilp(sv(Q<"print-continuous-numbering">))) {
    Printer p{out, false};
    p.to_multibyte_buffer = to_multibyte_buffer;
    p.print_string_raw(obj);
    return;
  }
  Printer p{out, escape};
  p.circle = truthy(sv(Q<"print-circle">));
  p.gensym = truthy(sv(Q<"print-gensym">));
  p.quoted = truthy(sv(Q<"print-quoted">));
  p.escape_newlines = truthy(sv(Q<"print-escape-newlines">));
  p.escape_control = truthy(sv(Q<"print-escape-control-characters">));
  p.escape_nonascii = truthy(sv(Q<"print-escape-nonascii">));
  p.escape_multibyte = truthy(sv(Q<"print-escape-multibyte">));
  p.ints_as_chars = truthy(sv(Q<"print-integers-as-characters">));
  p.symbols_bare = truthy(sv(Q<"print-symbols-bare">));
  p.charset_prop_nil = nilp(sv(Q<"print-charset-text-property">));
  p.plength = sv(Q<"print-length">);
  p.plevel = sv(Q<"print-level">);
  p.unreadable_fn = sv(Q<"print-unreadable-function">);
  p.to_multibyte_buffer = to_multibyte_buffer;
  // print_prepare: printing into a multibyte buffer binds
  // print-escape-nonascii, so unibyte strings show raw bytes as \ooo.
  if (to_multibyte_buffer) p.escape_nonascii = true;
  p.callback_buffer = current_buffer_value();
  GcRoot k1(p.unreadable_fn);
  Value cont = sv(Q<"print-continuous-numbering">);
  Value table = sv(Q<"print-number-table">);
  if (nilp(cont) || nilp(table)) {
    print_number_index = 0;
    table = Qnil;
  }
  if (p.circle) {
    if (nilp(table) || !pvecp(table, PVec::HashTable)) table = make_eq_hash_table();
    p.number_table = table;
    GcRoot k2(p.number_table);
    p.preprocess(obj);
    // Drop objects seen only once.
    std::vector<Value> once;
    hash_table_each(table, [](void* c, Value k, Value v) {
      if (v == Qt) static_cast<std::vector<Value>*>(c)->push_back(k);
    }, &once);
    for (Value k : once) hash_table_remove(table, k);
    set_internal(Q<"print-number-table">, table);
    p.print1(obj);
    return;
  }
  if (!nilp(table) || !nilp(cont)) set_internal(Q<"print-number-table">, table);
  p.print1(obj);
}

EL_INIT(init_printer) {
  // print.c Fprint_preprocess: fill print-number-table for OBJECT (used by
  // cl-print) when print-circle is non-nil.
  DEFUN("print--preprocess", (Value object) -> Value {
    if (!truthy(sv(Q<"print-circle">))) return Qnil;
    std::string dummy;
    Printer p{dummy, true};
    p.gensym = truthy(sv(Q<"print-gensym">));
    Value table = sv(Q<"print-number-table">);
    if (!pvecp(table, PVec::HashTable)) {
      table = make_eq_hash_table();
      set_internal(Q<"print-number-table">, table);
    }
    p.number_table = table;
    print_number_index = 0;
    p.preprocess(object);
    return Qnil;
  });
}

}  // namespace el
