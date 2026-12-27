// nodes.hpp — executable node types. Included only by compiler.cpp.
#pragma once
#include "prims/arith.hpp"
#include "compiler/compiler.hpp"
#include "runtime/runtime.hpp"

namespace el {

Value eval_lazy_call(struct NCallSym* n, Frame* f, Value fn);   // compiler.cpp
Value call_generic(Value fn, Value sym, Value* args, int64_t n);
Value nth_value(Value n, Value list);
Value nthcdr_value(Value n, Value list);
Value aref_value(Value a, Value i);
Value aset_value(Value a, Value i, Value v);
Value length_value(Value s);
Value memq_value(Value x, Value l);
Value assq_value(Value x, Value l);
Value get(Value sym, Value prop);

#define NODE_EV(T) static Value run(Node* n_, Frame* f) { auto* n = static_cast<T*>(n_); (void)n; (void)f;
#define END_EV }

// A `throw' whose `catch' the compiler sees around it in the same function,
// with nothing between the two but sequencing, loops, branches and bindings
// (a `cl-return' from a `dolist'), is no C++ exception: it notes where it is
// going, and those forms return at once (their run_exit) until the catch
// takes it.  Unwinding C++ frames that far costs ten microseconds a throw;
// this costs what a return costs.
extern int32_t local_exit;        // the catch a local throw is on its way to (0: none)
extern Value local_exit_value;    // what it carries

struct NConst : Node {
  Value v;
  NODE_EV(NConst) return n->v; END_EV
};

// A constant list Emacs's interpreter would rebuild at each evaluation
// (an unexpanded backquote): copy its conses, sharing those in KEEP.
Value fresh_const_copy(Value v, Value keep);   // compiler.cpp
struct NFreshConst : Node {
  Value v, keep;
  NODE_EV(NFreshConst) return fresh_const_copy(n->v, n->keep); END_EV
};

// ---------------------------------------------------------------- variables
enum AK : uint8_t { AK_LocalRaw, AK_LocalBox, AK_CapRaw, AK_CapBox };

struct NVar : Node {
  int32_t idx;
  static Value ev_local(Node* n, Frame* f) { return f->slots[static_cast<NVar*>(n)->idx]; }
  static Value ev_local_box(Node* n, Frame* f) { return XCDR(f->slots[static_cast<NVar*>(n)->idx]); }
  static Value ev_cap(Node* n, Frame* f) { return f->caps[static_cast<NVar*>(n)->idx]; }
  static Value ev_cap_box(Node* n, Frame* f) { return XCDR(f->caps[static_cast<NVar*>(n)->idx]); }
  static Fn for_kind(uint8_t k) {
    switch (k) {
      case AK_LocalRaw: return ev_local;
      case AK_LocalBox: return ev_local_box;
      case AK_CapRaw: return ev_cap;
      default: return ev_cap_box;
    }
  }
};

struct NSetVar : Node {
  int32_t idx;
  Node* val;
  static Value ev_local(Node* n_, Frame* f) {
    auto* n = static_cast<NSetVar*>(n_);
    Value v = EV(n->val, f);
    f->slots[n->idx] = v;
    return v;
  }
  // First execution: detect (setq x (1+ x)) / (setq x (1- x)) on a raw local.
  static Value ev_local_first(Node* n_, Frame* f);
  static Value ev_incr(Node* n_, Frame* f) {
    auto* n = static_cast<NSetVar*>(n_);
    Value& slot = f->slots[n->idx];
    Value v = slot;
    if (fixnump(v) && v.bits != (uint64_t(MOST_POSITIVE_FIXNUM) << 2)) [[likely]] return slot = Value{v.bits + 4};
    return slot = EV(n->val, f);
  }
  static Value ev_decr(Node* n_, Frame* f) {
    auto* n = static_cast<NSetVar*>(n_);
    Value& slot = f->slots[n->idx];
    Value v = slot;
    if (fixnump(v) && v.bits != (uint64_t(MOST_NEGATIVE_FIXNUM) << 2)) [[likely]] return slot = Value{v.bits - 4};
    return slot = EV(n->val, f);
  }
  static Value ev_local_box(Node* n_, Frame* f) {
    auto* n = static_cast<NSetVar*>(n_);
    Value v = EV(n->val, f);
    xcons(f->slots[n->idx])->cdr = v;
    return v;
  }
  static Value ev_cap_box(Node* n_, Frame* f) {
    auto* n = static_cast<NSetVar*>(n_);
    Value v = EV(n->val, f);
    xcons(f->caps[n->idx])->cdr = v;
    return v;
  }
  static Fn for_kind(uint8_t k) {
    switch (k) {
      case AK_LocalRaw: return ev_local_first;
      case AK_LocalBox: return ev_local_box;
      default: return ev_cap_box;
    }
  }
};

struct NDyn : Node {
  Value sym;
  NODE_EV(NDyn)
    Symbol* s = xsymbol(n->sym);
    if (s->redirect == Redirect::Plain) [[likely]] {
      Value v = s->val;
      if (v == Qunbound) [[unlikely]] xsignal1(Qvoid_variable, n->sym);
      return v;
    }
    return symbol_value(n->sym);
  END_EV
};

struct NSetDyn : Node {
  Value sym;
  Node* val;
  NODE_EV(NSetDyn)
    Value v = EV(n->val, f);
    Symbol* s = xsymbol(n->sym);
    if (s->redirect == Redirect::Plain && s->trap == Trap::None) [[likely]] s->val = v;
    else set_internal(n->sym, v);
    return v;
  END_EV
};

// ---------------------------------------------------------------- control
struct NProgn : Node {
  int32_t n;
  Node** xs;
  NODE_EV(NProgn)
    int32_t last = n->n - 1;
    for (int32_t i = 0; i < last; ++i) EV(n->xs[i], f);
    return EV(n->xs[last], f);
  END_EV
  static Value run_exit(Node* n_, Frame* f) {   // (on the way from a local throw to its catch)
    auto* n = static_cast<NProgn*>(n_);
    int32_t last = n->n - 1;
    for (int32_t i = 0; i < last; ++i) {
      EV(n->xs[i], f);
      if (local_exit) [[unlikely]] return Qnil;
    }
    return EV(n->xs[last], f);
  }
};

struct NLocalThrow : Node {
  int32_t id;
  Node* val;
  NODE_EV(NLocalThrow)
    Value v = EV(n->val, f);
    local_exit_value = v;
    local_exit = n->id;
    return Qnil;
  END_EV
};

struct NProg1 : Node {
  Node* first;
  Node* rest;
  NODE_EV(NProg1)
    Value v = EV(n->first, f);
    EV(n->rest, f);
    return v;
  END_EV
};

struct NIf : Node {
  Node *c, *t, *e;
  NODE_EV(NIf) return !nilp(EV(n->c, f)) ? EV(n->t, f) : EV(n->e, f); END_EV
};

struct NAnd : Node {
  int32_t n;
  Node** xs;
  NODE_EV(NAnd)
    Value v = Qt;
    for (int32_t i = 0; i < n->n; ++i) {
      v = EV(n->xs[i], f);
      if (nilp(v)) return v;
    }
    return v;
  END_EV
};

struct NOr : Node {
  int32_t n;
  Node** xs;
  NODE_EV(NOr)
    for (int32_t i = 0; i < n->n; ++i) {
      Value v = EV(n->xs[i], f);
      if (!nilp(v)) return v;
    }
    return Qnil;
  END_EV
};

struct NCond : Node {
  int32_t n;
  Node** tests;
  Node** bodies;   // nullptr: clause value is the test value
  NODE_EV(NCond)
    for (int32_t i = 0; i < n->n; ++i) {
      Value v = EV(n->tests[i], f);
      if (!nilp(v)) return n->bodies[i] ? EV(n->bodies[i], f) : v;
    }
    return Qnil;
  END_EV
};

struct NWhile : Node {
  Node* c;
  Node* body;
  NODE_EV(NWhile)
    while (!nilp(EV(n->c, f))) {
      EV(n->body, f);
      if (quit_pending.load(std::memory_order_relaxed)) [[unlikely]] maybe_quit();   // eval.c Fwhile's maybe_quit
    }
    return Qnil;
  END_EV
  static Value run_exit(Node* n_, Frame* f) {
    auto* n = static_cast<NWhile*>(n_);
    while (!nilp(EV(n->c, f))) {
      EV(n->body, f);
      if (local_exit) [[unlikely]] return Qnil;
      if (quit_pending.load(std::memory_order_relaxed)) [[unlikely]] maybe_quit();
    }
    return Qnil;
  }
};

// ---------------------------------------------------------------- binding
// eval.c Flet decides lexical vs dynamic when the binding is made: a
// variable compiled as lexical that has since become special (e.g. a
// `require' earlier in the same form defvar'd it) is bound dynamically
// too, so callees see the value. Body references still read the slot.
[[gnu::always_inline]] inline void bind_if_now_special(Value sym, Value v) {
  if (xsymbol(sym)->special) [[unlikely]] specbind(sym, v);
}
struct NLet : Node {
  int32_t n;
  bool sequential;
  bool any_special;
  Node** vals;
  int32_t* slots;
  PMode* mode;
  Value* syms;
  Node* body;
  NODE_EV(NLet)
    size_t depth = specpdl.size();
    if (n->sequential) {
      for (int32_t i = 0; i < n->n; ++i) {
        Value v = EV(n->vals[i], f);
        switch (n->mode[i]) {
          case PMode::Raw: f->slots[n->slots[i]] = v; bind_if_now_special(n->syms[i], v); break;
          case PMode::Box: f->slots[n->slots[i]] = cons(n->syms[i], v); bind_if_now_special(n->syms[i], v); break;
          case PMode::Special: specbind(n->syms[i], v); break;
        }
      }
    } else {
      for (int32_t i = 0; i < n->n; ++i) f->slots[n->slots[i]] = EV(n->vals[i], f);
      for (int32_t i = 0; i < n->n; ++i) {
        switch (n->mode[i]) {
          case PMode::Raw: bind_if_now_special(n->syms[i], f->slots[n->slots[i]]); break;
          case PMode::Box:
            bind_if_now_special(n->syms[i], f->slots[n->slots[i]]);
            f->slots[n->slots[i]] = cons(n->syms[i], f->slots[n->slots[i]]);
            break;
          case PMode::Special: specbind(n->syms[i], f->slots[n->slots[i]]); break;
        }
      }
    }
    Value r = EV(n->body, f);
    if (specpdl.size() != depth) unbind_to(depth);
    return r;
  END_EV
};

// (let ((x v)) body) with a raw lexical x: the commonest binding form.
struct NLet1 : Node {
  int32_t slot;
  Node* val;
  Node* body;
  Value sym;
  NODE_EV(NLet1)
    Value v = f->slots[n->slot] = EV(n->val, f);
    if (xsymbol(n->sym)->special) [[unlikely]] {
      size_t depth = specpdl.size();
      specbind(n->sym, v);
      Value r = EV(n->body, f);
      unbind_to(depth);
      return r;
    }
    return EV(n->body, f);
  END_EV
};

struct NCatch : Node {
  Node* tag;
  Node* body;
  int32_t id = 0;   // what local throws to it are marked with (0: there are none)
  NODE_EV(NCatch)
    Value tag = EV(n->tag, f);
    HandlerState st;
    JumpPoint jp;
    handlers.push_back({Handler::Catch, tag, Qnil, &jp});
    Value result = Qnil;
    if (EL_SETJMP(jp)) [[unlikely]] {   // a throw that jumped here (runtime.hpp)
      result = jump_b;
      jump_a = jump_b = Qnil;
    } else {
      try {
        Value v = EV(n->body, f);
        handlers.resize(st.hand);
        if (local_exit && local_exit == n->id) [[unlikely]] {
          local_exit = 0;
          v = local_exit_value;
          local_exit_value = Qnil;
        }
        return v;
      } catch (LispThrow& t) {
        if (!(t.tag == tag)) throw;
        result = t.value;
      }
    }
    // Unwind outside the catch clause: an unwind form may throw to TAG
    // again (eval.c unwind_to_catch keeps the catch live meanwhile).
    for (;;) {
      GcRoot kr(result);
      try {
        st.restore();
        return result;
      } catch (LispThrow& t) {
        if (!(t.tag == tag)) { handlers.resize(st.hand); throw; }
        result = t.value;
      }
    }
  END_EV
};

struct NUnwind : Node {
  Node* body;
  Node* unwind;
  NODE_EV(NUnwind)
    HandlerState st;
    JumpPoint jp;
    handlers.push_back({Handler::Unwind, Qnil, Qnil, &jp});
    Value v;
    if (EL_SETJMP(jp)) [[unlikely]] {
      // an exit on its way out by a jump stops here (runtime.hpp): the unwind
      // forms run in this frame, then it goes on to the handler it was for
      const bool is_throw = jump_is_throw;
      const size_t target = jump_final;
      Value a = jump_a, b = jump_b, o = jump_obj;
      jump_a = jump_b = jump_obj = Qnil;
      GcRoot ka(a), kb(b), ko(o);
      st.restore();
      EV(n->unwind, f);
      continue_exit(is_throw, target, a, b, o);
    }
    try {
      v = EV(n->body, f);
    } catch (...) {
      st.restore();
      Barrier in_catch;   // (the exception being handled is let go of by the rethrow below)
      EV(n->unwind, f);
      throw;
    }
    handlers.resize(st.hand);
    GcRoot keep(v);
    EV(n->unwind, f);
    return v;
  END_EV
};

struct NCondCase : Node {
  Node* body;
  Value specs;       // list of handler condition specs (for xsignal's walk)
  int32_t nh;
  Value* conds;      // per handler: condition spec
  Node** hbodies;
  Node* success;     // nullable
  int32_t slot;      // -1 if no var
  PMode mode;
  Value var;
  void bind(Frame* f, Value v) {
    switch (mode) {
      case PMode::Raw: f->slots[slot] = v; break;
      case PMode::Box: f->slots[slot] = cons(var, v); break;
      case PMode::Special: specbind(var, v); break;
    }
  }
  NODE_EV(NCondCase)
    HandlerState st;
    JumpPoint jp;
    handlers.push_back({Handler::CondCase, n->specs, Qnil, &jp});
    Value v;
    int32_t which = -1;
    Value err = Qnil;
    auto match = [&](LispSignal& e) {
      Value conditions = get(e.sym, Qerror_conditions);
      which = -1;
      for (int32_t i = 0; i < n->nh; ++i)
        if (error_matches(conditions, n->conds[i])) { which = i; break; }
      return which >= 0 && e.target == st.hand;
    };
    bool caught = false;
    if (EL_SETJMP(jp)) [[unlikely]] {   // a signal that jumped here: it chose this handler (runtime.hpp)
      Value conditions = get(jump_a, Qerror_conditions);
      for (int32_t i = 0; i < n->nh; ++i)
        if (error_matches(conditions, n->conds[i])) { which = i; break; }
      err = nilp(jump_obj) ? cons(jump_a, jump_b) : jump_obj;
      jump_a = jump_b = jump_obj = Qnil;
      caught = true;
    } else {
      try {
        v = EV(n->body, f);
      } catch (LispSignal& e) {
        if (!match(e)) throw;
        err = e.err();
        caught = true;
      }
    }
    if (caught) {
      // Unwind outside the catch clause: a signal from an unwind form can
      // still be handled here (eval.c unwind_to_catch).
      for (;;) {
        GcRoot ke(err);
        try {
          st.restore();
          break;
        } catch (LispSignal& e) {
          if (!match(e)) { handlers.resize(st.hand); throw; }
          err = e.err();
        }
      }
      if (n->slot >= 0) n->bind(f, err);
      Value r = EV(n->hbodies[which], f);
      unbind_to(st.spec);
      return r;
    }
    handlers.resize(st.hand);
    if (n->success) {
      if (n->slot >= 0) n->bind(f, v);
      Value r = EV(n->success, f);
      unbind_to(st.spec);
      return r;
    }
    return v;
  END_EV
};

struct NDefvar : Node {
  Value sym;
  Node* val;     // nullptr: (defvar x) at top level
  Node* doc;     // nullable
  bool is_const;
  NODE_EV(NDefvar)
    Symbol* s = xsymbol(n->sym);
    if (!n->val) {
      return n->sym;
    }
    if (n->is_const) {
      loadhist_attach(n->sym);
      defvar_runtime(n->sym, EV(n->val, f), true);
      put(n->sym, Qrisky_local_variable, Qt);
    } else {
      s->special = true;
      loadhist_attach(n->sym);
      if (default_toplevel_value(n->sym) == Qunbound) set_default_toplevel_value(n->sym, EV(n->val, f));
    }
    if (n->doc) {
      Value d = static_cast<NConst*>(n->doc)->v;   // never evaluated, like Emacs
      if (!nilp(d)) put(n->sym, Qvariable_documentation, d);
    }
    return n->sym;
  END_EV
};

struct NMakeClosure : Node {
  Value code;       // Code native
  int32_t ncap;
  uint8_t* src_cap;
  int32_t* src_idx;
  Value arglist, body, doc, iform;
  Node* docform;
  bool lexical;
  Value env;   // lazy closures: interpreter env (SPECIALS... t)
  NODE_EV(NMakeClosure)
    Value doc = n->docform ? EV(n->docform, f) : n->doc;
    int64_t nslots = !nilp(n->iform) ? 6 : !nilp(doc) ? 5 : 3;
    Value cv = make_closure(nslots, n->ncap);
    Closure* c = xclosure(cv);
    Value* s = c->slots();
    s[0] = n->arglist;
    s[1] = n->body;
    s[2] = !n->lexical ? Qnil : nilp(n->code) ? n->env : Qunbound;
    if (nslots > 3) s[4] = doc;
    if (nslots > 5) {
      Value spec = XCDR(n->iform);
      s[5] = nilp(cdr(spec)) ? car(spec) : make_vector(2, Qnil);
      if (vectorp(s[5])) { xvector(s[5])->items()[0] = XCAR(spec); xvector(s[5])->items()[1] = XCDR(spec); }
    }
    Value* caps = c->caps();
    for (int32_t j = 0; j < n->ncap; ++j) caps[j] = n->src_cap[j] ? f->caps[n->src_idx[j]] : f->slots[n->src_idx[j]];
    c->code = n->code;
    return cv;
  END_EV
};

// ---------------------------------------------------------------- calls
struct SnapEntry { Value sym; uint8_t kind; int32_t idx; };

Value eval_form(Value form, Value lexical);

struct NCallSym : Node {
  Value sym;
  int32_t n;
  Node** args;
  Value form;          // original form, for late macro expansion
  int32_t nsnap;
  SnapEntry* snap;
  bool lexical;
  NODE_EV(NCallSym)
    Value fn = xsymbol(n->sym)->function;
    const Value direct = fn;
    // an alias (string= is string-equal): what it names now, as funcall would find
    if (symbolp(fn) && !nilp(fn)) [[unlikely]]
      for (int g = 0; g < 16 && symbolp(fn) && !nilp(fn); ++g) fn = xsymbol(fn)->function;
    if (subrp(fn)) {
      Subr* s = xsubr(fn);
      int32_t na = n->n;
      if (s->max_args >= 0) {
        if (na < s->min_args || na > s->max_args) [[unlikely]]
          xsignal2(Qwrong_number_of_arguments, n->sym, make_fixnum(na));
        Value buf[8];
        for (int32_t i = 0; i < na; ++i) buf[i] = EV(n->args[i], f);
        for (int32_t i = na; i < s->max_args; ++i) buf[i] = Qnil;
        SubrFrame bt(fn, buf, na);
        c_barrier += s->barrier;
        Value r = s->fn(buf, na);
        c_barrier -= s->barrier;
        return r;
      }
      if (s->max_args == MANY) {
        if (na < s->min_args) [[unlikely]] xsignal2(Qwrong_number_of_arguments, n->sym, make_fixnum(na));
        Value* base = vm_sp;
        vm_reserve(na);
        for (int32_t i = 0; i < na; ++i) {
          Value v = EV(n->args[i], f);
          base[i] = v;
          vm_sp = base + i + 1;
        }
        Value r;
        {
          SubrFrame bt(fn, base, na);
          c_barrier += s->barrier;
          r = s->fn(base, na);
          c_barrier -= s->barrier;
        }
        vm_sp = base;
        return r;
      }
    } else if (closurep(fn) && !nilp(xclosure(fn)->code)) [[likely]] {
      Closure* c = xclosure(fn);
      Code* code = xcode(c->code);
      int32_t na = n->n;
      Value* base = vm_sp;
      vm_reserve(na);
      for (int32_t i = 0; i < na; ++i) {
        Value v = EV(n->args[i], f);
        base[i] = v;
        vm_sp = base + i + 1;
      }
      Value r = code->simple ? invoke_simple(code, c->ncaps() ? c->caps() : code->own_caps.data(), base, na, fn)
                             : invoke_code(code, c->ncaps() ? c->caps() : code->own_caps.data(), base, na, fn, true);
      vm_sp = base;
      return r;
    }
    return eval_lazy_call(n, f, direct);
  END_EV
};

// eval.c eval_sub: a special form evaluated by the interpreter has a
// backtrace frame showing it unevaluated, e.g. (setq x (f)). The frame is
// marked by nargs == -1 with args pointing at the form's argument list.
// Only emitted around forms whose subtree makes a real call, the only time
// such a frame can be observed.
struct NSpecialFrame : Node {
  Node* inner;
  Value fn;     // the special form's symbol
  Value args;   // its unevaluated arguments (kept alive by the code's consts)
  NODE_EV(NSpecialFrame)
    SubrFrame bt(n->fn, &n->args, -1);
    return EV(n->inner, f);
  END_EV
};

// (funcall F ARGS...) with F evaluated.
// A call whose callee wants its caller's lexical variables visible to
// backtrace-eval (edebug-after & co.): the call site's snapshot and frame
// are pushed on a side stack for the duration of the call, keyed by the
// backtrace depth the callee's frame will occupy.
struct LexRec { size_t depth; struct NCallSym* n; Frame* f; };
extern std::vector<LexRec> lexrec_stack;
struct NCallRec : Node {
  Node* inner;
  struct NCallSym* call;
  Value args;   // unevaluated arguments (in the code's consts)
  NODE_EV(NCallRec)
    lexrec_stack.push_back({backtrace_depth(), n->call, f});
    struct Pop { ~Pop() { lexrec_stack.pop_back(); } } pop;
    Barrier pops;   // (that pop has to run)
    // eval.c eval_sub records the call before evaluating its arguments, so
    // edebug sees (edebug-after (edebug-before N) M FORM) while FORM runs.
    SubrFrame bt(n->call->sym, &n->args, -1);
    return EV(n->inner, f);
  END_EV
};

// (funcall F ARGS...) with F evaluated.
struct NFuncall : Node {
  Node* fn;
  int32_t n;
  Node** args;
  NODE_EV(NFuncall)
    Value fn = EV(n->fn, f);
    Value* base = vm_sp;
    vm_reserve(n->n + 1);
    base[0] = fn;
    vm_sp = base + 1;
    for (int32_t i = 0; i < n->n; ++i) {
      Value v = EV(n->args[i], f);
      base[i + 1] = v;
      vm_sp = base + i + 2;
    }
    Value r;
    // eval.c: the interpreter's funcall is a subr call with its own frame.
    SubrFrame bt(Q<"funcall">, base, n->n + 1);
    if (closurep(fn) && !nilp(xclosure(fn)->code) && xcode(xclosure(fn)->code)->simple) {
      Closure* c = xclosure(fn);
      Code* code = xcode(c->code);
      r = invoke_simple(code, c->ncaps() ? c->caps() : code->own_caps.data(), base + 1, n->n, fn);
    } else {
      r = closurep(fn) ? call_closure(fn, base + 1, n->n, true) : funcall_raw(fn, base + 1, n->n);
    }
    vm_sp = base;
    return r;
  END_EV
};

struct NSignalInvalid : Node {
  Value what;
  NODE_EV(NSignalInvalid) xsignal1(Qinvalid_function, n->what); END_EV
};

// A form whose expansion must wait until it executes (its macro errors or
// would load files when expanded ahead of time). On first execution it is
// compiled against the live variables — every visible lexical was forced
// into a shared cell, passed here as captures — and the result is cached.
Value compile_deferred(struct NDeferred* n);   // compiler.cpp
struct NDeferred : Node {
  Value form;
  int32_t nsnap;
  SnapEntry* snap;
  bool lexical;
  bool expanded;   // inside a body cconv would have macroexpanded
  Value code;
  Value env;   // interpreter env of specials (... t), or nil
  NODE_EV(NDeferred)
    if (nilp(n->code)) n->code = compile_deferred(n);
    Value* caps = static_cast<Value*>(__builtin_alloca(sizeof(Value) * size_t(n->nsnap + 1)));
    for (int32_t i = 0; i < n->nsnap; ++i) {
      SnapEntry& e = n->snap[i];
      caps[i] = e.kind == AK_CapBox ? f->caps[e.idx] : f->slots[e.idx];
    }
    return invoke_code(xcode(n->code), caps, nullptr, 0, Qnil, false);
  END_EV
};

// ---------------------------------------------------------------- inlined primitives
// Operand kinds for self-specialization: a generic child node, a raw local
// slot, or a constant. Each primitive node starts with a `run` that inspects
// its (already finalized) children on first execution and rewrites its own
// `ev` to the matching template instance — so `(< i n)` becomes two slot
// loads and a compare, with no child dispatch at all.
enum OpKind { OK_NODE = 0, OK_LOCAL = 1, OK_CONST = 2 };
inline int op_kind(Node* c) {
  if (c->ev == NVar::ev_local) return OK_LOCAL;
  if (c->ev == NConst::run) return OK_CONST;
  return OK_NODE;
}
template <int K>
[[gnu::always_inline]] inline Value operand(Node* c, Frame* f) {
  if constexpr (K == OK_LOCAL) return f->slots[static_cast<NVar*>(c)->idx];
  else if constexpr (K == OK_CONST) return static_cast<NConst*>(c)->v;
  else return EV(c, f);
}

template <Value (*F)(Value)>
struct NP1 : Node {
  Node* a;
  template <int KA>
  static Value spec(Node* n_, Frame* f) {
    auto* n = static_cast<NP1*>(n_);
    return F(operand<KA>(n->a, f));
  }
  static Value run(Node* n_, Frame* f) {
    auto* n = static_cast<NP1*>(n_);
    static constexpr Fn table[] = {spec<0>, spec<1>, spec<2>};
    n->ev = table[op_kind(n->a)];
    return n->ev(n_, f);
  }
};
template <Value (*F)(Value, Value)>
struct NP2 : Node {
  Node *a, *b;
  template <int KA, int KB>
  static Value spec(Node* n_, Frame* f) {
    auto* n = static_cast<NP2*>(n_);
    Value x = operand<KA>(n->a, f);
    Value y = operand<KB>(n->b, f);
    return F(x, y);
  }
  static Value run(Node* n_, Frame* f) {
    auto* n = static_cast<NP2*>(n_);
    static constexpr Fn table[3][3] = {{spec<0, 0>, spec<0, 1>, spec<0, 2>},
                                       {spec<1, 0>, spec<1, 1>, spec<1, 2>},
                                       {spec<2, 0>, spec<2, 1>, spec<2, 2>}};
    n->ev = table[op_kind(n->a)][op_kind(n->b)];
    return n->ev(n_, f);
  }
};
template <Value (*F)(Value, Value, Value)>
struct NP3 : Node {
  Node *a, *b, *c;
  NODE_EV(NP3)
    Value x = EV(n->a, f);
    Value y = EV(n->b, f);
    Value z = EV(n->c, f);
    return F(x, y, z);
  END_EV
};

extern bool symbols_with_pos_enabled_flag;   // runtime/symwithpos.cpp
bool symbols_with_pos_eq(Value a, Value b);
bool symbol_with_pos_p(Value v);
// lisp.h SYMBOLP: with symbols-with-pos-enabled, a symbol with position
// counts as a symbol.
inline bool lisp_symbolp(Value v) {
  return symbolp(v) || (symbols_with_pos_enabled_flag && symbol_with_pos_p(v));
}

namespace inl {
inline Value car(Value x) {
  if (consp(x)) [[likely]] return XCAR(x);
  if (nilp(x)) return Qnil;
  wrong_type_lisp(Qlistp, x);
}
inline Value cdr(Value x) {
  if (consp(x)) [[likely]] return XCDR(x);
  if (nilp(x)) return Qnil;
  wrong_type_lisp(Qlistp, x);
}
inline Value car_safe(Value x) { return consp(x) ? XCAR(x) : Qnil; }
inline Value cdr_safe(Value x) { return consp(x) ? XCDR(x) : Qnil; }
inline Value cons_(Value a, Value b) { return el::cons(a, b); }
// lisp.h EQ: when symbols-with-pos-enabled is non-nil a symbol with position
// is eq to its bare symbol (rare; byte compiler only).
inline Value eq(Value a, Value b) {
  if (a == b) return Qt;
  if (symbols_with_pos_enabled_flag) [[unlikely]] return boolv(symbols_with_pos_eq(a, b));
  return Qnil;
}
inline Value eql_(Value a, Value b) { return boolv(a == b || el::eql(a, b)); }
inline Value equal_(Value a, Value b) { return boolv(a == b || el::equal(a, b)); }
inline Value not_(Value a) { return boolv(nilp(a)); }
inline Value consp_(Value a) { return boolv(consp(a)); }
inline Value atom_(Value a) { return boolv(!consp(a)); }
inline Value listp_(Value a) { return boolv(listp(a)); }
inline Value symbolp_(Value a) { return boolv(lisp_symbolp(a)); }
inline Value stringp_(Value a) { return boolv(stringp(a)); }
inline Value integerp_(Value a) { return boolv(integerp(a)); }
inline Value numberp_(Value a) { return boolv(numberp(a)); }
inline Value add2(Value a, Value b) { return fast_add2(a, b); }
inline Value sub2(Value a, Value b) { return fast_sub2(a, b); }
inline Value mul2(Value a, Value b) { return arith_mul2(a, b); }
inline Value neg(Value a) { return arith_neg(a); }
inline Value add1(Value a) { return fast_add1(a); }
inline Value sub1(Value a) { return fast_sub1(a); }
inline Value lt(Value a, Value b) { return boolv(fast_lt(a, b)); }
inline Value gt(Value a, Value b) { return boolv(fast_gt(a, b)); }
inline Value le(Value a, Value b) { return boolv(fast_le(a, b)); }
inline Value ge(Value a, Value b) { return boolv(fast_ge(a, b)); }
inline Value numeq(Value a, Value b) { return boolv(fast_numeq(a, b)); }
inline Value setcar(Value c, Value v) {
  if (!consp(c)) wrong_type_lisp(Qconsp, c);
  xcons(c)->car = v;
  return v;
}
inline Value setcdr(Value c, Value v) {
  if (!consp(c)) wrong_type_lisp(Qconsp, c);
  xcons(c)->cdr = v;
  return v;
}
inline Value nth(Value n, Value l) { return nth_value(n, l); }
inline Value nthcdr(Value n, Value l) { return nthcdr_value(n, l); }
inline Value aref(Value a, Value i) {
  if (vectorp(a) && fixnump(i)) [[likely]] {
    Vector* v = xvector(a);
    int64_t k = xfixnum(i);
    if (k >= 0 && uint64_t(k) < v->size) return v->items()[k];
  }
  return aref_value(a, i);
}
inline Value aset(Value a, Value i, Value x) {
  if (vectorp(a) && fixnump(i)) [[likely]] {
    Vector* v = xvector(a);
    int64_t k = xfixnum(i);
    if (k >= 0 && uint64_t(k) < v->size) return v->items()[k] = x;
  }
  return aset_value(a, i, x);
}
inline Value memq(Value x, Value l) { return memq_value(x, l); }
inline Value assq(Value x, Value l) { return assq_value(x, l); }
inline Value length(Value s) { return length_value(s); }
inline Value identity(Value s) { return s; }
inline Value get_(Value s, Value p) { return get(s, p); }
}  // namespace inl

inline Value NSetVar::ev_local_first(Node* n_, Frame* f) {
  auto* n = static_cast<NSetVar*>(n_);
  using Inc = NP1<inl::add1>;
  using Dec = NP1<inl::sub1>;
  Node* v = n->val;
  auto same_local = [&](Node* c) { return c->ev == NVar::ev_local && static_cast<NVar*>(c)->idx == n->idx; };
  if ((v->ev == Inc::run || v->ev == Inc::spec<OK_LOCAL>) && same_local(static_cast<Inc*>(v)->a))
    n->ev = ev_incr;
  else if ((v->ev == Dec::run || v->ev == Dec::spec<OK_LOCAL>) && same_local(static_cast<Dec*>(v)->a))
    n->ev = ev_decr;
  else
    n->ev = ev_local;
  return n->ev(n_, f);
}

}  // namespace el
