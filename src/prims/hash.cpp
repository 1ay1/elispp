// prims/hash.cpp — hash tables (insertion-ordered like Emacs), bool-vectors, char-tables.
#include <vector>
#include "gc/heap.hpp"
#include "io/print.hpp"
#include "prims/defun.hpp"

namespace el {

// ------------------------------------------------------------ hash tables
struct HashTest {
  Value name;
  Value cmp_fn = Qnil, hash_fn = Qnil;   // user-defined tests
  int kind;                              // 0 eq, 1 eql, 2 equal, 3 user
};

struct HashTable final : NativeObj {
  HashTest test;
  Value weakness = Qnil;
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
    t.mark_range(keys.data(), keys.size());
    t.mark_range(vals.data(), vals.size());
  }

  uint64_t hash(Value k) const {
    switch (test.kind) {
      case 0: return sxhash_eq(k);
      case 1: return sxhash_eql(k);
      case 2: return sxhash_equal(k);
      default: {
        Value h = funcall_lisp(test.hash_fn, {k});
        return fixnump(h) ? sxhash_eq(h) : sxhash_equal(h);
      }
    }
  }
  bool same(Value a, Value b) const {
    switch (test.kind) {
      case 0: return a == b;
      case 1: return eql(a, b);
      case 2: return a == b || equal(a, b);
      default: return !nilp(funcall_lisp(test.cmp_fn, {a, b}));
    }
  }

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
  int32_t lookup(Value k) const { return count ? find(k, hash(k)) : -1; }

  void put(Value k, Value v) {
    uint64_t h = hash(k);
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
    int32_t i = lookup(k);
    if (i < 0) return;
    keys[size_t(i)] = Qunbound;
    vals[size_t(i)] = Qnil;
    free_slots.push_back(i);
    --count;
    rehash();   // simple and correct; tombstone-free
  }
  void clear() {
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
  h->weakness = weak;
  return make_native(PVec::HashTable, h);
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
  for (Value l = data; consp(l); l = cdr(XCDR(l))) ht->put(XCAR(l), car(XCDR(l)));
  return h;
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

// ------------------------------------------------------------ char-tables
// Representation: slots [0]=default [1]=parent [2]=purpose [3]=ascii-cache
// [4]=extra-slots-count, [5..5+extra) extra slots, then a Lisp hash table
// mapping chars to values plus a sorted range list. Simple and exact.
enum { CT_DEFAULT, CT_PARENT, CT_PURPOSE, CT_ASCII, CT_NEXTRA, CT_MAP, CT_RANGES, CT_FIXED };

bool char_table_p(Value v) { return pvecp(v, PVec::CharTable); }

static Value ct_slot(Value ct, int i) { return xvector(ct)->items()[i]; }

Value make_char_table(Value purpose, Value init) {
  int64_t extra = 0;
  if (symbolp(purpose) && !nilp(purpose)) {
    Value n = get(purpose, Q<"char-table-extra-slots">);
    if (fixnump(n)) extra = xfixnum(n);
  }
  Value v = make_pvec(PVec::CharTable, CT_FIXED + extra, Qnil);
  Value* it = xvector(v)->items();
  it[CT_DEFAULT] = init;
  it[CT_PURPOSE] = purpose;
  it[CT_NEXTRA] = make_fixnum(extra);
  it[CT_MAP] = new_hash_table({Qeq, Qnil, Qnil, 0}, Qnil);
  it[CT_RANGES] = Qnil;
  return v;
}

Value char_table_ref(Value ct, int64_t c) {
  for (Value t = ct; char_table_p(t); t = ct_slot(t, CT_PARENT)) {
    HashTable* h = native_of<HashTable>(ct_slot(t, CT_MAP));
    int32_t i = h->lookup(make_fixnum(c));
    if (i >= 0 && !nilp(h->vals[size_t(i)])) return h->vals[size_t(i)];
    for (Value r = ct_slot(t, CT_RANGES); consp(r); r = XCDR(r)) {
      Value e = XCAR(r);   // (FROM TO . VAL)
      if (xfixnum(XCAR(e)) <= c && c <= xfixnum(XCAR(XCDR(e))) && !nilp(XCDR(XCDR(e)))) {
        if (i < 0) return XCDR(XCDR(e));
      }
    }
    if (!nilp(ct_slot(t, CT_DEFAULT))) return ct_slot(t, CT_DEFAULT);
  }
  return Qnil;
}

Value char_table_set(Value ct, int64_t c, Value v) {
  native_of<HashTable>(ct_slot(ct, CT_MAP))->put(make_fixnum(c), v);
  return v;
}

static void char_table_set_range(Value ct, int64_t from, int64_t to, Value v) {
  if (to - from < 256) {
    for (int64_t c = from; c <= to; ++c) char_table_set(ct, c, v);
    return;
  }
  // Remove point entries in range so the range wins.
  HashTable* h = native_of<HashTable>(ct_slot(ct, CT_MAP));
  std::vector<Value> kill;
  for (size_t i = 0; i < h->keys.size(); ++i)
    if (fixnump(h->keys[i]) && xfixnum(h->keys[i]) >= from && xfixnum(h->keys[i]) <= to) kill.push_back(h->keys[i]);
  for (Value k : kill) h->remove(k);
  xvector(ct)->items()[CT_RANGES] = cons(cons(make_fixnum(from), cons(make_fixnum(to), v)), ct_slot(ct, CT_RANGES));
}

Value make_char_table_from_vector(Value v, bool sub) {
  // Printed char-tables are not round-tripped exactly; produce an empty table.
  return make_char_table(Qnil, Qnil);
}

// ------------------------------------------------------------ primitives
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

  DEFUN("make-char-table", (Value purpose, Opt<Value> init) -> Value {
    return make_char_table(purpose, init.value_or(Qnil));
  });
  DEFUN("char-table-p", (Value v) -> bool { return char_table_p(v); });
  DEFUN("char-table-subtype", (Value ct) -> Value { return ct_slot(ct, CT_PURPOSE); });
  DEFUN("char-table-parent", (Value ct) -> Value { return ct_slot(ct, CT_PARENT); });
  DEFUN("set-char-table-parent", (Value ct, Value p) -> Value { xvector(ct)->items()[CT_PARENT] = p; return p; });
  DEFUN("char-table-extra-slot", (Value ct, Nat n) -> Value {
    if (n >= xfixnum(ct_slot(ct, CT_NEXTRA))) args_out_of_range(ct, n);
    return ct_slot(ct, int(CT_FIXED + n));
  });
  DEFUN("set-char-table-extra-slot", (Value ct, Nat n, Value v) -> Value {
    if (n >= xfixnum(ct_slot(ct, CT_NEXTRA))) args_out_of_range(ct, n);
    return xvector(ct)->items()[CT_FIXED + n] = v;
  });
  DEFUN("char-table-range", (Value ct, Value range) -> Value {
    if (nilp(range)) return ct_slot(ct, CT_DEFAULT);
    if (fixnump(range)) return char_table_ref(ct, xfixnum(range));
    if (consp(range)) return char_table_ref(ct, xfixnum(XCAR(range)));
    return Qnil;
  });
  DEFUN("set-char-table-range", (Value ct, Value range, Value v) -> Value {
    if (nilp(range)) xvector(ct)->items()[CT_DEFAULT] = v;
    else if (range == Qt) char_table_set_range(ct, 0, MAX_CHAR, v);
    else if (fixnump(range)) char_table_set(ct, xfixnum(range), v);
    else if (consp(range)) char_table_set_range(ct, xfixnum(XCAR(range)), xfixnum(XCDR(range)), v);
    return v;
  });
  DEFUN("map-char-table", (Value fn, Value ct) -> Value {
    HashTable* h = native_of<HashTable>(ct_slot(ct, CT_MAP));
    GcVec ks, vs;
    for (size_t i = 0; i < h->keys.size(); ++i)
      if (!(h->keys[i] == Qunbound) && !nilp(h->vals[i])) { ks.push_back(h->keys[i]); vs.push_back(h->vals[i]); }
    for (Value r = ct_slot(ct, CT_RANGES); consp(r); r = XCDR(r)) {
      Value e = XCAR(r);
      ks.push_back(cons(XCAR(e), XCAR(XCDR(e))));
      vs.push_back(XCDR(XCDR(e)));
    }
    for (size_t i = 0; i < ks.size(); ++i) funcall_lisp(fn, {ks[i], vs[i]});
    return Qnil;
  });
  DEFUN("optimize-char-table", (Value ct, Opt<Value> test) -> Value { return Qnil; });
  DEFUN("unicode-property-table-internal", (Value p) -> Value { return Qnil; });
}

}  // namespace el
