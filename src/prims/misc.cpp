// prims/misc.cpp — assorted C primitives Emacs's preloaded Lisp needs.
#include <langinfo.h>
#include <sys/stat.h>
#include <unistd.h>
#include <chrono>
#include <cmath>
#include <ctime>
#include "editor/buffer.hpp"
#include "libs/treesit.hpp"
#include "prims/defun.hpp"
#include "prims/strings.hpp"

namespace el {

// search.c find_newline (from point): find |CNT| newlines forward (CNT > 0)
// or backward (CNT < 0). Returns the position just past the last newline
// found (for backward scans, the start of the line after it), or the
// accessible limit if fewer were found; *COUNTED is how many were found.
static int64_t find_newline(BufferObj* b, int64_t from, int64_t cnt, int64_t* counted) {
  *counted = 0;
  int64_t p = from;
  if (cnt > 0) {
    while ((p = next_newline(b, p, b->zv)) < b->zv) {
      ++p;
      if (++*counted == cnt) return p;
    }
    return b->zv;
  }
  while (p > b->begv) {
    const int64_t nl = prev_newline(b, p, b->begv);
    if (nl < b->begv) break;
    if (++*counted == -cnt) return nl + 1;
    p = nl;
  }
  return b->begv;
}

static int64_t clip_count(Value n, int64_t dflt, int64_t adjust) {
  if (nilp(n)) return dflt;
  if (fixnump(n)) return xfixnum(n) + adjust;
  if (!integerp(n)) wrong_type(Qintegerp, n);
  return nilp(funcall_lisp(Q<"natnump">, {n})) ? INT64_MIN / 4 : INT64_MAX / 4;
}

// editfns.c bol: COUNT = N - 1; scan_newline_from_point.
static int64_t bol(Value n, int64_t* out_count) {
  BufferObj* b = current_buffer();
  int64_t count = clip_count(n, 0, -1), counted;
  if (out_count) *out_count = count;
  return count <= 0 ? find_newline(b, b->pt, count - 1, &counted) : find_newline(b, b->pt, count, &counted);
}

// editfns.c eol: find_before_next_newline (PT, 0, count - (count <= 0)).
static int64_t eol(Value n) {
  BufferObj* b = current_buffer();
  int64_t count = clip_count(n, 1, 0);
  int64_t cnt = count - (count <= 0), counted;
  int64_t pos = find_newline(b, b->pt, cnt, &counted);
  if (counted == (cnt < 0 ? -cnt : cnt)) pos--;
  return pos;
}

static Value line_beginning_position(Value n) {
  int64_t count, pos = bol(n, &count);
  return funcall_lisp(Q<"constrain-to-field">, {make_fixnum(pos), make_fixnum(current_buffer()->pt),
                                                count != 0 ? Qt : Qnil, Qt, Qnil});
}
static Value line_end_position(Value n) {
  return funcall_lisp(Q<"constrain-to-field">,
                      {make_fixnum(eol(n)), make_fixnum(current_buffer()->pt), Qnil, Qt, Qnil});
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
    Value v = n.value_or(Qnil);
    if (!nilp(v) && !fixnump(v)) wrong_type(Qfixnump, v);
    current_buffer()->pt = xfixnum(line_beginning_position(v));
    return Qnil;
  });
  DEFUN("end-of-line", (Opt<Value> n) -> Value {
    Value v = n.value_or(Qnil);
    if (!nilp(v) && !fixnump(v)) wrong_type(Qfixnump, v);
    current_buffer()->pt = xfixnum(line_end_position(v));
    return Qnil;
  });
  DEFUN("pos-bol", (Opt<Value> n) -> int64_t { return bol(n.value_or(Qnil), nullptr); });
  DEFUN("pos-eol", (Opt<Value> n) -> int64_t { return eol(n.value_or(Qnil)); });
  DEFUN("line-beginning-position", (Opt<Value> n) -> Value { return line_beginning_position(n.value_or(Qnil)); });
  DEFUN("line-end-position", (Opt<Value> n) -> Value { return line_end_position(n.value_or(Qnil)); });
  DEFUN("line-number-at-pos", (Opt<Value> pos, Opt<Value> absolute) -> int64_t {
    BufferObj* b = current_buffer();
    int64_t p = pos && !nilp(*pos) ? position_arg(*pos) : b->pt;
    bool abs = absolute && !nilp(*absolute);
    int64_t start = abs ? 1 : b->begv, n = 1;
    // fns.c: position outside the (accessible or whole) buffer is an error.
    if (p < start || p > (abs ? b->z() : b->zv)) xsignal3(Qargs_out_of_range, make_fixnum(p), make_fixnum(start), make_fixnum(abs ? b->z() : b->zv));
    if (start > 1) n -= buf_line_at(b, start) - 1;
    return n + buf_line_at(b, p) - 1;
  });
  DEFUN("count-lines-placeholder", () -> Value { return Qnil; });
  DEFUN("documentation-stringp", (Value s) -> bool {
    return stringp(s) || fixnump(s) || (consp(s) && stringp(car(s)) && fixnump(cdr(s)));
  });
  DEFUN("get-load-suffixes", () -> Value {
    // (no ".so": there is no `module-load' here, and a module beside its .el must not be read as Lisp)
    return list({make_string_auto(".elc"), make_string_auto(".elc.gz"),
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
  DEFUN("current-idle-time", () -> Value {
    extern double current_idle_seconds();
    const double s = current_idle_seconds();
    if (s < 0) return Qnil;
    return funcall_lisp(Q<"seconds-to-time">, {make_float(s)});
  });
  DEFUN("waiting-for-user-input-p", () -> bool { return false; });
  DEFUN("daemonp", () -> bool { return false; });
  DEFUN("display-graphic-p-internal-placeholder", () -> Value { return Qnil; });
}

}  // namespace el
