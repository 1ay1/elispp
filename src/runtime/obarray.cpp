// obarray.cpp — symbols and obarrays.
#include "gc/heap.hpp"
#include "prims/defun.hpp"
#include "runtime/runtime.hpp"
#include <string>
#include <algorithm>
#include <bit>
#include <cstring>
#include <unordered_map>
#include <utility>
#include <vector>

namespace el {

constinit SymSlot* sym_slot_head = nullptr;
Value Qunbound;

// fns.c hash_char_array (64-bit EMACS_UINT).
static uint64_t hash_char_array(const char* ptr, size_t len) {
  auto combine = [](uint64_t x, uint64_t y) { return (x << 4) + (x >> 60) + y; };
  const char* p = ptr;
  const char* end = ptr + len;
  uint64_t hash = len;
  size_t step = std::max<size_t>(sizeof hash, len >> 3);
  if (p + sizeof hash <= end) {
    do {
      uint64_t c;
      std::memcpy(&c, p, sizeof c);
      p += step;
      hash = combine(hash, c);
    } while (p + sizeof hash <= end);
    uint64_t c;
    std::memcpy(&c, end - sizeof c, sizeof c);
    hash = combine(hash, c);
  } else {
    uint64_t tail = 0;
    if (end - p >= 4) { uint32_t c; std::memcpy(&c, p, 4); tail = (tail << 32) + c; p += 4; }
    if (end - p >= 2) { uint16_t c; std::memcpy(&c, p, 2); tail = (tail << 16) + c; p += 2; }
    if (p < end) tail = (tail << 8) + static_cast<unsigned char>(*p);
    hash = combine(hash, tail);
  }
  return hash;
}

// lread.c obarray: 2^bits buckets, each a chain with the newest symbol
// first; it doubles when count exceeds the bucket count, rehashing old
// buckets in order. mapatoms walks buckets in index order, so iteration
// order matches GNU Emacs for obarrays built the same way (cc-langs's
// c-kwds-lang-consts is a mapatoms over `c-lang-constants').
// Each bucket stores its chain oldest-first (push_back = new head): one symbol,
// as most have, in the bucket itself; more in an array, its own or (a restored
// obarray's) a stretch of `pool'.
class Bucket {
  static constexpr uint32_t LENT = UINT32_MAX;
  union { Value one_; Value* many_; };
  uint32_t n_ = 0, cap_ = 0;   // cap_ 0: in `one_'; LENT: in the pool
 public:
  Bucket() : many_(nullptr) {}
  Bucket(Bucket&& o) noexcept : many_(o.many_), n_(std::exchange(o.n_, 0)), cap_(std::exchange(o.cap_, 0)) {}
  Bucket& operator=(Bucket&& o) noexcept { std::swap(many_, o.many_); std::swap(n_, o.n_); std::swap(cap_, o.cap_); return *this; }
  ~Bucket() { if (cap_ && cap_ != LENT) delete[] many_; }
  Value* begin() { return cap_ ? many_ : &one_; }
  Value* end() { return begin() + n_; }
  const Value* begin() const { return cap_ ? many_ : &one_; }
  const Value* end() const { return begin() + n_; }
  size_t size() const { return n_; }
  Value& operator[](size_t i) { return begin()[i]; }
  Value operator[](size_t i) const { return begin()[i]; }
  void lend(Value* p, uint32_t n) {   // (into one that is empty)
    n_ = n;
    if (n == 1) one_ = *p;
    else if (n) many_ = p, cap_ = LENT;
  }
  void push_back(Value v) {
    if (n_ == (cap_ == LENT ? n_ : std::max(cap_, 1u))) {
      const uint32_t cap = std::max(2u, n_ * 2);
      auto* to = new Value[cap];
      std::copy(begin(), end(), to);
      if (cap_ && cap_ != LENT) delete[] many_;
      many_ = to, cap_ = cap;
    }
    begin()[n_++] = v;
  }
  void erase(size_t i) { std::copy(begin() + i + 1, end(), begin() + i); --n_; }
};
struct Obarray : NativeObj {
  std::vector<Bucket> buckets;
  std::vector<Value> pool;
  int bits = 3;
  size_t count = 0;
  explicit Obarray(int b = 3) : buckets(size_t(1) << b), bits(b) {}
  void trace(Tracer& t) override {
    for (auto& b : buckets) for (Value v : b) t.mark(v);
  }
  size_t index(std::string_view name) const {
    uint64_t h = hash_char_array(name.data(), name.size());
    uint32_t hh = uint32_t(h ^ (h >> 32));   // reduce_emacs_uint_to_hash_hash
    uint32_t product = hh * 2654435769u;      // knuth_hash
    return size_t(uint64_t(product) >> (32 - bits));
  }
  Value* find(std::string_view name) {
    auto& b = buckets[index(name)];
    for (size_t i = b.size(); i-- > 0;)
      if (symbol_name(b[i]) == name) return &b[i];
    return nullptr;
  }
  void insert(Value sym) {
    buckets[index(symbol_name(sym))].push_back(sym);
    if (++count > buckets.size()) grow();
  }
  void grow() {
    std::vector<Bucket> old(size_t(1) << ++bits);
    old.swap(buckets);
    for (auto& b : old)
      for (size_t i = b.size(); i-- > 0;) buckets[index(symbol_name(b[i]))].push_back(b[i]);
    pool = {};
  }
  bool erase(Value sym) {
    auto& b = buckets[index(symbol_name(sym))];
    for (size_t i = b.size(); i-- > 0;)
      if (b[i] == sym) {
        b.erase(i);
        --count;
        return true;
      }
    return false;
  }
  template <class F> void each(F&& f) const {
    for (auto& b : buckets)
      for (size_t i = b.size(); i-- > 0;) f(b[i]);
  }
  void clear() {
    buckets = std::vector<Bucket>(size_t(1) << 3);
    pool = {};
    bits = 3;
    count = 0;
  }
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
  if (Value* found = ob->find(name)) return *found;
  if (nilp(name_str) || !stringp(name_str)) name_str = make_string_auto(name);
  Symbol* s = alloc_symbol(name_str);
  Value v = make_symbol_value(s);
  s->interned = initial ? 1 : 2;
  if (initial && !name.empty() && name[0] == ':') {
    s->val = v;
    s->trap = Trap::NoWrite;
    s->special = true;
  }
  ob->insert(v);
  return v;
}

Value intern(std::string_view name) { return intern_in(initial_obarray, name, Qnil, true); }

bool intern_soft(std::string_view name, Value* out) {
  Value* found = initial_obarray->find(name);
  if (!found) return false;
  *out = *found;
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

// The symbol whose function cell holds FN (directly or as a macro). Every
// frame of a backtrace asks (called-interactively-p walks them each time a
// minor mode is toggled), and finding out by reading every symbol there is took
// half a millisecond a function: so the cells are in an index, made the first
// time somebody asks and added to as cells are set. A cell that has changed
// since is told by looking at it, so nothing is ever taken out. A collection
// (which frees symbols) drops it.
uint64_t function_cells_set = 0;   // how often: what function_owner_in_handler's answers are good for

namespace {
struct OwnerIndex {
  std::vector<Value> slots;   // symbols, by what their cell holds; Value{0}: free
  size_t used = 0;
  uint64_t gcs = 0;

  static size_t place(Value fn) { return size_t((fn.bits >> 3) * 0x9E3779B97F4A7C15ull >> 20); }
  // what a cell answers for: a function, or the one in a macro (an autoload is nobody's frame)
  static Value held(Value cell) {
    if (consp(cell)) return XCAR(cell) == Qmacro ? XCDR(cell) : XCAR(cell) == Qautoload ? Qnil : cell;
    return cell;
  }
  void add(Value sym, Value fn) {
    const size_t mask = slots.size() - 1;
    size_t i = place(fn) & mask;
    for (; slots[i].bits; i = (i + 1) & mask)
      if (slots[i].bits == sym.bits) return;
    slots[i] = sym;
    ++used;
  }
  void make() {
    size_t n = 0;
    const auto each = [](auto&& f) {
      initial_obarray->each([&](Value v) { if (const Value fn = held(xsymbol(v)->function); !nilp(fn)) f(v, fn); });
    };
    each([&](Value, Value) { ++n; });
    slots.assign(std::bit_ceil(n * 2 + 1024), Value{0});
    used = 0;
    each([&](Value v, Value fn) { add(v, fn); });
  }
  Value find(Value fn) {
    if (slots.empty() || gcs != gc_count + gc_idle_count) {
      gcs = gc_count + gc_idle_count;
      make();
    }
    const size_t mask = slots.size() - 1;
    for (size_t i = place(fn) & mask; slots[i].bits; i = (i + 1) & mask)
      if (held(xsymbol(slots[i])->function) == fn) return slots[i];
    return Qnil;
  }
};
OwnerIndex owners;
}  // namespace

// SYM's function cell was just set.
void function_cell_set(Value sym) {
  ++function_cells_set;
  if (owners.slots.empty() || xsymbol(sym)->interned != 1) return;
  const Value fn = OwnerIndex::held(xsymbol(sym)->function);
  if (nilp(fn)) return;
  if (owners.used * 4 > owners.slots.size() * 3) owners.slots.clear();   // (made again when next asked)
  else owners.add(sym, fn);
}

Value function_owner(Value fn) { return nilp(fn) ? Qnil : owners.find(fn); }

// The same where nothing may be allocated (a signal handler: the one above
// keeps its answers in a map, and a signal that lands inside malloc waits for
// malloc for ever). Answers are remembered in a fixed table.
Value function_owner_in_handler(Value fn) {
  if (nilp(fn)) return Qnil;
  struct Slot { uint64_t fn, gcs, cells; Value owner; };
  static Slot slots[1024];
  const uint64_t gcs = gc_count + gc_idle_count;
  Slot& s = slots[((fn.bits >> 3) ^ (fn.bits >> 13)) & 1023];
  if (s.fn == fn.bits && s.gcs == gcs && s.cells == function_cells_set) return s.owner;
  Value owner = Qnil;
  initial_obarray->each([&](Value v) {
    if (!nilp(owner)) return;
    const Value f = xsymbol(v)->function;
    if (f == fn || (consp(f) && XCDR(f) == fn)) owner = v;
  });
  s = Slot{fn.bits, gcs, function_cells_set, owner};
  return owner;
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

  initial_obarray = new Obarray(15);   // lread.c init_obarray_once
  Vobarray = make_native(PVec::Obarray, initial_obarray);
  initial_obarray->insert(Qnil);
  initial_obarray->insert(Qt);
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

Value obarray_count(Value ob) { return make_fixnum(int64_t(obarray_arg(ob)->count)); }
void obarray_symbols(Value ob, GcVec& out) {
  obarray_arg(ob)->each([&](Value v) { out.push_back(v); });
}
// Snapshot (dump/pdump.cpp): the exact bucket layout, so mapatoms order
// survives a restore. Each bucket is oldest-first.
int obarray_bits(Value ob) { return obarray_arg(ob)->bits; }
// Each bucket's length, and all they hold end to end.
void obarray_buckets(Value ob, std::vector<uint32_t>* sizes, std::vector<Value>* all) {
  for (auto& b : obarray_arg(ob)->buckets) {
    sizes->push_back(uint32_t(b.size()));
    all->insert(all->end(), b.begin(), b.end());
  }
}
void obarray_set_buckets(Value ob, int bits, const std::vector<uint32_t>& sizes, std::vector<Value>&& all) {
  Obarray* o = obarray_arg(ob);
  o->bits = bits;
  o->buckets = std::vector<Bucket>(sizes.size());
  o->pool = std::move(all);
  o->count = o->pool.size();
  Value* at = o->pool.data();
  for (size_t i = 0; i < sizes.size(); at += sizes[i++]) o->buckets[i].lend(at, sizes[i]);
}
Value make_obarray_object(int bits) { return make_native(PVec::Obarray, new Obarray(bits)); }
// A symbol object for the restorer: fresh and uninterned (the restorer
// fills every field).
Value dump_new_symbol() { return make_symbol_value(alloc_symbol(Qnil)); }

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
    Value* found = o->find(n);
    if (!found) return Qnil;
    if (symbolp(name) && !(*found == name)) return Qnil;
    return *found;
  });
  DEFUN("unintern", (Value name, Opt<Value> ob) -> Value {
    Obarray* o = obarray_arg(ob.value_or(Qnil));
    std::string_view n;
    std::string longhand;
    if (symbolp(name)) n = symbol_name(name);
    else if (stringp(name)) n = xstring(name)->sv();
    else wrong_type(Qstringp, name);
    if (stringp(name) && expand_shorthand(n, &longhand)) n = longhand;
    Value* found = o->find(n);
    if (!found) return Qnil;
    if (symbolp(name) && !(*found == name)) return Qnil;
    Value sym = *found;
    xsymbol(sym)->interned = 0;
    o->erase(sym);
    return Qt;
  });
  DEFUN("mapatoms", (Value fn, Opt<Value> ob) -> Value {
    Obarray* o = obarray_arg(ob.value_or(Qnil));
    GcVec syms;
    o->each([&](Value v) { syms.push_back(v); });
    for (Value s : syms) funcall_lisp(fn, {s});
    return Qnil;
  });
  DEFUN("obarray-make", (Opt<Value> size) -> Value {
    // lread.c Fobarray_make: SIZE must be nil or a natural number.
    if (size && !nilp(*size) && !(fixnump(*size) && xfixnum(*size) >= 0)) wrong_type(Qwholenump, *size);
    int bits = 3;
    if (size && fixnump(*size)) {
      uint64_t n = uint64_t(xfixnum(*size));
      bits = n ? std::bit_width(n - 1) : 0;   // stdc_bit_width (n - 1)
    }
    return make_native(PVec::Obarray, new Obarray(bits));
  });
  DEFUN("obarrayp", (Value x) -> bool { return pvecp(x, PVec::Obarray); });
  DEFUN("obarray-clear", (Value ob) -> Value {
    Obarray* o = obarray_arg(ob);
    o->each([](Value v) { xsymbol(v)->interned = 0; });
    o->clear();
    return Qnil;
  });
  DEFUN("make-symbol", (Str name) -> Value { return make_uninterned_symbol(name.value()); });

  DEFUN("symbol-name", (Sym s) -> Value { return s->name; });
  DEFUN("internal--obarray-size", (Value ob) -> int64_t { return int64_t(obarray_arg(ob)->count); });
  DEFUN("internal--obarray-buckets", (Value ob) -> Value {
    Obarray* o = obarray_arg(ob);
    Value ret = Qnil;
    GcRoot keep(ret);
    for (auto& b : o->buckets) {
      Value bucket = Qnil;
      for (Value s : b) bucket = cons(s, bucket);   // newest first
      ret = cons(bucket, ret);
    }
    return funcall_lisp(Q<"nreverse">, {ret});
  });
}

}  // namespace el
