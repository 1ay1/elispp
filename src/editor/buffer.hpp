// editor/buffer.hpp — buffer and marker objects.
#pragma once
#include <algorithm>
#include <cwchar>
#include <string>
#include <unordered_map>
#include <vector>
#include "core/types.hpp"
#include "editor/textprop.hpp"
#include "gc/heap.hpp"

namespace el {

struct MarkerObj;
struct OverlayObj;

struct BufferObj final : NativeObj {
  BufferObj() : text(own_text), props(own_props) {}
  // Indirect buffer: shares BASE's text and text properties.
  explicit BufferObj(BufferObj* base_)
      : text(base_->text), props(base_->props), base(base_), basev(base_->self) {}
  Value name = Qnil;
  std::u32string own_text;
  PropList own_props;
  std::u32string& text;
  PropList& props;                 // text properties, 0-based
  BufferObj* base = nullptr;       // base buffer if indirect
  Value basev = Qnil;
  std::vector<BufferObj*> indirects;   // live indirect buffers of this (base) buffer
  Value last_name = Qnil;
  bool inhibit_hooks = false;
  int64_t pt = 1, begv = 1, zv = 1;   // 1-based char positions; zv = end of accessible region
  Value locals = Qnil;                // alist (SYM . VAL)
  // An index over `locals' (symbol -> its cell), valid while locals_head
  // is `locals' and locals_gen is unchanged; buffer.cpp bumps locals_gen
  // on every structural change it makes below the head.
  mutable std::unordered_map<const void*, Value> locals_index;
  mutable Value locals_head = Qunbound;
  mutable uint64_t locals_index_gen = ~uint64_t(0);
  uint64_t locals_gen = 0;
  Value self = Qnil;
  Value syntax_table = Qnil;
  Value case_table = Qnil;
  Value category_table = Qnil;
  Value keymap = Qnil;                // use-local-map
  Value mark = Qnil;                  // the mark marker, created on first use
  Value locals_case_table() const { return case_table; }
  bool live = true;
  bool modified = false;
  bool multibyte = true;
  bool watched = false;   // host display wants change events for this buffer
  int64_t modiff = 1, chars_modiff = 1, save_modiff = 1, autosave_modiff = 0;
  // fileio.c modtime: nsec -2 unknown, -1 nonexistent; size -1: unchecked.
  int64_t visited_modtime_sec = 0, visited_modtime_nsec = -2, visited_modtime_size = -1;
  std::vector<MarkerObj*> markers;
  std::vector<Value> overlays;     // OverlayObj values (kept alive by the buffer)
  // Tree-sitter (libs/treesit.cpp): parsers of this (base) buffer, and the
  // linecol caches of buffer.h (bytepos 0 = not tracking line/column).
  Value ts_parser_list = Qnil;
  struct TsLinecol { int64_t bytepos = 0, line = 0, col = 0; };
  TsLinecol ts_linecol_begv, ts_linecol_point, ts_linecol_zv;
  // charpos <-> internal-bytepos anchor, kept on the base buffer (text is
  // shared) and valid while byte_cache_gen == text_gen; every text change
  // bumps text_gen (libs/treesit.hpp treesit_text_changed).
  int64_t byte_cache_char = 1, byte_cache_byte = 1, byte_cache_gen = -1, text_gen = 0;
  // ... and the end's byte position, which every parse asks for
  int64_t end_byte = 1, end_byte_gen = -1;
  // the same for line numbers: `line_cache_pos' is on line `line_cache_line'
  int64_t line_cache_pos = 1, line_cache_line = 1, line_cache_gen = -1;
  // Unique per buffer object (never reused), for caches keyed on a buffer.
  uint64_t serial = ++serial_counter();
  static uint64_t& serial_counter() { static uint64_t n = 0; return n; }
  int64_t z() const { return int64_t(text.size()) + 1; }
  ~BufferObj() override;
  void trace(Tracer& t) override {
    t.mark(name);
    t.mark(ts_parser_list);
    t.mark(basev);
    t.mark(last_name);
    t.mark(locals);
    t.mark(syntax_table);
    t.mark(case_table);
    t.mark(category_table);
    t.mark(keymap);
    t.mark(mark);
    props.trace(t);
    t.mark_range(overlays.data(), overlays.size());
  }
};

struct OverlayObj final : NativeObj {
  BufferObj* buf = nullptr;
  Value bufv = Qnil;
  int64_t start = 0, end = 0;      // 1-based
  Value plist = Qnil;
  bool front_advance = false, rear_advance = false;
  void trace(Tracer& t) override {
    t.mark(bufv);
    t.mark(plist);
  }
};

// Remove M from a buffer's marker list. Markers are mostly unlinked in
// LIFO order (save-excursion's point marker, temporaries), so search from
// the back: O(1) in practice where std::erase scanned thousands of entries.
struct MarkerObj;
inline void unlink_marker(std::vector<MarkerObj*>& v, MarkerObj* m) {
  for (size_t i = v.size(); i-- > 0;)
    if (v[i] == m) { v.erase(v.begin() + ptrdiff_t(i)); return; }
}

struct MarkerObj final : NativeObj {
  BufferObj* buf = nullptr;
  Value bufv = Qnil;
  Value self = Qnil;      // weak back-reference to the Lisp object (not traced)
  int64_t pos = 0;
  bool insertion_type = false;
  bool dying = false;     // being swept: the collector unlinks dying markers in bulk
  ~MarkerObj() override {
    if (buf) unlink_marker(buf->markers, this);
  }
  void trace(Tracer& t) override { t.mark(bufv); }
};

template <> struct TypeTraits<BufferObj> {
  static bool test(Value v) { return pvecp(v, PVec::Buffer); }
  static Value predicate() { return Q<"bufferp">; }
  static BufferObj* unbox(Value v) { return native_of<BufferObj>(v); }
  static constexpr bool is_fixnum = false;
};
template <> struct TypeTraits<MarkerObj> {
  static bool test(Value v) { return pvecp(v, PVec::Marker); }
  static Value predicate() { return Q<"markerp">; }
  static MarkerObj* unbox(Value v) { return native_of<MarkerObj>(v); }
  static constexpr bool is_fixnum = false;
};
template <> struct TypeTraits<OverlayObj> {
  static bool test(Value v) { return pvecp(v, PVec::Overlay); }
  static Value predicate() { return Q<"overlayp">; }
  static OverlayObj* unbox(Value v) { return native_of<OverlayObj>(v); }
  static constexpr bool is_fixnum = false;
};

// Overlay maintenance on text edits (editor/overlay.cpp).
void overlays_adjust_insert(BufferObj* b, int64_t pos, int64_t n, bool before_markers);
void overlays_adjust_delete(BufferObj* b, int64_t from, int64_t to);
void overlays_detach_all(BufferObj* b);
// Inserting a string, with properties: used by every insertion primitive.
void insert_string_props(BufferObj* b, Value s, int64_t at1, bool inherit = false);

BufferObj* current_buffer();
Value current_buffer_value();
// Wrap a new MarkerObj in its Lisp object (sets the back-reference).
Value marker_object(MarkerObj* m);
// Accepts an integer or marker; signals otherwise.
int64_t position_arg(Value v);

// The first newline at a position in [P, LIMIT), or LIMIT; the last one in
// [LIMIT, P), or LIMIT - 1. In blocks: a line may be a megabyte.
inline int64_t next_newline(const BufferObj* b, int64_t p, int64_t limit) {
  const char32_t* t = b->text.data() - 1;   // t[p]: the character at P
  if (p >= limit) return limit;
  if constexpr (sizeof(wchar_t) == sizeof(char32_t)) {
    const void* at = std::wmemchr(reinterpret_cast<const wchar_t*>(t + p), L'\n', size_t(limit - p));
    return at ? static_cast<const char32_t*>(at) - t : limit;
  } else {
    return std::find(t + p, t + limit, U'\n') - t;
  }
}
inline int64_t prev_newline(const BufferObj* b, int64_t p, int64_t limit) {
  const char32_t* t = b->text.data() - 1;
  constexpr int64_t kBlock = 64;
  while (p - limit >= kBlock) {
    uint32_t hit = 0;
    for (int64_t i = p - kBlock; i < p; ++i) hit |= uint32_t(t[i] == U'\n');
    if (hit) break;
    p -= kBlock;
  }
  while (p > limit && t[p - 1] != U'\n') --p;
  return p - 1;
}

}  // namespace el
