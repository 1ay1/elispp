// dump/pdump.cpp — startup snapshot of the post-loadup heap.
//
// GNU Emacs builds its preloaded state once and restores it from a dump
// (pdumper.c). elispp evaluates ~117 preloaded files on every start; this
// module saves the heap after `elispp-loadup.el' and restores it instead.
//
// Model
//   * Base objects: symbols and identity objects (subrs, buffers, markers,
//     overlays, frames, windows, char-tables, hash tables, obarrays,
//     terminals/threads) that exist right after C++ initialization. Init is
//     deterministic, so a walk in a fixed order enumerates them identically
//     in every process: the snapshot refers to them by index and restores
//     their contents in place (C++ pointers to them stay valid).
//   * Other objects (conses, strings, vectors, closures ...) reachable after
//     loadup are serialized and re-created.
//   * KEEP: a symbol value, buffer-local value or C root that loadup left as
//     it was at init (same object, same structure) is not saved; each
//     process keeps its own (process-environment, exec-path, default-
//     directory, user names ... are computed from the environment at init).
//   * Module state that is not a Lisp object (charsets, coding systems,
//     subr doc offsets, compositions) goes through DumpModule hooks.
//   * Compiled code is not saved: closures recompile lazily on first call.
//
// Anything the format can't represent throws DumpUnsupported; no snapshot
// is written and elispp keeps loading files.
//
// Validity: the file name hashes the binary identity, load path and the
// environment variables loadup derives values from; inside, the size+mtime
// of every loaded file and the values of every variable `getenv' consulted
// are checked. Any mismatch: ignore it, run loadup, rewrite.
#include "core/platform.hpp"
#include "dump/dump.hpp"
#include <fcntl.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <unistd.h>
#include <algorithm>
#include <atomic>
#include <cstdio>
#include <cstdlib>
#include <condition_variable>
#include <functional>
#include <mutex>
#include <filesystem>
#include <memory>
#include <string>
#include <system_error>
#include <thread>
#include <unordered_map>
#include <unordered_set>
#include <vector>
#include "compiler/compiler.hpp"
#include "core/bignum.hpp"
#include "editor/buffer.hpp"
#include "gc/heap.hpp"
#include "host/frame.hpp"
#include "io/print.hpp"
#include "libs/treesit.hpp"
#include "host/window.hpp"
#include "prims/chartab.hpp"
#include "prims/defun.hpp"

namespace el {

// ------------------------------------------------------------ module registry
static std::vector<DumpModule>& modules() {
  static std::vector<DumpModule> m;
  return m;
}
void register_dump_module(const DumpModule& m) { modules().push_back(m); }

void hash_table_dump_header(Value h, Value* test_name, Value* cmp, Value* hfn, int* kind, Value* weak);
void hash_table_dump_entries(Value h, std::vector<Value>* kv);
Value hash_table_restore_shell(Value test_name, Value cmp, Value hfn, int kind, Value weak);
void hash_table_set_test(Value h, Value test_name, Value cmp, Value hfn, int kind, Value weak);
void hash_table_restore_entries(Value h, const std::vector<Value>& kv);
int obarray_bits(Value ob);
void obarray_buckets(Value ob, std::vector<uint32_t>* sizes, std::vector<Value>* all);
void obarray_set_buckets(Value ob, int bits, const std::vector<uint32_t>& sizes, std::vector<Value>&& all);
Value make_obarray_object(int bits);
Value dump_new_symbol();
bool blv_dump_local_if_set(Symbol* s);
void blv_restore(Symbol* s, Value dflt, bool local_if_set);
Value blv_default(Symbol* s);
void blv_set_default(Symbol* s, Value v);
int64_t bool_vector_size(Value v);
const uint8_t* bool_vector_bytes(Value v);
Value make_bool_vector(int64_t n, bool init);
Value marker_object(MarkerObj* m);
std::vector<Value*>& gc_static_roots();   // gc/heap.cpp
extern Value Vobarray;
extern Value Vtoplevel_specials;

namespace {

enum ObjKind : uint8_t {
  OK_SYMBOL = 1, OK_VECTOR, OK_RECORD, OK_CLOSURE, OK_BIGNUM,
  OK_BOOLVEC, OK_HASH, OK_CHARTAB, OK_OBARRAY, OK_MARKER, OK_OVERLAY, OK_BUFFER, OK_TSQUERY
};

// A compiled query is its language and its source: it is compiled again when it is first used.
struct QueryParts { Value* language = nullptr; Value* source = nullptr; explicit operator bool() const { return language != nullptr; } };
QueryParts query_parts([[maybe_unused]] Value v) {
#if ELISPP_HAVE_TREESIT
  if (TsQueryObj* q = xts_query(v)) return {&q->language, &q->source};
#endif
  return {};
}

// Value codes: 0 unbound, 4 nil, 8 t, 12 KEEP; (zigzag << 2) | 1 fixnum;
// (i << 2) | 2 new object i; (j << 2) | 3 base object j.
constexpr uint64_t ENC_UNBOUND = 0, ENC_NIL = 4, ENC_T = 8, ENC_KEEP = 12;

bool heap_object(Value v) { return !fixnump(v) && !(v == Qnil) && !(v == Qt) && !(v == Qunbound); }

bool identity_kind(Value v) {
  if (symbolp(v)) return true;
  if (!veclikep(v)) return false;
  switch (xvec(v)->type) {
    case PVec::Subr: case PVec::HashTable: case PVec::CharTable: case PVec::Obarray: case PVec::Marker:
    case PVec::Overlay: case PVec::Buffer: case PVec::Frame: case PVec::Window: case PVec::Lib:
      return true;
    default: return false;
  }
}

#define WINDOW_VALUE_FIELDS(w)                                                                            \
  { &w->frame, &w->parent, &w->prev, &w->next, &w->contents, &w->start, &w->pointm, &w->old_pointm,       \
    &w->normal_cols, &w->normal_lines, &w->new_total, &w->new_normal, &w->new_pixel, &w->combination_limit, \
    &w->dedicated, &w->parameters, &w->prev_buffers, &w->next_buffers, &w->display_table, &w->left_margin, \
    &w->right_margin, &w->fringes, &w->scroll_bars, &w->old_buffer }
#define WINDOW_INT_FIELDS(w)                                                                     \
  { &w->left_col, &w->top_line, &w->total_cols, &w->total_lines, &w->hscroll, &w->min_hscroll,   \
    &w->vscroll, &w->use_time, &w->old_pixel_width, &w->old_pixel_height }

// ------------------------------------------------------------ graph walking
Value symbol_value_slot(Symbol* s) {
  switch (s->redirect) {
    case Redirect::Plain: case Redirect::Varalias: return s->val;
    case Redirect::Localized: return blv_default(s);
    case Redirect::Forwarded: return s->fwdkind == FwdKind::Obj ? *static_cast<Value*>(s->fwd) : Qnil;
  }
  return Qnil;
}

template <class F> void each_child(Value v, F&& f) {
  switch (v.bits & TAG_MASK) {
    case T_CONS: f(XCAR(v)); f(XCDR(v)); return;
    case T_STRING: f(xstring(v)->plist); return;
    case T_SYMBOL: {
      Symbol* s = xsymbol(v);
      f(s->name); f(s->function); f(s->plist); f(symbol_value_slot(s));
      return;
    }
    case T_VEC: break;
    default: return;
  }
  VecLike* x = xvec(v);
  switch (x->type) {
    case PVec::Normal: case PVec::Record: {
      Value* it = static_cast<Vector*>(x)->items();
      for (uint64_t i = 0; i < x->size; ++i) f(it[i]);
      return;
    }
    case PVec::Closure: {
      Closure* c = static_cast<Closure*>(x);
      closure_env(v);   // (what it captured, as an environment)
      for (uint64_t i = 0; i < x->size; ++i) f(c->slots()[i]);
      return;
    }
    case PVec::HashTable: {
      Value tn, cmp, hfn, weak; int kind;
      hash_table_dump_header(v, &tn, &cmp, &hfn, &kind, &weak);
      f(tn); f(cmp); f(hfn); f(weak);
      std::vector<Value> kv;
      hash_table_dump_entries(v, &kv);
      for (Value e : kv) f(e);
      return;
    }
    case PVec::CharTable: {
      CharTableObj* ct = xchartab(v);
      f(ct->purpose); f(ct->dflt); f(ct->parent);
      for (Value e : ct->extras) f(e);
      ct->for_each_run_in(0, 0x3FFFFF, [&](int64_t, int64_t, Value r) { f(r); });
      return;
    }
    case PVec::Obarray: {
      std::vector<uint32_t> sizes;
      std::vector<Value> all;
      obarray_buckets(v, &sizes, &all);
      for (Value s : all) f(s);
      return;
    }
    case PVec::Marker: f(native_of<MarkerObj>(v)->bufv); return;
    case PVec::Overlay: { auto* o = native_of<OverlayObj>(v); f(o->bufv); f(o->plist); return; }
    case PVec::Buffer: {
      BufferObj* b = native_of<BufferObj>(v);
      f(b->name); f(b->basev); f(b->last_name); f(b->locals);
      f(b->syntax_table); f(b->case_table); f(b->category_table); f(b->keymap); f(b->mark);
      for (auto& r : b->props.runs) f(r.plist);
      for (Value o : b->overlays) f(o);
      b->markers.each([&](MarkerObj* m) { if (!nilp(m->self)) f(m->self); });
      return;
    }
    case PVec::Frame: {
      FrameObj* fr = native_of<FrameObj>(v);
      f(fr->name); f(fr->params); f(fr->faces); f(fr->selected_window); f(fr->root_window);
      f(fr->minibuffer_window); f(fr->kind); f(fr->terminal);
      return;
    }
    case PVec::Window: {
      WindowObj* w = xwin(v);
      for (Value* p : WINDOW_VALUE_FIELDS(w)) f(*p);
      return;
    }
    case PVec::Lib: if (const QueryParts q = query_parts(v)) { f(*q.language); f(*q.source); } return;
    default: return;
  }
}

size_t n_preload_roots = 0;

// Values held by module state, gathered by running each module's `save'
// with a collecting encoder (the dump format stays the single source of
// truth for what a module references).
std::vector<Value> module_values() {
  std::vector<Value> out;
  DumpOut o;
  o.ctx = &out;
  o.encode = [](void* ctx, Value v) -> uint64_t {
    static_cast<std::vector<Value>*>(ctx)->push_back(v);
    return 0;
  };
  for (auto& m : modules()) {
    o.buf.clear();
    m.save(o);
  }
  return out;
}

template <class F> void each_root(F&& f, size_t nroots) {
  f(Vobarray);
  auto& roots = gc_static_roots();
  for (size_t i = 0; i < nroots && i < roots.size(); ++i) f(*roots[i]);
  for (SymSlot* s = sym_slot_head; s; s = s->next) f(s->v);
  f(Vtoplevel_specials);
  for (Value v : module_values()) f(v);
}

// ALSO: more to start from.
template <class V> void walk_heap(V&& visit, size_t nroots, const std::vector<Value>& also = {}) {
  std::unordered_set<uint64_t> seen;
  std::vector<Value> stack;
  auto push = [&](Value v) {
    if (!heap_object(v) || pvecp(v, PVec::Other)) return;
    if (seen.insert(v.bits).second) stack.push_back(v);
  };
  each_root(push, nroots);
  for (Value v : also) push(v);
  // nil and t are not heap objects but their slots point into the heap.
  for (Value v : {Qnil, Qt}) {
    visit(v);
    each_child(v, push);
  }
  std::reverse(stack.begin(), stack.end());
  while (!stack.empty()) {
    Value v = stack.back();
    stack.pop_back();
    visit(v);
    size_t mark = stack.size();
    each_child(v, push);
    std::reverse(stack.begin() + ptrdiff_t(mark), stack.end());
  }
}

// Bounded structural hash: detects in-place mutation of init-time values.
uint64_t struct_hash(Value v) {
  uint64_t h = 1469598103934665603ull;
  auto mix = [&](uint64_t x) { h = (h ^ x) * 1099511628211ull; };
  std::vector<Value> stack{v};
  int budget = 20000;
  while (!stack.empty() && budget-- > 0) {
    Value x = stack.back();
    stack.pop_back();
    mix(x.bits & TAG_MASK);
    if (consp(x)) { stack.push_back(XCDR(x)); stack.push_back(XCAR(x)); continue; }
    if (stringp(x)) { for (char c : xstring(x)->sv()) mix(uint8_t(c)); continue; }
    if (floatp(x)) { double d = xfloat(x); uint64_t b; std::memcpy(&b, &d, 8); mix(b); continue; }
    if (vectorp(x) || recordp(x)) {
      Vector* vec = xvector(x);
      mix(vec->size);
      for (uint64_t i = vec->size; i-- > 0;) stack.push_back(vec->items()[i]);
      continue;
    }
    mix(x.bits);   // symbols, fixnums, identity objects: by identity
  }
  return h;
}

// ------------------------------------------------------------ base state
struct InitVal { uint64_t bits, hash; };
std::vector<Value> base_objects;
GcVec* base_root = nullptr;
std::unordered_map<uint64_t, uint64_t> base_index;
std::unordered_map<uint64_t, InitVal> init_sym_val;                     // symbol -> init value
std::unordered_map<uint64_t, std::unordered_map<uint64_t, InitVal>> init_locals;   // buffer -> sym -> value
std::vector<InitVal> init_roots;
std::vector<std::pair<std::string, int64_t>> init_fwd_scalars;
bool base_recorded = false;

InitVal init_of(Value v) { return {v.bits, struct_hash(v)}; }
bool unchanged(const InitVal& iv, Value now) { return iv.bits == now.bits && iv.hash == struct_hash(now); }

uint64_t base_fingerprint() {
  uint64_t h = 1469598103934665603ull;
  auto mix = [&](uint64_t x) { h = (h ^ x) * 1099511628211ull; };
  for (Value v : base_objects) {
    mix(v.bits & TAG_MASK);
    if (symbolp(v)) for (char c : symbol_name(v)) mix(uint8_t(c));
    else mix(uint64_t(xvec(v)->type));
  }
  mix(base_objects.size());
  mix(n_preload_roots);
  return h;
}

// ------------------------------------------------------------ file
constexpr char MAGIC[8] = {'E', 'L', 'D', 'U', 'M', 'P', '0', '6'};

std::string self_exe() { return el::platform::executable_path(); }

struct FileStamp { std::string path; int64_t size = -1, mtime_ns = -1; };
FileStamp stamp(const std::string& path) {
  FileStamp s{path};
  struct stat st;
  if (::stat(path.c_str(), &st) == 0) {
    s.size = st.st_size;
    s.mtime_ns = int64_t(el::platform::mtime(st).tv_sec) * 1000000000 + el::platform::mtime(st).tv_nsec;
  }
  return s;
}

std::vector<std::string> deps;
std::vector<std::string> env_deps;
bool recording = false;

// Environment variables C init or loadup derive preloaded values from.
const char* const kKeyEnv[] = {"HOME", "USER", "LOGNAME", "TMPDIR", "SHELL", "LANG", "LC_ALL", "LC_CTYPE",
                               "LC_MESSAGES", "TZ", "EMACSLOADPATH", "EMACSDATA", "EMACSDOC", "EMACSPATH"};

std::string key_blob(const PdumpKey& key) {
  DumpOut o;
  o.buf.append(MAGIC, 8);
  FileStamp exe = stamp(self_exe());
  o.bytes(exe.path); o.i64(exe.size); o.i64(exe.mtime_ns);
  o.bytes(key.lisp_dir);
  o.u64(key.extra_load_path.size());
  for (auto& p : key.extra_load_path) o.bytes(p);
  o.bytes(key.preload);
  for (const char* e : kKeyEnv) {
    const char* v = std::getenv(e);
    o.u8(v != nullptr);
    o.bytes(v ? v : "");
  }
  return o.buf;
}

std::string cache_path(const std::string& key) {
  if (const char* p = std::getenv("ELISPP_SNAPSHOT_FILE")) return p;
  std::string base;
  if (const char* x = std::getenv("XDG_CACHE_HOME"); x && *x) base = x;
  else if (const char* h = std::getenv("HOME"); h && *h) base = std::string(h) + "/.cache";
  else return {};
  uint64_t h = 1469598103934665603ull;
  for (char c : key) h = (h ^ uint8_t(c)) * 1099511628211ull;
  char name[64];
  snprintf(name, sizeof name, "/elispp/loadup-%016llx.dump", (unsigned long long)h);
  return base + name;
}

// One snapshot per binary, and every rebuild is a new one: keep the few used
// last (pdump_restore touches the one it reads), or they pile up for good.
void prune_cache(const std::string& path) {
  if (std::getenv("ELISPP_SNAPSHOT_FILE")) return;
  namespace fs = std::filesystem;
  std::error_code ec;
  std::vector<std::pair<fs::file_time_type, fs::path>> all;
  for (fs::directory_iterator it(fs::path(path).parent_path(), ec), end; !ec && it != end; it.increment(ec)) {
    std::string name = it->path().filename().string();
    if (!name.starts_with("loadup-") || !name.ends_with(".dump")) continue;
    std::error_code te;
    auto t = it->last_write_time(te);
    if (!te) all.emplace_back(t, it->path());
  }
  constexpr size_t keep = 12;
  if (all.size() <= keep) return;
  std::sort(all.begin(), all.end(), [](auto& a, auto& b) { return a.first > b.first; });
  for (size_t i = keep; i < all.size(); ++i) fs::remove(all[i].second, ec);
}

bool disabled() {
  const char* e = std::getenv("ELISPP_SNAPSHOT");
  return e && (e[0] == '0' || e[0] == 'n' || e[0] == 'N');
}
bool verbose() { return std::getenv("ELISPP_SNAPSHOT_VERBOSE") != nullptr; }

// A few threads that do numbered jobs, one lot after another: start() gives
// them a lot, finish() helps and waits for it.
class Crew {
  struct Lot {
    std::function<void(size_t)> job;
    size_t n = 0;
    std::atomic<size_t> next{0}, done{0};
    void work() { for (size_t k; (k = next++) < n;) { job(k); done.fetch_add(1, std::memory_order_release); } }
  };
  std::mutex m_;
  std::condition_variable cv_;
  std::shared_ptr<Lot> lot_;
  bool quit_ = false;
  std::vector<std::thread> threads_;

 public:
  explicit Crew(size_t n) {
    try {
      while (threads_.size() < n) threads_.emplace_back([this] {
        std::shared_ptr<Lot> was;
        for (;;) {
          {
            std::unique_lock lk(m_);
            cv_.wait(lk, [&] { return quit_ || lot_ != was; });
            if (quit_) return;
            was = lot_;
          }
          was->work();
        }
      });
    } catch (const std::system_error&) {}   // (no more threads: whoever calls finish() does it all)
  }
  ~Crew() {
    { std::lock_guard lk(m_); quit_ = true; }
    cv_.notify_all();
    for (std::thread& t : threads_) t.join();
  }
  void start(size_t n, std::function<void(size_t)> job) {
    auto lot = std::make_shared<Lot>();
    lot->job = std::move(job);
    lot->n = n;
    { std::lock_guard lk(m_); lot_ = std::move(lot); }
    cv_.notify_all();
  }
  void finish() {
    lot_->work();
    while (lot_->done.load(std::memory_order_acquire) < lot_->n) std::this_thread::yield();
  }
};

// 64-bit FNV-1a over the metadata and body (four lanes of 8 bytes at a time
// with a final mix): catches truncation and bit rot before any heap is touched.
// A megabyte at a time, and then over what those came to.
constexpr size_t SUM_PIECE = 1 << 20;
uint64_t checksum_piece(std::string_view s) {
  constexpr uint64_t prime = 1099511628211ull;
  uint64_t h = 14695981039346656037ull;
  size_t i = 0;
  uint64_t lane[4] = {h, h ^ 1, h ^ 2, h ^ 3};
  for (; i + 32 <= s.size(); i += 32) {
    uint64_t w[4];
    std::memcpy(w, s.data() + i, 32);
    for (int k = 0; k < 4; ++k) {
      lane[k] = (lane[k] ^ w[k]) * prime;
      lane[k] ^= lane[k] >> 29;
    }
  }
  for (uint64_t l : lane) { h = (h ^ l) * prime; h ^= h >> 29; }
  for (; i < s.size(); ++i) h = (h ^ uint8_t(s[i])) * prime;
  return (h ^ s.size()) * prime;
}
size_t sum_pieces(std::string_view s) { return (s.size() + SUM_PIECE - 1) / SUM_PIECE; }
uint64_t sum_of(const std::vector<uint64_t>& pieces) {
  return checksum_piece({reinterpret_cast<const char*>(pieces.data()), pieces.size() * sizeof(uint64_t)});
}
uint64_t checksum(std::string_view s) {
  std::vector<uint64_t> sums(sum_pieces(s));
  for (size_t k = 0; k < sums.size(); ++k) sums[k] = checksum_piece(s.substr(k * SUM_PIECE, SUM_PIECE));
  return sum_of(sums);
}

// A file's bytes where the system has them (the snapshot is replaced by
// renaming another over it, never written to).
struct Mapped {
  void* at = MAP_FAILED;
  size_t size = 0;
  explicit Mapped(const std::string& path) {
    const int fd = ::open(path.c_str(), O_RDONLY | O_CLOEXEC);
    if (fd < 0) return;
    struct stat st;
    int flags = MAP_PRIVATE;
#ifdef MAP_POPULATE
    flags |= MAP_POPULATE;
#endif
    if (::fstat(fd, &st) == 0 && st.st_size > 0) at = ::mmap(nullptr, size = size_t(st.st_size), PROT_READ, flags, fd, 0);
    ::close(fd);
  }
  Mapped(const Mapped&) = delete;
  ~Mapped() { if (at != MAP_FAILED) ::munmap(at, size); }
  // Let go of all but PART, which stays for good and may be written (here, not in the file).
  void keep(std::string_view part) {
    const uintptr_t page = uintptr_t(::sysconf(_SC_PAGESIZE)), lo = uintptr_t(at), hi = (lo + size + page - 1) & ~(page - 1);
    const uintptr_t from = uintptr_t(part.data()) & ~(page - 1), to = (uintptr_t(part.data() + part.size()) + page - 1) & ~(page - 1);
    if (from > lo) ::munmap(at, from - lo);
    if (hi > to) ::munmap(reinterpret_cast<void*>(to), hi - to);
    ::mprotect(reinterpret_cast<void*>(from), to - from, PROT_READ | PROT_WRITE);
    at = MAP_FAILED;
  }
  explicit operator bool() const { return at != MAP_FAILED; }
  std::string_view bytes() const { return {static_cast<const char*>(at), size}; }
};

// The kinds whose contents are only values of their own: filling one in
// touches nothing else. They come first in the file, those of a size together
// (a Group: the conses first), so that where each of them will lie is known
// before any is made, and they are made by as many threads as there are, some
// thousands at a time. The rest (G_REST) are made and filled in one by one.
enum : int { G_CONS, G_FLOAT, G_STRING, G_SYMBOL, G_VEC, G_REST = 1 << 20 };
size_t vec_bytes(Value v) { return (pvecp(v, PVec::Closure) ? sizeof(Closure) : sizeof(VecLike)) + size_t(xvec(v)->size) * sizeof(Value); }
int group_of(Value v) {
  switch (v.bits & TAG_MASK) {
    case T_CONS: return G_CONS;
    case T_FLOAT: return G_FLOAT;
    case T_STRING: return G_STRING;
    case T_SYMBOL: return xsymbol(v)->redirect == Redirect::Localized ? G_REST : G_SYMBOL;
    default: break;
  }
  if (!pvecp(v, PVec::Normal) && !pvecp(v, PVec::Record) && !pvecp(v, PVec::Closure)) return G_REST;
  const int pool = gc_pool_of(vec_bytes(v));
  return pool < 0 ? G_REST : G_VEC + pool;
}
struct Group { int kind; uint64_t bytes, n; };
// Long, and nobody else's business: each of these is one more job.
bool aside(Value v) { return pvecp(v, PVec::CharTable) || pvecp(v, PVec::Obarray); }
// A job: the objects from FROM to the next one's, their contents at AT, their strings' bytes at TEXT.
struct Piece { uint64_t from, at, text; uint32_t group; };
constexpr uint64_t CHUNK = 16384;
constexpr uint32_t CONS_PER_BLOCK = 3968;

// ------------------------------------------------------------ writer
struct Writer {
  std::unordered_map<uint64_t, uint64_t> index;
  std::vector<Value> objs;
  DumpOut out;

  uint64_t enc(Value v) {
    if (v == Qunbound) return ENC_UNBOUND;
    if (v == Qnil) return ENC_NIL;
    if (v == Qt) return ENC_T;
    if (fixnump(v)) {
      int64_t n = xfixnum(v);
      uint64_t z = (uint64_t(n) << 1) ^ uint64_t(n >> 63);
      return (z << 2) | 1;
    }
    if (auto it = base_index.find(v.bits); it != base_index.end()) return (it->second << 2) | 3;
    if (auto it = index.find(v.bits); it != index.end()) return (it->second << 2) | 2;
    std::string what = "unreachable object referenced (type tag " + std::to_string(v.bits & TAG_MASK) + ")";
    {
      std::string s;
      print_object(s, v, true);
      what += " value " + s.substr(0, 200);
    }
    if (!nilp(current)) {
      std::string s;
      print_object(s, current, true);
      what += " from " + s.substr(0, 200);
    }
    throw DumpUnsupported{what};
  }
  Value current = Qnil;
  static uint64_t enc_cb(void* ctx, Value v) { return static_cast<Writer*>(ctx)->enc(v); }
  void val_or_keep(Value v, const InitVal* iv) {
    if (iv && unchanged(*iv, v)) out.u64(ENC_KEEP);
    else out.val(v);
  }

  void shell(Value v) {
    switch (v.bits & TAG_MASK) {
      case T_SYMBOL: out.u8(OK_SYMBOL); return;
      default: break;
    }
    VecLike* x = xvec(v);
    switch (x->type) {
      case PVec::Normal: out.u8(OK_VECTOR); out.u64(x->size); return;
      case PVec::Record: out.u8(OK_RECORD); out.u64(x->size); return;
      case PVec::Closure:
        // (what it captured is in its environment, below: it comes back as a
        // closure not compiled yet)
        out.u8(OK_CLOSURE); out.u64(x->size);
        return;
      case PVec::Bignum: {
        out.u8(OK_BIGNUM);
        char* s = mpz_get_str(nullptr, 16, xbignum(v)->z);
        out.bytes(s);
        std::free(s);
        return;
      }
      case PVec::BoolVector: {
        int64_t n = bool_vector_size(v);
        out.u8(OK_BOOLVEC); out.i64(n);
        out.buf.append(reinterpret_cast<const char*>(bool_vector_bytes(v)), size_t((n + 7) / 8));
        return;
      }
      case PVec::HashTable: out.u8(OK_HASH); return;
      case PVec::CharTable: out.u8(OK_CHARTAB); return;
      case PVec::Obarray: out.u8(OK_OBARRAY); out.u64(uint64_t(obarray_bits(v))); return;
      case PVec::Marker: out.u8(OK_MARKER); return;
      case PVec::Overlay: out.u8(OK_OVERLAY); return;
      case PVec::Buffer: out.u8(OK_BUFFER); return;
      case PVec::Lib: if (query_parts(v)) { out.u8(OK_TSQUERY); return; } break;
      default: break;
    }
    throw DumpUnsupported{"object type " + std::to_string(int(x->type)) + " created during loadup"};
  }

  std::string text;   // the strings' bytes, each with a NUL after it
  // One of a group's: what it is and its contents together.
  void whole(Value v) {
    switch (v.bits & TAG_MASK) {
      case T_FLOAT: out.f64(xfloat(v)); return;
      case T_STRING: {
        String* s = xstring(v);
        out.u64(uint64_t(s->nbytes()) << 1 | uint64_t(s->multibyte()));
        if (s->multibyte()) out.u64(uint64_t(s->size));
        text.append(s->sv());
        text.push_back('\0');
        break;
      }
      case T_VEC: out.u8(uint8_t(xvec(v)->type)); out.u64(xvec(v)->size); break;
      default: break;
    }
    body(v);
  }

  void body(Value v) {
    current = v;
    switch (v.bits & TAG_MASK) {
      case T_CONS: out.val(XCAR(v)); out.val(XCDR(v)); return;
      case T_FLOAT: return;
      case T_STRING: out.val(xstring(v)->plist); return;
      case T_SYMBOL: {
        Symbol* s = xsymbol(v);
        auto it = init_sym_val.find(v.bits);
        const InitVal* iv = it == init_sym_val.end() ? nullptr : &it->second;
        out.val(s->name); out.val(s->function); out.val(s->plist);
        out.u8(uint8_t(s->redirect)); out.u8(uint8_t(s->trap)); out.u8(s->special);
        out.u8(s->interned); out.u8(s->builtin);
        switch (s->redirect) {
          case Redirect::Plain: case Redirect::Varalias: val_or_keep(s->val, iv); break;
          case Redirect::Localized: val_or_keep(blv_default(s), iv); out.u8(blv_dump_local_if_set(s)); break;
          case Redirect::Forwarded:
            out.u8(uint8_t(s->fwdkind));
            switch (s->fwdkind) {
              case FwdKind::Obj: val_or_keep(*static_cast<Value*>(s->fwd), iv); break;
              case FwdKind::Int: case FwdKind::Bool: {
                Value now = s->fwdkind == FwdKind::Int ? make_fixnum(*static_cast<int64_t*>(s->fwd))
                                                       : boolv(*static_cast<bool*>(s->fwd));
                if (iv && iv->bits == now.bits) out.u64(ENC_KEEP);
                else out.val(now);
                break;
              }
            }
            break;
        }
        return;
      }
      default: break;
    }
    VecLike* x = xvec(v);
    switch (x->type) {
      case PVec::Normal: case PVec::Record: {
        Value* it = static_cast<Vector*>(x)->items();
        for (uint64_t i = 0; i < x->size; ++i) out.val(it[i]);
        return;
      }
      case PVec::Closure: {
        Closure* c = static_cast<Closure*>(x);
        for (uint64_t i = 0; i < x->size; ++i) out.val(c->slots()[i]);
        return;
      }
      case PVec::Lib:
        if (const QueryParts q = query_parts(v)) { out.val(*q.language); out.val(*q.source); }
        return;
      case PVec::Bignum: case PVec::BoolVector: case PVec::Subr: return;
      case PVec::HashTable: {
        Value tn, cmp, hfn, weak; int kind;
        hash_table_dump_header(v, &tn, &cmp, &hfn, &kind, &weak);
        out.val(tn); out.val(cmp); out.val(hfn); out.i64(kind); out.val(weak);
        std::vector<Value> kv;
        hash_table_dump_entries(v, &kv);
        out.u64(kv.size());
        for (Value e : kv) out.val(e);
        return;
      }
      case PVec::CharTable: {
        CharTableObj* ct = xchartab(v);
        out.val(ct->purpose); out.val(ct->dflt); out.val(ct->parent);
        out.u64(ct->extras.size());
        for (Value e : ct->extras) out.val(e);
        // (side by side, from the first character to the last: how long each is says it all)
        ct->for_each_run_in(0, 0x3FFFFF, [&](int64_t a, int64_t b, Value r) { out.u64(uint64_t(b - a + 1)); out.val(r); });
        return;
      }
      case PVec::Obarray: {
        std::vector<uint32_t> sizes;
        std::vector<Value> all;
        obarray_buckets(v, &sizes, &all);
        out.u64(uint64_t(obarray_bits(v)));
        out.u64(sizes.size());
        out.u64(all.size());
        for (const uint32_t n : sizes) out.u64(n);
        for (Value s : all) out.val(s);
        return;
      }
      case PVec::Marker: {
        MarkerObj* m = native_of<MarkerObj>(v);
        out.val(m->bufv); out.i64(m->pos()); out.u8(m->insertion_type);
        return;
      }
      case PVec::Overlay: {
        OverlayObj* o = native_of<OverlayObj>(v);
        out.val(o->bufv); out.i64(o->start); out.i64(o->end); out.val(o->plist);
        out.u8(uint8_t(o->front_advance | o->rear_advance << 1));
        return;
      }
      case PVec::Buffer: {
        BufferObj* b = native_of<BufferObj>(v);
        if (b->base) throw DumpUnsupported{"indirect buffer"};
        if (!nilp(b->ts_parser_list)) throw DumpUnsupported{"tree-sitter parser"};
        out.val(b->name); out.val(b->last_name);
        // locals: (SYM . VAL) cells, VAL possibly KEEP.
        auto il = init_locals.find(v.bits);
        int64_t nl = 0;
        for (Value l = b->locals; consp(l); l = XCDR(l)) ++nl;
        out.u64(uint64_t(nl));
        for (Value l = b->locals; consp(l); l = XCDR(l)) {
          Value cell = XCAR(l);
          out.val(XCAR(cell));
          const InitVal* iv = nullptr;
          if (il != init_locals.end()) {
            auto j = il->second.find(XCAR(cell).bits);
            if (j != il->second.end()) iv = &j->second;
          }
          val_or_keep(XCDR(cell), iv);
        }
        out.val(b->syntax_table); out.val(b->case_table); out.val(b->category_table);
        out.val(b->keymap); out.val(b->mark);
        out.u8(uint8_t(b->live | b->modified << 1 | b->multibyte << 2 | b->inhibit_hooks << 3));
        out.i64(b->pt); out.i64(b->begv); out.i64(b->zv);
        out.i64(b->modiff); out.i64(b->chars_modiff); out.i64(b->save_modiff); out.i64(b->autosave_modiff);
        out.i64(b->visited_modtime_sec); out.i64(b->visited_modtime_nsec); out.i64(b->visited_modtime_size);
        out.u64(b->text.size());
        const std::u32string text = b->text.substr(0);
        out.buf.append(reinterpret_cast<const char*>(text.data()), text.size() * sizeof(char32_t));
        out.u64(b->props.runs.size());
        for (auto& r : b->props.runs) { out.i64(r.start); out.i64(r.end); out.val(r.plist); }
        out.u64(b->overlays.size());
        for (Value o : b->overlays) out.val(o);
        return;
      }
      case PVec::Frame: {
        FrameObj* f = native_of<FrameObj>(v);
        out.val(f->name); out.val(f->params); out.val(f->faces); out.val(f->selected_window);
        out.val(f->root_window); out.val(f->minibuffer_window); out.val(f->kind); out.val(f->terminal);
        return;
      }
      case PVec::Window: {
        WindowObj* w = xwin(v);
        for (Value* p : WINDOW_VALUE_FIELDS(w)) out.val(*p);
        for (int64_t* p : WINDOW_INT_FIELDS(w)) out.i64(*p);
        out.u8(uint8_t(w->horizontal | w->mini << 1 | w->live_ << 2 | w->deleted << 3 | w->cursor_off << 4));
        return;
      }
      default: break;
    }
    throw DumpUnsupported{"object type " + std::to_string(int(x->type))};
  }
};

// ------------------------------------------------------------ reader
struct Reader {
  const GcRun* conses = nullptr;   // the first NCONS of the objects
  const Value* objs = nullptr;     // the others, from NCONS on
  size_t ncons = 0, nobjs = 0;
  DumpIn in;
  bool keep = false;   // last decoded value was KEEP

  Value dec(uint64_t c) {
    keep = false;
    if (c == ENC_UNBOUND) return Qunbound;
    if (c == ENC_NIL) return Qnil;
    if (c == ENC_T) return Qt;
    if (c == ENC_KEEP) { keep = true; return Qunbound; }
    switch (c & 3) {
      case 1: { uint64_t z = c >> 2; return make_fixnum(int64_t(z >> 1) ^ -int64_t(z & 1)); }
      case 2:
        c >>= 2;
        if (c < ncons) return make_cons_value(reinterpret_cast<Cons*>(conses->first[uint32_t(c) / CONS_PER_BLOCK]) + uint32_t(c) % CONS_PER_BLOCK);
        if (c < nobjs) return objs[c - ncons];
        break;
      case 3: if ((c >> 2) < base_objects.size()) return base_objects[c >> 2]; break;
    }
    in.bad = true;
    return Qnil;
  }
  static Value dec_cb(void* ctx, uint64_t c) { return static_cast<Reader*>(ctx)->dec(c); }
};

struct Pending {
  std::vector<std::pair<Value, std::vector<Value>>> hashes;
  std::vector<Value> markers;
};

void restore_body(Reader& R, Value v, Pending& P) {
  DumpIn& in = R.in;
  switch (v.bits & TAG_MASK) {
    case T_CONS: { Value a = in.val(); Value d = in.val(); xcons(v)->car = a; xcons(v)->cdr = d; return; }
    case T_FLOAT: return;
    case T_STRING: xstring(v)->plist = in.val(); return;
    case T_SYMBOL: {
      Symbol* s = xsymbol(v);
      s->name = in.val(); s->function = in.val(); s->plist = in.val();
      Redirect r = Redirect(in.u8());
      s->trap = Trap(in.u8()); s->special = in.u8(); s->interned = in.u8(); s->builtin = in.u8();
      switch (r) {
        case Redirect::Plain: case Redirect::Varalias: {
          Value val = in.val();
          if (!R.keep) { s->redirect = r; s->val = val; }
          break;
        }
        case Redirect::Localized: {
          Value d = in.val();
          bool kept = R.keep;
          bool lis = in.u8();
          if (s->redirect == Redirect::Localized) { if (!kept) blv_set_default(s, d); }
          else blv_restore(s, kept ? s->val : d, lis);
          break;
        }
        case Redirect::Forwarded: {
          FwdKind k = FwdKind(in.u8());
          if (s->redirect != Redirect::Forwarded || s->fwdkind != k) { in.bad = true; return; }
          Value val = in.val();
          if (R.keep) break;
          switch (k) {
            case FwdKind::Obj: *static_cast<Value*>(s->fwd) = val; break;
            case FwdKind::Int: *static_cast<int64_t*>(s->fwd) = fixnump(val) ? xfixnum(val) : 0; break;
            case FwdKind::Bool: *static_cast<bool*>(s->fwd) = !nilp(val); break;
          }
          break;
        }
      }
      return;
    }
    default: break;
  }
  VecLike* x = xvec(v);
  switch (x->type) {
    case PVec::Normal: case PVec::Record: {
      Value* it = static_cast<Vector*>(x)->items();
      for (uint64_t i = 0; i < x->size; ++i) it[i] = in.val();
      return;
    }
    case PVec::Closure: {
      Closure* c = static_cast<Closure*>(x);
      for (uint64_t i = 0; i < x->size; ++i) c->slots()[i] = in.val();
      c->code = Qnil;
      return;
    }
    case PVec::HashTable: {
      Value tn = in.val(), cmp = in.val(), hfn = in.val();
      int kind = int(in.i64());
      Value weak = in.val();
      hash_table_set_test(v, tn, cmp, hfn, kind, weak);
      uint64_t n = in.u64();
      std::vector<Value> kv;
      kv.reserve(size_t(n));
      for (uint64_t i = 0; i < n && !in.bad; ++i) kv.push_back(in.val());
      P.hashes.push_back({v, std::move(kv)});
      return;
    }
    case PVec::CharTable: {
      CharTableObj* ct = xchartab(v);
      ct->purpose = in.val(); ct->dflt = in.val(); ct->parent = in.val();
      uint64_t ne = in.u64();
      ct->extras.assign(size_t(ne), Qnil);
      for (uint64_t i = 0; i < ne && !in.bad; ++i) ct->extras[i] = in.val();
      for (CharTableObj::Filler f(*ct); !f.whole() && !in.bad;) {
        const int64_t n = int64_t(in.u64());
        if (!f.run(n, in.val())) in.bad = true;
      }
      return;
    }
    case PVec::Obarray: {
      int bits = int(in.u64());
      uint64_t nb = in.u64();
      const uint64_t all = in.u64();
      if (bits < 0 || bits > 31 || nb != uint64_t(1) << bits || nb > uint64_t(in.end - in.p) || all > uint64_t(in.end - in.p)) { in.bad = true; return; }
      std::vector<uint32_t> sizes(static_cast<size_t>(nb));
      uint64_t sum = 0;
      for (uint32_t& n : sizes) sum += n = uint32_t(in.u64());
      if (sum != all) { in.bad = true; return; }
      std::vector<Value> held(static_cast<size_t>(all));
      for (Value& s : held) s = in.val();
      obarray_set_buckets(v, bits, sizes, std::move(held));
      return;
    }
    case PVec::Marker: {
      MarkerObj* m = native_of<MarkerObj>(v);
      m->detach();
      m->bufv = in.val(); m->last = in.i64(); m->insertion_type = in.u8();
      if (!pvecp(m->bufv, PVec::Buffer)) m->bufv = Qnil;
      P.markers.push_back(v);
      return;
    }
    case PVec::Overlay: {
      OverlayObj* o = native_of<OverlayObj>(v);
      o->bufv = in.val(); o->start = in.i64(); o->end = in.i64(); o->plist = in.val();
      uint8_t fl = in.u8();
      o->front_advance = fl & 1; o->rear_advance = fl & 2;
      o->buf = pvecp(o->bufv, PVec::Buffer) ? native_of<BufferObj>(o->bufv) : nullptr;
      return;
    }
    case PVec::Buffer: {
      BufferObj* b = native_of<BufferObj>(v);
      b->name = in.val(); b->last_name = in.val();
      uint64_t nl = in.u64();
      std::vector<std::pair<Value, Value>> cells;
      for (uint64_t i = 0; i < nl && !in.bad; ++i) {
        Value sym = in.val();
        Value val = in.val();
        if (R.keep) {
          // This process's own init value of the local.
          val = Qnil;
          for (Value l = b->locals; consp(l); l = XCDR(l))
            if (XCAR(XCAR(l)) == sym) { val = XCDR(XCAR(l)); break; }
        }
        cells.push_back({sym, val});
      }
      Value locals = Qnil;
      for (size_t i = cells.size(); i-- > 0;) locals = cons(cons(cells[i].first, cells[i].second), locals);
      b->locals = locals;
      ++b->locals_gen;
      b->syntax_table = in.val(); b->case_table = in.val(); b->category_table = in.val();
      b->keymap = in.val(); b->mark = in.val();
      uint8_t fl = in.u8();
      b->live = fl & 1; b->modified = fl & 2; b->multibyte = fl & 4; b->inhibit_hooks = fl & 8;
      b->pt = in.i64(); b->begv = in.i64(); b->zv = in.i64();
      b->modiff = in.i64(); b->chars_modiff = in.i64(); b->save_modiff = in.i64(); b->autosave_modiff = in.i64();
      b->visited_modtime_sec = in.i64(); b->visited_modtime_nsec = in.i64(); b->visited_modtime_size = in.i64();
      uint64_t nt = in.u64();
      if (uint64_t(in.end - in.p) < nt * sizeof(char32_t)) { in.bad = true; return; }
      b->text.assign(reinterpret_cast<const char32_t*>(in.p), size_t(nt));
      in.p += nt * sizeof(char32_t);
      ++b->text_gen;
      b->byte_cache_gen = -1;
      uint64_t nr = in.u64();
      b->props.runs.clear();
      for (uint64_t i = 0; i < nr && !in.bad; ++i) {
        PropRun r;
        r.start = in.i64(); r.end = in.i64(); r.plist = in.val();
        b->props.runs.push_back(r);
      }
      uint64_t no = in.u64();
      b->overlays.clear();
      overlays_touched(b);
      b->overlay_hooks = true;   // (not looked into here: asked, as before)
      for (uint64_t i = 0; i < no && !in.bad; ++i) b->overlays.push_back(in.val());
      return;
    }
    case PVec::Frame: {
      FrameObj* f = native_of<FrameObj>(v);
      f->name = in.val(); f->params = in.val(); f->faces = in.val(); f->selected_window = in.val();
      f->root_window = in.val(); f->minibuffer_window = in.val(); f->kind = in.val(); f->terminal = in.val();
      return;
    }
    case PVec::Window: {
      WindowObj* w = xwin(v);
      for (Value* p : WINDOW_VALUE_FIELDS(w)) *p = in.val();
      for (int64_t* p : WINDOW_INT_FIELDS(w)) *p = in.i64();
      uint8_t fl = in.u8();
      w->horizontal = fl & 1; w->mini = fl & 2; w->live_ = fl & 4; w->deleted = fl & 8; w->cursor_off = fl & 16;
      return;
    }
    case PVec::Lib:
      if (const QueryParts q = query_parts(v)) { *q.language = in.val(); *q.source = in.val(); }
      return;
    case PVec::Subr: case PVec::Bignum: case PVec::BoolVector: return;
    default: break;
  }
  in.bad = true;
}

// The objects of one piece, made and filled in where they are to lie.
// (No collector's allocation here: other threads are at it too.)
void make_piece(Reader& R, const Group& g, const GcRun& run, uint64_t from, uint64_t n, char* text, const char* text_end) {
  DumpIn& in = R.in;
  const auto val = [&] { return R.dec(in.u64()); };
  Pending none;
  if (g.kind == G_CONS) {
    while (n > 0 && !in.bad) {
      Cons* c = reinterpret_cast<Cons*>(run.at(from));
      const uint64_t k = std::min<uint64_t>(n, run.per - from % run.per);
      for (Cons* e = c + k; c < e; ++c) { c->car = val(); c->cdr = val(); }
      from += k, n -= k;
    }
    return;
  }
  for (const uint64_t to = from + n; from < to && !in.bad; ++from) {
    char* at = run.at(from);
    switch (g.kind) {
      case G_FLOAT: reinterpret_cast<Float*>(at)->d = in.f64(); break;
      case G_STRING: {
        String* s = reinterpret_cast<String*>(at);
        const uint64_t h = in.u64(), nb = h >> 1;
        if (nb >= uint64_t(text_end - text)) { in.bad = true; return; }
        s->size_byte = h & 1 ? int64_t(nb) : -1;
        s->size = h & 1 ? int64_t(in.u64()) : int64_t(nb);
        s->data = reinterpret_cast<uint8_t*>(text);
        text += nb + 1;
        s->plist = val();
        break;
      }
      case G_SYMBOL: {
        Symbol* s = reinterpret_cast<Symbol*>(at);
        std::memset(static_cast<void*>(s), 0, sizeof(Symbol));
        s->val = Qunbound;
        restore_body(R, make_symbol_value(s), none);
        break;
      }
      default: {
        VecLike* x = reinterpret_cast<VecLike*>(at);
        const PVec type = PVec(in.u8());
        const uint64_t size = in.u64();
        if ((type == PVec::Closure ? sizeof(Closure) : sizeof(VecLike)) + size * sizeof(Value) > run.size) { in.bad = true; return; }
        std::memset(static_cast<void*>(x), 0, sizeof(VecLike));
        x->type = type;
        x->size = size;
        Value* it = type == PVec::Closure ? static_cast<Closure*>(x)->slots() : static_cast<Vector*>(x)->items();
        if (type == PVec::Closure) static_cast<Closure*>(x)->code = Qnil;
        for (uint64_t i = 0; i < size; ++i) it[i] = val();
      }
    }
  }
}

Value make_shell(Reader& R, uint8_t kind) {
  DumpIn& in = R.in;
  switch (kind) {
    case OK_SYMBOL: return dump_new_symbol();
    case OK_VECTOR: return make_vector(int64_t(in.u64()), Qnil);
    case OK_RECORD: return make_pvec(PVec::Record, int64_t(in.u64()), Qnil);
    case OK_CLOSURE: return make_closure(int64_t(in.u64()), 0);
    case OK_BIGNUM: {
      std::string s(in.bytes());
      mpz_t z;
      mpz_init_set_str(z, s.c_str(), 16);
      Value v = make_bignum_from_mpz(z);
      mpz_clear(z);
      return v;
    }
    case OK_BOOLVEC: {
      int64_t n = in.i64();
      size_t nb = size_t((n + 7) / 8);
      if (n < 0 || size_t(in.end - in.p) < nb) { in.bad = true; return Qnil; }
      Value v = make_bool_vector(n, false);
      std::memcpy(const_cast<uint8_t*>(bool_vector_bytes(v)), in.p, nb);
      in.p += nb;
      return v;
    }
    case OK_HASH: return hash_table_restore_shell(Qeq, Qnil, Qnil, 0, Qnil);
    case OK_CHARTAB: return make_native(PVec::CharTable, new CharTableObj);
    case OK_OBARRAY: return make_obarray_object(int(in.u64()));
    case OK_MARKER: return marker_object(new MarkerObj);
    case OK_OVERLAY: return make_native(PVec::Overlay, new OverlayObj);
    case OK_BUFFER: {
      auto* b = new BufferObj;
      Value v = make_native(PVec::Buffer, b);
      b->self = v;
      return v;
    }
#if ELISPP_HAVE_TREESIT
    case OK_TSQUERY: return make_lib(new TsQueryObj);
#endif
  }
  in.bad = true;
  return Qnil;
}

bool write_atomic(const std::string& path, const std::string& blob) {
  std::string dir = path.substr(0, path.rfind('/'));
  for (size_t p = 1; (p = dir.find('/', p)) != std::string::npos; ++p) ::mkdir(dir.substr(0, p).c_str(), 0755);
  ::mkdir(dir.c_str(), 0755);
  std::string tmp = path + ".tmp." + std::to_string(getpid());
  int fd = ::open(tmp.c_str(), O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0644);
  if (fd < 0) return false;
  size_t off = 0;
  while (off < blob.size()) {
    ssize_t n = ::write(fd, blob.data() + off, blob.size() - off);
    if (n <= 0) { ::close(fd); ::unlink(tmp.c_str()); return false; }
    off += size_t(n);
  }
  ::close(fd);
  if (::rename(tmp.c_str(), path.c_str()) != 0) { ::unlink(tmp.c_str()); return false; }
  return true;
}

}  // namespace

// ------------------------------------------------------------ public API
void pdump_note_file(const std::string& path) {
  if (recording) deps.push_back(path);
}
void pdump_note_env(std::string_view name) {
  if (recording) env_deps.emplace_back(name);
}

void pdump_note_preload() {
  if (base_recorded) return;
  base_recorded = true;
  if (!base_root) base_root = new GcVec;
  n_preload_roots = gc_static_roots().size();
  // nil and t are static symbols (never visited as heap objects) but their
  // plists and functions change during loadup.
  for (Value v : {Qnil, Qt}) base_objects.push_back(v);
  // All there are, whoever holds them: nothing but what is built in was made yet,
  // in the same order as ever, so where one lies says which it is (base_fingerprint
  // has the last word).
  gc_each_symbol_and_vector([](void*, Value v) { if (heap_object(v) && identity_kind(v)) base_objects.push_back(v); }, nullptr);
  base_root->assign(base_objects.begin(), base_objects.end());
}

// No snapshot to start from: what the one made after loadup needs to know of
// how things were before it.
static void note_to_save() {
  recording = base_recorded && !disabled();
  if (!recording) return;
  for (Value v : base_objects) {
    base_index.emplace(v.bits, base_index.size());
    if (symbolp(v)) {
      Symbol* s = xsymbol(v);
      if (s->redirect == Redirect::Forwarded && s->fwdkind != FwdKind::Obj) {
        Value now = s->fwdkind == FwdKind::Int ? make_fixnum(*static_cast<int64_t*>(s->fwd))
                                               : boolv(*static_cast<bool*>(s->fwd));
        init_sym_val[v.bits] = {now.bits, 0};
      } else {
        init_sym_val[v.bits] = init_of(symbol_value_slot(s));
      }
    } else if (pvecp(v, PVec::Buffer)) {
      auto& m = init_locals[v.bits];
      for (Value l = native_of<BufferObj>(v)->locals; consp(l); l = XCDR(l))
        m[XCAR(XCAR(l)).bits] = init_of(XCDR(XCAR(l)));
    }
  }
  auto& roots = gc_static_roots();
  for (size_t i = 0; i < n_preload_roots; ++i) init_roots.push_back(init_of(*roots[i]));
}

void pdump_save(const PdumpKey& key) {
  if (!recording) return;
  recording = false;
  std::string kb = key_blob(key);
  std::string path = cache_path(kb);
  if (path.empty()) return;
  try {
    garbage_collect();
    Writer W;
    W.out.encode = &Writer::enc_cb;
    W.out.ctx = &W;
    walk_heap([&](Value v) {
      if (base_index.count(v.bits)) return;
      if (identity_kind(v) && !symbolp(v) && !pvecp(v, PVec::HashTable) && !pvecp(v, PVec::CharTable) &&
          !pvecp(v, PVec::Obarray) && !pvecp(v, PVec::Marker) && !pvecp(v, PVec::Overlay) &&
          !pvecp(v, PVec::Buffer) && !query_parts(v))
        throw DumpUnsupported{"new identity object of type " + std::to_string(int(xvec(v)->type))};
      W.index[v.bits] = W.objs.size();
      W.objs.push_back(v);
    }, gc_static_roots().size(), base_objects);
    DumpOut meta;
    meta.u64(base_fingerprint());
    meta.u64(deps.size());
    for (auto& d : deps) {
      FileStamp s = stamp(d);
      meta.bytes(s.path); meta.i64(s.size); meta.i64(s.mtime_ns);
    }
    std::sort(env_deps.begin(), env_deps.end());
    env_deps.erase(std::unique(env_deps.begin(), env_deps.end()), env_deps.end());
    meta.u64(env_deps.size());
    for (auto& e : env_deps) {
      const char* val = std::getenv(e.c_str());
      meta.bytes(e); meta.u8(val != nullptr); meta.bytes(val ? val : "");
    }
    // by group, and in each as found
    std::stable_sort(W.objs.begin(), W.objs.end(), [](Value a, Value b) { return group_of(a) < group_of(b); });
    std::vector<Group> groups;
    std::vector<Piece> pieces;
    size_t simple = 0;
    for (size_t i = 0; i < W.objs.size(); ++i) W.index[W.objs[i].bits] = i;
    for (; simple < W.objs.size(); ++simple) {
      const Value v = W.objs[simple];
      const int g = group_of(v);
      if (g == G_REST) break;
      if (groups.empty() ? g != G_CONS : g != groups.back().kind) {
        if (groups.empty()) groups.push_back({G_CONS, 0, 0});   // (always there, if only to be empty)
        if (g != groups.back().kind) groups.push_back({g, g >= G_VEC ? vec_bytes(v) : 0, 0});
      } else if (groups.empty()) groups.push_back({G_CONS, 0, 0});
      Group& G = groups.back();
      if (G.n++ % (g == G_CONS ? CHUNK : CHUNK / 4) == 0) pieces.push_back({G.n - 1, W.out.buf.size(), W.text.size(), uint32_t(groups.size() - 1)});
      W.whole(v);
    }
    const std::string contents = std::exchange(W.out.buf, {});
    std::vector<std::pair<std::pair<bool, uint64_t>, std::string>> asides;   // (of the base?, its number), contents
    const auto set_aside = [&](bool base, uint64_t i, Value v) {
      std::string was = std::exchange(W.out.buf, {});
      W.body(v);
      asides.push_back({{base, i}, std::exchange(W.out.buf, std::move(was))});
    };
    W.out.u64(W.objs.size()); W.out.u64(simple);
    W.out.u64(groups.size());
    for (const Group& g : groups) { W.out.u64(uint64_t(g.kind)); W.out.u64(g.bytes); W.out.u64(g.n); }
    W.out.u64(pieces.size());
    for (const Piece& p : pieces) { W.out.u64(p.from); W.out.u64(p.at); W.out.u64(p.text); W.out.u64(p.group); }
    W.out.bytes(contents);
    for (size_t i = simple; i < W.objs.size(); ++i) W.shell(W.objs[i]);
    for (size_t i = simple; i < W.objs.size(); ++i)
      if (aside(W.objs[i])) set_aside(false, i - simple, W.objs[i]);
    for (size_t j = 0; j < base_objects.size(); ++j)
      if (aside(base_objects[j])) set_aside(true, j, base_objects[j]);
    // the longest first: nothing is left to wait for at the end
    std::stable_sort(asides.begin(), asides.end(), [](auto& a, auto& b) { return a.second.size() > b.second.size(); });
    W.out.u64(asides.size());
    for (auto& [what, body] : asides) { W.out.u8(what.first); W.out.u64(what.second); W.out.bytes(body); }
    for (size_t i = simple; i < W.objs.size(); ++i) if (!aside(W.objs[i])) W.body(W.objs[i]);
    uint64_t nbase = 0;
    for (Value v : base_objects) if (!subrp(v) && !pvecp(v, PVec::Lib) && !aside(v)) ++nbase;
    W.out.u64(nbase);
    for (size_t j = 0; j < base_objects.size(); ++j) {
      Value v = base_objects[j];
      if (subrp(v) || pvecp(v, PVec::Lib) || aside(v)) continue;
      W.out.u64(j);
      W.body(v);
    }
    auto& roots = gc_static_roots();
    W.out.u64(n_preload_roots);
    for (size_t i = 0; i < n_preload_roots; ++i) W.val_or_keep(*roots[i], &init_roots[i]);
    W.out.val(Vtoplevel_specials);
    W.out.u64(modules().size());
    for (auto& m : modules()) {
      W.out.bytes(m.name);
      DumpOut mo;
      mo.encode = &Writer::enc_cb;
      mo.ctx = &W;
      m.save(mo);
      W.out.bytes(mo.buf);
    }
    DumpOut file;
    file.buf = kb;
    file.bytes(meta.buf);
    file.bytes(W.out.buf);
    file.bytes(W.text);
    file.u64(checksum(file.buf));
    if (write_atomic(path, file.buf)) {
      prune_cache(path);
      if (verbose())
        fprintf(stderr, "[snapshot] wrote %s (%zu objects, %zu base, %zu bytes)\n", path.c_str(), W.objs.size(),
                base_objects.size(), file.buf.size());
    }
  } catch (const DumpUnsupported& e) {
    if (verbose()) fprintf(stderr, "[snapshot] not written: %s\n", e.what.c_str());
  }
}

static bool restore_heap(const PdumpKey& key) {
  if (disabled() || !base_recorded) return false;
  std::string kb = key_blob(key);
  std::string path = cache_path(kb);
  if (path.empty()) return false;
  Mapped file(path);
  if (!file) return false;
  const std::string_view blob = file.bytes();
  auto reject = [&](const char* why) {
    if (verbose()) fprintf(stderr, "[snapshot] ignored %s: %s\n", path.c_str(), why);
    return false;
  };
  if (blob.size() < kb.size() || blob.compare(0, kb.size(), kb) != 0) return reject("key mismatch");
  DumpIn outer{blob.data() + kb.size(), blob.data() + blob.size()};
  std::string_view meta_s = outer.bytes();
  std::string_view body_s = outer.bytes();
  const std::string_view text_s = outer.bytes();
  const std::string_view summed = blob.substr(0, size_t(outer.p - blob.data()));
  uint64_t sum = outer.u64();
  if (outer.bad) return reject("truncated");
  Crew crew(std::min<size_t>(8, std::max(1u, std::thread::hardware_concurrency()) - 1));
  std::vector<uint64_t> sums(sum_pieces(summed));
  crew.start(sums.size(), [&](size_t k) { sums[k] = checksum_piece(summed.substr(k * SUM_PIECE, SUM_PIECE)); });
  crew.finish();
  if (sum != sum_of(sums)) return reject("checksum mismatch");
  DumpIn meta{meta_s.data(), meta_s.data() + meta_s.size()};
  if (meta.u64() != base_fingerprint()) return reject("base objects differ");
  uint64_t nd = meta.u64();
  for (uint64_t i = 0; i < nd && !meta.bad; ++i) {
    std::string p(meta.bytes());
    int64_t size = meta.i64(), mt = meta.i64();
    FileStamp s = stamp(p);
    if (s.size != size || s.mtime_ns != mt) return reject("a preloaded file changed");
  }
  uint64_t ne = meta.u64();
  for (uint64_t i = 0; i < ne && !meta.bad; ++i) {
    std::string name(meta.bytes());
    bool set = meta.u8();
    std::string_view val = meta.bytes();
    const char* now = std::getenv(name.c_str());
    if ((now != nullptr) != set || (now && val != now)) return reject("environment changed");
  }
  if (meta.bad) return reject("corrupt metadata");

  ::utimensat(AT_FDCWD, path.c_str(), nullptr, 0);   // used now: prune_cache keeps it

  // Committed from here: the snapshot is keyed to this exact binary, so a
  // decoding failure is a corrupt file (half-restored heaps can't be
  // rolled back).
  Reader R;
  R.in = DumpIn{body_s.data(), body_s.data() + body_s.size()};
  R.in.decode = &Reader::dec_cb;
  R.in.ctx = &R;
  bool saved_inhibit = gc_inhibit;
  gc_inhibit = true;
  const uint64_t n = R.in.u64(), nsimple = R.in.u64(), ngroups = R.in.u64();
  Pending P;
  std::vector<Group> groups;
  for (uint64_t i = 0, all = 0; i < ngroups && !R.in.bad; ++i) {
    Group g{int(R.in.u64()), R.in.u64(), R.in.u64()};
    if ((all += g.n) > nsimple || n > body_s.size() || (i == 0) != (g.kind == G_CONS)) R.in.bad = true;
    groups.push_back(g);
  }
  std::vector<Piece> pieces(R.in.bad ? 0 : std::min<uint64_t>(R.in.u64(), body_s.size()));
  for (Piece& p : pieces) {
    p = {R.in.u64(), R.in.u64(), R.in.u64(), uint32_t(R.in.u64())};
    if (p.group >= groups.size() || p.from >= groups[p.group].n) R.in.bad = true;
  }
  const std::string_view contents = R.in.bytes();
  std::vector<GcRun> runs;
  std::unique_ptr<Value[]> others;
  if (!R.in.bad && !groups.empty()) {
    for (const Group& g : groups)
      runs.push_back(gc_alloc_run(g.kind == G_CONS ? P_CONS : g.kind == G_FLOAT ? P_FLOAT : g.kind == G_STRING ? P_STRING : g.kind == G_SYMBOL ? P_SYMBOL : P_VEC_FIRST, size_t(g.bytes), size_t(g.n)));
    R.conses = &runs[0];
    R.ncons = size_t(groups[0].n);
    R.nobjs = size_t(n);
    others = std::make_unique_for_overwrite<Value[]>(size_t(n - R.ncons));
    Value* o = others.get();
    for (size_t k = 1; k < groups.size(); ++k) {
      const uint64_t t = groups[k].kind == G_FLOAT ? T_FLOAT : groups[k].kind == G_STRING ? T_STRING : groups[k].kind == G_SYMBOL ? T_SYMBOL : T_VEC;
      for (uint64_t i = 0; i < groups[k].n;) {
        char* at = runs[k].at(i);
        for (const uint64_t to = std::min<uint64_t>(groups[k].n, i + runs[k].per); i < to; ++i, at += runs[k].size) *o++ = Value{reinterpret_cast<uint64_t>(at) + t};
      }
    }
    R.objs = others.get();
    for (Value* e = others.get() + (n - R.ncons); o < e; ++o) *o = R.in.bad ? Qnil : make_shell(R, R.in.u8());
  }
  // what is long and by itself, then the pieces
  struct Aside { Value v; std::string_view body; };
  std::vector<Aside> asides(R.in.bad ? 0 : std::min<uint64_t>(R.in.u64(), n));
  for (Aside& a : asides) {
    const bool base = R.in.u8();
    const uint64_t i = R.in.u64();
    a.body = R.in.bytes();
    if (R.in.bad || i >= (base ? base_objects.size() : n - nsimple)) { R.in.bad = true; break; }
    a.v = base ? base_objects[i] : R.objs[nsimple - R.ncons + i];
  }
  if (R.in.bad) pieces.clear(), asides.clear();
  std::atomic<bool> bad{false};
  char* const text = const_cast<char*>(text_s.data());
  snapshot_bytes = reinterpret_cast<uint8_t*>(text);
  snapshot_bytes_end = snapshot_bytes + text_s.size();
  crew.start(asides.size() + pieces.size(), [&](size_t k) {
    Reader r;
    r.conses = R.conses, r.ncons = R.ncons, r.objs = R.objs, r.nobjs = R.nobjs;
    Pending none;
    const auto from = [&](std::string_view s) { r.in = DumpIn{s.data(), s.data() + s.size(), &Reader::dec_cb, &r}; };
    if (k < asides.size()) {
      from(asides[k].body);
      restore_body(r, asides[k].v, none);
    } else {
      const size_t at = k - asides.size();
      const Piece& p = pieces[at];
      const Group& g = groups[p.group];
      const uint64_t to = at + 1 < pieces.size() && pieces[at + 1].group == p.group ? pieces[at + 1].from : g.n;
      if (p.at > contents.size() || p.text > text_s.size() || to < p.from) { bad = true; return; }
      from(contents.substr(size_t(p.at)));
      make_piece(r, g, runs[p.group], p.from, to - p.from, text + p.text, text + text_s.size());
    }
    if (r.in.bad) bad = true;
  });
  for (uint64_t i = nsimple; i < n && !R.in.bad; ++i)
    if (const Value v = R.objs[i - R.ncons]; !aside(v)) restore_body(R, v, P);
  uint64_t nbase = R.in.u64();
  for (uint64_t k = 0; k < nbase && !R.in.bad; ++k) {
    uint64_t j = R.in.u64();
    if (j >= base_objects.size()) { R.in.bad = true; break; }
    restore_body(R, base_objects[j], P);
  }
  crew.finish();
  if (bad) R.in.bad = true;
  ++char_table_writes;
  auto& roots = gc_static_roots();
  uint64_t nr = R.in.u64();
  if (nr != n_preload_roots) R.in.bad = true;
  for (uint64_t i = 0; i < nr && !R.in.bad; ++i) {
    Value v = R.in.val();
    if (!R.keep) *roots[i] = v;
  }
  Vtoplevel_specials = R.in.val();
  uint64_t nm = R.in.u64();
  for (uint64_t i = 0; i < nm && !R.in.bad; ++i) {
    std::string_view name = R.in.bytes();
    std::string_view data = R.in.bytes();
    for (auto& m : modules()) {
      if (name != m.name) continue;
      DumpIn mi{data.data(), data.data() + data.size(), &Reader::dec_cb, &R};
      m.restore(mi);
      if (mi.bad) R.in.bad = true;
    }
  }
  for (Value mv : P.markers) {
    MarkerObj* m = native_of<MarkerObj>(mv);
    if (!nilp(m->bufv)) m->attach(native_of<BufferObj>(m->bufv), m->bufv, m->last);   // (every buffer is there now)
  }
  if (!R.in.bad)
    for (auto& [h, kv] : P.hashes) hash_table_restore_entries(h, kv);
  file.keep(text_s);
  gc_inhibit = saved_inhibit;
  if (R.in.bad) {
    fprintf(stderr, "elispp: corrupt startup snapshot %s (removed); restart\n", path.c_str());
    ::unlink(path.c_str());
    std::_Exit(70);
  }
  if (verbose()) fprintf(stderr, "[snapshot] restored %zu objects from %s\n", R.nobjs, path.c_str());
  return true;
}

bool pdump_restore(const PdumpKey& key) {
  if (restore_heap(key)) return true;
  note_to_save();
  return false;
}

}  // namespace el
