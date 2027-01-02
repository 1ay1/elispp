// runtime/control.cpp — registries and Lisp-visible control primitives.
#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <string_view>
#include <unordered_map>
#include "compiler/compiler.hpp"
#include "prims/defun.hpp"

namespace el {

std::atomic<bool> quit_pending{false};
void maybe_quit() {
  if (!quit_pending.load(std::memory_order_relaxed)) return;
  Value inhibit = find_symbol_value(Q<"inhibit-quit">);
  if (!nilp(inhibit) && inhibit != Qunbound) return;   // it waits, as in Emacs, until quitting is allowed again
  quit_pending.store(false, std::memory_order_relaxed);
  set_internal(Q<"quit-flag">, Qnil);
  xsignal0(Q<"quit">);
}


void load_file_for_autoload(Value file);   // io/load.cpp

// ------------------------------------------------------------ registries
static InitReg* init_head = nullptr;
InitReg::InitReg(void (*f)(), int prio) : fn(f), priority(prio), next(init_head) { init_head = this; }

void run_initializers() {
  std::vector<InitReg*> all;
  for (InitReg* r = init_head; r; r = r->next) all.push_back(r);
  std::stable_sort(all.begin(), all.end(), [](InitReg* a, InitReg* b) { return a->priority < b->priority; });
  for (InitReg* r : all) r->fn();
}

static std::unordered_map<std::string_view, Value>& subr_registry() {
  static std::unordered_map<std::string_view, Value> m;
  return m;
}

Value register_subr(const char* name, SubrFn fn, int16_t min_args, int16_t max_args) {
  Subr* s = static_cast<Subr*>(gc_alloc(sizeof(Subr)));
  s->type = PVec::Subr;
  s->size = 0;
  s->fn = fn;
  s->name = name;
  s->min_args = min_args;
  s->max_args = max_args;
  s->barrier = 1;
  Value sym = intern(name);
  s->sym = sym;
  Value v = make_vec_value(s);
  xsymbol(sym)->function = v;
  subr_registry()[name] = v;   // subrs are never freed (static allocation in Emacs)
  return v;
}

// The primitive NAME as defined in C, regardless of the symbol's current
// function (advice, redefinition): what C code calls as Fxxx.
Value primitive_function(std::string_view name) {
  auto it = subr_registry().find(name);
  return it == subr_registry().end() ? intern(name) : it->second;
}

void defalias_internal(const char* alias, const char* target) { xsymbol(intern(alias))->function = intern(target); }

void detail::match_failure(Value v) { xsignal1(Qwrong_type_argument, v); }

// ------------------------------------------------------------ errors
void define_error(Value sym, const char* msg, std::initializer_list<Value> parents) {
  Value conds = list1(sym);
  Value tail = conds;
  for (Value p : parents) {
    for (Value l = get(p, Qerror_conditions); consp(l); l = XCDR(l)) {
      if (!nilp(memq_value(XCAR(l), conds))) continue;
      Value cell = list1(XCAR(l));
      xcons(tail)->cdr = cell;
      tail = cell;
    }
  }
  put(sym, Qerror_conditions, conds);
  put(sym, Qerror_message, make_string_auto(msg));
}

static void define_errors() {
  put(Qerror, Qerror_conditions, list1(Qerror));
  put(Qerror, Qerror_message, make_string_auto("error"));
  put(Qquit, Qerror_conditions, list1(Qquit));
  put(Qquit, Qerror_message, make_string_auto("Quit"));
  put(Q<"minibuffer-quit">, Qerror_conditions, list2(Q<"minibuffer-quit">, Qquit));
  put(Q<"minibuffer-quit">, Qerror_message, make_string_auto("Quit"));
  Value E = Qerror;
  define_error(Quser_error, "", {E});
  define_error(Qwrong_length_argument, "Wrong length argument", {E});
  define_error(Qwrong_type_argument, "Wrong type argument", {E});
  define_error(Qargs_out_of_range, "Args out of range", {E});
  define_error(Qvoid_function, "Symbol’s function definition is void", {E});
  define_error(Qcyclic_function_indirection, "Symbol’s chain of function indirections contains a loop", {E});
  define_error(Qcyclic_variable_indirection, "Symbol’s chain of variable indirections contains a loop", {E});
  define_error(Qcircular_list, "List contains a loop", {E});
  define_error(Q<"type-mismatch">, "Types do not match", {E});
  define_error(Qvoid_variable, "Symbol’s value as variable is void", {E});
  define_error(Qsetting_constant, "Attempt to set a constant symbol", {E});
  define_error(Q<"trapping-constant">, "Attempt to trap writes to a constant symbol", {E});
  define_error(Qinvalid_read_syntax, "Invalid read syntax", {E});
  define_error(Qinvalid_function, "Invalid function", {E});
  define_error(Qwrong_number_of_arguments, "Wrong number of arguments", {E});
  define_error(Qno_catch, "No catch for tag", {E});
  define_error(Qend_of_file, "End of file during parsing", {E});
  define_error(Qarith_error, "Arithmetic error", {E});
  define_error(Q<"beginning-of-buffer">, "Beginning of buffer", {E});
  define_error(Q<"end-of-buffer">, "End of buffer", {E});
  define_error(Q<"buffer-read-only">, "Buffer is read-only", {E});
  define_error(Q<"text-read-only">, "Text is read-only", {Q<"buffer-read-only">});
  define_error(Q<"inhibited-interaction">, "User interaction while inhibited", {E});
  define_error(Qinvalid_regexp, "Invalid regexp", {E});
  define_error(Q<"search-failed">, "Search failed", {E});
  define_error(Q<"mark-inactive">, "The mark is not active now", {E});
  define_error(Q<"scan-error">, "Scan error", {E});
  define_error(Q<"recursion-error">, "Excessive recursive calling error", {E});
  define_error(Qexcessive_lisp_nesting, "Lisp nesting exceeds ‘max-lisp-eval-depth’", {Q<"recursion-error">});
  define_error(Qexcessive_variable_binding, "Variable binding depth exceeds max-specpdl-size",
               {Q<"recursion-error">});
  define_error(Qrange_error, "Arithmetic range error", {Qarith_error});
  define_error(Qdomain_error, "Arithmetic domain error", {Qarith_error});
  define_error(Q<"singularity-error">, "Arithmetic singularity error", {Qdomain_error});
  define_error(Qoverflow_error, "Arithmetic overflow error", {Qrange_error});
  define_error(Q<"underflow-error">, "Arithmetic underflow error", {Qrange_error});
  define_error(Qfile_error, "File error", {E});
  define_error(Qfile_missing, "File is missing", {Qfile_error});
  define_error(Q<"file-already-exists">, "File already exists", {Qfile_error});
  define_error(Q<"file-date-error">, "Cannot set file date", {Qfile_error});
  define_error(Q<"permission-denied">, "Cannot access file or directory", {Qfile_error});
  define_error(Q<"file-notify-error">, "File notification error", {Qfile_error});
  define_error(Q<"remote-file-error">, "Remote file error", {Qfile_error});
  define_error(Q<"coding-system-error">, "Invalid coding system", {E});
  define_error(Q<"json-error">, "generic json error", {E});
  define_error(Q<"json-parse-error">, "could not parse JSON stream", {Q<"json-error">});
  define_error(Q<"json-end-of-file">, "end of JSON stream", {Q<"json-parse-error">});
  define_error(Q<"json-trailing-content">, "trailing content after JSON stream", {Q<"json-parse-error">});
  define_error(Q<"json-object-too-deep">, "object cyclic or Lisp evaluation too deep", {Q<"json-error">});
  define_error(Q<"json-unavailable">, "JSON support unavailable", {E});
  define_error(Q<"json-utf8-decode-error">, "invalid utf-8 encoding", {Q<"json-error">});
  define_error(Q<"json-invalid-surrogate-error">, "invalid surrogate pair", {Q<"json-error">});
  define_error(Q<"json-number-out-of-range">, "number out of range", {Q<"json-error">});
  define_error(Q<"json-escape-sequence-error">, "invalid escape sequence", {Q<"json-parse-error">});
}

// ------------------------------------------------------------ helpers
static Value arity_of_arglist(Value args) {
  int64_t req = 0, opt = 0;
  int state = 0;
  for (Value l = args; consp(l); l = XCDR(l)) {
    Value a = XCAR(l);
    if (a == Qand_optional) { state = 1; continue; }
    if (a == Qand_rest) return cons(make_fixnum(req), Q<"many">);
    if (state == 0) ++req;
    else ++opt;
  }
  return cons(make_fixnum(req), make_fixnum(req + opt));
}

static Value func_arity(Value f) {
  Value orig = f;
  f = indirect_function(f);
  if (nilp(f)) xsignal1(Qvoid_function, orig);
  if (subrp(f)) {
    Subr* s = xsubr(f);
    Value mx = s->max_args == MANY ? Q<"many"> : s->max_args == UNEVALLED ? Q<"unevalled"> : make_fixnum(s->max_args);
    return cons(make_fixnum(s->min_args), mx);
  }
  if (closurep(f)) {
    Value a = xclosure(f)->slots()[CLOSURE_ARGLIST];
    if (fixnump(a)) {
      int64_t d = xfixnum(a);
      int64_t mn = d & 127, mx = (d >> 8) & 127;
      if (d & 128) return cons(make_fixnum(mn), Q<"many">);
      return cons(make_fixnum(mn), make_fixnum(mx));
    }
    return arity_of_arglist(a);
  }
  if (consp(f)) {
    if (XCAR(f) == Qmacro) return func_arity(XCDR(f));
    if (XCAR(f) == Qlambda) return arity_of_arglist(car(XCDR(f)));
    if (XCAR(f) == Qclosure) return arity_of_arglist(car(cdr(XCDR(f))));
    if (XCAR(f) == Qautoload) {
      funcall_lisp(Q<"autoload-do-load">, {f, orig});
      return func_arity(orig);
    }
  }
  xsignal1(Qinvalid_function, orig);
}

extern bool symbols_with_pos_enabled_flag;
bool symbols_with_pos_eq(Value a, Value b);
bool symbol_with_pos_p(Value v);
static bool functionp(Value f) {
  if (symbols_with_pos_enabled_flag && symbol_with_pos_p(f)) [[unlikely]] f = bare_symbol_or_signal(f);
  if (symbolp(f) && !nilp(f)) {
    f = indirect_function(f);
    if (consp(f) && XCAR(f) == Qautoload) {
      Value kind = car(cdr(cdr(cdr(cdr(f)))));
      return nilp(kind);
    }
  }
  if (subrp(f)) return xsubr(f)->max_args != UNEVALLED;
  if (closurep(f)) return true;
  if (consp(f)) {
    Value h = XCAR(f);
    if (h == Qlambda || h == Qclosure) return true;
    // eval.c FUNCTIONP uses EQ, which sees through positions when enabled.
    return symbols_with_pos_enabled_flag && (symbols_with_pos_eq(h, Qlambda) || symbols_with_pos_eq(h, Qclosure));
  }
  return false;
}

Value subr_interactive_form(Value f);   // runtime/subr_interactive.cpp

// lisp.h VALID_DOCSTRING_P
static bool valid_docstring_p(Value doc) {
  return fixnump(doc) || stringp(doc) || (consp(doc) && stringp(XCAR(doc)) && fixnump(XCDR(doc)));
}
// An invalid "docstring" in a closure is a sign that it is an OClosure.
static bool oclosure_p(Value fun) {
  if (!closurep(fun)) return false;
  Closure* c = xclosure(fun);
  if (c->size > CLOSURE_INTERACTIVE || c->size <= CLOSURE_DOC_STRING) return false;
  Value doc = c->slots()[CLOSURE_DOC_STRING];
  return !(nilp(doc) || valid_docstring_p(doc));
}

// data.c Finteractive_form
Value interactive_form(Value cmd) {
  Value fun = indirect_function(cmd);
  if (nilp(fun)) return Qnil;
  // An `interactive-form' property wins, as for function-documentation.
  fun = cmd;
  while (symbolp(fun) && !nilp(fun)) {
    Value tmp = get(fun, Q<"interactive-form">);
    if (!nilp(tmp)) return tmp;
    fun = xsymbol(fun)->function;
  }
  bool genfun = false;
  if (subrp(fun)) {
    Value form = subr_interactive_form(fun);
    if (!nilp(form)) return form;
  } else if (closurep(fun)) {
    Closure* c = xclosure(fun);
    if (c->size > CLOSURE_INTERACTIVE) {
      Value spec = c->slots()[CLOSURE_INTERACTIVE];
      if (vectorp(spec)) spec = xvector(spec)->items()[0];
      return list2(Qinteractive, spec);
    }
    genfun = oclosure_p(fun);
  } else if (consp(fun) && XCAR(fun) == Qautoload) {
    return interactive_form(funcall_lisp(Q<"autoload-do-load">, {fun, cmd, Qnil}));
  } else if (consp(fun)) {
    Value funcar = XCAR(fun);
    if (funcar == Qlambda) {
      Value form = cdr(XCDR(fun));
      Value spec = funcall_lisp(Q<"assq">, {Qinteractive, form});
      if (nilp(cdr(cdr(spec)))) return spec;
      return list2(Qinteractive, car(cdr(spec)));
    }
  }
  if (genfun && !nilp(xsymbol(Q<"oclosure-interactive-form">)->function))
    return funcall_lisp(Q<"oclosure-interactive-form">, {fun});
  return Qnil;
}

// data.c Fcommand_modes
static Value command_modes(Value cmd) {
  if (nilp(indirect_function(cmd))) return Qnil;
  Value fun = cmd;
  while (symbolp(fun) && !nilp(fun)) {
    const Value modes = get(fun, Q<"command-modes">);
    if (!nilp(modes)) return modes;
    fun = xsymbol(fun)->function;
  }
  if (closurep(fun)) {
    Closure* c = xclosure(fun);
    if (c->size <= CLOSURE_INTERACTIVE) return Qnil;
    const Value form = c->slots()[CLOSURE_INTERACTIVE];
    return vectorp(form) && xvector(form)->size > 1 ? xvector(form)->items()[1] : Qnil;   // (no vector: no modes)
  }
  if (!consp(fun)) return Qnil;
  if (XCAR(fun) == Qlambda) return cdr(cdr(funcall_lisp(Q<"assq">, {Qinteractive, cdr(XCDR(fun))})));
  if (XCAR(fun) == Qautoload) {
    const Value modes = car(cdr(cdr(cdr(fun))));
    return consp(modes) ? modes : Qnil;
  }
  return Qnil;
}

// eval.c Fcommandp
static bool commandp(Value function, bool for_call_interactively) {
  Value fun = indirect_function(function);
  if (nilp(fun)) return false;
  bool genfun = false;
  if (subrp(fun)) {
    if (!nilp(subr_interactive_form(fun))) return true;
  } else if (closurep(fun)) {
    if (xclosure(fun)->size > CLOSURE_INTERACTIVE) return true;
    genfun = oclosure_p(fun);
  } else if (stringp(fun) || vectorp(fun)) {
    return !for_call_interactively;   // keyboard macros
  } else if (!consp(fun)) {
    return false;
  } else {
    Value funcar = XCAR(fun);
    if (funcar == Qautoload) {
      if (!nilp(car(cdr(cdr(XCDR(fun)))))) return true;
    } else {
      Value body = consp(XCDR(fun)) ? XCDR(XCDR(fun)) : Qnil;
      if (!(funcar == Qlambda)) return false;
      return !nilp(funcall_lisp(Q<"assq">, {Qinteractive, body}));
    }
  }
  fun = function;
  while (symbolp(fun) && !nilp(fun)) {
    if (!nilp(get(fun, Q<"interactive-form">))) error("Found an 'interactive-form' property!");
    fun = xsymbol(fun)->function;
  }
  if (genfun) return !nilp(funcall_lisp(Q<"interactive-form">, {fun}));
  return false;
}

static Value run_hook(Value hook, Value* args, int64_t n, int mode, Value wrap = Qnil) {
  // mode 0: run all; 1: until success; 2: until failure. With WRAP,
  // each FN is run as (WRAP FN ARGS...) until one returns non-nil.
  Value val = find_symbol_value(hook);
  if (val == Qunbound || nilp(val)) return mode == 2 ? Qt : Qnil;
  auto call = [&](Value fn) -> Value {
    Value* base = vm_sp;
    int64_t w = nilp(wrap) ? 0 : 1;
    vm_reserve(size_t(n + w));
    if (w) base[0] = fn;
    for (int64_t i = 0; i < n; ++i) base[i + w] = args[i];
    vm_sp = base + n + w;
    Value r = funcall(w ? wrap : fn, base, n + w);
    vm_sp = base;
    return r;
  };
  if (functionp(val) || (consp(val) && XCAR(val) == Qlambda)) {
    Value r = call(val);
    return mode == 2 ? boolv(!nilp(r)) : (mode == 1 ? r : Qnil);
  }
  GcRoot keep(val);
  for (Value l = val; consp(l); l = XCDR(l)) {
    Value fn = XCAR(l);
    if (fn == Qt) {
      Value g = default_value(hook);
      if (g == Qunbound) continue;
      if (functionp(g)) g = list1(g);
      for (Value gl = g; consp(gl); gl = XCDR(gl)) {
        if (XCAR(gl) == Qt) continue;
        Value r = call(XCAR(gl));
        if (mode == 1 && !nilp(r)) return r;
        if (mode == 2 && nilp(r)) return Qnil;
      }
      continue;
    }
    Value r = call(fn);
    if (mode == 1 && !nilp(r)) return r;
    if (mode == 2 && nilp(r)) return Qnil;
  }
  return mode == 2 ? Qt : Qnil;
}

// data.c add_to_function_history: remember OLDDEF under the file now
// being loaded so unload-feature can restore it.
static void add_to_function_history(Value symbol, Value olddef) {
  Value past = get(symbol, Q<"function-history">);
  GcRoot kp(past);
  Value file = Qnil;
  for (Value t = find_symbol_value(Qcurrent_load_list); consp(t); t = XCDR(t))
    if (nilp(XCDR(t)) && stringp(XCAR(t))) file = XCAR(t);
  Value tem = funcall_lisp(Q<"plist-member">, {past, file, Qequal});
  if (!nilp(tem)) {
    // New def from a file used before: drop that file's previous record.
    if (tem == past) return;
    int64_t tempos = list_length(past) - list_length(tem);
    Value prev = funcall_lisp(Q<"nthcdr">, {make_fixnum(tempos - 2), past});
    xcons(prev)->cdr = XCDR(tem);
  }
  put(symbol, Q<"function-history">, cons(file, cons(olddef, past)));
}

Value Fdefalias_value(Value sym, Value def, Value doc) {
  check_symbol(sym);
  GcRoot kd(def);
  // Record in load-history (lisp.h LOADHIST_ATTACH).
  Value cll = find_symbol_value(Qcurrent_load_list);
  if (!(cll == Qunbound)) set_internal(Qcurrent_load_list, cons(cons(Q<"defun">, sym), cll));
  if (Value olddef = xsymbol(sym)->function; !nilp(olddef)) {
    extern Value Vautoload_queue;
    if (!nilp(Vautoload_queue)) Vautoload_queue = cons(sym, Vautoload_queue);
    add_to_function_history(sym, olddef);
  }
  Value hook = get(sym, Qdefalias_fset_function);
  if (!nilp(hook)) funcall_lisp(hook, {sym, def});
  else {
    for (Value f = def; symbolp(f) && !nilp(f); f = xsymbol(f)->function)
      if (f == sym) xsignal1(Qcyclic_function_indirection, sym);
    xsymbol(sym)->function = def;
    extern void function_cell_set(Value);   // runtime/obarray.cpp
    function_cell_set(sym);
  }
  if (!nilp(doc)) put(sym, Qfunction_documentation, doc);
  return sym;
}

// Special forms: registered as UNEVALLED subrs for introspection. Calling
// one through `funcall`/`apply` is an error; eval reaches them via the compiler.
static Value special_form_trampoline(Value* args, int64_t n) { xsignal1(Qinvalid_function, Qnil); }

// ------------------------------------------------------------ backtrace introspection
// Per-frame debug-on-exit marks (compared by identity, never dereferenced).
static std::vector<Value> debug_on_exit;

// Index of the innermost frame to report, or -1 if BASE is not on the stack.
static int64_t backtrace_start(Value base) {
  int64_t i = int64_t(backtrace_depth()) - 1;
  if (nilp(base)) return i;
  Value b = indirect_function(base);
  for (; i >= 0; --i) {
    Value f = bt_base[i].fn;
    if (f == base || f == b || indirect_function(f) == b) return i;
  }
  return -1;
}

// Frames hold the callee object; Emacs reports the symbol it was called by.
Value backtrace_frame_function(Value fnv) {
  extern Value function_owner(Value);
  if (closurep(fnv)) {
    Value owner = function_owner(fnv);
    if (symbolp(owner) && !nilp(owner) && indirect_function(owner) == fnv) return owner;
  } else if (subrp(fnv)) {
    Value s = intern(xsubr(fnv)->name);
    if (indirect_function(s) == fnv) return s;
  }
  return fnv;
}

// eval.c backtrace_frame_apply: (FUNCTION EVALD FUNC ARGS FLAGS).
static Value backtrace_frame_apply(Value function, size_t i) {
  BtFrame fr = bt_base[i];
  // nargs == -1: a special form's frame, (EVALD=nil FUNC UNEVALUATED-ARGS).
  if (fr.nargs < 0) return funcall_lisp(function, {Qnil, fr.fn, *fr.args, Qnil});
  Value args = Qnil;
  for (int64_t k = fr.nargs - 1; k >= 0; --k) args = cons(fr.args[k], args);
  GcRoot ka(args);
  Value fnv = backtrace_frame_function(fr.fn);
  Value flags = i < debug_on_exit.size() && debug_on_exit[i] == fr.fn && !nilp(fr.fn)
                    ? list2(Q<":debug-on-exit">, Qt) : Qnil;
  return funcall_lisp(function, {Qt, fnv, args, flags});
}

EL_INIT_PRIO(init_control, 20) {
  define_errors();
  static const std::pair<const char*, int> special_forms[] = {
      {"and", 0}, {"catch", 1}, {"cond", 0}, {"condition-case", 2}, {"defconst", 2}, {"defvar", 1},
      {"function", 1}, {"if", 2}, {"inline", 0}, {"interactive", 0}, {"let", 1}, {"let*", 1}, {"or", 0},
      {"prog1", 1}, {"progn", 0}, {"quote", 1}, {"save-current-buffer", 0}, {"save-excursion", 0},
      {"save-restriction", 0}, {"setq", 0}, {"unwind-protect", 1}, {"while", 1}};
  for (auto& [sf, min] : special_forms) register_subr(sf, special_form_trampoline, int16_t(min), UNEVALLED);

  defvar_int("max-lisp-eval-depth", &max_lisp_eval_depth);
  defvar_lisp("max-specpdl-size", make_fixnum(2500));
  defvar_lisp("debug-on-error", Qnil);
  defvar_lisp("debug-on-signal", Qnil);
  defvar_lisp("debug-on-quit", Qnil);
  defvar_lisp("debug-ignored-errors", Qnil);
  defvar_lisp("debugger", Q<"debug">);
  defvar_lisp("debugger-may-continue", Qt);
  defvar_lisp("debugger-stack-frame-as-list", Qnil);
  defvar_lisp("inhibit-debugger", Qnil);
  defvar_lisp("signal-hook-function", Qnil);
  defvar_lisp("quit-flag", Qnil);
  xsymbol(Q<"quit-flag">)->trap = Trap::Notify;   // setting it is seen at once (eval.cpp notify_watchers)
  defvar_lisp("inhibit-quit", Qnil);
  defvar_lisp("throw-on-input", Qnil);
  defvar_lisp("lexical-binding", Qnil);
  defvar_lisp("internal-make-interpreted-closure-function", Qnil);
  defvar_lisp("macroexp--dynvars", Qnil);
  defvar_lisp("internal-interpreter-environment", Qnil);
  defvar_lisp("load-history", Qnil);
  defvar_lisp("current-load-list", Qnil);
  defvar_lisp("macroexpand-all-environment", Qnil);
  defvar_lisp("backtrace-on-error-noninteractive", Qt);
  defvar_lisp("backtrace-on-redisplay-error", Qnil);
  defvar_lisp("debug-early--handler", Qnil);

  // Emacs 31: (signal ERROR-OBJECT) re-signals an error object (DATA optional).
  DEFUN("signal", (Value sym, Opt<Value> data) -> Value {
    if (!data && consp(sym)) xsignal_lisp(Qnil, sym);
    xsignal_lisp(sym, data.value_or(Qnil));
  });
  DEFUN("throw", (Value tag, Value v) -> Value { lisp_throw_lisp(tag, v); });
  // (nothing in these two's frames: a jump may pass them; runtime.hpp, jumps)
  xsubr(xsymbol(Q<"signal">)->function)->barrier = 0;
  xsubr(xsymbol(Q<"throw">)->function)->barrier = 0;
  DEFUN("funcall", (Value fn, Rest r) -> Value { return funcall_raw(fn, r.p, r.n); });
  DEFUN("apply", (Value fn, Rest r) -> Value {
    if (r.n == 0) {
      // (apply '(f . args))
      return apply_lisp(car(fn), cdr(fn));
    }
    Value last = r[r.n - 1];
    int64_t nl = list_length(last);
    int64_t total = r.n - 1 + nl;
    Value* base = vm_sp;
    vm_reserve(size_t(total));
    for (int64_t i = 0; i < r.n - 1; ++i) base[i] = r[i];
    int64_t k = r.n - 1;
    for (Value l = last; consp(l); l = XCDR(l)) base[k++] = XCAR(l);
    vm_sp = base + total;
    Value res = funcall_raw(fn, base, total);
    vm_sp = base;
    return res;
  });
  xsubr(xsymbol(Q<"funcall">)->function)->barrier = 0;
  xsubr(xsymbol(Q<"apply">)->function)->barrier = 0;
  // eval.c Feval binds Vinternal_interpreter_environment: (defvar X) forms
  // evaluated inside stay local to this `eval'.
  DEFUN("eval", (Value form, Opt<Value> lex) -> Value {
    extern Value Vtoplevel_specials;
    Value saved = Vtoplevel_specials;
    GcRoot keep(saved);
    // A lexical ENV (an alist or t) starts without file-level declarations;
    // a dynamic eval doesn't use them anyway.
    Vtoplevel_specials = Qnil;
    struct Restore { Value& v; Value old; ~Restore() { v = old; } } restore{Vtoplevel_specials, saved};
    return eval_form(form, lex.value_or(Qnil));
  });
  DEFUN("macroexpand", (Value form, Opt<Value> env) -> Value { return macroexpand(form, env.value_or(Qnil)); });
  DEFUN("functionp", (Value f) -> bool { return functionp(f); });
  DEFUN("func-arity", (Value f) -> Value { return func_arity(f); });
  DEFUN("interactive-form", (Value f) -> Value { return interactive_form(f); });
  DEFUN("command-modes", (Value cmd) -> Value { return command_modes(cmd); });
  DEFUN("commandp", (Value f, Opt<Value> forcall) -> bool { return commandp(f, !nilp(forcall.value_or(Qnil))); });
  DEFUN("make-interpreted-closure", (Value args, Value body, Value env, Opt<Value> doc, Opt<Value> iform) -> Value {
    Value spec = Qnil;
    if (iform) spec = *iform;
    Value c = make_interpreted_closure(args, body, env, doc.value_or(Qnil), Qnil);
    if (iform) {
      Value c2 = make_closure(6, 0);
      Value* s = xclosure(c2)->slots();
      for (int i = 0; i < 3; ++i) s[i] = xclosure(c)->slots()[i];
      s[4] = doc.value_or(Qnil);
      Value sp = cdr(spec);
      s[5] = nilp(cdr(sp)) ? car(sp) : spec;
      return c2;
    }
    return c;
  });
  DEFUN("make-byte-code", (Value args, Value code, Value consts, Value depth, Rest more) -> Value {
    Value c = make_closure(4 + more.n, 0);
    Value* s = xclosure(c)->slots();
    s[0] = args; s[1] = code; s[2] = consts; s[3] = depth;
    for (int64_t i = 0; i < more.n; ++i) s[4 + i] = more[i];
    return c;
  });
  DEFUN("handler-bind-1", (Value bodyfun, Rest r) -> Value {
    HandlerState st;
    handlers.push_back({Handler::HandlerBind, Qnil, Qnil});   // group sentinel; never matches
    for (int64_t i = r.n - 2; i >= 0; i -= 2)
      handlers.push_back({Handler::HandlerBind, r[i], r[i + 1]});
    Value v = funcall(bodyfun, nullptr, 0);
    handlers.resize(st.hand);
    return v;
  });
  DEFUN("run-hooks", (Rest r) -> Value {
    for (Value h : r) run_hook(h, nullptr, 0, 0);
    return Qnil;
  });
  DEFUN("run-hook-with-args", (Value h, Rest r) -> Value { return run_hook(h, r.p, r.n, 0); });
  DEFUN("run-hook-with-args-until-success", (Value h, Rest r) -> Value { return run_hook(h, r.p, r.n, 1); });
  DEFUN("run-hook-with-args-until-failure", (Value h, Rest r) -> Value { return run_hook(h, r.p, r.n, 2); });
  DEFUN("run-hook-wrapped", (Value h, Value wrap, Rest r) -> Value {
    GcRoot keep(wrap);
    return run_hook(h, r.p, r.n, 1, wrap);
  });
  DEFUN("autoload", (Sym fn, Value file, Opt<Value> doc, Opt<Value> inter, Opt<Value> type) -> Value {
    Value cur = fn->function;
    check_string(file);
    if (!nilp(cur) && !(consp(cur) && XCAR(cur) == Qautoload)) return Qnil;
    // eval.c: Fdefalias, so load-history records (defun . FN) and
    // function-history tracks the definition.
    return funcall_lisp(Q<"defalias">, {fn.value(), list({Qautoload, file, doc.value_or(Qnil), inter.value_or(Qnil),
                                                         type.value_or(Qnil)}), Qnil});
  });
  DEFUN("autoload-do-load", (Value fundef, Opt<Value> name, Opt<Value> macro_only) -> Value {
    if (!consp(fundef) || !(XCAR(fundef) == Qautoload)) return fundef;
    if (name && !nilp(*name)) check_symbol(*name);
    Value kind = car(cdr(cdr(cdr(cdr(fundef)))));
    // eval.c uses EQ, which sees through symbols with position when
    // symbols-with-pos-enabled (the byte compiler evals `(autoload ... 'macro)').
    kind = maybe_bare_symbol(kind);
    Value mo = macro_only ? maybe_bare_symbol(*macro_only) : Qnil;
    if (macro_only && mo == Qmacro && !(kind == Qt || kind == Qmacro)) return fundef;
    static const bool trace = std::getenv("ELISPP_TRACE_LOAD") != nullptr;
    if (trace && name) fprintf(stderr, "[autoload] %.*s\n", int(symbol_name(*name).size()), symbol_name(*name).data());
    // eval.c: a non-`macro' MACRO-ONLY on a function autoload is a
    // best-effort load whose errors are ignored.
    bool ignore_errors = !(kind == Qt || kind == Qmacro) && macro_only && !nilp(*macro_only);
    extern Value load_with_autoload_queue(Value, bool, bool, bool, bool);
    {
      size_t depth = specpdl.size();
      load_with_autoload_queue(car(cdr(fundef)), ignore_errors, true, false, true);
      unbind_to(depth);
    }
    if (!name || nilp(*name) || ignore_errors) return Qnil;
    Value f = indirect_function(*name);
    if (!nilp(funcall_lisp(Q<"equal">, {f, fundef}))) {
      Value lh = find_symbol_value(Q<"load-history">);
      Value file = consp(lh) && consp(XCAR(lh)) ? XCAR(XCAR(lh)) : Qnil;
      error("Autoloading file %s failed to define function %s", stringp(file) ? std::string(xstring(file)->sv()).c_str() : "nil",
            std::string(symbol_name(*name)).c_str());
    }
    return f;
  });
  // Frames are visited innermost first. BASE (a function) skips every frame
  // above the innermost call of BASE, as eval.c's get_backtrace_starting_at.
  DEFUN("backtrace-frame--internal", (Value fn, Value nframes, Value base) -> Value {
    int64_t i = backtrace_start(base);
    int64_t n = fixnump(nframes) ? xfixnum(nframes) : 0;
    if (n < 0) args_out_of_range(nframes, Qnil);
    i -= n;
    if (i < 0) return Qnil;
    return backtrace_frame_apply(fn, size_t(i));
  });
  DEFUN("backtrace--frames-from-thread", (Value thread) -> Value { return Qnil; });
  // eval.c backtrace--locals. Emacs lists the frame's lexical environment
  // (for interpreted closures) and its dynamic bindings. elispp rebuilds
  // the first part from the callee's parameter list and the frame's
  // arguments; bytecode frames have no lexical locals, as in Emacs.
  DEFUN("backtrace--locals", (Value n, Opt<Value> base) -> Value {
    int64_t i = backtrace_start(base.value_or(Qnil)) - (fixnump(n) ? xfixnum(n) : 0);
    if (i < 0 || i >= int64_t(backtrace_depth())) error("Activation frame not found!");
    BtFrame fr = bt_base[i];
    Value fn = fr.fn;
    if (fr.nargs < 0 || !closurep(fn) || nilp(xclosure(fn)->code)) return Qnil;
    Code* code = xcode(xclosure(fn)->code);
    if (code->bc || !code->lexical) return Qnil;
    Value out = Qnil, tail = Qnil;
    GcRoot keep(out);
    auto add = [&](Value sym, Value val) {
      Value cell = cons(cons(sym, val), Qnil);
      if (nilp(tail)) out = cell; else xcons(tail)->cdr = cell;
      tail = cell;
    };
    int64_t fixed = code->nreq + code->nopt;
    for (int64_t k = 0; k < fixed && k < int64_t(code->param_syms.size()); ++k)
      add(code->param_syms[size_t(k)], k < fr.nargs ? fr.args[k] : Qnil);
    if (code->rest && int64_t(code->param_syms.size()) > fixed) {
      Value rest = Qnil;
      for (int64_t k = fr.nargs - 1; k >= fixed; --k) rest = cons(fr.args[k], rest);
      add(code->param_syms[size_t(fixed)], rest);
    }
    return out;
  });
  DEFUN("backtrace-debug", (Value level, Value flag, Opt<Value> base) -> Value {
    int64_t i = backtrace_start(base.value_or(Qnil)) - (fixnump(level) ? xfixnum(level) : 0);
    if (i >= 0) {
      if (debug_on_exit.size() < size_t(i) + 1) debug_on_exit.resize(size_t(i) + 1);
      debug_on_exit[size_t(i)] = !nilp(flag) ? bt_base[i].fn : Qnil;
    }
    return flag;
  });
  DEFUN("backtrace-eval", (Value exp, Value n, Opt<Value> base) -> Value {
    extern bool eval_in_recorded_call(Value exp, Value base, Value* out);
    Value r;
    if (base && (nilp(n) || (fixnump(n) && xfixnum(n) == 0)) && eval_in_recorded_call(exp, *base, &r)) return r;
    return eval_form(exp, Qnil);
  });
  DEFUN("mapbacktrace", (Value fn, Opt<Value> base) -> Value {
    GcRoot keep(fn);
    for (int64_t i = backtrace_start(base.value_or(Qnil)); i >= 0; --i) {
      if (size_t(i) >= backtrace_depth()) continue;   // FN unwound frames
      backtrace_frame_apply(fn, size_t(i));
    }
    return Qnil;
  });
  DEFUN("internal--lisp-eval-depth", () -> int64_t { return lisp_eval_depth; });
  DEFUN("internal-interpreter-environment", () -> Value { return Qnil; });
  DEFUN("special-variable-p", (Sym s) -> bool { return s->special; });
  // edebug.el evaluates expressions in the instrumented function through
  // (backtrace-eval EXP 0 'edebug-after): calls to these keep their
  // caller's lexical variables reachable (compiler.cpp NCallRec).
  put(Q<"edebug-after">, Q<"elispp--record-lexenv">, Qt);
}

}  // namespace el
