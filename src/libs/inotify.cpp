// libs/inotify.cpp — inotify.c: inotify-add-watch, inotify-rm-watch,
// inotify-valid-p.  Events are queued as `(file-notify EVENT CALLBACK)'
// special events and run through `special-event-map' by read-event (and
// recursive-edit), like read_char does in Emacs.
#include <cerrno>
#include <cstring>
#include <deque>
#include <fcntl.h>
#include <poll.h>
#include <sys/ioctl.h>
#include <unistd.h>
#include "gc/heap.hpp"
#include "host/process.hpp"
#include "prims/defun.hpp"
#ifdef __linux__
#include <sys/inotify.h>
#define ELISPP_HAVE_INOTIFY 1
#else
#define ELISPP_HAVE_INOTIFY 0
#endif

namespace el {

// ------------------------------------------------------------ special events
static Value special_queue = Qnil;  // FIFO list of pending special events (reversed)
static int special_sources = 0;     // number of live fd sources producing them

void queue_special_event(Value ev) { special_queue = cons(ev, special_queue); }
bool special_events_possible() { return special_sources > 0 || !nilp(special_queue); }

// Run every queued special event through special-event-map.  Returns true
// if any ran.
bool handle_special_events() {
  bool ran = false;
  while (!nilp(special_queue)) {
    Value l = nreverse_list(special_queue);
    special_queue = Qnil;
    for (; consp(l); l = XCDR(l)) {
      Value ev = XCAR(l);
      Value kind = consp(ev) ? XCAR(ev) : ev;
      Value map = find_symbol_value(Q<"special-event-map">);
      Value cmd = funcall_lisp(Q<"lookup-key">, {map, funcall_lisp(Q<"vector">, {kind})});
      if (nilp(cmd) || fixnump(cmd)) continue;
      set_internal(Q<"last-input-event">, ev);
      funcall_lisp(Q<"command-execute">, {cmd, Qnil, funcall_lisp(Q<"vector">, {ev}), Qt});
      ran = true;
    }
  }
  return ran;
}

#if ELISPP_HAVE_INOTIFY
namespace {
int inotifyfd = -1;
int reg_id = -1;
Value watch_list = Qnil;

[[noreturn]] void notify_error(const char* msg, Value arg) {
  int e = errno;
  xsignal(Q<"file-notify-error">,
          cons(make_string_auto(msg), list2(make_string_auto(strerror(e)), arg)));
}

struct Asp { const char* name; uint32_t bit; };
const Asp aspects[] = {{"access", IN_ACCESS},           {"attrib", IN_ATTRIB},
                       {"close-write", IN_CLOSE_WRITE}, {"close-nowrite", IN_CLOSE_NOWRITE},
                       {"create", IN_CREATE},           {"delete", IN_DELETE},
                       {"delete-self", IN_DELETE_SELF}, {"modify", IN_MODIFY},
                       {"move-self", IN_MOVE_SELF},     {"moved-from", IN_MOVED_FROM},
                       {"moved-to", IN_MOVED_TO},       {"open", IN_OPEN},
                       {"ignored", IN_IGNORED},         {"isdir", IN_ISDIR},
                       {"q-overflow", IN_Q_OVERFLOW},   {"unmount", IN_UNMOUNT}};

Value intern_s(const char* s) { return funcall_lisp(Q<"intern">, {make_string_auto(s)}); }

Value mask_to_aspects(uint32_t mask) {
  Value r = Qnil;
  for (auto& a : aspects)
    if (mask & a.bit) r = cons(intern_s(a.name), r);
  return r;
}

uint32_t symbol_to_mask(Value s) {
  if (s == Qt || s == Q<"all-events">) return IN_ALL_EVENTS;
  if (symbolp(s)) {
    std::string_view n = symbol_name(s);
    if (n == "move") return IN_MOVE;
    if (n == "close") return IN_CLOSE;
    if (n == "dont-follow") return IN_DONT_FOLLOW;
    if (n == "onlydir") return IN_ONLYDIR;
    for (auto& a : aspects)
      if (n == a.name && a.bit != IN_ISDIR && a.bit != IN_Q_OVERFLOW) return a.bit;
  }
  errno = EINVAL;
  notify_error("Unknown aspect", s);
}

uint32_t aspect_to_mask(Value a) {
  if (consp(a) || nilp(a)) {
    uint32_t m = 0;
    Value x = a;
    for (; consp(x); x = XCDR(x)) m |= symbol_to_mask(XCAR(x));
    if (!nilp(x)) wrong_type(Q<"listp">, a);
    return m;
  }
  return symbol_to_mask(a);
}

Value find_descriptor(Value d) {
  Value prev = Qt;
  for (Value t = watch_list; !nilp(t); prev = t, t = XCDR(t))
    if (!nilp(funcall_lisp(Q<"equal">, {XCAR(XCAR(t)), d}))) return prev;
  return Qnil;
}

void close_fd() {
  if (reg_id >= 0) unregister_fd(reg_id), special_sources--;
  reg_id = -1;
  close(inotifyfd);
  inotifyfd = -1;
}

void remove_descriptor(Value prevtail, bool invalid_p) {
  Value tail = consp(prevtail) ? XCDR(prevtail) : watch_list;
  int err = 0;
  if (!invalid_p)
    if (inotify_rm_watch(inotifyfd, int(xfixnum(XCAR(XCAR(tail))))) != 0) err = errno;
  if (consp(prevtail)) xcons(prevtail)->cdr = XCDR(tail);
  else {
    watch_list = XCDR(tail);
    if (nilp(watch_list)) close_fd();
  }
  if (err) { errno = err; notify_error("Could not rm watch", XCAR(tail)); }
}

void remove_watch(Value descriptor, Value id) {
  Value prevtail = find_descriptor(descriptor);
  if (nilp(prevtail)) return;
  Value elt = XCAR(consp(prevtail) ? XCDR(prevtail) : watch_list);
  for (Value prev = elt; !nilp(XCDR(prev)); prev = XCDR(prev))
    if (id == XCAR(XCAR(XCDR(prev)))) {
      xcons(prev)->cdr = XCDR(XCDR(prev));
      if (nilp(XCDR(elt))) remove_descriptor(prevtail, false);
      break;
    }
}

Value event_to_lisp(Value watch, const inotify_event* ev) {
  uint32_t mask = uint32_t(xfixnum(funcall_lisp(Q<"nth">, {make_fixnum(3), watch})));
  if (!(mask & ev->mask) && !(ev->mask & (IN_IGNORED | IN_Q_OVERFLOW | IN_ISDIR | IN_UNMOUNT))) return Qnil;
  Value name;
  if (ev->len > 0)
    name = funcall_lisp(Q<"decode-coding-string">,
                        {make_unibyte_string(std::string_view(ev->name, strnlen(ev->name, ev->len))),
                         Q<"utf-8">, Qt});
  else
    name = XCAR(XCDR(watch));
  return list2(cons(cons(make_fixnum(ev->wd), XCAR(watch)),
                    list3(mask_to_aspects(ev->mask), name, make_integer(ev->cookie))),
               funcall_lisp(Q<"nth">, {make_fixnum(2), watch}));
}

void callback(int fd, short) {
  int to_read = 0;
  if (ioctl(fd, FIONREAD, &to_read) < 0) notify_error("Error while retrieving file system events", Qnil);
  std::vector<char> buf(size_t(to_read > 0 ? to_read : 4096));
  ssize_t n = read(fd, buf.data(), buf.size());
  if (n < 0) {
    if (errno == EAGAIN) return;
    notify_error("Error while reading file system events", Qnil);
  }
  for (ssize_t i = 0; i < n;) {
    auto* ev = reinterpret_cast<inotify_event*>(&buf[size_t(i)]);
    Value prevtail = find_descriptor(make_fixnum(ev->wd));
    if (!nilp(prevtail)) {
      Value tail = consp(prevtail) ? XCDR(prevtail) : watch_list;
      for (Value w = XCDR(XCAR(tail)); !nilp(w); w = XCDR(w)) {
        Value arg = event_to_lisp(XCAR(w), ev);
        if (!nilp(arg)) queue_special_event(cons(Q<"file-notify">, arg));
      }
      if (ev->mask & IN_IGNORED) remove_descriptor(prevtail, true);
    }
    i += ssize_t(sizeof(*ev) + ev->len);
  }
}

Value add_watch(int wd, Value filename, uint32_t imask, Value cb) {
  Value descriptor = make_fixnum(wd);
  Value tail = funcall_lisp(Q<"assoc">, {descriptor, watch_list});
  int64_t id = 0;
  if (nilp(tail)) {
    tail = list1(descriptor);
    watch_list = cons(tail, watch_list);
  } else {
    for (; !nilp(XCDR(tail)); tail = XCDR(tail), id++)
      if (XCAR(XCAR(XCDR(tail))) != make_fixnum(id)) break;
  }
  Value watch = cons(make_fixnum(id), list3(filename, cb, make_integer(imask)));
  xcons(tail)->cdr = cons(watch, XCDR(tail));
  return cons(descriptor, make_fixnum(id));
}

bool valid_descriptor(Value wd) {
  return consp(wd) && fixnump(XCAR(wd)) && xfixnum(XCAR(wd)) >= 0 && fixnump(XCDR(wd)) && xfixnum(XCDR(wd)) >= 0;
}
}  // namespace
#endif

EL_INIT(init_inotify) {
  staticpro(&special_queue);
  // Batch recursive-edit: pump events (timers, processes, special events)
  // until something throws to `exit' or nothing can happen any more.
  DEFUN("recursive-edit", () -> Value {
    extern bool wait_events_for_sleep(double);
    Value tag = Q<"exit">;
    HandlerState st;
    handlers.push_back({Handler::Catch, tag, Qnil});
    Value v = Qnil;
    try {
      do {
        handle_special_events();
        wait_events_for_sleep(0.05);
        handle_special_events();
      } while (special_events_possible());
      handlers.resize(st.hand);
    } catch (LispThrow& t) {
      if (!(t.tag == tag)) throw;
      st.restore();
      v = t.value;
    }
    if (v == Qt) xsignal0(Q<"quit">);
    return Qnil;
  });
#if ELISPP_HAVE_INOTIFY
  staticpro(&watch_list);
  DEFUN("inotify-add-watch", (Value filename, Value aspect, Value cb) -> Value {
    uint32_t imask = aspect_to_mask(aspect);
    uint32_t mask = imask | IN_MASK_ADD | IN_EXCL_UNLINK;
    check_string(filename);
    if (inotifyfd < 0) {
      inotifyfd = inotify_init1(IN_NONBLOCK | IN_CLOEXEC);
      if (inotifyfd < 0) notify_error("File watching is not available", Qnil);
      watch_list = Qnil;
      reg_id = register_fd(inotifyfd, POLLIN, callback);
      special_sources++;
    }
    Value enc = funcall_lisp(Q<"encode-coding-string">, {filename, Q<"utf-8">, Qt});
    std::string name(xstring(enc)->sv());
    int wd = inotify_add_watch(inotifyfd, name.c_str(), mask);
    if (wd < 0) notify_error("Could not add watch for file", filename);
    return add_watch(wd, filename, imask, cb);
  });
  DEFUN("inotify-rm-watch", (Value wd) -> Value {
    if (!valid_descriptor(wd)) { errno = EINVAL; notify_error("Invalid descriptor ", wd); }
    remove_watch(XCAR(wd), XCDR(wd));
    return Qt;
  });
  DEFUN("inotify-valid-p", (Value wd) -> bool {
    if (!valid_descriptor(wd)) return false;
    Value tail = funcall_lisp(Q<"assoc">, {XCAR(wd), watch_list});
    if (nilp(tail)) return false;
    return !nilp(funcall_lisp(Q<"assq">, {XCDR(wd), XCDR(tail)}));
  });
  DEFUN("inotify-watch-list", () -> Value { return watch_list; });
  DEFUN("inotify-allocated-p", () -> bool { return inotifyfd >= 0; });
  funcall_lisp(Q<"provide">, {Q<"inotify">});
#endif
}

}  // namespace el
