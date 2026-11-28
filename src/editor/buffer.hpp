// editor/buffer.hpp — buffer and marker objects.
#pragma once
#include <string>
#include <vector>
#include "core/types.hpp"
#include "gc/heap.hpp"

namespace el {

struct MarkerObj;

struct BufferObj final : NativeObj {
  Value name = Qnil;
  std::u32string text;
  int64_t pt = 1, begv = 1, zv = 1;   // 1-based char positions; zv = end of accessible region
  Value locals = Qnil;                // alist (SYM . VAL)
  Value self = Qnil;
  Value syntax_table = Qnil;
  bool live = true;
  bool modified = false;
  bool multibyte = true;
  bool watched = false;   // host display wants change events for this buffer
  std::vector<MarkerObj*> markers;
  int64_t z() const { return int64_t(text.size()) + 1; }
  ~BufferObj() override;
  void trace(Tracer& t) override {
    t.mark(name);
    t.mark(locals);
    t.mark(syntax_table);
  }
};

struct MarkerObj final : NativeObj {
  BufferObj* buf = nullptr;
  Value bufv = Qnil;
  int64_t pos = 0;
  bool insertion_type = false;
  ~MarkerObj() override {
    if (buf) std::erase(buf->markers, this);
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

BufferObj* current_buffer();
Value current_buffer_value();
// Accepts an integer or marker; signals otherwise.
int64_t position_arg(Value v);

}  // namespace el
