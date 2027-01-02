// gc.hpp — allocator + mark/sweep collector.
#pragma once
#include "core/value.hpp"
#include <atomic>
#include <vector>

namespace el {

struct WeakHolder;
struct Tracer {
  std::vector<Value> stack;
  std::vector<WeakHolder*> weak;   // weak objects seen this cycle
  bool par = false;                // marking with helper threads: atomic mark bits
  void mark(Value v);
  void mark_range(const Value* p, size_t n) { for (size_t i = 0; i < n; ++i) mark(p[i]); }
};

// True if V survives the current collection (non-heap values always do).
// Only meaningful during a GC, after marking.
bool gc_marked(Value v);

// Weak containers (weak hash tables): trace() registers the object in
// Tracer::weak instead of marking weak slots. After the mark phase the
// collector calls weak_pass() on every holder until none marks anything new
// (ephemeron fixpoint), then weak_sweep() to drop entries whose weak parts died.
struct WeakHolder {
  virtual ~WeakHolder() = default;
  virtual bool weak_pass(Tracer& t) = 0;   // returns true if it marked something
  virtual void weak_sweep() = 0;
};

// Polymorphic C++ objects owned by the Lisp heap (compiled code, hash
// tables, obarrays ...). Wrapped by a VecLike of type `type`.
struct NativeObj {
  virtual ~NativeObj() = default;
  virtual void trace(Tracer&) {}
};
struct NativeBox : VecLike { NativeObj* obj; };
Value make_native(PVec type, NativeObj* obj);
template <class T> inline T* native_of(Value v) { return static_cast<T*>(static_cast<NativeBox*>(xvec(v))->obj); }

// Roots.
void staticpro(Value* p);
// A std::vector<Value> visible to the collector (for C++-side temporaries).
struct GcVec : std::vector<Value> {
  GcVec* prev; GcVec* next;
  GcVec();
  GcVec(const GcVec&) = delete;
  ~GcVec();
};
// Single rooted value with RAII.
struct GcRoot {
  Value v; GcRoot* prev;
  explicit GcRoot(Value x);
  ~GcRoot();
};

void gc_set_stack_bottom(void* p);
void garbage_collect();
// What each kind of object takes after a collection (alloc.c's total_...),
// and in *REST the bytes that are none of these's own size.
struct GcPoolUse { const char* name; int64_t size, used, free; };
std::vector<GcPoolUse> gc_pool_use(int64_t* rest);
extern uint64_t gc_threshold;
extern uint64_t gc_bytes_since;
extern uint64_t gc_count;
extern bool gc_inhibit;
// No collection while one of these is: for values kept where the collector
// doesn't look (a vector's, a run list's own memory).
struct NoGc {
  bool was = gc_inhibit;
  NoGc() { gc_inhibit = true; }
  ~NoGc() { gc_inhibit = was; }
  NoGc(const NoGc&) = delete;
};
// Idle collection: with gc_defer_to_idle set, allocation only collects past
// a hard ceiling; the host calls gc_idle_point() when Lisp waits for input
// (after the frame is published), which collects if the soft threshold was
// crossed. Returns true if it collected.
extern bool gc_defer_to_idle;
extern uint64_t gc_idle_count;
// Set by any thread when input arrives. An idle collection polls it while
// marking and, if set, discards its marks and returns without collecting
// (marking has no side effects); the debt is retried at the next idle point.
extern std::atomic<bool> gc_abort_idle;
extern uint64_t gc_idle_aborts;
bool gc_wanted();
bool gc_idle_point();
extern bool profiler_memory_running;    // runtime/profiler.cpp
void malloc_probe(size_t size);         // alloc.c malloc_probe

enum Pool : uint8_t { P_CONS, P_FLOAT, P_SYMBOL, P_STRING, P_VEC_FIRST };
void* gc_alloc_pool(int pool_kind, size_t bytes);
// N objects at once, side by side in blocks of their own: where each of them
// lies, nothing written there yet (the snapshot's, filled in by many threads).
struct GcRun {
  std::vector<char*> first;   // of each block
  uint32_t per = 1, size = 0;
  char* at(size_t i) const { return first[i / per] + (i % per) * size; }
};
GcRun gc_alloc_run(int pool_kind, size_t bytes, size_t n);
int gc_pool_of(size_t bytes);   // the pool of a vector this long; -1 past the largest
// Every symbol and vector there is, in the order of their blocks: the same at
// each start, as long as what made them is.
void gc_each_symbol_and_vector(void (*f)(void* ctx, Value v), void* ctx);
// Strings' bytes between these are the mapped snapshot's, not malloc's.
extern const uint8_t *snapshot_bytes, *snapshot_bytes_end;
void free_string_bytes(uint8_t* p);

// Inline allocation cursor over one block's alloc bitmap. The fast path is a
// load, a ctz and an or; the slow path (next block, GC trigger) is out of line.
// Objects come back uninitialized: callers must write every field.
struct FastPool {
  uint64_t* word = nullptr;
  uint64_t* end = nullptr;
  char* base = nullptr;        // address of object 0 of *word
  uint32_t objsize = 0;
  uint8_t pool = 0;
};
extern FastPool fast_cons_pool, fast_float_pool;
void* fast_alloc_slow(FastPool& fp);

[[gnu::always_inline]] inline void* fast_alloc(FastPool& fp) {
  while (fp.word < fp.end) [[likely]] {
    uint64_t free_bits = ~*fp.word;
    if (free_bits) [[likely]] {
      int bit = __builtin_ctzll(free_bits);
      *fp.word |= uint64_t(1) << bit;
      return fp.base + size_t(bit) * fp.objsize;
    }
    ++fp.word;
    fp.base += size_t(64) * fp.objsize;
  }
  return fast_alloc_slow(fp);
}

}  // namespace el
