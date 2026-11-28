// print.cpp — the Lisp printer.
#include <charconv>
#include <cmath>
#include <cstdio>
#include <unordered_map>
#include "core/bignum.hpp"
#include "compiler/compiler.hpp"
#include "editor/buffer.hpp"
#include "io/print.hpp"
#include "prims/strings.hpp"
#include "prims/tail.hpp"
#include "prims/defun.hpp"
#include "libs/libobj.hpp"

namespace el {

Value parse_number(std::string_view s, int base, bool lax);   // read.cpp
std::string buffer_print_name(Value b);                         // buffer.cpp
std::string marker_print_desc(Value m);
std::string overlay_print_desc(Value o);
std::string frame_print_desc(Value f);
std::string window_print_desc(Value w);
std::string process_print_desc(Value p);
std::string window_config_print_desc(Value c);
Value char_table_header(Value ct);
bool bool_vector_p(Value v);
int64_t bool_vector_size(Value v);
bool bool_vector_ref(Value v, int64_t i);
std::string hash_table_print(Value h, bool escape, void (*pr)(std::string&, Value, bool));
void insert_into_buffer(Value buf, std::string_view text, bool multibyte);

static Value Vprint_length_v() { return find_symbol_value(Qprint_length); }

std::string float_to_string(double d) {
  if (std::isnan(d)) {
    uint64_t bits;
    std::memcpy(&bits, &d, 8);
    return std::signbit(d) ? "-0.0e+NaN" : "0.0e+NaN";
  }
  if (std::isinf(d)) return d < 0 ? "-1.0e+INF" : "1.0e+INF";
  Value fmt = find_symbol_value(Qfloat_output_format);
  char buf[350];
  if (stringp(fmt) && !(fmt == Qunbound)) {
    snprintf(buf, sizeof buf, std::string(xstring(fmt)->sv()).c_str(), d);
    return buf;
  }
  // Like gnulib's dtoastr: the shortest %.Ng with N starting at DBL_DIG
  // (1 for subnormals) that round-trips.
  for (int prec = std::fabs(d) < 2.2250738585072014e-308 ? 1 : 15; prec <= 17; ++prec) {
    snprintf(buf, sizeof buf, "%.*g", prec, d);
    if (std::strtod(buf, nullptr) == d) break;
  }
  std::string s = buf;
  // Ensure it reads back as a float.
  bool has = false;
  for (char c : s) if (c == '.' || c == 'e' || c == 'n' || c == 'i') has = true;
  if (!has) s += ".0";
  else if (s.find('.') == std::string::npos && s.find('e') != std::string::npos) {
    // "1e+21" is fine as is in Emacs.
  }
  return s;
}

namespace {

struct Printer {
  std::string& out;
  bool escape;
  int depth = 0;
  std::vector<Value> being;          // ancestors (cycle detection without print-circle)
  std::unordered_map<uint64_t, int64_t> labels;  // print-circle: obj -> label (neg = not yet printed)
  int64_t next_label = 1;
  bool circle = false;
  Value plength, plevel;
  bool escape_newlines, gensym, quoted;
  bool escape_byte8 = false;   // print_string_1 with escape_nonascii: raw bytes as \ooo

  void str(std::string_view s) { out.append(s); }

  bool circle_candidate(Value v) {
    return consp(v) || (veclikep(v) && (xvec(v)->type == PVec::Normal || xvec(v)->type == PVec::Record ||
                                        xvec(v)->type == PVec::Closure)) ||
           (symbolp(v) && gensym && xsymbol(v)->interned == 0);
  }

  void preprocess(Value root) {
    std::unordered_map<uint64_t, int> seen;
    std::vector<Value> stack{root};
    while (!stack.empty()) {
      Value v = stack.back();
      stack.pop_back();
      if (!circle_candidate(v)) continue;
      if (++seen[v.bits] > 1) { labels[v.bits] = 0; continue; }
      if (consp(v)) { stack.push_back(XCDR(v)); stack.push_back(XCAR(v)); }
      else if (veclikep(v) && !symbolp(v)) {
        VecLike* x = xvec(v);
        Value* it = x->type == PVec::Closure ? static_cast<Closure*>(x)->slots() : static_cast<Vector*>(x)->items();
        for (uint64_t i = x->size; i-- > 0;) {
          if (x->type == PVec::Closure && i == 2) { stack.push_back(closure_env(v)); continue; }
          stack.push_back(it[i]);
        }
      }
    }
  }

  // Returns true if fully handled (printed a reference).
  bool circle_ref(Value v) {
    if (!circle) return false;
    auto it = labels.find(v.bits);
    if (it == labels.end()) return false;
    if (it->second > 0) { str("#" + std::to_string(it->second) + "#"); return true; }
    it->second = next_label++;
    str("#" + std::to_string(it->second) + "=");
    return false;
  }

  void symbol(Value v) {
    std::string_view name = symbol_name(v);
    if (!escape) { str(name); return; }
    if (gensym && xsymbol(v)->interned == 0) str("#:");
    else if (name.empty()) { str("##"); return; }
    bool confusing = false;
    if (!name.empty()) {
      char c0 = name[0];
      if ((c0 >= '0' && c0 <= '9') || c0 == '-' || c0 == '+' || c0 == '.') {
        Value n = parse_number(name, 10, false);
        confusing = !nilp(n) || name == "." ;
      }
      if (c0 == '?') confusing = true;
      if (c0 == '.' && (name.size() == 1 || !(std::isalpha((unsigned char)name[1]) || (unsigned char)name[1] >= 0x80)))
        confusing = true;
    }
    if (confusing) out.push_back('\\');
    const uint8_t* p = reinterpret_cast<const uint8_t*>(name.data());
    for (size_t i = 0; i < name.size();) {
      uint8_t c = p[i];
      if (c == '"' || c == '\\' || c == '\'' || c == ';' || c == '#' || c == '(' || c == ')' || c == ',' ||
          c == '`' || c == '[' || c == ']' || c <= 32 || c == 127)
        out.push_back('\\');
      if (c == 0xC2 && i + 1 < name.size() && p[i + 1] == 0xA0) out.push_back('\\');
      int len = c < 0x80 ? 1 : head_len(c);
      out.append(name.substr(i, size_t(len)));
      i += size_t(len);
    }
  }

  void string(Value v) {
    String* s = xstring(v);
    if (!escape) {
      // The output buffer is Emacs-internal multibyte text: raw bytes stay
      // in their two-byte internal form (C0/C1 xx), unibyte bytes >= 0x80
      // become raw-byte chars, exactly as print_string converts them.
      if (escape_byte8) {
        // string_escape_byte8: each raw byte becomes the 4 chars "\ooo".
        char buf[8];
        const uint8_t* p = s->data;
        if (s->multibyte()) {
          for (int64_t b = 0; b < s->size_byte;) {
            int len;
            int64_t c = string_char(p + b, &len);
            if (char_byte8_p(c)) { snprintf(buf, sizeof buf, "\\%03o", char_to_byte8(c)); str(buf); }
            else out.append(reinterpret_cast<const char*>(p + b), size_t(len));
            b += len;
          }
        } else {
          for (int64_t b = 0; b < s->size; ++b) {
            if (p[b] < 0x80) out.push_back(char(p[b]));
            else { snprintf(buf, sizeof buf, "\\%03o", p[b]); str(buf); }
          }
        }
      } else if (s->multibyte()) out.append(s->sv());
      else
        for (int64_t b = 0; b < s->size; ++b) {
          uint8_t c = s->data[b];
          if (c < 0x80) out.push_back(char(c));
          else append_char(out, byte8_to_char(c));
        }
      return;
    }
    bool props = !nilp(s->plist);
    if (props) str("#(");
    out.push_back('"');
    const uint8_t* p = s->data;
    int64_t nb = s->nbytes();
    for (int64_t b = 0; b < nb;) {
      int64_t c;
      int len = 1;
      if (s->multibyte()) c = string_char(p + b, &len);
      else c = p[b];
      b += len;
      if (c == '"' || c == '\\') { out.push_back('\\'); out.push_back(char(c)); }
      else if (escape_newlines && c == '\n') str("\\n");
      else if (escape_newlines && c == '\f') str("\\f");
      else if (char_byte8_p(c)) {
        char buf[8];
        snprintf(buf, sizeof buf, "\\%o", char_to_byte8(c));
        str(buf);
      } else if (s->multibyte()) out.append(reinterpret_cast<const char*>(p + b - len), size_t(len));
      else if (c >= 0x80 && escape_byte8) {
        char buf[8];
        snprintf(buf, sizeof buf, "\\%o", int(c));
        str(buf);
      } else if (c >= 0x80) append_char(out, byte8_to_char(int(c)));
      else out.push_back(char(c));
    }
    out.push_back('"');
    if (props) {
      for (Value l = s->plist; consp(l); l = XCDR(XCDR(XCDR(l)))) {
        out.push_back(' ');
        print(XCAR(l));
        out.push_back(' ');
        print(XCAR(XCDR(l)));
        out.push_back(' ');
        print(XCAR(XCDR(XCDR(l))));
      }
      out.push_back(')');
    }
  }

  void items(const Value* it, uint64_t n, Value self) {
    int64_t lim = fixnump(plength) ? xfixnum(plength) : -1;
    for (uint64_t i = 0; i < n; ++i) {
      if (i) out.push_back(' ');
      if (lim >= 0 && int64_t(i) >= lim) { str("..."); break; }
      if (closurep(self) && i == 2) print(closure_env(self));
      else print(it[i]);
    }
  }

  void list(Value v) {
    // Reader shorthands.
    if (quoted && consp(XCDR(v)) && nilp(XCDR(XCDR(v)))) {
      Value h = XCAR(v);
      const char* pre = h == Qquote ? "'" : h == Qfunction ? "#'" : h == Qbackquote ? "`"
                      : h == Qcomma ? "," : h == Qcomma_at ? ",@" : nullptr;
      if (pre) {
        str(pre);
        print(XCAR(XCDR(v)));
        return;
      }
    }
    out.push_back('(');
    int64_t lim = fixnump(plength) ? xfixnum(plength) : -1;
    // Brent-style tail cycle detection, matching Emacs's print.c exactly:
    // the tortoise jumps to the current tail at doubling intervals.
    Value tortoise = v;
    int64_t tortoise_idx = 0, n = 2, m = 2, idx = 0;
    Value l = v;
    print(XCAR(l));
    for (;;) {
      Value next = XCDR(l);
      if (!consp(next)) { l = next; break; }
      if (circle && labels.count(next.bits)) {
        str(" . ");
        print(next);
        l = Qnil;
        break;
      }
      out.push_back(' ');
      if (lim >= 0 && idx + 1 >= lim) { str("..."); l = Qnil; break; }
      ++idx;
      if (--n == 0) {
        m <<= 1;
        n = m;
        tortoise = next;
        tortoise_idx = idx;
      } else if (next == tortoise) {
        str(". #" + std::to_string(tortoise_idx));
        l = Qnil;
        break;
      }
      l = next;
      print(XCAR(l));
    }
    if (!nilp(l)) {
      str(" . ");
      print(l);
    }
    out.push_back(')');
  }

  void vec(Value v) {
    VecLike* x = xvec(v);
    switch (x->type) {
      case PVec::Normal:
        out.push_back('[');
        items(static_cast<Vector*>(x)->items(), x->size, v);
        out.push_back(']');
        return;
      case PVec::Record:
        str("#s(");
        items(static_cast<Vector*>(x)->items(), x->size, v);
        out.push_back(')');
        return;
      case PVec::Closure:
        str("#[");
        items(static_cast<Closure*>(x)->slots(), x->size, v);
        out.push_back(']');
        return;
      case PVec::Subr:
        str(static_cast<Subr*>(x)->max_args == UNEVALLED ? "#<subr " : "#<subr ");
        str(static_cast<Subr*>(x)->name);
        out.push_back('>');
        return;
      case PVec::Bignum: str(bignum_to_string(v, 10)); return;
      case PVec::HashTable:
        str(hash_table_print(v, escape, [](std::string& o, Value x, bool e) { print_object(o, x, e); }));
        return;
      case PVec::BoolVector: {
        int64_t n = bool_vector_size(v);
        str("#&" + std::to_string(n) + "\"");
        for (int64_t i = 0; i < n; i += 8) {
          int byte = 0;
          for (int k = 0; k < 8 && i + k < n; ++k) if (bool_vector_ref(v, i + k)) byte |= 1 << k;
          if (byte == '"' || byte == '\\') { out.push_back('\\'); out.push_back(char(byte)); }
          else if (byte >= 0x80) {
            char buf[8];
            snprintf(buf, sizeof buf, "\\%o", byte);
            str(buf);
          } else out.push_back(char(byte));
        }
        out.push_back('"');
        return;
      }
      case PVec::CharTable:
        str("#^[");
        {
          Value h = char_table_header(v);
          items(xvector(h)->items(), xvec(h)->size, h);
        }
        str(" ...]");
        return;
      case PVec::SubCharTable:
        str("#^^[...]");
        return;
      case PVec::Buffer: str(buffer_print_name(v)); return;
      case PVec::Marker: str(marker_print_desc(v)); return;
      case PVec::Overlay: str(overlay_print_desc(v)); return;
      case PVec::Frame: str(frame_print_desc(v)); return;
      case PVec::Window: str(window_print_desc(v)); return;
      case PVec::Process: str(process_print_desc(v)); return;
      case PVec::Lib: str(native_of<LibObj>(v)->print_desc()); return;
      case PVec::Obarray: str("#<obarray>"); return;
      default: {
        std::string d = window_config_print_desc(v);
        str(d.empty() ? "#<compiled-code>" : d);
        return;
      }
    }
  }

  void print(Value v) {
    switch (v.bits & TAG_MASK) {
      case T_SYMBOL: {
        if (circle && gensym && xsymbol(v)->interned == 0 && circle_ref(v)) return;
        symbol(v);
        return;
      }
      case T_STRING: string(v); return;
      case T_FLOAT: str(float_to_string(xfloat(v))); return;
      case T_CONS:
      case T_VEC: break;
      default: {
        char buf[32];
        auto r = std::to_chars(buf, buf + 32, xfixnum(v));
        out.append(buf, size_t(r.ptr - buf));
        return;
      }
    }
    if (veclikep(v) && xvec(v)->type != PVec::Normal && xvec(v)->type != PVec::Record &&
        xvec(v)->type != PVec::Closure) {
      vec(v);
      return;
    }
    if (circle_ref(v)) return;
    if (!circle) {
      for (size_t i = 0; i < being.size(); ++i)
        if (being[i] == v) { str("#" + std::to_string(i)); return; }
    }
    if (fixnump(plevel) && depth >= xfixnum(plevel)) { str("..."); return; }
    being.push_back(v);
    ++depth;
    if (consp(v)) list(v);
    else vec(v);
    --depth;
    being.pop_back();
  }
};

}  // namespace

// print_prepare binds print-escape-nonascii when printing into a multibyte
// buffer (which is also where prin1-to-string prints).
static bool print_into_multibyte_buffer = false;

void print_object(std::string& out, Value obj, bool escape) {
  Printer p{out, escape};
  Value ena = find_symbol_value(Q<"print-escape-nonascii">);
  p.escape_byte8 = print_into_multibyte_buffer || (!nilp(ena) && !(ena == Qunbound));
  p.plength = find_symbol_value(Qprint_length);
  p.plevel = find_symbol_value(Qprint_level);
  Value en = find_symbol_value(Qprint_escape_newlines);
  p.escape_newlines = !nilp(en) && !(en == Qunbound);
  Value g = find_symbol_value(Qprint_gensym);
  p.gensym = !nilp(g) && !(g == Qunbound);
  Value q = find_symbol_value(Qprint_quoted);
  p.quoted = !nilp(q);
  Value c = find_symbol_value(Qprint_circle);
  p.circle = !nilp(c) && !(c == Qunbound);
  if (p.circle) p.preprocess(obj);
  p.print(obj);
}

// The printer emits Emacs-internal multibyte text, where raw bytes use the
// two-byte C0/C1 forms. Keep those (bytes_to_multibyte would re-escape them)
// and turn any other stray byte into a raw-byte char.
static std::string printed_text(const std::string& in, bool* any_nonascii) {
  bool na = false;
  for (unsigned char c : in)
    if (c >= 0x80) { na = true; break; }
  *any_nonascii = na;
  if (!na) return in;
  std::string out;
  out.reserve(in.size());
  const uint8_t* p = reinterpret_cast<const uint8_t*>(in.data());
  size_t n = in.size();
  for (size_t i = 0; i < n;) {
    uint8_t c = p[i];
    if (c < 0x80) { out.push_back(char(c)); ++i; continue; }
    int len = (c & 0xE0) == 0xC0 ? 2 : (c & 0xF0) == 0xE0 ? 3 : (c & 0xF8) == 0xF0 ? 4 : c == 0xF8 ? 5 : 0;
    bool ok = len > 0 && i + size_t(len) <= n;
    for (int k = 1; ok && k < len; ++k) ok = (p[i + k] & 0xC0) == 0x80;
    if (ok) { out.append(in, i, size_t(len)); i += size_t(len); }
    else { append_char(out, byte8_to_char(c)); ++i; }
  }
  return out;
}

Value prin1_to_string(Value obj, bool noescape) {
  std::string s;
  {
    // Fprin1_to_string prints into a multibyte scratch buffer.
    bool saved = print_into_multibyte_buffer;
    print_into_multibyte_buffer = true;
    try { print_object(s, obj, !noescape); } catch (...) { print_into_multibyte_buffer = saved; throw; }
    print_into_multibyte_buffer = saved;
  }
  bool na;
  std::string m = printed_text(s, &na);
  return make_string(m, na);
}

static std::string stdout_buf;
static void flush_stdout() {
  if (!stdout_buf.empty()) {
    fwrite(stdout_buf.data(), 1, stdout_buf.size(), stdout);
    stdout_buf.clear();
  }
  fflush(stdout);
}

void write_output(Value pcf, std::string_view text, bool multibyte) {
  if (nilp(pcf) || pcf == Qunbound) pcf = find_symbol_value(Qstandard_output);
  if (nilp(pcf) || pcf == Qt || pcf == Qunbound) {
    // Batch Emacs writes text in its internal encoding: raw-byte chars go
    // out as their two-byte internal form (printchar_to_stream).
    if (multibyte) stdout_buf.append(text);
    else
      for (char ch : text) {
        uint8_t c = uint8_t(ch);
        if (c < 0x80) stdout_buf.push_back(ch);
        else append_char(stdout_buf, byte8_to_char(c));
      }
    if (stdout_buf.size() > 8192 || text.find('\n') != std::string_view::npos) flush_stdout();
    return;
  }
  if (pcf == intern("external-debugging-output")) {
    fwrite(text.data(), 1, text.size(), stderr);
    return;
  }
  if (pvecp(pcf, PVec::Buffer) || pvecp(pcf, PVec::Marker)) {
    insert_into_buffer(pcf, text, multibyte);
    return;
  }
  // Function: call with each character.
  Value s = make_string(text, multibyte);
  GcRoot keep(s);
  for (int64_t c : string_to_chars(s)) funcall_lisp(pcf, {make_fixnum(c)});
}

void flush_output() { flush_stdout(); }

static Value print_to(Value obj, Value pcf, bool escape, bool newline_before, bool newline_after) {
  std::string s;
  if (newline_before) s.push_back('\n');
  if (nilp(pcf) || pcf == Qunbound) pcf = find_symbol_value(Qstandard_output);
  // print_prepare: printing into a multibyte buffer escapes raw bytes.
  bool to_buffer = false;
  if (pvecp(pcf, PVec::Buffer)) to_buffer = native_of<BufferObj>(pcf)->multibyte;
  else if (pvecp(pcf, PVec::Marker)) {
    BufferObj* b = native_of<MarkerObj>(pcf)->buf;
    to_buffer = b && b->multibyte;
  }
  bool saved = print_into_multibyte_buffer;
  print_into_multibyte_buffer = to_buffer;
  try { print_object(s, obj, escape); } catch (...) { print_into_multibyte_buffer = saved; throw; }
  print_into_multibyte_buffer = saved;
  if (newline_after) s.push_back('\n');
  bool na;
  std::string m = printed_text(s, &na);
  write_output(pcf, m, na);
  return obj;
}

EL_INIT(init_print) {
  defvar_lisp("standard-output", Qt);
  defvar_lisp("print-length", Qnil);
  defvar_lisp("print-level", Qnil);
  defvar_lisp("print-escape-newlines", Qnil);
  defvar_lisp("print-escape-control-characters", Qnil);
  defvar_lisp("print-escape-nonascii", Qnil);
  defvar_lisp("print-escape-multibyte", Qnil);
  defvar_lisp("print-gensym", Qnil);
  defvar_lisp("print-circle", Qnil);
  defvar_lisp("print-quoted", Qt);
  defvar_lisp("print-continuous-numbering", Qnil);
  defvar_lisp("print-number-table", Qnil);
  defvar_lisp("print-charset-text-property", Qnil);
  defvar_lisp("print-symbols-bare", Qnil);
  defvar_lisp("print-integers-as-characters", Qnil);
  defvar_lisp("print-unreadable-function", Qnil);
  defvar_lisp("float-output-format", Qnil);
  defvar_lisp("print-escape-newlines", Qnil);
  DEFUN("prin1", (Value obj, Opt<Value> pcf, Opt<Value> ovr) -> Value { return print_to(obj, pcf.value_or(Qnil), true, false, false); });
  DEFUN("princ", (Value obj, Opt<Value> pcf) -> Value { return print_to(obj, pcf.value_or(Qnil), false, false, false); });
  DEFUN("print", (Value obj, Opt<Value> pcf) -> Value { return print_to(obj, pcf.value_or(Qnil), true, true, true); });
  DEFUN("terpri", (Opt<Value> pcf, Opt<Value> ensure) -> Value {
    write_output(pcf.value_or(Qnil), "\n", false);
    return Qt;
  });
  DEFUN("write-char", (Char c, Opt<Value> pcf) -> Value {
    std::string s;
    append_char(s, c.get());
    write_output(pcf.value_or(Qnil), s, c.get() >= 0x80);
    return c.value();
  });
  DEFUN("prin1-to-string", (Value obj, Opt<Value> noesc, Opt<Value> ovr) -> Value {
    return prin1_to_string(obj, bool(noesc));
  });
  DEFUN("error-message-string", (Value err) -> Value {
    extern Value error_message_string(Value);
    return error_message_string(err);
  });
  DEFUN("external-debugging-output", (Char c) -> Value {
    std::string s;
    append_char(s, c.get());
    fwrite(s.data(), 1, s.size(), stderr);
    return c.value();
  });
  DEFUN("redirect-debugging-output", (Value f, Opt<Value> app) -> Value { return Qnil; });
}

// Build the text Emacs prints for an error object, e.g. "Wrong type argument: listp, 1".
// A direct port of print_error_message in print.c.
Value error_message_string(Value err) {
  if (!consp(err)) return prin1_to_string(err, false);
  Value errname = XCAR(err), data = err;
  Value errmsg, tail;
  bool file_err = false;
  if (errname == Qerror) {
    data = cdr(data);
    if (!consp(data)) data = Qnil;
    errmsg = car(data);
  } else {
    Value conds = symbolp(errname) ? get(errname, Qerror_conditions) : Qnil;
    errmsg = symbolp(errname) ? get(errname, Qerror_message) : Qnil;
    file_err = !nilp(memq_value(Qfile_error, conds));
  }
  tail = consp(data) ? XCDR(data) : Qnil;
  if (file_err && consp(tail)) { errmsg = XCAR(tail); tail = XCDR(tail); }
  std::string out;
  const char* sep = ": ";
  if (!stringp(errmsg)) out += "peculiar error";
  else if (xstring(errmsg)->size) print_object(out, errmsg, false);
  else sep = nullptr;
  for (TailCheck tc(tail); consp(tail); tail = XCDR(tail), tc.step(tail)) {
    if (sep) out += sep;
    sep = ", ";
    bool princ = file_err || errname == Qend_of_file || errname == Quser_error;
    print_object(out, XCAR(tail), !princ);
  }
  bool na;
  std::string m = printed_text(out, &na);
  return make_string(m, na);
}

Value memq_value(Value x, Value l);

}  // namespace el
