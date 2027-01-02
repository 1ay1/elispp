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
//     loadup lie in the file as they will in memory: blocks of the heap, to be
//     mapped where their pointers, to each other and to the base objects, are
//     right (gc/heap.hpp, GcRegion). Nothing is read before it is used, and a
//     page nobody writes is the file's. What holds more than Lisp values (hash
//     tables, char-tables, buffers ...) has its place there and is made and
//     filled in at each start.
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

// What is made at each start.
enum ObjKind : uint8_t { OK_SYMBOL = 1, OK_BIGNUM, OK_HASH, OK_CHARTAB, OK_OBARRAY, OK_MARKER, OK_OVERLAY, OK_BUFFER, OK_TSQUERY };

// A compiled query is its language and its source: it is compiled again when it is first used.
struct QueryParts { Value* language = nullptr; Value* source = nullptr; explicit operator bool() const { return language != nullptr; } };
QueryParts query_parts([[maybe_unused]] Value v) {
#if ELISPP_HAVE_TREESIT
  if (TsQueryObj* q = xts_query(v)) return {&q->language, &q->source};
#endif
  return {};
}

// Value codes: 0 unbound, 4 nil, 8 t, 12 KEEP; (zigzag << 2) | 1 fixnum;
// (i << 2) | 2 the object that far into the region, with its tag.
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
    mix(v == Qnil || v == Qt ? 0 : v.bits - gc_region().at);
    if (symbolp(v)) for (char c : symbol_name(v)) mix(uint8_t(c));
    else mix(uint64_t(xvec(v)->type));
  }
  mix(base_objects.size());
  mix(n_preload_roots);
  return h;
}

// ------------------------------------------------------------ file
constexpr char MAGIC[8] = {'E', 'L', 'D', 'U', 'M', 'P', '0', '7'};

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

// The snapshot, open (it is replaced by renaming another over it, never written to).
struct File {
  int fd = -1;
  size_t size = 0;
  explicit File(const std::string& path) : fd(::open(path.c_str(), O_RDONLY | O_CLOEXEC)) {
    struct stat st;
    if (fd >= 0 && ::fstat(fd, &st) == 0) size = size_t(st.st_size);
  }
  File(const File&) = delete;
  ~File() { if (fd >= 0) ::close(fd); }
  std::string read(size_t n) const {
    std::string s(std::min(n, size), '\0');
    size_t got = 0;
    while (got < s.size()) {
      const ssize_t k = ::pread(fd, s.data() + got, s.size() - got, off_t(got));
      if (k <= 0) break;
      got += size_t(k);
    }
    s.resize(got);
    return s;
  }
  // N bytes from OFF (a page's start), all there at once; at WHERE, if that is said.
  void* map(size_t off, size_t n, uintptr_t where = 0) const {
    int flags = MAP_PRIVATE | (where ? MAP_FIXED : 0);
#ifdef MAP_POPULATE
    flags |= MAP_POPULATE;
#endif
    void* at = ::mmap(reinterpret_cast<void*>(where), n, PROT_READ, flags, fd, off_t(off));
    return at == MAP_FAILED ? nullptr : at;
  }
};
constexpr size_t PAGE = 16384;   // (the largest there is: the file's parts begin at one)
size_t whole_pages(size_t n) { return (n + PAGE - 1) & ~(PAGE - 1); }

// Long, and nobody else's business: each of these is one more job.
bool aside(Value v) { return pvecp(v, PVec::CharTable) || pvecp(v, PVec::Obarray); }
// ------------------------------------------------------------ writer
struct Writer {
  std::unordered_map<uint64_t, uint64_t> at;   // an object -> what it will be, in the image
  std::vector<Value> objs;
  GcImage image;
  std::string text;   // the strings' bytes, each with a NUL after it; the image's next
  DumpOut out;        // what is done at each start

  // V as it will be.
  uint64_t raw(Value v) {
    if (!heap_object(v) || base_index.contains(v.bits)) return v.bits;
    if (auto it = at.find(v.bits); it != at.end()) return it->second;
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
  uint64_t enc(Value v) {
    if (v == Qunbound) return ENC_UNBOUND;
    if (v == Qnil) return ENC_NIL;
    if (v == Qt) return ENC_T;
    if (fixnump(v)) {
      int64_t n = xfixnum(v);
      uint64_t z = (uint64_t(n) << 1) ^ uint64_t(n >> 63);
      return (z << 2) | 1;
    }
    return (raw(v) - gc_region().at) << 2 | 2;
  }
  Value current = Qnil;
  static uint64_t enc_cb(void* ctx, Value v) { return static_cast<Writer*>(ctx)->enc(v); }
  void val_or_keep(Value v, const InitVal* iv) {
    if (iv && unchanged(*iv, v)) out.u64(ENC_KEEP);
    else out.val(v);
  }

  static bool native(Value v) {
    if (!veclikep(v)) return false;
    switch (xvec(v)->type) {
      case PVec::HashTable: case PVec::CharTable: case PVec::Obarray: case PVec::Marker: case PVec::Overlay: case PVec::Buffer: return true;
      case PVec::Lib: return bool(query_parts(v));
      default: return false;
    }
  }
  // More is done for it at each start than to map it.
  static bool made_at_start(Value v) { return symbolp(v) ? xsymbol(v)->redirect == Redirect::Localized : bignump(v) || native(v); }

  static size_t vec_bytes(Value v) {
    if (native(v)) return sizeof(NativeBox);
    const size_t slots = size_t(xvec(v)->size) * sizeof(Value);
    switch (xvec(v)->type) {
      case PVec::Normal: case PVec::Record: return sizeof(VecLike) + slots;
      case PVec::Closure: return sizeof(Closure) + slots;
      case PVec::Bignum: return sizeof(Bignum);
      case PVec::BoolVector: return size_t(reinterpret_cast<const char*>(bool_vector_bytes(v)) - reinterpret_cast<const char*>(xvec(v))) + size_t(bool_vector_size(v) + 7) / 8;
      default: throw DumpUnsupported{"object type " + std::to_string(int(xvec(v)->type)) + " created during loadup"};
    }
  }
  void place(Value v) {
    const uint64_t tag = v.bits & TAG_MASK;
    at[v.bits] = tag + (tag == T_CONS ? image.add(P_CONS, sizeof(Cons)) : tag == T_FLOAT ? image.add(P_FLOAT, sizeof(Float))
                        : tag == T_STRING ? image.add(P_STRING, sizeof(String)) : tag == T_SYMBOL ? image.add(P_SYMBOL, sizeof(Symbol))
                                          : image.add(P_VEC_FIRST, vec_bytes(v)));
  }
  // V's own memory, as it will be (every object has its place by now).
  void write(Value v) {
    current = v;
    const uint64_t tag = v.bits & TAG_MASK;
    char* const to = image.mem(at[v.bits] - tag);
    const auto val = [&](Value x) { return Value{raw(x)}; };
    switch (tag) {
      case T_CONS: *reinterpret_cast<Cons*>(to) = {val(XCAR(v)), val(XCDR(v))}; return;
      case T_FLOAT: *reinterpret_cast<Float*>(to) = {xfloat(v)}; return;
      case T_STRING: {
        const String* s = xstring(v);
        auto* data = reinterpret_cast<uint8_t*>(gc_region().image + image.bytes().size() + text.size());
        *reinterpret_cast<String*>(to) = {s->size, s->size_byte, data, val(s->plist)};
        text.append(s->sv());
        text.push_back('\0');
        return;
      }
      case T_SYMBOL: {
        Symbol s = *xsymbol(v);
        if (s.redirect == Redirect::Forwarded) throw DumpUnsupported{"a built-in variable made during loadup"};
        if (s.redirect == Redirect::Localized) s.redirect = Redirect::Plain, s.val = Qunbound;   // (its body says the rest)
        s.val = val(s.val); s.function = val(s.function); s.plist = val(s.plist); s.name = val(s.name);
        s.fwd = nullptr;
        *reinterpret_cast<Symbol*>(to) = s;
        return;
      }
      default: break;
    }
    const VecLike* from = xvec(v);
    VecLike* x = reinterpret_cast<VecLike*>(to);
    if (from->type == PVec::BoolVector) { std::memcpy(to, from, vec_bytes(v)); return; }
    x->type = from->type;
    x->size = from->size;
    if (made_at_start(v)) return;
    // (a closure: what it captured is in its environment, and it comes back not compiled yet)
    const bool closure = from->type == PVec::Closure;
    if (closure) static_cast<Closure*>(x)->code = Qnil;
    Value* it = closure ? static_cast<Closure*>(x)->slots() : static_cast<Vector*>(x)->items();
    const Value* own = closure ? xclosure(v)->slots() : xvector(v)->items();
    for (uint64_t i = 0; i < from->size; ++i) it[i] = val(own[i]);
  }

  void shell(Value v) {
    if (symbolp(v)) { out.u8(OK_SYMBOL); return; }
    switch (xvec(v)->type) {
      case PVec::Bignum: {
        out.u8(OK_BIGNUM);
        char* s = mpz_get_str(nullptr, 16, xbignum(v)->z);
        out.bytes(s);
        std::free(s);
        return;
      }
      case PVec::HashTable: out.u8(OK_HASH); return;
      case PVec::CharTable: out.u8(OK_CHARTAB); return;
      case PVec::Obarray: out.u8(OK_OBARRAY); out.u64(uint64_t(obarray_bits(v))); return;
      case PVec::Marker: out.u8(OK_MARKER); return;
      case PVec::Overlay: out.u8(OK_OVERLAY); return;
      case PVec::Buffer: out.u8(OK_BUFFER); return;
      default: out.u8(OK_TSQUERY); return;
    }
  }

  void body(Value v) {
    current = v;
    switch (v.bits & TAG_MASK) {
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
      case PVec::Lib:
        if (const QueryParts q = query_parts(v)) { out.val(*q.language); out.val(*q.source); }
        return;
      case PVec::Bignum: case PVec::Subr: return;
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
  DumpIn in;
  bool keep = false;   // last decoded value was KEEP

  Value dec(uint64_t c) {
    keep = false;
    if (c == ENC_UNBOUND) return Qunbound;
    if (c == ENC_NIL) return Qnil;
    if (c == ENC_T) return Qt;
    if (c == ENC_KEEP) { keep = true; return Qunbound; }
    if ((c & 3) == 1) { uint64_t z = c >> 2; return make_fixnum(int64_t(z >> 1) ^ -int64_t(z & 1)); }
    const GcRegion& region = gc_region();
    if ((c & 3) == 2 && (c >> 2) < region.end - region.at) return Value{region.at + (c >> 2)};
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
    case PVec::Subr: case PVec::Bignum: return;
    default: break;
  }
  in.bad = true;
}

// Make what V, in the image, is the place of: empty yet.
void make_native_at(Reader& R, Value v, uint8_t kind) {
  DumpIn& in = R.in;
  NativeObj* o = nullptr;
  const auto made = [](Value x) { return std::exchange(static_cast<NativeBox*>(xvec(x))->obj, nullptr); };   // (its first box is nobody's)
  switch (kind) {
    case OK_SYMBOL: if (!symbolp(v)) in.bad = true; return;
    case OK_BIGNUM: if (bignump(v)) mpz_init_set_str(xbignum(v)->z, std::string(in.bytes()).c_str(), 16); else in.bad = true; return;
    case OK_HASH: o = made(hash_table_restore_shell(Qeq, Qnil, Qnil, 0, Qnil)); break;
    case OK_CHARTAB: o = new CharTableObj; break;
    case OK_OBARRAY: o = made(make_obarray_object(int(in.u64()))); break;
    case OK_MARKER: { auto* m = new MarkerObj; m->self = v; o = m; break; }
    case OK_OVERLAY: o = new OverlayObj; break;
    case OK_BUFFER: { auto* b = new BufferObj; b->self = v; o = b; break; }
#if ELISPP_HAVE_TREESIT
    case OK_TSQUERY: o = new TsQueryObj; break;
#endif
    default: in.bad = true; return;
  }
  if (veclikep(v)) static_cast<NativeBox*>(xvec(v))->obj = o;
  else in.bad = true;
}

bool write_atomic(const std::string& path, std::initializer_list<std::string_view> parts) {
  std::string dir = path.substr(0, path.rfind('/'));
  for (size_t p = 1; (p = dir.find('/', p)) != std::string::npos; ++p) ::mkdir(dir.substr(0, p).c_str(), 0755);
  ::mkdir(dir.c_str(), 0755);
  std::string tmp = path + ".tmp." + std::to_string(getpid());
  int fd = ::open(tmp.c_str(), O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0644);
  if (fd < 0) return false;
  for (const std::string_view part : parts)
    for (size_t off = 0; off < part.size();) {
      const ssize_t n = ::write(fd, part.data() + off, part.size() - off);
      if (n <= 0) { ::close(fd); ::unlink(tmp.c_str()); return false; }
      off += size_t(n);
    }
  ::fsync(fd);   // (the blocks are mapped unread: a file cut short by a power cut must not have the name)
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
  gc_base_done();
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
  recording = base_recorded && !disabled() && gc_region().at;
  if (!recording) return;
  const GcRegion& region = gc_region();
  for (Value v : base_objects)   // (more of them than the region has room for)
    if (heap_object(v) && (v.bits < region.at || v.bits >= region.image)) { recording = false; return; }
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
      W.objs.push_back(v);
    }, gc_static_roots().size(), base_objects);
    for (Value v : W.objs) W.place(v);   // as found: a list is side by side
    for (Value v : W.objs) W.write(v);
    DumpOut meta;
    meta.u64(base_fingerprint());
    meta.u64(gc_region().at); meta.u64(Qnil.bits); meta.u64(Qt.bits);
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
    std::vector<Value> at_start;
    for (Value v : W.objs) if (Writer::made_at_start(v)) at_start.push_back(v);
    std::vector<std::pair<Value, std::string>> asides;   // and contents
    const auto set_aside = [&](Value v) {
      std::string was = std::exchange(W.out.buf, {});
      W.body(v);
      asides.push_back({v, std::exchange(W.out.buf, std::move(was))});
    };
    W.out.u64(at_start.size());
    for (Value v : at_start) { W.out.val(v); W.shell(v); }
    for (Value v : at_start) if (aside(v)) set_aside(v);
    for (Value v : base_objects) if (aside(v)) set_aside(v);
    // the longest first: nothing is left to wait for at the end
    std::stable_sort(asides.begin(), asides.end(), [](auto& a, auto& b) { return a.second.size() > b.second.size(); });
    W.out.u64(asides.size());
    for (auto& [v, body] : asides) { W.out.val(v); W.out.bytes(body); }
    for (Value v : at_start) if (!aside(v)) W.body(v);
    uint64_t nbase = 0;
    for (Value v : base_objects) if (!subrp(v) && !pvecp(v, PVec::Lib) && !aside(v)) ++nbase;
    W.out.u64(nbase);
    for (Value v : base_objects) {
      if (subrp(v) || pvecp(v, PVec::Lib) || aside(v)) continue;
      W.out.val(v);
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
    // The file: what says whether it is ours, and where the rest is; the
    // blocks and after them the strings' bytes; what is done at each start.
    meta.u64(W.image.bytes().size()); meta.u64(W.text.size()); meta.u64(W.out.buf.size()); meta.u64(checksum(W.out.buf));
    DumpOut head;
    head.buf = kb;
    head.bytes(meta.buf);
    head.u64(checksum(head.buf));
    head.buf.resize(whole_pages(head.buf.size()));
    W.text.resize(whole_pages(W.text.size()));
    if (write_atomic(path, {head.buf, W.image.bytes(), W.text, W.out.buf})) {
      prune_cache(path);
      if (verbose())
        fprintf(stderr, "[snapshot] wrote %s (%zu objects, %zu base, %zu bytes)\n", path.c_str(), W.objs.size(),
                base_objects.size(), head.buf.size() + W.image.bytes().size() + W.text.size() + W.out.buf.size());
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
  const File file(path);
  std::string head = file.read(64 * 1024);
  if (head.empty()) return false;
  auto reject = [&](const char* why) {
    if (verbose()) fprintf(stderr, "[snapshot] ignored %s: %s\n", path.c_str(), why);
    return false;
  };
  if (!head.starts_with(kb)) return reject("key mismatch");
  const auto begin = [&] { return DumpIn{head.data() + kb.size(), head.data() + head.size()}; };
  DumpIn outer = begin();
  if (outer.bytes(); outer.bad) head = file.read(file.size), outer = begin();   // (much was loaded)
  else outer = begin();
  const std::string_view meta_s = outer.bytes();
  const std::string_view summed(head.data(), size_t(outer.p - head.data()));
  const uint64_t sum = outer.u64();
  if (outer.bad) return reject("truncated");
  if (sum != checksum(summed)) return reject("checksum mismatch");
  const size_t image_from = whole_pages(size_t(outer.p - head.data()));
  DumpIn meta{meta_s.data(), meta_s.data() + meta_s.size()};
  if (meta.u64() != base_fingerprint()) return reject("base objects differ");
  const uintptr_t region_was = meta.u64();
  const uint64_t nil_was = meta.u64(), t_was = meta.u64();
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
  const uint64_t image_n = meta.u64(), text_n = meta.u64(), start_n = meta.u64(), start_sum = meta.u64();
  if (meta.bad) return reject("corrupt metadata");
  const GcRegion& region = gc_region();
  const size_t mapped_n = size_t(image_n) + whole_pages(size_t(text_n)), start_from = image_from + mapped_n;
  if (image_n > file.size || text_n > file.size || start_from + start_n != file.size) return reject("truncated");
  if (mapped_n > region.end - region.image) return reject("too large");
  const char* const start = static_cast<const char*>(file.map(start_from, size_t(start_n)));
  if (!start) return reject("not to be read");
  struct Unmap { const char* at; size_t n; ~Unmap() { ::munmap(const_cast<char*>(at), n); } } unmap{start, size_t(start_n)};
  if (checksum({start, size_t(start_n)}) != start_sum) return reject("checksum mismatch");
  // (all of it there to be read; a page is copied when it is first written)
  if (!file.map(image_from, mapped_n, region.image)) return reject("not to be mapped");
  ::mprotect(reinterpret_cast<void*>(region.image), mapped_n, PROT_READ | PROT_WRITE);

  ::utimensat(AT_FDCWD, path.c_str(), nullptr, 0);   // used now: prune_cache keeps it

  // Committed from here: the snapshot is keyed to this exact binary, so a
  // decoding failure is a corrupt file (half-restored heaps can't be
  // rolled back).
  if (region.at != region_was || Qnil.bits != nil_was || Qt.bits != t_was) gc_relocate_image(size_t(image_n), region_was, nil_was, t_was);
  gc_adopt_image(size_t(image_n));
  snapshot_bytes = reinterpret_cast<uint8_t*>(region.image + image_n);
  snapshot_bytes_end = snapshot_bytes + text_n;
  Crew crew(std::min<size_t>(5, std::max(1u, std::thread::hardware_concurrency()) - 1));
  Reader R;
  R.in = DumpIn{start, start + start_n, &Reader::dec_cb, &R};
  bool saved_inhibit = gc_inhibit;
  gc_inhibit = true;
  Pending P;
  std::vector<Value> at_start(std::min<uint64_t>(R.in.u64(), start_n));
  for (Value& v : at_start) {
    v = R.in.val();
    if (const uint8_t kind = R.in.u8(); !R.in.bad) make_native_at(R, v, kind);
    if (R.in.bad) break;
  }
  // what is long and by itself
  struct Aside { Value v; std::string_view body; };
  std::vector<Aside> asides(R.in.bad ? 0 : std::min<uint64_t>(R.in.u64(), start_n));
  for (Aside& a : asides) {
    a.v = R.in.val();
    a.body = R.in.bytes();
    if (R.in.bad || !aside(a.v)) { R.in.bad = true; break; }
  }
  if (R.in.bad) asides.clear();
  std::atomic<bool> bad{false};
  crew.start(asides.size(), [&](size_t k) {
    Reader r;
    r.in = DumpIn{asides[k].body.data(), asides[k].body.data() + asides[k].body.size(), &Reader::dec_cb, &r};
    Pending none;
    restore_body(r, asides[k].v, none);
    if (r.in.bad) bad = true;
  });
  for (Value v : at_start)
    if (!R.in.bad && !aside(v)) restore_body(R, v, P);
  uint64_t nbase = R.in.u64();
  for (uint64_t k = 0; k < nbase && !R.in.bad; ++k) {
    const Value v = R.in.val();
    if (R.in.bad || !identity_kind(v)) { R.in.bad = true; break; }
    restore_body(R, v, P);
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
  gc_inhibit = saved_inhibit;
  if (R.in.bad) {
    fprintf(stderr, "elispp: corrupt startup snapshot %s (removed); restart\n", path.c_str());
    ::unlink(path.c_str());
    std::_Exit(70);
  }
  if (verbose()) fprintf(stderr, "[snapshot] restored %s: %zu KB mapped, %zu objects made\n", path.c_str(), mapped_n / 1024, at_start.size());
  return true;
}

bool pdump_restore(const PdumpKey& key) {
  if (restore_heap(key)) return true;
  note_to_save();
  return false;
}

}  // namespace el
