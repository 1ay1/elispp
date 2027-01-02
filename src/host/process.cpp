// host/process.cpp — subprocesses, the event loop, and timers.
//
// One event loop (wait_events) serves accept-process-output, sleep-for,
// sit-for, and the embedding host: it polls every process pipe, delivers
// output to filters, reaps children and runs sentinels with Emacs's status
// messages, and fires due timers from `timer-list' / `timer-idle-list'
// through timer-event-handler, as keyboard.c's timer_check does.
// Hosts integrate via elispp::Runtime::event_fds() / dispatch_events().
#include <fcntl.h>
#include <poll.h>
#include <signal.h>
#include <spawn.h>
#include <sys/socket.h>
#include <sys/stat.h>
#ifdef __linux__
#include <sys/syscall.h>
#endif
#include <sys/wait.h>
#include <unistd.h>
#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstring>
#include "core/chars.hpp"
#include "editor/buffer.hpp"
#include "elispp/elispp.hpp"
#include "gc/heap.hpp"
#include "host/process.hpp"
#include "prims/defun.hpp"
#include "prims/strings.hpp"

extern char** environ;

namespace el {

std::string expand_file_name(std::string name, std::string dir);

static std::vector<Value> processes;   // live + not-yet-deleted process objects (GC roots)
std::vector<Value>& process_table() { return processes; }

// ------------------------------------------------------------ fd registry
struct FdWatch {
  int id, fd;
  short events;
  std::function<void(int, short)> cb;
};
static std::vector<FdWatch> fd_watches;
static int next_watch_id = 1;
int register_fd(int fd, short events, std::function<void(int, short)> cb) {
  fd_watches.push_back({next_watch_id, fd, events, std::move(cb)});
  return next_watch_id++;
}
void unregister_fd(int id) { std::erase_if(fd_watches, [&](const FdWatch& w) { return w.id == id; }); }
void set_nonblock(int fd) { fcntl(fd, F_SETFL, fcntl(fd, F_GETFL) | O_NONBLOCK); }

void mark_process_roots(Tracer& t) { t.mark_range(processes.data(), processes.size()); }

static ProcObj* proc(Value p) {
  if (!pvecp(p, PVec::Process)) {
    if (stringp(p) || pvecp(p, PVec::Buffer)) {
      Value r = funcall_lisp(Q<"get-process">, {p});
      if (!nilp(r)) return native_of<ProcObj>(r);
    }
    wrong_type(Q<"processp">, p);
  }
  return native_of<ProcObj>(p);
}
ProcObj* proc_of(Value p) { return proc(p); }

// process.c get_process: NAME may be a process, a process or buffer name,
// a buffer, or nil (the current buffer); a buffer must have a process.
static ProcObj* get_process(Value name) {
  Value obj = name;
  if (stringp(name)) {
    obj = funcall_lisp(Q<"get-process">, {name});
    if (nilp(obj)) obj = funcall_lisp(Q<"get-buffer">, {name});
    if (nilp(obj)) error("Process %s does not exist", std::string(xstring(name)->sv()).c_str());
  } else if (nilp(name)) {
    obj = current_buffer_value();
  }
  if (pvecp(obj, PVec::Buffer)) {
    BufferObj* b = native_of<BufferObj>(obj);
    if (!b->live) error("Attempt to get process for a dead buffer");
    Value p = funcall_lisp(Q<"get-buffer-process">, {obj});
    if (nilp(p)) error("Buffer %s has no process", std::string(xstring(b->name)->sv()).c_str());
    return native_of<ProcObj>(p);
  }
  if (!pvecp(obj, PVec::Process)) wrong_type(Q<"processp">, obj);
  return native_of<ProcObj>(obj);
}

std::string process_print_desc(Value p) { return "#<process " + std::string(xstring(native_of<ProcObj>(p)->name)->sv()) + ">"; }
Value process_name_value(Value p) { return native_of<ProcObj>(p)->name; }

// ------------------------------------------------------------ helpers
static std::string str(Value s) { return std::string(xstring(s)->sv()); }

static std::string find_program(const std::string& prog) {
  if (prog.find('/') != std::string::npos) {
    std::string p = expand_file_name(prog, "");
    return access(p.c_str(), X_OK) == 0 ? p : "";
  }
  std::vector<std::string> dirs;
  for (Value l = find_symbol_value(Q<"exec-path">); consp(l); l = XCDR(l))
    if (stringp(XCAR(l))) dirs.push_back(str(XCAR(l)));
  if (dirs.empty()) {
    const char* path = std::getenv("PATH");
    std::string s = path ? path : "/usr/bin:/bin";
    size_t i = 0;
    while (i <= s.size()) {
      size_t j = s.find(':', i);
      if (j == std::string::npos) j = s.size();
      dirs.push_back(s.substr(i, j - i));
      i = j + 1;
    }
  }
  for (auto& d : dirs) {
    std::string p = (d.empty() ? "." : d) + "/" + prog;
    struct stat sb;
    if (stat(p.c_str(), &sb) == 0 && S_ISREG(sb.st_mode) && access(p.c_str(), X_OK) == 0) return p;
  }
  return "";
}

// callproc.c make_environment_block: the first definition of a variable in
// process-environment wins, a lone "VAR" makes later definitions of VAR
// not be passed (unset), and an inherited PWD is replaced by the directory.
static std::vector<std::string> env_strings(const std::string& cwd = {}) {
  std::vector<std::string> seen, env;
  bool have_pwd = false;
  for (Value l = find_symbol_value(Q<"process-environment">); consp(l) && stringp(XCAR(l)); l = XCDR(l)) {
    std::string e = str(XCAR(l));
    size_t eq = e.find('=');
    std::string name = e.substr(0, eq);
    if (std::find(seen.begin(), seen.end(), name) != seen.end()) continue;
    seen.push_back(name);
    if (name == "PWD") { have_pwd = eq != std::string::npos; continue; }
    if (eq != std::string::npos) env.push_back(std::move(e));
  }
  if (have_pwd && !cwd.empty()) {
    std::string d = cwd;
    while (d.size() > 2 && d.back() == '/') d.pop_back();
    env.insert(env.begin(), "PWD=" + d);
  }
  return env;
}

static std::string working_dir() {
  // callproc.c get_current_directory: ask file handlers for a local dir.
  Value dd = find_symbol_value(Q<"default-directory">);
  Value dir = stringp(dd) ? funcall_lisp(Q<"unhandled-file-name-directory">, {dd}) : Qnil;
  if (nilp(dir)) dir = make_string_auto("~");
  std::string d = expand_file_name(str(dir), "");
  // remove_slash_colon: strip a leading "/:" quoting prefix.
  if (d.size() >= 2 && d[0] == '/' && d[1] == ':') d = d.size() == 2 ? "/" : d.substr(2);
  struct stat sb;
  if (stat(d.c_str(), &sb) != 0 || !S_ISDIR(sb.st_mode)) {
    xsignal3(Qfile_missing, make_string_auto("Setting current directory"), make_string_auto("No such file or directory"), dd);
  }
  return d;
}

// Decode child output (utf-8 unless a coding system says otherwise).
static Value decode_output(ProcObj* p, std::string_view bytes) {
  std::string all = p->pending + std::string(bytes);
  p->pending.clear();
  // Keep a trailing incomplete UTF-8 sequence for the next read.
  size_t keep = 0;
  for (size_t k = 1; k <= 4 && k <= all.size(); ++k) {
    unsigned char c = static_cast<unsigned char>(all[all.size() - k]);
    if ((c & 0xC0) == 0x80) continue;
    if (c >= 0xC0) {
      size_t need = c >= 0xF0 ? 4 : c >= 0xE0 ? 3 : 2;
      if (need > k) keep = k;
    }
    break;
  }
  if (keep) { p->pending = all.substr(all.size() - keep); all.resize(all.size() - keep); }
  Value coding = p->coding;
  bool utf8 = symbolp(coding) && (coding == Q<"utf-8"> || coding == Q<"utf-8-unix"> || coding == Q<"undecided"> ||
                                  coding == Q<"prefer-utf-8"> || coding == Q<"utf-8-emacs-unix">);
  if (!utf8) {
    // Any other coding system (nil means no-conversion: raw bytes).
    if (!keep) {} else { all += p->pending; p->pending.clear(); }
    Value raw = make_string(all, false);
    return funcall_lisp(Q<"decode-coding-string">, {raw, nilp(coding) ? Q<"no-conversion"> : coding});
  }
  bool na;
  std::string m = bytes_to_multibyte(all, &na);
  return make_string(m, na);
}

// ------------------------------------------------------------ status
static std::string status_message(ProcObj* p) {
  bool conn = p->kind == ProcObj::Kind::Network;
  switch (p->status) {
    case ProcObj::St::Exit:
      if (conn) return p->code == 0 ? "deleted\n" : "connection broken by remote peer\n";
      return p->code == 0 ? "finished\n" : "exited abnormally with code " + std::to_string(p->code) + "\n";
    case ProcObj::St::Signal: {
      const char* s = strsignal(p->code);
      std::string m = s ? s : "signal";
      if (!m.empty()) m[0] = char(std::tolower(m[0]));
      return m + (WCOREDUMP(p->code) ? " (core dumped)\n" : "\n");
    }
    case ProcObj::St::Failed:
      return p->fail_msg.empty() ? "failed with code " + std::to_string(p->code) + "\n" : p->fail_msg;
    case ProcObj::St::Stop: return "stopped\n";
    // process.c status_message: (exit 0) is "deleted" only for network processes.
    case ProcObj::St::Closed: return conn ? "deleted\n" : "finished\n";
    case ProcObj::St::Open: return p->fail_msg.empty() ? "open\n" : p->fail_msg;
    case ProcObj::St::Listen: return "listen\n";
    case ProcObj::St::Connect: return "connect\n";
    default: return "run\n";
  }
}

static Value status_symbol(ProcObj* p) {
  bool conn = p->kind != ProcObj::Kind::Real;
  switch (p->status) {
    case ProcObj::St::Run: return conn ? Q<"open"> : Q<"run">;
    case ProcObj::St::Stop: return Q<"stop">;
    case ProcObj::St::Exit: return conn ? Q<"closed"> : Q<"exit">;
    case ProcObj::St::Signal: return Q<"signal">;
    case ProcObj::St::Closed: return Q<"closed">;
    case ProcObj::St::Open: return Q<"open">;
    case ProcObj::St::Listen: return Q<"listen">;
    case ProcObj::St::Connect: return Q<"connect">;
    case ProcObj::St::Failed: return Q<"failed">;
  }
  return Qnil;
}

extern uint64_t timer_runs;

namespace {
// process.c record_unwind_current_buffer: a filter or a sentinel leaves the
// current buffer as it was. If it killed that buffer, the selected window's
// (the command loop would go on in a dead one, failing at every key).
struct KeepBuffer {
  Value saved = current_buffer_value();
  GcRoot root{saved};
  ~KeepBuffer() {
    auto live = [](Value b) { return pvecp(b, PVec::Buffer) && native_of<BufferObj>(b)->live; };
    Value to = saved;
    if (!live(to)) to = live(current_buffer_value()) ? current_buffer_value()
                                                      : funcall_lisp(Q<"window-buffer">, {});
    if (live(to) && !(to == current_buffer_value())) funcall_lisp(Q<"set-buffer">, {to});
  }
};
}  // namespace

void run_filter(ProcObj* p, Value text) {
  GcRoot keep(text);
  KeepBuffer buffer;
  ++timer_runs;   // async Lisp ran: a host redisplays (an LSP reply, a shell's output)
  Value f = p->filter;
  if (nilp(f) || f == Q<"internal-default-process-filter">) {
    funcall_lisp(Q<"internal-default-process-filter">, {p->self, text});
    return;
  }
  if (f == Qt) return;
  // Filters run with inhibit-quit and the match data saved, like Emacs.
  size_t depth = specpdl.size();
  specbind(Q<"inhibit-quit">, Qt);
  Value md = funcall_lisp(Q<"match-data">, {});
  GcRoot keepmd(md);
  try {
    funcall_lisp(f, {p->self, text});
  } catch (...) {
    funcall_lisp(Q<"set-match-data">, {md, Qt});
    unbind_to(depth);
    throw;
  }
  funcall_lisp(Q<"set-match-data">, {md, Qt});
  unbind_to(depth);
}

static void run_sentinel(ProcObj* p) {
  Value msg = make_string_auto(status_message(p));
  run_sentinel_msg(p, msg);
}

void run_sentinel_msg(ProcObj* p, Value msg) {
  GcRoot keep(msg);
  KeepBuffer buffer;
  ++timer_runs;
  Value s = p->sentinel;
  if (nilp(s) || s == Q<"internal-default-process-sentinel">) {
    funcall_lisp(Q<"internal-default-process-sentinel">, {p->self, msg});
    return;
  }
  size_t depth = specpdl.size();
  specbind(Q<"inhibit-quit">, Qt);
  Value md = funcall_lisp(Q<"match-data">, {});
  GcRoot keepmd(md);
  try {
    funcall_lisp(s, {p->self, msg});
  } catch (...) {
    funcall_lisp(Q<"set-match-data">, {md, Qt});
    unbind_to(depth);
    throw;
  }
  funcall_lisp(Q<"set-match-data">, {md, Qt});
  unbind_to(depth);
}

// Read available output from P. Returns bytes read (0 at EOF, -1 if none).
// A megabyte of pipe where megabytes go through it (a file told to a language
// server, its answers): in tens of turns instead of hundreds. Asked for when
// that is seen, not for every process: a user's pipes share one allowance
// (pipe-user-pages-soft), and past it every new pipe anywhere is a page or two.
static void grow_pipe(int fd, bool* done) {
  if (*done || fd < 0) return;
  *done = true;
#ifdef F_SETPIPE_SZ
  (void)fcntl(fd, F_SETPIPE_SZ, 1 << 20);
#endif
}
static ssize_t read_process(ProcObj* p) {
  if (p->out_fd < 0) return 0;
  char buf[65536];
  ssize_t n;
  if (tls_active(p)) {
    // process.c read_process_output: TLS records go through emacs_gnutls_read;
    // nothing is readable until the handshake is done.
    if (!tls_ready(p)) return -1;
    n = tls_read(p, buf, sizeof buf);
    if (n > 0) {
      run_filter(p, decode_output(p, {buf, size_t(n)}));
      return n;
    }
    if (n < 0 && errno == EAGAIN) return -1;
    tls_deinit(p);
    close(p->out_fd);
    if (p->in_fd == p->out_fd) p->in_fd = -1;
    p->out_fd = -1;
    if (p->status == ProcObj::St::Run) { p->status = ProcObj::St::Exit; p->code = 256; p->status_changed = true; }
    return 0;
  }
  if (p->datagram) {
    extern ssize_t recv_datagram(ProcObj* p, char* buf, size_t len);
    n = recv_datagram(p, buf, sizeof buf);
    if (n >= 0) {
      run_filter(p, decode_output(p, {buf, size_t(n)}));
      return n > 0 ? n : -1;
    }
    return -1;
  }
  n = ::read(p->out_fd, buf, sizeof buf);
  if (n > 0) {
    // More waiting behind a full read (a language server's megabytes): up to
    // 1 MiB goes to the filter at once, not 64 KiB at a turn of the loop.
    std::string more;
    if (size_t(n) == sizeof buf) {
      grow_pipe(p->out_fd, &p->big_out);
      more.assign(buf, size_t(n));
      while (more.size() < (1u << 20)) {
        const ssize_t k = ::read(p->out_fd, buf, sizeof buf);
        if (k <= 0) break;   // nothing more now; an end or an error is seen by the next read
        more.append(buf, size_t(k));
        if (size_t(k) < sizeof buf) break;
      }
      n = ssize_t(more.size());
    }
    Value text = decode_output(p, more.empty() ? std::string_view{buf, size_t(n)} : std::string_view{more});
    run_filter(p, text);
    return n;
  }
  if (n == 0 || (n < 0 && errno != EAGAIN && errno != EINTR)) {
    // EOF (or EIO on a pty master once the slave side is closed).
    close(p->out_fd);
    if (p->in_fd == p->out_fd) p->in_fd = -1;  // sockets/serial ports share one fd
    p->out_fd = -1;
    if (p->kind != ProcObj::Kind::Real && p->status == ProcObj::St::Run) {
      // process.c: a pipe/network connection closing exits with code 0/256.
      p->status = ProcObj::St::Exit;
      p->code = p->kind == ProcObj::Kind::Network ? 256 : 0;
      p->status_changed = true;
    }
    return 0;
  }
  return -1;
}

static void reap_children() {
  for (Value v : std::vector<Value>(processes)) {
    ProcObj* p = native_of<ProcObj>(v);
    if (p->pid <= 0 || p->reaped) continue;
    int st;
    pid_t r = waitpid(p->pid, &st, WNOHANG | WUNTRACED);
    if (r < 0 && errno != EINTR) p->forget_exit();   // (another has waited for it: it would be readable for ever)
    if (r != p->pid) continue;
    if (WIFEXITED(st)) { p->status = ProcObj::St::Exit; p->code = WEXITSTATUS(st); p->reaped = true; }
    else if (WIFSIGNALED(st)) { p->status = ProcObj::St::Signal; p->code = WTERMSIG(st); p->reaped = true; }
    else if (WIFSTOPPED(st)) p->status = ProcObj::St::Stop;
    if (p->reaped) p->forget_exit();
    p->status_changed = true;
  }
}

// Deliver sentinels for processes whose status changed and whose output is drained.
static bool status_notify() {
  bool any = false;
  for (Value v : std::vector<Value>(processes)) {
    ProcObj* p = native_of<ProcObj>(v);
    if (!p->status_changed) continue;
    if (p->status != ProcObj::St::Stop && p->out_fd >= 0) {
      // Drain remaining output first, so the sentinel sees all of it.
      while (read_process(p) > 0) {}
      if (p->out_fd >= 0) continue;
    }
    // Emacs reads every ready descriptor (the :stderr pipe process's too)
    // in the same select pass before status_notify, so stderr the child
    // wrote before exiting is in its buffer when the sentinel runs.
    if (pvecp(p->stderr_target, PVec::Process)) {
      ProcObj* e = native_of<ProcObj>(p->stderr_target);
      if (e->out_fd >= 0) while (read_process(e) > 0) {}
    }
    p->status_changed = false;
    if (p->in_fd >= 0 && p->status != ProcObj::St::Stop && p->status != ProcObj::St::Run) {
      close(p->in_fd);
      p->in_fd = -1;
    }
    // process.c: a terminated process leaves process-list before its sentinel runs.
    if ((p->status == ProcObj::St::Exit || p->status == ProcObj::St::Signal) &&
        !nilp(find_symbol_value(Q<"delete-exited-processes">)))
      std::erase(processes, v);
    GcRoot keep(v);
    run_sentinel(p);
    any = true;
  }
  return any;
}

// ------------------------------------------------------------ timers
static double now_seconds() {
  using namespace std::chrono;
  return duration_cast<nanoseconds>(system_clock::now().time_since_epoch()).count() / 1e9;
}

static double timer_time(Value t) {
  // [TRIGGERED HIGH LOW USECS REPEAT FUNCTION ARGS IDLE PSECS INTEGRAL-MULTIPLE]
  Vector* v = xvector(t);
  if (v->size < 9) return INFINITY;
  Value* f = v->items();
  if (!fixnump(f[1]) || !fixnump(f[2])) return INFINITY;
  double s = double(xfixnum(f[1])) * 65536.0 + double(xfixnum(f[2]));
  if (fixnump(f[3])) s += double(xfixnum(f[3])) / 1e6;
  if (fixnump(f[8])) s += double(xfixnum(f[8])) / 1e12;
  return s;
}

// keyboard.c timer_idleness_start_time: when read_char began waiting for
// input (seconds since the epoch), or negative while a command runs. Idle
// timers count from it; current-idle-time reports it.
double timer_idleness_start = -1;

// keyboard.c timer_start_idle: input is awaited from now on. Every idle
// timer becomes a candidate again (timer.el internal-timer-start-idle).
void timer_start_idle() {
  if (timer_idleness_start >= 0) return;
  timer_idleness_start = now_seconds();
  if (!nilp(xsymbol(Q<"internal-timer-start-idle">)->function))
    funcall_lisp(Q<"internal-timer-start-idle">, {});
}
// keyboard.c timer_stop_idle: an event arrived.
void timer_stop_idle() { timer_idleness_start = -1; }
// Timer functions, process filters and sentinels run so far: a host that
// redisplays only on change (an embedding frontend) compares it to know
// asynchronous Lisp may have changed things (GNU redisplays after each).
uint64_t timer_runs = 0;
// current-idle-time's answer: idle seconds, or negative when not idle.
double current_idle_seconds() { return timer_idleness_start < 0 ? -1 : now_seconds() - timer_idleness_start; }

// Run due timers once; return seconds until the next one (or INFINITY).
// keyboard.c timer_check_2: timers also run from waits inside a timer (a
// timer whose function calls accept-process-output lets other timers run);
// marking the chosen timer triggered before calling it is what keeps it
// from running twice. Idle timers (timer-idle-list) run only while input is
// awaited, once Emacs has been idle for their time.
static double run_timers() {
  Value handler = xsymbol(Q<"timer-event-handler">)->function;
  if (nilp(handler)) return INFINITY;
  double next = INFINITY;
  for (int pass = 0; pass < 64; ++pass) {
    double t = now_seconds();
    Value due = Qnil;
    for (Value l = find_symbol_value(Q<"timer-list">); consp(l) && nilp(due); l = XCDR(l)) {
      Value tm = XCAR(l);
      if (!recordp(tm) && !vectorp(tm)) continue;
      if (!nilp(xvector(tm)->items()[0])) continue;   // already triggered
      double when = timer_time(tm);
      if (when <= t) { due = tm; break; }
      next = std::min(next, when - t);
    }
    if (nilp(due) && timer_idleness_start >= 0) {
      const double idle = t - timer_idleness_start;
      for (Value l = find_symbol_value(Q<"timer-idle-list">); consp(l); l = XCDR(l)) {
        Value tm = XCAR(l);
        if (!recordp(tm) && !vectorp(tm)) continue;
        if (!nilp(xvector(tm)->items()[0])) continue;   // ran in this idle period
        double when = timer_time(tm);                    // an idleness duration
        if (when <= idle) { due = tm; break; }
        next = std::min(next, when - idle);
      }
    }
    if (nilp(due)) break;
    GcRoot keep(due);
    xvector(due)->items()[0] = Qt;
    size_t depth = specpdl.size();
    specbind(Q<"inhibit-quit">, Qt);
    ++timer_runs;
    funcall_lisp(Q<"timer-event-handler">, {due});
    unbind_to(depth);
  }
  return next;
}

// ------------------------------------------------------------ event loop
// Wait up to TIMEOUT seconds (negative: forever) for process output or a
// timer. WAIT_PROC: return as soon as that process produced output.
// Returns true if any process output was handled.
// What P's pipe takes now of the text queued for it. False when it is closed.
static bool write_unsent(ProcObj* x) {
  while (x->in_fd >= 0 && x->unsent_off < x->unsent.size()) {
    const ssize_t w = ::write(x->in_fd, x->unsent.data() + x->unsent_off, x->unsent.size() - x->unsent_off);
    if (w > 0) { x->unsent_off += size_t(w); continue; }
    if (w < 0 && errno == EINTR) continue;
    if (w < 0 && errno == EAGAIN) return true;
    std::string().swap(x->unsent);
    x->unsent_off = 0;
    return false;
  }
  if (x->unsent_off >= x->unsent.size()) {
    std::string().swap(x->unsent);
    x->unsent_off = 0;
  }
  return true;
}
static bool has_unsent(const ProcObj* x) { return x->in_fd >= 0 && x->unsent_off < x->unsent.size(); }

// Until when a child that was told to stop is asked for often: its exit_fd says only that it is gone.
static double stop_expected_until = 0;
static void expect_stop(int signal) {
  if (signal == SIGSTOP || signal == SIGTSTP || signal == SIGTTIN || signal == SIGTTOU) stop_expected_until = now_seconds() + 0.5;
}

static bool wait_events(double timeout, ProcObj* wait_proc, bool just_this_one, bool stop_on_input = false) {
  // process.c wait_reading_process_output: once some output was handled the
  // select timeout drops to READ_OUTPUT_DELAY_INCREMENT (10ms), and the loop
  // ends at the first select that times out, i.e. when output pauses.
  // A timer that shortens that select doesn't end it early (got_output_end_time).
  bool got = false;
  double settle_end = 0;
  double deadline = timeout < 0 ? INFINITY : now_seconds() + timeout;
  for (;;) {
    // keyboard.c: while-no-input binds throw-on-input; a wait inside it
    // (a request to a language server, accept-process-output) ends by
    // throwing to that tag as soon as input arrives
    if (Value tag = find_symbol_value(Q<"throw-on-input">); !nilp(tag) && tag != Qunbound &&
        elispp::host().input_pending())
      lisp_throw(tag, Qt);
    const auto runs = timer_runs;
    double next_timer = run_timers();
    // (a timer may have left an event to read, or changed what the host shows:
    // read_char looks, once what is ready here has been read)
    const bool timer_ran = stop_on_input && timer_runs != runs;
    reap_children();
    if (status_notify()) got = true;
    // Continue non-blocking TLS handshakes (retry every 10ms while pending).
    bool tls_retry = tls_continue_handshakes();
    if (tls_retry && status_notify()) got = true;
    bool tls_buffered = false;
    std::vector<pollfd> fds;
    std::vector<ProcObj*> owners;
    for (Value v : processes) {
      ProcObj* p = native_of<ProcObj>(v);
      if (p->out_fd < 0 || p->filter == Qt || p->status == ProcObj::St::Stop) continue;
      // Listening and connecting sockets are watched by netproc.cpp.
      if (p->status == ProcObj::St::Listen || p->status == ProcObj::St::Connect) continue;
      if (just_this_one && wait_proc && p != wait_proc) continue;
      if (tls_pending(p)) tls_buffered = true;
      fds.push_back({p->out_fd, POLLIN, 0});
      owners.push_back(p);
    }
    size_t nproc_fds = fds.size();
    std::vector<int> watch_ids;
    if (!just_this_one)
      for (auto& w : fd_watches) { fds.push_back({w.fd, w.events, 0}); watch_ids.push_back(w.id); }
    // Text still queued for a process goes on as its pipe has room.
    const size_t writer_slot = fds.size();
    std::vector<ProcObj*> writers;
    for (Value v : processes)
      if (ProcObj* p = native_of<ProcObj>(v); has_unsent(p)) { fds.push_back({p->in_fd, POLLOUT, 0}); writers.push_back(p); }
    // A child's exit ends the wait (reap_children does the rest).
    for (Value v : processes)
      if (ProcObj* p = native_of<ProcObj>(v); p->exit_fd >= 0) fds.push_back({p->exit_fd, POLLIN, 0});
    // The host's input, when the caller waits FOR input (read_char, sit-for):
    // pending input ends the wait at once (keyboard.c's READABLE_EVENTS), so a
    // key typed while a timer is pending isn't held for the poll interval.
    // accept-process-output and sleep-for don't stop for input, as in Emacs:
    // a synchronous request (eglot connecting) must still read its answer.
    const int input_fd = stop_on_input ? elispp::host().input_fd() : -1;
    const size_t input_slot = fds.size();
    if (input_fd >= 0) fds.push_back({input_fd, POLLIN, 0});
    double remaining = deadline - now_seconds();
    if (remaining < 0) remaining = 0;
    double wait = std::min(remaining, next_timer);
    bool settling = got && !wait_proc && timeout >= 0;
    if (settling) {
      if (settle_end == 0) settle_end = now_seconds() + 0.01;
      wait = std::min(wait, std::max(0.0, settle_end - now_seconds()));
    }
    // Other Lisp threads run while this one waits (thread.c releases the
    // global lock around the select in wait_reading_process_output).
    extern bool other_threads_runnable();
    extern bool thread_yield_point();
    if (other_threads_runnable()) {
      thread_yield_point();
      if (now_seconds() >= deadline) return got;
      wait = 0;
    }
    // A child whose exit no descriptor tells is asked every 20 ms, which kept an
    // editor with a language server awake for good; the others now and then, for
    // one that was stopped.
    bool live_children = false, untold = now_seconds() < stop_expected_until;
    for (Value v : processes)
      if (const ProcObj* p = native_of<ProcObj>(v); p->pid > 0 && !p->reaped) { live_children = true; untold |= p->exit_fd < 0; }
    if (live_children) wait = std::min(wait, untold ? 0.02 : 1.0);
    extern bool other_threads_alive();
    if (other_threads_alive()) wait = std::min(wait, 0.05);
    if (tls_retry) wait = std::min(wait, 0.01);
    if (tls_buffered || timer_ran) wait = 0;
    if (fds.empty() && !live_children && !std::isfinite(next_timer) && !std::isfinite(deadline)) return got;
    int ms = std::isfinite(wait) ? int(std::ceil(wait * 1000)) : -1;
    int r = fds.empty() ? (ms > 0 ? (usleep(useconds_t(ms) * 1000), 0) : 0) : poll(fds.data(), fds.size(), ms);
    // input pending ends the wait, but only after any process output that is
    // ready too has been read (or a stuck input fd would starve processes)
    const bool input_ready = input_fd >= 0 && r > 0 && fds[input_slot].revents;
    if (input_fd >= 0) {
      if (input_ready) --r;
      fds.pop_back();
    }
    if (input_ready && r <= 0 && !tls_buffered) return true;
    if (r > 0 || tls_buffered) {
      for (size_t i = 0; i < writers.size(); ++i)
        if (fds[writer_slot + i].revents) (void)write_unsent(writers[i]);
      for (size_t i = nproc_fds; i < writer_slot; ++i) {
        if (!fds[i].revents) continue;
        int id = watch_ids[i - nproc_fds];
        auto it = std::find_if(fd_watches.begin(), fd_watches.end(), [&](const FdWatch& w) { return w.id == id; });
        if (it == fd_watches.end()) continue;
        auto cb = it->cb;   // copy: the callback may unregister itself
        cb(fds[i].fd, fds[i].revents);
        got = true;
      }
      for (size_t i = 0; i < nproc_fds; ++i) {
        if (!(fds[i].revents & (POLLIN | POLLHUP | POLLERR)) && !tls_pending(owners[i])) continue;
        ssize_t n = read_process(owners[i]);
        if (n != 0 || owners[i]->out_fd < 0) got = true;
        if (wait_proc && owners[i] == wait_proc && n > 0) {
          reap_children();
          status_notify();
          return true;
        }
      }
    }
    reap_children();
    if (status_notify()) got = true;
    if (wait_proc && (wait_proc->out_fd < 0 && wait_proc->reaped && !wait_proc->status_changed)) return got;
    if (input_ready || timer_ran) return true;   // the output that was ready is read; now the input
    if (settling) {
      // More output: wait another READ_OUTPUT_DELAY_INCREMENT for the rest.
      if (r > 0 || tls_buffered) settle_end = now_seconds() + 0.01;
      else if (now_seconds() >= settle_end) return got;
    }
    if (now_seconds() >= deadline) return got;
  }
}

// ------------------------------------------------------------ spawning
struct Spawned {
  pid_t pid;
  int in_fd, out_fd, err_fd;
};

static Spawned spawn(const std::vector<std::string>& argv, int stdin_fd, int stdout_fd, int stderr_fd,
                     bool pipes_in, bool pipes_out, bool separate_err, const std::string& ctty = {}) {
  std::string prog = find_program(argv[0]);
  if (prog.empty())
    xsignal3(Qfile_missing, make_string_auto("Searching for program"), make_string_auto("No such file or directory"),
             make_string_auto(argv[0]));
  int in_pipe[2] = {-1, -1}, out_pipe[2] = {-1, -1}, err_pipe[2] = {-1, -1};
  if (pipes_in && pipe2(in_pipe, O_CLOEXEC) != 0) error("pipe failed");
  if (pipes_out && pipe2(out_pipe, O_CLOEXEC) != 0) error("pipe failed");
  if (separate_err && pipe2(err_pipe, O_CLOEXEC) != 0) error("pipe failed");
  posix_spawn_file_actions_t fa;
  posix_spawn_file_actions_init(&fa);
  if (pipes_in) posix_spawn_file_actions_adddup2(&fa, in_pipe[0], 0);
  else if (stdin_fd >= 0) posix_spawn_file_actions_adddup2(&fa, stdin_fd, 0);
  else posix_spawn_file_actions_addopen(&fa, 0, "/dev/null", O_RDONLY, 0);
  if (pipes_out) posix_spawn_file_actions_adddup2(&fa, out_pipe[1], 1);
  else if (stdout_fd >= 0) posix_spawn_file_actions_adddup2(&fa, stdout_fd, 1);
  else posix_spawn_file_actions_addopen(&fa, 1, "/dev/null", O_WRONLY, 0);
  if (separate_err) posix_spawn_file_actions_adddup2(&fa, err_pipe[1], 2);
  else if (stderr_fd >= 0) posix_spawn_file_actions_adddup2(&fa, stderr_fd, 2);
  else if (pipes_out) posix_spawn_file_actions_adddup2(&fa, out_pipe[1], 2);
  else if (stdout_fd >= 0) posix_spawn_file_actions_adddup2(&fa, stdout_fd, 2);
  else posix_spawn_file_actions_addopen(&fa, 2, "/dev/null", O_WRONLY, 0);
  if (!ctty.empty()) {
    // After setsid, opening the pty slave makes it the controlling terminal.
    posix_spawn_file_actions_addopen(&fa, 3, ctty.c_str(), O_RDWR, 0);
    posix_spawn_file_actions_addclose(&fa, 3);
  }
  std::string cwd = working_dir();
  posix_spawn_file_actions_addchdir_np(&fa, cwd.c_str());
  posix_spawnattr_t attr;
  posix_spawnattr_init(&attr);
  sigset_t def;
  sigemptyset(&def);
  // callproc.c emacs_spawn: the child gets default SIGINT/SIGQUIT/SIGPROF/
  // SIGPIPE even if they were ignored in Emacs (a shell's background job
  // starts with SIGINT and SIGQUIT ignored, so `kill -INT' wouldn't work).
  sigaddset(&def, SIGINT);
  sigaddset(&def, SIGQUIT);
  sigaddset(&def, SIGPROF);
  sigaddset(&def, SIGPIPE);
  sigaddset(&def, SIGCHLD);
  posix_spawnattr_setsigdefault(&attr, &def);
  posix_spawnattr_setflags(&attr, POSIX_SPAWN_SETSIGDEF | (ctty.empty() ? POSIX_SPAWN_SETPGROUP : POSIX_SPAWN_SETSID));
  posix_spawnattr_setpgroup(&attr, 0);
  std::vector<char*> args;
  for (auto& a : argv) args.push_back(const_cast<char*>(a.c_str()));
  args.push_back(nullptr);
  std::vector<std::string> env = env_strings(cwd);
  std::vector<char*> envp;
  for (auto& e : env) envp.push_back(const_cast<char*>(e.c_str()));
  envp.push_back(nullptr);
  pid_t pid;
  int rc = posix_spawn(&pid, prog.c_str(), &fa, &attr, args.data(), envp.data());
  posix_spawn_file_actions_destroy(&fa);
  posix_spawnattr_destroy(&attr);
  if (pipes_in) close(in_pipe[0]);
  if (pipes_out) close(out_pipe[1]);
  if (separate_err) close(err_pipe[1]);
  if (rc != 0) {
    if (pipes_in) close(in_pipe[1]);
    if (pipes_out) close(out_pipe[0]);
    if (separate_err) close(err_pipe[0]);
    xsignal3(Qfile_error, make_string_auto("Spawning child process"), make_string_auto(strerror(rc)), make_string_auto(argv[0]));
  }
  return {pid, pipes_in ? in_pipe[1] : -1, pipes_out ? out_pipe[0] : -1, separate_err ? err_pipe[0] : -1};
}

static std::vector<std::string> argv_of(Value program, Rest args) {
  std::vector<std::string> argv{str(as<String>(program))};
  for (Value a : args) argv.push_back(str(as<String>(a)));
  return argv;
}

// Insert decoded text at point in BUFFER (current buffer if t).
static void insert_text(Value buffer, std::string_view bytes) {
  bool na;
  std::string m = bytes_to_multibyte(bytes, &na);
  Value s = make_string(m, na);
  if (buffer == Qt) { funcall_lisp(Q<"insert">, {s}); return; }
  Value saved = current_buffer_value();
  funcall_lisp(Q<"set-buffer">, {buffer});
  funcall_lisp(Q<"insert">, {s});
  funcall_lisp(Q<"set-buffer">, {saved});
}

static Value call_process(Value program, Value infile, Value dest, Value display, Rest args, Value region) {
  std::vector<std::string> argv = argv_of(program, args);
  // DESTINATION: t | nil | 0 | BUFFER | (:file FILE) | (REAL STDERR)
  Value real = dest, err_dest = Qt;   // Qt: stderr goes with stdout
  if (consp(dest) && !(XCAR(dest) == Q<":file">)) {
    real = XCAR(dest);
    // callproc.c: only a list (REAL STDERR) names a stderr destination;
    // (REAL . X) leaves stderr with stdout.
    if (consp(XCDR(dest))) err_dest = XCAR(XCDR(dest));
  }
  bool discard = nilp(real) || (fixnump(real) && xfixnum(real) == 0);
  bool async = fixnump(real) && xfixnum(real) == 0;
  int out_file = -1;
  if (consp(real) && XCAR(real) == Q<":file">) {
    std::string path = expand_file_name(str(car(cdr(real))), "");
    out_file = open(path.c_str(), O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0666);
    if (out_file < 0) xsignal2(Qfile_error, make_string_auto("Opening output file"), car(cdr(real)));
  }
  Value out_buffer = Qnil;
  if (!discard && out_file < 0) {
    if (real == Qt) out_buffer = Qt;
    else {
      out_buffer = funcall_lisp(Q<"get-buffer-create">, {real});
    }
  }
  int err_file = -1;
  bool err_discard = nilp(err_dest);
  if (stringp(err_dest)) {
    std::string path = expand_file_name(str(err_dest), "");
    err_file = open(path.c_str(), O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0666);
  }
  int in_file = -1;
  if (stringp(infile)) {
    std::string path = expand_file_name(str(infile), "");
    in_file = open(path.c_str(), O_RDONLY | O_CLOEXEC);
    if (in_file < 0) xsignal3(Qfile_missing, make_string_auto("Opening process input file"), make_string_auto("No such file or directory"), infile);
  }
  bool feed_region = stringp(region);
  int null_fd = -1;
  if ((discard && !async) || err_discard) null_fd = open("/dev/null", O_WRONLY | O_CLOEXEC);
  int stderr_fd = err_file >= 0 ? err_file : err_discard ? null_fd : -1;
  Spawned s = spawn(argv, in_file, out_file >= 0 ? out_file : (discard ? null_fd : -1), stderr_fd, feed_region,
                    !discard && out_file < 0, false);
  if (in_file >= 0) close(in_file);
  if (out_file >= 0) close(out_file);
  if (err_file >= 0) close(err_file);
  if (null_fd >= 0) close(null_fd);
  // A filter (rg --passthru, a formatter) writes as it reads: with more than a
  // pipe holds on each side, feeding all the input before reading any output
  // is two programs waiting on each other for good.  So read while writing.
  std::string early;
  if (feed_region) {
    std::string data;
    for (int64_t c : string_to_chars(region)) {
      if (char_byte8_p(c)) data.push_back(char(char_to_byte8(c)));
      else append_char(data, c);
    }
    size_t off = 0;
    const bool both = !async && s.out_fd >= 0;
    bool out_open = both;
    if (both) fcntl(s.in_fd, F_SETFL, fcntl(s.in_fd, F_GETFL) | O_NONBLOCK);
    while (off < data.size()) {
      if (both) {
        pollfd fds[2] = {{s.in_fd, POLLOUT, 0}, {out_open ? s.out_fd : -1, POLLIN, 0}};
        if (::poll(fds, 2, -1) < 0) { if (errno == EINTR) continue; break; }
        if (fds[1].revents & (POLLIN | POLLHUP | POLLERR)) {
          char buf[65536];
          ssize_t n = ::read(s.out_fd, buf, sizeof buf);
          if (n > 0) early.append(buf, size_t(n));
          else if (!(n < 0 && errno == EINTR)) out_open = false;
        }
        if (!(fds[0].revents & (POLLOUT | POLLERR | POLLHUP))) continue;
      }
      ssize_t w = ::write(s.in_fd, data.data() + off, data.size() - off);
      if (w < 0 && (errno == EAGAIN || errno == EINTR)) continue;
      if (w <= 0) break;
      off += size_t(w);
    }
    close(s.in_fd);
  }
  if (async) return Qnil;
  if (s.out_fd >= 0) {
    std::string pending = std::move(early);
    char buf[65536];
    for (;;) {
      ssize_t n = ::read(s.out_fd, buf, sizeof buf);
      if (n <= 0) { if (n < 0 && errno == EINTR) continue; break; }
      pending.append(buf, size_t(n));
    }
    close(s.out_fd);
    // callproc.c: decode with coding-system-for-read, else the decoding part
    // of find-operation-coding-system for call-process, else of
    // default-process-coding-system; a unibyte buffer only gets EOL
    // conversion (raw_text_coding_system).
    Value saved = current_buffer_value();
    auto var = [](const char* n) { Value v = find_symbol_value(intern(n)); return v == Qunbound ? Qnil : v; };
    GcRoot keepsaved(saved);
    if (out_buffer != Qt) funcall_lisp(Q<"set-buffer">, {out_buffer});
    struct Restore {
      Value b;
      ~Restore() { if (!nilp(funcall_lisp(Q<"buffer-live-p">, {b}))) funcall_lisp(Q<"set-buffer">, {b}); }
    } restore{saved};
    Value val = var("coding-system-for-read");
    if (nilp(val)) {
      GcVec opargs;
      opargs.push_back(Q<"call-process">);
      opargs.push_back(program);
      opargs.push_back(infile);
      opargs.push_back(dest);
      opargs.push_back(display);
      for (int64_t i = 0; i < args.n; ++i) opargs.push_back(args[i]);
      Value cs = funcall(Q<"find-operation-coding-system">, opargs.data(), int64_t(opargs.size()));
      Value dpcs = var("default-process-coding-system");
      val = consp(cs) ? XCAR(cs) : consp(dpcs) ? XCAR(dpcs) : Qnil;
    }
    funcall_lisp(Q<"check-coding-system">, {val});
    if (nilp(val)) val = Q<"undecided">;
    if (!current_buffer()->multibyte) val = funcall_lisp(Q<"coding-system-change-text-conversion">, {val, Q<"raw-text">});
    GcRoot keepval(val);
    Value raw = make_string(pending, false);
    GcRoot keepraw(raw);
    Value text = funcall_lisp(Q<"decode-coding-string">, {raw, val, Qt});
    GcRoot keept(text);
    Value used = var("last-coding-system-used");
    if (xstring(text)->size > 0) funcall_lisp(Q<"insert">, {text});
    set_internal(Q<"last-coding-system-used">, used);
    if (!nilp(var("inherit-process-coding-system")) && !pending.empty())
      funcall_lisp(Q<"after-insert-file-set-buffer-file-coding-system">, {make_fixnum(int64_t(pending.size()))});
  }
  int st;
  while (waitpid(s.pid, &st, 0) < 0 && errno == EINTR) {}
  if (WIFEXITED(st)) return make_fixnum(WEXITSTATUS(st));
  if (WIFSIGNALED(st)) {
    const char* m = strsignal(WTERMSIG(st));
    return make_string_auto(m ? m : "signal");
  }
  return make_fixnum(-1);
}

Value register_process(ProcObj* p) {
  Value v = make_native(PVec::Process, p);
  p->self = v;
  processes.insert(processes.begin(), v);   // Vprocess_alist: newest first
  return v;
}

ProcObj::~ProcObj() { tls_free(tls); forget_exit(); }

void process_wait_briefly(double seconds) { wait_events(seconds, nullptr, false); }

// process.c finish_after_tls_connection: ask the NSM, then report `open'.
void finish_after_tls_connection(ProcObj* p) {
  Value proc = p->self;
  GcRoot k(proc);
  Value result = Qt;
  if (!nilp(funcall_lisp(Q<"fboundp">, {Q<"nsm-verify-connection">})))
    result = funcall_lisp(Q<"nsm-verify-connection">, {proc, funcall_lisp(Q<"plist-get">, {p->contact, Q<":host">}),
                                                        funcall_lisp(Q<"plist-get">, {p->contact, Q<":service">})});
  auto deactivate = [&] {
    tls_deinit(p);
    if (p->in_fd >= 0) close(p->in_fd);
    if (p->out_fd >= 0 && p->out_fd != p->in_fd) close(p->out_fd);
    p->in_fd = p->out_fd = -1;
  };
  if (nilp(result)) {
    p->status = ProcObj::St::Failed;
    p->fail_msg = "The Network Security Manager stopped the connections";
    deactivate();
  } else if (p->out_fd < 0) {
    p->status = ProcObj::St::Failed;
    p->fail_msg.clear();
    deactivate();
  } else if (p->status == ProcObj::St::Connect || p->connect_watch < 0) {
    // The connection is up: say "open" now (before any output is read).
    p->status = ProcObj::St::Run;
    run_sentinel_msg(p, make_string_auto("open\n"));
  }
}

static Value unique_name(Value name) {
  std::string base = str(name), n = base;
  for (int i = 1;; ++i) {
    bool taken = false;
    for (Value v : processes) if (str(native_of<ProcObj>(v)->name) == n) { taken = true; break; }
    if (!taken) return make_string_auto(n);
    n = base + "<" + std::to_string(i) + ">";
  }
}
Value unique_process_name(Value name) { return unique_name(name); }

Value plist_get_kw(const Value* a, int64_t n, const char* kw) {
  for (int64_t i = 0; i + 1 < n; i += 2)
    if (symbolp(a[i]) && symbol_name(a[i]) == kw) return a[i + 1];
  return Qunbound;
}
static Value plist_get_kw(Rest r, const char* kw) { return plist_get_kw(r.p, r.n, kw); }

// Give P a process mark at the end of its buffer.
void setup_process_coding(ProcObj* p, Value coding_arg, Value op_args) {
  auto var = [](const char* n) { Value v = find_symbol_value(intern(n)); return v == Qunbound ? Qnil : v; };
  Value coding_systems = Qt;
  GcRoot kc(coding_systems);
  auto find = [&] {
    if (coding_systems == Qt) {
      coding_systems = Qnil;
      if (consp(op_args)) {
        GcVec args;
        for (Value l = op_args; consp(l); l = XCDR(l)) args.push_back(XCAR(l));
        coding_systems = funcall(Q<"find-operation-coding-system">, args.data(), int64_t(args.size()));
      }
    }
  };
  auto unibyte_buffer = [&] {
    if (pvecp(p->buffer, PVec::Buffer))
      return nilp(funcall_lisp(Q<"buffer-local-value">, {Q<"enable-multibyte-characters">, p->buffer}));
    return nilp(default_value(Q<"enable-multibyte-characters">));
  };
  Value val;
  bool real = p->kind == ProcObj::Kind::Real;
  if (!nilp(coding_arg)) val = consp(coding_arg) ? XCAR(coding_arg) : coding_arg;
  else if (!nilp(var("coding-system-for-read"))) val = var("coding-system-for-read");
  else if (!real && unibyte_buffer()) val = Qnil;
  else {
    find();
    if (consp(coding_systems)) val = XCAR(coding_systems);
    else if (consp(var("default-process-coding-system"))) val = XCAR(var("default-process-coding-system"));
    else val = Qnil;
  }
  p->coding = val;
  if (!nilp(coding_arg)) val = consp(coding_arg) ? XCDR(coding_arg) : coding_arg;
  else if (!nilp(var("coding-system-for-write"))) val = var("coding-system-for-write");
  else if (!real && nilp(var("enable-multibyte-characters"))) val = Qnil;
  else {
    find();
    if (consp(coding_systems)) val = XCDR(coding_systems);
    else if (consp(var("default-process-coding-system"))) val = XCDR(var("default-process-coding-system"));
    else val = Qnil;
  }
  p->encode_coding = val;
}

// Give P a process mark at the end of its buffer.
void init_process_mark(ProcObj* p) {
  Value m = funcall_lisp(Q<"make-marker">, {});
  GcRoot keep(m);
  if (pvecp(p->buffer, PVec::Buffer)) {
    Value saved = current_buffer_value();
    funcall_lisp(Q<"set-buffer">, {p->buffer});
    funcall_lisp(Q<"set-marker">, {m, funcall_lisp(Q<"point-max">, {}), p->buffer});
    funcall_lisp(Q<"set-buffer">, {saved});
  }
  p->mark = m;
}

// make-pipe-process (process.c Fmake_pipe_process).
static Value make_pipe_process(Rest r) {
  auto get = [&](const char* k) { Value v = plist_get_kw(r, k); return v == Qunbound ? Qnil : v; };
  Value name = get(":name");
  if (!stringp(name)) error(":name value not a string");
  int fds_in[2], fds_out[2];
  if (pipe2(fds_in, O_CLOEXEC) != 0) error("Creating pipe failed");
  if (pipe2(fds_out, O_CLOEXEC) != 0) { close(fds_in[0]); close(fds_in[1]); error("Creating pipe failed"); }
  auto* p = new ProcObj;
  p->kind = ProcObj::Kind::Pipe;
  p->name = unique_name(name);
  Value buffer = plist_get_kw(r, ":buffer");
  if (buffer == Qunbound) buffer = name;
  p->buffer = nilp(buffer) ? Qnil : funcall_lisp(Q<"get-buffer-create">, {buffer});
  // We read fds_in[0]; children write fds_in[1] (make-process :stderr).
  p->out_fd = fds_in[0];
  p->err_fd = fds_in[1];
  p->in_fd = fds_out[1];
  close(fds_out[0]);
  set_nonblock(p->out_fd);
  p->pid = -1;
  p->reaped = true;
  p->filter = get(":filter");
  p->sentinel = get(":sentinel");
  p->query_on_exit = nilp(get(":noquery"));
  // make-pipe-process: like a network stream without host/service.
  setup_process_coding(p, get(":coding"), Qnil);
  p->contact = Qt;
  if (!nilp(get(":stop"))) p->status = ProcObj::St::Stop;
  Value v = register_process(p);
  GcRoot keep(v);
  init_process_mark(p);
  return v;
}

static Value make_process(Rest r) {
  auto get = [&](const char* k) { Value v = plist_get_kw(r, k); return v == Qunbound ? Qnil : v; };
  Value name = get(":name"), command = get(":command"), buffer = get(":buffer");
  if (!stringp(name)) error(":name value not a string");
  if (!consp(command)) error(":command value not a list");
  if (!nilp(get(":stop"))) error(":stop flag is not supported for make-process");
  std::vector<std::string> argv;
  for (Value l = command; consp(l); l = XCDR(l)) argv.push_back(str(as<String>(XCAR(l))));
  Value stderr_v = get(":stderr");
  bool separate = !nilp(stderr_v);
  // :connection-type: pipe | pty | (STDIN . STDOUT); nil means process-connection-type.
  bool dflt_pty = !nilp(find_symbol_value(Q<"process-connection-type">));
  Value ct = plist_get_kw(r, ":connection-type");
  if (ct == Qunbound) ct = Qnil;
  auto is_pty = [&](Value x) { return nilp(x) ? dflt_pty : x != Q<"pipe">; };
  bool pty_in = is_pty(consp(ct) ? XCAR(ct) : ct), pty_out = is_pty(consp(ct) ? XCDR(ct) : ct);
  // A pipe process given as :stderr receives the child's stderr directly.
  ProcObj* err_pipe_proc = pvecp(stderr_v, PVec::Process) ? native_of<ProcObj>(stderr_v) : nullptr;
  if (err_pipe_proc && err_pipe_proc->kind != ProcObj::Kind::Pipe) error("Process is not a pipe process");
  std::string in_slave, out_slave;
  int in_master = -1, out_master = -1, in_slave_fd = -1, out_slave_fd = -1;
  if (pty_out) {
    if (auto p = open_pty()) { out_master = p->master; out_slave_fd = p->slave; out_slave = std::move(p->name); }
    else pty_out = false;
  }
  if (pty_in) {
    if (pty_out) { in_slave = out_slave; in_master = fcntl(out_master, F_DUPFD_CLOEXEC, 0); in_slave_fd = fcntl(out_slave_fd, F_DUPFD_CLOEXEC, 0); }
    else if (auto p = open_pty()) { in_master = p->master; in_slave_fd = p->slave; in_slave = std::move(p->name); }
    else pty_in = false;
  }
  Spawned s;
  try {
    s = spawn(argv, in_slave_fd, out_slave_fd, err_pipe_proc ? err_pipe_proc->err_fd : -1, !pty_in, !pty_out,
              separate && !err_pipe_proc, pty_out ? out_slave : in_slave);
  } catch (...) {
    for (int fd : {in_master, out_master, in_slave_fd, out_slave_fd}) if (fd >= 0) close(fd);
    throw;
  }
  for (int fd : {in_slave_fd, out_slave_fd}) if (fd >= 0) close(fd);
  if (err_pipe_proc && err_pipe_proc->err_fd >= 0) { close(err_pipe_proc->err_fd); err_pipe_proc->err_fd = -1; }
  if (pty_in) s.in_fd = in_master;
  if (pty_out) s.out_fd = out_master;
  auto* p = new ProcObj;
  p->tty_in = in_slave;
  p->tty_out = out_slave;
  if (pty_out && !separate) p->tty_err = out_slave;
  p->name = unique_name(name);
  p->command = command;
  p->buffer = nilp(buffer) ? Qnil : funcall_lisp(Q<"get-buffer-create">, {buffer});
  p->pid = s.pid;
#ifdef SYS_pidfd_open
  p->exit_fd = int(syscall(SYS_pidfd_open, s.pid, 0));
#endif
  p->in_fd = s.in_fd;
  p->out_fd = s.out_fd;
  fcntl(p->out_fd, F_SETFL, fcntl(p->out_fd, F_GETFL) | O_NONBLOCK);
  set_nonblock(p->in_fd);   // timers and filters run while a long send waits (process.c create_process)
  p->filter = plist_get_kw(r, ":filter") == Qunbound ? Qnil : get(":filter");
  p->sentinel = plist_get_kw(r, ":sentinel") == Qunbound ? Qnil : get(":sentinel");
  Value noquery = get(":noquery");
  p->query_on_exit = nilp(noquery);
  {
    Value op = cons(Q<"start-process">, cons(p->name, cons(p->buffer, command)));
    GcRoot kop(op);
    setup_process_coding(p, get(":coding"), op);
  }
  if (!nilp(get(":stop"))) error(":stop flag is not supported for make-process");
  Value v = register_process(p);
  GcRoot keep(v);
  init_process_mark(p);
  if (separate) {
    if (err_pipe_proc) {
      p->stderr_target = stderr_v;
    } else {
      // process.c: :stderr BUFFER makes a pipe process "NAME stderr" feeding it.
      auto* e = new ProcObj;
      e->kind = ProcObj::Kind::Pipe;
      e->name = unique_name(make_string_auto(str(p->name) + " stderr"));
      e->buffer = funcall_lisp(Q<"get-buffer-create">, {stderr_v});
      e->out_fd = s.err_fd;
      e->pid = -1;
      e->reaped = true;
      e->contact = Qt;
      e->query_on_exit = p->query_on_exit;
      e->coding = p->coding;
      e->encode_coding = p->encode_coding;
      set_nonblock(e->out_fd);
      Value ev = register_process(e);
      GcRoot keepe(ev);
      init_process_mark(e);
      p->stderr_target = ev;
    }
  }
  return v;
}

// ------------------------------------------------------------ public API
}  // namespace el

namespace elispp {
std::vector<int> Runtime::event_fds() {
  std::vector<int> fds;
  for (el::Value v : el::processes) {
    auto* p = el::native_of<el::ProcObj>(v);
    if (p->out_fd >= 0) fds.push_back(p->out_fd);
  }
  return fds;
}
bool Runtime::dispatch_events(double timeout) { return el::wait_events(timeout, nullptr, false); }
double Runtime::next_timer_delay() {
  el::Value list = el::find_symbol_value(el::Q<"timer-list">);
  double best = INFINITY, t = el::now_seconds();
  for (el::Value l = list; el::consp(l); l = el::XCDR(l))
    if (el::recordp(el::XCAR(l)) || el::vectorp(el::XCAR(l))) best = std::min(best, el::timer_time(el::XCAR(l)) - t);
  return std::isfinite(best) ? std::max(0.0, best) : -1;
}
}  // namespace elispp

namespace el {

bool wait_events_for_sleep(double seconds) { return wait_events(seconds, nullptr, false); }
// read_char's wait for the next event: returns as soon as input is pending.
bool wait_events_for_input(double seconds) { return wait_events(seconds, nullptr, false, true); }
// keyboard.c READABLE_EVENTS_DO_TIMERS_NOW: run the timers that are due.
void run_due_timers() { run_timers(); }
bool any_process_io() {
  for (Value v : processes)
    if (native_of<ProcObj>(v)->out_fd >= 0) return true;
  return false;
}

EL_INIT_PRIO(init_process, 150) {
  signal(SIGPIPE, SIG_IGN);
  defvar_lisp("exec-path", Qnil);
  {
    const char* path = std::getenv("PATH");
    std::string s = path ? path : "/usr/bin:/bin";
    Value l = Qnil;
    size_t i = 0;
    std::vector<std::string> parts;
    while (i <= s.size()) {
      size_t j = s.find(':', i);
      if (j == std::string::npos) j = s.size();
      parts.push_back(s.substr(i, j - i));
      i = j + 1;
    }
    for (auto it = parts.rbegin(); it != parts.rend(); ++it) l = cons(make_string_auto(*it), l);
    set_default(Q<"exec-path">, l);
  }
  defvar_lisp("exec-suffixes", list1(make_string_auto("")));
  defvar_lisp("process-connection-type", Qt);
  defvar_lisp("process-adaptive-read-buffering", Qt);
  defvar_lisp("process-error-pause-time", make_fixnum(1));
  defvar_lisp("read-process-output-max", make_fixnum(65536));
  defvar_lisp("process-prioritize-lower-fds", Qnil);
  defvar_lisp("delete-exited-processes", Qt);
  defvar_lisp("internal--daemon-sockname", Qnil);
  defvar_lisp("timer-list", Qnil);
  defvar_lisp("timer-idle-list", Qnil);

  DEFUN("call-process", (Str program, Opt<Value> infile, Opt<Value> dest, Opt<Value> display, Rest args) -> Value {
    return call_process(program, infile.value_or(Qnil), dest.value_or(Qnil), display.value_or(Qnil), args, Qnil);
  });
  DEFUN("call-process-region", (Value start, Value end, Str program, Opt<Value> del, Opt<Value> dest,
                                Opt<Value> display, Rest args) -> Value {
    Value text = stringp(start) ? start
                 : nilp(start) ? funcall_lisp(Q<"buffer-string">, {})
                               : funcall_lisp(Q<"buffer-substring-no-properties">, {start, end});
    GcRoot keep(text);
    if (del && !nilp(*del) && !stringp(start)) {
      if (nilp(start)) funcall_lisp(Q<"erase-buffer">, {});
      else funcall_lisp(Q<"delete-region">, {start, end});
    }
    return call_process(program, Qnil, dest.value_or(Qnil), display.value_or(Qnil), args, text);
  });
  DEFUN("make-process", (Rest r) -> Value {
    if (r.n == 0) return Qnil;
    if (!nilp(plist_get_kw(r, ":file-handler")) && !(plist_get_kw(r, ":file-handler") == Qunbound)) {
      Value dd = find_symbol_value(Q<"default-directory">);
      Value fh = stringp(dd) ? funcall_lisp(Q<"find-file-name-handler">, {dd, Q<"make-process">}) : Qnil;
      if (!nilp(fh)) {
        GcVec args;
        args.push_back(Q<"make-process">);
        for (Value v : r) args.push_back(v);
        return funcall(fh, args.data(), int64_t(args.size()));
      }
    }
    return make_process(r);
  });
  DEFUN("processp", (Value p) -> bool { return pvecp(p, PVec::Process); });
  DEFUN("process-list", () -> Value {
    Value l = Qnil;
    for (auto it = processes.rbegin(); it != processes.rend(); ++it) l = cons(*it, l);   // same order
    return l;
  });
  DEFUN("get-process", (Value name) -> Value {
    if (pvecp(name, PVec::Process)) return name;
    if (pvecp(name, PVec::Buffer)) {
      for (Value v : processes) if (native_of<ProcObj>(v)->buffer == name) return v;
      return Qnil;
    }
    for (Value v : processes) if (equal(native_of<ProcObj>(v)->name, name)) return v;
    return Qnil;
  });
  DEFUN("get-buffer-process", (Value b) -> Value {
    if (nilp(b)) return Qnil;
    Value buf = funcall_lisp(Q<"get-buffer">, {b});
    if (nilp(buf)) return Qnil;
    for (Value v : processes) {
      ProcObj* p = native_of<ProcObj>(v);
      if (p->buffer == buf) return v;   // any process in process-list
    }
    for (Value v : processes) if (native_of<ProcObj>(v)->buffer == buf) return v;
    return Qnil;
  });
  DEFUN("process-name", (Value p) -> Value { return proc(p)->name; });
  DEFUN("process-command", (Value p) -> Value { return proc(p)->command; });
  DEFUN("process-id", (Value p) -> Value { return proc(p)->pid > 0 ? make_fixnum(proc(p)->pid) : Qnil; });
  DEFUN("process-buffer", (Value p) -> Value { return proc(p)->buffer; });
  DEFUN("set-process-buffer", (Value p, Value b) -> Value {
    proc(p)->buffer = b;
    return b;
  });
  DEFUN("process-mark", (Value p) -> Value { return proc(p)->mark; });
  DEFUN("process-filter", (Value p) -> Value {
    Value f = proc(p)->filter;
    return nilp(f) ? Q<"internal-default-process-filter"> : f;
  });
  DEFUN("set-process-filter", (Value p, Value f) -> Value { return proc(p)->filter = f; });
  DEFUN("process-sentinel", (Value p) -> Value {
    Value s = proc(p)->sentinel;
    return nilp(s) ? Q<"internal-default-process-sentinel"> : s;
  });
  DEFUN("set-process-sentinel", (Value p, Value s) -> Value { return proc(p)->sentinel = s; });
  DEFUN("process-status", (Value p) -> Value {
    if (stringp(p)) {
      Value r = funcall_lisp(Q<"get-process">, {p});
      if (nilp(r)) return Qnil;
      p = r;
    }
    ProcObj* x = get_process(p);
    reap_children();
    return status_symbol(x);
  });
  DEFUN("process-exit-status", (Value p) -> int64_t {
    ProcObj* x = proc(p);
    reap_children();
    return x->status == ProcObj::St::Exit || x->status == ProcObj::St::Signal || x->status == ProcObj::St::Failed ? x->code : 0;
  });
  DEFUN("process-live-p", (Value p) -> Value {
    if (!pvecp(p, PVec::Process)) return Qnil;
    ProcObj* x = native_of<ProcObj>(p);
    reap_children();
    // Live until reaped *and* its output drained, like Emacs (status open/run/stop).
    bool live = x->status == ProcObj::St::Run || x->status == ProcObj::St::Stop || x->status == ProcObj::St::Open ||
                x->status == ProcObj::St::Listen || x->status == ProcObj::St::Connect;
    return live ? cons(status_symbol(x), Qnil) : Qnil;
  });
  DEFUN("process-type", (Value p) -> Value {
    switch (get_process(p)->kind) {
      case ProcObj::Kind::Real: return Q<"real">;
      case ProcObj::Kind::Pipe: return Q<"pipe">;
      case ProcObj::Kind::Network: return Q<"network">;
      case ProcObj::Kind::Serial: return Q<"serial">;
    }
    return Qnil;
  });
  DEFUN("process-plist", (Value p) -> Value { return proc(p)->plist; });
  DEFUN("set-process-plist", (Value p, Value pl) -> Value { return proc(p)->plist = pl; });
  DEFUN("process-get", (Value p, Value prop) -> Value { return funcall_lisp(Q<"plist-get">, {proc(p)->plist, prop}); });
  DEFUN("process-put", (Value p, Value prop, Value v) -> Value {
    ProcObj* x = proc(p);
    x->plist = funcall_lisp(Q<"plist-put">, {x->plist, prop, v});
    return v;
  });
  DEFUN("process-query-on-exit-flag", (Value p) -> bool { return proc(p)->query_on_exit; });
  DEFUN("set-process-query-on-exit-flag", (Value p, Value f) -> Value { proc(p)->query_on_exit = !nilp(f); return f; });
  // process.c: kept per process; elispp's decoders do not consult it.
  DEFUN("set-process-inherit-coding-system-flag", (Value p, Value f) -> Value {
    proc(p)->inherit_coding = !nilp(f);
    return f;
  });
  DEFUN("process-inherit-coding-system-flag", (Value p) -> bool { return proc(p)->inherit_coding; });
  DEFUN("process-coding-system", (Value p) -> Value {
    ProcObj* x = proc(p);
    return cons(x->coding, x->encode_coding);
  });
  DEFUN("set-process-coding-system", (Value p, Opt<Value> dec, Opt<Value> enc) -> Value {
    ProcObj* x = proc(p);
    Value d = dec.value_or(Qnil), e = enc.value_or(Qnil);
    if (!nilp(d)) funcall_lisp(Q<"check-coding-system">, {d});
    if (!nilp(e)) funcall_lisp(Q<"check-coding-system">, {e});
    x->coding = d;
    x->encode_coding = e;
    return Qnil;
  });
  DEFUN("process-tty-name", (Value p, Opt<Value> stream) -> Value {
    ProcObj* x = proc(p);
    Value s = stream.value_or(Qnil);
    const std::string& n = nilp(s) || s == Q<"stdin"> ? x->tty_in : s == Q<"stdout"> ? x->tty_out
                           : s == Q<"stderr"> ? x->tty_err : (error("Unknown stream"), x->tty_in);
    return n.empty() ? Qnil : make_string_auto(n);
  });
  DEFUN("process-contact", (Value p, Opt<Value> key, Opt<Value> nb) -> Value {
    ProcObj* x = proc(p);
    if (x->kind == ProcObj::Kind::Real) return Qt;
    Value k = key.value_or(Qnil);
    Value c = x->contact;
    if (x->kind == ProcObj::Kind::Pipe) return k == Qt ? Qnil : nilp(k) ? Qt : Qnil;
    if (k == Qt) return c;
    if (nilp(k)) {
      if (x->kind == ProcObj::Kind::Serial)
        return list2(funcall_lisp(Q<"plist-get">, {c, Q<":port">}), funcall_lisp(Q<"plist-get">, {c, Q<":speed">}));
      Value h = funcall_lisp(Q<"plist-get">, {c, Q<":host">});
      Value s = funcall_lisp(Q<"plist-get">, {c, Q<":service">});
      return list2(h, s);
    }
    return funcall_lisp(Q<"plist-get">, {c, k});
  });
  DEFUN("process-thread", (Value p) -> Value { return Qnil; });
  DEFUN("set-process-thread", (Value p, Value t) -> Value { return t; });
  DEFUN("set-process-window-size", (Value p, Value h, Value w) -> Value { return Qnil; });
  DEFUN("process-running-child-p", (Opt<Value> p) -> Value { return Qnil; });
  // Waiting for room runs timers and filters, and one of them may send to the
  // same process: what it sends goes after what was here first, never into it.
  static const auto flush_unsent = [](ProcObj* x) {
    while (has_unsent(x)) {
      if (!write_unsent(x)) error("Process %s no longer connected to pipe; closed it", str(x->name).c_str());
      if (has_unsent(x)) wait_events(0.01, nullptr, false);   // ends as soon as there is room
    }
  };
  DEFUN("process-send-string", (Value p, Str s) -> Value {
    ProcObj* x = get_process(p);
    if (x->kind == ProcObj::Kind::Network) {
      // send_process: wait_while_connecting, wait_for_tls_negotiation.
      while (x->status == ProcObj::St::Connect) wait_events(0.02, nullptr, false);
      while (tls_active(x) && !tls_ready(x) && x->status != ProcObj::St::Failed) {
        funcall_lisp(Q<"add-to-log">, {make_string_auto("Waiting for TLS...")});
        wait_events(0.02, nullptr, false);
      }
      if (x->status != ProcObj::St::Run && x->status != ProcObj::St::Open && x->status != ProcObj::St::Stop)
        error("Process %s not running: %s", str(x->name).c_str(), status_message(x).c_str());
    }
    if (x->in_fd < 0) error("Process %s not running", str(x->name).c_str());
    std::string data;
    Value ec = x->encode_coding;
    bool utf8 = nilp(ec) || ec == Q<"utf-8"> || ec == Q<"utf-8-unix"> || ec == Q<"undecided"> ||
                ec == Q<"prefer-utf-8"> || ec == Q<"utf-8-emacs-unix"> || ec == Q<"binary"> || ec == Q<"no-conversion">;
    if (!xstring(s.value())->multibyte()) {
      // send_process: a unibyte source is raw bytes (src_multibyte = 0).
      data.assign(xstring(s.value())->sv());
    } else if (!utf8) {
      Value enc = funcall_lisp(Q<"encode-coding-string">, {s.value(), ec, Qt});
      data.assign(xstring(enc)->sv());
    } else if (std::string_view sv = xstring(s.value())->sv();
               sv.find('\xC0') == std::string_view::npos && sv.find('\xC1') == std::string_view::npos) {
      data.assign(sv);   // no raw bytes in it: its own bytes are its UTF-8
    } else {
      for (int64_t c : string_to_chars(s)) {
        if (char_byte8_p(c)) data.push_back(char(char_to_byte8(c)));
        else append_char(data, c);
      }
    }
    size_t off = 0;
    if (x->datagram) {
      // process.c send_process: a datagram goes to the current datagram address.
      extern ssize_t send_datagram(ProcObj* p, const std::string& data);
      if (send_datagram(x, data) < 0) error("Process %s no longer connected to pipe; closed it", str(x->name).c_str());
      return Qnil;
    }
    if (tls_active(x)) {
      while (off < data.size()) {
        ssize_t w = tls_write(x, data.data() + off, data.size() - off);
        if (w > 0) { off += size_t(w); continue; }
        if (errno == EAGAIN || errno == EINTR) { wait_events(0.01, nullptr, false); continue; }
        error("Process %s no longer connected to pipe; closed it", str(x->name).c_str());
      }
      return Qnil;
    }
    if (data.size() > (1u << 16)) grow_pipe(x->in_fd, &x->big_in);
    if (has_unsent(x)) x->unsent += data;
    else { x->unsent = std::move(data); x->unsent_off = 0; }
    if (!write_unsent(x)) error("Process %s no longer connected to pipe; closed it", str(x->name).c_str());
    // A long text (a whole file, told to a language server) goes on from the
    // event loop as the pipe takes it: the keys don't wait for the reader.
    if (x->unsent.size() - x->unsent_off > (1u << 18)) return Qnil;
    flush_unsent(x);
    return Qnil;
  });
  DEFUN("process-send-region", (Value p, Value a, Value b) -> Value {
    return funcall_lisp(Q<"process-send-string">, {p, funcall_lisp(Q<"buffer-substring-no-properties">, {a, b})});
  });
  DEFUN("process-send-eof", (Opt<Value> p) -> Value {
    ProcObj* x = get_process(p.value_or(Qnil));
    if (x->in_fd >= 0) flush_unsent(x);
    // process.c: a pty gets the VEOF char (canonical mode turns it into EOF);
    // pipes and sockets are closed for writing.
    if (!x->tty_in.empty()) {
      if (x->in_fd >= 0) {
        static const char eot = 4;
        ssize_t w;
        do w = write(x->in_fd, &eot, 1); while (w < 0 && errno == EINTR);
      }
      return x->self;
    }
    if (x->in_fd >= 0) {
      // process.c: network connections (and socketpairs) are shut down for
      // writing so the peer sees EOF; the duplicated read fd stays open.
      if (x->in_fd == x->out_fd || x->kind == ProcObj::Kind::Network) shutdown(x->in_fd, SHUT_WR);
      if (x->in_fd != x->out_fd) close(x->in_fd);
      x->in_fd = -1;
    }
    return x->self;
  });
  auto sig = [](Value p, int s, bool group) -> Value {
    ProcObj* x = proc(p);
    if (x->pid > 0 && !x->reaped) {
      if (group) kill(-x->pid, s);
      else kill(x->pid, s);
    }
    return x->self;
  };
  (void)sig;
  DEFUN("internal-default-signal-process", (Value p, Value s, Opt<Value> remote) -> Value {
    int signo = fixnump(s) ? int(xfixnum(s)) : SIGTERM;
    if (symbolp(s)) {
      std::string n(symbol_name(s));
      if (n.starts_with("SIG")) n = n.substr(3);
      static const std::pair<const char*, int> names[] = {{"HUP", SIGHUP}, {"INT", SIGINT}, {"QUIT", SIGQUIT},
          {"KILL", SIGKILL}, {"TERM", SIGTERM}, {"USR1", SIGUSR1}, {"USR2", SIGUSR2}, {"STOP", SIGSTOP},
          {"CONT", SIGCONT}, {"TSTP", SIGTSTP}, {"ALRM", SIGALRM}, {"CHLD", SIGCHLD}, {"PIPE", SIGPIPE}};
      for (auto& [k, v] : names) if (n == k) signo = v;
    }
    pid_t pid = fixnump(p) ? pid_t(xfixnum(p)) : (proc(p)->pid);
    expect_stop(signo);
    return make_fixnum(pid > 0 && kill(pid, signo) == 0 ? 0 : -1);
  });
  DEFUN("signal-process", (Value p, Value s, Opt<Value> remote) -> Value {
    return funcall_lisp(Q<"internal-default-signal-process">, {p, s});
  });
  DEFUN("kill-process", (Opt<Value> p, Opt<Value> group) -> Value {
    ProcObj* x = proc(p ? *p : funcall_lisp(Q<"get-buffer-process">, {current_buffer_value()}));
    if (x->pid > 0 && !x->reaped) kill(x->pid, SIGKILL);
    return x->self;
  });
  DEFUN("interrupt-process", (Opt<Value> p, Opt<Value> group) -> Value {
    ProcObj* x = proc(p ? *p : funcall_lisp(Q<"get-buffer-process">, {current_buffer_value()}));
    if (x->pid > 0 && !x->reaped) kill(x->pid, SIGINT);
    return x->self;
  });
  DEFUN("internal-default-interrupt-process", (Opt<Value> p, Opt<Value> group) -> Value {
    return funcall_lisp(Q<"interrupt-process">, {p.value_or(Qnil)});
  });
  DEFUN("quit-process", (Opt<Value> p, Opt<Value> group) -> Value {
    ProcObj* x = proc(p ? *p : funcall_lisp(Q<"get-buffer-process">, {current_buffer_value()}));
    if (x->pid > 0 && !x->reaped) kill(x->pid, SIGQUIT);
    return x->self;
  });
  DEFUN("stop-process", (Opt<Value> p, Opt<Value> group) -> Value {
    ProcObj* x = proc(p ? *p : funcall_lisp(Q<"get-buffer-process">, {current_buffer_value()}));
    if (x->kind == ProcObj::Kind::Network || x->kind == ProcObj::Kind::Serial || x->kind == ProcObj::Kind::Pipe) {
      // process.c: stopping a connection just stops reading from it.
      x->contact = funcall_lisp(Q<"plist-put">, {x->contact, Q<":stop">, Qt});
      if (x->status == ProcObj::St::Listen) x->stopped_listener = true;
      else if (x->status == ProcObj::St::Run) x->status = ProcObj::St::Stop;
      return x->self;
    }
    if (x->pid > 0 && !x->reaped) kill(x->pid, SIGSTOP), expect_stop(SIGSTOP);
    return x->self;
  });
  DEFUN("continue-process", (Opt<Value> p, Opt<Value> group) -> Value {
    ProcObj* x = proc(p ? *p : funcall_lisp(Q<"get-buffer-process">, {current_buffer_value()}));
    if (x->kind == ProcObj::Kind::Network || x->kind == ProcObj::Kind::Serial || x->kind == ProcObj::Kind::Pipe) {
      x->contact = funcall_lisp(Q<"plist-put">, {x->contact, Q<":stop">, Qnil});
      x->stopped_listener = false;
      if (x->status == ProcObj::St::Stop) x->status = ProcObj::St::Run;
      return x->self;
    }
    if (x->pid > 0 && !x->reaped) kill(x->pid, SIGCONT);
    x->status = ProcObj::St::Run;
    return x->self;
  });
  DEFUN("delete-process", (Opt<Value> p) -> Value {
    // process.c: (delete-process 'message) is the interactive form.
    Value arg = p.value_or(Qnil);
    if (arg == Q<"message">) arg = Qnil;
    ProcObj* x = get_process(arg);
    tls_deinit(x);   // process.c Fdelete_process: emacs_gnutls_deinit
    if (x->listen_watch >= 0) { unregister_fd(x->listen_watch); x->listen_watch = -1; }
    if (x->connect_watch >= 0) { unregister_fd(x->connect_watch); x->connect_watch = -1; }
    // A local-socket server removes its socket file.
    if (x->kind == ProcObj::Kind::Network && x->server) {
      Value local = funcall_lisp(Q<"plist-get">, {x->contact, Q<":local">});
      if (stringp(local)) unlink(std::string(xstring(local)->sv()).c_str());
    }
    // process.c: the sentinel runs only via status_notify, which walks
    // process-list, and (for subprocesses) only while the process is still
    // active, i.e. its termination hasn't been notified yet.  Deleting from
    // inside the sentinel therefore doesn't recurse.
    bool listed = std::find(processes.begin(), processes.end(), x->self) != processes.end();
    bool was_running = listed &&
        (x->kind != ProcObj::Kind::Real || x->status == ProcObj::St::Run ||
         x->status == ProcObj::St::Stop || x->status_changed);
    if (x->pid > 0 && !x->reaped) {
      kill(x->pid, SIGKILL);
      int st;
      waitpid(x->pid, &st, 0);
      x->reaped = true;
      x->forget_exit();
      if (x->status != ProcObj::St::Exit && x->status != ProcObj::St::Signal) {
        x->status = ProcObj::St::Signal;
        x->code = SIGKILL;
      }
    }
    if (x->in_fd >= 0) close(x->in_fd);
    if (x->out_fd >= 0 && x->out_fd != x->in_fd) close(x->out_fd);
    if (x->err_fd >= 0) close(x->err_fd);
    x->in_fd = x->out_fd = x->err_fd = -1;
    if (x->kind == ProcObj::Kind::Real) {
      // A terminated process keeps its exit status.
      if (x->status != ProcObj::St::Exit && x->status != ProcObj::St::Signal) {
        x->status = ProcObj::St::Signal;
        x->code = SIGKILL;
      }
    } else if (x->kind != ProcObj::Kind::Real || (x->status != ProcObj::St::Exit && x->status != ProcObj::St::Signal)) {
      // process.c: deleting a connection makes it (exit 0), shown as closed.
      // (Not a program that has exited and whose sentinel has not run yet: it
      // is told how the program ended, as process.c's update_status has it.
      // Told `closed', vc's sentinel signalled "Unexpected process state".)
      x->status = ProcObj::St::Closed;
    }
    std::erase(processes, x->self);
    if (was_running) {
      GcRoot keep(x->self);
      x->status_changed = false;
      // Emacs runs the sentinel with "killed\n" when deleting a live process.
      run_sentinel(x);
    }
    return Qnil;
  });
  DEFUN("accept-process-output", (Opt<Value> p, Opt<Value> secs, Opt<Value> ms, Opt<Value> just_this) -> bool {
    double t = 0;
    bool have_timeout = false;
    if (secs && numberp(*secs)) { t = fixnump(*secs) ? double(xfixnum(*secs)) : xfloat(*secs); have_timeout = true; }
    if (ms && fixnump(*ms)) { t += double(xfixnum(*ms)) / 1000.0; have_timeout = true; }
    ProcObj* x = p && !nilp(*p) ? proc(*p) : nullptr;
    if (x && x->out_fd < 0 && x->reaped && !x->status_changed) return false;
    return wait_events(have_timeout ? t : (x ? -1 : 0), x, just_this && !nilp(*just_this));
  });
  DEFUN("internal-default-process-filter", (Value p, Str text) -> Value {
    ProcObj* x = proc(p);
    if (!pvecp(x->buffer, PVec::Buffer) || nilp(funcall_lisp(Q<"buffer-live-p">, {x->buffer}))) return Qnil;
    Value saved = current_buffer_value();
    funcall_lisp(Q<"set-buffer">, {x->buffer});
    BufferObj* b = current_buffer();
    int64_t opoint = b->pt;
    Value mp = funcall_lisp(Q<"marker-position">, {x->mark});
    int64_t mark = fixnump(mp) ? xfixnum(mp) : b->zv;
    bool at_mark = opoint == mark;
    size_t depth = specpdl.size();
    specbind(Q<"inhibit-read-only">, Qt);
    b->pt = mark;
    funcall_lisp(Q<"insert-before-markers-and-inherit">, {text});
    funcall_lisp(Q<"set-marker">, {x->mark, make_fixnum(b->pt)});
    if (!at_mark) b->pt = opoint >= mark ? opoint + xstring(text)->size : opoint;
    unbind_to(depth);
    funcall_lisp(Q<"set-buffer">, {saved});
    return Qnil;
  });
  DEFUN("internal-default-process-sentinel", (Value p, Str msg) -> Value {
    ProcObj* x = proc(p);
    // Nothing for a running process (e.g. a network connection opening).
    if (x->status == ProcObj::St::Run) return Qnil;
    if (!pvecp(x->buffer, PVec::Buffer) || nilp(funcall_lisp(Q<"buffer-live-p">, {x->buffer}))) return Qnil;
    Value saved = current_buffer_value();
    GcRoot ks(saved);
    funcall_lisp(Q<"set-buffer">, {x->buffer});
    BufferObj* b = current_buffer();
    int64_t opoint = b->pt;
    // Insert at the end-of-output marker, keeping output order.
    Value mp = funcall_lisp(Q<"marker-position">, {x->mark});
    b->pt = fixnump(mp) ? std::clamp(xfixnum(mp), b->begv, b->zv) : b->zv;
    int64_t before = b->pt;
    size_t depth = specpdl.size();
    specbind(Q<"buffer-read-only">, Qnil);
    funcall_lisp(Q<"insert">, {make_string_auto("\nProcess "), x->name, make_string_auto(" "), msg.value()});
    unbind_to(depth);
    funcall_lisp(Q<"set-marker">, {x->mark, make_fixnum(b->pt), x->buffer});
    if (opoint >= before) b->pt = opoint + (b->pt - before);
    else b->pt = opoint;
    funcall_lisp(Q<"set-buffer">, {saved});
    return Qnil;
  });
  DEFUN("waiting-for-user-input-p", () -> bool { return false; });
  DEFUN("num-processors", (Opt<Value> query) -> int64_t { return sysconf(_SC_NPROCESSORS_ONLN); });
  DEFUN("make-pipe-process", (Rest r) -> Value { return make_pipe_process(r); });
}

}  // namespace el
