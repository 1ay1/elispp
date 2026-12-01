// prims/compat.cpp — small GNU Emacs primitives that had no other home:
// data.c variable-binding-locus / vector-or-char-table-p / subr-type,
// character.c get-byte, editfns.c insert-byte / gap-* / message-box,
// alloc.c memory-info / malloc-* / memory counters, process.c signal-names,
// dired.c system-users / system-groups, fns.c load-average, fileio.c
// unix-sync / set-binary-mode, coding.c read-coding-system, charset.c
// sort-charsets, print.c flush-standard-output, emacs.c invocation-name.
#include <grp.h>
#include <pwd.h>
#include <signal.h>
#include <unistd.h>
#include <cstdlib>
#include <cstring>
#include <algorithm>
#include "core/platform.hpp"
#include "core/bignum.hpp"
#include "core/chars.hpp"
#include "editor/buffer.hpp"
#include "prims/defun.hpp"
#include "prims/strings.hpp"

namespace el {

bool char_table_p(Value v);   // prims/chartab.cpp

namespace {
Value call(Value f, std::initializer_list<Value> a) { return funcall_lisp(f, a); }
Value var(const char* n) {
  Value v = find_symbol_value(intern(n));
  return v == Qunbound ? Qnil : v;
}
[[noreturn]] void args_out_of_range_3(Value a, Value b, Value c) {
  xsignal(Qargs_out_of_range, list({a, b, c}));
}
Value decode_system(const char* s) {
  return call(Q<"decode-coding-string">, {make_string(std::string_view(s), false), var("locale-coding-system"), Qt});
}
// sig2str's names (without the SIG prefix), as glibc spells them.
const char* sig_name(int i) {
  static const struct { int n; const char* s; } tab[] = {
      {SIGHUP, "HUP"},   {SIGINT, "INT"},     {SIGQUIT, "QUIT"},     {SIGILL, "ILL"},   {SIGTRAP, "TRAP"},
      {SIGABRT, "ABRT"}, {SIGBUS, "BUS"},     {SIGFPE, "FPE"},       {SIGKILL, "KILL"}, {SIGUSR1, "USR1"},
      {SIGSEGV, "SEGV"}, {SIGUSR2, "USR2"},   {SIGPIPE, "PIPE"},     {SIGALRM, "ALRM"}, {SIGTERM, "TERM"},
#ifdef SIGSTKFLT
      {SIGSTKFLT, "STKFLT"},
#endif
      {SIGCHLD, "CHLD"}, {SIGCONT, "CONT"},   {SIGSTOP, "STOP"}, {SIGTSTP, "TSTP"},
      {SIGTTIN, "TTIN"}, {SIGTTOU, "TTOU"},   {SIGURG, "URG"},       {SIGXCPU, "XCPU"}, {SIGXFSZ, "XFSZ"},
      {SIGVTALRM, "VTALRM"}, {SIGPROF, "PROF"}, {SIGWINCH, "WINCH"}, {SIGIO, "POLL"},
#ifdef SIGPWR
      {SIGPWR, "PWR"},
#endif
      {SIGSYS, "SYS"}};
  for (auto& t : tab)
    if (t.n == i) return t.s;
  return nullptr;
}
}  // namespace

EL_INIT(init_compat) {
  // alloc.c / bytecode.c counters and flags.
  defvar_lisp("memory-full", Qnil);
  for (const char* v : {"cons-cells-consed", "floats-consed", "vector-cells-consed", "symbols-consed",
                        "string-chars-consed", "intervals-consed", "strings-consed"})
    defvar_lisp(v, make_fixnum(0));
  defvar_lisp("byte-metering-on", Qnil);
  defvar_lisp("byte-code-meter", make_vector(256, Qnil));
  defvar_lisp("column-ignore-props", Qnil);
  defvar_lisp("echo-area-clear-hook", Qnil);
  xsymbol(Q<"echo-area-clear-hook">)->special = false;   // xdisp.c: Fset only
  defvar_lisp("tty-cursor-movement-use-TAB", Qnil);
  defvar_lisp("tty-display-emoji-force-wide", Qnil);
  defvar_lisp("auto-composition-emoji-tty-eligible-codepoints", Qnil);
  defvar_lisp("auto-composition-emoji-unqualified-tail-initials", Qnil);
  {
    const char* login = getenv("LOGNAME");
    if (!login) login = getenv("USER");
    struct passwd* pw = getpwuid(getuid());
    if (!login && pw) login = pw->pw_name;
    defvar_lisp("user-real-login-name", make_string_auto(login ? login : "unknown"));
  }

  DEFUN("vector-or-char-table-p", (Value o) -> bool { return vectorp(o) || char_table_p(o); });
  DEFUN("subr-type", (Value subr) -> Value {
    if (!subrp(subr)) wrong_type(Q<"subrp">, subr);
    return Qnil;   // no native compilation
  });
  DEFUN("variable-binding-locus", (Value variable) -> Value {
    if (!symbolp(variable)) wrong_type(Qsymbolp, variable);
    Symbol* s = xsymbol(variable);
    while (s->redirect == Redirect::Varalias) s = xsymbol(s->val);
    Value sym = make_symbol_value(s);
    if (s->redirect == Redirect::Plain) return Qnil;
    if (!nilp(call(Q<"local-variable-p">, {sym, Qnil}))) return current_buffer_value();
    return Qnil;
  });

  DEFUN("get-byte", (Opt<Value> position, Opt<Value> string) -> Value {
    Value str = string.value_or(Qnil), pos = position.value_or(Qnil);
    int64_t c;
    if (nilp(str)) {
      BufferObj* b = current_buffer();
      int64_t p = b->pt;
      if (!nilp(pos)) {
        p = position_arg(pos);
        if (!(b->begv <= p && p < b->zv)) args_out_of_range_3(pos, make_fixnum(b->begv), make_fixnum(b->zv));
      }
      c = p < b->z() ? int64_t(b->text[size_t(p - 1)]) : 0;
      if (!b->multibyte) return make_fixnum(char_byte8_p(c) ? char_to_byte8(c) : c);
    } else {
      if (!stringp(str)) wrong_type(Qstringp, str);
      int64_t idx = 0;
      if (!nilp(pos)) {
        if (!fixnump(pos) || xfixnum(pos) < 0) wrong_type(Q<"wholenump">, pos);
        if (xfixnum(pos) >= xfixnum(call(Q<"length">, {str}))) args_out_of_range(str, pos);
        idx = xfixnum(pos);
      }
      if (!xstring(str)->multibyte()) return make_fixnum(uint8_t(xstring(str)->sv()[size_t(idx)]));
      c = xfixnum(call(Q<"aref">, {str, make_fixnum(idx)}));
    }
    if (char_byte8_p(c)) c = char_to_byte8(c);
    else if (c >= 0x80) error("Not an ASCII nor an 8-bit character: %lld", (long long)c);
    return make_fixnum(c);
  });
  DEFUN("insert-byte", (Value byte, Value count, Opt<Value> inherit) -> Value {
    if (!fixnump(byte)) wrong_type(Qfixnump, byte);
    int64_t v = xfixnum(byte);
    if (v < 0 || v > 255) args_out_of_range_3(byte, make_fixnum(0), make_fixnum(255));
    if (v >= 128 && current_buffer()->multibyte) byte = make_fixnum(byte8_to_char(int(v)));
    return call(Q<"insert-char">, {byte, count, inherit.value_or(Qnil)});
  });
  // No gap buffer: report a gap at point-max of size 0 (buffer text is a
  // contiguous array).
  DEFUN("gap-position", () -> int64_t { return current_buffer()->z(); });
  DEFUN("gap-size", () -> int64_t { return 0; });

  DEFUN("message-box", (Rest r) -> Value {
    if (r.n == 0 || nilp(r[0])) {
      call(Q<"message">, {Qnil});
      return Qnil;
    }
    Value val = funcall(Q<"format-message">, r.p, r.n);
    GcRoot k(val);
    Value menu = cons(val, list1(cons(make_string_auto("OK"), Qt)));
    if (!nilp(call(Q<"fboundp">, {Q<"x-popup-dialog">}))) call(Q<"x-popup-dialog">, {Qt, menu, Qt});
    else call(Q<"message">, {make_string_auto("%s"), val});
    return val;
  });
  DEFUN("message-or-box", (Rest r) -> Value {
    Value lne = var("last-nonmenu-event");
    if ((nilp(lne) || consp(lne)) && !nilp(var("use-dialog-box")) && !nilp(call(Q<"fboundp">, {Q<"x-popup-dialog">})))
      return funcall(Q<"message-box">, r.p, r.n);
    return funcall(Q<"message">, r.p, r.n);
  });

  DEFUN("memory-info", () -> Value {
    Value handler = call(Q<"find-file-name-handler">, {var("default-directory"), Q<"memory-info">});
    if (!nilp(handler)) return call(handler, {Q<"memory-info">});
    el::platform::Memory mem;
    if (!el::platform::memory(&mem)) return Qnil;
    return list({make_integer(int64_t(mem.total_ram / 1024)), make_integer(int64_t(mem.free_ram / 1024)),
                 make_integer(int64_t(mem.total_swap / 1024)), make_integer(int64_t(mem.free_swap / 1024))});
  });
  DEFUN("malloc-trim", (Opt<Value> leave_padding) -> Value {
    int pad = 0;
    Value lp = leave_padding.value_or(Qnil);
    if (!nilp(lp)) {
      if (!fixnump(lp) || xfixnum(lp) < 0) wrong_type(Q<"wholenump">, lp);
      pad = int(xfixnum(lp));
    }
    return el::platform::malloc_trim(size_t(pad)) ? Qt : Qnil;
  });
  DEFUN("malloc-info", () -> Value {
    if (!el::platform::malloc_info_to_stderr()) error("malloc_info failed: %s", strerror(errno));
    return Qnil;
  });
  DEFUN("signal-names", () -> Value {
    Value names = Qnil;
    const auto rt = el::platform::realtime_signals();
    const int rtmin = rt.lo, rtmax = rt.hi;
    for (int i = 0; i <= std::max(rtmax, NSIG - 1); ++i) {
      std::string n;
      if (i == 0) n = "EXIT";
      else if (const char* s = sig_name(i)) n = s;
      else if (rtmax >= rtmin && i >= rtmin && i <= rtmax) {
        // gnulib sig2str: the lower half counts up from RTMIN, the upper
        // half down from RTMAX.
        int delta = i - rtmin;
        if (delta <= (rtmax - rtmin) / 2) n = delta ? "RTMIN+" + std::to_string(delta) : "RTMIN";
        else n = rtmax - i ? "RTMAX-" + std::to_string(rtmax - i) : "RTMAX";
      } else {
        continue;
      }
      names = cons(make_string_auto(n), names);
    }
    return names;
  });
  DEFUN("system-users", () -> Value {
    Value users = Qnil;
    setpwent();
    while (struct passwd* pw = getpwent()) users = cons(decode_system(pw->pw_name), users);
    endpwent();
    if (nilp(users)) users = list1(var("user-real-login-name"));
    return users;
  });
  DEFUN("system-groups", () -> Value {
    Value groups = Qnil;
    setgrent();
    while (struct group* gr = getgrent()) groups = cons(decode_system(gr->gr_name), groups);
    endgrent();
    return groups;
  });
  DEFUN("load-average", (Opt<Value> use_floats) -> Value {
    double la[3];
    int loads = getloadavg(la, 3);
    if (loads < 0) error("load-average not implemented for this operating system");
    Value ret = Qnil;
    while (loads-- > 0)
      ret = cons(nilp(use_floats.value_or(Qnil)) ? double_to_integer(100.0 * la[loads]) : make_float(la[loads]), ret);
    return ret;
  });
  DEFUN("unix-sync", () -> Value {
    sync();
    return Qnil;
  });
  DEFUN("set-binary-mode", (Value stream, Value mode) -> Value {
    if (!symbolp(stream)) wrong_type(Qsymbolp, stream);
    if (stream != Q<"stdin"> && stream != Q<"stdout"> && stream != Q<"stderr">)
      error("unsupported stream %s", std::string(symbol_name(stream)).c_str());
    if (stream == Q<"stdout">) fflush(stdout);
    if (stream == Q<"stderr">) fflush(stderr);
    (void)mode;
    return Qt;   // POSIX: there is no text mode, so binary mode was in effect
  });
  DEFUN("flush-standard-output", () -> Value {
    fflush(stdout);
    return Qnil;
  });
  DEFUN("invocation-name", () -> Value { return call(Q<"copy-sequence">, {var("invocation-name")}); });
  DEFUN("long-line-optimizations-p", () -> Value { return Qnil; });

  DEFUN("read-coding-system", (Value prompt, Opt<Value> default_coding) -> Value {
    Value d = default_coding.value_or(Qnil);
    if (symbolp(d) && !nilp(d)) d = call(Q<"symbol-name">, {d});
    size_t depth = specpdl.size();
    specbind(Q<"completion-ignore-case">, Qt);
    Value val;
    try {
      val = call(Q<"completing-read">,
                 {prompt, var("coding-system-alist"), Qnil, Qt, Qnil, Q<"coding-system-history">, d, Qnil});
    } catch (...) { unbind_to(depth); throw; }
    unbind_to(depth);
    return xfixnum(call(Q<"length">, {val})) == 0 ? Qnil : call(Q<"intern">, {val, Qnil});
  });
  DEFUN("read-non-nil-coding-system", (Value prompt) -> Value {
    Value val;
    do {
      val = call(Q<"completing-read">,
                 {prompt, var("coding-system-alist"), Qnil, Qt, Qnil, Q<"coding-system-history">, Qnil, Qnil});
    } while (xfixnum(call(Q<"length">, {val})) == 0);
    return call(Q<"intern">, {val, Qnil});
  });
  DEFUN("sort-charsets", (Value charsets) -> Value {
    // charset.c: order by position in the priority list (others keep
    // their order after the prioritized ones).
    Value prio = call(Q<"charset-priority-list">, {});
    GcRoot k(prio);
    std::vector<std::pair<int64_t, Value>> v;
    int64_t i = 0;
    for (Value t = charsets; consp(t); t = XCDR(t), ++i) {
      Value c = XCAR(t);
      if (nilp(call(Q<"charsetp">, {c}))) wrong_type(Q<"charsetp">, c);
      Value pos = call(Q<"seq-position">, {prio, c});
      v.push_back({fixnump(pos) ? xfixnum(pos) : INT64_MAX / 2 + i, c});
    }
    std::stable_sort(v.begin(), v.end(), [](const auto& a, const auto& b) { return a.first < b.first; });
    i = 0;
    for (Value t = charsets; consp(t); t = XCDR(t)) xcons(t)->car = v[size_t(i++)].second;
    return charsets;
  });
}

}  // namespace el
