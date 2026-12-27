// runtime.hpp — non-local exits, dynamic binding (specpdl), VM stack.
#pragma once
#include "core/value.hpp"
#include <atomic>
#include <vector>

namespace el {

// Non-local exits are C++ exceptions: zero cost on the happy path.
// Payloads are GC-rooted while in flight.
struct LispSignal {
  Value sym, data;
  LispSignal* prev;
  Value obj = Qnil;   // the (SYM . DATA) object if already materialized
  size_t target = size_t(-1);   // index in `handlers` of the condition-case chosen at signal time
  LispSignal(Value s, Value d);
  LispSignal(const LispSignal& o);
  ~LispSignal();
  Value err() const;
};
struct LispThrow {
  Value tag, value;
  LispThrow* prev;
  LispThrow(Value t, Value v);
  LispThrow(const LispThrow& o);
  ~LispThrow();
};

[[noreturn]] void xsignal(Value sym, Value data);
/// keyboard.c's QUIT: `quit-flag' set by Lisp ((setq quit-flag t), map-y-or-n-p's
/// C-g) or `quit_pending' by a host (C-g pressed while Lisp is busy, from any
/// thread) signals `quit' here, unless `inhibit-quit'. Called where Lisp waits
/// for input and at a loop's backward jump.
extern std::atomic<bool> quit_pending;
void maybe_quit();
[[noreturn]] void xsignal0(Value sym);
[[noreturn]] void xsignal1(Value sym, Value a);
[[noreturn]] void xsignal2(Value sym, Value a, Value b);
[[noreturn]] void xsignal3(Value sym, Value a, Value b, Value c);
[[noreturn]] void wrong_type(Value pred, Value x);
[[noreturn]] void args_out_of_range(Value a, Value b);
[[noreturn]] void error(const char* fmt, ...) __attribute__((format(printf, 1, 2)));
[[noreturn]] void lisp_throw(Value tag, Value value);

// ------------------------------------------------------------ jumps
// A C++ throw costs three microseconds and up: the unwinder looks every frame
// up, twice. GNU Emacs's signal is a longjmp, a tenth of one. So a signal or a
// throw raised by Lisp itself (`signal', `error', `throw') whose handler the
// evaluator set up (condition-case, catch, in source or in byte-code) jumps
// there, when nothing between the two has to be unwound as C++:
//
//   * the evaluator's own frames (nodes, the byte-code loop, invoke_*) keep
//     what a handler must put back in the specpdl, the handler list and the
//     few globals HandlerState saves, never in a destructor;
//   * anything else counts in `c_barrier' while it runs: a primitive (every
//     Subr but those marked `barrier = 0', whose frames hold nothing), a C++
//     call back into Lisp (funcall), the compiler, unwind-protect. A handler
//     notes the count when it is set up, and only a raise at the same count
//     may jump to it. The rest is thrown, as before.
//
// Roots made since (GcRoot) are dropped if they lie in the frames jumped
// over; a GcVec made since, or a root that lies elsewhere, means no jump.
struct GcRoot;
struct GcVec;
extern uint32_t c_barrier;
struct Barrier {
  [[gnu::always_inline]] Barrier() { ++c_barrier; }
  [[gnu::always_inline]] ~Barrier() { --c_barrier; }
  Barrier(const Barrier&) = delete;
};
#if defined(__GNUC__) && (defined(__x86_64__) || defined(__aarch64__)) && !defined(__SANITIZE_ADDRESS__) && !defined(__SANITIZE_THREAD__) && !defined(ELISPP_NO_JUMPS)
#  if defined(__has_feature)
#    if __has_feature(address_sanitizer) || __has_feature(thread_sanitizer) || __has_feature(memory_sanitizer)
#      define ELISPP_JUMPS 0
#    endif
#  endif
#  ifndef ELISPP_JUMPS
#    define ELISPP_JUMPS 1
#  endif
#else
#  define ELISPP_JUMPS 0
#endif
struct JumpPoint {
  void* jb[5];        // __builtin_setjmp's
  GcRoot* roots;      // the heads when it was set
  GcVec* vecs;
  void* runs;         // the byte-code runs live then (bytecode.cpp)
  uint32_t barrier;
  JumpPoint();
};
#if ELISPP_JUMPS
#  define EL_SETJMP(jp) __builtin_setjmp((jp).jb)
#else
#  define EL_SETJMP(jp) 0
#endif
// What a jump carries: a signal's symbol, data and error object (or nil), or
// a throw's tag and value; and the handler it went to.
// A source-level unwind-protect is a stop on the way (Handler::Unwind): the
// jump lands in it first, its forms run in their own frame, and it sends the
// exit on (continue_exit) to the handler meant, JUMP_FINAL.
extern Value jump_a, jump_b, jump_obj;
extern size_t jump_target, jump_final;
extern bool jump_is_throw;
[[noreturn]] void continue_exit(bool is_throw, size_t target, Value a, Value b, Value obj);
/// `signal' and `throw' as Lisp calls them: these may jump.
[[noreturn]] void xsignal_lisp(Value sym, Value data);
/// A wrong-type-argument that may jump: for the evaluator's own checks and `car'/`cdr'.
[[noreturn]] void wrong_type_lisp(Value pred, Value x);
[[noreturn]] void lisp_throw_lisp(Value tag, Value value);

// ------------------------------------------------------------ handlers
// Mirrors Emacs's handler stack. `throw` and `signal` consult it *before*
// unwinding: throw signals `no-catch` at the throw site, and handler-bind
// handlers run with the signalling context still intact.
struct Handler {
  enum Kind : uint8_t { Catch, CondCase, HandlerBind, Skip, Unwind } kind;
  Value tag;   // Catch: tag; CondCase: list of condition specs; HandlerBind: conditions
  Value fn;    // HandlerBind: handler function
  JumpPoint* jp = nullptr;   // where a jump to it lands (null: it is reached by a C++ throw only)
};
extern std::vector<Handler> handlers;
bool error_matches(Value conditions_of_error, Value spec);

// ------------------------------------------------------------ specpdl
struct SpecBinding {
  // Let/LetDefault: dynamic bindings. The Unwind kinds are run by unbind_to
  // (bytecode's unwind-protect / save-excursion / save-restriction /
  // save-current-buffer live on the specpdl, as in Emacs).
  // Let: plain value; LetLocal: buffer-local binding in `where';
  // LetDefault: the default value of a buffer-local variable (eval.c).
  enum Kind : uint8_t { Let, LetDefault, UnwindCall, UnwindExcursion, UnwindRestriction, UnwindBuffer, LetLocal } kind;
  Symbol* sym;   // nullptr for unwind entries
  Value old;     // previous value, or the unwind function / saved state
  Value where = Qnil;   // LetLocal: the buffer
};
extern std::vector<SpecBinding> specpdl;
inline size_t specpdl_depth() { return specpdl.size(); }
void specbind(Value sym, Value val);
void record_unwind(SpecBinding::Kind kind, Value data);
void unbind_to(size_t depth);

// ------------------------------------------------------------ VM stack
// Arguments are evaluated directly into the callee's frame.
extern Value* vm_sp;
extern Value* vm_stack_base;
extern Value* vm_stack_end;
constexpr size_t VM_STACK_SLOTS = size_t(1) << 23;   // 64 MiB reserved, lazily committed
[[noreturn]] void vm_stack_overflow();
inline void vm_reserve(size_t n) { if (vm_sp + n > vm_stack_end) vm_stack_overflow(); }

extern int64_t lisp_eval_depth;
extern int64_t max_lisp_eval_depth;
[[noreturn]] void excessive_nesting();

// Backtrace: one entry per active Lisp function call (fn, args).
// Args point into the caller's frame and are valid while the call is live.
// A bump array (lazily committed): push is three stores and an increment.
struct BtFrame { Value fn; Value* args; int64_t nargs; };
extern BtFrame* bt_base;
extern BtFrame* bt_top;
extern BtFrame* bt_end;
[[noreturn]] void bt_overflow();
[[gnu::always_inline]] inline void backtrace_push(Value fn, Value* args, int64_t n) {
  if (bt_top == bt_end) [[unlikely]] bt_overflow();
  // The profiler's SIGPROF handler reads bt_base..bt_top: publish the frame
  // before the new top (a compiler-only barrier).
  BtFrame* f = bt_top;
  *f = {fn, args, n};
  std::atomic_signal_fence(std::memory_order_release);
  bt_top = f + 1;
}
[[gnu::always_inline]] inline void backtrace_pop() { --bt_top; }
inline size_t backtrace_depth() { return size_t(bt_top - bt_base); }
// A backtrace frame for a primitive call; restores the top on any exit.
struct SubrFrame {
  BtFrame* saved;
  [[gnu::always_inline]] SubrFrame(Value fn, Value* args, int64_t n) : saved(bt_top) { backtrace_push(fn, args, n); }
  [[gnu::always_inline]] ~SubrFrame() { bt_top = saved; }
};

// Saves/restores all dynamic state across a handler boundary.
struct HandlerState {
  size_t spec, hand;
  BtFrame* bt;
  Value* sp;
  int64_t depth;
  uint32_t barrier;   // (a throw past `c_barrier += ...; call; c_barrier -= ...' leaves it raised)
  HandlerState() : spec(specpdl.size()), hand(handlers.size()), bt(bt_top), sp(vm_sp), depth(lisp_eval_depth), barrier(c_barrier) {}
  void restore() const {
    c_barrier = barrier;
    // eval.c unwind_to_catch: pop handlers down to (but not including) the
    // catching one, run the unwind forms, then pop it. A signal or throw
    // from an unwind form can thus still reach this handler; the caller's
    // try block re-enters through the new exception.
    if (handlers.size() > hand + 1) handlers.resize(hand + 1);
    bt_top = bt;
    vm_sp = sp;
    lisp_eval_depth = depth;
    unbind_to(spec);
    handlers.resize(hand);
  }
};

// ------------------------------------------------------------ variables
Value find_symbol_value(Value sym);        // Qunbound if void
Value symbol_value(Value sym);             // signals void-variable
void set_internal(Value sym, Value val, bool bindflag = false);
Value default_value(Value sym);
void set_default(Value sym, Value val);
Value default_toplevel_value(Value sym);         // Qunbound if void
void set_default_toplevel_value(Value sym, Value val);
void defvar_runtime(Value sym, Value val, bool is_const);
// lisp.h LOADHIST_ATTACH: push X onto current-load-list.
void loadhist_attach(Value x);
Value indirect_variable(Value sym);
void defvar_forward(const char* name, Value* storage);
void defvar_int(const char* name, int64_t* storage);
void defvar_bool(const char* name, bool* storage);
void defvar_lisp(const char* name, Value init);

// ------------------------------------------------------------ functions
Value indirect_function(Value f);          // nil if void
Value funcall(Value fn, Value* args, int64_t n);
/// The same with no barrier of its own (runtime.hpp, jumps): for the evaluator and
/// the few primitives whose frames hold nothing while FN runs (funcall, apply, mapc).
Value funcall_raw(Value fn, Value* args, int64_t n);
Value funcall_lisp(Value fn, std::initializer_list<Value> args);
Value apply_lisp(Value fn, Value arglist);
Value eval_form(Value form, Value lexical);  // `eval`
Value call_subr(Subr* s, Value* args, int64_t n);
Value macroexpand(Value form, Value env);
Value get(Value sym, Value prop);
void put(Value sym, Value prop, Value val);
extern char* c_stack_limit;
[[noreturn]] void c_stack_overflow();
[[gnu::always_inline]] inline void check_c_stack() {
  char probe;
  if (&probe < c_stack_limit) [[unlikely]] c_stack_overflow();
}

// ------------------------------------------------------------ helpers
inline void check_list(Value x) { if (!listp(x)) wrong_type(Qlistp, x); }
[[gnu::cold]] Value bare_symbol_or_signal(Value v);   // runtime/symwithpos.cpp
// lisp.h CHECK_SYMBOL: with symbols-with-pos-enabled a symbol with position
// is replaced by its bare symbol.
inline void check_symbol(Value& x) { if (!symbolp(x)) [[unlikely]] x = bare_symbol_or_signal(x); }
inline void check_symbol(const Value& x) { if (!symbolp(x)) [[unlikely]] (void)bare_symbol_or_signal(x); }
inline void check_string(Value x) { if (!stringp(x)) wrong_type(Qstringp, x); }
inline void check_fixnum(Value x) { if (!fixnump(x)) wrong_type(Qfixnump, x); }
inline Value car(Value x) { if (consp(x)) return XCAR(x); if (nilp(x)) return Qnil; wrong_type_lisp(Qlistp, x); }
inline Value cdr(Value x) { if (consp(x)) return XCDR(x); if (nilp(x)) return Qnil; wrong_type_lisp(Qlistp, x); }
int64_t list_length(Value l);   // signals on improper/circular lists
Value nreverse_list(Value l);
Value nth_value(Value n, Value list);
Value nthcdr_value(Value n, Value list);
Value aref_value(Value a, Value i);
Value aset_value(Value a, Value i, Value v);
Value length_value(Value s);
Value memq_value(Value x, Value l);
Value assq_value(Value x, Value l);
Value Fdefalias_value(Value sym, Value def, Value doc);
void run_initializers();

// Lisp-visible equality / hashing
bool eql(Value a, Value b);
bool equal(Value a, Value b);
uint64_t sxhash_eq(Value v);
uint64_t sxhash_eql(Value v);
uint64_t sxhash_equal(Value v, int depth = 0);

// Bootstrap.
void init_runtime();
void init_all();

}  // namespace el
