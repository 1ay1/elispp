// host/host.cpp — the engine ↔ editor boundary.
//
// Every primitive that touches the display, the echo area, input or
// frames/windows lives here and delegates to elispp::Host. Nothing else in
// the engine may assume a display exists.
#include <poll.h>
#include <unistd.h>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <thread>
#include "elispp/elispp.hpp"
#include "gc/heap.hpp"
#include "prims/defun.hpp"
#include "prims/strings.hpp"
#include "editor/buffer.hpp"

namespace el {
void flush_output();
}

namespace elispp {

using namespace el;

// ------------------------------------------------------------ batch defaults
void Host::message(std::string_view text) {
  flush_output();
  fwrite(text.data(), 1, text.size(), stderr);
  fputc('\n', stderr);
  fflush(stderr);
}

std::optional<Value> Host::read_event(double timeout_s) {
  flush_output();
  if (timeout_s >= 0) {
    pollfd p{0, POLLIN, 0};
    if (poll(&p, 1, int(timeout_s * 1000)) <= 0) return std::nullopt;
  }
  unsigned char c;
  if (::read(0, &c, 1) != 1) return std::nullopt;
  return make_fixnum(c);
}

Value Host::selected_frame() { return Qnil; }
Value Host::selected_window() { return Qnil; }
Value Host::frame_list() { return Qnil; }

static Host default_host;
static Host* active_host = &default_host;
static std::vector<BufferObserver*> observers;
static Value current_message = Qnil;

Host& host() { return *active_host; }
void set_active_host(Host* h) { active_host = h ? h : &default_host; }
const std::vector<BufferObserver*>& buffer_observers() { return observers; }
void add_observer(BufferObserver* o) { observers.push_back(o); }
void remove_observer(BufferObserver* o) { std::erase(observers, o); }

}  // namespace elispp

namespace el {

void host_window_changed(Value frame) { elispp::host().window_changed(frame); }

using elispp::host;

static double seconds_arg(Value v) {
  if (fixnump(v)) return double(xfixnum(v));
  if (floatp(v)) return xfloat(v);
  if (nilp(v)) return 0;
  wrong_type(Qnumberp, v);
}

// funcall-with-delayed-message: the pending message is emitted once its
// deadline has passed, checked whenever output happens or the call returns.
struct DelayedMsg { double deadline; Value msg; bool shown; };
static std::vector<DelayedMsg> delayed_msgs;
static double now_s() {
  return std::chrono::duration<double>(std::chrono::steady_clock::now().time_since_epoch()).count();
}
static Value message_impl(Rest r);
static void flush_delayed() {
  if (delayed_msgs.empty()) return;
  double t = now_s();
  for (auto& d : delayed_msgs)
    if (!d.shown && t >= d.deadline) {
      d.shown = true;
      Value a[2] = {make_string_auto("%s"), d.msg};
      message_impl(Rest{a, 2});
    }
}

static Value message_impl(Rest r) {
  flush_delayed();
  if (r.n == 0 || nilp(r[0])) {
    elispp::current_message = Qnil;
    host().clear_message();
    return Qnil;
  }
  Value s = Fformat(r.p, r.n, true);
  elispp::current_message = s;
  Value mlm = find_symbol_value(Q<"message-log-max">);
  if (!nilp(mlm) && mlm != Qunbound) {
    GcRoot ks(s);
    Value mb = funcall_lisp(Q<"get-buffer">, {make_string_auto("*Messages*")});
    if (!nilp(mb)) {
      Value old = current_buffer_value();
      GcRoot ko(old);
      funcall_lisp(Q<"set-buffer">, {mb});
      size_t cnt = specpdl.size();
      specbind(Q<"inhibit-read-only">, Qt);
      try {
        funcall_lisp(Q<"goto-char">, {funcall_lisp(Q<"point-max">, {})});
        funcall_lisp(Q<"insert">, {s, make_string_auto("\n")});
      } catch (...) { unbind_to(cnt); funcall_lisp(Q<"set-buffer">, {old}); throw; }
      unbind_to(cnt);
      funcall_lisp(Q<"set-buffer">, {old});
    }
  }
  Value inhibit = find_symbol_value(Q<"inhibit-message">);
  if (nilp(inhibit) || inhibit == Qunbound) host().message(xstring(s)->sv());
  return s;
}

EL_INIT(init_host) {
  staticpro(&elispp::current_message);
  defvar_lisp("redisplay-dont-pause", Qt);
  defvar_lisp("inhibit-redisplay", Qnil);
  defvar_lisp("unread-command-events", Qnil);
  defvar_lisp("last-input-event", Qnil);
  defvar_lisp("last-command-event", Qnil);
  defvar_lisp("echo-keystrokes", make_fixnum(1));

  DEFUN("message", (Rest r) -> Value { return message_impl(r); });
  DEFUN("funcall-with-delayed-message", (Value timeout, Value msg, Value fn) -> Value {
    if (!stringp(msg)) wrong_type(Qstringp, msg);
    double d = seconds_arg(timeout);
    GcRoot keepm(msg);
    delayed_msgs.push_back({now_s() + d, msg, false});
    struct Pop { ~Pop() { delayed_msgs.pop_back(); } } pop;
    Value v = funcall(fn, nullptr, 0);
    GcRoot keep(v);
    return v;
  });
  DEFUN("current-message", () -> Value { return elispp::current_message; });
  DEFUN("ding", (Opt<Value> arg) -> Value { host().ding(); return Qnil; });
  DEFALIAS("beep", "ding");
  DEFUN("redisplay", (Opt<Value> force) -> Value {
    Value inhibit = find_symbol_value(Q<"inhibit-redisplay">);
    if (!nilp(inhibit) && !(inhibit == Qunbound)) return Qnil;
    host().redisplay(bool(force));
    return Qt;
  });
  DEFUN("force-mode-line-update", (Opt<Value> all) -> Value { return Qnil; });
  // Variable watcher Emacs attaches to display-affecting buffer-locals
  // (frame.el). The host learns about it through redisplay.
  DEFUN("set-buffer-redisplay", (Value sym, Value newval, Value op, Value where) -> Value { return Qnil; });
  DEFUN("input-pending-p", (Opt<Value> check_timers) -> bool { return host().input_pending(); });
  DEFUN("sleep-for", (Value secs, Opt<Value> ms) -> Value {
    double s = seconds_arg(secs) + (ms ? seconds_arg(*ms) / 1000.0 : 0);
    // Like Emacs: timers and process output keep running while sleeping.
    extern bool wait_events_for_sleep(double);
    using clock = std::chrono::steady_clock;
    auto end = clock::now() + std::chrono::duration<double>(s);
    while (s > 0) {
      wait_events_for_sleep(s);
      s = std::chrono::duration<double>(end - clock::now()).count();
    }
    return Qnil;
  });
  DEFUN("sit-for-internal-placeholder", () -> Value { return Qnil; });
  DEFUN("read-event", (Opt<Value> prompt, Opt<Value> inherit, Opt<Value> timeout) -> Value {
    Value unread = find_symbol_value(Q<"unread-command-events">);
    if (consp(unread)) {
      set_internal(Q<"unread-command-events">, XCDR(unread));
      return XCAR(unread);
    }
    if (prompt && stringp(*prompt)) host().message(xstring(*prompt)->sv());
    extern bool special_events_possible();
    extern bool handle_special_events();
    if (special_events_possible()) {
      // read_char: special events are run via special-event-map and do not
      // terminate the read.
      extern bool wait_events_for_sleep(double);
      using clock = std::chrono::steady_clock;
      double tmo = timeout ? seconds_arg(*timeout) : -1.0;
      auto end = clock::now() + std::chrono::duration<double>(tmo < 0 ? 1e9 : tmo);
      for (;;) {
        handle_special_events();
        if (std::optional<Value> ev = host().read_event(0)) {
          set_internal(Q<"last-input-event">, *ev);
          return *ev;
        }
        double rem = std::chrono::duration<double>(end - clock::now()).count();
        if (rem <= 0) return Qnil;
        wait_events_for_sleep(std::min(rem, 0.05));
        if (!special_events_possible()) break;
      }
    }
    std::optional<Value> ev = host().read_event(timeout ? seconds_arg(*timeout) : -1.0);
    if (!ev) return Qnil;
    set_internal(Q<"last-input-event">, *ev);
    return *ev;
  });
  DEFUN("read-char", (Opt<Value> prompt, Opt<Value> inherit, Opt<Value> timeout) -> Value {
    return funcall_lisp(Q<"read-event">, {prompt.value_or(Qnil), inherit.value_or(Qnil), timeout.value_or(Qnil)});
  });
  DEFUN("read-char-exclusive", (Opt<Value> prompt, Opt<Value> inherit, Opt<Value> timeout) -> Value {
    for (;;) {
      Value e = funcall_lisp(Q<"read-event">, {prompt.value_or(Qnil), inherit.value_or(Qnil), timeout.value_or(Qnil)});
      if (nilp(e) || fixnump(e)) return e;
    }
  });
  DEFUN("terminal-name", (Opt<Value> t) -> Value { return make_string_auto("initial_terminal"); });
  DEFUN("internal--before-save-selected-window", () -> Value {
    // (SELECTED-WINDOW . ((FRAME . FRAME-SELECTED-WINDOW)...)) like window.c.
    Value alist = Qnil;
    for (Value l = funcall_lisp(Q<"frame-list">, {}); consp(l); l = XCDR(l))
      alist = cons(cons(XCAR(l), funcall_lisp(Q<"frame-selected-window">, {XCAR(l)})), alist);
    return cons(funcall_lisp(Q<"selected-window">, {}), alist);
  });
  DEFUN("internal--after-save-selected-window", (Value state) -> Value {
    for (Value l = cdr(state); consp(l); l = XCDR(l)) {
      Value f = car(XCAR(l)), w = cdr(XCAR(l));
      if (!nilp(funcall_lisp(Q<"frame-live-p">, {f})) && !nilp(funcall_lisp(Q<"window-live-p">, {w})))
        funcall_lisp(Q<"set-frame-selected-window">, {f, w, Qt});
    }
    Value w = car(state);
    if (!nilp(funcall_lisp(Q<"window-live-p">, {w}))) funcall_lisp(Q<"select-window">, {w, Qt});
    return Qnil;
  });
}

}  // namespace el
