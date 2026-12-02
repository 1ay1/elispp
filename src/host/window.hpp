// host/window.hpp — the window tree (window.c's model), host-renderable.
//
// Windows form a tree per frame: leaves (live windows) show a buffer;
// internal windows are vertical or horizontal combinations of children.
// window.el drives resizing through new-total/new-normal/new-pixel slots
// and window-resize-apply, exactly as in GNU Emacs. Sizes are in character
// cells; a GUI host maps cells to pixels (char unit is 1 here).
#pragma once
#include "core/types.hpp"
#include "gc/heap.hpp"

namespace el {

struct BufferObj;

struct WindowObj final : NativeObj {
  int64_t sequence = 0;
  Value self = Qnil;           // weak back-reference (not traced)
  Value frame = Qnil;
  Value parent = Qnil, prev = Qnil, next = Qnil;
  Value contents = Qnil;       // buffer (live window) or first child (internal)
  bool horizontal = false;     // internal: children side by side
  bool mini = false;
  bool live_ = false;          // was ever a live window
  bool deleted = false;
  bool cursor_off = false;     // internal-show-cursor
  Value start = Qnil, pointm = Qnil, old_pointm = Qnil;   // markers
  int64_t left_col = 0, top_line = 0, total_cols = 0, total_lines = 0;
  Value normal_cols = Qnil, normal_lines = Qnil;          // floats
  Value new_total = Qnil, new_normal = Qnil, new_pixel = Qnil;
  Value combination_limit = Qnil;
  Value dedicated = Qnil, parameters = Qnil;
  Value prev_buffers = Qnil, next_buffers = Qnil;
  Value display_table = Qnil;
  Value left_margin = Qnil, right_margin = Qnil;
  Value fringes = Qnil, scroll_bars = Qnil;
  int64_t hscroll = 0, min_hscroll = 0, vscroll = 0;
  int64_t use_time = 0;
  Value old_buffer = Qnil;
  int64_t old_pixel_width = 0, old_pixel_height = 0;
  void* host_data = nullptr;

  bool is_live() const { return !deleted && pvecp(contents, PVec::Buffer); }
  bool is_internal() const { return !deleted && pvecp(contents, PVec::Window); }
  void trace(Tracer& t) override;
};

template <> struct TypeTraits<WindowObj> {
  static bool test(Value v) { return pvecp(v, PVec::Window); }
  static Value predicate() { return Q<"windowp">; }
  static WindowObj* unbox(Value v) { return native_of<WindowObj>(v); }
  static constexpr bool is_fixnum = false;
};

inline WindowObj* xwin(Value v) { return native_of<WindowObj>(v); }
Value make_window_object();
// Initial window tree for a frame of COLS x LINES (root + minibuffer).
void init_frame_windows(Value frame, int64_t cols, int64_t lines, Value buffer);
void init_child_frame_windows(Value frame, int64_t cols, int64_t lines, Value buffer);
// Resize a frame's windows (the host calls this when its surface changes).
void resize_frame_windows(Value frame, int64_t cols, int64_t lines);
Value selected_window_value();
std::string window_print_desc(Value w);

}  // namespace el
