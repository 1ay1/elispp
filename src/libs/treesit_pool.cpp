// libs/treesit_pool.cpp — where tree-sitter's memory comes from.
//
// A tree is a few million small nodes (2.3 million for 5 MB of C), and malloc
// puts eight bytes before each and rounds it up to sixteen: a tenth more than
// was asked for, and holes among them when the parser's own goes. Here a node
// takes what it is: 64 KiB blocks of one size each, in a range of addresses of
// their own, so that whose a pointer is, and how long, is read off it. What is
// longer than MOST is malloc's, as is everything where there is no such range.
//
// A tree is made on one thread and freed on another: a lock for each size, held
// for a few instructions. A block nothing is in gives its pages back.
#include "libs/treesit.hpp"
#if ELISPP_HAVE_TREESIT
#include <atomic>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <mutex>
#include <thread>
#include <vector>
#if defined(__linux__) && !defined(__SANITIZE_ADDRESS__) && !defined(__SANITIZE_THREAD__)
#include <sys/mman.h>
#define EL_TS_POOL 1
#endif
#if defined(__has_feature)
#if __has_feature(address_sanitizer) || __has_feature(thread_sanitizer) || __has_feature(memory_sanitizer)
#undef EL_TS_POOL
#endif
#endif
#endif

#if ELISPP_HAVE_TREESIT
namespace el {

#ifdef EL_TS_POOL
namespace {

constexpr size_t BLOCK = 64 * 1024, RANGE = size_t(64) << 30, MOST = 256, GRAIN = 8;

struct Block {
  uint32_t size = 0;      // of what is in it
  uint32_t live = 0;
  uint32_t fresh = 0;     // from here to the end nothing was ever put
  bool listed = false;    // among its size's with room
  void* freed = nullptr;  // what was given back, each pointing to the next
  Block *prev = nullptr, *next = nullptr;
  bool full() const { return !freed && fresh + size > BLOCK; }
};

struct Lock {
  std::atomic<bool> held{false};
  void lock() {
    for (int i = 0; held.exchange(true, std::memory_order_acquire); ++i)
      while (held.load(std::memory_order_relaxed))
        if (++i > 200) std::this_thread::yield();
  }
  void unlock() { held.store(false, std::memory_order_release); }
};

struct alignas(64) Size {
  Lock lock;
  Block* room = nullptr;   // blocks with room, the one in use first
};

char* base = nullptr;
Size sizes[MOST / GRAIN + 1];
Lock blocks_lock;
size_t blocks_used = 0;                // of the range, from its start
std::vector<Block*>* empty = nullptr;  // blocks given back

Block* block_of(void* p) { return reinterpret_cast<Block*>(uintptr_t(p) & ~(BLOCK - 1)); }
bool ours(void* p) { return base && static_cast<char*>(p) >= base && static_cast<char*>(p) < base + RANGE; }

// Behind the one in use: that one stays when nothing is in it, and a tree that
// is freed comes by here block after block.
void list(Size& s, Block* b) {
  Block* const head = s.room;
  b->prev = head;
  b->next = head ? head->next : nullptr;
  if (b->next) b->next->prev = b;
  (head ? head->next : s.room) = b;
  b->listed = true;
}
void unlist(Size& s, Block* b) {
  (b->prev ? b->prev->next : s.room) = b->next;
  if (b->next) b->next->prev = b->prev;
  b->listed = false;
}

Block* new_block(uint32_t size) {
  void* at = nullptr;
  {
    std::lock_guard lk(blocks_lock);
    if (!empty->empty()) {
      at = empty->back();
      empty->pop_back();
    } else if (blocks_used < RANGE / BLOCK) {
      at = base + blocks_used++ * BLOCK;
    }
  }
  if (!at) return nullptr;
  Block* b = new (at) Block;
  b->size = size;
  b->fresh = (sizeof(Block) + 15) / 16 * 16;
  return b;
}

void* take(size_t n) {
  if (n > MOST || !base) return std::malloc(n);
  const uint32_t size = uint32_t(n ? (n + GRAIN - 1) / GRAIN * GRAIN : GRAIN);
  Size& s = sizes[size / GRAIN];
  {
    std::lock_guard lk(s.lock);
    Block* b = s.room;
    if (!b && (b = new_block(size))) list(s, b);
    if (b) {
      void* p = b->freed;
      if (p) std::memcpy(&b->freed, p, sizeof(void*));
      else p = reinterpret_cast<char*>(b) + b->fresh, b->fresh += size;
      ++b->live;
      if (b->full()) unlist(s, b);
      return p;
    }
  }
  return std::malloc(n);
}

void give(void* p) {
  if (!ours(p)) return std::free(p);
  Block* b = block_of(p);
  Size& s = sizes[b->size / GRAIN];
  {
    std::lock_guard lk(s.lock);
    std::memcpy(p, &b->freed, sizeof(void*));
    b->freed = p;
    if (!b->listed) list(s, b);
    // (the one in use stays, or one node made and freed again would map and unmap it)
    if (--b->live > 0 || s.room == b) return;
    unlist(s, b);
  }
  madvise(b, BLOCK, MADV_DONTNEED);
  std::lock_guard lk(blocks_lock);
  empty->push_back(b);
}

void* take_zeroed(size_t n, size_t size) {
  if (size && n > SIZE_MAX / size) return nullptr;
  if (n * size > MOST || !base) return std::calloc(n, size);
  void* p = take(n * size);
  if (p) std::memset(p, 0, n * size);
  return p;
}

void* retake(void* p, size_t n) {
  if (!p) return take(n);
  if (!ours(p)) return std::realloc(p, n);   // (long already: it stays malloc's)
  const size_t had = block_of(p)->size;
  if (n <= had && n + GRAIN > had) return p;
  void* q = take(n);
  if (!q) return nullptr;
  std::memcpy(q, p, std::min(had, n));
  give(p);
  return q;
}

// Before anything of tree-sitter's is made: what is made is freed by the same.
const bool set = [] {
  void* raw = mmap(nullptr, RANGE + BLOCK, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE, -1, 0);
  if (raw == MAP_FAILED) return false;
  base = reinterpret_cast<char*>((uintptr_t(raw) + BLOCK - 1) & ~(BLOCK - 1));
  empty = new std::vector<Block*>;
  ts_set_allocator(take, take_zeroed, retake, give);
  return true;
}();

}  // namespace

void treesit_free(void* p) { give(p); }
void treesit_pool_apart() {
  if (!base) return;
  for (Size& s : sizes) {
    std::lock_guard lk(s.lock);
    for (Block *b = s.room, *next; b; b = next) {
      next = b->next;
      // (one with nothing in it is as good as new)
      if (b->live) unlist(s, b);
    }
  }
}
#else
void treesit_free(void* p) { std::free(p); }
void treesit_pool_apart() {}
#endif

}  // namespace el
#endif
