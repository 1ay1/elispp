// prims/misc.cpp — assorted C primitives Emacs's preloaded Lisp needs.
#include <langinfo.h>
#include <sys/stat.h>
#include <unistd.h>
#include <chrono>
#include <cmath>
#include <ctime>
#include "editor/buffer.hpp"
#include "prims/defun.hpp"
#include "prims/strings.hpp"

namespace el {

static int64_t line_edge(int64_t n, bool end) {
  BufferObj* b = current_buffer();
  int64_t p = b->pt;
  auto at = [&](int64_t q) { return b->text[size_t(q - 1)]; };
  if (!end) {
    // Like forward-line (N-1) then to line start, but without moving point.
    int64_t k = n - 1;
    while (k > 0 && p < b->zv) { while (p < b->zv && at(p) != U'\n') ++p; if (p < b->zv) ++p; --k; }
    while (k < 0 && p > b->begv) { while (p > b->begv && at(p - 1) != U'\n') --p; if (p > b->begv) --p; ++k; }
    while (p > b->begv && at(p - 1) != U'\n') --p;
    return p;
  }
  int64_t k = n - 1;
  while (k > 0 && p < b->zv) { while (p < b->zv && at(p) != U'\n') ++p; if (p < b->zv) ++p; --k; }
  while (k < 0 && p > b->begv) { while (p > b->begv && at(p - 1) != U'\n') --p; if (p > b->begv) --p; ++k; }
  while (p < b->zv && at(p) != U'\n') ++p;
  return p;
}

static Value time_to_lisp(int64_t sec, int64_t ns) {
  return list({make_fixnum(sec >> 16), make_fixnum(sec & 0xFFFF), make_fixnum(ns / 1000), make_fixnum((ns % 1000) * 1000)});
}

EL_INIT(init_misc) {
  defvar_lisp("dump-mode", Qnil);
  defvar_lisp("help-char", make_fixnum(8));
  defvar_lisp("help-event-list", Qnil);
  defvar_lisp("help-form", Qnil);
  defvar_lisp("prefix-help-command", Qnil);
  defvar_lisp("blink-matching-paren", Qt);
  defvar_lisp("blink-matching-delay", make_fixnum(1));
  defvar_lisp("file-name-version-regexp-placeholder", Qnil);
  defvar_lisp("system-messages-locale", Qnil);
  defvar_lisp("system-time-locale", Qnil);
  defvar_lisp("current-time-list", Qt);

  DEFUN("beginning-of-line", (Opt<Value> n) -> Value {
    current_buffer()->pt = line_edge(n ? as<Fixnum>(*n).get() : 1, false);
    return Qnil;
  });
  DEFUN("end-of-line", (Opt<Value> n) -> Value {
    current_buffer()->pt = line_edge(n ? as<Fixnum>(*n).get() : 1, true);
    return Qnil;
  });
  DEFUN("pos-bol", (Opt<Value> n) -> int64_t { return line_edge(n ? as<Fixnum>(*n).get() : 1, false); });
  DEFUN("pos-eol", (Opt<Value> n) -> int64_t { return line_edge(n ? as<Fixnum>(*n).get() : 1, true); });
  DEFUN("line-number-at-pos", (Opt<Value> pos, Opt<Value> absolute) -> int64_t {
    BufferObj* b = current_buffer();
    int64_t p = pos && !nilp(*pos) ? position_arg(*pos) : b->pt;
    bool abs = absolute && !nilp(*absolute);
    int64_t start = abs ? 1 : b->begv, n = 1;
    // fns.c: position outside the (accessible or whole) buffer is an error.
    if (p < start || p > (abs ? b->z() : b->zv)) xsignal3(Qargs_out_of_range, make_fixnum(p), make_fixnum(start), make_fixnum(abs ? b->z() : b->zv));
    for (int64_t q = start; q < p && q < b->z(); ++q) if (b->text[size_t(q - 1)] == U'\n') ++n;
    return n;
  });
  DEFUN("count-lines-placeholder", () -> Value { return Qnil; });
  DEFUN("documentation-stringp", (Value s) -> bool {
    return stringp(s) || fixnump(s) || (consp(s) && stringp(car(s)) && fixnump(cdr(s)));
  });
  DEFUN("get-load-suffixes", () -> Value {
    return list({make_string_auto(".so"), make_string_auto(".elc"), make_string_auto(".elc.gz"),
                 make_string_auto(".el"), make_string_auto(".el.gz")});
  });
  DEFUN("frame-or-buffer-changed-p", (Opt<Value> var) -> bool { return true; });
  DEFUN("locale-info", (Value item) -> Value {
    if (item == Q<"codeset">) return make_string_auto("UTF-8");
    if (item == Q<"paper">) return list2(make_fixnum(210), make_fixnum(297));
    return Qnil;
  });
  DEFUN("current-cpu-time", () -> Value {
    struct timespec ts;
    clock_gettime(CLOCK_PROCESS_CPUTIME_ID, &ts);
    return cons(make_integer(int64_t(ts.tv_sec) * 1000000000 + ts.tv_nsec), make_fixnum(1000000000));
  });
  DEFUN("get-internal-run-time", () -> Value {
    struct timespec ts;
    clock_gettime(CLOCK_PROCESS_CPUTIME_ID, &ts);
    return time_to_lisp(ts.tv_sec, ts.tv_nsec);
  });
  DEFUN("emacs-uptime-placeholder", () -> Value { return Qnil; });
  DEFUN("file-name-case-insensitive-p", (Value f) -> bool { return false; });
  DEFUN("file-modes", (Str f, Opt<Value> flag) -> Value {
    extern std::string expand_file_name(std::string, std::string);
    struct stat st;
    if (stat(expand_file_name(std::string(f->sv()), "").c_str(), &st) != 0) return Qnil;
    return make_fixnum(st.st_mode & 07777);
  });
  DEFUN("default-file-modes", () -> int64_t {
    mode_t m = umask(0);
    umask(m);
    return 0777 & ~m;
  });
  DEFUN("set-default-file-modes", (Int64 m) -> Value { umask(mode_t(~m.get() & 0777)); return Qnil; });
  DEFUN("file-system-info", (Value f) -> Value { return Qnil; });
  DEFUN("internal-set-font-selection-order", (Value order) -> Value { return Qnil; });
  DEFUN("internal-set-alternative-font-family-alist", (Value a) -> Value { return a; });
  DEFUN("internal-set-alternative-font-registry-alist", (Value a) -> Value { return a; });
  DEFUN("char-resolve-modifiers", (Value c) -> Value { return c; });
  DEFUN("this-command-keys", () -> Value { return make_string("", false); });
  DEFUN("this-command-keys-vector", () -> Value { return make_vector(0, Qnil); });
  DEFUN("current-idle-time", () -> Value { return Qnil; });
  DEFUN("waiting-for-user-input-p", () -> bool { return false; });
  DEFUN("daemonp", () -> bool { return false; });
  DEFUN("display-graphic-p-internal-placeholder", () -> Value { return Qnil; });
}

}  // namespace el
