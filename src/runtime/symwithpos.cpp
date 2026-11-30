// runtime/symwithpos.cpp — symbols with position (data.c) and finalizers
// (alloc.c).
//
// Symbols with position are what the byte compiler reads with
// `read-positioning-symbols'. They are a distinct object type: never `eq'
// to their bare symbol unless symbols-with-pos-enabled (elispp keeps `eq'
// strict and lets the compiler strip positions, which is what Emacs's
// macroexpansion does when the variable is nil).
//
// Finalizers run their function once their object becomes unreachable, as
// alloc.c does after a GC: a weak-holder pass notices dead finalizers and
// queues them; they run at the next safe point (after the collection).
#include <string>
#include <vector>
#include "gc/heap.hpp"
#include "libs/libobj.hpp"
#include "prims/defun.hpp"

namespace el {

struct SymPosObj final : LibObj {
  Value sym = Qnil, pos = Qnil;
  std::string print_desc() const override { return "#<symbol-with-pos>"; }
  Value type_symbol() const override { return Q<"symbol-with-pos">; }
  void trace(Tracer& t) override { t.mark(sym); t.mark(pos); }
};

static SymPosObj* sympos(Value v) { return lib_cast<SymPosObj>(v); }
bool symbol_with_pos_p(Value v) { return sympos(v) != nullptr; }
extern bool symbols_with_pos_enabled_flag;
Value bare_symbol_or_signal(Value v) {
  if (symbols_with_pos_enabled_flag)
    if (SymPosObj* o = sympos(v)) return o->sym;
  wrong_type(Qsymbolp, v);
}
Value symbol_with_pos_sym(Value v) { return sympos(v)->sym; }
// EQ-style view of V: its bare symbol when symbols-with-pos-enabled.
Value maybe_bare_symbol(Value v) {
  if (symbols_with_pos_enabled_flag)
    if (SymPosObj* o = sympos(v)) return o->sym;
  return v;
}
Value symbol_with_pos_pos(Value v) { return sympos(v)->pos; }
Value make_symbol_with_pos(Value sym, Value pos) {
  auto* o = new SymPosObj;
  o->sym = sym;
  o->pos = pos;
  return make_lib(o);
}

// ------------------------------------------------------------ finalizers
struct FinalizerObj;
static std::vector<FinalizerObj*> live_finalizers;
static Value doomed = Qnil;   // finalizers whose functions must run

struct FinalizerObj final : LibObj, WeakHolder {
  Value function = Qnil;
  Value self = Qnil;   // weak back-reference
  bool done = false;
  FinalizerObj() { live_finalizers.push_back(this); }
  ~FinalizerObj() override { std::erase(live_finalizers, this); }
  std::string print_desc() const override { return done ? "#<finalizer used>" : "#<finalizer>"; }
  Value type_symbol() const override { return Q<"finalizer">; }
  void trace(Tracer& t) override { t.mark(function); }
  bool weak_pass(Tracer&) override { return false; }
  void weak_sweep() override {}
};
bool finalizer_done(Value v) {
  auto* f = lib_cast<FinalizerObj>(v);
  return f && f->done;
}

// Called by the GC after marking (before sweep): finalizers that are about
// to die are resurrected onto `doomed' so their functions can run.
void gc_finalizer_pass(Tracer& t) {
  for (FinalizerObj* f : live_finalizers) {
    if (f->done || nilp(f->self) || gc_marked(f->self)) continue;
    // Keep the finalizer (and its function) alive until it has run.
    t.mark(f->self);
    doomed = cons(f->self, doomed);
    t.mark(doomed);
  }
}

// alloc.c run_finalizers: call each doomed finalizer's function once;
// errors are reported with a message, never propagated.
void run_pending_finalizers() {
  static bool running = false;
  if (running || nilp(doomed)) return;
  running = true;
  Value list = doomed;
  doomed = Qnil;
  GcRoot keep(list);
  for (Value l = list; consp(l); l = XCDR(l)) {
    auto* f = lib_cast<FinalizerObj>(XCAR(l));
    if (!f || f->done) continue;
    f->done = true;
    Value fn = f->function;
    f->function = Qnil;
    try {
      size_t d = specpdl.size();
      specbind(Q<"inhibit-quit">, Qt);
      try { funcall_lisp(fn, {}); } catch (...) { unbind_to(d); throw; }
      unbind_to(d);
    } catch (LispSignal& e) {
      Value err = e.err();
      funcall_lisp(Q<"message">, {make_string_auto("finalizer failed: %S"), err});
    } catch (...) {
    }
  }
  running = false;
}

void mark_finalizer_roots(Tracer& t) { t.mark(doomed); }

bool symbols_with_pos_enabled_flag = false;

// lisp.h EQ: with symbols-with-pos-enabled, a symbol with position is eq
// to its bare symbol and to any other position of the same symbol.
bool symbols_with_pos_eq(Value a, Value b) {
  bool pa = symbol_with_pos_p(a), pb = symbol_with_pos_p(b);
  if (!pa && !pb) return false;
  if (!symbols_with_pos_enabled_flag) return false;
  Value sa = pa ? symbol_with_pos_sym(a) : a, sb = pb ? symbol_with_pos_sym(b) : b;
  return symbolp(sa) && sa == sb;
}

EL_INIT(init_symwithpos) {
  staticpro(&doomed);
  // DEFVAR_BOOL in data.c: a forwarded C bool, so let-binding it is cheap
  // and the eq fast path reads a plain flag.
  defvar_bool("symbols-with-pos-enabled", &symbols_with_pos_enabled_flag);
  DEFUN("symbol-with-pos-p", (Value v) -> bool { return symbol_with_pos_p(v); });
  DEFUN("symbol-with-pos-pos", (Value v) -> Value {
    if (!symbol_with_pos_p(v)) wrong_type(Q<"symbol-with-pos-p">, v);
    return symbol_with_pos_pos(v);
  });
  DEFUN("bare-symbol", (Value v) -> Value {
    if (symbol_with_pos_p(v)) return symbol_with_pos_sym(v);
    if (!symbolp(v)) wrong_type(Qsymbolp, v);
    return v;
  });
  DEFUN("remove-pos-from-symbol", (Value v) -> Value {
    return symbol_with_pos_p(v) ? symbol_with_pos_sym(v) : v;
  });
  DEFUN("position-symbol", (Value sym, Value pos) -> Value {
    Value p = pos;
    if (symbol_with_pos_p(pos)) p = symbol_with_pos_pos(pos);
    else if (!fixnump(pos)) wrong_type(Q<"fixnum-or-symbol-with-pos-p">, pos);
    if (symbol_with_pos_p(sym)) sym = symbol_with_pos_sym(sym);
    else if (!symbolp(sym)) wrong_type(Qsymbolp, sym);
    return make_symbol_with_pos(sym, p);
  });
  DEFUN("make-finalizer", (Value function) -> Value {
    auto* f = new FinalizerObj;
    f->function = function;
    Value v = make_lib(f);
    f->self = v;
    return v;
  });
}

}  // namespace el
