// host/host.cpp — the engine ↔ editor boundary.
//
// Every primitive that touches the display, the echo area, input or
// frames/windows lives here and delegates to elispp::Host. Nothing else in
// the engine may assume a display exists.
#include <poll.h>
#include <unistd.h>
#include <chrono>
#include <cstdlib>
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
extern bool noninteractive_need_newline;   // io/print.cpp
}

namespace elispp {

using namespace el;

// ------------------------------------------------------------ batch defaults
void Host::message(std::string_view text) {
  flush_output();
  if (noninteractive_need_newline) fputc('\n', stderr);
  noninteractive_need_newline = false;
  fwrite(text.data(), 1, text.size(), stderr);
  fputc('\n', stderr);
  fflush(stderr);
}

void Host::kill_emacs(int code) { std::_Exit(code); }

void Host::clear_message() {
  flush_output();
  if (noninteractive_need_newline) fputc('\n', stderr);
  noninteractive_need_newline = false;
  fputc('\n', stderr);
  fflush(stderr);
}

static bool batch_input_eof = false;

std::optional<Value> Host::read_event(double timeout_s) {
  flush_output();
  if (batch_input_eof) return std::nullopt;
  if (timeout_s >= 0) {
    pollfd p{0, POLLIN, 0};
    if (poll(&p, 1, int(timeout_s * 1000)) <= 0) return std::nullopt;
  }
  unsigned char c;
  ssize_t r = ::read(0, &c, 1);
  if (r == 0) batch_input_eof = true;
  if (r != 1) return std::nullopt;
  return make_fixnum(c);
}
bool host_input_eof() { return batch_input_eof; }

Value Host::selected_frame() { return Qnil; }
Value Host::selected_window() { return Qnil; }
Value Host::frame_list() { return Qnil; }
Value Host::image_query(Value, Value, Value, Value) { return Qnil; }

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

// xdisp.c message_dolog: append S and a newline to the messages buffer,
// collapsing a repeat of the previous line into " [N times]" and trimming
// to `message-log-max' lines. Point/narrowing of that buffer are kept.
static void message_dolog(Value s) {
  Value mlm = find_symbol_value(Q<"message-log-max">);
  if (nilp(mlm) || mlm == Qunbound) return;
  // Like xdisp.c, use the primitives themselves: advice on goto-char,
  // insert, ... must not see (or recurse through) message logging.
  auto call = [](Value f, std::initializer_list<Value> a) {
    extern Value primitive_function(std::string_view name);   // runtime/control.cpp
    return funcall_lisp(primitive_function(symbol_name(f)), a);
  };
  Value name = find_symbol_value(Q<"messages-buffer-name">);
  if (!stringp(name)) {
    name = make_string_auto("*Messages*");
    set_internal(Q<"messages-buffer-name">, name);
  }
  GcRoot ks(s), kn(name);
  Value old = current_buffer_value();
  GcRoot ko(old);
  Value old_deactivate = find_symbol_value(Q<"deactivate-mark">);
  GcRoot kd(old_deactivate);
  bool newbuffer = nilp(call(Q<"get-buffer">, {name}));
  call(Q<"set-buffer">, {call(Q<"get-buffer-create">, {name, Qnil})});
  size_t cnt = specpdl.size();
  try {
    if (newbuffer && !nilp(call(Q<"fboundp">, {Q<"messages-buffer-mode">}))) call(Q<"messages-buffer-mode">, {});
    set_internal(Q<"buffer-undo-list">, Qt);
    specbind(Q<"inhibit-read-only">, Qt);
    specbind(Q<"inhibit-modification-hooks">, Qt);
    int64_t pt = xfixnum(call(Q<"point">, {})), z = xfixnum(call(Q<"buffer-size">, {})) + 1;
    int64_t begv = xfixnum(call(Q<"point-min">, {})), zv = xfixnum(call(Q<"point-max">, {}));
    bool point_at_end = pt == z, zv_at_end = zv == z;
    Value mpt = call(Q<"copy-marker">, {make_fixnum(pt)}), mbeg = call(Q<"copy-marker">, {make_fixnum(begv)}),
          mzv = call(Q<"copy-marker">, {make_fixnum(zv)});
    GcRoot k1(mpt), k2(mbeg), k3(mzv);
    call(Q<"widen">, {});
    call(Q<"goto-char">, {call(Q<"point-max">, {})});
    call(Q<"insert">, {s, make_string_auto("\n")});
    // message_log_check_duplicate on the last two lines.
    int64_t this_bol_c = xfixnum(call(Q<"line-beginning-position">, {make_fixnum(0)}));
    int64_t prev_bol_c = xfixnum(call(Q<"line-beginning-position">, {make_fixnum(-1)}));
    Value text = call(Q<"buffer-substring-no-properties">, {make_fixnum(prev_bol_c), call(Q<"point-max">, {})});
    GcRoot kt(text);
    std::string_view t = xstring(text)->sv();
    size_t this_bol = t.size() - 1;
    while (this_bol > 0 && t[this_bol - 1] != '\n') --this_bol;
    if (this_bol_c > 1 && this_bol > 0) {
      size_t prev_bol = 0;
      std::string_view p1 = t.substr(prev_bol, this_bol - prev_bol), p2 = t.substr(this_bol);
      size_t len = p2.size() - 1;
      int64_t dups = -1;
      bool seen_dots = false;
      for (size_t i = 0; i < len; ++i) {
        if (i >= 3 && p1[i - 3] == '.' && p1[i - 2] == '.' && p1[i - 1] == '.') seen_dots = true;
        if (i >= p1.size() || p1[i] != p2[i]) { dups = seen_dots; break; }
      }
      if (dups < 0) {
        std::string_view rest = len < p1.size() ? p1.substr(len) : std::string_view{};
        dups = 0;
        if (rest == "\n") dups = 2;
        else if (rest.starts_with(" [")) {
          char* end;
          std::string r(rest.substr(2));
          long long n = strtoll(r.c_str(), &end, 10);
          if (n > 0 && std::string_view(end).starts_with(" times]\n")) dups = n + 1;
        }
      }
      if (dups) {
        call(Q<"delete-region">, {make_fixnum(prev_bol_c), make_fixnum(this_bol_c)});
        if (dups > 1) {
          call(Q<"goto-char">, {make_fixnum(xfixnum(call(Q<"point-max">, {})) - 1)});
          call(Q<"insert">, {make_string_auto(" [" + std::to_string(dups) + " times]")});
        }
      }
    }
    if (fixnump(mlm) && xfixnum(mlm) >= 0) {
      call(Q<"goto-char">, {call(Q<"point-max">, {})});
      call(Q<"forward-line">, {make_fixnum(-xfixnum(mlm))});
      call(Q<"delete-region">, {make_fixnum(1), call(Q<"point">, {})});
    }
    int64_t nz = xfixnum(call(Q<"point-max">, {}));
    call(Q<"narrow-to-region">, {mbeg, zv_at_end ? make_fixnum(nz) : mzv});
    call(Q<"goto-char">, {point_at_end ? make_fixnum(nz) : mpt});
    for (Value m : {mpt, mbeg, mzv}) call(Q<"set-marker">, {m, Qnil});
  } catch (...) {
    unbind_to(cnt);
    call(Q<"set-buffer">, {old});
    throw;
  }
  unbind_to(cnt);
  call(Q<"set-buffer">, {old});
  set_internal(Q<"deactivate-mark">, old_deactivate);
}

static Value message_impl(Rest r) {
  flush_delayed();
  // xdisp.c: in batch mode messages go to stderr and never reach the echo
  // area, so current-message stays nil; (message nil) prints an empty line
  // unless cursor-in-echo-area.
  bool batch = !nilp(find_symbol_value(Q<"noninteractive">));
  // editfns.c Fmessage: nil or an empty format string clears the echo area
  // (and logs nothing).
  if (r.n == 0 || nilp(r[0]) || (stringp(r[0]) && xstring(r[0])->nbytes() == 0)) {
    elispp::current_message = Qnil;
    Value ciea = find_symbol_value(Q<"cursor-in-echo-area">);
    Value inh = find_symbol_value(Q<"inhibit-message">);
    if ((nilp(inh) || inh == Qunbound) && (!batch || nilp(ciea) || ciea == Qunbound)) host().clear_message();
    return Qnil;
  }
  Value s = Fformat(r.p, r.n, true);
  message_dolog(s);
  // xdisp.c message3: with inhibit-message the text is logged only; the echo
  // area (and so current-message) keeps what it showed
  Value inhibit = find_symbol_value(Q<"inhibit-message">);
  if (!nilp(inhibit) && inhibit != Qunbound) return s;
  elispp::current_message = batch ? Qnil : s;
  host().message(xstring(s)->sv());
  return s;
}

// ------------------------------------------------------------ recent keys
// keyboard.c's recent_keys ring, sized by `lossage-size'.
static constexpr int64_t MIN_NUM_RECENT_KEYS = 100, MAX_NUM_RECENT_KEYS = INT32_MAX / 64;
static Value recent_keys = Qnil;
static int64_t recent_keys_index = 0, total_keys = 0, lossage_limit = 300;

static void record_char(Value c) {
  Vector* v = xvector(recent_keys);
  v->items()[recent_keys_index] = c;
  if (++recent_keys_index >= lossage_limit) recent_keys_index = 0;
  if (total_keys < lossage_limit) ++total_keys;
}

static void update_recent_keys(int64_t new_size, int64_t kept_keys) {
  int64_t osize = int64_t(xvector(recent_keys)->size);
  Value v = make_vector(new_size, Qnil);
  for (int64_t i = 0; i < kept_keys; ++i) {
    int64_t idx = recent_keys_index - kept_keys + i;
    while (idx < 0) idx += osize;
    xvector(v)->items()[i] = xvector(recent_keys)->items()[idx];
  }
  recent_keys = v;
  total_keys = kept_keys;
  recent_keys_index = total_keys % new_size;
  lossage_limit = new_size;
}

static void barf_if_interaction_inhibited() {
  if (!nilp(find_symbol_value(Q<"inhibit-interaction">))) xsignal0(Q<"inhibited-interaction">);
}

static bool timers_pending() {
  return consp(find_symbol_value(Q<"timer-list">)) || consp(find_symbol_value(Q<"timer-idle-list">));
}
// Timers that will eventually stop: one-shot ordinary timers (timer slot 4,
// the repeat delay, is nil). With stdin at EOF only these are worth waiting
// for: a repeating timer would keep a batch session that can never get
// input again alive forever, and idle timers (eldoc, show-paren) are not
// run by this wait at all.
static bool finite_timers_pending() {
  for (Value l = find_symbol_value(Q<"timer-list">); consp(l); l = XCDR(l)) {
    Value t = XCAR(l);
    if (!vectorp(t) || xvector(t)->size < 5 || nilp(xvector(t)->items()[4])) return true;
  }
  return false;
}

// ------------------------------------------------------------ keyboard state
// this_command_keys, the keyboard macro being defined, the executing macro.
static GcVec* this_command_keys;
int64_t this_command_key_count = 0, this_single_command_key_start = 0;
static GcVec* kbd_macro_buffer;
static size_t kbd_macro_end = 0;   // chars [0, end) belong to the macro; the rest are this command's
int64_t executing_kbd_macro_index = 0;

void add_command_key(Value key) {
  if (int64_t(this_command_keys->size()) <= this_command_key_count) this_command_keys->resize(size_t(this_command_key_count) + 1);
  (*this_command_keys)[size_t(this_command_key_count++)] = key;
}
Value this_command_keys_vector(int64_t from, int64_t to) {
  if (from < 0) from = 0;
  if (to < from) to = from;
  Value v = make_vector(to - from, Qnil);
  for (int64_t i = from; i < to; ++i) xvector(v)->items()[i - from] = (*this_command_keys)[size_t(i)];
  return v;
}
void record_command_in_lossage(Value cmd) { record_char(cons(Qnil, cmd)); }

static bool defining_kbd_macro() {
  Value d = find_symbol_value(Q<"defining-kbd-macro">);
  return !nilp(d) && !(d == Qunbound);
}
static Value executing_kbd_macro() {
  Value m = find_symbol_value(Q<"executing-kbd-macro">);
  return m == Qunbound ? Qnil : m;
}
void store_kbd_macro_char(Value c) {
  if (defining_kbd_macro()) kbd_macro_buffer->push_back(c);
}
void finalize_kbd_macro_chars() { kbd_macro_end = kbd_macro_buffer->size(); }
void cancel_kbd_macro_events() { kbd_macro_buffer->resize(kbd_macro_end); }
void kbd_macro_start(Value initial) {
  kbd_macro_buffer->clear();
  if (!nilp(initial)) {
    bool cvt = stringp(initial);
    int64_t len = xfixnum(length_value(initial));
    for (int64_t i = 0; i < len; ++i) {
      Value c = aref_value(initial, make_fixnum(i));
      if (cvt && fixnump(c) && (xfixnum(c) & 0x80)) c = make_fixnum(0x8000000 | (xfixnum(c) & ~int64_t(0x80)));
      kbd_macro_buffer->push_back(c);
    }
  }
  kbd_macro_end = kbd_macro_buffer->size();
}
Value kbd_macro_finish() {
  Value v = make_vector(int64_t(kbd_macro_end), Qnil);
  for (size_t i = 0; i < kbd_macro_end; ++i) xvector(v)->items()[i] = (*kbd_macro_buffer)[i];
  return v;
}
bool at_end_of_macro_p() {
  Value m = executing_kbd_macro();
  return m == Qt || executing_kbd_macro_index >= xfixnum(length_value(m));
}

// Record an input event: recent-keys (unless from a macro), the macro
// being defined (record_char).
static void record_input_char(Value c) {
  if (nilp(executing_kbd_macro())) {
    extern int64_t num_nonmacro_input_events;
    store_kbd_macro_char(c);
    record_char(c);
    ++num_nonmacro_input_events;
  }
}

// keyboard.c read_char, without menus/echo: unread-command-events, then the
// executing keyboard macro, then the host. Records the event in
// this-command-keys unless it is a reread. Returns nil on timeout, t at the
// end of an executing macro when COMMANDFLAG (the command loop exits then).
Value read_char(bool commandflag, double timeout) {
  Value c;
  bool reread = false;
  Value unread = find_symbol_value(Q<"unread-command-events">);
  if (consp(unread)) {
    set_internal(Q<"unread-command-events">, XCDR(unread));
    c = XCAR(unread);
    if (consp(c) && XCAR(c) == Qt) {
      c = XCDR(c);
      record_input_char(c);
    } else {
      if (consp(c) && XCAR(c) == Q<"no-record">) c = XCDR(c);
      reread = true;
    }
  } else if (!nilp(executing_kbd_macro()) && !at_end_of_macro_p()) {
    Value m = executing_kbd_macro();
    c = aref_value(m, make_fixnum(executing_kbd_macro_index));
    if (stringp(m) && fixnump(c) && (xfixnum(c) & 0x80) && xfixnum(c) <= 0xff)
      c = make_fixnum(0x8000000 | (xfixnum(c) & ~int64_t(0x80)));
    ++executing_kbd_macro_index;
  } else if (!nilp(executing_kbd_macro()) && commandflag) {
    return Qt;
  } else {
    extern bool special_events_possible();
    extern bool handle_special_events();
    extern bool wait_events_for_input(double);
    extern bool any_process_io();
    extern void timer_start_idle();
    extern void timer_stop_idle();
    using clock = std::chrono::steady_clock;
    auto end = clock::now() + std::chrono::duration<double>(timeout < 0 ? 1e9 : timeout);
    std::optional<Value> ev;
    // keyboard.c: idle timers start counting when input is awaited with no
    // time limit (also mid key sequence: which-key's popup after C-x)
    extern double current_idle_seconds();
    // (a wait with a time limit inside an idle timer, sit-for, leaves the
    // idleness it runs in alone: stopping it there kept every other idle
    // timer from running until the next key)
    const bool keep_idle = timeout >= 0 && current_idle_seconds() >= 0;
    if (timeout < 0 && !host().input_pending()) timer_start_idle();
    struct StopIdle { bool keep; ~StopIdle() { if (!keep) timer_stop_idle(); } } stop_idle{keep_idle};
    // While waiting, timers and process filters run (and may push
    // unread-command-events); special events go through special-event-map.
    while (special_events_possible() || timers_pending() || any_process_io() || elispp::host_input_eof()) {
      handle_special_events();
      if (consp(find_symbol_value(Q<"unread-command-events">))) return read_char(commandflag, timeout);
      if ((ev = host().read_event(0))) break;
      // What was pending as the wait began was no input after all (a host's
      // own work, queued beside the keys): idle from now. Without this the
      // idle timers of a session stayed off until its first key.
      if (timeout < 0 && !host().input_pending()) timer_start_idle();
      if (timeout < 0 && elispp::host_input_eof() && !special_events_possible() && !finite_timers_pending() &&
          !any_process_io())
        xsignal1(Q<"end-of-file">, make_string_auto("Error reading from stdin"));
      double rem = std::chrono::duration<double>(end - clock::now()).count();
      if (rem <= 0) return Qnil;
      // (a host whose input is no descriptor is looked at every 50 ms)
      wait_events_for_input(std::min(rem, host().input_fd() >= 0 ? 1.0 : 0.05));
      if (consp(find_symbol_value(Q<"unread-command-events">))) return read_char(commandflag, timeout);
    }
    if (!ev) {
      double rem = timeout < 0 ? -1.0 : std::max(0.0, std::chrono::duration<double>(end - clock::now()).count());
      ev = host().read_event(rem);
      // Batch Emacs at EOF on stdin can never get input again: rather than
      // waiting forever, signal like read_minibuf_noninteractive does.
      if (!ev && rem < 0 && elispp::host_input_eof()) xsignal1(Q<"end-of-file">, make_string_auto("Error reading from stdin"));
    }
    if (!ev) return Qnil;
    c = *ev;
    record_input_char(c);
  }
  if (!reread || this_command_key_count == 0) add_command_key(c);
  set_internal(Q<"last-input-event">, c);
  return c;
}

// xdisp.c find_display_property: SPEC's value in display property DISP (a
// vector or list of specs, or a single spec).
static Value find_display_property(Value disp, Value spec) {
  auto match = [&](Value e) { return consp(e) && consp(XCDR(e)) && XCAR(e) == spec; };
  Value elem = Qnil;
  if (nilp(disp)) return Qnil;
  if (vectorp(disp)) {
    Value n = funcall_lisp(Q<"length">, {disp});
    for (int64_t i = 0; i < xfixnum(n) && nilp(elem); ++i) {
      Value e = funcall_lisp(Q<"aref">, {disp, make_fixnum(i)});
      if (match(e)) elem = e;
    }
  } else if (consp(disp) && consp(XCAR(disp))) {
    for (; consp(disp) && nilp(elem); disp = XCDR(disp))
      if (match(XCAR(disp))) elem = XCAR(disp);
  } else if (match(disp)) {
    elem = disp;
  }
  if (nilp(elem)) return Qnil;
  return nilp(XCDR(XCDR(elem))) ? XCAR(XCDR(elem)) : XCDR(elem);
}

EL_INIT(init_host) {
  defvar_lisp("messages-buffer-name", make_string_auto("*Messages*"));
  DEFUN("get-display-property", (Value pos, Value spec, Opt<Value> object, Opt<Value> properties) -> Value {
    Value props = properties.value_or(Qnil);
    if (nilp(props)) props = funcall_lisp(Q<"get-text-property">, {pos, Q<"display">, object.value_or(Qnil)});
    else if (!listp(props)) wrong_type(Qlistp, props);
    return find_display_property(props, spec);
  });
  staticpro(&elispp::current_message);
  staticpro(&recent_keys);
  recent_keys = make_vector(lossage_limit, Qnil);
  this_command_keys = new GcVec;
  kbd_macro_buffer = new GcVec;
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
  DEFUN("input-pending-p", (Opt<Value> check_timers) -> bool {
    // keyboard.c: requeued events count as pending; CHECK-TIMERS runs due timers.
    for (Value v : {Q<"unread-command-events">, Q<"unread-post-input-method-events">,
                    Q<"unread-input-method-events">}) {
      Value x = find_symbol_value(v);
      if (!nilp(x) && x != Qunbound) return true;
    }
    if (check_timers && !nilp(*check_timers)) {
      extern void run_due_timers();
      run_due_timers();
    }
    return host().input_pending();
  });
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
    barf_if_interaction_inhibited();
    if (prompt && stringp(*prompt)) host().message(xstring(*prompt)->sv());
    return read_char(false, timeout ? seconds_arg(*timeout) : -1.0);
  });
  DEFUN("read-char", (Opt<Value> prompt, Opt<Value> inherit, Opt<Value> timeout) -> Value {
    barf_if_interaction_inhibited();
    return funcall_lisp(Q<"read-event">, {prompt.value_or(Qnil), inherit.value_or(Qnil), timeout.value_or(Qnil)});
  });
  DEFUN("read-char-exclusive", (Opt<Value> prompt, Opt<Value> inherit, Opt<Value> timeout) -> Value {
    barf_if_interaction_inhibited();
    for (;;) {
      Value e = funcall_lisp(Q<"read-event">, {prompt.value_or(Qnil), inherit.value_or(Qnil), timeout.value_or(Qnil)});
      if (nilp(e) || fixnump(e)) return e;
    }
  });
  DEFUN("lossage-size", (Opt<Value> arg) -> Value {
    if (!arg) return make_fixnum(lossage_limit);
    if (!fixnump(*arg) || xfixnum(*arg) < 0) xsignal1(Quser_error, make_string_auto("Value must be a positive integer"));
    int64_t osize = int64_t(xvector(recent_keys)->size);
    int64_t new_size = xfixnum(*arg);
    if (new_size == osize) return make_fixnum(lossage_limit);
    if (new_size < MIN_NUM_RECENT_KEYS)
      xsignal1(Quser_error, make_string_auto("Value must be >= " + std::to_string(MIN_NUM_RECENT_KEYS)));
    if (new_size > MAX_NUM_RECENT_KEYS)
      xsignal1(Quser_error, make_string_auto("Value must be <= " + std::to_string(MAX_NUM_RECENT_KEYS)));
    int64_t kept_keys = new_size > osize ? total_keys : std::min(new_size, total_keys);
    update_recent_keys(new_size, kept_keys);
    return make_fixnum(lossage_limit);
  });
  DEFUN("recent-keys", (Opt<Value> include_cmds) -> Value {
    bool cmds = bool(include_cmds);
    if (total_keys == 0 || (cmds && total_keys < lossage_limit)) {
      Value v = make_vector(total_keys, Qnil);
      for (int64_t i = 0; i < total_keys; ++i) xvector(v)->items()[i] = xvector(recent_keys)->items()[i];
      return v;
    }
    GcVec es;
    int64_t i = total_keys < lossage_limit ? 0 : recent_keys_index;
    do {
      Value e = xvector(recent_keys)->items()[i];
      if (cmds || !consp(e) || !nilp(XCAR(e))) es.push_back(e);
      if (++i >= lossage_limit) i = 0;
    } while (i != recent_keys_index);
    Value v = make_vector(int64_t(es.size()), Qnil);
    for (size_t k = 0; k < es.size(); ++k) xvector(v)->items()[k] = es[k];
    return v;
  });
  DEFUN("clear-this-command-keys", (Opt<Value> keep_record) -> Value {
    if (!keep_record) {
      for (int64_t i = 0; i < int64_t(xvector(recent_keys)->size); ++i) xvector(recent_keys)->items()[i] = Qnil;
      total_keys = 0;
      recent_keys_index = 0;
    }
    return Qnil;
  });
  DEFUN("discard-input", () -> Value {
    Value dkm = find_symbol_value(Q<"defining-kbd-macro">);
    if (!nilp(dkm) && !(dkm == Qunbound) && !nilp(funcall_lisp(Q<"fboundp">, {Q<"end-kbd-macro">})))
      funcall_lisp(Q<"end-kbd-macro">, {});
    set_internal(Q<"unread-command-events">, Qnil);
    while (host().read_event(0)) {}
    return Qnil;
  });
  DEFUN("insert-special-event", (Value event) -> Value {
    if (!consp(event)) wrong_type(Qconsp, event);
    static const char* const kinds[] = {"delete-frame", "iconify-frame", "make-frame-visible", "save-session",
                                        "dbus-event", "thread-event", "file-notify", "config-changed-event",
                                        "focus-in", "focus-out", "move-frame", "sleep-event"};
    bool ok = false;
    for (const char* k : kinds) if (XCAR(event) == intern(k)) ok = true;
    if (!ok) xsignal2(Qerror, make_string_auto("Invalid special event kind"), XCAR(event));
    // keyboard.c stores only KIND and ARG: the event read back is (KIND . ARG).
    extern void queue_special_event(Value ev);
    queue_special_event(cons(XCAR(event), cdr(event)));
    return Qnil;
  });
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
