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

// Accepts nil (now), a number, (HI LO US PS), or (TICKS . HZ).
static bool lisp_time(Value t, int64_t* sec, int64_t* ns) {
  using namespace std::chrono;
  if (nilp(t)) {
    auto now = duration_cast<nanoseconds>(system_clock::now().time_since_epoch()).count();
    *sec = now / 1000000000;
    *ns = now % 1000000000;
    return true;
  }
  if (fixnump(t)) { *sec = xfixnum(t); *ns = 0; return true; }
  if (floatp(t)) {
    double d = xfloat(t);
    *sec = int64_t(std::floor(d));
    *ns = int64_t((d - std::floor(d)) * 1e9);
    return true;
  }
  if (consp(t) && fixnump(XCAR(t)) && fixnump(XCDR(t))) {   // (TICKS . HZ)
    int64_t hz = xfixnum(XCDR(t));
    if (hz <= 0) return false;
    *sec = xfixnum(XCAR(t)) / hz;
    *ns = (xfixnum(XCAR(t)) % hz) * 1000000000 / hz;
    return true;
  }
  if (consp(t) && fixnump(XCAR(t))) {
    int64_t hi = xfixnum(XCAR(t));
    Value r = XCDR(t);
    int64_t lo = consp(r) ? xfixnum(car(r)) : fixnump(r) ? xfixnum(r) : 0;
    int64_t us = consp(r) && consp(XCDR(r)) ? xfixnum(car(XCDR(r))) : 0;
    int64_t ps = consp(r) && consp(XCDR(r)) && consp(XCDR(XCDR(r))) ? xfixnum(car(XCDR(XCDR(r)))) : 0;
    *sec = hi * 65536 + lo;
    *ns = us * 1000 + ps / 1000;
    return true;
  }
  return false;
}

static int64_t time_arg_sec(Value t, int64_t* ns) {
  int64_t s;
  if (!lisp_time(t, &s, ns)) error("Invalid time specification");
  return s;
}

static bool zone_utc(Value zone) { return zone == Qt || (stringp(zone) && xstring(zone)->sv() == "UTC0"); }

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
  DEFUN("current-time", () -> Value {
    int64_t s, ns;
    lisp_time(Qnil, &s, &ns);
    if (!nilp(find_symbol_value(Q<"current-time-list">))) return time_to_lisp(s, ns);
    return cons(make_integer(s * 1000000000 + ns), make_fixnum(1000000000));
  });
  DEFUN("time-convert", (Value t, Opt<Value> form) -> Value {
    int64_t ns, s = time_arg_sec(t, &ns);
    Value f = form.value_or(Qnil);
    if (f == Q<"integer">) return make_integer(s);
    if (f == Q<"list">) return time_to_lisp(s, ns);
    if (fixnump(f)) {
      int64_t hz = xfixnum(f);
      return cons(make_integer(s * hz + ns * hz / 1000000000), f);
    }
    if (f == Qt) return cons(make_integer(s * 1000000000 + ns), make_fixnum(1000000000));
    if (nilp(f) && consp(t)) return t;
    return cons(make_integer(s * 1000000000 + ns), make_fixnum(1000000000));
  });
  DEFUN("float-time", (Opt<Value> t) -> double {
    int64_t ns, s = time_arg_sec(t.value_or(Qnil), &ns);
    return double(s) + double(ns) / 1e9;
  });
  DEFUN("time-add", (Value a, Value b) -> Value {
    int64_t na, nb, sa = time_arg_sec(a, &na), sb = time_arg_sec(b, &nb);
    int64_t ns = na + nb, s = sa + sb + ns / 1000000000;
    ns %= 1000000000;
    if (floatp(a) || floatp(b)) return make_float(double(s) + double(ns) / 1e9);
    return time_to_lisp(s, ns);
  });
  DEFUN("time-subtract", (Value a, Value b) -> Value {
    int64_t na, nb, sa = time_arg_sec(a, &na), sb = time_arg_sec(b, &nb);
    int64_t s = sa - sb, ns = na - nb;
    if (ns < 0) { ns += 1000000000; --s; }
    if (floatp(a) || floatp(b)) return make_float(double(s) + double(ns) / 1e9);
    return time_to_lisp(s, ns);
  });
  DEFUN("time-less-p", (Value a, Value b) -> bool {
    int64_t na, nb, sa = time_arg_sec(a, &na), sb = time_arg_sec(b, &nb);
    return sa < sb || (sa == sb && na < nb);
  });
  DEFUN("time-equal-p", (Value a, Value b) -> bool {
    int64_t na, nb, sa = time_arg_sec(a, &na), sb = time_arg_sec(b, &nb);
    return sa == sb && na == nb;
  });
  DEFUN("format-time-string", (Str fmt, Opt<Value> t, Opt<Value> zone) -> Value {
    int64_t ns, s = time_arg_sec(t.value_or(Qnil), &ns);
    time_t tt = time_t(s);
    struct tm tmv;
    if (zone && zone_utc(*zone)) gmtime_r(&tt, &tmv);
    else localtime_r(&tt, &tmv);
    // Handle Emacs's %N (nanoseconds) and %3N style extensions ourselves.
    std::string f(fmt->sv()), pre;
    for (size_t i = 0; i < f.size(); ++i) {
      if (f[i] == '%' && i + 1 < f.size()) {
        size_t j = i + 1;
        int width = 0;
        while (j < f.size() && f[j] >= '0' && f[j] <= '9') width = width * 10 + (f[j++] - '0');
        if (j < f.size() && f[j] == 'N') {
          char buf[16];
          snprintf(buf, sizeof buf, "%09lld", (long long)ns);
          pre += std::string(buf).substr(0, width ? size_t(width) : 9);
          i = j;
          continue;
        }
      }
      pre.push_back(f[i]);
    }
    char out[1024];
    size_t n = strftime(out, sizeof out, pre.c_str(), &tmv);
    return make_string_auto(std::string_view(out, n));
  });
  DEFUN("decode-time", (Opt<Value> t, Opt<Value> zone, Opt<Value> form) -> Value {
    int64_t ns, s = time_arg_sec(t.value_or(Qnil), &ns);
    time_t tt = time_t(s);
    struct tm tmv;
    bool utc = zone && zone_utc(*zone);
    if (utc) gmtime_r(&tt, &tmv);
    else localtime_r(&tt, &tmv);
    return list({make_fixnum(tmv.tm_sec), make_fixnum(tmv.tm_min), make_fixnum(tmv.tm_hour), make_fixnum(tmv.tm_mday),
                 make_fixnum(tmv.tm_mon + 1), make_fixnum(tmv.tm_year + 1900), make_fixnum(tmv.tm_wday),
                 boolv(tmv.tm_isdst > 0), make_fixnum(utc ? 0 : tmv.tm_gmtoff)});
  });
  DEFUN("encode-time", (Value t, Rest r) -> Value {
    Value l = consp(t) ? t : Qnil;
    if (!consp(t)) {
      l = cons(t, Qnil);
      Value tail = l;
      for (Value x : r) { Value c = cons(x, Qnil); xcons(tail)->cdr = c; tail = c; }
    }
    struct tm tmv{};
    tmv.tm_sec = int(xfixnum(nth_value(make_fixnum(0), l)));
    tmv.tm_min = int(xfixnum(nth_value(make_fixnum(1), l)));
    tmv.tm_hour = int(xfixnum(nth_value(make_fixnum(2), l)));
    tmv.tm_mday = int(xfixnum(nth_value(make_fixnum(3), l)));
    tmv.tm_mon = int(xfixnum(nth_value(make_fixnum(4), l))) - 1;
    tmv.tm_year = int(xfixnum(nth_value(make_fixnum(5), l))) - 1900;
    tmv.tm_isdst = -1;
    Value zone = nth_value(make_fixnum(8), l);
    time_t tt = zone_utc(zone) || (fixnump(zone) && xfixnum(zone) == 0) ? timegm(&tmv) : mktime(&tmv);
    return time_to_lisp(int64_t(tt), 0);
  });
  DEFUN("current-time-string", (Opt<Value> t, Opt<Value> zone) -> Value {
    int64_t ns, s = time_arg_sec(t.value_or(Qnil), &ns);
    time_t tt = time_t(s);
    struct tm tmv;
    if (zone && zone_utc(*zone)) gmtime_r(&tt, &tmv);
    else localtime_r(&tt, &tmv);
    char out[64];
    strftime(out, sizeof out, "%a %b %e %H:%M:%S %Y", &tmv);
    return make_string_auto(out);
  });
  DEFUN("current-time-zone", (Opt<Value> t, Opt<Value> zone) -> Value {
    time_t tt = time(nullptr);
    struct tm tmv;
    localtime_r(&tt, &tmv);
    return list2(make_fixnum(tmv.tm_gmtoff), make_string_auto(tmv.tm_zone ? tmv.tm_zone : "UTC"));
  });
  DEFUN("set-time-zone-rule", (Value z) -> Value { return Qnil; });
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
  DEFUN("recent-keys", (Opt<Value> cmds) -> Value { return make_vector(0, Qnil); });
  DEFUN("this-command-keys", () -> Value { return make_string("", false); });
  DEFUN("this-command-keys-vector", () -> Value { return make_vector(0, Qnil); });
  DEFUN("current-idle-time", () -> Value { return Qnil; });
  DEFUN("waiting-for-user-input-p", () -> bool { return false; });
  DEFUN("daemonp", () -> bool { return false; });
  DEFUN("display-graphic-p-internal-placeholder", () -> Value { return Qnil; });
}

}  // namespace el
