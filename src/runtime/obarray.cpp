// obarray.cpp — symbols and obarrays.
#include "gc/heap.hpp"
#include "prims/defun.hpp"
#include "runtime/runtime.hpp"
#include <string>
#include <unordered_map>

namespace el {

constinit SymSlot* sym_slot_head = nullptr;
Value Qunbound;

struct SvHash {
  using is_transparent = void;
  size_t operator()(std::string_view s) const noexcept {
    uint64_t h = 1469598103934665603ull;
    for (unsigned char c : s) h = (h ^ c) * 1099511628211ull;
    return size_t(h);
  }
};

struct Obarray : NativeObj {
  std::unordered_map<std::string, Value, SvHash, std::equal_to<>> map;
  void trace(Tracer& t) override { for (auto& [k, v] : map) t.mark(v); }
};

static Obarray* initial_obarray = nullptr;
Value Vobarray;   // the Lisp object for the initial obarray

static Symbol* alloc_symbol(Value name) {
  Symbol* s = static_cast<Symbol*>(gc_alloc_pool(P_SYMBOL, sizeof(Symbol)));
  s->val = Qunbound;
  s->function = Qnil;
  s->plist = Qnil;
  s->name = name;
  s->redirect = Redirect::Plain;
  return s;
}

Value make_uninterned_symbol(Value name) { return make_symbol_value(alloc_symbol(name)); }

static Value intern_in(Obarray* ob, std::string_view name, Value name_str, bool initial) {
  auto it = ob->map.find(name);
  if (it != ob->map.end()) return it->second;
  if (nilp(name_str) || !stringp(name_str)) name_str = make_string_auto(name);
  Symbol* s = alloc_symbol(name_str);
  Value v = make_symbol_value(s);
  s->interned = initial ? 1 : 2;
  if (initial && !name.empty() && name[0] == ':') {
    s->val = v;
    s->trap = Trap::NoWrite;
    s->special = true;
  }
  ob->map.emplace(std::string(name), v);
  return v;
}

Value intern(std::string_view name) { return intern_in(initial_obarray, name, Qnil, true); }

bool intern_soft(std::string_view name, Value* out) {
  auto it = initial_obarray->map.find(name);
  if (it == initial_obarray->map.end()) return false;
  *out = it->second;
  return true;
}

void mark_obarray_roots(Tracer& t) {
  t.mark(Vobarray);
  t.mark(Qunbound);
}

// lread.c oblookup_considering_shorthand: if NAME starts with the SHORTHAND
// of a (SHORTHAND . LONGHAND) pair in read-symbol-shorthands, replace that
// prefix. Names made only of ^*+-/<=>_| (core operators) are exempt.
// Returns true and sets OUT if a rewrite happened.
bool expand_shorthand(std::string_view name, std::string* out) {
  static Value sym = intern("read-symbol-shorthands");
  Value sh = find_symbol_value(sym);
  if (!consp(sh)) return false;
  size_t span = 0;
  while (span < name.size() && std::string_view("^*+-/<=>_|").find(name[span]) != std::string_view::npos) ++span;
  if (span >= name.size()) return false;
  int guard = 0;
  for (Value l = sh; consp(l) && guard < 100000; l = XCDR(l), ++guard) {
    Value pair = XCAR(l);
    if (!consp(pair) || !stringp(XCAR(pair)) || !stringp(XCDR(pair))) continue;
    std::string_view pre = xstring(XCAR(pair))->sv();
    if (pre.size() <= name.size() && name.substr(0, pre.size()) == pre) {
      *out = std::string(xstring(XCDR(pair))->sv());
      out->append(name.substr(pre.size()));
      return true;
    }
  }
  return false;
}

// Debugging aid: the symbol whose function cell holds FN (directly or as a macro).
Value function_owner(Value fn) {
  if (nilp(fn)) return Qnil;
  for (auto& [k, v] : initial_obarray->map) {
    Value f = xsymbol(v)->function;
    if (f == fn || (consp(f) && XCDR(f) == fn)) return v;
  }
  return Qnil;
}

static void init_static_symbol(Symbol& s, const char* name) {
  s.name = make_unibyte_string(name);
  s.function = Qnil;
  s.plist = Qnil;
  s.redirect = Redirect::Plain;
  s.trap = Trap::NoWrite;
  s.special = true;
  s.interned = 1;
}

void init_symbols() {
  // Qunbound must exist before any symbol is allocated (it is the void marker).
  Qunbound = make_symbol_value(alloc_symbol(Value{0}));
  xsymbol(Qunbound)->name = make_unibyte_string("--unbound--");
  xsymbol(Qunbound)->val = Qunbound;
  init_static_symbol(sym_nil, "nil");
  init_static_symbol(sym_t, "t");
  sym_nil.val = Qnil;
  sym_t.val = Qt;
  xsymbol(Qunbound)->function = Qnil;
  xsymbol(Qunbound)->plist = Qnil;

  initial_obarray = new Obarray;
  Vobarray = make_native(PVec::Obarray, initial_obarray);
  initial_obarray->map.emplace("nil", Qnil);
  initial_obarray->map.emplace("t", Qt);
  // Every Q<"..."> literal in the program registered a slot at static-init time.
  for (SymSlot* s = sym_slot_head; s; s = s->next) s->v = intern(s->name);
}

// ---------------------------------------------------------------- obarray primitives
static Obarray* obarray_arg(Value ob) {
  if (nilp(ob)) {
    Value cur = find_symbol_value(intern("obarray"));
    if (pvecp(cur, PVec::Obarray)) return native_of<Obarray>(cur);
    return initial_obarray;
  }
  if (pvecp(ob, PVec::Obarray)) return native_of<Obarray>(ob);
  if (vectorp(ob)) {
    // Legacy vector obarray: slot 0 lazily holds a real obarray.
    Vector* v = xvector(ob);
    if (v->size == 0) wrong_type(intern("obarrayp"), ob);
    if (!pvecp(v->items()[0], PVec::Obarray)) v->items()[0] = make_native(PVec::Obarray, new Obarray);
    return native_of<Obarray>(v->items()[0]);
  }
  wrong_type(intern("obarrayp"), ob);
}

Value obarray_count(Value ob) { return make_fixnum(int64_t(obarray_arg(ob)->map.size())); }

EL_INIT_PRIO(init_obarray_subrs, 10) {
  defvar_lisp("obarray", Vobarray);
  DEFUN("intern", (Str name, Opt<Value> ob) -> Value {
    Obarray* o = obarray_arg(ob.value_or(Qnil));
    std::string longhand;
    if (expand_shorthand(name->sv(), &longhand)) return intern_in(o, longhand, Qnil, o == initial_obarray);
    return intern_in(o, name->sv(), name.value(), o == initial_obarray);
  });
  DEFUN("intern-soft", (Value name, Opt<Value> ob) -> Value {
    Obarray* o = obarray_arg(ob.value_or(Qnil));
    std::string_view n;
    std::string longhand;
    if (!symbolp(name) && !stringp(name)) {
      extern bool symbols_with_pos_enabled_flag;
      extern bool symbol_with_pos_p(Value);
      if (symbols_with_pos_enabled_flag && symbol_with_pos_p(name)) name = bare_symbol_or_signal(name);
    }
    if (symbolp(name)) n = symbol_name(name);
    else if (stringp(name)) n = xstring(name)->sv();
    else wrong_type(Qstringp, name);
    if (stringp(name) && expand_shorthand(n, &longhand)) n = longhand;
    auto it = o->map.find(n);
    if (it == o->map.end()) return Qnil;
    if (symbolp(name) && !(it->second == name)) return Qnil;
    return it->second;
  });
  DEFUN("unintern", (Value name, Opt<Value> ob) -> Value {
    Obarray* o = obarray_arg(ob.value_or(Qnil));
    std::string_view n;
    std::string longhand;
    if (symbolp(name)) n = symbol_name(name);
    else if (stringp(name)) n = xstring(name)->sv();
    else wrong_type(Qstringp, name);
    if (stringp(name) && expand_shorthand(n, &longhand)) n = longhand;
    auto it = o->map.find(n);
    if (it == o->map.end()) return Qnil;
    if (symbolp(name) && !(it->second == name)) return Qnil;
    xsymbol(it->second)->interned = 0;
    o->map.erase(it);
    return Qt;
  });
  DEFUN("mapatoms", (Value fn, Opt<Value> ob) -> Value {
    Obarray* o = obarray_arg(ob.value_or(Qnil));
    GcVec syms;
    for (auto& [k, v] : o->map) syms.push_back(v);
    for (Value s : syms) funcall_lisp(fn, {s});
    return Qnil;
  });
  DEFUN("obarray-make", (Opt<Value> size) -> Value {
    // lread.c Fobarray_make: SIZE must be nil or a natural number.
    if (size && !nilp(*size) && !(fixnump(*size) && xfixnum(*size) >= 0)) wrong_type(Qwholenump, *size);
    return make_native(PVec::Obarray, new Obarray);
  });
  DEFUN("obarrayp", (Value x) -> bool { return pvecp(x, PVec::Obarray); });
  DEFUN("obarray-clear", (Value ob) -> Value {
    Obarray* o = obarray_arg(ob);
    for (auto& [k, v] : o->map) xsymbol(v)->interned = 0;
    o->map.clear();
    return Qnil;
  });
  DEFUN("make-symbol", (Str name) -> Value { return make_uninterned_symbol(name.value()); });

  DEFUN("symbol-name", (Sym s) -> Value { return s->name; });
  DEFUN("internal--obarray-size", (Value ob) -> int64_t { return int64_t(obarray_arg(ob)->map.size()); });
}

}  // namespace el
