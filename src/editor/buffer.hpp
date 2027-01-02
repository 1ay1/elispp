// editor/buffer.hpp — buffer and marker objects.
#pragma once
#include <algorithm>
#include <cwchar>
#include <string>
#include <unordered_map>
#include <vector>
#include "core/types.hpp"
#include "editor/gap_text.hpp"
#include "editor/textprop.hpp"
#include "gc/heap.hpp"

namespace el {

struct MarkerObj;
struct OverlayObj;

// A buffer's markers, oldest first, and where each of them is: the places in
// one array of their own, so that a change moves ten thousand of them in a few
// microseconds (each marker looked up, a key typed at ten thousand cursors was
// half a second of this alone).
class MarkerList {
 public:
  void add(MarkerObj* m, int64_t pos);      // M is at POS of this buffer now
  void remove(MarkerObj* m);                // M is nowhere (it remembers the place)
  void drop_dying();                        // those the collector is about to free
  void clear();                             // all of them nowhere
  [[nodiscard]] size_t size() const { return who_.size() - gone_; }
  [[nodiscard]] int64_t at(uint32_t slot) const { return at_[slot]; }
  void put(uint32_t slot, int64_t pos) { at_[slot] = pos; }
  // N characters came at AT: the markers after it, and those there that stay behind what is inserted.
  void inserted(int64_t at, int64_t n, bool before_markers);
  // What was in [FROM, TO) went.
  void deleted(int64_t from, int64_t to);
  // F(place) -> place, of each.
  template <class F> void move(F&& f) { for (int64_t& p : at_) if (p > 0) p = f(p); }
  // F(place, marker) -> place, of each.
  template <class F> void move_each(F&& f) { for (size_t i = 0; i < who_.size(); ++i) if (who_[i]) at_[i] = f(at_[i], who_[i]); }
  // F(marker) for each, oldest first.
  template <class F> void each(F&& f) const { for (MarkerObj* m : who_) if (m) f(m); }
  // F(marker, place) for each in [FROM, TO], newest first.
  template <class F> void each_in(int64_t from, int64_t to, F&& f) const {
    for (size_t end = who_.size(); end > 0;) {
      const size_t beg = end > kBlock ? end - kBlock : 0;
      if (any_in(beg, end, from, to))
        for (size_t i = end; i-- > beg;)
          if (who_[i] && at_[i] >= from && at_[i] <= to) f(who_[i], at_[i]);
      end = beg;
    }
  }
  void swap(MarkerList& o) { who_.swap(o.who_); at_.swap(o.at_); std::swap(gone_, o.gone_); }

 private:
  std::vector<MarkerObj*> who_;   // null: one that left (they mostly leave in the order they came, the last first)
  std::vector<int64_t> at_;       // its place; 0 where nobody is, which no change moves
  size_t gone_ = 0;
  static constexpr size_t kBlock = 256;   // looked through one by one only when a place in it asks for it
  [[nodiscard]] bool any_in(size_t beg, size_t end, int64_t from, int64_t to) const;
  void close_up();
};

struct BufferObj final : NativeObj {
  BufferObj() : text(own_text), props(own_props) {}
  // Indirect buffer: shares BASE's text and text properties.
  explicit BufferObj(BufferObj* base_)
      : text(base_->text), props(base_->props), base(base_), basev(base_->self) {}
  Value name = Qnil;
  GapText own_text;
  PropList own_props;
  GapText& text;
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
  MarkerList markers;
  std::vector<Value> overlays;     // OverlayObj values (kept alive by the buffer)
  // The same overlays by where they are (overlay.cpp).  What covers a
  // position, and where the next one begins, is asked at every redisplay;
  // each question looked at every overlay of the buffer.
  struct OverlayIndex {
    uint8_t state = 0;   // 0: to be made; 1: text came or went (the places moved); 2: as the overlays are; 3: in order, max_end to be made
    std::vector<Value> by_start, by_end;
    std::vector<int64_t> max_end;   // the furthest end among by_start[0..i]
  } ovx;
  uint64_t overlay_seq = 0;        // the last overlay's place in OVERLAYS
  // An overlay here has (or had) functions to call when the text under it
  // changes (modification-hooks and the two insert- ones).  Few buffers have
  // any: where none has, a change of the text asks no overlay.
  bool overlay_hooks = false;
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
  uint64_t seq = 0;                // its place among the buffer's overlays, oldest first
  Value plist = Qnil;
  bool front_advance = false, rear_advance = false;
  void trace(Tracer& t) override {
    t.mark(bufv);
    t.mark(plist);
  }
};

struct MarkerObj final : NativeObj {
  BufferObj* buf = nullptr;
  Value bufv = Qnil;
  Value self = Qnil;      // weak back-reference to the Lisp object (not traced)
  int64_t last = 0;       // where it was last, when it is nowhere
  uint32_t slot = 0;      // its place among the buffer's markers
  bool insertion_type = false;
  bool dying = false;     // being swept: the collector unlinks dying markers in bulk
  ~MarkerObj() override {
    if (buf) buf->markers.remove(this);
  }
  void trace(Tracer& t) override { t.mark(bufv); }
  [[nodiscard]] int64_t pos() const { return buf ? buf->markers.at(slot) : last; }
  void set_pos(int64_t p) { if (buf) buf->markers.put(slot, p); else last = p; }
  // To position P of B (BV), from wherever it is.
  void attach(BufferObj* b, Value bv, int64_t p) {
    if (buf == b) { bufv = bv; set_pos(p); return; }
    detach();
    b->markers.add(this, p);
    buf = b; bufv = bv;
  }
  void detach() {
    if (buf) buf->markers.remove(this);
    buf = nullptr; bufv = Qnil;
  }
};

inline void MarkerList::add(MarkerObj* m, int64_t pos) {
  m->slot = uint32_t(who_.size());
  who_.push_back(m);
  at_.push_back(pos);
}
inline void MarkerList::remove(MarkerObj* m) {
  const size_t i = m->slot;
  m->last = at_[i];
  who_[i] = nullptr; at_[i] = 0; ++gone_;
  while (!who_.empty() && !who_.back()) { who_.pop_back(); at_.pop_back(); --gone_; }
  if (gone_ > 64 && gone_ > who_.size() / 2) close_up();
}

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
/// B's overlays were changed from outside overlay.cpp (cloned, swapped, moved one by one): its index is made again.
inline void overlays_touched(BufferObj* b) { b->ovx.state = 0; }
/// The overlays a change of [START, END) concerns (those it is in or beside), oldest first.
std::vector<Value> overlays_touching(BufferObj* b, int64_t start, int64_t end, bool insertion);
// Inserting a string, with properties: used by every insertion primitive.
void insert_string_props(BufferObj* b, Value s, int64_t at1, bool inherit = false);

BufferObj* current_buffer();
Value current_buffer_value();
// Wrap a new MarkerObj in its Lisp object (sets the back-reference).
Value marker_object(MarkerObj* m);
// Accepts an integer or marker; signals otherwise.
int64_t position_arg(Value v);

// The first newline at a position in [P, LIMIT), or LIMIT; the last one in
// [LIMIT, P), or LIMIT - 1. (Position P is index P - 1 of the text.)
inline int64_t next_newline(const BufferObj* b, int64_t p, int64_t limit) {
  return p >= limit ? limit : int64_t(b->text.next_newline(size_t(p - 1), size_t(limit - 1))) + 1;
}
inline int64_t prev_newline(const BufferObj* b, int64_t p, int64_t limit) {
  if (p <= limit) return limit - 1;
  bool found;
  const size_t at = b->text.after_prev_newline(size_t(p - 1), size_t(limit - 1), &found);
  return found ? int64_t(at) : limit - 1;
}

}  // namespace el
