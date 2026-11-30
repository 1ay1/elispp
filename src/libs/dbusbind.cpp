// libs/dbusbind.cpp — dbusbind.c: D-Bus bindings (dbus--init-bus,
// dbus-get-unique-name, dbus-message-internal, dbus--fd-open/close,
// dbus--registered-fds). The marshalling, connection and dispatch code is
// GNU Emacs's own, included verbatim from libs/dbusbind_driver.inc
// (regenerate with tools/gen-dbusbind.py); this file supplies the small
// Emacs-API shim it uses. Incoming messages become `dbus-event' special
// events (kbd_buffer_store_event), run through special-event-map like
// read_char does.
#include <cinttypes>
#include <climits>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fcntl.h>
#include <gmp.h>
#include <poll.h>
#include <string>
#include <unistd.h>
#include <unordered_map>
#include "core/bignum.hpp"
#include "host/process.hpp"
#include "prims/defun.hpp"

#if ELISPP_HAVE_DBUS
#include <dbus/dbus.h>
#endif

namespace el {

void queue_special_event(Value ev);   // libs/inotify.cpp
extern int dbus_special_sources;      // counted by special_events_possible

#if ELISPP_HAVE_DBUS
namespace {

// ------------------------------------------------------------ Emacs shim
using Lisp_Object = Value;
using EMACS_INT = int64_t;
using std::min;

#define NILP(x) nilp(x)
#define EQ(a, b) ((a) == (b))
#define CONSP(x) consp(x)
#define STRINGP(x) stringp(x)
#define FIXNUMP(x) fixnump(x)
#define FIXNATP(x) (fixnump(x) && xfixnum(x) >= 0)
#define FLOATP(x) floatp(x)
#define INTEGERP(x) integerp(x)
#define FUNCTIONP(x) (!nilp(funcall_lisp(Q<"functionp">, {x})))
#define CAR_SAFE(x) car_safe_(x)
#define CDR_SAFE(x) cdr_safe_(x)
#define XFIXNAT(x) xfixnum(x)
#define XFLOAT_DATA(x) xfloat(x)
#define SSDATA(s) (reinterpret_cast<char*>(xstring(s)->data))
#define SBYTES(s) (xstring(s)->nbytes())
#define CHECK_STRING(x) check_string(x)
#define CHECK_SYMBOL(x) check_symbol(x)
#define CHECK_FIXNUM(x) check_fixnum(x)
#define CHECK_FIXNAT(x) do { if (!FIXNATP(x)) wrong_type(Q<"wholenump">, x); } while (0)
#define CHECK_NUMBER(x) do { if (!numberp(x)) wrong_type(Qnumberp, x); } while (0)
#define CHECK_CONS(x) do { if (!consp(x)) wrong_type(Qconsp, x); } while (0)
#define Qbooleanp Q<"booleanp">
#define wrong_type_argument(p, x) wrong_type(p, x)
#define INT_TO_INTEGER(n) make_integer(int64_t(n))
#define TYPE_MAXIMUM(t) std::numeric_limits<t>::max()
#define TYPE_MINIMUM(t) std::numeric_limits<t>::min()
#define DEFUN(lname, fname, sname, minargs, maxargs, intspec, ...) Lisp_Object fname
#define doc(...)
#define pD "t"
#define ENCODE_FILE(f) (f)
#define emacs_open(f, fl, m) ::open(f, (fl) | O_CLOEXEC, m)
#define emacs_close(fd) ::close(fd)
#define egetenv(n) getenv(n)
#define CALLN(f, ...) callnf(f, {__VA_ARGS__})
#define calln(f, ...) funcall_lisp(f, {__VA_ARGS__})
#define AUTO_STRING(name, str) Value name = make_string_auto(str)
#define string_overflow() error("Maximum string size exceeded")
#define message(...) do { char m_[1024]; snprintf(m_, sizeof m_, __VA_ARGS__); funcall_lisp(Q<"message">, {make_string_auto("%s"), make_string_auto(m_)}); } while (0)

#define Vdbus_debug find_symbol_value(Q<"dbus-debug">)
#define Vdbus_registered_objects_table find_symbol_value(Q<"dbus-registered-objects-table">)

inline Value car_safe_(Value x) { return consp(x) ? XCAR(x) : Qnil; }
inline Value cdr_safe_(Value x) { return consp(x) ? XCDR(x) : Qnil; }
Value build_string(const char* s) { return make_string_auto(s ? s : ""); }
Value make_string(const char* s, ptrdiff_t n) { return make_string_auto(std::string_view(s, size_t(n))); }
Value make_float(double d) { return el::make_float(d); }
Value list4(Value a, Value b, Value c, Value d) { return list({a, b, c, d}); }
Value Fcons(Value a, Value b) { return cons(a, b); }

// The F functions dbusbind.c calls, as Lisp function symbols.
#define Fformat Q<"format">
#define Fappend Q<"append">
Value callnf(Value fn, std::initializer_list<Value> args) { return funcall_lisp(fn, args); }
Value Fassoc(Value k, Value l, Value testfn) { return funcall_lisp(Q<"assoc">, {k, l, testfn}); }
Value Frassoc(Value k, Value l) { return funcall_lisp(Q<"rassoc">, {k, l}); }
Value Fdelete(Value e, Value l) { return funcall_lisp(Q<"delete">, {e, l}); }
Value Fnreverse(Value l) { return funcall_lisp(Q<"nreverse">, {l}); }
Value Fgethash(Value k, Value h, Value d) { return funcall_lisp(Q<"gethash">, {k, h, d}); }
Value Fputhash(Value k, Value v, Value h) { return funcall_lisp(Q<"puthash">, {k, v, h}); }
Value Fremhash(Value k, Value h) { return funcall_lisp(Q<"remhash">, {k, h}); }
Value Fkeywordp(Value x) { return funcall_lisp(Q<"keywordp">, {x}); }
Value Fstring_equal(Value a, Value b) { return funcall_lisp(Q<"string-equal">, {a, b}); }
Value Fexpand_file_name(Value f, Value d) { return funcall_lisp(Q<"expand-file-name">, {f, d}); }
Value Fput(Value s, Value p, Value v) { put(s, p, v); return v; }
[[noreturn]] void Fthrow(Value tag, Value v) { lisp_throw(tag, v); }
Value assoc_no_quit(Value k, Value l) { return funcall_lisp(Q<"assoc">, {k, l}); }
Value memq_no_quit(Value k, Value l) { return memq_value(k, l); }
double extract_float(Value x) { return xfloat(funcall_lisp(Q<"float">, {x})); }
[[noreturn]] void args_out_of_range_3(Value a, Value b, Value c) { xsignal3(Qargs_out_of_range, a, b, c); }
char* lispstpcpy(char* dst, Value s) {
  size_t n = size_t(xstring(s)->nbytes());
  memcpy(dst, xstring(s)->data, n + 1);
  return dst + n;
}

bool integer_to_intmax(Value x, intmax_t* out) {
  if (fixnump(x)) { *out = xfixnum(x); return true; }
  if (!bignump(x)) return false;
  mpz_t z;
  mpz_init(z);
  integer_to_mpz(x, z);
  bool ok = mpz_fits_slong_p(z);
  if (ok) *out = mpz_get_si(z);
  mpz_clear(z);
  return ok;
}
bool integer_to_uintmax(Value x, uintmax_t* out) {
  if (fixnump(x)) {
    if (xfixnum(x) < 0) return false;
    *out = uintmax_t(xfixnum(x));
    return true;
  }
  if (!bignump(x)) return false;
  mpz_t z;
  mpz_init(z);
  integer_to_mpz(x, z);
  bool ok = mpz_sgn(z) >= 0 && mpz_fits_ulong_p(z);
  if (ok) *out = mpz_get_ui(z);
  mpz_clear(z);
  return ok;
}
Value make_unsigned_integer(uint64_t v) {
  if (v <= uint64_t(INT64_MAX)) return make_integer(int64_t(v));
  mpz_t z;
  mpz_init_set_ui(z, v);
  Value r = make_bignum_from_mpz(z);
  mpz_clear(z);
  return r;
}
#undef INT_TO_INTEGER
template <class T> Value INT_TO_INTEGER(T n) {
  if constexpr (std::is_unsigned_v<T>) return make_unsigned_integer(uint64_t(n));
  else return make_integer(int64_t(n));
}

// Connections are stored as fixnum-encoded pointers (make_mint_ptr).
Value make_mint_ptr(void* p) { return make_integer(int64_t(reinterpret_cast<intptr_t>(p))); }
void* xmint_pointer(Value v) {
  intmax_t i = 0;
  integer_to_intmax(v, &i);
  return reinterpret_cast<void*>(intptr_t(i));
}

// The bus "data" pointers (XSYMBOL (bus) / XSTRING (bus)) identify a bus
// in its watch callbacks; the raw Value bits are stable (non-moving GC).
#define XSYMBOL(x) (reinterpret_cast<void*>(uintptr_t((x).bits)))
#define XSTRING(x) (reinterpret_cast<void*>(uintptr_t((x).bits)))

// keyboard.c: an event for the event queue.
enum { DBUS_EVENT = 1 };
struct input_event {
  int kind;
  Value frame_or_window = Qnil, arg = Qnil;
};
#define EVENT_INIT(e) ((e) = input_event{})
void kbd_buffer_store_event(input_event* e) {
  queue_special_event(cons(Q<"dbus-event">, e->arg));
}

// process.c add_read_fd / delete_read_fd: FD watches calling FUNC (fd, data).
struct FdWatch { int id; };
std::unordered_map<int, int> read_watches, write_watches;
void add_fd(std::unordered_map<int, int>& m, int fd, short ev, void (*func)(int, void*), void* data) {
  auto it = m.find(fd);
  if (it != m.end()) unregister_fd(it->second), --dbus_special_sources;
  m[fd] = register_fd(fd, ev, [func, data](int f, short) { func(f, data); });
  ++dbus_special_sources;
}
void del_fd(std::unordered_map<int, int>& m, int fd) {
  auto it = m.find(fd);
  if (it == m.end()) return;
  unregister_fd(it->second);
  --dbus_special_sources;
  m.erase(it);
}
void add_read_fd(int fd, void (*func)(int, void*), void* data) { add_fd(read_watches, fd, POLLIN, func, data); }
void add_write_fd(int fd, void (*func)(int, void*), void* data) { add_fd(write_watches, fd, POLLOUT, func, data); }
void delete_read_fd(int fd) { del_fd(read_watches, fd); }
void delete_write_fd(int fd) { del_fd(write_watches, fd); }

// eval.c internal_catch.
Value internal_catch(Value tag, Value (*func)(Value), Value arg) {
  HandlerState st;
  handlers.push_back({Handler::Catch, tag, Qnil});
  try {
    Value v = func(arg);
    handlers.resize(st.hand);
    return v;
  } catch (LispThrow& t) {
    if (!(t.tag == tag)) throw;
    Value v = t.value;
    st.restore();
    return v;
  }
}

#pragma clang diagnostic push
#pragma clang diagnostic ignored "-Wunused-function"
#pragma clang diagnostic ignored "-Wunused-variable"
#pragma clang diagnostic ignored "-Wunused-parameter"
#pragma clang diagnostic ignored "-Wsign-compare"
#pragma clang diagnostic ignored "-Wshorten-64-to-32"
#pragma clang diagnostic ignored "-Wformat-truncation"
#pragma clang diagnostic ignored "-Wimplicit-fallthrough"
#pragma clang diagnostic ignored "-Wdeprecated-declarations"
#include "libs/dbusbind_driver.inc"
#pragma clang diagnostic pop

}  // namespace
#endif  // ELISPP_HAVE_DBUS

int dbus_special_sources = 0;

EL_INIT_PRIO(init_dbusbind, 170) {
#if ELISPP_HAVE_DBUS
  // init_dbusbind: we do not want to abort.
  setenv("DBUS_FATAL_WARNINGS", "0", 1);
  staticpro(&xd_registered_buses);
  staticpro(&xd_registered_fds);
  xd_registered_buses = Qnil;
  xd_registered_fds = Qnil;

  register_subr("dbus--init-bus", [](Value* a, int64_t n) -> Value { return Fdbus__init_bus(a[0], n > 1 ? a[1] : Qnil); }, 1, 2);
  register_subr("dbus-get-unique-name", [](Value* a, int64_t) -> Value { return Fdbus_get_unique_name(a[0]); }, 1, 1);
  register_subr("dbus-message-internal", [](Value* a, int64_t n) -> Value { return Fdbus_message_internal(ptrdiff_t(n), a); }, 4, MANY);
  register_subr("dbus--fd-open", [](Value* a, int64_t) -> Value { return Fdbus__fd_open(a[0]); }, 1, 1);
  register_subr("dbus--fd-close", [](Value* a, int64_t) -> Value { return Fdbus__fd_close(a[0]); }, 1, 1);
  register_subr("dbus--registered-fds", [](Value*, int64_t) -> Value { return Fdbus__registered_fds(); }, 0, 0);

  put(Qdbus_error, Qerror_conditions, list2(Qdbus_error, Qerror));
  put(Qdbus_error, Qerror_message, make_string_auto("D-Bus error"));

  defvar_lisp("dbus-compiled-version", make_string_auto(DBUS_VERSION_STRING));
  {
    int major, minor, micro;
    dbus_get_version(&major, &minor, &micro);
    defvar_lisp("dbus-runtime-version",
                make_string_auto(std::to_string(major) + "." + std::to_string(minor) + "." + std::to_string(micro)));
  }
  defvar_lisp("dbus-message-type-invalid", el::make_fixnum(DBUS_MESSAGE_TYPE_INVALID));
  defvar_lisp("dbus-message-type-method-call", el::make_fixnum(DBUS_MESSAGE_TYPE_METHOD_CALL));
  defvar_lisp("dbus-message-type-method-return", el::make_fixnum(DBUS_MESSAGE_TYPE_METHOD_RETURN));
  defvar_lisp("dbus-message-type-error", el::make_fixnum(DBUS_MESSAGE_TYPE_ERROR));
  defvar_lisp("dbus-message-type-signal", el::make_fixnum(DBUS_MESSAGE_TYPE_SIGNAL));
  defvar_lisp("dbus-registered-objects-table",
              funcall_lisp(Q<"make-hash-table">, {Q<":test">, Qequal}));
  defvar_lisp("dbus-debug", Qnil);
  set_default(Q<"features">, cons(Q<"dbusbind">, default_value(Q<"features">)));
#endif
}

}  // namespace el
