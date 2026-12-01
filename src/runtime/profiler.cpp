// runtime/profiler.cpp — profiler.c: the sampling CPU profiler (SIGPROF from
// a POSIX timer aimed at the Lisp thread) and the memory profiler (probes in
// the allocator), both logging backtraces of function objects into a fixed
// size hash log; plus function-equal.
//
// Lisp threads are coroutines on one OS thread, so the signal handler runs
// on the thread that owns the backtrace array. It only reads bt_base..bt_top
// (frames are published with a signal fence in backtrace_push) and writes
// the preallocated CPU log; it skips samples while the scheduler swaps the
// per-thread globals (bt_switching) and counts samples taken during GC
// separately, as profiler.c does for `Automatic GC'.
#include <algorithm>
#include <csignal>
#include <cstring>
#include <ctime>
#include <sys/time.h>
#if defined(SIGEV_THREAD_ID) || defined(__linux__)
#include <sys/syscall.h>
#endif
#include <unistd.h>
#include "gc/heap.hpp"
#include "prims/defun.hpp"
#include "runtime/runtime.hpp"

namespace el {

volatile sig_atomic_t bt_switching = 0;   // set by thread.cpp around global swaps
bool profiler_memory_running = false;
Value function_owner(Value fn);           // runtime/obarray.cpp

namespace {

constexpr int64_t MOST_POS = (int64_t(1) << 61) - 1;
int64_t saturated_add(int64_t a, int64_t b) { return std::min(a + b, MOST_POS); }

// profiler.c log_t: a fully associative cache of SIZE traces of DEPTH
// function objects, mapping to counts (0 = unused entry).
struct Log {
  int size = 0, depth = 0, index_size = 0, next_free = -1;
  std::vector<Value> trace, keys;
  std::vector<int> index, next;
  std::vector<uint64_t> hash;
  std::vector<int64_t> counts;
  Log(int sz, int dp) : size(sz), depth(dp), index_size(std::max(1, sz * 3 / 2)) {
    trace.assign(size_t(depth), Qnil);
    keys.assign(size_t(size) * size_t(depth), Qnil);
    index.assign(size_t(index_size), -1);
    next.resize(size_t(size));
    hash.assign(size_t(size), 0);
    counts.assign(size_t(size), 0);
    for (int i = 0; i < size; ++i) next[size_t(i)] = i + 1 < size ? i + 1 : -1;
    next_free = size > 0 ? 0 : -1;
  }
  Value* key(int idx) { return keys.data() + size_t(idx) * size_t(depth); }
  int hash_index(uint64_t h) const { return int(h % uint64_t(index_size)); }
  void remove(int idx) {
    int* p = &index[size_t(hash_index(hash[size_t(idx)]))];
    while (*p != idx) p = &next[size_t(*p)];
    *p = next[size_t(idx)];
    counts[size_t(idx)] = 0;
    std::fill(key(idx), key(idx) + depth, Qnil);
    next[size_t(idx)] = next_free;
    next_free = idx;
  }
};

struct ProfilerLog {
  Log* log = nullptr;
  int64_t gc_count = 0, discarded = 0;
};

int64_t int_var(Value sym, int64_t dflt) {
  Value v = find_symbol_value(sym);
  return fixnump(v) ? xfixnum(v) : dflt;
}

ProfilerLog make_profiler_log() {
  int size = int(std::clamp<int64_t>(int_var(Q<"profiler-log-size">, 10000), 0, INT32_MAX));
  int depth = int(std::clamp<int64_t>(int_var(Q<"profiler-max-stack-depth">, 16), 0, INT32_MAX));
  return {new Log(size, depth), 0, 0};
}
void free_profiler_log(ProfilerLog* p) {
  delete p->log;
  p->log = nullptr;
}

bool function_equal(Value f1, Value f2) {
  if (f1 == f2) return true;
  return closurep(f1) && closurep(f2) && xclosure(f1)->slots()[CLOSURE_CODE] == xclosure(f2)->slots()[CLOSURE_CODE];
}
bool trace_equal(const Value* a, const Value* b, int depth) {
  for (int i = 0; i < depth; ++i)
    if (a[i] != b[i] && !function_equal(a[i], b[i])) return false;
  return true;
}
uint64_t sxhash_combine(uint64_t x, uint64_t y) { return (x << 4) + (x >> 60) + y; }
uint64_t trace_hash(const Value* trace, int depth) {
  uint64_t h = 0;
  for (int i = 0; i < depth; ++i) {
    Value f = trace[i];
    h = sxhash_combine(h, closurep(f) ? xclosure(f)->slots()[CLOSURE_CODE].bits : f.bits);
  }
  return h;
}

int64_t approximate_median(Log* log, int start, int size) {
  if (size < 2) return log->counts[size_t(start)];
  if (size < 3) return (log->counts[size_t(start)] + log->counts[size_t(start) + 1]) / 2;
  int n = size / 3, start2 = start + n;
  int64_t i1 = approximate_median(log, start, n), i2 = approximate_median(log, start2, n),
          i3 = approximate_median(log, start2 + n, size - 2 * n);
  return i1 < i2 ? (i2 < i3 ? i2 : std::max(i1, i3)) : (i1 < i3 ? i1 : std::max(i2, i3));
}

void evict_lower_half(ProfilerLog* plog) {
  Log* log = plog->log;
  int64_t median = approximate_median(log, 0, log->size);
  for (int i = 0; i < log->size; ++i) {
    int64_t c = log->counts[size_t(i)];
    if (c <= median && c > 0) {
      plog->discarded = saturated_add(plog->discarded, c);
      log->remove(i);
    }
  }
}

// eval.c get_backtrace: the innermost DEPTH function objects.
void get_backtrace(Value* array, int depth) {
  BtFrame* top = bt_top;
  int i = 0;
  for (BtFrame* f = top; i < depth && f > bt_base; ++i) array[i] = (--f)->fn;
  for (; i < depth; ++i) array[i] = Qnil;
}

void record_backtrace(ProfilerLog* plog, int64_t count) {
  Log* log = plog->log;
  if (!log || log->size == 0) return;
  get_backtrace(log->trace.data(), log->depth);
  uint64_t h = trace_hash(log->trace.data(), log->depth);
  int hidx = log->hash_index(h);
  for (int idx = log->index[size_t(hidx)]; idx >= 0; idx = log->next[size_t(idx)]) {
    if (log->hash[size_t(idx)] == h && trace_equal(log->trace.data(), log->key(idx), log->depth)) {
      log->counts[size_t(idx)] = saturated_add(log->counts[size_t(idx)], count);
      return;
    }
  }
  if (log->next_free < 0) evict_lower_half(plog);
  int idx = log->next_free;
  log->next_free = log->next[size_t(idx)];
  log->next[size_t(idx)] = log->index[size_t(hidx)];
  log->index[size_t(hidx)] = idx;
  log->hash[size_t(idx)] = h;
  std::copy(log->trace.begin(), log->trace.end(), log->key(idx));
  log->counts[size_t(idx)] = count;
}

void add_sample(ProfilerLog* plog, int64_t count) {
  if (gc_inhibit) plog->gc_count = saturated_add(plog->gc_count, count);   // bug#60237
  else record_backtrace(plog, count);
}

Value export_log(ProfilerLog* plog) {
  if (!plog->log) return Qnil;
  Log* log = plog->log;
  Value h = funcall_lisp(Q<"make-hash-table">, {Q<":test">, Q<"equal">});
  GcRoot k(h);
  // elispp frames hold the callee object; Emacs logs what backtrace_function
  // returns, i.e. the symbol a function was called by. Resolve names here
  // (not in the signal handler) and merge traces that become equal.
  Value names = funcall_lisp(Q<"make-hash-table">, {Q<":test">, Q<"eq">});
  GcRoot kn(names);
  auto name_of = [&](Value f) -> Value {
    if (!closurep(f) && !subrp(f)) return f;
    Value cached = funcall_lisp(Q<"gethash">, {f, names, Qunbound});
    if (cached != Qunbound) return cached;
    Value n = f;
    if (closurep(f)) {
      Value owner = function_owner(f);
      if (symbolp(owner) && !nilp(owner) && indirect_function(owner) == f) n = owner;
    } else {
      Value s = intern(xsubr(f)->name);
      if (indirect_function(s) == f) n = s;
    }
    funcall_lisp(Q<"puthash">, {f, n, names});
    return n;
  };
  for (int i = 0; i < log->size; ++i) {
    int64_t c = log->counts[size_t(i)];
    if (c <= 0) continue;
    Value v = make_vector(uint64_t(log->depth), Qnil);
    GcRoot kv(v);
    for (int j = 0; j < log->depth; ++j) xvector(v)->items()[j] = name_of(log->key(i)[j]);
    Value old = funcall_lisp(Q<"gethash">, {v, h, make_fixnum(0)});
    funcall_lisp(Q<"puthash">, {v, make_fixnum(saturated_add(xfixnum(old), c)), h});
  }
  if (plog->gc_count)
    funcall_lisp(Q<"puthash">, {funcall_lisp(Q<"vector">, {intern("Automatic GC"), Qnil}),
                                make_fixnum(plog->gc_count), h});
  if (plog->discarded)
    funcall_lisp(Q<"puthash">, {funcall_lisp(Q<"vector">, {intern("Discarded Samples"), Qnil}),
                                make_fixnum(plog->discarded), h});
  free_profiler_log(plog);
  return h;
}

// ------------------------------------------------------------ CPU profiler
ProfilerLog cpu;
ProfilerLog memory;
Value cpu_interval = Qnil;
enum { NOT_RUNNING, TIMER_SETTIME_RUNNING, SETITIMER_RUNNING } cpu_running = NOT_RUNNING;
// Per-thread POSIX timers (timer_create + SIGEV_THREAD_ID) where the
// system has them (Linux); elsewhere the process-wide ITIMER_PROF, as
// Emacs itself falls back to (the Lisp thread is the one running Lisp).
#if defined(SIGEV_THREAD_ID)
#define ELISPP_THREAD_TIMERS 1
timer_t profiler_timer;
bool profiler_timer_ok = false;
pid_t timer_tid = 0;
#else
#define ELISPP_THREAD_TIMERS 0
#endif

void handle_profiler_signal(int) {
  int saved = errno;
  if (!bt_switching && cpu.log) {
    int64_t count = 1;
#if ELISPP_THREAD_TIMERS
    if (profiler_timer_ok) {
      int overruns = timer_getoverrun(profiler_timer);
      if (overruns > 0) count += overruns;
    }
#endif
    add_sample(&cpu, count);
  }
  errno = saved;
}

int setup_cpu_timer(Value interval) {
  constexpr int64_t billion = 1000000000;
  if (!fixnump(interval) || xfixnum(interval) < 1) return -1;
  int64_t ns = xfixnum(interval);
  timespec ts{time_t(ns / billion), long(ns % billion)};
  struct sigaction action {};
  action.sa_handler = handle_profiler_signal;
  sigemptyset(&action.sa_mask);
  action.sa_flags = SA_RESTART;
  sigaction(SIGPROF, &action, nullptr);
#if ELISPP_THREAD_TIMERS
  pid_t tid = pid_t(syscall(SYS_gettid));
  if (profiler_timer_ok && timer_tid != tid) {
    timer_delete(profiler_timer);
    profiler_timer_ok = false;
  }
  if (!profiler_timer_ok) {
    // Deliver to the Lisp thread only (SIGEV_THREAD_ID): the handler reads
    // that thread's backtrace.
    static const clockid_t clocks[] = {CLOCK_THREAD_CPUTIME_ID, CLOCK_PROCESS_CPUTIME_ID, CLOCK_MONOTONIC,
                                       CLOCK_REALTIME};
    sigevent sev{};
    sev.sigev_value.sival_ptr = &profiler_timer;
    sev.sigev_signo = SIGPROF;
    sev.sigev_notify = SIGEV_THREAD_ID;
    sev._sigev_un._tid = tid;
    for (clockid_t c : clocks)
      if (timer_create(c, &sev, &profiler_timer) == 0) {
        profiler_timer_ok = true;
        timer_tid = tid;
        break;
      }
  }
  if (profiler_timer_ok) {
    itimerspec spec{ts, ts};
    if (timer_settime(profiler_timer, 0, &spec, nullptr) == 0) return TIMER_SETTIME_RUNNING;
  }
#endif
  itimerval it{};
  it.it_interval.tv_sec = ts.tv_sec;
  it.it_interval.tv_usec = std::max<long>(1, ts.tv_nsec / 1000);
  it.it_value = it.it_interval;
  if (setitimer(ITIMER_PROF, &it, nullptr) == 0) return SETITIMER_RUNNING;
  return NOT_RUNNING;
}

Value cpu_stop() {
  if (cpu_running == NOT_RUNNING) return Qnil;
#if ELISPP_THREAD_TIMERS
  if (cpu_running == TIMER_SETTIME_RUNNING) {
    itimerspec disable{};
    timer_settime(profiler_timer, 0, &disable, nullptr);
  }
#endif
  if (cpu_running == SETITIMER_RUNNING) {
    itimerval disable{};
    setitimer(ITIMER_PROF, &disable, nullptr);
  }
  signal(SIGPROF, SIG_IGN);
  cpu_running = NOT_RUNNING;
  return Qt;
}

Value cpu_start(Value interval) {
  if (cpu_running != NOT_RUNNING) error("CPU profiler is already running");
  if (!cpu.log) cpu = make_profiler_log();
  int status = setup_cpu_timer(interval);
  if (status < 0) {
    cpu_running = NOT_RUNNING;
    error("Invalid sampling interval");
  }
  cpu_interval = interval;
  cpu_running = decltype(cpu_running)(status);
  if (cpu_running == NOT_RUNNING) error("Unable to start profiler timer");
  return Qt;
}

void mark_log(Tracer& t, Log* log) {
  if (!log) return;
  for (int i = 0; i < log->size; ++i)
    if (log->counts[size_t(i)] > 0) t.mark_range(log->key(i), size_t(log->depth));
}

}  // namespace

// alloc.c malloc_probe: the current backtrace allocated SIZE bytes.
void malloc_probe(size_t size) {
  add_sample(&memory, int64_t(std::min<size_t>(size, size_t(MOST_POS))));
}

void mark_profiler_roots(Tracer& t) {
  mark_log(t, cpu.log);
  mark_log(t, memory.log);
}

EL_INIT(init_profiler) {
  defvar_lisp("profiler-max-stack-depth", make_fixnum(16));
  defvar_lisp("profiler-log-size", make_fixnum(10000));
  staticpro(&cpu_interval);
  DEFUN("function-equal", (Value f1, Value f2) -> bool { return function_equal(f1, f2); });
  DEFUN("profiler-cpu-start", (Value interval) -> Value { return cpu_start(interval); });
  DEFUN("profiler-cpu-stop", () -> Value { return cpu_stop(); });
  DEFUN("profiler-cpu-running-p", () -> bool { return cpu_running != NOT_RUNNING; });
  DEFUN("profiler-cpu-log", () -> Value {
    bool running = cpu_running != NOT_RUNNING;
    if (running) cpu_stop();
    Value ret = export_log(&cpu);
    GcRoot k(ret);
    if (running) cpu_start(cpu_interval);
    return ret;
  });
  DEFUN("profiler-memory-start", () -> Value {
    if (profiler_memory_running) error("Memory profiler is already running");
    if (!memory.log) memory = make_profiler_log();
    profiler_memory_running = true;
    return Qt;
  });
  DEFUN("profiler-memory-stop", () -> Value {
    if (!profiler_memory_running) return Qnil;
    profiler_memory_running = false;
    return Qt;
  });
  DEFUN("profiler-memory-running-p", () -> bool { return profiler_memory_running; });
  DEFUN("profiler-memory-log", () -> Value {
    bool running = profiler_memory_running;
    profiler_memory_running = false;
    Value ret = export_log(&memory);
    profiler_memory_running = running;
    if (running && !memory.log) memory = make_profiler_log();
    return ret;
  });
}

}  // namespace el
