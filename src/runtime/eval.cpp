// eval.cpp — signals, dynamic binding, variables, funcall/apply.
#include <sys/mman.h>
#include <cstdarg>
#include <cstdio>
#include <cstdlib>
#include "compiler/compiler.hpp"
#include "prims/defun.hpp"

namespace el {

extern Value Vtoplevel_specials;
std::vector<Handler> handlers;
std::vector<SpecBinding> specpdl;
Value* vm_sp;
Value* vm_stack_base;
Value* vm_stack_end;
int64_t lisp_eval_depth = 0;
int64_t max_lisp_eval_depth = 1600;
std::vector<BtFrame> backtrace_stack_unused;
BtFrame* bt_base;
BtFrame* bt_top;
BtFrame* bt_end;
void bt_overflow() { xsignal1(Qexcessive_lisp_nesting, make_fixnum(lisp_eval_depth)); }
char* c_stack_limit = nullptr;

// ---------------------------------------------------------------- jumps (runtime.hpp)
uint32_t c_barrier = 0;
Value jump_a = Qnil, jump_b = Qnil, jump_obj = Qnil;
size_t jump_target = 0, jump_final = 0;
bool jump_is_throw = false;
extern GcRoot* gcroot_head;   // gc/heap.cpp
extern GcVec* gcvec_head;
extern void* vm_run_top;                  // compiler/bytecode.cpp: the innermost live byte-code run
void vm_release_runs(void* mark);         // ... those above MARK give their memory back
JumpPoint::JumpPoint() : roots(gcroot_head), vecs(gcvec_head), runs(vm_run_top), barrier(c_barrier) {}

/// May a raise here go to handler I by a jump? (see runtime.hpp)
[[gnu::always_inline]] static inline bool jumpable(size_t i) {
#if ELISPP_JUMPS
  const JumpPoint* jp = handlers[i].jp;
  if (!jp || jp->barrier != c_barrier || gcvec_head != jp->vecs) return false;
  // roots made since: all in the frames about to be jumped over, or no jump
  // (nothing live lies under this frame: any stack address below the handler's will do)
  char here;
  const uintptr_t lo = reinterpret_cast<uintptr_t>(&here) - 65536, hi = reinterpret_cast<uintptr_t>(jp);
  for (const GcRoot* r = gcroot_head; r != jp->roots; r = r->prev)
    if (!r || reinterpret_cast<uintptr_t>(r) < lo || reinterpret_cast<uintptr_t>(r) >= hi) return false;
  return true;
#else
  (void)i;
  return false;
#endif
}
[[noreturn, gnu::noinline]] static void jump_to(size_t i) {
#if ELISPP_JUMPS
  JumpPoint* jp = handlers[i].jp;
  jump_target = i;
  gcroot_head = jp->roots;
  if (vm_run_top != jp->runs) vm_release_runs(jp->runs);
  __builtin_longjmp(jp->jb, 1);
#else
  (void)i;
  __builtin_unreachable();
#endif
}
/// Send an exit (a signal: A its symbol, B its data, OBJ its object or nil; a
/// throw: A the tag, B the value) to handler TARGET by a jump, stopping first
/// at the innermost unwind-protect on the way. Returns if it may not jump.
[[gnu::always_inline]] static inline void exit_by_jump(bool is_throw, size_t target, Value a, Value b, Value obj) {
  size_t stop = target;
  for (size_t i = handlers.size(); i-- > target + 1;)
    if (handlers[i].kind == Handler::Unwind) { stop = i; break; }
  if (!jumpable(stop)) return;
  jump_a = a;
  jump_b = b;
  jump_obj = obj;
  jump_is_throw = is_throw;
  jump_final = target;
  jump_to(stop);
}
void continue_exit(bool is_throw, size_t target, Value a, Value b, Value obj) {
  exit_by_jump(is_throw, target, a, b, obj);
  if (is_throw) throw LispThrow(a, b);
  LispSignal s(a, b);
  s.obj = obj;
  s.target = target;
  throw s;
}

static LispSignal* sig_head = nullptr;
static LispThrow* throw_head = nullptr;

LispSignal::LispSignal(Value s, Value d) : sym(s), data(d), prev(sig_head) { sig_head = this; }
LispSignal::LispSignal(const LispSignal& o) : sym(o.sym), data(o.data), prev(sig_head), obj(o.obj), target(o.target) { sig_head = this; }
Value LispSignal::err() const {
  if (!nilp(obj)) return obj;
  return const_cast<LispSignal*>(this)->obj = cons(sym, data);
}
LispSignal::~LispSignal() {
  LispSignal** pp = &sig_head;
  while (*pp && *pp != this) pp = &(*pp)->prev;
  if (*pp) *pp = prev;
}
LispThrow::LispThrow(Value t, Value v) : tag(t), value(v), prev(throw_head) { throw_head = this; }
LispSignal*& signal_chain_head() { return sig_head; }   // swapped per Lisp thread
LispThrow*& throw_chain_head() { return throw_head; }
LispThrow::LispThrow(const LispThrow& o) : tag(o.tag), value(o.value), prev(throw_head) { throw_head = this; }
LispThrow::~LispThrow() {
  LispThrow** pp = &throw_head;
  while (*pp && *pp != this) pp = &(*pp)->prev;
  if (*pp) *pp = prev;
}

void gc_mark_conservative(Tracer& t, uintptr_t w);   // gc.cpp
void mark_blv_roots(Tracer& t);                      // editor/buffer.cpp
void mark_coding_roots(Tracer& t);                   // prims/coding.cpp
void mark_process_roots(Tracer& t);                  // host/process.cpp

void mark_runtime_roots(Tracer& t) {
  extern void mark_thread_roots(Tracer& t);   // runtime/thread.cpp
  mark_thread_roots(t);
  mark_blv_roots(t);
  mark_coding_roots(t);
  mark_process_roots(t);
  // Frame slots may hold stale words from dead frames: scan conservatively.
  for (Value* p = vm_stack_base; p < vm_sp; ++p) gc_mark_conservative(t, p->bits);
  for (auto& b : specpdl) {
    if (b.sym) t.mark(make_symbol_value(b.sym));
    t.mark(b.old);
  }
  for (auto& h : handlers) { t.mark(h.tag); t.mark(h.fn); }
  for (LispSignal* s = sig_head; s; s = s->prev) { t.mark(s->sym); t.mark(s->data); t.mark(s->obj); }
  for (LispThrow* s = throw_head; s; s = s->prev) { t.mark(s->tag); t.mark(s->value); }
  for (BtFrame* b = bt_base; b < bt_top; ++b) t.mark(b->fn);
  extern void mark_profiler_roots(Tracer&);
  mark_profiler_roots(t);
  t.mark(Vtoplevel_specials);
  t.mark(jump_a);
  t.mark(jump_b);
  t.mark(jump_obj);
  extern Value uncaught_backtrace;
  t.mark(uncaught_backtrace);
}

// ---------------------------------------------------------------- signals
bool error_matches(Value conditions, Value spec) {
  if (spec == Qt) return true;
  if (symbolp(spec)) {
    for (Value l = conditions; consp(l); l = XCDR(l))
      if (XCAR(l) == spec) return true;
    return false;
  }
  for (Value s = spec; consp(s); s = XCDR(s))
    if (error_matches(conditions, XCAR(s)) && !(XCAR(s) == Qt && false)) return true;
  return false;
}

static bool in_handler_bind = false;

// Batch mode: an error no condition-case will catch reaches top level, where
// Emacs prints a backtrace. Capture it now, while the frames still exist.
Value uncaught_backtrace = Qnil;
static void capture_uncaught_backtrace() {
  static bool busy = false;
  if (busy || nilp(find_symbol_value(Qnoninteractive))) return;
  Value flag = find_symbol_value(Q<"backtrace-on-error-noninteractive">);
  if (nilp(flag) || flag == Qunbound || nilp(xsymbol(Q<"debug-early-backtrace">)->function)) return;
  busy = true;
  try {
    uncaught_backtrace = funcall_lisp(Q<"eval">, {list2(Q<"with-output-to-string">, list1(Q<"debug-early-backtrace">)), Qt});
  } catch (...) {}
  busy = false;
}

[[noreturn]] static void signal_from(Value sym, Value data, bool lisp);
void xsignal(Value sym, Value data) { signal_from(sym, data, false); }
void xsignal_lisp(Value sym, Value data) { signal_from(sym, data, true); }

static void signal_from(Value sym, Value data, bool lisp) {
  // Emacs allows (signal ERROR-OBJECT nil) meaning (car . cdr).
  Value obj = Qnil;
  if (nilp(sym) && consp(data)) { obj = data; sym = XCAR(data); data = XCDR(data); }
  GcRoot r0(obj);
  Value conditions = get(sym, Qerror_conditions);
  if (nilp(conditions) && !(sym == Qquit))
    xsignal2(Qerror, make_string_auto("Invalid error symbol"), sym);
  static const char* trace_sym = std::getenv("ELISPP_TRACE_SIGNAL");
  if (trace_sym && symbolp(sym) && symbol_name(sym) == trace_sym) {
    extern Value function_owner(Value);
    extern Value prin1_to_string(Value, bool);
    fprintf(stderr, "[signal %s] %s\n", trace_sym, std::string(xstring(prin1_to_string(data, false))->sv()).substr(0, 200).c_str());
    size_t n = backtrace_depth();
    for (size_t i = n > 25 ? n - 25 : 0; i < n; ++i) {
      Value o = function_owner(bt_base[i].fn);
      std::string args;
      for (int64_t k = 0; k < bt_base[i].nargs && k < 3; ++k) {
        Value s = prin1_to_string(bt_base[i].args[k], false);
        args += " " + std::string(xstring(s)->sv()).substr(0, 50);
      }
      fprintf(stderr, "  %s%s\n", nilp(o) ? "<lambda>" : std::string(symbol_name(o)).c_str(), args.c_str());
    }
  }
  // Run handler-bind handlers that are reached before any condition-case.
  size_t target = size_t(-1);
  for (size_t i = handlers.size(); i-- > 0;) {
    Handler& h = handlers[i];
    if (h.kind == Handler::CondCase) {
      bool hit = false;
      for (Value s = h.tag; consp(s); s = XCDR(s))
        if (error_matches(conditions, XCAR(s))) { hit = true; break; }
      if (hit) { target = i; break; }
    } else if (h.kind == Handler::HandlerBind && error_matches(conditions, h.tag)) {
      Value fn = h.fn;
      Handler saved = h;
      // Mask this and inner handlers while the handler runs.
      size_t keep = handlers.size();
      // Mask the whole handler-bind group (down to its nil-tag sentinel).
      size_t lo = i;
      while (lo > 0 && handlers[lo - 1].kind == Handler::HandlerBind && !nilp(handlers[lo].tag)) --lo;
      std::vector<Handler> inner(handlers.begin() + ptrdiff_t(lo), handlers.end());
      handlers.resize(lo);
      try {
        GcRoot r1(sym), r2(data);
        if (nilp(obj)) obj = cons(sym, data);
        funcall_lisp(fn, {obj});
      } catch (...) {
        handlers.insert(handlers.end(), inner.begin(), inner.end());
        throw;
      }
      handlers.insert(handlers.end(), inner.begin(), inner.end());
      (void)keep; (void)saved;
    }
  }
  if (trace_sym && symbolp(sym) && symbol_name(sym) == trace_sym) {
    extern Value prin1_to_string(Value, bool);
    fprintf(stderr, "  [handlers %zu, target %zd]", handlers.size(), ssize_t(target));
    for (size_t i = 0; i < handlers.size(); ++i)
      fprintf(stderr, " %zu:%s%s", i, handlers[i].kind == Handler::CondCase ? "cc" : handlers[i].kind == Handler::Catch ? "catch" : "hb",
              std::string(xstring(prin1_to_string(handlers[i].tag, false))->sv()).substr(0, 30).c_str());
    fprintf(stderr, "\n");
  }
  if (target == size_t(-1)) capture_uncaught_backtrace();
  else if (lisp) exit_by_jump(false, target, sym, data, obj);
  LispSignal s(sym, data);
  s.obj = obj;
  s.target = target;
  throw s;
}
void xsignal0(Value s) { xsignal(s, Qnil); }
void xsignal1(Value s, Value a) { xsignal(s, list1(a)); }
void xsignal2(Value s, Value a, Value b) { xsignal(s, list2(a, b)); }
void xsignal3(Value s, Value a, Value b, Value c) { xsignal(s, list3(a, b, c)); }
void wrong_type(Value pred, Value x) { xsignal2(Qwrong_type_argument, pred, x); }
void wrong_type_lisp(Value pred, Value x) { xsignal_lisp(Qwrong_type_argument, list2(pred, x)); }
void args_out_of_range(Value a, Value b) { xsignal2(Qargs_out_of_range, a, b); }
void error(const char* fmt, ...) {
  // eval.c verror -> doprnt: ` and ' in the format text itself (not in %
  // conversions) follow `text-quoting-style'.
  Value style = funcall_lisp(Q<"text-quoting-style">, {});
  std::string f2;
  for (const char* p = fmt; *p; ++p) {
    if (*p == '%' && p[1]) {
      f2.push_back(*p++);
      while (*p && !std::isalpha((unsigned char)*p) && *p != '%') f2.push_back(*p++);
      while (*p == 'l' || *p == 'h' || *p == 'z' || *p == 't' || *p == 'j') f2.push_back(*p++);
      if (*p) f2.push_back(*p);
      else break;
      continue;
    }
    if (style == Q<"curve"> && *p == '`') f2 += "\u2018";
    else if (style == Q<"curve"> && *p == '\'') f2 += "\u2019";
    else if (style == Q<"straight"> && *p == '`') f2.push_back('\'');
    else f2.push_back(*p);
  }
  char buf[1024];
  va_list ap;
  va_start(ap, fmt);
  vsnprintf(buf, sizeof buf, f2.c_str(), ap);
  va_end(ap);
  xsignal1(Qerror, make_string_auto(buf));
}

void lisp_throw(Value tag, Value value) {
  for (size_t i = handlers.size(); i-- > 0;)
    if (handlers[i].kind == Handler::Catch && handlers[i].tag == tag) throw LispThrow(tag, value);
  xsignal2(Qno_catch, tag, value);
}
void lisp_throw_lisp(Value tag, Value value) {
  for (size_t i = handlers.size(); i-- > 0;)
    if (handlers[i].kind == Handler::Catch && handlers[i].tag == tag) {
      exit_by_jump(true, i, tag, value, Qnil);
      throw LispThrow(tag, value);
    }
  xsignal2(Qno_catch, tag, value);
}

void excessive_nesting() {
  static const bool trace = std::getenv("ELISPP_BACKTRACE") != nullptr;
  if (trace) {
    extern Value prin1_to_string(Value, bool);
    extern Value function_owner(Value);
    size_t n = backtrace_depth();
    for (size_t i = n > 40 ? n - 40 : 0; i < n; ++i) {
      Value f = bt_base[i].fn;
      Value owner = closurep(f) ? function_owner(f) : Qnil;
      Value s = nilp(owner) ? (closurep(f) ? prin1_to_string(xclosure(f)->slots()[0], false) : make_string_auto("<form>"))
                            : prin1_to_string(owner, false);
      std::string_view name = xstring(s)->sv();
      fprintf(stderr, "  [%zu] %.*s\n", i, int(std::min<size_t>(name.size(), 120)), name.data());
    }
  }
  // Give the handler some headroom, like Emacs.
  if (max_lisp_eval_depth < 100) max_lisp_eval_depth = 100;
  lisp_eval_depth -= 1;
  xsignal1(Qexcessive_lisp_nesting, make_fixnum(lisp_eval_depth + 1));
}

void vm_stack_overflow() { xsignal1(Qexcessive_lisp_nesting, make_fixnum(lisp_eval_depth)); }

void c_stack_overflow() { xsignal1(Qexcessive_lisp_nesting, make_fixnum(lisp_eval_depth)); }

// ---------------------------------------------------------------- plists
// fns.c Fget: the byte compiler's `overriding-plist-environment' (an alist
// of (SYMBOL . PLIST)) shadows real plists while a file is being compiled.
static Value Voverriding_plist_environment = Qnil;
Value get(Value sym, Value prop) {
  if (!symbolp(sym)) [[unlikely]] {
    extern Value bare_symbol_or_signal(Value);
    sym = bare_symbol_or_signal(sym);
  }
  if (!nilp(Voverriding_plist_environment)) [[unlikely]] {
    extern bool symbols_with_pos_eq(Value, Value);
    auto eqp = [](Value a, Value b) { return a == b || symbols_with_pos_eq(a, b); };
    for (Value l = Voverriding_plist_environment; consp(l); l = XCDR(l))
      if (consp(XCAR(l)) && eqp(XCAR(XCAR(l)), sym)) {
        for (Value p = XCDR(XCAR(l)); consp(p) && consp(XCDR(p)); p = XCDR(XCDR(p)))
          if (eqp(XCAR(p), prop)) return XCAR(XCDR(p));
        break;
      }
  }
  for (Value l = xsymbol(sym)->plist; consp(l) && consp(XCDR(l)); l = XCDR(XCDR(l)))
    if (XCAR(l) == prop) return XCAR(XCDR(l));
  return Qnil;
}

// fns.c Fput: plist_put appends a new property at the end of the plist.
void put(Value sym, Value prop, Value val) {
  check_symbol(sym);
  Symbol* s = xsymbol(sym);
  Value prev = Qnil;
  for (Value l = s->plist; consp(l) && consp(XCDR(l)); l = XCDR(XCDR(l))) {
    if (XCAR(l) == prop) { xcons(XCDR(l))->car = val; return; }
    prev = XCDR(l);
  }
  Value cell = cons(prop, cons(val, Qnil));
  if (nilp(prev)) s->plist = cell;
  else xcons(prev)->cdr = cell;
}

// ---------------------------------------------------------------- variables
Value indirect_variable(Value sym) {
  int guard = 0;
  while (xsymbol(sym)->redirect == Redirect::Varalias) {
    sym = xsymbol(sym)->val;
    if (++guard > 100) xsignal1(Qcyclic_variable_indirection, sym);
  }
  return sym;
}

extern Value blv_value(Symbol* s);            // buffer.cpp
extern void blv_set(Symbol* s, Value v, bool bindflag);
extern Value blv_default(Symbol* s);
extern void blv_set_default(Symbol* s, Value v);

static Value fwd_get(Symbol* s) {
  switch (s->fwdkind) {
    case FwdKind::Obj: return *static_cast<Value*>(s->fwd);
    case FwdKind::Int: return make_integer(*static_cast<int64_t*>(s->fwd));
    case FwdKind::Bool: return boolv(*static_cast<bool*>(s->fwd));
  }
  return Qnil;
}
static void fwd_set(Value sym, Symbol* s, Value v) {
  switch (s->fwdkind) {
    case FwdKind::Obj: *static_cast<Value*>(s->fwd) = v; break;
    case FwdKind::Int:
      if (!fixnump(v)) wrong_type(Qintegerp, v);
      *static_cast<int64_t*>(s->fwd) = xfixnum(v);
      break;
    case FwdKind::Bool: *static_cast<bool*>(s->fwd) = !nilp(v); break;
  }
}

Value find_symbol_value(Value sym) {
  Symbol* s = xsymbol(sym);
  switch (s->redirect) {
    case Redirect::Plain: return s->val;
    case Redirect::Varalias: return find_symbol_value(indirect_variable(sym));
    case Redirect::Localized: return blv_value(s);
    case Redirect::Forwarded: return fwd_get(s);
  }
  return Qunbound;
}

Value symbol_value(Value sym) {
  Value v = find_symbol_value(sym);
  if (v == Qunbound) xsignal1(Qvoid_variable, sym);
  return v;
}

// The value SYM would have outside all current let-bindings.
Value default_toplevel_value(Value sym) {
  Symbol* s = xsymbol(sym);
  for (auto& b : specpdl)
    if (b.sym == s && (b.kind == SpecBinding::Let || b.kind == SpecBinding::LetDefault)) return b.old;
  return default_value(sym);
}

void set_default_toplevel_value(Value sym, Value val) {
  Symbol* s = xsymbol(sym);
  for (auto& b : specpdl)
    if (b.sym == s && (b.kind == SpecBinding::Let || b.kind == SpecBinding::LetDefault)) { b.old = val; return; }
  set_default(sym, val);
}

// eval.c local_toplevel_binding: the outermost LET_LOCAL of SYM in BUF.
SpecBinding* local_toplevel_binding(Value sym, Value buf) {
  Symbol* s = xsymbol(sym);
  for (auto& b : specpdl)
    if (b.kind == SpecBinding::LetLocal && b.sym == s && b.where == buf) return &b;
  return nullptr;
}

void loadhist_attach(Value x) {
  Value cll = find_symbol_value(Qcurrent_load_list);
  if (cll != Qunbound) set_internal(Qcurrent_load_list, cons(x, cll));
}

void defvar_runtime(Value sym, Value val, bool is_const) {
  Symbol* s = xsymbol(sym);
  s->special = true;
  if (is_const) {
    set_default_toplevel_value(sym, val);
    return;
  }
  if (default_toplevel_value(sym) == Qunbound) set_default_toplevel_value(sym, val);
}

static void notify_watchers(Value sym, Value newval, Value op, Value where);

// data.c set_internal. BIND: 0 set, 1 let (bind), 2 unlet (unbind).
static void set_internal_op(Value sym, Value val, int bind, Value where) {
  Symbol* s = xsymbol(sym);
  if (s->redirect == Redirect::Varalias) [[unlikely]] {
    if (s->trap == Trap::NoWrite) xsignal1(Qsetting_constant, sym);
    set_internal_op(indirect_variable(sym), val, bind, where);
    return;
  }
  if (s->trap != Trap::None) [[unlikely]] {
    if (s->trap == Trap::NoWrite) {
      if (s->interned == 1 && symbol_name(sym).starts_with(':') && val == sym) return;
      xsignal1(Qsetting_constant, sym);
    }
    // DEFVAR_INT / DEFVAR_BOOL semantics for built-in C variables.
    if (s->builtin == 2 && !(val == Qunbound) && !integerp(val)) wrong_type(Qintegerp, val);
    if (s->builtin == 3 && !(val == Qunbound)) val = boolv(!nilp(val));
    if (s->builtin >= 1 && val == Qunbound) error("Built-in variable may not be unbound : %s", std::string(symbol_name(sym)).c_str());
    if (s->trap == Trap::Typed && nilp(get(sym, intern("watchers")))) goto store;
    bool unbinding = val == Qunbound;
    static Value Qlet_ = intern("let"), Qunlet_ = intern("unlet"), Qset_ = intern("set"),
                 Qmakunbound_ = intern("makunbound");
    notify_watchers(sym, unbinding ? Qnil : val,
                    bind == 1 ? Qlet_ : bind == 2 ? Qunlet_ : unbinding ? Qmakunbound_ : Qset_, where);
  }
store:
  switch (s->redirect) {
    case Redirect::Plain: s->val = val; return;
    case Redirect::Varalias: set_internal_op(indirect_variable(sym), val, bind, where); return;
    case Redirect::Localized: blv_set(s, val, bind == 1); return;
    case Redirect::Forwarded:
      if (val == Qunbound) error("Built-in variable may not be unbound : %s", std::string(symbol_name(sym)).c_str());
      fwd_set(sym, s, val);
      return;
  }
}
void set_internal(Value sym, Value val, bool bindflag) { set_internal_op(sym, val, bindflag ? 1 : 0, Qnil); }

Value default_value(Value sym) {
  Symbol* s = xsymbol(sym);
  switch (s->redirect) {
    case Redirect::Plain: return s->val;
    case Redirect::Varalias: return default_value(indirect_variable(sym));
    case Redirect::Localized: return blv_default(s);
    case Redirect::Forwarded: return fwd_get(s);
  }
  return Qunbound;
}

// data.c set_default_internal. BIND as for set_internal_op.
static void set_default_op(Value sym, Value val, int bind) {
  Symbol* s = xsymbol(sym);
  if (s->redirect == Redirect::Varalias) [[unlikely]] {
    if (s->trap == Trap::NoWrite) xsignal1(Qsetting_constant, sym);
    set_default_op(indirect_variable(sym), val, bind);
    return;
  }
  if (s->trap == Trap::NoWrite) {
    if (s->interned == 1 && symbol_name(sym).starts_with(':') && val == sym) return;
    xsignal1(Qsetting_constant, sym);
  }
  if (s->builtin == 2 && !(val == Qunbound) && !integerp(val)) wrong_type(Qintegerp, val);
  if (s->builtin == 3 && !(val == Qunbound)) val = boolv(!nilp(val));
  if (s->builtin >= 1 && val == Qunbound) error("Built-in variable may not be unbound : %s", std::string(symbol_name(sym)).c_str());
  if (s->trap == Trap::Notify || (s->trap == Trap::Typed && !nilp(get(sym, intern("watchers"))))) {
    static Value Qlet_ = intern("let"), Qunlet_ = intern("unlet"), Qset_default_ = intern("set-default"),
                 Qmakunbound_ = intern("makunbound");
    bool unbinding = val == Qunbound;
    notify_watchers(sym, unbinding ? Qnil : val,
                    bind == 1 ? Qlet_ : bind == 2 ? Qunlet_ : unbinding ? Qmakunbound_ : Qset_default_, Qnil);
  }
  switch (s->redirect) {
    case Redirect::Plain: s->val = val; return;
    case Redirect::Varalias: set_default_op(indirect_variable(sym), val, bind); return;
    case Redirect::Localized: blv_set_default(s, val); return;
    case Redirect::Forwarded:
      if (val == Qunbound) error("Built-in variable may not be unbound : %s", std::string(symbol_name(sym)).c_str());
      fwd_set(sym, s, val);
      return;
  }
}
void set_default(Value sym, Value val) { set_default_op(sym, val, 0); }

void specbind(Value sym, Value val) {
  check_symbol(sym);
  Symbol* s = xsymbol(sym);
  if (s->redirect == Redirect::Varalias) { sym = indirect_variable(sym); s = xsymbol(sym); }
  if (s->redirect == Redirect::Plain && s->trap == Trap::None) [[likely]] {
    specpdl.push_back({SpecBinding::Let, s, s->val});
    s->val = val;
    return;
  }
  if (s->redirect == Redirect::Localized) {
    // eval.c specbind: SPECPDL_LET_LOCAL when the current buffer has its own
    // binding (restored in that buffer), else SPECPDL_LET_DEFAULT (the
    // default value is bound, even for automatically-local variables).
    extern bool blv_has_local_binding(Symbol* s);
    extern Value current_buffer_value();
    if (blv_has_local_binding(s)) {
      specpdl.push_back({SpecBinding::LetLocal, s, find_symbol_value(sym), current_buffer_value()});
      set_internal_op(sym, val, 1, Qnil);
    } else {
      // `where' records the buffer for let_shadows_buffer_binding_p.
      specpdl.push_back({SpecBinding::LetDefault, s, default_value(sym), current_buffer_value()});
      set_default_op(sym, val, 1);
    }
    return;
  }
  specpdl.push_back({SpecBinding::Let, s, find_symbol_value(sym)});
  set_internal_op(sym, val, 1, Qnil);
}

// eval.c let_shadows_buffer_binding_p: SYM is let-bound (its default value)
// while the current buffer was current, so setq must not make it local.
bool let_shadows_buffer_binding(Symbol* s) {
  extern Value current_buffer_value();
  Value buf = current_buffer_value();
  for (size_t i = specpdl.size(); i-- > 0;) {
    const SpecBinding& b = specpdl[i];
    if (b.kind == SpecBinding::LetDefault && b.sym == s && b.where == buf) return true;
  }
  return false;
}

Value save_state(int which);              // editor/buffer.cpp
void restore_state(int which, Value st);

void record_unwind(SpecBinding::Kind kind, Value data) { specpdl.push_back({kind, nullptr, data}); }

static void run_unwind(const SpecBinding& b) {
  switch (b.kind) {
    case SpecBinding::UnwindCall: funcall_lisp(b.old, {}); break;
    case SpecBinding::UnwindExcursion: restore_state(0, b.old); break;
    case SpecBinding::UnwindRestriction: restore_state(1, b.old); break;
    case SpecBinding::UnwindBuffer: restore_state(2, b.old); break;
    default: break;
  }
}

void unbind_to(size_t depth) {
  while (specpdl.size() > depth) {
    SpecBinding b = specpdl.back();
    specpdl.pop_back();
    Symbol* s = b.sym;
    if (!s) {
      GcRoot keep(b.old);
      run_unwind(b);
      continue;
    }
    if (s->redirect == Redirect::Plain && s->trap == Trap::None) {
      s->val = b.old;
      continue;
    }
    Value sym = make_symbol_value(s);
    GcRoot keep_old(b.old), keep_where(b.where);
    // Constants can be let-bound by internal code; unbinding restores them.
    Trap t = s->trap;
    if (t == Trap::NoWrite) s->trap = Trap::None;
    try {
      if (b.kind == SpecBinding::LetDefault) {
        set_default_op(sym, b.old, 2);
      } else if (b.kind == SpecBinding::LetLocal) {
        // Restore in the buffer of the binding, only if it still has a
        // local binding there (eval.c do_one_unbind).
        extern bool blv_set_in_buffer(Symbol* s, Value buf, Value v);
        if (s->trap == Trap::Notify) {
          static Value Qunlet_ = intern("unlet");
          extern Value funcall_local_variable_p(Value, Value);
          if (pvecp(b.where, PVec::Buffer) && !nilp(funcall_local_variable_p(sym, b.where)))
            notify_watchers(sym, b.old, Qunlet_, b.where);
        }
        blv_set_in_buffer(s, b.where, b.old);
      } else if (s->redirect == Redirect::Plain) {
        if (s->trap == Trap::Notify) notify_watchers(sym, b.old, intern("unlet"), Qnil);
        s->val = b.old;
      } else {
        set_internal_op(sym, b.old, 2, Qnil);
      }
    } catch (...) {
      s->trap = t;
      throw;
    }
    s->trap = t;
  }
}

Value funcall_local_variable_p(Value sym, Value buf) { return funcall_lisp(Q<"local-variable-p">, {sym, buf}); }

// data.c notify_variable_watchers.
static void notify_watchers(Value sym, Value newval, Value op, Value where) {
  sym = indirect_variable(sym);
  // (setq quit-flag t) is a quit at the next call or loop turn (control.cpp maybe_quit)
  if (sym == Q<"quit-flag">) quit_pending.store(!nilp(newval), std::memory_order_relaxed);
  Value watchers = get(sym, intern("watchers"));
  if (nilp(watchers)) return;
  Symbol* s = xsymbol(sym);
  static Value Qset_default_ = intern("set-default"), Qmakunbound_ = intern("makunbound"), Qset_ = intern("set");
  if (nilp(where) && !(op == Qset_default_) && !(op == Qmakunbound_) && s->redirect == Redirect::Localized) {
    extern bool blv_has_local_binding(Symbol* s);
    extern bool blv_is_auto_local(Symbol* s);
    extern Value current_buffer_value();
    if (blv_has_local_binding(s) || blv_is_auto_local(s)) where = current_buffer_value();
  }
  if (op == Qset_default_) op = Qset_;
  GcRoot k1(newval), k2(where);
  s->trap = Trap::None;   // prevent recursion
  try {
    for (Value l = watchers; consp(l); l = XCDR(l))
      funcall_lisp(XCAR(l), {sym, newval, op, where});
  } catch (...) {
    s->trap = Trap::Notify;
    throw;
  }
  s->trap = Trap::Notify;
}

void defvar_lisp(const char* name, Value init) {
  Value sym = intern(name);
  Symbol* s = xsymbol(sym);
  s->special = true;
  s->val = init;
}
static void defvar_fwd(const char* name, void* p, FwdKind k) {
  Value sym = intern(name);
  Symbol* s = xsymbol(sym);
  s->special = true;
  s->redirect = Redirect::Forwarded;
  s->fwd = p;
  s->fwdkind = k;
}
void defvar_forward(const char* name, Value* storage) { staticpro(storage); defvar_fwd(name, storage, FwdKind::Obj); }
EL_INIT(init_plist_env) { defvar_forward("overriding-plist-environment", &Voverriding_plist_environment); }
void defvar_int(const char* name, int64_t* storage) { defvar_fwd(name, storage, FwdKind::Int); }
void defvar_bool(const char* name, bool* storage) { defvar_fwd(name, storage, FwdKind::Bool); }

// ---------------------------------------------------------------- functions
Value indirect_function(Value f) {
  {
    extern bool symbols_with_pos_enabled_flag;
    extern bool symbol_with_pos_p(Value);
    if (symbols_with_pos_enabled_flag && !symbolp(f) && symbol_with_pos_p(f)) [[unlikely]] f = bare_symbol_or_signal(f);
  }
  for (int guard = 0; symbolp(f) && !nilp(f); ++guard) {
    if (guard > 100) xsignal1(Qcyclic_function_indirection, f);
    f = xsymbol(f)->function;
  }
  return f;
}

Value call_subr(Subr* s, Value* args, int64_t n) {
  if (n < s->min_args || (s->max_args >= 0 && n > s->max_args)) [[unlikely]]
    xsignal2(Qwrong_number_of_arguments, make_vec_value(s), make_fixnum(n));
  if (s->max_args == UNEVALLED) xsignal1(Qinvalid_function, make_vec_value(s));
  // eval.c: every call of a primitive through funcall/eval is recorded in
  // the backtrace (record_in_backtrace), like Lisp function calls.
  if (s->max_args == MANY || n == s->max_args) {
    SubrFrame fr(make_vec_value(s), args, n);
    c_barrier += s->barrier;
    Value r = s->fn(args, n);
    c_barrier -= s->barrier;
    return r;
  }
  Value buf[8];
  for (int64_t i = 0; i < n; ++i) buf[i] = args[i];
  for (int64_t i = n; i < s->max_args; ++i) buf[i] = Qnil;
  SubrFrame fr(make_vec_value(s), args, n);
  c_barrier += s->barrier;
  Value r = s->fn(buf, n);
  c_barrier -= s->barrier;
  return r;
}

static Value lambda_list_to_closure(Value fn) {
  // (lambda ARGS . BODY) as a function: dynamic binding, or (closure ENV ARGS . BODY).
  if (XCAR(fn) == Qlambda) {
    Value rest = cdr(fn);
    Value body = cdr(rest);
    Value doc = Qnil;
    if (consp(body) && stringp(XCAR(body)) && !nilp(XCDR(body))) { doc = XCAR(body); body = XCDR(body); }
    return make_interpreted_closure(car(rest), body, Qnil, doc, Qnil);
  }
  Value rest = cdr(fn);
  if (!consp(rest) || !consp(XCDR(rest))) xsignal1(Qinvalid_function, fn);
  Value env = car(rest);
  Value args = car(cdr(rest));
  Value body = cdr(cdr(rest));
  if (nilp(env)) env = list1(Qt);
  return make_interpreted_closure(args, body, env, Qnil, Qnil);
}

Value funcall(Value fn, Value* args, int64_t n) {
  // C++ calling Lisp: whatever called has frames of its own (runtime.hpp, jumps)
  Barrier from_cxx;
  return funcall_raw(fn, args, n);
}

Value funcall_raw(Value fn, Value* args, int64_t n) {
  Value orig = fn;
  for (int guard = 0;; ++guard) {
    if (veclikep(fn)) {
      VecLike* v = xvec(fn);
      if (v->type == PVec::Closure) return call_closure(fn, args, n);
      if (v->type == PVec::Subr) return call_subr(static_cast<Subr*>(v), args, n);
      {
        // eval.c funcall_general: SYMBOLP is true of a symbol with position
        // when symbols-with-pos-enabled.
        extern bool symbols_with_pos_enabled_flag;
        extern bool symbol_with_pos_p(Value);
        if (symbols_with_pos_enabled_flag && symbol_with_pos_p(fn)) {
          fn = bare_symbol_or_signal(fn);
          continue;
        }
      }
      xsignal1(Qinvalid_function, orig);
    }
    if (symbolp(fn)) {
      if (nilp(fn)) xsignal1(Qvoid_function, orig);
      Value f = xsymbol(fn)->function;
      if (nilp(f)) xsignal1(Qvoid_function, fn);
      if (guard > 100) xsignal1(Qcyclic_function_indirection, orig);
      if (consp(f) && XCAR(f) == Qautoload) {
        Barrier loading;
        funcall_lisp(intern("autoload-do-load"), {f, fn});
        f = xsymbol(fn)->function;
        if (consp(f) && XCAR(f) == Qautoload) xsignal1(Qvoid_function, fn);
      }
      fn = f;
      continue;
    }
    if (consp(fn)) {
      Value h = XCAR(fn);
      if (h == Qlambda || h == Qclosure) {
        Value c = lambda_list_to_closure(fn);
        GcRoot keep(c);
        Barrier catches;   // (the arity error below is caught as C++)
        try {
          return call_closure(c, args, n);
        } catch (LispSignal& e) {
          // Report the original list as the function in arity errors.
          if (e.sym == Qwrong_number_of_arguments && consp(e.data) && XCAR(e.data) == c)
            xsignal2(Qwrong_number_of_arguments, fn, make_fixnum(n));
          throw;
        }
      }
    }
    xsignal1(Qinvalid_function, orig);
  }
}

Value funcall_lisp(Value fn, std::initializer_list<Value> args) {
  Value buf[16];
  int64_t n = 0;
  for (Value a : args) buf[n++] = a;
  return funcall(fn, buf, n);
}

Value apply_lisp(Value fn, Value arglist) {
  int64_t n = list_length(arglist);
  Value* base = vm_sp;
  vm_reserve(size_t(n));
  int64_t i = 0;
  for (Value l = arglist; consp(l); l = XCDR(l)) base[i++] = XCAR(l);
  vm_sp = base + n;
  Value r = funcall(fn, base, n);
  vm_sp = base;
  return r;
}

Value eval_form(Value form, Value lexical) { return compile_and_eval(form, lexical); }

Value macroexpand(Value form, Value env) {
  for (;;) {
    if (!consp(form)) return form;
    Value head = XCAR(form);
    if (!symbolp(head)) return form;
    Value def = Qnil;
    // Look in ENV first; an entry (SYM) means "not a macro here".
    Value hit = Qnil;
    for (Value l = env; consp(l); l = XCDR(l))
      if (consp(XCAR(l)) && XCAR(XCAR(l)) == head) { hit = XCAR(l); break; }
    if (!nilp(hit)) {
      if (nilp(XCDR(hit))) return form;
      def = XCDR(hit);
    } else {
      Value sym = head;
      for (int guard = 0;; ++guard) {
        def = xsymbol(sym)->function;
        if (!symbolp(def) || nilp(def) || guard > 100) break;
        // Aliases may be shadowed in ENV.
        Value h2 = Qnil;
        for (Value l = env; consp(l); l = XCDR(l))
          if (consp(XCAR(l)) && XCAR(XCAR(l)) == def) { h2 = XCAR(l); break; }
        if (!nilp(h2)) { def = nilp(XCDR(h2)) ? Qnil : cons(Qmacro, XCDR(h2)); break; }
        sym = def;
      }
      if (consp(def) && XCAR(def) == Qautoload) {
        Value kind = maybe_bare_symbol(car(cdr(cdr(cdr(cdr(def))))));
        if (!(kind == Qmacro || kind == Qt)) return form;
        funcall_lisp(intern("autoload-do-load"), {def, head, Qmacro});
        continue;
      }
      if (!consp(def) || !(XCAR(def) == Qmacro)) return form;
      def = XCDR(def);
    }
    Value expanded = apply_lisp(def, XCDR(form));
    if (expanded == form) return form;
    form = expanded;
  }
}

// ---------------------------------------------------------------- misc helpers
int64_t list_length(Value l) {
  int64_t n = 0;
  Value slow = l;
  while (consp(l)) {
    ++n;
    l = XCDR(l);
    if ((n & 1) == 0) {
      slow = XCDR(slow);
      if (slow == l && consp(l)) xsignal1(Qcircular_list, l);
    }
  }
  if (!nilp(l)) wrong_type(Qlistp, l);
  return n;
}

Value nreverse_list(Value l) {
  Value prev = Qnil;
  while (consp(l)) {
    Value next = XCDR(l);
    xcons(l)->cdr = prev;
    prev = l;
    l = next;
  }
  return prev;
}

void init_runtime() {
  size_t bytes = VM_STACK_SLOTS * sizeof(Value);
  void* mem = mmap(nullptr, bytes, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE, -1, 0);
  if (mem == MAP_FAILED) { perror("mmap"); std::abort(); }
  vm_stack_base = static_cast<Value*>(mem);
  vm_sp = vm_stack_base;
  vm_stack_end = vm_stack_base + VM_STACK_SLOTS;
  constexpr size_t BT_FRAMES = size_t(1) << 22;
  void* bt = mmap(nullptr, BT_FRAMES * sizeof(BtFrame), PROT_READ | PROT_WRITE,
                  MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE, -1, 0);
  if (bt == MAP_FAILED) { perror("mmap"); std::abort(); }
  bt_base = bt_top = static_cast<BtFrame*>(bt);
  bt_end = bt_base + BT_FRAMES;
  specpdl.reserve(4096);
  handlers.reserve(1024);
}

}  // namespace el
