// runtime/thread.cpp — thread.c: cooperative Lisp threads, mutexes, condvars.
//
// Emacs runs Lisp threads under a global lock: exactly one executes, and a
// switch happens only at blocking points (thread-yield, thread-join,
// mutex-lock, condition-wait, sleep-for/accept-process-output/read-event).
// elispp implements that directly with stackful coroutines (ucontext) on
// mmap'ed stacks. Each thread owns its VM stack, backtrace array, specpdl,
// handler stack, current buffer and match data; the scheduler swaps those
// globals at switch time, so the single-thread hot paths are unchanged.
//
// Dynamic bindings are thread-local exactly as in eval.c: on switch-out the
// outgoing thread's let-bindings are undone (their values saved in its
// specpdl), and on switch-in the incoming thread's are re-established.
#if defined(__APPLE__)
// Darwin still ships ucontext, behind _XOPEN_SOURCE (and _DARWIN_C_SOURCE
// keeps the rest of the system API, e.g. MAP_ANON, visible). Must come
// before any system header.
#ifndef _XOPEN_SOURCE
#define _XOPEN_SOURCE 700
#endif
#ifndef _DARWIN_C_SOURCE
#define _DARWIN_C_SOURCE 1
#endif
#pragma clang diagnostic ignored "-Wdeprecated-declarations"
#endif
#include <sys/mman.h>
#include <ucontext.h>
#if defined(__APPLE__)
// getcontext writes the machine context into the ucontext_t itself; without
// _XOPEN_SOURCE seen first the struct has no room for it (see CMakeLists.txt).
static_assert(sizeof(ucontext_t) > sizeof(void*) * 16, "ucontext_t lacks its machine context");
#endif
#include <atomic>
#include <csignal>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <deque>
#include <string>
#include <vector>
#include "core/platform.hpp"
#include "editor/buffer.hpp"
#include "libs/libobj.hpp"
#include "prims/defun.hpp"

namespace el {

// ------------------------------------------------------------ hooks into other TUs
Value current_buffer_value();
void set_current_buffer_internal(Value b);        // editor/buffer.cpp
struct MatchState { std::vector<int64_t> regs; Value object = Qnil, buffer = Qnil; };
void save_match_state(MatchState& m);             // editor/search.cpp
void restore_match_state(const MatchState& m);
void queue_special_event(Value ev);               // libs/inotify.cpp
extern GcRoot* gcroot_head;
extern GcVec* gcvec_head;
extern void* vm_run_top;   // compiler/bytecode.cpp
extern void* stack_bottom;
extern char* c_stack_limit;
void gc_mark_conservative(Tracer& t, uintptr_t w);
void gc_scan_range(Tracer& t, const void* lo, const void* hi);   // gc/heap.cpp
LispSignal*& signal_chain_head();                 // runtime/eval.cpp
LispThrow*& throw_chain_head();

struct ThreadObj;
struct MutexObj;
struct CondVarObj;

// Saved per-thread interpreter state (everything a switch must preserve).
struct SavedState {
  std::vector<SpecBinding> specpdl;
  std::vector<Handler> handlers;
  Value* vm_sp = nullptr;
  Value* vm_stack_base = nullptr;
  Value* vm_stack_end = nullptr;
  BtFrame* bt_base = nullptr;
  BtFrame* bt_top = nullptr;
  BtFrame* bt_end = nullptr;
  int64_t lisp_eval_depth = 0;
  char* c_stack_limit = nullptr;
  void* stack_bottom = nullptr;
  LispSignal* sig_head = nullptr;
  LispThrow* throw_head = nullptr;
  GcRoot* gcroot_head = nullptr;
  GcVec* gcvec_head = nullptr;
  uint32_t c_barrier = 0;      // (runtime.hpp, jumps)
  void* vm_run_top = nullptr;
  Value current_buffer = Qnil;
  MatchState match;
};

enum class Blocker { None, Join, Mutex, CondVar, Yield };

struct ThreadObj final : LibObj {
  Value self = Qnil;
  Value name = Qnil;
  Value function = Qnil;
  Value buffer_disposition = Qnil;
  Value error_symbol = Qnil, error_data = Qnil;   // pending thread-signal
  Value result_error = Qnil;                       // uncaught error that ended it
  Value result = Qnil;                             // the function's value (thread-join)
  bool main = false, started = false, finished = false;
  Blocker blocked = Blocker::None;
  Value blocker_obj = Qnil;                        // mutex / condvar / thread waited on
  ucontext_t ctx{};
  void* cstack = nullptr;
  size_t cstack_size = 0;
  void* saved_sp = nullptr;                        // approximate SP when suspended (for GC)
  SavedState st;
  void* vm_mem = nullptr; size_t vm_bytes = 0;
  void* bt_mem = nullptr; size_t bt_bytes = 0;

  ~ThreadObj() override {
    if (cstack) munmap(cstack, cstack_size);
    if (vm_mem) munmap(vm_mem, vm_bytes);
    if (bt_mem) munmap(bt_mem, bt_bytes);
  }
  std::string print_desc() const override {
    if (stringp(name)) return "#<thread " + std::string(xstring(name)->sv()) + ">";
    char buf[64];
    snprintf(buf, sizeof buf, "#<thread %p>", static_cast<const void*>(this));
    return buf;
  }
  Value type_symbol() const override { return Q<"thread">; }
  void trace(Tracer& t) override;
};

struct MutexObj final : LibObj {
  Value name = Qnil;
  ThreadObj* owner = nullptr;
  int64_t count = 0;
  std::string print_desc() const override {
    if (stringp(name)) return "#<mutex " + std::string(xstring(name)->sv()) + ">";
    char buf[64];
    snprintf(buf, sizeof buf, "#<mutex %p>", static_cast<const void*>(this));
    return buf;
  }
  Value type_symbol() const override { return Q<"mutex">; }
  void trace(Tracer& t) override {
    t.mark(name);
    if (owner) t.mark(owner->self);
  }
};

struct CondVarObj final : LibObj {
  Value name = Qnil;
  Value mutex = Qnil;
  uint64_t notify_seq = 0;
  std::string print_desc() const override {
    if (stringp(name)) return "#<condvar " + std::string(xstring(name)->sv()) + ">";
    char buf[64];
    snprintf(buf, sizeof buf, "#<condvar %p>", static_cast<const void*>(this));
    return buf;
  }
  Value type_symbol() const override { return Q<"condition-variable">; }
  void trace(Tracer& t) override { t.mark(name); t.mark(mutex); }
};

static std::vector<ThreadObj*> all;   // live threads, creation order (main first)
static ThreadObj* cur = nullptr;
static ThreadObj* main_thr = nullptr;
static Value last_error = Qnil;
// A finished thread's coroutine can't free its own stack while running on
// it; the next switch reclaims it.
static ThreadObj* zombie = nullptr;

void ThreadObj::trace(Tracer& t) {
  t.mark(name);
  t.mark(function);
  t.mark(buffer_disposition);
  t.mark(error_symbol);
  t.mark(error_data);
  t.mark(result_error);
  t.mark(result);
  t.mark(blocker_obj);
  if (this == cur || finished) return;   // the running thread is marked from the globals
  // Suspended: its interpreter state lives in `st`.
  for (Value* p = st.vm_stack_base; p && p < st.vm_sp; ++p) gc_mark_conservative(t, p->bits);
  for (auto& b : st.specpdl) {
    if (b.sym) t.mark(make_symbol_value(b.sym));
    t.mark(b.old);
  }
  for (auto& h : st.handlers) { t.mark(h.tag); t.mark(h.fn); }
  for (LispSignal* s = st.sig_head; s; s = s->prev) { t.mark(s->sym); t.mark(s->data); t.mark(s->obj); }
  for (LispThrow* s = st.throw_head; s; s = s->prev) { t.mark(s->tag); t.mark(s->value); }
  for (BtFrame* b = st.bt_base; b && b < st.bt_top; ++b) t.mark(b->fn);
  for (GcRoot* r = st.gcroot_head; r; r = r->prev) t.mark(r->v);
  for (GcVec* g = st.gcvec_head; g; g = g->next) t.mark_range(g->data(), g->size());
  t.mark(st.current_buffer);
  t.mark(st.match.object);
  t.mark(st.match.buffer);
  // The suspended C stack (and the registers saved in its ucontext).
  if (saved_sp && st.stack_bottom) gc_scan_range(t, saved_sp, st.stack_bottom);
  gc_scan_range(t, &ctx, reinterpret_cast<const char*>(&ctx) + sizeof ctx);
}

// GC roots for threads not reachable from Lisp (all live threads are).
void mark_thread_roots(Tracer& t) {
  for (ThreadObj* th : all) t.mark(th->self);
  if (zombie) t.mark(zombie->self);
  t.mark(last_error);
}

// ------------------------------------------------------------ dynamic binding switch
// eval.c unbind_for_thread_switch / rebind_for_thread_switch.
static void unbind_for_switch(std::vector<SpecBinding>& pdl) {
  for (size_t i = pdl.size(); i-- > 0;) {
    SpecBinding& b = pdl[i];
    if (!b.sym) continue;
    Value sym = make_symbol_value(b.sym);
    if (b.kind == SpecBinding::Let || b.kind == SpecBinding::LetLocal) {
      if (b.sym->redirect == Redirect::Plain && b.sym->trap == Trap::None) std::swap(b.sym->val, b.old);
      else {
        Value now = find_symbol_value(sym);
        set_internal(sym, b.old, true);
        b.old = now;
      }
    } else if (b.kind == SpecBinding::LetDefault) {
      Value now = default_value(sym);
      set_default(sym, b.old);
      b.old = now;
    }
  }
}
static void rebind_for_switch(std::vector<SpecBinding>& pdl) {
  for (SpecBinding& b : pdl) {
    if (!b.sym) continue;
    Value sym = make_symbol_value(b.sym);
    if (b.kind == SpecBinding::Let || b.kind == SpecBinding::LetLocal) {
      if (b.sym->redirect == Redirect::Plain && b.sym->trap == Trap::None) std::swap(b.sym->val, b.old);
      else {
        Value outer = find_symbol_value(sym);
        set_internal(sym, b.old, true);
        b.old = outer;
      }
    } else if (b.kind == SpecBinding::LetDefault) {
      Value outer = default_value(sym);
      set_default(sym, b.old);
      b.old = outer;
    }
  }
}

static void save_globals(SavedState& s) {
  s.specpdl.swap(specpdl);
  s.handlers.swap(handlers);
  s.vm_sp = vm_sp; s.vm_stack_base = vm_stack_base; s.vm_stack_end = vm_stack_end;
  s.bt_base = bt_base; s.bt_top = bt_top; s.bt_end = bt_end;
  s.lisp_eval_depth = lisp_eval_depth;
  s.c_stack_limit = c_stack_limit;
  s.stack_bottom = stack_bottom;
  s.sig_head = signal_chain_head();
  s.throw_head = throw_chain_head();
  s.gcroot_head = gcroot_head;
  s.gcvec_head = gcvec_head;
  s.c_barrier = c_barrier;
  s.vm_run_top = vm_run_top;
  s.current_buffer = current_buffer_value();
  save_match_state(s.match);
}
static void restore_globals(SavedState& s) {
  specpdl.swap(s.specpdl);
  handlers.swap(s.handlers);
  s.specpdl.clear();
  s.handlers.clear();
  vm_sp = s.vm_sp; vm_stack_base = s.vm_stack_base; vm_stack_end = s.vm_stack_end;
  bt_base = s.bt_base; bt_top = s.bt_top; bt_end = s.bt_end;
  lisp_eval_depth = s.lisp_eval_depth;
  c_stack_limit = s.c_stack_limit;
  stack_bottom = s.stack_bottom;
  signal_chain_head() = s.sig_head;
  throw_chain_head() = s.throw_head;
  gcroot_head = s.gcroot_head;
  gcvec_head = s.gcvec_head;
  c_barrier = s.c_barrier;
  vm_run_top = s.vm_run_top;
  Value b = s.current_buffer;
  if (!nilp(b) && native_of<BufferObj>(b)->live) set_current_buffer_internal(b);
  restore_match_state(s.match);
}

// ------------------------------------------------------------ scheduling
static bool runnable(ThreadObj* t);

// Switch from `cur` to `next` (both live). Returns when `cur` is resumed.
static void switch_to(ThreadObj* next) {
  if (next == cur) return;
  ThreadObj* prev = cur;
  // The profiler's SIGPROF handler must not sample while the per-thread
  // backtrace globals are half swapped.
  extern volatile sig_atomic_t bt_switching;   // runtime/profiler.cpp
  bt_switching = 1;
  std::atomic_signal_fence(std::memory_order_seq_cst);
  if (!prev->finished) {
    unbind_for_switch(specpdl);
    save_globals(prev->st);
    int marker;
    prev->saved_sp = &marker;
  }
  cur = next;
  restore_globals(next->st);
  std::atomic_signal_fence(std::memory_order_seq_cst);
  bt_switching = 0;
  rebind_for_switch(specpdl);
  if (prev->finished) {
    zombie = prev;
    setcontext(&next->ctx);   // never returns
  }
  swapcontext(&prev->ctx, &next->ctx);
  // Back on `prev`.
  if (zombie && zombie != cur) {
    ThreadObj* z = zombie;
    zombie = nullptr;
    if (z->cstack) { munmap(z->cstack, z->cstack_size); z->cstack = nullptr; }
    if (z->vm_mem) { munmap(z->vm_mem, z->vm_bytes); z->vm_mem = nullptr; }
    if (z->bt_mem) { munmap(z->bt_mem, z->bt_bytes); z->bt_mem = nullptr; }
  }
}

// A pending thread-signal is raised as soon as the thread runs again.
static void check_pending_signal() {
  if (!nilp(cur->error_symbol)) {
    Value sym = cur->error_symbol, data = cur->error_data;
    cur->error_symbol = cur->error_data = Qnil;
    xsignal(sym, data);
  }
}

static bool runnable(ThreadObj* t) {
  if (t->finished) return false;
  if (!nilp(t->error_symbol)) return true;   // a signal wakes a blocked thread
  switch (t->blocked) {
    case Blocker::None:
    case Blocker::Yield: return true;
    case Blocker::Join: {
      ThreadObj* j = lib_cast<ThreadObj>(t->blocker_obj);
      return !j || j->finished;
    }
    case Blocker::Mutex: {
      MutexObj* m = lib_cast<MutexObj>(t->blocker_obj);
      return !m || !m->owner || m->owner == t;
    }
    case Blocker::CondVar: return false;   // woken by condition-notify (sets None)
  }
  return true;
}

// Run some other runnable thread (round robin). Returns false if none.
static bool run_other() {
  size_t n = all.size();
  size_t me = 0;
  for (size_t i = 0; i < n; ++i) if (all[i] == cur) me = i;
  for (size_t k = 1; k <= n; ++k) {
    ThreadObj* t = all[(me + k) % n];
    if (t != cur && runnable(t)) {
      switch_to(t);
      return true;
    }
  }
  return false;
}

// Blocking-point entry used by the event loop (sleep-for, accept-process-
// output, read-event): give other threads a chance to run.
bool thread_yield_point() {
  if (all.size() < 2) return false;
  Blocker saved = cur->blocked;
  cur->blocked = Blocker::Yield;
  bool ran = run_other();
  cur->blocked = saved;
  check_pending_signal();
  return ran;
}
bool other_threads_alive() { return all.size() > 1; }
bool other_threads_runnable() {
  for (ThreadObj* t : all) if (t != cur && runnable(t)) return true;
  return false;
}

// Block the current thread until `ready()`; other threads run meanwhile.
// If nothing else can run, wait for events (timers/processes may unblock).
template <class F>
static void block_until(Blocker kind, Value obj, F ready) {
  extern bool wait_events_for_sleep(double);
  cur->blocked = kind;
  cur->blocker_obj = obj;
  try {
    while (!ready()) {
      if (!nilp(cur->error_symbol)) break;
      if (!run_other()) {
        if (ready()) break;
        // Deadlock unless an external event changes something.
        wait_events_for_sleep(0.05);
      }
    }
  } catch (...) {
    cur->blocked = Blocker::None;
    cur->blocker_obj = Qnil;
    throw;
  }
  cur->blocked = Blocker::None;
  cur->blocker_obj = Qnil;
  check_pending_signal();
}

// ------------------------------------------------------------ thread bodies
static void thread_finish(ThreadObj* t);

static void thread_entry() {
  ThreadObj* t = cur;
  t->started = true;
  try {
    // run_thread: internal_condition_case (..., Qt, record_thread_error) —
    // a base handler for every error, so none counts as uncaught.
    handlers.push_back({Handler::CondCase, list1(Qt), Qnil});
    // A signal sent before the thread first ran is raised inside it.
    check_pending_signal();
    t->result = funcall_lisp(t->function, {});
  } catch (LispSignal& s) {
    Value err = s.err();
    t->result_error = err;
    last_error = err;
  } catch (LispThrow& th) {
    // An uncaught throw ends the thread like `(no-catch TAG VALUE)'.
    Value err = list3(Qno_catch, th.tag, th.value);
    t->result_error = err;
    last_error = err;
  } catch (...) {
  }
  thread_finish(t);
}

static void thread_finish(ThreadObj* t) {
  // Undo everything the thread left on its stacks.
  unbind_to(0);
  handlers.clear();
  t->finished = true;
  std::erase(all, t);
  // Release mutexes it held (Emacs leaves them locked but the owner is dead;
  // releasing avoids a permanent deadlock and matches observable behavior).
  // Pick the next thread; the main thread always exists.
  ThreadObj* next = nullptr;
  for (ThreadObj* c : all) if (runnable(c)) { next = c; break; }
  if (!next) next = main_thr;
  switch_to(next);   // does not return
  std::abort();
}

static void entry_trampoline(unsigned lo, unsigned hi) {
  (void)lo; (void)hi;
  thread_entry();
}

static ThreadObj* thread_of(Value v) {
  ThreadObj* t = lib_cast<ThreadObj>(v);
  if (!t) wrong_type(Q<"threadp">, v);
  return t;
}
static MutexObj* mutex_of(Value v) {
  MutexObj* m = lib_cast<MutexObj>(v);
  if (!m) wrong_type(Q<"mutexp">, v);
  return m;
}
static CondVarObj* condvar_of(Value v) {
  CondVarObj* c = lib_cast<CondVarObj>(v);
  if (!c) wrong_type(Q<"condition-variable-p">, v);
  return c;
}

static Value make_thread(Value function, Value name, Value disposition) {
  if (!nilp(name)) as<String>(name);
  auto* t = new ThreadObj;
  t->function = function;
  t->name = name;
  t->buffer_disposition = disposition;
  Value v = make_lib(t);
  t->self = v;
  GcRoot keep(v);
  // C stack: 8 MiB with a guard page at the low end (a real page: 16 KiB on Apple Silicon).
  const size_t kGuard = el::platform::page_size();
  t->cstack_size = size_t(8) << 20;
  t->cstack = mmap(nullptr, t->cstack_size, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE, -1, 0);
  if (t->cstack == MAP_FAILED) { t->cstack = nullptr; error("Cannot create thread stack"); }
  mprotect(t->cstack, kGuard, PROT_NONE);
  // VM stack and backtrace array.
  constexpr size_t VM_SLOTS = size_t(1) << 20, BT_FRAMES = size_t(1) << 18;
  t->vm_bytes = VM_SLOTS * sizeof(Value);
  t->vm_mem = mmap(nullptr, t->vm_bytes, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE, -1, 0);
  t->bt_bytes = BT_FRAMES * sizeof(BtFrame);
  t->bt_mem = mmap(nullptr, t->bt_bytes, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE, -1, 0);
  if (t->vm_mem == MAP_FAILED || t->bt_mem == MAP_FAILED) error("Cannot create thread stacks");
  SavedState& s = t->st;
  s.vm_stack_base = s.vm_sp = static_cast<Value*>(t->vm_mem);
  s.vm_stack_end = s.vm_stack_base + VM_SLOTS;
  s.bt_base = s.bt_top = static_cast<BtFrame*>(t->bt_mem);
  s.bt_end = s.bt_base + BT_FRAMES;
  s.specpdl.reserve(1024);
  s.handlers.reserve(256);
  char* top = static_cast<char*>(t->cstack) + t->cstack_size;
  s.stack_bottom = top;
  s.c_stack_limit = static_cast<char*>(t->cstack) + kGuard + 256 * 1024;
  s.current_buffer = current_buffer_value();   // a new thread starts in the creator's buffer
  getcontext(&t->ctx);
  // The coroutine's stack is the usable part, above the guard page.
  t->ctx.uc_stack.ss_sp = static_cast<char*>(t->cstack) + kGuard;
  t->ctx.uc_stack.ss_size = t->cstack_size - kGuard;
  t->ctx.uc_link = nullptr;
  makecontext(&t->ctx, reinterpret_cast<void (*)()>(entry_trampoline), 2, 0u, 0u);
  all.push_back(t);
  return v;
}

// thread.c thread_all_before_buffer_killed: threads whose current buffer is
// being killed move to another buffer and (unless `silently') get signaled.
void threads_buffer_killed(Value buffer) {
  Value other = Qnil;
  for (ThreadObj* t : all) {
    if (t == cur || t->finished) continue;
    if (t->st.current_buffer != buffer) continue;
    if (nilp(other)) other = funcall_lisp(Q<"other-buffer">, {buffer});
    if (t->buffer_disposition != Q<"silently">) {
      t->error_symbol = Q<"thread-buffer-killed">;
      t->error_data = Qnil;
    }
    t->st.current_buffer = other;
  }
}
bool buffer_current_in_thread(Value buffer, bool protected_only) {
  for (ThreadObj* t : all) {
    if (t == cur || t->finished || t->st.current_buffer != buffer) continue;
    if (!protected_only || t->buffer_disposition == Qt) return true;
  }
  return false;
}

static void condition_wait(Value cv) {
  CondVarObj* c = condvar_of(cv);
  MutexObj* m = mutex_of(c->mutex);
  if (m->owner != cur) error("Condition variable's mutex is not held by current thread");
  // Release the mutex fully, wait for a notify, then reacquire it.
  int64_t count = m->count;
  m->owner = nullptr;
  m->count = 0;
  uint64_t seq = c->notify_seq;
  cur->blocked = Blocker::CondVar;
  cur->blocker_obj = cv;
  auto relock = [&] {
    block_until(Blocker::Mutex, c->mutex, [&] { return !m->owner; });
    m->owner = cur;
    m->count = count;
  };
  try {
    while (cur->blocked == Blocker::CondVar && c->notify_seq == seq && nilp(cur->error_symbol)) {
      if (!run_other()) {
        extern bool wait_events_for_sleep(double);
        wait_events_for_sleep(0.05);
      }
    }
  } catch (...) {
    cur->blocked = Blocker::None;
    relock();
    throw;
  }
  cur->blocked = Blocker::None;
  cur->blocker_obj = Qnil;
  Value sym = cur->error_symbol, data = cur->error_data;
  cur->error_symbol = cur->error_data = Qnil;
  relock();
  if (!nilp(sym)) xsignal(sym, data);
}

EL_INIT_PRIO(init_threads, 150) {
  // The main thread runs on the process stack; its state is the globals.
  main_thr = new ThreadObj;
  main_thr->main = true;
  main_thr->started = true;
  Value mv = make_lib(main_thr);
  main_thr->self = mv;
  staticpro(&main_thr->self);
  staticpro(&last_error);
  all.push_back(main_thr);
  cur = main_thr;
  defvar_lisp("main-thread", mv);
  set_default(Q<"features">, cons(Q<"threads">, default_value(Q<"features">)));
  Value tbk = Q<"thread-buffer-killed">;
  put(tbk, Qerror_conditions, list2(tbk, Qerror));
  put(tbk, Qerror_message, make_string_auto("Thread has been killed"));

  DEFUN("make-thread", (Value function, Opt<Value> name, Opt<Value> disp) -> Value {
    return make_thread(function, name.value_or(Qnil), disp.value_or(Qnil));
  });
  DEFUN("current-thread", () -> Value { return cur->self; });
  DEFUN("all-threads", () -> Value {
    Value l = Qnil;
    for (size_t i = all.size(); i-- > 0;) l = cons(all[i]->self, l);
    return l;
  });
  DEFUN("threadp", (Value v) -> bool { return lib_cast<ThreadObj>(v) != nullptr; });
  DEFUN("thread-name", (Value t) -> Value { return thread_of(t)->name; });
  DEFUN("thread-live-p", (Value t) -> bool { return !thread_of(t)->finished; });
  DEFUN("thread-yield", () -> Value {
    thread_yield_point();
    return Qnil;
  });
  DEFUN("thread-join", (Value tv) -> Value {
    ThreadObj* t = thread_of(tv);
    if (t == cur) error("Cannot join current thread");
    Value esym = t->error_symbol, edata = t->error_data;
    GcRoot k1(esym), k2(edata);
    if (!t->finished) block_until(Blocker::Join, tv, [&] { return t->finished; });
    if (!nilp(esym)) xsignal(esym, edata);
    return t->result;
  });
  DEFUN("thread-signal", (Value tv, Value sym, Value data) -> Value {
    ThreadObj* t = thread_of(tv);
    if (t == cur) xsignal(sym, data);
    if (t->main) {
      // The main thread only reports the error, via a thread-event.
      queue_special_event(cons(Q<"thread-event">, list3(cur->self, sym, data)));
      return Qnil;
    }
    if (t->finished) return Qnil;
    t->error_symbol = sym;
    t->error_data = data;
    if (t->blocked == Blocker::CondVar) t->blocked = Blocker::None;
    return Qnil;
  });
  DEFUN("thread--blocker", (Value tv) -> Value {
    ThreadObj* t = thread_of(tv);
    if (t->blocked == Blocker::Mutex || t->blocked == Blocker::CondVar || t->blocked == Blocker::Join)
      return t->blocker_obj;
    return Qnil;
  });
  DEFUN("thread-last-error", (Opt<Value> cleanup) -> Value {
    Value e = last_error;
    if (cleanup && !nilp(*cleanup)) last_error = Qnil;
    return e;
  });
  DEFUN("thread-buffer-disposition", (Value tv) -> Value { return thread_of(tv)->buffer_disposition; });
  DEFUN("thread-set-buffer-disposition", (Value tv, Value v) -> Value {
    ThreadObj* t = thread_of(tv);
    if (t->main) wrong_type(Q<"threadp">, tv);
    t->buffer_disposition = v;
    return v;
  });
  DEFUN("backtrace--frames-from-thread", (Value tv) -> Value {
    ThreadObj* t = thread_of(tv);
    if (t == cur) return funcall_lisp(Q<"backtrace-frames">, {});
    // Frames of a suspended thread: (EVALD FUNC ARGS FLAGS) innermost first.
    extern Value backtrace_frame_function(Value);
    Value out = Qnil;
    GcRoot ko(out);
    for (BtFrame* b = t->st.bt_base; b && b < t->st.bt_top; ++b) {
      if (b->nargs < 0) { out = cons(cons(Qnil, list3(b->fn, *b->args, Qnil)), out); continue; }
      Value args = Qnil;
      for (int64_t k = b->nargs - 1; k >= 0; --k) args = cons(b->args[k], args);
      GcRoot ka(args);
      out = cons(cons(Qt, list3(backtrace_frame_function(b->fn), args, Qnil)), out);
    }
    return out;
  });

  DEFUN("make-mutex", (Opt<Value> name) -> Value {
    auto* m = new MutexObj;
    m->name = name.value_or(Qnil);
    return make_lib(m);
  });
  DEFUN("mutexp", (Value v) -> bool { return lib_cast<MutexObj>(v) != nullptr; });
  DEFUN("mutex-name", (Value v) -> Value { return mutex_of(v)->name; });
  DEFUN("mutex-lock", (Value v) -> Value {
    MutexObj* m = mutex_of(v);
    if (m->owner == cur) { ++m->count; return Qnil; }
    if (m->owner && !m->owner->finished)
      block_until(Blocker::Mutex, v, [&] { return !m->owner || m->owner->finished; });
    m->owner = cur;
    m->count = 1;
    return Qnil;
  });
  DEFUN("mutex-unlock", (Value v) -> Value {
    MutexObj* m = mutex_of(v);
    if (m->owner != cur) error("Cannot unlock mutex owned by another thread");
    if (--m->count <= 0) { m->owner = nullptr; m->count = 0; }
    return Qnil;
  });

  DEFUN("make-condition-variable", (Value mutex, Opt<Value> name) -> Value {
    mutex_of(mutex);
    auto* c = new CondVarObj;
    c->mutex = mutex;
    c->name = name.value_or(Qnil);
    return make_lib(c);
  });
  DEFUN("condition-variable-p", (Value v) -> bool { return lib_cast<CondVarObj>(v) != nullptr; });
  DEFUN("condition-mutex", (Value v) -> Value { return condvar_of(v)->mutex; });
  DEFUN("condition-name", (Value v) -> Value { return condvar_of(v)->name; });
  DEFUN("condition-wait", (Value v) -> Value {
    condition_wait(v);
    return Qnil;
  });
  DEFUN("condition-notify", (Value v, Opt<Value> all_) -> Value {
    CondVarObj* c = condvar_of(v);
    MutexObj* m = mutex_of(c->mutex);
    if (m->owner != cur) error("Condition variable's mutex is not held by current thread");
    bool everyone = all_ && !nilp(*all_);
    for (ThreadObj* t : all) {
      if (t->blocked == Blocker::CondVar && t->blocker_obj == v) {
        t->blocked = Blocker::None;
        if (!everyone) break;
      }
    }
    ++c->notify_seq;
    return Qnil;
  });
}

}  // namespace el
