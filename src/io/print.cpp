// print.cpp — the Lisp printer.
#include <algorithm>
#include <charconv>
#include <cmath>
#include <cstdio>
#include <unordered_map>
#include "core/bignum.hpp"
#include "compiler/compiler.hpp"
#include "editor/buffer.hpp"
#include "elispp/elispp.hpp"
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

void print_object_full(std::string& out, Value obj, bool escape, bool to_multibyte_buffer);   // printer.cpp

// Plain printing into a string (used by format %S, messages, ...): as if
// into a multibyte buffer, like Fprin1_to_string.
void print_object(std::string& out, Value obj, bool escape) { print_object_full(out, obj, escape, true); }

// print.c print_bind_overrides: OVERRIDES is t (all defaults) or an alist
// of (KEY . VALUE) / t entries; KEY names a print variable.
static void bind_print_overrides(Value overrides) {
  static const std::pair<const char*, const char*> map[] = {
      {"length", "print-length"}, {"level", "print-level"}, {"circle", "print-circle"},
      {"quoted", "print-quoted"}, {"escape-newlines", "print-escape-newlines"},
      {"escape-control-characters", "print-escape-control-characters"},
      {"escape-nonascii", "print-escape-nonascii"}, {"escape-multibyte", "print-escape-multibyte"},
      {"charset-text-property", "print-charset-text-property"},
      {"unreadable-function", "print-unreadable-function"}, {"gensym", "print-gensym"},
      {"continuous-numbering", "print-continuous-numbering"}, {"number-table", "print-number-table"},
      {"float-format", "float-output-format"}, {"integers-as-characters", "print-integers-as-characters"},
      {"symbols-bare", "print-symbols-bare"}};
  auto defaults = [&] {
    for (auto& [k, var] : map) specbind(intern(var), std::string_view(k) == "quoted" ? Qt : Qnil);
  };
  if (overrides == Qt) { defaults(); return; }
  if (!consp(overrides)) wrong_type(Qconsp, overrides);
  for (Value l = overrides; !nilp(l); l = cdr(l)) {
    Value e = car(l);
    if (e == Qt) { defaults(); continue; }
    if (!consp(e)) wrong_type(Qconsp, e);
    Value key = XCAR(e), val = XCDR(e);
    const char* var = nullptr;
    for (auto& [k, v] : map) if (symbolp(key) && symbol_name(key) == k) var = v;
    if (!var) xsignal2(Qwrong_type_argument, Q<"print-variable-mapping">, key);
    specbind(intern(var), val);
  }
}

Value prin1_to_string(Value obj, bool noescape) {
  std::string s;
  print_object_full(s, obj, !noescape, true);
  bool na;
  std::string m = printed_text(s, &na);
  return make_string(m, na);
}

// Last character written to stdout (printchar_stdout_last, for terpri ENSURE).
static int last_stdout_char = 0;   // print.c printchar_stdout_last starts at 0
static std::string stdout_buf;
static void flush_stdout() {
  if (!stdout_buf.empty()) {
    fwrite(stdout_buf.data(), 1, stdout_buf.size(), stdout);
    stdout_buf.clear();
  }
  fflush(stdout);
}

// xdisp.c noninteractive_need_newline: set by printing to stdout in batch;
// the next message to stderr starts with a newline.
bool noninteractive_need_newline = false;

void write_output(Value pcf, std::string_view text, bool multibyte) {
  if (nilp(pcf) || pcf == Qunbound) pcf = find_symbol_value(Qstandard_output);
  if (nilp(pcf) || pcf == Qt || pcf == Qunbound) {
    // an interactive host's echo area (ASCII is unibyte here and is text all the same;
    // only raw bytes aren't)
    if ((multibyte || std::ranges::none_of(text, [](char c) { return uint8_t(c) >= 0x80; })) && elispp::host().print(text)) return;
    if (!text.empty()) noninteractive_need_newline = true;
    // Batch Emacs writes text in its internal encoding: raw-byte chars go
    // out as their two-byte internal form (printchar_to_stream).
    if (multibyte) stdout_buf.append(text);
    else
      for (char ch : text) {
        uint8_t c = uint8_t(ch);
        if (c < 0x80) stdout_buf.push_back(ch);
        else append_char(stdout_buf, byte8_to_char(c));
      }
    if (!text.empty()) last_stdout_char = (unsigned char)text.back();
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

static Value print_to(Value obj, Value pcf, bool escape, bool newline_before, bool newline_after,
                      Value overrides = Qnil) {
  size_t depth = specpdl.size();
  if (!nilp(overrides)) bind_print_overrides(overrides);
  std::string s;
  if (newline_before) s.push_back('\n');
  if (nilp(pcf) || pcf == Qunbound) pcf = find_symbol_value(Qstandard_output);
  // print_prepare: printing into a multibyte buffer escapes raw bytes; the
  // unreadable callback runs in the current buffer of the caller.
  bool to_buffer = false;
  if (pvecp(pcf, PVec::Buffer)) to_buffer = native_of<BufferObj>(pcf)->multibyte;
  else if (pvecp(pcf, PVec::Marker)) {
    BufferObj* b = native_of<MarkerObj>(pcf)->buf;
    to_buffer = b && b->multibyte;
  }
  try {
    print_object_full(s, obj, escape, to_buffer);
  } catch (...) {
    unbind_to(depth);
    throw;
  }
  unbind_to(depth);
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
  // print.c: `default' prints `charset' only where it differs from the
  // charset priorities' guess.
  defvar_lisp("print-charset-text-property", Q<"default">);
  defvar_lisp("print-symbols-bare", Qnil);
  defvar_lisp("print-integers-as-characters", Qnil);
  defvar_lisp("print-unreadable-function", Qnil);
  defvar_lisp("float-output-format", Qnil);
  defvar_lisp("print-escape-newlines", Qnil);
  defvar_lisp("print--unreadable-callback-buffer", Qnil);
  DEFUN("prin1", (Value obj, Opt<Value> pcf, Opt<Value> ovr) -> Value {
    return print_to(obj, pcf.value_or(Qnil), true, false, false, ovr.value_or(Qnil));
  });
  DEFUN("princ", (Value obj, Opt<Value> pcf) -> Value { return print_to(obj, pcf.value_or(Qnil), false, false, false); });
  DEFUN("print", (Value obj, Opt<Value> pcf) -> Value { return print_to(obj, pcf.value_or(Qnil), true, true, true); });
  DEFUN("terpri", (Opt<Value> pcf, Opt<Value> ensure) -> Value {
    // print.c Fterpri: with ENSURE, only if not already at line start.
    Value p = pcf.value_or(Qnil);
    if (nilp(p)) p = find_symbol_value(Qstandard_output);
    bool need = true;
    if (ensure && !nilp(*ensure)) {
      if (pvecp(p, PVec::Buffer) || pvecp(p, PVec::Marker)) {
        BufferObj* b = pvecp(p, PVec::Buffer) ? native_of<BufferObj>(p) : native_of<MarkerObj>(p)->buf;
        int64_t pos = pvecp(p, PVec::Buffer) ? b->pt : native_of<MarkerObj>(p)->pos();
        need = pos > b->begv && b->text[size_t(pos - 2)] != '\n';
      } else if (nilp(p) || p == Qt) {
        need = last_stdout_char != '\n';
      } else if (!nilp(funcall_lisp(Q<"functionp">, {p}))) {
        xsignal2(Qerror, make_string_auto("Unsupported function argument"), p);
      }
    }
    if (need) write_output(p, "\n", false);
    return boolv(need);
  });
  DEFUN("write-char", (Char c, Opt<Value> pcf) -> Value {
    std::string s;
    append_char(s, c.get());
    write_output(pcf.value_or(Qnil), s, c.get() >= 0x80);
    return c.value();
  });
  DEFUN("prin1-to-string", (Value obj, Opt<Value> noesc, Opt<Value> ovr) -> Value {
    size_t depth = specpdl.size();
    if (ovr && !nilp(*ovr)) bind_print_overrides(*ovr);
    Value r;
    try {
      r = prin1_to_string(obj, noesc && !nilp(*noesc));
    } catch (...) {
      unbind_to(depth);
      throw;
    }
    unbind_to(depth);
    return r;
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
