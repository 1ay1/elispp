// compiler.cpp — scope resolution, closure conversion, node generation.
#include "compiler/nodes.hpp"
#include "editor/buffer.hpp"
#include "prims/defun.hpp"
#include "prims/strings.hpp"
#include <algorithm>
#include <deque>
#include <optional>
#include <unordered_map>
#include <unordered_set>

namespace el {

Value save_state(int which);              // buffer.cpp
void restore_state(int which, Value st);
Code* compile_bytecode(Value fn);         // bytecode.cpp
GcVec temp_codes;                         // keeps uncached re-entrant Codes alive
GcVec deferred_codes;                     // compiled bodies of deferred forms
int expansion_load_block = 0;             // >0: macro expansion ahead of execution

Value Vtoplevel_specials = Qnil;   // file-level (defvar x) declarations (rooted in eval.cpp)
bool is_toplevel_special(Value sym);
extern bool symbols_with_pos_enabled_flag;
static Value strip_code_positions(Value x, int depth);
static bool has_code_positions(Value x, int depth);

namespace {

struct VarRoot;

struct Fix {
  Node* node;        // NVar / NSetVar to patch, or nullptr
  uint8_t family;    // 0 = ref, 1 = set
  bool cap;
  uint8_t* kindp;    // snapshot entry kind, or nullptr
};

struct VarRoot {
  Value sym;
  int32_t serial = 0;   // creation order (binding order in the source)
  bool captured = false, mutated = false, forced_box = false;
  std::vector<Fix> fixes;
  std::vector<std::pair<Code*, int32_t>> cap_fix;
  bool boxed() const { return forced_box || (captured && mutated); }
};

struct Bind {
  Value sym;
  VarRoot* root;   // nullptr => locally special marker
  bool cap;
  int32_t idx;
  bool from_env = false;   // special entry of the root's base_env
};

struct Ctx {
  Ctx* parent;
  Code* code;
  bool lexical;
  std::vector<Bind> binds;
  std::vector<Bind> caps;
  std::vector<std::pair<uint8_t, int32_t>> cap_src;
  bool ahead = false;   // compiling code that is not executing yet (a function body)
  // Body of a closure that Emacs's cconv-make-interpreted-closure would have
  // macroexpanded once at creation (it captures lexical variables).
  bool cconv_expanded = false;
  // Root only: the interpreter environment this code runs in (eval's LEXICAL
  // list, a closure's env); nil means (t).
  Value base_env = Qnil;
  int32_t next_slot = 0;
  int32_t max_slot = 0;
  int32_t alloc(int32_t n) {
    int32_t b = next_slot;
    next_slot += n;
    if (next_slot > max_slot) max_slot = next_slot;
    return b;
  }
};

struct Compiler {
  std::deque<VarRoot> roots;
  bool lazy_macros = false;   // expand macros at run time (re-entrant compilation)
  // Symbols whose function cell code compiled ahead of time sets (defun,
  // defmacro, defalias, fset with a quoted name).  The interpreter expands a
  // macro call when it evaluates it, so a call to one of these that runs after
  // the redefinition must see the new definition: such calls are deferred.
  std::vector<Value> redefined;
  void note_redefinition(Value form) {
    if (!consp(form) || !symbolp(XCAR(form))) return;
    Value h = XCAR(form);
    Value a = consp(XCDR(form)) ? XCAR(XCDR(form)) : Qnil;
    if (h == Q<"defun"> || h == Q<"defmacro"> || h == Q<"define-inline">) {
      if (symbolp(a) && !nilp(a)) redefined.push_back(a);
    } else if (h == Q<"defalias"> || h == Q<"fset">) {
      if (consp(a) && XCAR(a) == Qquote && consp(XCDR(a)) && symbolp(XCAR(XCDR(a))))
        redefined.push_back(XCAR(XCDR(a)));
    }
  }
  bool is_redefined(Value sym) const {
    return std::find(redefined.begin(), redefined.end(), sym) != redefined.end();
  }
  // In code that executes as soon as it is compiled (top level, `eval'),
  // only the outermost form is expanded eagerly. Nested macro calls are
  // deferred until execution reaches them, reproducing the interpreter's
  // expansion order (macros whose expansion has side effects, such as
  // `eval-and-compile', depend on it).
  int expand_now = 0;
  // Local exits (nodes.hpp local_exit): the catches with a written-out tag
  // around the form being compiled, those from exit_base on in reach of it;
  // and whether a local throw may be right here (compile_form's PATH).
  struct ExitTag { Value tag; int32_t id; int32_t hits; VarRoot* root = nullptr; };
  std::vector<ExitTag> exit_tags;
  size_t exit_base = 0;
  bool exit_ok = false;
  // Real calls compiled so far: a special form whose subtree adds one gets
  // a backtrace frame (NSpecialFrame).
  uint64_t ncalls = 0;
  // While compiling a backquote expansion that Emacs would re-expand at every
  // evaluation: the conses of the source form (shared, not copied).
  std::unordered_set<uint64_t>* bq_src = nullptr;
  static bool expanded_once(Ctx* c) {
    for (Ctx* x = c; x; x = x->parent)
      if (x->cconv_expanded) return true;
    return false;
  }
  // A quoted list built by backquote-process: copied at each evaluation,
  // except for the source conses it contains.
  Node* fresh_konst(Ctx* c, Value v) {
    Value keep = Qnil;
    std::vector<Value> todo{v};
    while (!todo.empty()) {
      Value x = todo.back();
      todo.pop_back();
      if (!consp(x)) continue;
      if (bq_src->count(x.bits)) { keep = cons(x, keep); continue; }
      todo.push_back(XCAR(x));
      todo.push_back(XCDR(x));
    }
    return A(c).make<NFreshConst>(NFreshConst{{NFreshConst::run}, K(c, v), K(c, keep)});
  }

  Arena& A(Ctx* c) { return c->code->arena; }
  Value K(Ctx* c, Value v) {
    if (!fixnump(v) && !(v == Qnil) && !(v == Qt)) c->code->consts.push_back(v);
    return v;
  }

  VarRoot* new_root(Value sym) {
    roots.emplace_back();
    roots.back().sym = sym;
    roots.back().serial = ++root_serial;
    return &roots.back();
  }
  int32_t root_serial = 0;

  static void finalize(VarRoot* r) {
    bool b = r->boxed();
    for (Fix& f : r->fixes) {
      uint8_t k = f.cap ? (b ? AK_CapBox : AK_CapRaw) : (b ? AK_LocalBox : AK_LocalRaw);
      if (f.kindp) *f.kindp = k;
      if (f.node) {
        if (f.family == 0) f.node->ev = NVar::for_kind(k);
        else f.node->ev = NSetVar::for_kind(k);
      }
    }
    for (auto& [code, j] : r->cap_fix) code->cap_boxed[j] = b;
    r->fixes.clear();
  }

  std::optional<Bind> resolve(Ctx* c, Value sym) {
    for (auto it = c->binds.rbegin(); it != c->binds.rend(); ++it)
      if (it->sym == sym) {
        if (!it->root) return std::nullopt;
        return *it;
      }
    for (Bind& b : c->caps)
      if (b.sym == sym) return b;
    if (!c->parent) return std::nullopt;
    auto pb = resolve(c->parent, sym);
    if (!pb) return std::nullopt;
    pb->root->captured = true;
    int32_t j = int32_t(c->caps.size());
    c->caps.push_back({sym, pb->root, true, j});
    c->cap_src.push_back({uint8_t(pb->cap), pb->idx});
    return c->caps.back();
  }

  bool locally_special(Ctx* c, Value sym) {
    for (Ctx* x = c; x; x = x->parent)
      for (Bind& b : x->binds)
        if (!b.root && b.sym == sym) return true;
    return is_toplevel_special(sym);
  }

  bool binds_dynamically(Ctx* c, Value sym) {
    return !c->lexical || xsymbol(sym)->special || locally_special(c, sym);
  }

  Node* konst(Ctx* c, Value v) { return A(c).make<NConst>(NConst{{NConst::run}, K(c, v)}); }

  Node* var_ref(Ctx* c, Value sym) {
    if (sym == Qnil || sym == Qt) return konst(c, sym);
    Symbol* s = xsymbol(sym);
    if (s->interned == 1 && symbol_name(sym).starts_with(':')) return konst(c, sym);
    if (c->lexical) {
      if (auto b = resolve(c, sym)) {
        auto* n = A(c).make<NVar>(NVar{{nullptr}, b->idx});
        n->ev = NVar::for_kind(b->cap ? AK_CapBox : AK_LocalRaw);
        b->root->fixes.push_back({n, 0, b->cap, nullptr});
        return n;
      }
    }
    return A(c).make<NDyn>(NDyn{{NDyn::run}, K(c, sym)});
  }

  Node* var_set(Ctx* c, Value sym, Node* val) {
    if (!symbolp(sym)) wrong_type(Qsymbolp, sym);
    if (c->lexical) {
      if (auto b = resolve(c, sym)) {
        b->root->mutated = true;
        auto* n = A(c).make<NSetVar>(NSetVar{{nullptr}, b->idx, val});
        n->ev = NSetVar::for_kind(b->cap ? AK_CapBox : AK_LocalRaw);
        b->root->fixes.push_back({n, 1, b->cap, nullptr});
        return n;
      }
    }
    return A(c).make<NSetDyn>(NSetDyn{{NSetDyn::run}, K(c, sym), val});
  }

  Node* body(Ctx* c, Value forms, bool scoped = false) {
    std::vector<Node*> xs;
    size_t mark = c->binds.size();
    const bool path = exit_ok;   // (each form of it may be where a local throw is, or passes)
    for (Value l = forms; consp(l); l = XCDR(l)) {
      if (c->ahead) note_redefinition(XCAR(l));
      xs.push_back(compile(c, XCAR(l)));
    }
    // (defvar x) markers are scoped to the enclosing body.
    if (scoped)
      while (c->binds.size() > mark && !c->binds.back().root) c->binds.pop_back();
    if (xs.empty()) return konst(c, Qnil);
    if (xs.size() == 1) return xs[0];
    Node** arr = A(c).array<Node*>(xs.size());
    std::copy(xs.begin(), xs.end(), arr);
    return A(c).make<NProgn>(NProgn{{path ? NProgn::run_exit : NProgn::run}, int32_t(xs.size()), arr});
  }

  /// LAST_EXITS: the last of FORMS is where a local throw may be (`and', `or':
  /// the value of the others is looked at).
  Node** nodes(Ctx* c, Value forms, int32_t* count, bool last_exits = false) {
    std::vector<Node*> xs;
    for (Value l = forms; consp(l); l = XCDR(l)) {
      exit_ok = last_exits && !consp(XCDR(l));
      xs.push_back(compile(c, XCAR(l)));
    }
    exit_ok = false;
    Node** arr = A(c).array<Node*>(xs.size());
    std::copy(xs.begin(), xs.end(), arr);
    *count = int32_t(xs.size());
    return arr;
  }

  // ------------------------------------------------------------ special forms
  Node* c_let(Ctx* c, Value args, bool seq, bool path) {
    Value bindings = car(args);
    Value bodyf = cdr(args);
    std::vector<Value> syms;
    std::vector<Value> inits;
    if (!nilp(bindings) && !consp(bindings)) wrong_type(Qlistp, bindings);
    Value slow = bindings;
    size_t cnt = 0;
    for (Value l = bindings; consp(l); l = XCDR(l)) {
      if ((++cnt & 1) == 0) {
        slow = XCDR(slow);
        if (slow == XCDR(l)) xsignal1(intern("circular-list"), bindings);
      }
      Value b = XCAR(l);
      if (symbolp(b)) { syms.push_back(b); inits.push_back(Qnil); }
      else if (consp(b)) {
        Value s = XCAR(b);
        check_symbol(s);
        Value rest = XCDR(b);
        if (consp(rest) && !nilp(XCDR(rest)))
          error("`let' bindings can have only one value-form");
        syms.push_back(s);
        inits.push_back(consp(rest) ? XCAR(rest) : Qnil);
      } else wrong_type(Qsymbolp, b);
    }
    int32_t n = int32_t(syms.size());
    if (n == 0) { exit_ok = path; return body(c, bodyf); }
    int32_t base = c->alloc(n);
    size_t mark = c->binds.size();
    auto* node = A(c).make<NLet>();
    node->ev = NLet::run;
    node->n = n;
    node->sequential = seq;
    node->vals = A(c).array<Node*>(n);
    node->slots = A(c).array<int32_t>(n);
    node->mode = A(c).array<PMode>(n);
    node->syms = A(c).array<Value>(n);
    std::vector<VarRoot*> rs(n, nullptr);
    auto bind_one = [&](int32_t i) {
      Value s = syms[i];
      node->syms[i] = K(c, s);
      node->slots[i] = base + i;
      if (s == Qnil || s == Qt || (xsymbol(s)->interned == 1 && symbol_name(s).starts_with(':')))
        xsignal1(Qsetting_constant, s);
      if (binds_dynamically(c, s)) {
        node->mode[i] = PMode::Special;
        node->any_special = true;
      } else {
        rs[i] = new_root(s);
        c->binds.push_back({s, rs[i], false, base + i});
      }
    };
    for (int32_t i = 0; i < n; ++i) {
      node->vals[i] = compile(c, inits[i]);
      if (seq) bind_one(i);
    }
    if (!seq)
      for (int32_t i = 0; i < n; ++i) bind_one(i);
    exit_ok = path;
    node->body = body(c, bodyf);
    exit_ok = false;
    for (int32_t i = 0; i < n; ++i)
      if (rs[i]) {
        node->mode[i] = rs[i]->boxed() ? PMode::Box : PMode::Raw;
        finalize(rs[i]);
      }
    c->binds.resize(mark);
    c->next_slot = base;
    if (n == 1 && node->mode[0] == PMode::Raw)
      return A(c).make<NLet1>(NLet1{{NLet1::run}, node->slots[0], node->vals[0], node->body, node->syms[0]});
    return node;
  }

  Node* c_cond(Ctx* c, Value clauses, bool path) {
    int32_t n = 0;
    for (Value l = clauses; consp(l); l = XCDR(l)) ++n;
    auto* node = A(c).make<NCond>(NCond{{NCond::run}, n, A(c).array<Node*>(n), A(c).array<Node*>(n)});
    int32_t i = 0;
    for (Value l = clauses; consp(l); l = XCDR(l), ++i) {
      Value cl = XCAR(l);
      if (!consp(cl)) {
        if (nilp(cl)) { node->tests[i] = konst(c, Qnil); continue; }
        wrong_type(Qlistp, cl);
      }
      node->tests[i] = compile(c, XCAR(cl));
      exit_ok = path;
      node->bodies[i] = consp(XCDR(cl)) ? body(c, XCDR(cl)) : nullptr;
      exit_ok = false;
    }
    return node;
  }

  Node* c_condition_case(Ctx* c, Value args, bool path) {
    Value var = car(args);
    check_symbol(var);
    Value bodyform = car(cdr(args));
    Value hs = cdr(cdr(args));
    auto* node = A(c).make<NCondCase>();
    node->ev = NCondCase::run;
    // (a :success handler runs after the body: a local exit must not pass it)
    bool success = false;
    for (Value l = hs; consp(l); l = XCDR(l)) if (consp(XCAR(l)) && XCAR(XCAR(l)) == Qksuccess) success = true;
    exit_ok = path && !success;
    node->body = compile(c, bodyform);
    exit_ok = false;
    node->slot = -1;
    node->var = K(c, var);
    VarRoot* root = nullptr;
    size_t mark = c->binds.size();
    int32_t slot = -1;
    if (!nilp(var)) {
      slot = c->alloc(1);
      node->slot = slot;
      if (binds_dynamically(c, var)) node->mode = PMode::Special;
      else {
        root = new_root(var);
        c->binds.push_back({var, root, false, slot});
      }
    }
    std::vector<Value> conds;
    std::vector<Node*> bodies;
    Value specs = Qnil;
    for (Value l = hs; consp(l); l = XCDR(l)) {
      Value h = XCAR(l);
      if (!consp(h) && !nilp(h)) error("Invalid condition handler: %s", "?");
      Value cond = car(h);
      if (cond == Qksuccess) { node->success = body(c, cdr(h)); continue; }
      conds.push_back(cond);
      specs = cons(cond, specs);
      exit_ok = path;
      bodies.push_back(body(c, cdr(h)));
      exit_ok = false;
    }
    node->specs = K(c, specs);
    node->nh = int32_t(conds.size());
    node->conds = A(c).array<Value>(conds.size());
    node->hbodies = A(c).array<Node*>(bodies.size());
    for (size_t i = 0; i < conds.size(); ++i) {
      node->conds[i] = K(c, conds[i]);
      node->hbodies[i] = bodies[i];
    }
    if (root) {
      node->mode = root->boxed() ? PMode::Box : PMode::Raw;
      finalize(root);
    }
    c->binds.resize(mark);
    if (slot >= 0) c->next_slot = slot;
    return node;
  }

  Node* c_defvar(Ctx* c, Value args, bool is_const) {
    Value sym = car(args);
    check_symbol(sym);
    Value rest = cdr(args);
    if (!is_const && nilp(rest)) {
      // (defvar x): locally special for the rest of the scope / file.
      if (!c->parent && std::all_of(c->binds.begin(), c->binds.end(), [](const Bind& b) { return !b.root; })) {
        if (!is_toplevel_special(sym)) Vtoplevel_specials = cons(sym, Vtoplevel_specials);
      }
      c->binds.push_back({sym, nullptr, false, 0});
      return konst(c, sym);
    }
    if (is_const && nilp(rest)) xsignal2(Qwrong_number_of_arguments, Qdefconst_sym(), make_fixnum(1));
    xsymbol(sym)->special = true;
    Value doc = car(cdr(rest));
    auto* node = A(c).make<NDefvar>();
    node->ev = NDefvar::run;
    node->sym = K(c, sym);
    node->val = compile(c, car(rest));
    node->doc = nilp(doc) ? nullptr : konst(c, doc);
    node->is_const = is_const;
    return node;
  }
  static Value Qdefconst_sym() { return intern("defconst"); }

  // Parse a lambda list into code signature.
  void parse_arglist(Ctx* inner, Value arglist, std::vector<Value>& params) {
    Code* code = inner->code;
    int state = 0;  // 0 req, 1 opt, 2 rest
    for (Value l = arglist; consp(l); l = XCDR(l)) {
      Value a = XCAR(l);
      if (!symbolp(a)) xsignal1(Qinvalid_function, arglist);
      if (a == Qand_optional) { if (state != 0) xsignal1(Qinvalid_function, arglist); state = 1; continue; }
      if (a == Qand_rest) { if (state == 2) xsignal1(Qinvalid_function, arglist); state = 2; continue; }
      if (state == 0) ++code->nreq;
      else if (state == 1) ++code->nopt;
      else {
        if (code->rest) xsignal1(Qinvalid_function, arglist);
        code->rest = true;
      }
      params.push_back(a);
    }
    if (state == 2 && !code->rest) xsignal1(Qinvalid_function, arglist);
  }

  // Compile a lambda body into `code`; parent may be null.
  void compile_function(Ctx& inner, Value arglist, Value bodyf, Value iform = Qnil) {
    Code* code = inner.code;
    code->arglist = arglist;
    code->body_forms = bodyf;
    code->lexical = inner.lexical;
    std::vector<Value> params;
    parse_arglist(&inner, arglist, params);
    int32_t np = int32_t(params.size());
    code->nparams = np;
    inner.alloc(np);
    std::vector<VarRoot*> rs(np, nullptr);
    code->param_syms.assign(params.begin(), params.end());
    code->param_mode.assign(np, PMode::Raw);
    for (int32_t i = 0; i < np; ++i) {
      Value s = params[i];
      // eval.c funcall_lambda: a lexical closure binds every parameter
      // lexically, even one named after a special variable (bug#47552).
      if (!inner.lexical) code->param_mode[i] = PMode::Special;
      else {
        rs[i] = new_root(s);
        inner.binds.push_back({s, rs[i], false, i});
      }
    }
    code->body = body(&inner, bodyf);
    // cconv: the interactive spec is evaluated in the closure's environment
    // (callint.c), so its free variables must be captured too.  The spec is
    // compiled only for that effect, outside the parameters' scope.
    if (consp(iform) && consp(XCDR(iform)) && !stringp(XCAR(XCDR(iform)))) {
      std::vector<Bind> saved(inner.binds);
      inner.binds.erase(std::remove_if(inner.binds.begin(), inner.binds.end(),
                                       [](const Bind& b) { return b.root && b.idx >= 0; }),
                        inner.binds.end());
      (void)body(&inner, XCDR(iform));
      inner.binds = std::move(saved);
    }
    for (int32_t i = 0; i < np; ++i)
      if (rs[i]) {
        code->param_mode[i] = rs[i]->boxed() ? PMode::Box : PMode::Raw;
        finalize(rs[i]);
      }
    code->nslots = inner.max_slot;
    code->simple = !code->rest && code->nopt == 0 &&
                   std::all_of(code->param_mode.begin(), code->param_mode.end(), [](PMode m) { return m == PMode::Raw; });
  }

  static bool any_visible_lexical(Ctx* c) {
    if (!c->lexical) return false;
    for (Ctx* x = c; x; x = x->parent) {
      if (!x->caps.empty()) return true;
      for (const Bind& b : x->binds)
        if (b.root) return true;
    }
    return false;
  }

  // eval.c Vinternal_interpreter_environment at C, for code with no visible
  // lexical variable: the base env, then file-level and local (defvar X)
  // declarations, innermost first.
  static Value special_env(Ctx* c, bool toplevel = true) {
    Ctx* root = c;
    while (root->parent) root = root->parent;
    Value env = consp(root->base_env) ? root->base_env : list1(Qt);
    GcRoot keep(env);
    std::vector<Value> syms;
    if (toplevel)
      for (Value l = Vtoplevel_specials; consp(l); l = XCDR(l)) syms.push_back(XCAR(l));
    std::reverse(syms.begin(), syms.end());
    std::vector<Ctx*> chain;
    for (Ctx* x = c; x; x = x->parent) chain.push_back(x);
    for (auto it = chain.rbegin(); it != chain.rend(); ++it)
      for (const Bind& b : (*it)->binds)
        if (!b.root && !b.from_env) syms.push_back(b.sym);
    for (Value s : syms)
      if (nilp(memq_value(s, env))) env = cons(s, env);
    return env;
  }

  Node* c_lambda(Ctx* c, Value lam) {
    // lam = (lambda ARGS . BODY)
    Value rest = cdr(lam);
    Value arglist = car(rest);
    Value cdrv = cdr(rest);
    Value doc = Qnil, iform = Qnil;
    Node* docform = nullptr;
    if (consp(cdrv)) {
      Value d = XCAR(cdrv);
      if (stringp(d)) {
        if (!nilp(XCDR(cdrv))) { doc = d; cdrv = XCDR(cdrv); }
      } else if (consp(d) && XCAR(d) == Qkdocumentation) {
        docform = compile(c, car(XCDR(d)));
        cdrv = XCDR(cdrv);
      }
    }
    if (consp(cdrv)) {
      Value i = XCAR(cdrv);
      if (consp(i) && XCAR(i) == Qinteractive) {
        iform = i;   // whole (interactive ...) form; slot 5 derived at closure creation
        cdrv = XCDR(cdrv);
      }
    }
    if (nilp(cdrv)) cdrv = list1(Qnil);
    // cconv-make-interpreted-closure: a body starting with the marker
    // :closure-dont-trim-context (and more forms) keeps its whole lexical
    // context; the marker itself is dropped.
    bool keep_context = false;
    if (consp(cdrv) && XCAR(cdrv) == Q<":closure-dont-trim-context"> && consp(XCDR(cdrv))) {
      cdrv = XCDR(cdrv);
      keep_context = true;
    }

    // No lexical variable is visible: nothing to capture, so defer compiling
    // the body until the first call (like Emacs, which never touches a
    // function body before it runs). Most `defun`s take this path.
    if (!any_visible_lexical(c)) {
      auto* node = A(c).make<NMakeClosure>();
      node->ev = NMakeClosure::run;
      node->code = Qnil;
      node->ncap = 0;
      node->arglist = K(c, arglist);
      node->body = K(c, cdrv);
      node->doc = K(c, doc);
      node->iform = K(c, iform);
      node->docform = docform;
      node->lexical = c->lexical;
      // Like Emacs's interpreter env: (SPECIAL... t). Locally special vars
      // ((defvar x) earlier in the file/scope) stay dynamic in the body.
      Value env = list1(Qt);
      GcRoot keepenv(env);
      if (c->lexical) {
        env = special_env(c);
        // cconv-make-interpreted-closure: declarations recorded by the
        // enclosing macroexpansion (macroexp--dynvars) are dynamic too.
        static Value dynvars = intern("macroexp--dynvars");
        Value dv = find_symbol_value(dynvars);
        if (dv != Qunbound)
          for (Value l = dv; consp(l); l = XCDR(l))
            if (symbolp(XCAR(l)) && nilp(memq_value(XCAR(l), env))) env = cons(XCAR(l), env);
      }
      node->env = K(c, env);
      return node;
    }

    Code* code = new Code;
    Value cv = make_native(PVec::Other, code);
    K(c, cv);
    Ctx inner{c, code, c->lexical, {}, {}, {}};
    inner.ahead = true;
    inner.cconv_expanded = true;   // captures lexical variables
    compile_function(inner, arglist, cdrv, iform);
    if (keep_context) {
      // Reference every visible lexical variable so it is captured.
      std::vector<Value> seen;
      for (Ctx* x = c; x; x = x->parent) {
        for (auto it = x->binds.rbegin(); it != x->binds.rend(); ++it)
          if (it->root && std::find(seen.begin(), seen.end(), it->sym) == seen.end()) seen.push_back(it->sym);
        for (auto it = x->caps.rbegin(); it != x->caps.rend(); ++it)
          if (std::find(seen.begin(), seen.end(), it->sym) == seen.end()) seen.push_back(it->sym);
      }
      std::vector<Bind> saved(inner.binds);
      inner.binds.clear();
      for (Value s : seen) (void)var_ref(&inner, s);
      inner.binds = std::move(saved);
    }
    int32_t ncap = int32_t(inner.caps.size());
    auto* node = A(c).make<NMakeClosure>();
    node->ev = NMakeClosure::run;
    node->code = cv;
    node->ncap = ncap;
    node->src_cap = A(c).array<uint8_t>(ncap);
    node->src_idx = A(c).array<int32_t>(ncap);
    code->cap_syms.resize(ncap);
    code->cap_boxed.assign(ncap, 0);
    code->cap_order.assign(ncap, 0);
    {
      // An env alist lists bindings innermost first; bindings are created in
      // scope order, so a later-created root is an inner (or later) one.
      for (int32_t j = 0; j < ncap; ++j) {
        VarRoot* r = inner.caps[j].root;
        code->cap_order[j] = r ? -r->serial : INT32_MAX;
      }
    }
    for (int32_t j = 0; j < ncap; ++j) {
      node->src_cap[j] = inner.cap_src[j].first;
      node->src_idx[j] = inner.cap_src[j].second;
      code->cap_syms[j] = inner.caps[j].sym;
      VarRoot* r = inner.caps[j].root;
      if (r->fixes.empty() && r->cap_fix.empty() && false) {}
      r->cap_fix.push_back({code, j});
      code->cap_boxed[j] = r->boxed();
    }
    node->arglist = K(c, arglist);
    node->body = K(c, cdrv);
    node->doc = K(c, doc);
    node->iform = K(c, iform);
    node->docform = docform;
    node->lexical = c->lexical;
    node->env = Qnil;
    return node;
  }

  Node* c_function(Ctx* c, Value args) {
    Value f = car(args);
    if (!nilp(cdr(args))) xsignal2(Qwrong_number_of_arguments, Qfunction, make_fixnum(list_length(args)));
    if (consp(f) && XCAR(f) == Qlambda) return c_lambda(c, f);
    return konst(c, f);
  }

  // ------------------------------------------------------------ calls
  using Maker = Node* (*)(Compiler&, Ctx*, Value args, int32_t n);
  struct InlineSpec { Value fn; int32_t arity; Maker make; };
  static std::unordered_map<uint64_t, InlineSpec>& inlines() {
    static std::unordered_map<uint64_t, InlineSpec> m;
    return m;
  }

  Node* c_call(Ctx* c, Value form) {
    Value head = XCAR(form);
    Value args = XCDR(form);
    int32_t n = 0;
    for (Value l = args; consp(l); l = XCDR(l)) ++n;
    if (symbolp(head)) {
      auto& in = inlines();
      // (`not' is an alias of `null' once subr.el is loaded: inlined as what it names.
      // Any other alias may be pointed elsewhere later, and is looked up when it is called.)
      Value named = head;
      if (head == Q<"not"> && xsymbol(head)->function == Q<"null">) named = Q<"null">;
      auto it = in.find(named.bits);
      if (it != in.end() && xsymbol(named)->function == it->second.fn &&
          (it->second.arity < 0 || it->second.arity == n)) {
        if (Node* r = it->second.make(*this, c, args, n)) return r;
      }
      if (head == Qfuncall && n >= 1) {
        ++ncalls;
        auto* node = A(c).make<NFuncall>();
        node->ev = NFuncall::run;
        node->fn = compile(c, XCAR(args));
        node->args = nodes(c, XCDR(args), &node->n);
        return node;
      }
      auto* node = A(c).make<NCallSym>();
      ++ncalls;
      node->ev = NCallSym::run;
      node->sym = K(c, head);
      node->args = nodes(c, args, &node->n);
      node->form = K(c, form);
      node->lexical = c->lexical;
      Value fn = xsymbol(head)->function;
      bool known = !nilp(fn) && !(consp(fn) && XCAR(fn) == Qautoload);
      if (!known && c->lexical) make_snapshot(c, node);
      if (c->lexical && !nilp(get(head, Q<"elispp--record-lexenv">))) [[unlikely]] {
        if (known) make_snapshot(c, node);
        return A(c).make<NCallRec>(NCallRec{{NCallRec::run}, node, node, K(c, args)});
      }
      return node;
    }
    if (consp(head) && XCAR(head) == Qlambda) {
      auto* node = A(c).make<NFuncall>();
      node->ev = NFuncall::run;
      node->fn = c_lambda(c, head);
      node->args = nodes(c, args, &node->n);
      return node;
    }
    if ((consp(head) && XCAR(head) == Qclosure) || closurep(head) || pvecp(head, PVec::Subr)) {
      auto* node = A(c).make<NFuncall>();
      node->ev = NFuncall::run;
      node->fn = konst(c, head);
      node->args = nodes(c, args, &node->n);
      return node;
    }
    return A(c).make<NSignalInvalid>(NSignalInvalid{{NSignalInvalid::run}, K(c, head)});
  }

  void make_snapshot(Ctx* c, NCallSym* node) {
    std::vector<Bind> vis;
    auto seen = [&](Value s) {
      for (auto& b : vis) if (b.sym == s) return true;
      return false;
    };
    for (auto it = c->binds.rbegin(); it != c->binds.rend(); ++it)
      if (!seen(it->sym)) vis.push_back(*it);
    for (Bind& b : c->caps)
      if (!seen(b.sym)) vis.push_back(b);
    std::erase_if(vis, [](const Bind& b) { return !b.root; });
    node->nsnap = int32_t(vis.size());
    node->snap = A(c).array<SnapEntry>(vis.size());
    for (size_t i = 0; i < vis.size(); ++i) {
      SnapEntry& e = node->snap[i];
      e.sym = vis[i].sym;
      e.idx = vis[i].idx;
      e.kind = vis[i].cap ? AK_CapBox : AK_LocalRaw;
      vis[i].root->fixes.push_back({nullptr, 0, vis[i].cap, &e.kind});
    }
  }

  // ------------------------------------------------------------ dispatcher
  // eval.c eval_sub records every interpreted special form in the
  // backtrace; elispp does it for those that contain a call (anything else
  // cannot observe the frame).
  Node* compile(Ctx* c, Value form) {
    // what FORM's own compilation makes of exit_ok is its own: the next form
    // beside it starts from what the form around them set
    struct Keep { bool& at; bool was; ~Keep() { at = was; } } keep{exit_ok, exit_ok};
    if (consp(form) && symbolp(XCAR(form)) && !(XCAR(form) == Qquote) && !(XCAR(form) == Qfunction)) {
      Value fn = xsymbol(XCAR(form))->function;
      if (subrp(fn) && xsubr(fn)->max_args == UNEVALLED) [[unlikely]] {
        uint64_t before = ncalls;
        Node* n = compile_form(c, form);
        if (ncalls == before) return n;
        return A(c).make<NSpecialFrame>(NSpecialFrame{{NSpecialFrame::run}, n, K(c, XCAR(form)), K(c, XCDR(form))});
      }
    }
    return compile_form(c, form);
  }
  Node* compile_form(Ctx* c, Value form) {
    const bool top = expand_now > 0;
    expand_now = 0;
    // PATH: a local throw may be this form, or be in the parts of it that
    // pass one on (nodes.hpp local_exit).  Nothing else of it may.
    const bool path = exit_ok;
    exit_ok = false;
    for (;;) {
      if (symbolp(form)) return var_ref(c, form);
      if (!consp(form)) return konst(c, form);
      Value head = XCAR(form);
      Value args = XCDR(form);
      if (symbolp(head)) {
        if (head == Qquote) {
          if (!consp(args) || !nilp(XCDR(args)))
            xsignal2(Qwrong_number_of_arguments, Qquote, make_fixnum(list_length(args)));
          if (bq_src && consp(XCAR(args)) && !bq_src->count(XCAR(args).bits)) return fresh_konst(c, XCAR(args));
          return konst(c, XCAR(args));
        }
        if (head == Qfunction) return c_function(c, args);
        if (head == S.progn || head == S.inline_) { exit_ok = path; return body(c, args, false); }
        if (head == S.if_) {
          int64_t n = list_length(args);
          if (n < 2) xsignal2(Qwrong_number_of_arguments, S.if_, make_fixnum(n));
          Node* cn = compile(c, XCAR(args));
          exit_ok = path;
          Node* tn = compile(c, XCAR(XCDR(args)));
          Node* en = body(c, XCDR(XCDR(args)));
          return A(c).make<NIf>(NIf{{NIf::run}, cn, tn, en});
        }
        if (head == S.setq) {
          int64_t n = list_length(args);
          if (n & 1) xsignal2(Qwrong_number_of_arguments, S.setq, make_fixnum(n));
          if (n == 0) return konst(c, Qnil);
          std::vector<Node*> xs;
          for (Value l = args; consp(l); l = XCDR(XCDR(l)))
            xs.push_back(var_set(c, XCAR(l), compile(c, XCAR(XCDR(l)))));
          if (xs.size() == 1) return xs[0];
          Node** arr = A(c).array<Node*>(xs.size());
          std::copy(xs.begin(), xs.end(), arr);
          return A(c).make<NProgn>(NProgn{{NProgn::run}, int32_t(xs.size()), arr});
        }
        if (head == S.let || head == S.letstar) {
          if (c->ahead) {
            Value b = car(args);
            bool bad = !nilp(b) && !consp(b);
            Value slow = b;
            for (size_t k = 1; !bad && consp(b); b = XCDR(b), ++k)
              if (!(k & 1) && (slow = XCDR(slow)) == XCDR(b)) bad = true;
            if (bad) return deferred(c, form);
          }
          return c_let(c, args, head == S.letstar, path);
        }
        if (head == S.cond) return c_cond(c, args, path);
        if (head == S.and_) {
          if (nilp(args)) return konst(c, Qt);
          auto* n = A(c).make<NAnd>();
          n->ev = NAnd::run;
          n->xs = nodes(c, args, &n->n, path);
          return n;
        }
        if (head == S.or_) {
          if (nilp(args)) return konst(c, Qnil);
          auto* n = A(c).make<NOr>();
          n->ev = NOr::run;
          n->xs = nodes(c, args, &n->n, path);
          return n;
        }
        if (head == S.while_) {
          if (!consp(args)) xsignal2(Qwrong_number_of_arguments, S.while_, make_fixnum(0));
          Node* cn = compile(c, XCAR(args));
          exit_ok = path;
          Node* bn = body(c, XCDR(args));
          return A(c).make<NWhile>(NWhile{{path ? NWhile::run_exit : NWhile::run}, cn, bn});
        }
        if (head == S.prog1) {
          if (!consp(args)) xsignal2(Qwrong_number_of_arguments, S.prog1, make_fixnum(0));
          Node* a = compile(c, XCAR(args));
          exit_ok = path;
          Node* b = body(c, XCDR(args));
          return A(c).make<NProg1>(NProg1{{NProg1::run}, a, b});
        }
        if (head == S.catch_) {
          Node* t = compile(c, car(args));
          // a tag that is written out: throws to it from its own body can be local exits.
          // So can those of a `cl-block' as eager macroexpansion leaves it: its tag is a
          // fresh cons in a variable nothing else names, (let ((--cl-block-NAME-- (cons ...))) (catch --cl-block-NAME-- ...))
          Value tagf = car(args);
          VarRoot* tagvar = nullptr;
          if (symbolp(tagf) && !nilp(tagf) && symbol_name(tagf).starts_with("--cl-block-"))
            if (auto b = resolve(c, tagf)) tagvar = b->root;
          const bool known = tagvar || (consp(tagf) && XCAR(tagf) == Qquote && consp(XCDR(tagf)) && symbolp(XCAR(XCDR(tagf))));
          if (!known) return A(c).make<NCatch>(NCatch{{NCatch::run}, t, body(c, cdr(args))});
          static int32_t ids = 0;
          const size_t base = exit_base;
          if (!path) exit_base = exit_tags.size();   // (the catches further out are not reached from in here)
          exit_tags.push_back({tagvar ? tagf : XCAR(XCDR(tagf)), ++ids, 0, tagvar});
          exit_ok = true;
          Node* b;
          try {
            b = body(c, cdr(args));
          } catch (...) {
            exit_tags.pop_back();
            exit_base = base;
            throw;
          }
          const ExitTag mine = exit_tags.back();
          exit_tags.pop_back();
          exit_base = base;
          auto* node = A(c).make<NCatch>(NCatch{{NCatch::run}, t, b});
          node->id = mine.hits ? mine.id : 0;
          return node;
        }
        if (head == S.unwind_protect) {
          Node* b = compile(c, car(args));
          Node* u = body(c, cdr(args));
          return A(c).make<NUnwind>(NUnwind{{NUnwind::run}, b, u});
        }
        if (head == S.condition_case) return c_condition_case(c, args, path);
        if (head == S.defvar) return c_defvar(c, args, false);
        if (head == S.defconst) return c_defvar(c, args, true);
        if (head == Qinteractive) return konst(c, Qnil);
        if (head == S.save_excursion || head == S.save_restriction || head == S.save_current_buffer) {
          exit_ok = path;
          return c_save(c, head, args);
        }
        // (throw 'TAG VALUE) to a catch of that tag which is in sight
        if (path && (head == Q<"throw"> || head == Q<"cl--block-throw">) && consp(args) && consp(XCDR(args)) &&
            nilp(XCDR(XCDR(args)))) {
          const Value tagf = XCAR(args);
          VarRoot* tagvar = nullptr;
          Value tag = Qnil;
          bool known = false;
          if (consp(tagf) && XCAR(tagf) == Qquote && consp(XCDR(tagf)) && symbolp(XCAR(XCDR(tagf)))) {
            tag = XCAR(XCDR(tagf));
            known = true;
          } else if (symbolp(tagf) && !nilp(tagf)) {
            if (auto b = resolve(c, tagf)) { tagvar = b->root; known = tagvar != nullptr; }
          }
          for (size_t i = exit_tags.size(); known && i > exit_base; --i) {
            ExitTag& e = exit_tags[i - 1];
            if (tagvar ? e.root == tagvar : (!e.root && e.tag == tag)) {
              ++e.hits;
              auto* node = A(c).make<NLocalThrow>();
              node->ev = NLocalThrow::run;
              node->id = e.id;
              node->val = compile(c, XCAR(XCDR(args)));
              return node;
            }
          }
        }
        // Macro?
        Value fn = xsymbol(head)->function;
        int guard = 0;
        while (symbolp(fn) && !nilp(fn) && ++guard < 100) fn = xsymbol(fn)->function;
        if (consp(fn) && XCAR(fn) == Qautoload) {
          Value kind = maybe_bare_symbol(car(cdr(cdr(cdr(cdr(fn))))));
          if (kind == Qmacro || kind == Qt) {
            if (c->ahead) return deferred(c, form);   // Emacs autoloads when it executes
            funcall_lisp(intern("autoload-do-load"), {fn, head, Qmacro});
            continue;
          }
        }
        if (consp(fn) && XCAR(fn) == Qmacro) {
          if (lazy_macros || (!c->ahead && !top) || (c->ahead && is_redefined(head))) return deferred(c, form);
          Value src = form;
          try {
            form = expand_macro(c, XCDR(fn), args);
          } catch (LispSignal&) {
            // Executing now (top level / deferred form): a real error, like Emacs.
            if (!c->ahead) throw;
            return deferred(c, form);
          }
          // A symbol with position inside quoted data (`',x' is
          // (quote (\, x))) can become code once a macro expands; Emacs's
          // evaluator treats it as its bare symbol, so strip it here too.
          if (symbols_with_pos_enabled_flag && has_code_positions(form, 0)) [[unlikely]]
            form = strip_code_positions(form, 0);
          if (head == Q<"`"> && !expanded_once(c)) {
            // Emacs's interpreter re-expands an unexpanded backquote each time
            // it runs, so the lists backquote-process builds are fresh per
            // evaluation (callers may nconc them). Conses taken from the
            // source (vectors, ,'X) stay shared.
            std::unordered_set<uint64_t> srcset;
            std::vector<Value> todo{src};
            while (!todo.empty()) {
              Value x = todo.back();
              todo.pop_back();
              for (; consp(x) && srcset.insert(x.bits).second; x = XCDR(x)) todo.push_back(XCAR(x));
            }
            auto* saved = bq_src;
            bq_src = &srcset;
            expand_now = top ? 1 : 0;
            Node* n;
            try {
              n = compile_form(c, form);
            } catch (...) {
              bq_src = saved;
              throw;
            }
            bq_src = saved;
            return n;
          }
          continue;
        }
      }
      return c_call(c, form);
    }
  }

  // Capture every visible lexical variable into a forced cell and emit a
  // node that expands + evaluates FORM at run time.
  Node* deferred(Ctx* c, Value form) {
    ++ncalls;
    auto* node = A(c).make<NDeferred>();
    node->ev = NDeferred::run;
    node->form = K(c, form);
    node->lexical = c->lexical;
    node->code = Qnil;
    node->env = Qnil;
    node->expanded = expanded_once(c);
    if (!c->lexical) return node;
    // The interpreter env (eval's LEXICAL list, local defvars) must survive
    // until the form is compiled: closures made there print it.
    node->env = K(c, special_env(c, false));
    std::vector<Value> seen;
    std::vector<Bind> vis;
    for (Ctx* x = c; x; x = x->parent) {
      auto consider = [&](const Bind& b) {
        for (Value s : seen) if (s == b.sym) return;
        seen.push_back(b.sym);
        if (!b.root) return;   // locally special: dynamic lookup works as is
        if (auto r = resolve(c, b.sym)) {
          r->root->forced_box = true;
          r->root->mutated = true;
          vis.push_back(*r);
        }
      };
      for (auto it = x->binds.rbegin(); it != x->binds.rend(); ++it) consider(*it);
      for (const Bind& b : x->caps) consider(b);
    }
    node->nsnap = int32_t(vis.size());
    node->snap = A(c).array<SnapEntry>(vis.size());
    for (size_t i = 0; i < vis.size(); ++i) {
      SnapEntry& e = node->snap[i];
      e.sym = vis[i].sym;
      e.idx = vis[i].idx;
      e.kind = vis[i].cap ? AK_CapBox : AK_LocalBox;
    }
    return node;
  }

  Value expand_macro(Ctx* c, Value mfn, Value args) {
    size_t depth = specpdl.size();
    specbind(Qlexical_binding, boolv(c->lexical));
    // macroexp--expand-all records local (defvar X) forms in
    // macroexp--dynvars, which macroexp--dynamic-variable-p consults.
    {
      static Value dynvars = intern("macroexp--dynvars");
      Value dv = find_symbol_value(dynvars);
      Value extra = dv == Qunbound ? Qnil : dv;
      bool any = false;
      for (Ctx* x = c; x; x = x->parent)
        for (const Bind& b : x->binds)
          if (!b.root) { extra = cons(b.sym, extra); any = true; }
      for (Value l = Vtoplevel_specials; consp(l); l = XCDR(l)) {
        extra = cons(XCAR(l), extra);
        any = true;
      }
      if (any && dv != Qunbound) specbind(dynvars, extra);
    }
    // Expansion ahead of execution must not load files (Emacs would only
    // expand this when it runs); load_file signals and we defer the form.
    struct Block {
      bool on;
      explicit Block(bool b) : on(b) { if (on) ++expansion_load_block; }
      ~Block() { if (on) --expansion_load_block; }
    } block(c->ahead);
    Value r = apply_lisp(mfn, args);
    unbind_to(depth);
    return r;
  }

  Node* c_save(Ctx* c, Value head, Value args);

  struct Syms {
    Value progn, inline_, if_, setq, let, letstar, cond, and_, or_, while_, prog1, catch_,
        unwind_protect, condition_case, defvar, defconst, save_excursion, save_restriction,
        save_current_buffer;
  };
  static Syms S;
};

Compiler::Syms Compiler::S;

// save-excursion & co: delegate to the buffer layer (buffer.cpp).
struct NSave : Node {
  Node* body;
  uint8_t which;
  NODE_EV(NSave)
    // on the specpdl, as byte-code's is: whoever catches an exit from the body
    // puts it back (unbind_to), and nothing here needs a C++ unwind
    const size_t depth = specpdl.size();
    record_unwind(n->which == 0 ? SpecBinding::UnwindExcursion
                  : n->which == 1 ? SpecBinding::UnwindRestriction : SpecBinding::UnwindBuffer,
                  save_state(n->which));
    Value v = EV(n->body, f);
    unbind_to(depth);
    return v;
  END_EV
};

Node* Compiler::c_save(Ctx* c, Value head, Value args) {
  uint8_t which = head == S.save_excursion ? 0 : head == S.save_restriction ? 1 : 2;
  return A(c).make<NSave>(NSave{{NSave::run}, body(c, args, false), which});
}

// ---------------------------------------------------------------- inline makers
template <Value (*F)(Value)>
Node* mk1(Compiler& C, Ctx* c, Value args, int32_t) {
  return C.A(c).make<NP1<F>>(NP1<F>{{NP1<F>::run}, C.compile(c, XCAR(args))});
}
template <Value (*F)(Value, Value)>
Node* mk2(Compiler& C, Ctx* c, Value args, int32_t) {
  Node* a = C.compile(c, XCAR(args));
  Node* b = C.compile(c, XCAR(XCDR(args)));
  return C.A(c).make<NP2<F>>(NP2<F>{{NP2<F>::run}, a, b});
}
template <Value (*F)(Value, Value, Value)>
Node* mk3(Compiler& C, Ctx* c, Value args, int32_t) {
  Node* a = C.compile(c, XCAR(args));
  Node* b = C.compile(c, XCAR(XCDR(args)));
  Node* d = C.compile(c, XCAR(XCDR(XCDR(args))));
  return C.A(c).make<NP3<F>>(NP3<F>{{NP3<F>::run}, a, b, d});
}
// n-ary left fold for + and *; (- x) negates.
template <Value (*F2)(Value, Value), Value (*F1)(Value)>
Node* mkfold(Compiler& C, Ctx* c, Value args, int32_t n) {
  if (n == 0) return nullptr;
  if (n == 1) return C.A(c).make<NP1<F1>>(NP1<F1>{{NP1<F1>::run}, C.compile(c, XCAR(args))});
  Node* acc = C.compile(c, XCAR(args));
  for (Value l = XCDR(args); consp(l); l = XCDR(l)) {
    Node* b = C.compile(c, XCAR(l));
    acc = C.A(c).make<NP2<F2>>(NP2<F2>{{NP2<F2>::run}, acc, b});
  }
  return acc;
}
inline Value num_identity(Value a) { return check_number(a); }

}  // namespace

Value fresh_const_copy(Value v, Value keep) {
  if (!consp(v)) return v;
  for (Value k = keep; consp(k); k = XCDR(k))
    if (XCAR(k) == v) return v;
  Value head = Qnil, tail = Qnil;
  GcRoot r1(head);
  Value l = v;
  for (; consp(l); l = XCDR(l)) {
    if (!(l == v))
      for (Value k = keep; consp(k); k = XCDR(k))
        if (XCAR(k) == l) goto done;
    {
      Value cell = cons(fresh_const_copy(XCAR(l), keep), Qnil);
      if (nilp(tail)) head = cell; else xcons(tail)->cdr = cell;
      tail = cell;
    }
  }
done:
  xcons(tail)->cdr = l;
  return head;
}

// ---------------------------------------------------------------- more inlined primitives
// The common case of each, done here (small integers, a position that is a
// number); anything else (floats, bignums, markers, a wrong type to complain
// about) is the primitive's own business, called as it always was.
Value type_of(Value v);                               // prims/data.cpp
Value plist_get(Value plist, Value prop, Value pred);   // prims/lists.cpp
Value hash_get(Value k, Value table, Value dflt);       // prims/hash.cpp
Value hash_put(Value k, Value v, Value table);
namespace inl {
inline Value slow1(Value sym, Value a) { return funcall(sym, &a, 1); }
inline Value slow2(Value sym, Value a, Value b) {
  Value v[2] = {a, b};
  return funcall(sym, v, 2);
}
inline Value rem(Value a, Value b) {
  if (fixnump(a) && fixnump(b) && xfixnum(b) != 0) [[likely]] return make_fixnum(xfixnum(a) % xfixnum(b));
  return slow2(Q<"%">, a, b);
}
inline Value mod_(Value a, Value b) {
  if (fixnump(a) && fixnump(b) && xfixnum(b) != 0) [[likely]] {
    int64_t y = xfixnum(b), r = xfixnum(a) % y;
    return make_fixnum(r != 0 && (r < 0) != (y < 0) ? r + y : r);
  }
  return slow2(Q<"mod">, a, b);
}
inline Value quo(Value a, Value b) {
  if (fixnump(a) && fixnump(b) && xfixnum(b) != 0) [[likely]] return make_integer(xfixnum(a) / xfixnum(b));
  return slow2(Q<"/">, a, b);
}
inline Value logand_(Value a, Value b) {
  if (fixnump(a) && fixnump(b)) [[likely]] return make_fixnum(xfixnum(a) & xfixnum(b));
  return slow2(Q<"logand">, a, b);
}
inline Value logior_(Value a, Value b) {
  if (fixnump(a) && fixnump(b)) [[likely]] return make_fixnum(xfixnum(a) | xfixnum(b));
  return slow2(Q<"logior">, a, b);
}
inline Value logxor_(Value a, Value b) {
  if (fixnump(a) && fixnump(b)) [[likely]] return make_fixnum(xfixnum(a) ^ xfixnum(b));
  return slow2(Q<"logxor">, a, b);
}
inline Value ash_(Value a, Value c) {
  if (fixnump(a) && fixnump(c)) [[likely]] {
    int64_t x = xfixnum(a), s = xfixnum(c);
    if (s <= 0) return make_fixnum(s <= -63 ? (x < 0 ? -1 : 0) : x >> -s);
    if (s < 30 && x > -(int64_t(1) << 30) && x < (int64_t(1) << 30)) return make_fixnum(x * (int64_t(1) << s));
  }
  return slow2(Q<"ash">, a, c);
}
inline Value max2(Value a, Value b) {
  if (fixnump(a) && fixnump(b)) [[likely]] return xfixnum(a) >= xfixnum(b) ? a : b;
  return slow2(Q<"max">, a, b);
}
inline Value min2(Value a, Value b) {
  if (fixnump(a) && fixnump(b)) [[likely]] return xfixnum(a) <= xfixnum(b) ? a : b;
  return slow2(Q<"min">, a, b);
}
inline Value abs_(Value a) {
  if (fixnump(a)) [[likely]] return make_integer(xfixnum(a) < 0 ? -xfixnum(a) : xfixnum(a));
  return slow1(Q<"abs">, a);
}
inline Value zerop_(Value a) {
  if (fixnump(a)) [[likely]] return boolv(xfixnum(a) == 0);
  return slow1(Q<"zerop">, a);
}
inline Value natnump_(Value a) {
  if (fixnump(a)) [[likely]] return boolv(xfixnum(a) >= 0);
  return slow1(Q<"natnump">, a);
}
inline Value type_of_(Value a) { return lisp_symbolp(a) ? Qsymbol : el::type_of(a); }
inline Value recordp_(Value a) { return boolv(recordp(a)); }
inline Value plist_get2(Value pl, Value prop) { return el::plist_get(pl, prop, Qnil); }
inline Value gethash2(Value k, Value h) { return el::hash_get(k, h, Qnil); }
inline Value gethash3(Value k, Value h, Value d) { return el::hash_get(k, h, d); }
inline Value puthash_(Value k, Value v, Value h) { return el::hash_put(k, v, h); }
inline Value symbol_value_(Value s) { return symbolp(s) ? el::symbol_value(s) : slow1(Q<"symbol-value">, s); }
inline Value symbol_function_(Value s) { return symbolp(s) ? xsymbol(s)->function : slow1(Q<"symbol-function">, s); }
inline Value symbol_name_(Value s) { return symbolp(s) ? xsymbol(s)->name : slow1(Q<"symbol-name">, s); }
inline Value fboundp_(Value s) { return symbolp(s) ? boolv(!nilp(xsymbol(s)->function)) : slow1(Q<"fboundp">, s); }
inline Value boundp_(Value s) { return symbolp(s) ? boolv(!(find_symbol_value(s) == Qunbound)) : slow1(Q<"boundp">, s); }
inline Value elt_(Value s, Value n) {
  if (fixnump(n)) [[likely]] return listp(s) ? el::car(nthcdr_value(n, s)) : aref_value(s, n);
  return slow2(Q<"elt">, s, n);
}
inline Value substring2(Value s, Value from) { return Fsubstring(s, from, Qnil); }
inline Value cadr_(Value x) { return el::car(el::cdr(x)); }
inline Value cddr_(Value x) { return el::cdr(el::cdr(x)); }
inline Value caar_(Value x) { return el::car(el::car(x)); }
inline Value cdar_(Value x) { return el::cdr(el::car(x)); }
inline Value vectorp_(Value a) { return boolv(vectorp(a)); }
inline Value floatp_(Value a) { return boolv(floatp(a)); }
inline Value keywordp_(Value a) {
  // (a symbol the compiler read with its position is one too: a macro looks for its keywords among those)
  if (!symbolp(a)) return symbols_with_pos_enabled_flag ? slow1(Q<"keywordp">, a) : Qnil;
  return boolv(!nilp(a) && xsymbol(a)->interned == 1 && symbol_name(a).starts_with(':'));
}

// The buffer's own: where point is and what is there.
inline Value point_() { return make_fixnum(current_buffer()->pt); }
inline Value point_min_() { return make_fixnum(current_buffer()->begv); }
inline Value point_max_() { return make_fixnum(current_buffer()->zv); }
inline Value eobp_() { BufferObj* b = current_buffer(); return boolv(b->pt == b->zv); }
inline Value bobp_() { BufferObj* b = current_buffer(); return boolv(b->pt == b->begv); }
inline Value bolp_() { BufferObj* b = current_buffer(); return boolv(b->pt == b->begv || b->text[size_t(b->pt - 2)] == U'\n'); }
inline Value eolp_() { BufferObj* b = current_buffer(); return boolv(b->pt == b->zv || b->text[size_t(b->pt - 1)] == U'\n'); }
inline Value following_char_() {
  BufferObj* b = current_buffer();
  return make_fixnum(b->pt < b->zv ? int64_t(b->text[size_t(b->pt - 1)]) : 0);
}
inline Value preceding_char_() {
  BufferObj* b = current_buffer();
  return make_fixnum(b->pt > b->begv ? int64_t(b->text[size_t(b->pt - 2)]) : 0);
}
inline Value char_after0() {
  BufferObj* b = current_buffer();
  return b->pt < b->zv ? make_fixnum(int64_t(b->text[size_t(b->pt - 1)])) : Qnil;
}
inline Value char_after1(Value p) {
  if (fixnump(p)) [[likely]] {
    BufferObj* b = current_buffer();
    int64_t pos = xfixnum(p);
    return pos < b->begv || pos >= b->zv ? Qnil : make_fixnum(int64_t(b->text[size_t(pos - 1)]));
  }
  return slow1(Q<"char-after">, p);
}
inline Value char_before0() {
  BufferObj* b = current_buffer();
  return b->pt > b->begv ? make_fixnum(int64_t(b->text[size_t(b->pt - 2)])) : Qnil;
}
inline Value char_before1(Value p) {
  if (fixnump(p)) [[likely]] {
    BufferObj* b = current_buffer();
    int64_t pos = xfixnum(p);
    return pos <= b->begv || pos > b->zv ? Qnil : make_fixnum(int64_t(b->text[size_t(pos - 2)]));
  }
  return slow1(Q<"char-before">, p);
}
inline Value goto_char_(Value p) {
  if (fixnump(p)) [[likely]] {
    BufferObj* b = current_buffer();
    b->pt = std::clamp(xfixnum(p), b->begv, b->zv);
    return p;
  }
  return slow1(Q<"goto-char">, p);
}
}   // namespace inl

template <Value (*F)()>
struct NP0 : Node {
  static Value run(Node*, Frame*) { return F(); }
};
template <Value (*F)()>
Node* mk0(Compiler& C, Ctx* c, Value, int32_t) {
  return C.A(c).make<NP0<F>>(NP0<F>{{NP0<F>::run}});
}
/// (gethash K H) and (gethash K H DEFAULT); (substring S FROM) and (substring S FROM TO).
template <Value (*F2)(Value, Value), Value (*F3)(Value, Value, Value)>
Node* mk23(Compiler& C, Ctx* c, Value args, int32_t n) {
  if (n == 2) return mk2<F2>(C, c, args, n);
  if (n == 3) return mk3<F3>(C, c, args, n);
  return nullptr;
}
/// (char-after) and (char-after POS): one inline each.
template <Value (*F0)(), Value (*F1)(Value)>
Node* mk01(Compiler& C, Ctx* c, Value args, int32_t n) {
  if (n == 0) return mk0<F0>(C, c, args, n);
  if (n == 1) return mk1<F1>(C, c, args, n);
  return nullptr;
}

int32_t local_exit = 0;
Value local_exit_value = Qnil;

EL_INIT_PRIO(init_compiler, 900) {
  staticpro(&local_exit_value);
  Compiler::S = {intern("progn"), intern("inline"), intern("if"), intern("setq"), intern("let"),
                 intern("let*"), intern("cond"), intern("and"), intern("or"), intern("while"),
                 intern("prog1"), intern("catch"), intern("unwind-protect"), intern("condition-case"),
                 intern("defvar"), intern("defconst"), intern("save-excursion"),
                 intern("save-restriction"), intern("save-current-buffer")};
  auto& in = Compiler::inlines();
  auto reg = [&](const char* name, int32_t arity, Compiler::Maker m) {
    Value s = intern(name);
    in[s.bits] = {xsymbol(s)->function, arity, m};
  };
  using namespace inl;
  reg("car", 1, mk1<inl::car>);
  reg("cdr", 1, mk1<inl::cdr>);
  reg("car-safe", 1, mk1<car_safe>);
  reg("cdr-safe", 1, mk1<cdr_safe>);
  reg("cons", 2, mk2<cons_>);
  reg("eq", 2, mk2<inl::eq>);
  reg("eql", 2, mk2<eql_>);
  reg("equal", 2, mk2<equal_>);
  reg("not", 1, mk1<not_>);
  reg("null", 1, mk1<not_>);
  reg("consp", 1, mk1<consp_>);
  reg("atom", 1, mk1<atom_>);
  reg("listp", 1, mk1<listp_>);
  reg("symbolp", 1, mk1<symbolp_>);
  reg("stringp", 1, mk1<stringp_>);
  reg("integerp", 1, mk1<integerp_>);
  reg("numberp", 1, mk1<numberp_>);
  reg("+", -1, mkfold<add2, num_identity>);
  reg("*", -1, mkfold<mul2, num_identity>);
  reg("-", -1, mkfold<sub2, neg>);
  reg("1+", 1, mk1<add1>);
  reg("1-", 1, mk1<sub1>);
  reg("<", 2, mk2<lt>);
  reg(">", 2, mk2<gt>);
  reg("<=", 2, mk2<le>);
  reg(">=", 2, mk2<ge>);
  reg("=", 2, mk2<numeq>);
  reg("setcar", 2, mk2<inl::setcar>);
  reg("setcdr", 2, mk2<inl::setcdr>);
  reg("nth", 2, mk2<inl::nth>);
  reg("nthcdr", 2, mk2<inl::nthcdr>);
  reg("aref", 2, mk2<inl::aref>);
  reg("aset", 3, mk3<inl::aset>);
  reg("memq", 2, mk2<inl::memq>);
  reg("assq", 2, mk2<inl::assq>);
  reg("length", 1, mk1<inl::length>);
  reg("identity", 1, mk1<identity>);
  reg("get", 2, mk2<get_>);
  reg("%", 2, mk2<rem>);
  reg("mod", 2, mk2<mod_>);
  reg("/", 2, mk2<quo>);
  reg("logand", 2, mk2<logand_>);
  reg("logior", 2, mk2<logior_>);
  reg("logxor", 2, mk2<logxor_>);
  reg("ash", 2, mk2<ash_>);
  reg("max", 2, mk2<max2>);
  reg("min", 2, mk2<min2>);
  reg("abs", 1, mk1<abs_>);
  reg("zerop", 1, mk1<zerop_>);
  reg("natnump", 1, mk1<natnump_>);
  reg("cadr", 1, mk1<cadr_>);
  reg("cddr", 1, mk1<cddr_>);
  reg("caar", 1, mk1<caar_>);
  reg("cdar", 1, mk1<cdar_>);
  reg("vectorp", 1, mk1<vectorp_>);
  reg("floatp", 1, mk1<floatp_>);
  reg("keywordp", 1, mk1<keywordp_>);
  reg("type-of", 1, mk1<type_of_>);
  reg("recordp", 1, mk1<recordp_>);
  reg("plist-get", 2, mk2<plist_get2>);
  reg("gethash", -1, mk23<gethash2, gethash3>);
  reg("puthash", 3, mk3<puthash_>);
  reg("symbol-value", 1, mk1<symbol_value_>);
  reg("symbol-function", 1, mk1<symbol_function_>);
  reg("symbol-name", 1, mk1<symbol_name_>);
  reg("fboundp", 1, mk1<fboundp_>);
  reg("boundp", 1, mk1<boundp_>);
  reg("elt", 2, mk2<elt_>);
  reg("substring", -1, mk23<substring2, Fsubstring>);
  reg("point", 0, mk0<point_>);
  reg("point-min", 0, mk0<point_min_>);
  reg("point-max", 0, mk0<point_max_>);
  reg("eobp", 0, mk0<eobp_>);
  reg("bobp", 0, mk0<bobp_>);
  reg("bolp", 0, mk0<bolp_>);
  reg("eolp", 0, mk0<eolp_>);
  reg("following-char", 0, mk0<following_char_>);
  reg("preceding-char", 0, mk0<preceding_char_>);
  reg("char-after", -1, mk01<char_after0, char_after1>);
  reg("char-before", -1, mk01<char_before0, char_before1>);
  reg("goto-char", 1, mk1<goto_char_>);
}

bool is_toplevel_special(Value sym) {
  for (Value l = Vtoplevel_specials; consp(l); l = XCDR(l))
    if (XCAR(l) == sym) return true;
  return false;
}

// ---------------------------------------------------------------- invocation
Value invoke_code(Code* code, Value* caps, Value* args, int64_t n, Value self, bool in_place) {
  int64_t nreq = code->nreq, npos = code->nreq + code->nopt;
  if (n < nreq || (!code->rest && n > npos)) [[unlikely]]
    xsignal2(Qwrong_number_of_arguments, self, make_fixnum(n));
  if (++lisp_eval_depth > max_lisp_eval_depth) [[unlikely]] excessive_nesting();
  check_c_stack();
  // self == nil: a top-level form or deferred body, not a function call;
  // eval.c records no backtrace frame for those.
  bool frame = !nilp(self);
  if (frame) backtrace_push(self, args, n);
  Value* saved_sp = vm_sp;
  Value* fp;
  int32_t nslots = code->nslots;
  if (in_place) {
    // Caller evaluated the args into the top of the VM stack; adopt them.
    fp = args;
  } else {
    fp = vm_sp;
    vm_reserve(size_t(std::max<int64_t>(n, nslots)));
    for (int64_t i = 0; i < n; ++i) fp[i] = args[i];
  }
  if (fp + std::max<int64_t>(n, nslots) > vm_stack_end) vm_stack_overflow();
  if (code->rest) {
    Value r = Qnil;
    for (int64_t i = n - 1; i >= npos; --i) r = cons(fp[i], r);
    for (int64_t i = n; i < npos; ++i) fp[i] = Qnil;
    fp[npos] = r;
  } else {
    for (int64_t i = n; i < npos; ++i) fp[i] = Qnil;
  }
  vm_sp = fp + nslots;
  size_t depth = specpdl.size();
  int32_t np = code->nparams;
  const PMode* pm = code->param_mode.data();
  for (int32_t i = 0; i < np; ++i) {
    if (pm[i] == PMode::Raw) [[likely]] continue;
    if (pm[i] == PMode::Box) fp[i] = cons(code->param_syms[i], fp[i]);
    else specbind(code->param_syms[i], fp[i]);
  }
  Frame fr{fp, caps};
  Value r = EV(code->body, &fr);
  if (specpdl.size() != depth) unbind_to(depth);
  vm_sp = saved_sp;
  --lisp_eval_depth;
  if (frame) backtrace_pop();
  return r;
}

static void add_env_binds(Compiler& C, Ctx& ctx, Code* code, Value env) {
  // Process in reverse so earlier alist entries shadow later ones.
  std::vector<Value> items;
  for (Value l = env; consp(l); l = XCDR(l)) items.push_back(XCAR(l));
  for (auto it = items.rbegin(); it != items.rend(); ++it) {
    Value e = *it;
    if (consp(e) && symbolp(XCAR(e))) {
      VarRoot* r = C.new_root(XCAR(e));
      r->forced_box = true;
      int32_t j = int32_t(code->own_caps.size());
      code->own_caps.push_back(e);
      ctx.binds.push_back({XCAR(e), r, true, j});
    } else if (symbolp(e) && !(e == Qt)) {
      ctx.binds.push_back({e, nullptr, false, 0, true});
    }
  }
  ctx.base_env = env;
}

static void finalize_all(Compiler& C) {
  for (VarRoot& r : C.roots) Compiler::finalize(&r);
  C.roots.clear();
}

Code* ensure_compiled(Value fn) {
  Closure* c = xclosure(fn);
  if (!nilp(c->code)) return xcode(c->code);
  Value* s = c->slots();
  if (c->size < 3) xsignal1(Qinvalid_function, fn);
  if (stringp(s[CLOSURE_CODE])) return compile_bytecode(fn);
  Barrier compiling_now;   // (macros run in here, and what they signal is caught in here)
  Value env = s[CLOSURE_CONSTANTS];
  // Re-entered while compiling this very function (a macro used in its own
  // implementation, e.g. backquote): run a version that expands macros only
  // along the executed path, exactly like Emacs's interpreter.
  static std::vector<Value> compiling;
  bool reentrant = std::find(compiling.begin(), compiling.end(), fn) != compiling.end();
  Code* code = new Code;
  Value cv = make_native(PVec::Other, code);
  GcRoot keep(cv);
  Compiler C;
  C.lazy_macros = reentrant;
  Ctx ctx{nullptr, code, !nilp(env), {}, {}, {}};
  ctx.ahead = true;
  // cconv-make-interpreted-closure macroexpanded the body of a closure that
  // captured lexical variables (an alist entry in its env).
  for (Value l = env; consp(l); l = XCDR(l))
    if (consp(XCAR(l))) { ctx.cconv_expanded = true; break; }
  add_env_binds(C, ctx, code, env);
  compiling.push_back(fn);
  GcRoot keepfn(fn);
  try {
    C.compile_function(ctx, s[CLOSURE_ARGLIST], s[CLOSURE_CODE]);
  } catch (...) {
    compiling.pop_back();
    throw;
  }
  compiling.pop_back();
  finalize_all(C);
  if (reentrant) {
    // Not cached: the outer compilation will install the full version.
    temp_codes.push_back(cv);
    return code;
  }
  if (nilp(c->code)) c->code = cv;
  return xcode(c->code);
}

Value call_closure(Value fn, Value* args, int64_t n, bool in_place) {
  Closure* c = xclosure(fn);
  if (nilp(c->code)) {
    size_t mark = temp_codes.size();
    Code* code = ensure_compiled(fn);
    // Keep a re-entrant temporary alive for the duration of this call.
    if (temp_codes.size() > mark) {
      Barrier kept;   // (it is let go of below)
      Value r = invoke_code(code, c->ncaps() ? c->caps() : code->own_caps.data(), args, n, fn, in_place);
      temp_codes.resize(mark);
      return r;
    }
    return invoke_code(code, c->ncaps() ? c->caps() : code->own_caps.data(), args, n, fn, in_place);
  }
  Code* code = xcode(c->code);
  return invoke_code(code, c->ncaps() ? c->caps() : code->own_caps.data(), args, n, fn, in_place);
}

Value closure_env(Value fn) {
  Closure* c = xclosure(fn);
  Value* s = c->slots();
  if (!(s[CLOSURE_CONSTANTS] == Qunbound)) return s[CLOSURE_CONSTANTS];
  Code* code = xcode(c->code);
  Value env = Qnil;
  Value* caps = c->caps();
  std::vector<int64_t> idx(size_t(c->ncaps()));
  for (size_t j = 0; j < idx.size(); ++j) idx[j] = int64_t(j);
  if (code->cap_order.size() == idx.size())
    std::stable_sort(idx.begin(), idx.end(), [&](int64_t a, int64_t b) {
      return code->cap_order[size_t(a)] < code->cap_order[size_t(b)];
    });
  for (size_t k = idx.size(); k-- > 0;) {
    int64_t j = idx[k];
    Value cell = code->cap_boxed[j] ? caps[j] : cons(code->cap_syms[j], caps[j]);
    env = cons(cell, env);
  }
  if (nilp(env)) env = list1(Qt);
  s[CLOSURE_CONSTANTS] = env;
  return env;
}

Value make_interpreted_closure(Value args, Value body, Value env, Value doc, Value iform) {
  int64_t nslots = !nilp(iform) ? 6 : !nilp(doc) ? 5 : 3;
  Value cv = make_closure(nslots, 0);
  Value* s = xclosure(cv)->slots();
  s[0] = args;
  s[1] = body;
  s[2] = env;
  if (nslots > 3) s[4] = doc;
  if (nslots > 5) s[5] = iform;
  return cv;
}

// Late-bound call: function was not a plain subr/compiled closure.
std::vector<LexRec> lexrec_stack;

// eval.c backtrace-eval: evaluate EXP with the lexical variables visible
// at the innermost recorded call of BASE (see NCallRec); writes to plain
// local variables are copied back to the caller's frame. Returns false if
// no call of BASE was recorded.
bool eval_in_recorded_call(Value exp, Value base, Value* out) {
  for (size_t k = lexrec_stack.size(); k-- > 0;) {
    LexRec rec = lexrec_stack[k];
    NCallSym* n = rec.n;
    if (!(n->sym == base)) continue;
    Frame* f = rec.f;
    Value env = Qnil;
    GcVec cells;
    for (int32_t i = n->nsnap - 1; i >= 0; --i) {
      SnapEntry& e = n->snap[i];
      Value cell;
      switch (e.kind) {
        case AK_LocalBox: cell = f->slots[e.idx]; break;
        case AK_CapBox: cell = f->caps[e.idx]; break;
        case AK_CapRaw: cell = cons(e.sym, f->caps[e.idx]); break;
        default: cell = cons(e.sym, f->slots[e.idx]); break;
      }
      cells.push_back(cell);
      env = cons(cell, env);
    }
    if (nilp(env)) env = list1(Qt);
    *out = eval_form(exp, env);
    for (int32_t i = n->nsnap - 1, j = 0; i >= 0; --i, ++j) {
      SnapEntry& e = n->snap[i];
      if (e.kind == AK_LocalRaw) f->slots[e.idx] = XCDR(cells[size_t(j)]);
    }
    return true;
  }
  return false;
}

Value eval_lazy_call(NCallSym* n, Frame* f, Value fn) {
  Barrier slow_path;   // autoloads, macros expanded at the call: C++ with things of its own
  Value sym = n->sym;
  for (int guard = 0;; ++guard) {
    if (guard > 100) xsignal1(Qcyclic_function_indirection, sym);
    if (nilp(fn)) xsignal1(Qvoid_function, sym);
    if (symbolp(fn)) { fn = xsymbol(fn)->function; continue; }
    if (consp(fn) && XCAR(fn) == Qautoload) {
      funcall_lisp(intern("autoload-do-load"), {fn, sym});
      fn = xsymbol(sym)->function;
      if (consp(fn) && XCAR(fn) == Qautoload) xsignal1(Qvoid_function, sym);
      continue;
    }
    if (consp(fn) && XCAR(fn) == Qmacro) {
      // Macro defined after this call was compiled: expand now and evaluate
      // with an environment synthesized from the visible lexical variables.
      size_t depth = specpdl.size();
      specbind(Qlexical_binding, boolv(n->lexical));
      Value expansion = apply_lisp(XCDR(fn), XCDR(n->form));
      unbind_to(depth);
      GcRoot keep(expansion);
      if (!n->lexical) return eval_form(expansion, Qnil);
      Value env = Qnil;
      GcVec cells;
      for (int32_t i = n->nsnap - 1; i >= 0; --i) {
        SnapEntry& e = n->snap[i];
        Value cell;
        switch (e.kind) {
          case AK_LocalBox: cell = f->slots[e.idx]; break;
          case AK_CapBox: cell = f->caps[e.idx]; break;
          case AK_CapRaw: cell = cons(e.sym, f->caps[e.idx]); break;
          default: cell = cons(e.sym, f->slots[e.idx]); break;
        }
        cells.push_back(cell);
        env = cons(cell, env);
      }
      if (nilp(env)) env = list1(Qt);
      Value r = eval_form(expansion, env);
      for (int32_t i = n->nsnap - 1, k = 0; i >= 0; --i, ++k) {
        SnapEntry& e = n->snap[i];
        if (e.kind == AK_LocalRaw) f->slots[e.idx] = XCDR(cells[k]);
      }
      return r;
    }
    if (subrp(fn) && xsubr(fn)->max_args == UNEVALLED) {
      // A special form reached through an alias: evaluate the canonical form.
      return eval_form(cons(xsubr(fn)->sym, XCDR(n->form)), boolv(n->lexical));
    }
    break;
  }
  int32_t na = n->n;
  Value* base = vm_sp;
  vm_reserve(na);
  for (int32_t i = 0; i < na; ++i) {
    Value v = EV(n->args[i], f);
    base[i] = v;
    vm_sp = base + i + 1;
  }
  Value r = funcall(fn, base, na);
  vm_sp = base;
  return r;
}

// ---------------------------------------------------------------- top level
Value compile_deferred(NDeferred* n) {
  Barrier compiling_now;
  Code* code = new Code;
  Value cv = make_native(PVec::Other, code);
  GcRoot keep(cv);
  {
    Compiler C;
    C.expand_now = 1;
    Ctx ctx{nullptr, code, n->lexical, {}, {}, {}};
    ctx.cconv_expanded = n->expanded;
    if (consp(n->env)) {
      for (Value l = n->env; consp(l); l = XCDR(l))
        if (symbolp(XCAR(l)) && XCAR(l) != Qt) ctx.binds.push_back({XCAR(l), nullptr, false, 0, true});
      ctx.base_env = n->env;
    }
    // snap is innermost first; push outermost first so binds keep scope order.
    for (int32_t i = n->nsnap - 1; i >= 0; --i) {
      VarRoot* r = C.new_root(n->snap[i].sym);
      r->forced_box = true;
      ctx.binds.push_back({n->snap[i].sym, r, true, i});
    }
    code->body = C.compile(&ctx, n->form);
    finalize_all(C);
    code->nslots = ctx.max_slot;
  }
  deferred_codes.push_back(cv);
  return cv;
}

// ---------------------------------------------------------------- top level
// With symbols-with-pos-enabled, Emacs's evaluator treats a symbol with
// position as its bare symbol everywhere (SYMBOLP/EQ). elispp's compiler
// checks bare tags, so eval compiles a copy with positions stripped from
// the code; the contents of `quote' forms are kept as they are, so quoted
// data still carries its positions. Only runs while the byte compiler has
// the flag bound.
extern bool symbols_with_pos_enabled_flag;
bool symbol_with_pos_p(Value v);
Value symbol_with_pos_sym(Value v);
static Value strip_code_positions(Value x, int depth) {
  if (symbol_with_pos_p(x)) return symbol_with_pos_sym(x);
  if (!consp(x) || depth > 2000) return x;
  Value head = XCAR(x);
  if (symbol_with_pos_p(head)) head = symbol_with_pos_sym(head);
  if (head == Qquote) return cons(head, XCDR(x));
  Value out = Qnil, tail = Qnil;
  GcRoot k1(out);
  Value l = x;
  int64_t n = 0;
  for (; consp(l) && n < 100000; l = XCDR(l), ++n) {
    Value cell = cons(strip_code_positions(XCAR(l), depth + 1), Qnil);
    if (nilp(tail)) out = cell; else xcons(tail)->cdr = cell;
    tail = cell;
  }
  if (!nilp(tail)) xcons(tail)->cdr = symbol_with_pos_p(l) ? symbol_with_pos_sym(l) : l;
  return out;
}
static bool has_code_positions(Value x, int depth) {
  if (symbol_with_pos_p(x)) return true;
  if (!consp(x) || depth > 2000) return false;
  Value head = XCAR(x);
  if (symbol_with_pos_p(head)) return true;
  if (head == Qquote) return false;
  int64_t n = 0;
  for (Value l = x; consp(l) && n < 100000; l = XCDR(l), ++n)
    if (has_code_positions(XCAR(l), depth + 1)) return true;
  return false;
}

Value compile_and_eval(Value form, Value lexical) {
  if (symbols_with_pos_enabled_flag && has_code_positions(form, 0)) [[unlikely]]
    form = strip_code_positions(form, 0);
  if (symbolp(form)) {
    if (consp(lexical)) {
      for (Value l = lexical; consp(l); l = XCDR(l)) {
        Value e = XCAR(l);
        if (consp(e) && XCAR(e) == form) return XCDR(e);
        if (e == form) break;
      }
    }
    if (form == Qnil || form == Qt) return form;
    return symbol_value(form);
  }
  if (!consp(form)) return form;
  GcRoot keep_form(form);
  Value head = XCAR(form);
  if (head == Qquote && consp(XCDR(form)) && nilp(XCDR(XCDR(form)))) return XCAR(XCDR(form));
  Code* code = new Code;
  Value cv = make_native(PVec::Other, code);
  GcRoot keep(cv);
  {
    Barrier compiling_now;
    Compiler C;
    C.expand_now = 1;
    Ctx ctx{nullptr, code, !nilp(lexical), {}, {}, {}};
    if (consp(lexical)) add_env_binds(C, ctx, code, lexical);
    code->body = C.compile(&ctx, form);
    finalize_all(C);
    code->nslots = ctx.max_slot;
  }
  return invoke_code(code, code->own_caps.data(), nullptr, 0, Qnil, false);
}

}  // namespace el
