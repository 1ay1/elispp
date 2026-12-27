// prims/hash.cpp — hash tables (insertion-ordered like Emacs), bool-vectors, char-tables.
#include <vector>
#include "gc/heap.hpp"
#include "io/print.hpp"
#include "prims/defun.hpp"
#include "prims/tail.hpp"

namespace el {

extern bool symbols_with_pos_enabled_flag;
bool symbols_with_pos_eq(Value a, Value b);
bool symbol_with_pos_p(Value v);
Value symbol_with_pos_sym(Value v);

// ------------------------------------------------------------ hash tables
struct HashTest {
  Value name;
  Value cmp_fn = Qnil, hash_fn = Qnil;   // user-defined tests
  int kind;                              // 0 eq, 1 eql, 2 equal, 3 user
};

struct HashTable final : NativeObj, WeakHolder {
  HashTest test;
  Value weakness = Qnil;
  int weak_kind = 0;                     // 0 none, 1 key, 2 value, 3 key-or-value, 4 key-and-value
  std::vector<Value> keys, vals;         // insertion order; Qunbound key = free slot
  std::vector<uint64_t> hashes;
  std::vector<int32_t> buckets;          // open addressing over entry indices
  std::vector<int32_t> free_slots;
  int64_t count = 0;

  void trace(Tracer& t) override {
    t.mark(test.name);
    t.mark(test.cmp_fn);
    t.mark(test.hash_fn);
    t.mark(weakness);
    if (weak_kind == 0) {
      t.mark_range(keys.data(), keys.size());
      t.mark_range(vals.data(), vals.size());
    } else {
      t.weak.push_back(this);   // entries are marked by weak_pass (fns.c sweep_weak_table)
    }
  }

  // An entry survives if: key: key live; value: value live; key-or-value:
  // either live; key-and-value: both live. A surviving entry keeps the rest
  // of itself alive.
  bool entry_survives(size_t i) const {
    bool k = gc_marked(keys[i]), v = gc_marked(vals[i]);
    switch (weak_kind) {
      case 1: return k;
      case 2: return v;
      case 3: return k || v;
      default: return k && v;
    }
  }
  bool weak_pass(Tracer& t) override {
    bool marked = false;
    for (size_t i = 0; i < keys.size(); ++i) {
      if (keys[i] == Qunbound || !entry_survives(i)) continue;
      if (!gc_marked(keys[i])) { t.mark(keys[i]); marked = true; }
      if (!gc_marked(vals[i])) { t.mark(vals[i]); marked = true; }
    }
    return marked;
  }
  void weak_sweep() override {
    bool removed = false;
    for (size_t i = 0; i < keys.size(); ++i) {
      if (keys[i] == Qunbound || entry_survives(i)) continue;
      keys[i] = Qunbound;
      vals[i] = Qnil;
      free_slots.push_back(int32_t(i));
      --count;
      removed = true;
    }
    if (removed) rehash();
  }

  uint64_t hash(Value k) const {
    switch (test.kind) {
      case 0:
      case 1:
        // fns.c sxhash_eq: with symbols-with-pos-enabled a symbol with
        // position hashes (and compares, see same) as its bare symbol.
        if (symbols_with_pos_enabled_flag && symbol_with_pos_p(k)) [[unlikely]] k = symbol_with_pos_sym(k);
        return test.kind == 0 ? sxhash_eq(k) : sxhash_eql(k);
      case 2: return sxhash_equal(k);
      default: {
        // fns.c: a user hash function runs with the table immutable.
        Value h;
        bool saved = is_mutable;
        const_cast<HashTable*>(this)->is_mutable = false;
        try { h = funcall_lisp(test.hash_fn, {k}); } catch (...) { const_cast<HashTable*>(this)->is_mutable = saved; throw; }
        const_cast<HashTable*>(this)->is_mutable = saved;
        return fixnump(h) ? sxhash_eq(h) : sxhash_equal(h);
      }
    }
  }
  bool same(Value a, Value b) const {
    switch (test.kind) {
      case 0: return a == b || (symbols_with_pos_enabled_flag && symbols_with_pos_eq(a, b));
      case 1: return eql(a, b) || (symbols_with_pos_enabled_flag && symbols_with_pos_eq(a, b));
      case 2: return a == b || equal(a, b);
      default: {
        bool saved = is_mutable;
        const_cast<HashTable*>(this)->is_mutable = false;
        Value r;
        try { r = funcall_lisp(test.cmp_fn, {a, b}); } catch (...) { const_cast<HashTable*>(this)->is_mutable = saved; throw; }
        const_cast<HashTable*>(this)->is_mutable = saved;
        return !nilp(r);
      }
    }
  }
  bool is_mutable = true;
  // fns.c check_mutable_hash_table.
  void check_mutable() const {
    if (!is_mutable) xsignal2(Qerror, make_string_auto("hash table test modifies table"), self);
  }
  Value self = Qnil;   // weak back-reference for error data

  void rehash() {
    size_t n = 16;
    while (n < size_t(count) * 2 + 8) n <<= 1;
    buckets.assign(n, -1);
    for (size_t i = 0; i < keys.size(); ++i)
      if (!(keys[i] == Qunbound)) insert_bucket(int32_t(i));
  }
  void insert_bucket(int32_t idx) {
    size_t mask = buckets.size() - 1;
    for (size_t b = hashes[size_t(idx)] & mask;; b = (b + 1) & mask)
      if (buckets[b] < 0) { buckets[b] = idx; return; }
  }
  // Returns entry index or -1.
  int32_t find(Value k, uint64_t h) const {
    if (buckets.empty()) return -1;
    size_t mask = buckets.size() - 1;
    for (size_t b = h & mask;; b = (b + 1) & mask) {
      int32_t i = buckets[b];
      if (i == -1) return -1;
      if (i >= 0 && hashes[size_t(i)] == h && same(keys[size_t(i)], k)) return i;
    }
  }
  int32_t lookup(Value k) const {
    if (!count) return -1;
    // An `eq' table (the usual): no test to choose, a key is itself.
    if (test.kind == 0 && !symbols_with_pos_enabled_flag) [[likely]] {
      const uint64_t h = sxhash_eq(k);
      const size_t mask = buckets.size() - 1;
      for (size_t b = h & mask;; b = (b + 1) & mask) {
        const int32_t i = buckets[b];
        if (i == -1) return -1;
        if (i >= 0 && keys[size_t(i)] == k) return i;
      }
    }
    return find(k, hash(k));
  }

  void put(Value k, Value v) {
    check_mutable();
    uint64_t h = hash(k);
    check_mutable();
    int32_t i = find(k, h);
    if (i >= 0) { vals[size_t(i)] = v; return; }
    if (!free_slots.empty()) {
      i = free_slots.back();
      free_slots.pop_back();
      keys[size_t(i)] = k;
      vals[size_t(i)] = v;
      hashes[size_t(i)] = h;
    } else {
      i = int32_t(keys.size());
      keys.push_back(k);
      vals.push_back(v);
      hashes.push_back(h);
    }
    ++count;
    if (buckets.empty() || size_t(count) * 2 > buckets.size()) rehash();
    else insert_bucket(i);
  }
  void remove(Value k) {
    check_mutable();
    int32_t i = lookup(k);
    check_mutable();
    if (i < 0) return;
    keys[size_t(i)] = Qunbound;
    vals[size_t(i)] = Qnil;
    free_slots.push_back(i);
    --count;
    rehash();   // simple and correct; tombstone-free
  }
  void clear() {
    check_mutable();
    keys.clear(); vals.clear(); hashes.clear(); buckets.clear(); free_slots.clear();
    count = 0;
  }
};

template <> struct TypeTraits<HashTable> {
  static bool test(Value v) { return pvecp(v, PVec::HashTable); }
  static Value predicate() { return Q<"hash-table-p">; }
  static HashTable* unbox(Value v) { return native_of<HashTable>(v); }
  static constexpr bool is_fixnum = false;
};
using HT = Ref<HashTable>;

static HashTest resolve_test(Value name) {
  if (nilp(name) || name == Qeql) return {Qeql, Qnil, Qnil, 1};
  if (name == Qeq) return {Qeq, Qnil, Qnil, 0};
  if (name == Qequal) return {Qequal, Qnil, Qnil, 2};
  Value def = get(name, Q<"hash-table-test">);
  if (!consp(def)) xsignal2(Qerror, make_string_auto("Invalid hash table test"), name);
  return {name, car(def), car(cdr(def)), 3};
}

static Value new_hash_table(HashTest t, Value weak) {
  HashTable* h = new HashTable;
  h->test = t;
  if (weak == Qt) weak = Q<"key-and-value">;
  if (nilp(weak)) h->weak_kind = 0;
  else if (weak == Q<"key">) h->weak_kind = 1;
  else if (weak == Q<"value">) h->weak_kind = 2;
  else if (weak == Q<"key-or-value">) h->weak_kind = 3;
  else if (weak == Q<"key-and-value">) h->weak_kind = 4;
  else xsignal2(Qerror, make_string_auto("Invalid hash table weakness"), weak);
  h->weakness = weak;
  Value v = make_native(PVec::HashTable, h);
  h->self = v;
  return v;
}

Value make_hash_table_from_read(Value plist) {
  Value test = Qnil, data = Qnil, weak = Qnil;
  for (Value l = plist; consp(l) && consp(XCDR(l)); l = XCDR(XCDR(l))) {
    Value k = XCAR(l), v = XCAR(XCDR(l));
    if (k == Qtest) test = v;
    else if (k == Qdata) data = v;
    else if (k == Qweakness) weak = v;
  }
  Value h = new_hash_table(resolve_test(test), weak);
  HashTable* ht = native_of<HashTable>(h);
  GcRoot keep(h);
  {
    // lread.c hash_table_from_plist: DATA must be a proper list.
    Value l = data;
    for (TailCheck tc(data); consp(l); l = XCDR(l), tc.step(l)) {}
    if (!nilp(l)) wrong_type(Qlistp, data);
  }
  for (Value l = data; consp(l); l = cdr(XCDR(l))) ht->put(XCAR(l), car(XCDR(l)));
  return h;
}

// Reader #N= support: replace placeholder PH by OBJ in keys and values (the
// keys' hashes may change, so rebuild the index).
void hash_table_substitute(Value hv, Value ph, Value obj) {
  HashTable* h = native_of<HashTable>(hv);
  bool changed = false;
  for (size_t i = 0; i < h->keys.size(); ++i) {
    if (h->keys[i] == Qunbound) continue;
    if (h->keys[i] == ph) { h->keys[i] = obj; changed = true; }
    if (h->vals[i] == ph) h->vals[i] = obj;
  }
  if (changed) {
    for (size_t i = 0; i < h->keys.size(); ++i)
      if (!(h->keys[i] == Qunbound)) h->hashes[i] = h->hash(h->keys[i]);
    h->rehash();
  }
}

// Helpers for C++ subsystems (src/libs/json.cpp).
Value make_equal_hash_table() { return new_hash_table({Qequal, Qnil, Qnil, 2}, Qnil); }
Value make_eq_hash_table() { return new_hash_table({Qeq, Qnil, Qnil, 0}, Qnil); }

// ---------------------------------------------------------------- snapshot
// dump/pdump.cpp: a table is described by its test, weakness and live
// entries in insertion order; restoring re-inserts them so hashes are
// recomputed (eq hashes are addresses, which differ in a new process).
void hash_table_dump_header(Value h, Value* test_name, Value* cmp, Value* hfn, int* kind, Value* weak) {
  HashTable* t = native_of<HashTable>(h);
  *test_name = t->test.name;
  *cmp = t->test.cmp_fn;
  *hfn = t->test.hash_fn;
  *kind = t->test.kind;
  *weak = t->weakness;
}
void hash_table_dump_entries(Value h, std::vector<Value>* kv) {
  HashTable* t = native_of<HashTable>(h);
  for (size_t i = 0; i < t->keys.size(); ++i)
    if (!(t->keys[i] == Qunbound)) { kv->push_back(t->keys[i]); kv->push_back(t->vals[i]); }
}
Value hash_table_restore_shell(Value test_name, Value cmp, Value hfn, int kind, Value weak) {
  return new_hash_table({test_name, cmp, hfn, kind}, weak);
}
void hash_table_set_test(Value h, Value test_name, Value cmp, Value hfn, int kind, Value weak) {
  HashTable* t = native_of<HashTable>(h);
  t->test = {test_name, cmp, hfn, kind};
  t->weakness = weak;
  t->weak_kind = nilp(weak) ? 0 : weak == Q<"key"> ? 1 : weak == Q<"value"> ? 2 : weak == Q<"key-or-value"> ? 3 : 4;
}
// Re-insert entries; user-defined tests call Lisp, so they are hashed with
// the table's own functions (all objects exist by then).
void hash_table_restore_entries(Value h, const std::vector<Value>& kv) {
  HashTable* t = native_of<HashTable>(h);
  t->keys.clear(); t->vals.clear(); t->hashes.clear(); t->buckets.clear(); t->free_slots.clear();
  t->count = 0;
  for (size_t i = 0; i + 1 < kv.size(); i += 2) t->put(kv[i], kv[i + 1]);
}
Value hash_table_get(Value h, Value k, Value dflt) {
  HashTable* t = native_of<HashTable>(h);
  int64_t i = t->lookup(k);
  return i < 0 ? dflt : t->vals[size_t(i)];
}
void hash_table_remove(Value h, Value k) { native_of<HashTable>(h)->remove(k); }
void hash_table_put(Value h, Value k, Value v) { native_of<HashTable>(h)->put(k, v); }
Value hash_table_test_name(Value h) { return native_of<HashTable>(h)->test.name; }
Value hash_table_weakness_of(Value h) { return native_of<HashTable>(h)->weakness; }
int64_t hash_table_count_of(Value h) { return native_of<HashTable>(h)->count; }
void hash_table_each(Value hv, void (*fn)(void*, Value, Value), void* ctx) {
  HashTable* h = native_of<HashTable>(hv);
  for (size_t i = 0; i < h->keys.size(); ++i)
    if (!(h->keys[i] == Qunbound)) fn(ctx, h->keys[i], h->vals[i]);
}

std::string hash_table_print(Value hv, bool escape, void (*pr)(std::string&, Value, bool)) {
  HashTable* h = native_of<HashTable>(hv);
  std::string out = "#s(hash-table";
  if (h->test.kind != 1) { out += " test "; pr(out, h->test.name, escape); }
  if (!nilp(h->weakness)) { out += " weakness "; pr(out, h->weakness, escape); }
  if (h->count) {
    out += " data (";
    bool first = true;
    for (size_t i = 0; i < h->keys.size(); ++i) {
      if (h->keys[i] == Qunbound) continue;
      if (!first) out += ' ';
      first = false;
      pr(out, h->keys[i], escape);
      out += ' ';
      pr(out, h->vals[i], escape);
    }
    out += ')';
  }
  out += ')';
  return out;
}

// ------------------------------------------------------------ bool-vectors
struct BoolVector : VecLike {
  int64_t nbits;
  uint8_t* bytes() { return reinterpret_cast<uint8_t*>(this + 1); }
};

Value make_bool_vector(int64_t n, bool init) {
  size_t nbytes = size_t((n + 7) / 8);
  BoolVector* b = static_cast<BoolVector*>(gc_alloc(sizeof(BoolVector) + nbytes));
  b->type = PVec::BoolVector;
  b->size = 0;
  b->nbits = n;
  std::memset(b->bytes(), init ? 0xFF : 0, nbytes);
  return make_vec_value(b);
}
bool bool_vector_p(Value v) { return pvecp(v, PVec::BoolVector); }
// Raw bit storage (bit I is byte I/8, bit I%8); bits past nbits may be set.
const uint8_t* bool_vector_bytes(Value v) { return static_cast<BoolVector*>(xvec(v))->bytes(); }
int64_t bool_vector_size(Value v) { return static_cast<BoolVector*>(xvec(v))->nbits; }
bool bool_vector_ref(Value v, int64_t i) { return (static_cast<BoolVector*>(xvec(v))->bytes()[i / 8] >> (i % 8)) & 1; }
void bool_vector_set(Value v, int64_t i, bool b) {
  uint8_t& byte = static_cast<BoolVector*>(xvec(v))->bytes()[i / 8];
  if (b) byte |= uint8_t(1 << (i % 8));
  else byte &= uint8_t(~(1 << (i % 8)));
}
Value make_bool_vector_from_bytes(int64_t n, std::string_view bits) {
  Value v = make_bool_vector(n, false);
  for (int64_t i = 0; i < n; ++i)
    if (size_t(i / 8) < bits.size() && ((uint8_t(bits[size_t(i / 8)]) >> (i % 8)) & 1)) bool_vector_set(v, i, true);
  return v;
}

// ------------------------------------------------------------ primitives
// gethash and puthash for the compiler's inlined calls: the table, checked, and no call frame.
Value hash_get(Value k, Value table, Value dflt) {
  if (!hashtablep(table)) [[unlikely]] wrong_type(Q<"hash-table-p">, table);
  HashTable* h = native_of<HashTable>(table);
  int32_t i = h->lookup(k);
  return i >= 0 ? h->vals[size_t(i)] : dflt;
}
Value hash_put(Value k, Value v, Value table) {
  if (!hashtablep(table)) [[unlikely]] wrong_type(Q<"hash-table-p">, table);
  native_of<HashTable>(table)->put(k, v);
  return v;
}

EL_INIT(init_hash) {
  DEFUN("make-hash-table", (Rest r) -> Value {
    Value test = Qnil, weak = Qnil;
    for (int64_t i = 0; i < r.n; ++i) {
      Value k = r[i];
      if (k == Qktest || k == Qkweakness || k == Qksize || k == Qkrehash_size || k == Qkrehash_threshold) {
        if (i + 1 >= r.n) xsignal2(Qerror, make_string_auto("Invalid argument list"), k);
        Value v = r[++i];
        if (k == Qktest) test = v;
        else if (k == Qkweakness) weak = v;
      } else if (k == Qkpurecopy) {
        ++i;
      } else {
        xsignal2(Qerror, make_string_auto("Invalid keyword argument"), k);
      }
    }
    return new_hash_table(resolve_test(test), weak);
  });
  // (hash_get / hash_put below: what the compiler inlines for these two)
  DEFUN("gethash", (Value k, HT h, Opt<Value> dflt) -> Value {
    int32_t i = h->lookup(k);
    return i >= 0 ? h->vals[size_t(i)] : dflt.value_or(Qnil);
  });
  DEFUN("puthash", (Value k, Value v, HT h) -> Value { h->put(k, v); return v; });
  DEFUN("remhash", (Value k, HT h) -> Value { h->remove(k); return Qnil; });
  DEFUN("clrhash", (HT h) -> Value { h->clear(); return h; });
  DEFUN("maphash", (Value fn, HT h) -> Value {
    // Snapshot so FN may modify the table.
    GcVec ks, vs;
    for (size_t i = 0; i < h->keys.size(); ++i)
      if (!(h->keys[i] == Qunbound)) { ks.push_back(h->keys[i]); vs.push_back(h->vals[i]); }
    for (size_t i = 0; i < ks.size(); ++i) funcall_lisp(fn, {ks[i], vs[i]});
    return Qnil;
  });
  DEFUN("hash-table-count", (HT h) -> int64_t { return h->count; });
  DEFUN("hash-table-p", (Value v) -> bool { return is<HashTable>(v); });
  DEFUN("hash-table-test", (HT h) -> Value { return h->test.name; });
  DEFUN("hash-table-weakness", (HT h) -> Value { return h->weakness; });
  DEFUN("hash-table-size", (HT h) -> int64_t { return int64_t(h->keys.size()); });
  DEFUN("hash-table-rehash-size", (HT h) -> double { return 1.5; });
  DEFUN("hash-table-rehash-threshold", (HT h) -> double { return 0.8125; });
  DEFUN("copy-hash-table", (HT h) -> Value {
    Value c = new_hash_table(h->test, h->weakness);
    HashTable* n = native_of<HashTable>(c);
    n->keys = h->keys; n->vals = h->vals; n->hashes = h->hashes;
    n->buckets = h->buckets; n->free_slots = h->free_slots; n->count = h->count;
    return c;
  });
  DEFUN("define-hash-table-test", (Sym name, Value cmp, Value hash) -> Value {
    put(name, Q<"hash-table-test">, list2(cmp, hash));
    return Qnil;
  });
  DEFUN("internal--hash-table-histogram", (HT h) -> Value { return Qnil; });
  DEFUN("internal--hash-table-buckets", (HT h) -> Value { return Qnil; });
  DEFUN("internal--hash-table-index-size", (HT h) -> int64_t { return int64_t(h->buckets.size()); });

  DEFUN("make-bool-vector", (Nat n, Value init) -> Value { return make_bool_vector(n, !nilp(init)); });
  DEFUN("bool-vector", (Rest r) -> Value {
    Value v = make_bool_vector(r.n, false);
    for (int64_t i = 0; i < r.n; ++i) bool_vector_set(v, i, !nilp(r[i]));
    return v;
  });
  DEFUN("bool-vector-p", (Value v) -> bool { return bool_vector_p(v); });
  DEFUN("bool-vector-count-population", (Value v) -> int64_t {
    int64_t n = 0;
    for (int64_t i = 0; i < bool_vector_size(v); ++i) n += bool_vector_ref(v, i);
    return n;
  });

}

}  // namespace el
