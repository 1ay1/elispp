// host/frame.hpp — frame objects.
//
// Frames belong to the host (maya / mayag). The engine provides the object
// type, Lisp-visible parameters and per-frame face table, plus a batch
// terminal frame "F1" so batch Lisp sees what `emacs --batch` shows. A host
// creates its own frames with make_frame() and returns them from
// Host::selected_frame() / frame_list().
#pragma once
#include "core/types.hpp"
#include "gc/heap.hpp"

namespace el {

struct FrameObj final : NativeObj {
  Value name = Qnil;
  Value params = Qnil;          // alist
  Value faces = Qnil;           // hash-table eq: face -> lface vector
  Value selected_window = Qnil;
  Value root_window = Qnil;
  Value minibuffer_window = Qnil;
  Value kind = Qt;              // what `framep' returns: t (tty), x, pgtk, ...
  Value terminal = Qnil;        // terminal object (nil: the initial terminal)
  bool live = true;
  // Columns of the frame the host's own chrome takes beside the windows (a
  // side panel, like treemacs in GNU): ordinary windows share the rest, the
  // minibuffer still spans the frame.
  int64_t host_inset_cols = 0;
  // Of those, the columns left of the windows: the root window starts there,
  // so frame columns are the host window's (a centred child frame centres).
  int64_t host_inset_left = 0;
  void* host_data = nullptr;    // owned by the host
  void trace(Tracer& t) override {
    t.mark(name);
    t.mark(terminal);
    t.mark(params);
    t.mark(faces);
    t.mark(selected_window);
    t.mark(root_window);
    t.mark(minibuffer_window);
    t.mark(kind);
  }
};

template <> struct TypeTraits<FrameObj> {
  static bool test(Value v) { return pvecp(v, PVec::Frame); }
  static Value predicate() { return Q<"framep">; }
  static FrameObj* unbox(Value v) { return native_of<FrameObj>(v); }
  static constexpr bool is_fixnum = false;
};

Value make_frame(Value name, Value kind);
Value batch_frame();
// FRAME may be nil (selected frame); signals unless it is a live frame.
FrameObj* live_frame(Value frame);
Value frame_value_or_selected(Value frame);
std::string frame_print_desc(Value f);

}  // namespace el
