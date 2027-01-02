// gc.cpp — size-class block allocator and non-moving mark/sweep collector.
//
// Every heap object lives in a 64 KiB-aligned block. A block holds objects
// of exactly one pool (kind + size class) and keeps alloc/mark bitmaps in its
// header, so allocation is "find next zero bit" and interior pointers found
// by the conservative stack scan resolve to object starts in O(1).
#include "gc/heap.hpp"
#include "runtime/runtime.hpp"
#include <bit>
#include <gmp.h>
#include <algorithm>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdio>
#include <mutex>
#include <pthread.h>
#include <sys/mman.h>
#include <thread>
#include <csetjmp>
#include <cstdlib>
#include <string>
#include <typeinfo>
#include <unordered_map>
#include <unordered_set>

namespace el {

void mark_runtime_roots(Tracer&);   // eval.cpp
void mark_obarray_roots(Tracer&);   // obarray.cpp
void finalize_vec(VecLike* v);      // alloc.cpp
void finalize_flush();              // alloc.cpp: deferred work of finalize_vec

// Per-thread GC state (swapped by runtime/thread.cpp on a thread switch).
void* stack_bottom = nullptr;
GcVec* gcvec_head = nullptr;
GcRoot* gcroot_head = nullptr;

namespace {

constexpr uintptr_t BLOCK = 64 * 1024;
constexpr size_t SMALL_HDR = 2048;
constexpr size_t LARGE_HDR = 64;
constexpr int WORDS = 64;  // up to 4096 objects per block

enum Kind : uint8_t { K_CONS, K_FLOAT, K_SYMBOL, K_STRING, K_VEC, K_LARGE };

struct BlockHdr {
  uint8_t kind;
  uint8_t pool;
  uint8_t large_mark;
  uint8_t pad;
  uint32_t objsize;
  uint32_t nobjs;
  uint32_t nwords;
  uint32_t recip;   // floor(2^32 / objsize) + 1: offset * recip >> 32 == offset / objsize for offsets < 64 KiB
  char* first;
};
struct Block : BlockHdr {
  uint64_t alloc[WORDS];
  uint64_t mark[WORDS];
};
static_assert(sizeof(Block) <= SMALL_HDR);
static_assert(sizeof(BlockHdr) <= LARGE_HDR);

// Small classes, then medium ones sized to pack a block's 62 KiB with little
// waste (2..24 objects per block). Only objects past the last class get a
// dedicated allocation.
constexpr uint32_t vec_classes[] = {16, 32, 48, 64, 80, 96, 112, 128, 160, 192, 224, 256,
                                    320, 384, 448, 512, 640, 768, 1024, 1280, 1536, 2048,
                                    2560, 3072, 3584, 4096, 5120, 6144, 7168, 8192, 9216,
                                    10576, 12688, 15872, 21152, 31744};
constexpr int N_VEC_CLASSES = sizeof(vec_classes) / sizeof(vec_classes[0]);
constexpr uint32_t MAX_CLASS = vec_classes[N_VEC_CLASSES - 1];
constexpr int N_POOLS = P_VEC_FIRST + N_VEC_CLASSES;

struct PoolState {
  Kind kind;
  uint32_t objsize;
  std::vector<Block*> blocks;
  size_t cur = 0;   // index into blocks
  uint32_t word = 0;
};

PoolState pools[N_POOLS];
uint8_t vec_class_for16[MAX_CLASS / 16 + 1];  // (bytes+15)/16 -> pool
std::unordered_set<uintptr_t> all_blocks;
std::vector<BlockHdr*> large_objects;
uintptr_t heap_lo = UINTPTR_MAX, heap_hi = 0;
std::vector<Value*> static_roots;
bool pools_ready = false;
uint64_t live_bytes = 0;

void reserve_region();
void init_pools() {
  pools[P_CONS] = {K_CONS, sizeof(Cons), {}};
  pools[P_FLOAT] = {K_FLOAT, sizeof(Float), {}};
  pools[P_SYMBOL] = {K_SYMBOL, sizeof(Symbol), {}};
  pools[P_STRING] = {K_STRING, sizeof(String), {}};
  for (int i = 0; i < N_VEC_CLASSES; ++i) pools[P_VEC_FIRST + i] = {K_VEC, vec_classes[i], {}};
  int c = 0;
  for (int u = 0; u <= int(MAX_CLASS / 16); ++u) {
    while (vec_classes[c] < uint32_t(u * 16)) ++c;
    vec_class_for16[u] = uint8_t(P_VEC_FIRST + c);
  }
  pools_ready = true;
  reserve_region();
}

void note_range(uintptr_t a, size_t n) {
  heap_lo = std::min(heap_lo, a);
  heap_hi = std::max(heap_hi, a + n);
}

// Block memory comes from 4 MiB arenas carved into aligned blocks, and swept
// blocks go back on a free list: no malloc/mmap per block (glibc serves a
// 64 KiB-aligned aligned_alloc with its own mmap) and no munmap per sweep.
// Free blocks beyond a reserve have their pages returned with MADV_FREE.
std::vector<void*> free_blocks;
size_t free_blocks_advised = 0;   // free_blocks[0, advised) have had their pages released
constexpr size_t ARENA_BLOCKS = 64;
constexpr size_t FREE_RESERVE = 256;   // 16 MiB kept hot

// ── the region (heap.hpp) ──
// A pool has its own addresses there: how many conses a longer environment takes
// must not move a symbol.
constexpr uintptr_t BASE_BLOCKS = 128;   // a pool's: 8 MiB
constexpr uintptr_t IMAGE_FROM = uintptr_t(512) << 20, IMAGE_MOST = uintptr_t(1) << 30;
static_assert(BASE_BLOCKS * BLOCK * N_POOLS <= IMAGE_FROM);
#if defined(__aarch64__)
constexpr uintptr_t REGION_WANTED = 0x2000000000;     // (39 bits are all some have)
#else
constexpr uintptr_t REGION_WANTED = 0x200000000000;
#endif
GcRegion region;
bool in_base = true;
uint32_t base_used[N_POOLS];

void reserve_region() {
  const size_t len = IMAGE_FROM + IMAGE_MOST;
  int flags = MAP_PRIVATE | MAP_ANONYMOUS;
#ifdef MAP_NORESERVE
  flags |= MAP_NORESERVE;
#endif
  void* const want = reinterpret_cast<void*>(REGION_WANTED);
  void* at = mmap(want, len, PROT_NONE, flags, -1, 0);   // (a wish: never over what is there)
  if (at != want) {
    if (at != MAP_FAILED) munmap(at, len);
    at = mmap(nullptr, len + BLOCK, PROT_NONE, flags, -1, 0);
    if (at == MAP_FAILED) return;
  }
  region.at = (uintptr_t(at) + BLOCK - 1) & ~(BLOCK - 1);
  region.image = region.at + IMAGE_FROM;
  region.end = region.at + len;
#ifdef MADV_NOHUGEPAGE
  madvise(reinterpret_cast<void*>(region.at), IMAGE_FROM, MADV_NOHUGEPAGE);   // (a few pages of each pool's)
#endif
}

void* base_block(int pool) {
  constexpr uint32_t step = 16;
  uint32_t& n = base_used[pool];
  if (!region.at || n == BASE_BLOCKS) return nullptr;
  const uintptr_t at = region.at + (uintptr_t(pool) * BASE_BLOCKS + n) * BLOCK;
  if (n % step == 0) {
    if (mprotect(reinterpret_cast<void*>(at), step * BLOCK, PROT_READ | PROT_WRITE) != 0) return nullptr;
    note_range(at, step * BLOCK);
  }
  ++n;
  return reinterpret_cast<void*>(at);
}

void* block_mem(int pool) {
  if (in_base)
    if (void* p = base_block(pool)) return p;
  if (free_blocks.empty()) {
    const size_t len = BLOCK * (ARENA_BLOCKS + 1);
    void* raw = mmap(nullptr, len, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    if (raw == MAP_FAILED) throw std::bad_alloc();
    const uintptr_t r = uintptr_t(raw), a = (r + BLOCK - 1) & ~(BLOCK - 1), used = a + BLOCK * ARENA_BLOCKS;
    if (a > r) munmap(raw, a - r);
    if (r + len > used) munmap(reinterpret_cast<void*>(used), r + len - used);
    note_range(a, BLOCK * ARENA_BLOCKS);
    for (size_t i = ARENA_BLOCKS; i-- > 0;) free_blocks.push_back(reinterpret_cast<void*>(a + i * BLOCK));
  }
  void* p = free_blocks.back();
  free_blocks.pop_back();
  if (free_blocks_advised > free_blocks.size()) free_blocks_advised = free_blocks.size();
  return p;
}

void release_block(void* p) { free_blocks.push_back(p); }

// After a sweep: give back the pages of free blocks beyond the reserve.
void trim_free_blocks() {
  if (free_blocks.size() <= FREE_RESERVE) return;
  const size_t excess = free_blocks.size() - FREE_RESERVE;   // the oldest entries
  for (size_t i = free_blocks_advised; i < excess; ++i) madvise(free_blocks[i], BLOCK, MADV_FREE);
  free_blocks_advised = std::max(free_blocks_advised, excess);
}

// The header of a block of POOL to lie at AT, written at B.
void block_header(Block* b, int pool, uintptr_t at) {
  const PoolState& ps = pools[pool];
  std::memset(static_cast<void*>(b), 0, sizeof(Block));
  b->kind = ps.kind;
  b->pool = uint8_t(pool);
  b->objsize = ps.objsize;
  b->recip = uint32_t((uint64_t(1) << 32) / ps.objsize + 1);
  b->nobjs = uint32_t((BLOCK - SMALL_HDR) / ps.objsize);
  if (b->nobjs > WORDS * 64) b->nobjs = WORDS * 64;
  b->nwords = (b->nobjs + 63) / 64;
  b->first = reinterpret_cast<char*>(at) + SMALL_HDR;
  // Bits past nobjs are permanently "allocated" so the allocator skips them.
  if (b->nobjs % 64) b->alloc[b->nwords - 1] = ~uint64_t(0) << (b->nobjs % 64);
}

Block* new_block(int pool) {
  Block* b = static_cast<Block*>(block_mem(pool));
  block_header(b, pool, reinterpret_cast<uintptr_t>(b));
  all_blocks.insert(reinterpret_cast<uintptr_t>(b));
  pools[pool].blocks.push_back(b);
  return b;
}

inline uint64_t tail_mask(const Block* b, uint32_t w) {
  if (w == b->nwords - 1 && (b->nobjs % 64)) return ~uint64_t(0) << (b->nobjs % 64);
  return 0;
}

void* alloc_small(int pool) {
  PoolState& ps = pools[pool];
  for (;;) {
    if (ps.cur >= ps.blocks.size()) {
      new_block(pool);
      ps.cur = ps.blocks.size() - 1;
      ps.word = 0;
    }
    Block* b = ps.blocks[ps.cur];
    while (ps.word < b->nwords) {
      uint64_t free_bits = ~b->alloc[ps.word];
      if (free_bits) {
        int bit = __builtin_ctzll(free_bits);
        b->alloc[ps.word] |= uint64_t(1) << bit;
        char* p = b->first + size_t(ps.word * 64 + bit) * b->objsize;
        std::memset(p, 0, b->objsize);
        return p;
      }
      ++ps.word;
    }
    ++ps.cur;
    ps.word = 0;
  }
}

size_t large_blocks(size_t bytes) { return (LARGE_HDR + bytes + BLOCK - 1) / BLOCK; }

void* alloc_large(size_t bytes) {
  size_t total = large_blocks(bytes) * BLOCK;
  void* mem = std::aligned_alloc(BLOCK, total);
  if (!mem) throw std::bad_alloc();
  BlockHdr* h = static_cast<BlockHdr*>(mem);
  std::memset(h, 0, LARGE_HDR + bytes);
  h->kind = K_LARGE;
  h->objsize = uint32_t(std::min<size_t>(bytes, UINT32_MAX));
  h->nobjs = 1;
  h->first = reinterpret_cast<char*>(h) + LARGE_HDR;
  all_blocks.insert(reinterpret_cast<uintptr_t>(h));
  note_range(reinterpret_cast<uintptr_t>(h), total);
  large_objects.push_back(h);
  return h->first;
}

inline BlockHdr* block_of(uintptr_t p) { return reinterpret_cast<BlockHdr*>(p & ~(BLOCK - 1)); }
// Index of the object containing address P (no division: see BlockHdr::recip).
inline size_t obj_index(const BlockHdr* b, uintptr_t p) {
  return size_t((uint64_t(p - uintptr_t(b->first)) * b->recip) >> 32);
}

inline Tag kind_tag(uint8_t kind) {
  switch (kind) {
    case K_CONS: return T_CONS;
    case K_FLOAT: return T_FLOAT;
    case K_SYMBOL: return T_SYMBOL;
    case K_STRING: return T_STRING;
    default: return T_VEC;
  }
}

// Conservative: is `w` (possibly interior / tagged) a pointer to a live object?
void mark_conservative(Tracer& t, uintptr_t w) {
  if (w < heap_lo || w >= heap_hi) return;
  uintptr_t bb = w & ~(BLOCK - 1);
  if (!all_blocks.contains(bb)) {
    return;
  }
  BlockHdr* h = reinterpret_cast<BlockHdr*>(bb);
  if (h->kind == K_LARGE) {
    if (w >= uintptr_t(h->first)) t.mark(Value{uintptr_t(h->first) + T_VEC});
    return;
  }
  Block* b = static_cast<Block*>(h);
  if (w < uintptr_t(b->first)) return;
  size_t idx = obj_index(b, w);
  if (idx >= b->nobjs) return;
  if (!(b->alloc[idx / 64] & (uint64_t(1) << (idx % 64)))) return;
  t.mark(Value{uintptr_t(b->first + idx * b->objsize) + kind_tag(b->kind)});
}

__attribute__((noinline)) void scan_stack(Tracer& t) {
  jmp_buf regs;
  setjmp(regs);
  __builtin_unwind_init();
  for (size_t i = 0; i < sizeof(regs) / sizeof(uintptr_t); ++i)
    mark_conservative(t, reinterpret_cast<uintptr_t*>(&regs)[i]);
  uintptr_t* lo = reinterpret_cast<uintptr_t*>(__builtin_frame_address(0));
  uintptr_t* hi = static_cast<uintptr_t*>(stack_bottom);
  for (uintptr_t* p = lo; p < hi; ++p) mark_conservative(t, *p);
}

}  // namespace

// Conservatively scan [lo, hi) (a suspended thread's stack or saved registers).
void gc_scan_range(Tracer& t, const void* lo, const void* hi) {
  auto a = reinterpret_cast<uintptr_t>(lo) & ~uintptr_t(7);
  for (auto p = reinterpret_cast<const uintptr_t*>(a); p < static_cast<const uintptr_t*>(hi); ++p)
    mark_conservative(t, *p);
}

namespace {

void trace_symbol(Tracer& t, Symbol* s) {
  if (s->redirect == Redirect::Plain || s->redirect == Redirect::Varalias) t.mark(s->val);
  t.mark(s->function);
  t.mark(s->plist);
  t.mark(s->name);
}

void trace_vec(Tracer& t, VecLike* v) {
  switch (v->type) {
    case PVec::Normal:
    case PVec::Record:
    case PVec::SubCharTable:
      t.mark_range(static_cast<Vector*>(v)->items(), v->size);
      break;
    case PVec::Closure: {
      Closure* c = static_cast<Closure*>(v);
      t.mark(c->code);
      t.mark_range(c->slots(), v->size + v->extra);
      break;
    }
    case PVec::Subr:
      t.mark(static_cast<Subr*>(v)->sym);
      break;
    case PVec::Bignum:
    case PVec::BoolVector:
      break;
    default: {
      NativeObj* o = static_cast<NativeBox*>(v)->obj;
      if (o) o->trace(t);
      // Natives may also carry Lisp slots after the box.
      break;
    }
  }
}

inline void trace_one(Tracer& t, Value v) {
  switch (v.bits & TAG_MASK) {
    case T_CONS: {
      Cons* c = xcons(v);
      t.mark(c->car);
      t.mark(c->cdr);
      break;
    }
    case T_SYMBOL: trace_symbol(t, xsymbol(v)); break;
    case T_STRING: t.mark(xstring(v)->plist); break;
    case T_FLOAT: break;
    case T_VEC: trace_vec(t, xvec(v)); break;
  }
}

// Abortable collections (idle points) poll gc_abort_idle every 256 objects.
bool gc_abortable = false;
std::atomic<bool> gc_aborted{false};
[[gnu::always_inline]] inline bool should_abort(unsigned n) {
  if ((n & 255) || !gc_abortable) return false;
  if (gc_aborted.load(std::memory_order_relaxed)) return true;
  if (!gc_abort_idle.load(std::memory_order_relaxed)) return false;
  gc_aborted.store(true, std::memory_order_relaxed);
  return true;
}

void drain(Tracer& t) {
  unsigned n = 0;
  while (!t.stack.empty()) {
    if (should_abort(++n)) [[unlikely]] { t.stack.clear(); return; }
    Value v = t.stack.back();
    t.stack.pop_back();
    trace_one(t, v);
  }
}

// Forget a discarded mark phase.
void clear_marks() {
  for (int p = 0; p < N_POOLS; ++p)
    for (Block* b : pools[p].blocks) std::memset(b->mark, 0, sizeof b->mark);
  for (BlockHdr* h : large_objects) h->large_mark = 0;
}

// ── Parallel marking ──
// Helpers are persistent threads parked on a condition variable. A round
// puts slices of the root-marked stack in a shared chunk pool; the collector
// thread starts at once and helpers join as the OS wakes them, so a round
// never waits for a helper that hasn't been scheduled. Only helpers that
// joined count toward termination (all joined participants idle, no chunks);
// a helper that wakes after the round ended skips it. Busy participants
// donate half their stack while someone is hungry. Mark bits are set with an
// atomic fetch_or, so an object is traced by exactly one thread. trace()
// methods only read the heap, so they are safe to run concurrently.
struct MarkPool {
  std::mutex m;
  std::condition_variable work_cv, start_cv, end_cv;
  std::vector<std::vector<Value>> chunks;
  std::atomic<int> hungry{0};
  int idle = 0, participants = 0, running = 0;   // running: helpers inside the round
  bool done = false;
  uint64_t epoch = 0;
  std::vector<Tracer> tracers;   // one per helper
};
MarkPool* mark_pool = nullptr;   // never freed: helpers are detached

void share(MarkPool& P, Tracer& t) {
  size_t half = t.stack.size() / 2;
  std::vector<Value> c(t.stack.begin(), t.stack.begin() + ptrdiff_t(half));
  t.stack.erase(t.stack.begin(), t.stack.begin() + ptrdiff_t(half));
  {
    std::lock_guard lk(P.m);
    P.chunks.push_back(std::move(c));
  }
  P.work_cv.notify_one();
}

void par_drain(MarkPool& P, Tracer& t) {
  for (;;) {
    unsigned n = 0;
    while (!t.stack.empty()) {
      if (should_abort(++n)) [[unlikely]] { t.stack.clear(); break; }
      Value v = t.stack.back();
      t.stack.pop_back();
      trace_one(t, v);
      if ((n & 63) == 0 && t.stack.size() >= 32 && P.hungry.load(std::memory_order_relaxed) > 0) share(P, t);
    }
    std::unique_lock lk(P.m);
    ++P.idle;
    P.hungry.fetch_add(1, std::memory_order_relaxed);
    if (gc_aborted.load(std::memory_order_relaxed)) P.chunks.clear();
    while (P.chunks.empty() && !P.done) {
      if (P.idle == P.participants) {
        P.done = true;
        P.work_cv.notify_all();
        break;
      }
      P.work_cv.wait(lk);
      if (gc_aborted.load(std::memory_order_relaxed)) P.chunks.clear();
    }
    if (P.done) return;
    --P.idle;
    P.hungry.fetch_sub(1, std::memory_order_relaxed);
    t.stack = std::move(P.chunks.back());
    P.chunks.pop_back();
  }
}

void helper_main(MarkPool* P, size_t i) {
  uint64_t seen = 0;
  for (;;) {
    {
      std::unique_lock lk(P->m);
      P->start_cv.wait(lk, [&] { return P->epoch != seen; });
      seen = P->epoch;
      if (P->done) continue;   // woke after the round ended
      ++P->participants;
      ++P->running;
    }
    // Joined with an empty stack: par_drain starts by taking a chunk.
    par_drain(*P, P->tracers[i]);
    bool last;
    {
      std::lock_guard lk(P->m);
      last = --P->running == 0;
    }
    if (last) P->end_cv.notify_one();
  }
}

size_t gc_helpers() {
  static const size_t n = [] {
    if (const char* e = std::getenv("ELISPP_GC_THREADS")) return size_t(std::max(1, std::atoi(e))) - 1;
    unsigned hc = std::thread::hardware_concurrency();
    return size_t(std::clamp(hc ? hc / 2 : 1u, 1u, 6u)) - 1;
  }();
  return n;
}

// Drain T (holding the root-marked objects) with the helper threads.
void drain_parallel(Tracer& t) {
  const size_t nh = gc_helpers();
  if (nh == 0 || t.stack.empty()) return drain(t);
  if (!mark_pool) {
    // A forked child has no helper threads: forget the pool there.
    static const int registered = pthread_atfork(nullptr, nullptr, [] { mark_pool = nullptr; });
    (void)registered;
    mark_pool = new MarkPool;
    mark_pool->tracers.resize(nh);
    for (size_t i = 0; i < nh; ++i) std::thread(helper_main, mark_pool, i).detach();
  }
  MarkPool& P = *mark_pool;
  t.par = true;
  {
    std::lock_guard lk(P.m);
    P.chunks.clear();
    P.idle = 0;
    P.running = 0;
    P.done = false;
    P.participants = 1;   // this thread; helpers add themselves
    P.hungry.store(0, std::memory_order_relaxed);
    for (Tracer& h : P.tracers) {
      h.par = true;
      h.stack.clear();
      h.weak.clear();
    }
    // Slices of the roots go to the pool for whoever joins; one stays here.
    size_t per = t.stack.size() / (nh + 1);
    for (size_t i = 0; i < nh && per > 0; ++i) {
      P.chunks.emplace_back(t.stack.end() - ptrdiff_t(per), t.stack.end());
      t.stack.resize(t.stack.size() - per);
    }
    ++P.epoch;
  }
  P.start_cv.notify_all();
  par_drain(P, t);
  {
    std::unique_lock lk(P.m);
    P.end_cv.wait(lk, [&] { return P.running == 0; });
  }
  for (Tracer& h : P.tracers) t.weak.insert(t.weak.end(), h.weak.begin(), h.weak.end());
  t.par = false;
}

}  // namespace
const uint8_t *snapshot_bytes = nullptr, *snapshot_bytes_end = nullptr;
void free_string_bytes(uint8_t* p) {
  if (p < snapshot_bytes || p >= snapshot_bytes_end) std::free(p);
}
namespace {

void finalize(uint8_t kind, char* obj) {
  if (kind == K_STRING) {
    String* s = reinterpret_cast<String*>(obj);
    free_string_bytes(s->data);
    s->data = nullptr;
  } else if (kind == K_VEC || kind == K_LARGE) {
    finalize_vec(reinterpret_cast<VecLike*>(obj));
  }
}

void sweep() {
  live_bytes = 0;
  for (int p = 0; p < N_POOLS; ++p) {
    PoolState& ps = pools[p];
    std::vector<Block*> keep;
    keep.reserve(ps.blocks.size());
    for (Block* b : ps.blocks) {
      uint32_t live = 0;
      for (uint32_t w = 0; w < b->nwords; ++w) {
        uint64_t tm = tail_mask(b, w);
        uint64_t dead = b->alloc[w] & ~b->mark[w] & ~tm;
        if (b->kind != K_STRING && b->kind != K_VEC) dead = 0;   // nothing to finalize
        while (dead) {
          int bit = __builtin_ctzll(dead);
          dead &= dead - 1;
          finalize(b->kind, b->first + size_t(w * 64 + bit) * b->objsize);
        }
        b->alloc[w] = b->mark[w] | tm;
        live += __builtin_popcountll(b->mark[w] & ~tm);
        b->mark[w] = 0;
      }
      live_bytes += uint64_t(live) * b->objsize;
      if (live == 0 && keep.size() > 4) {
        all_blocks.erase(reinterpret_cast<uintptr_t>(b));
        release_block(b);
      } else {
        keep.push_back(b);
      }
    }
    ps.blocks.swap(keep);
    ps.cur = 0;
    ps.word = 0;
  }
  std::vector<BlockHdr*> keep;
  for (BlockHdr* h : large_objects) {
    if (h->large_mark) {
      h->large_mark = 0;
      live_bytes += h->objsize;
      keep.push_back(h);
    } else {
      finalize(K_LARGE, h->first);
      const uintptr_t at = reinterpret_cast<uintptr_t>(h);
      all_blocks.erase(at);
      if (at < region.image || at >= region.end) std::free(h);
      else for (size_t left = large_blocks(h->objsize); left-- > 0;) release_block(reinterpret_cast<void*>(at + left * BLOCK));
    }
  }
  large_objects.swap(keep);
  finalize_flush();
  trim_free_blocks();
}

}  // namespace

// ELISPP_GC_EVERY=N: a collection each N bytes, to find what it can't see (tests/run.sh under it)
static const uint64_t gc_every = [] { const char* e = std::getenv("ELISPP_GC_EVERY"); return e ? std::strtoull(e, nullptr, 10) : 0; }();
uint64_t gc_threshold = gc_every ? gc_every : 64ull << 20;
uint64_t gc_bytes_since = 0;
uint64_t gc_count = 0;
bool gc_inhibit = false;
bool gc_defer_to_idle = false;
uint64_t gc_idle_count = 0;

namespace {
// The allocation trigger. Deferred mode raises it to a hard ceiling so a
// running command only collects if the heap really runs away; the soft
// threshold is honoured at the next idle point instead.
[[gnu::always_inline]] inline uint64_t alloc_trigger() {
  return gc_defer_to_idle ? std::max<uint64_t>(gc_threshold * 4, 256ull << 20) : gc_threshold;
}
}  // namespace

bool gc_wanted() { return gc_bytes_since > gc_threshold; }
std::atomic<bool> gc_abort_idle{false};
uint64_t gc_idle_aborts = 0;

bool gc_idle_point() {
  if (gc_bytes_since <= gc_threshold || gc_inhibit || !stack_bottom) return false;
  if (gc_abort_idle.load(std::memory_order_relaxed)) { ++gc_idle_aborts; return false; }   // input won before it began
  const uint64_t before = gc_idle_count;
  gc_abortable = true;
  garbage_collect();
  gc_abortable = false;
  return gc_idle_count != before;
}
FastPool fast_cons_pool, fast_float_pool;

// Move the cursor to the next block with free slots (allocating one if needed).
void* fast_alloc_slow(FastPool& fp) {
  if (!pools_ready) init_pools();
  int pool = &fp == &fast_cons_pool ? P_CONS : P_FLOAT;
  PoolState& ps = pools[pool];
  gc_bytes_since += BLOCK / 4;   // amortized accounting per block step
  if (profiler_memory_running) [[unlikely]] malloc_probe(BLOCK / 4);
  if (gc_bytes_since > alloc_trigger() && !gc_inhibit && stack_bottom) garbage_collect();
  for (;;) {
    if (ps.cur >= ps.blocks.size()) {
      new_block(pool);
      ps.cur = ps.blocks.size() - 1;
    }
    Block* b = ps.blocks[ps.cur++];
    for (uint32_t w = 0; w < b->nwords; ++w) {
      if (~b->alloc[w]) {
        fp.word = &b->alloc[w];
        fp.end = &b->alloc[b->nwords];
        fp.objsize = b->objsize;
        fp.base = b->first + size_t(w) * 64 * b->objsize;
        return fast_alloc(fp);
      }
    }
  }
}

static void reset_fast_pools() {
  fast_cons_pool = FastPool{};
  fast_float_pool = FastPool{};
}

void gc_mark_conservative(Tracer& t, uintptr_t w) { mark_conservative(t, w); }

void Tracer::mark(Value v) {
  if (fixnump(v)) return;
  uint64_t tg = v.bits & TAG_MASK;
  uintptr_t p = v.bits - tg;
  if (tg == T_SYMBOL && (p == uintptr_t(&sym_nil) || p == uintptr_t(&sym_t))) return;
  if (p < heap_lo || p >= heap_hi) return;   // static / foreign object
  BlockHdr* h = block_of(p);
  if (h->kind == K_LARGE) {
    if (par) [[unlikely]] {
      if (std::atomic_ref<uint8_t>(h->large_mark).exchange(1, std::memory_order_relaxed)) return;
    } else {
      if (h->large_mark) return;
      h->large_mark = 1;
    }
  } else {
    Block* b = static_cast<Block*>(h);
    size_t idx = obj_index(b, p);
    uint64_t bit = uint64_t(1) << (idx % 64);
    uint64_t& w = b->mark[idx / 64];
    if (par) [[unlikely]] {
      std::atomic_ref<uint64_t> a(w);
      if (a.load(std::memory_order_relaxed) & bit) return;
      if (a.fetch_or(bit, std::memory_order_relaxed) & bit) return;
    } else {
      if (w & bit) return;
      w |= bit;
    }
  }
  stack.push_back(v);
}

void* gc_alloc_pool(int pool, size_t bytes) {
  if (!pools_ready) init_pools();
  gc_bytes_since += bytes;
  if (profiler_memory_running) [[unlikely]] malloc_probe(bytes);
  if (gc_bytes_since > alloc_trigger() && !gc_inhibit && stack_bottom) garbage_collect();
  if (pool >= P_VEC_FIRST) {
    if (bytes > MAX_CLASS) return alloc_large(bytes);
    pool = vec_class_for16[(bytes + 15) / 16];
  }
  return alloc_small(pool);
}

const GcRegion& gc_region() { return region; }
void gc_base_done() { in_base = false; }

GcImage::GcImage() : at_(region.image), cur_(N_POOLS) {}

uintptr_t GcImage::add(int pool, size_t bytes) {
  if (pool >= P_VEC_FIRST) {
    if (bytes > MAX_CLASS) {
      const size_t from = mem_.size();
      mem_.resize(from + large_blocks(bytes) * BLOCK);
      BlockHdr* h = reinterpret_cast<BlockHdr*>(mem_.data() + from);
      h->kind = K_LARGE;
      h->objsize = uint32_t(bytes);
      h->nobjs = 1;
      h->first = reinterpret_cast<char*>(at_ + from) + LARGE_HDR;
      return at_ + from + LARGE_HDR;
    }
    pool = vec_class_for16[(bytes + 15) / 16];
  }
  Cur& c = cur_[size_t(pool)];
  const auto block = [&] { return reinterpret_cast<Block*>(mem_.data() + c.block); };
  if (mem_.empty() || c.n == 0 || c.n == block()->nobjs) {
    c = {mem_.size(), 0};
    mem_.resize(c.block + BLOCK);
    block_header(block(), pool, at_ + c.block);
  }
  Block* b = block();
  b->alloc[c.n / 64] |= uint64_t(1) << (c.n % 64);
  return at_ + c.block + SMALL_HDR + size_t(c.n++) * b->objsize;
}

template <class F> static void each_image_block(size_t bytes, F&& f) {
  for (uintptr_t at = region.image, end = at + bytes; at < end;) {
    BlockHdr* h = reinterpret_cast<BlockHdr*>(at);
    at += (h->kind == K_LARGE ? large_blocks(h->objsize) : 1) * BLOCK;
    f(h);
  }
}

void gc_adopt_image(size_t bytes) {
  note_range(region.image, bytes);
  all_blocks.reserve(all_blocks.size() + 2 * bytes / BLOCK);
  each_image_block(bytes, [](BlockHdr* h) {
    all_blocks.insert(reinterpret_cast<uintptr_t>(h));
    if (h->kind == K_LARGE) large_objects.push_back(h);
    else pools[h->pool].blocks.push_back(static_cast<Block*>(h));
  });
}

void gc_relocate_image(size_t bytes, uintptr_t was, uint64_t nil, uint64_t t) {
  const uint64_t by = region.at - was, len = region.end - region.at;
  const auto word = [&](Value& v) {
    if (v.bits == nil) v = Qnil;
    else if (v.bits == t) v = Qt;
    else if (!fixnump(v) && v.bits - was < len) v.bits += by;
  };
  const auto object = [&](uint8_t kind, char* p) {
    switch (kind) {
      case K_CONS: word(reinterpret_cast<Cons*>(p)->car); word(reinterpret_cast<Cons*>(p)->cdr); return;
      case K_FLOAT: return;
      case K_STRING: word(reinterpret_cast<String*>(p)->plist); reinterpret_cast<String*>(p)->data += by; return;
      case K_SYMBOL: {
        Symbol* s = reinterpret_cast<Symbol*>(p);
        for (Value* v : {&s->val, &s->function, &s->plist, &s->name}) word(*v);
        return;
      }
      default: break;
    }
    VecLike* x = reinterpret_cast<VecLike*>(p);
    if (x->type == PVec::Closure) word(static_cast<Closure*>(x)->code);
    else if (x->type != PVec::Normal && x->type != PVec::Record) return;   // (nothing of Lisp's in it)
    Value* it = x->type == PVec::Closure ? static_cast<Closure*>(x)->slots() : static_cast<Vector*>(x)->items();
    for (uint64_t i = 0; i < x->size; ++i) word(it[i]);
  };
  each_image_block(bytes, [&](BlockHdr* h) {
    h->first += by;
    if (h->kind == K_LARGE) return object(K_VEC, h->first);
    const Block* b = static_cast<Block*>(h);
    for (uint32_t w = 0; w < b->nwords; ++w)
      for (uint64_t m = b->alloc[w] & ~tail_mask(b, w); m; m &= m - 1)
        object(b->kind, b->first + size_t(w * 64 + uint32_t(std::countr_zero(m))) * b->objsize);
  });
}

void* gc_alloc(size_t bytes) { return gc_alloc_pool(P_VEC_FIRST, bytes); }

void staticpro(Value* p) { static_roots.push_back(p); }
std::vector<Value*>& gc_static_roots() { return static_roots; }

GcVec::GcVec() : prev(nullptr), next(gcvec_head) {
  if (gcvec_head) gcvec_head->prev = this;
  gcvec_head = this;
}
GcVec::~GcVec() {
  if (prev) prev->next = next; else gcvec_head = next;
  if (next) next->prev = prev;
}
GcRoot::GcRoot(Value x) : v(x), prev(gcroot_head) { gcroot_head = this; }
GcRoot::~GcRoot() {
  // Roots are strictly LIFO in practice; tolerate otherwise.
  if (gcroot_head == this) { gcroot_head = prev; return; }
  for (GcRoot* r = gcroot_head; r; r = r->prev)
    if (r->prev == this) { r->prev = prev; return; }
}

void gc_set_stack_bottom(void* p) { stack_bottom = p; }

bool gc_marked(Value v) {
  if (fixnump(v)) return true;
  uint64_t tg = v.bits & TAG_MASK;
  uintptr_t p = v.bits - tg;
  if (p < heap_lo || p >= heap_hi) return true;
  BlockHdr* h = block_of(p);
  if (h->kind == K_LARGE) return h->large_mark;
  Block* b = static_cast<Block*>(h);
  size_t idx = obj_index(b, p);
  return b->mark[idx / 64] & (uint64_t(1) << (idx % 64));
}

void garbage_collect() {
  if (gc_inhibit) return;
  gc_inhibit = true;
  auto T0 = std::chrono::steady_clock::now();
  Tracer t;
  t.stack.reserve(4096);
  for (Value* r : static_roots) t.mark(*r);
  for (GcVec* g = gcvec_head; g; g = g->next) t.mark_range(g->data(), g->size());
  for (GcRoot* r = gcroot_head; r; r = r->prev) t.mark(r->v);
  trace_symbol(t, &sym_nil);
  trace_symbol(t, &sym_t);
  mark_obarray_roots(t);
  mark_runtime_roots(t);
  scan_stack(t);
  auto TR = std::chrono::steady_clock::now();
  size_t nroots = t.stack.size();
  drain_parallel(t);
  auto T1 = std::chrono::steady_clock::now();
  if (gc_aborted.load(std::memory_order_relaxed)) [[unlikely]] {
    // Input arrived: nothing has been changed but mark bits. Drop them.
    clear_marks();
    if (static const bool stats = std::getenv("ELISPP_GC_STATS") != nullptr; stats)
      std::fprintf(stderr, "gc: aborted after roots %ld us, mark %ld us, clear %ld us\n",
                   (long)std::chrono::duration_cast<std::chrono::microseconds>(TR - T0).count(),
                   (long)std::chrono::duration_cast<std::chrono::microseconds>(T1 - TR).count(),
                   (long)std::chrono::duration_cast<std::chrono::microseconds>(std::chrono::steady_clock::now() - T1).count());
    gc_aborted.store(false, std::memory_order_relaxed);
    ++gc_idle_aborts;
    gc_inhibit = false;
    return;
  }
  // Past this point the collection commits (weak sweeps, finalizers).
  const bool was_abortable = gc_abortable;
  gc_abortable = false;
  // Ephemeron fixpoint for weak tables: entries kept alive by one weak part
  // can make other entries' parts reachable.
  for (bool more = true; more;) {
    more = false;
    for (size_t i = 0; i < t.weak.size(); ++i)
      if (t.weak[i]->weak_pass(t)) more = true;
    drain(t);
  }
  for (WeakHolder* w : t.weak) w->weak_sweep();
  extern void gc_finalizer_pass(Tracer& t);   // runtime/symwithpos.cpp
  gc_finalizer_pass(t);
  drain(t);
  auto T2 = std::chrono::steady_clock::now();
  sweep();
  auto T3 = std::chrono::steady_clock::now();
  if (static const bool stats = std::getenv("ELISPP_GC_STATS") != nullptr; stats) {
    size_t nb = 0;
    for (int p = 0; p < N_POOLS; ++p) nb += pools[p].blocks.size();
    auto us = [](auto a, auto b) { return (long)std::chrono::duration_cast<std::chrono::microseconds>(b - a).count(); };
    std::fprintf(stderr, "gc: roots %ld us (%zu) mark %ld us weak %ld us sweep %ld us live %llu KB blocks %zu large %zu\n",
                 us(T0, TR), nroots, us(TR, T1), us(T1, T2), us(T2, T3), (unsigned long long)(live_bytes >> 10), nb, large_objects.size());
  }
  reset_fast_pools();
  ++gc_count;
  gc_bytes_since = 0;
  gc_threshold = gc_every ? gc_every : std::max<uint64_t>(64ull << 20, live_bytes);
  gc_inhibit = false;
  // GNU's gcs-done / gc-elapsed, so gcmh-style Lisp and benchmarks see them.
  static Value q_done = intern("gcs-done"), q_elapsed = intern("gc-elapsed");
  static double elapsed = 0;
  elapsed += std::chrono::duration<double>(std::chrono::steady_clock::now() - T0).count();
  xsymbol(q_done)->val = make_fixnum(int64_t(gc_count));
  xsymbol(q_elapsed)->val = make_float(elapsed);
  if (was_abortable) ++gc_idle_count;
}

void gc_each_symbol_and_vector(void (*f)(void* ctx, Value v), void* ctx) {
  for (int p = 0; p < N_POOLS; ++p) {
    if (pools[p].kind != K_SYMBOL && pools[p].kind != K_VEC) continue;
    for (Block* b : pools[p].blocks)
      for (uint32_t w = 0; w < b->nwords; ++w)
        for (uint64_t m = b->alloc[w] & ~tail_mask(b, w); m; m &= m - 1)
          f(ctx, Value{uintptr_t(b->first + size_t(w * 64 + uint32_t(std::countr_zero(m))) * b->objsize) + kind_tag(b->kind)});
  }
  for (BlockHdr* h : large_objects) f(ctx, Value{uintptr_t(h->first) + T_VEC});
}

// Debug: after a GC, count live objects by kind / vector type / native
// C++ type (typeid name). Used to scope the startup snapshot.
std::vector<GcPoolUse> gc_pool_use(int64_t* rest) {
  static const char* names[] = {"conses", "floats", "symbols", "strings", "vectors"};
  int64_t used[5] = {}, total[5] = {}, size[5] = {}, bytes = 0;
  for (int p = 0; p < N_POOLS; ++p)
    for (Block* b : pools[p].blocks) {
      const int k = b->kind;
      int64_t n = 0;
      for (uint64_t w : b->alloc) n += std::popcount(w);
      used[k] += n;
      total[k] += b->nobjs;
      if (k != K_VEC) size[k] = b->objsize, bytes += n * int64_t(b->objsize);
    }
  used[K_VEC] += int64_t(large_objects.size());
  size[K_VEC] = 16;
  bytes += used[K_VEC] * 16;
  *rest = std::max<int64_t>(0, int64_t(live_bytes) - bytes);
  std::vector<GcPoolUse> out;
  for (int k = 0; k < 5; ++k) out.push_back({names[k], size[k], used[k], std::max<int64_t>(0, total[k] - used[k])});
  return out;
}

std::vector<std::pair<std::string, int64_t>> heap_census() {
  garbage_collect();
  std::unordered_map<std::string, int64_t> n;
  auto vec = [&](VecLike* v) {
    std::string k = "vec:" + std::to_string(int(v->type));
    if (v->type >= PVec::HashTable && v->type != PVec::Bignum && v->type != PVec::BoolVector &&
        v->type != PVec::SubCharTable) {
      NativeBox* b = static_cast<NativeBox*>(v);
      if (b->obj) k += std::string(" ") + typeid(*b->obj).name();
    }
    ++n[k];
  };
  static const char* names[] = {"cons", "float", "symbol", "string"};
  for (int p = 0; p < N_POOLS; ++p)
    for (Block* b : pools[p].blocks)
      for (uint32_t i = 0; i < b->nobjs; ++i)
        if (b->alloc[i / 64] & (uint64_t(1) << (i % 64))) {
          char* o = b->first + size_t(i) * b->objsize;
          if (b->kind == K_VEC) vec(reinterpret_cast<VecLike*>(o));
          else ++n[names[b->kind]];
        }
  for (BlockHdr* h : large_objects) vec(reinterpret_cast<VecLike*>(h->first));
  n["_live_bytes"] = int64_t(live_bytes);
  return {n.begin(), n.end()};
}

}  // namespace el
