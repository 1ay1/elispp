// compiler.hpp — Lisp → resolved closure-tree compiler.
//
// Every form is compiled once into a tree of Nodes whose `ev` pointer is a
// specialised evaluator: lexical variables are resolved to frame slots,
// captured variables to closure cells, core primitives are inlined with
// fixnum fast paths, and calls go straight to their callee's frame on the
// VM stack. No alist environments, no per-eval symbol lookups.
#pragma once
#include "gc/heap.hpp"
#include "runtime/runtime.hpp"
#include <memory>
#include <vector>

namespace el {

struct Frame {
  Value* slots;
  Value* caps;
};

struct Node {
  using Fn = Value (*)(Node*, Frame*);
  Fn ev;
};
inline Value EV(Node* n, Frame* f) { return n->ev(n, f); }

// Bump arena for nodes: every node is trivially destructible.
class Arena {
  std::vector<std::unique_ptr<char[]>> chunks_;
  char* cur_ = nullptr;
  size_t left_ = 0;

 public:
  void* raw(size_t n) {
    n = (n + 15) & ~size_t(15);
    if (n > left_) {
      size_t sz = n > 4096 ? n : 4096;
      chunks_.emplace_back(new char[sz]);
      cur_ = chunks_.back().get();
      left_ = sz;
    }
    void* p = cur_;
    cur_ += n;
    left_ -= n;
    return p;
  }
  template <class T, class... A> T* make(A&&... a) {
    static_assert(std::is_trivially_destructible_v<T>);
    return new (raw(sizeof(T))) T{std::forward<A>(a)...};
  }
  template <class T> T* array(size_t n) {
    T* p = static_cast<T*>(raw(sizeof(T) * (n ? n : 1)));
    for (size_t i = 0; i < n; ++i) new (p + i) T{};
    return p;
  }
};

enum class PMode : uint8_t { Raw, Box, Special };

struct Code : NativeObj {
  int32_t nreq = 0, nopt = 0;
  bool rest = false;
  bool lexical = true;
  bool simple = false;   // fixed arity, all params raw lexicals: inlined call path
  int32_t nslots = 0;
  int32_t nparams = 0;
  std::vector<Value> param_syms;
  std::vector<PMode> param_mode;
  Node* body = nullptr;
  Arena arena;
  std::vector<Value> consts;       // every Value referenced by nodes (GC roots)
  std::vector<Value> own_caps;     // caps for closures compiled from an env alist
  // Per-capture info for env materialization.
  std::vector<Value> cap_syms;
  std::vector<uint8_t> cap_boxed;
  // Rank of each capture's binding in the enclosing scope, innermost first:
  // the order cconv lists a closure's environment in.
  std::vector<int32_t> cap_order;
  Value arglist = Qnil;
  Value body_forms = Qnil;
  // Bytecode functions: shared decoded program + this closure's constants.
  std::shared_ptr<struct BcProgram> bc;
  Value bc_consts = Qnil;
  std::unique_ptr<Node> owned_node;
  void trace(Tracer& t) override {
    t.mark(bc_consts);
    t.mark_range(consts.data(), consts.size());
    t.mark_range(own_caps.data(), own_caps.size());
    t.mark_range(cap_syms.data(), cap_syms.size());
    t.mark_range(param_syms.data(), param_syms.size());
    t.mark(arglist);
    t.mark(body_forms);
  }
};

inline Code* xcode(Value v) { return native_of<Code>(v); }

// Inlined call of a `simple` Code whose args already sit at base[0..n).
// vm_sp == base + n on entry; restored to base on return.
[[gnu::always_inline]] inline Value invoke_simple(Code* code, Value* caps, Value* base, int64_t n, Value self) {
  if (n != code->nreq) [[unlikely]] xsignal2(Qwrong_number_of_arguments, self, make_fixnum(n));
  if (++lisp_eval_depth > max_lisp_eval_depth) [[unlikely]] excessive_nesting();
  check_c_stack();
  if (base + code->nslots > vm_stack_end) [[unlikely]] vm_stack_overflow();
  backtrace_push(self, base, n);
  vm_sp = base + code->nslots;
  Frame fr{base, caps};
  Value r = EV(code->body, &fr);
  vm_sp = base;
  --lisp_eval_depth;
  backtrace_pop();
  return r;
}

// Calls a compiled function. `self` is used only for error reporting.
// in_place: args already sit at the top of the VM stack and may be clobbered.
Value invoke_code(Code* c, Value* caps, Value* args, int64_t n, Value self, bool in_place);
Value call_closure(Value fn, Value* args, int64_t n, bool in_place = false);
Code* ensure_compiled(Value closure);
// Materializes Emacs's `(aref closure 2)` lexical environment.
Value closure_env(Value closure);
Value make_interpreted_closure(Value args, Value body, Value env, Value doc, Value iform);
// EQ-style view of V: its bare symbol when symbols-with-pos-enabled (symwithpos.cpp).
Value maybe_bare_symbol(Value v);

// Compile & run a top-level form. `lexical`: nil (dynamic), t, or an alist.
Value compile_and_eval(Value form, Value lexical);

}  // namespace el
