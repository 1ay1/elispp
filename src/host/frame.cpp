// host/frame.cpp — frame objects, parameters, and the batch terminal frame.
#include "host/frame.hpp"
#include <cmath>
#include <cstdio>
#include "elispp/elispp.hpp"
#include "host/window.hpp"
#include "prims/defun.hpp"
#include "dump/dump.hpp"

namespace el {

static Value all_frames = Qnil;     // list of every frame created (live and dead)
static Value the_batch_frame = Qnil;
static int64_t frame_counter = 0;

Value make_frame(Value name, Value kind) {
  auto* f = new FrameObj;
  ++frame_counter;
  f->name = nilp(name) ? make_string_auto("F" + std::to_string(frame_counter)) : name;
  f->kind = kind;
  f->faces = funcall_lisp(Q<"make-hash-table">, {Qktest, Qeq});
  Value v = make_native(PVec::Frame, f);
  all_frames = cons(v, all_frames);
  return v;
}

Value batch_frame() {
  if (nilp(the_batch_frame)) {
    the_batch_frame = make_frame(make_string_auto("F1"), Qt);
    FrameObj* f = native_of<FrameObj>(the_batch_frame);
    // Parameters the C core gives the initial terminal frame. Lisp startup
    // (frame-set-background-mode, tty-set-up-initial-frame-faces) adds
    // background-mode, display-type, etc. later, exactly as in Emacs.
    auto p = [](const char* k, Value v) { return cons(intern(k), v); };
    f->params = list({p("no-accept-focus", Qnil), p("visibility", Qt), p("tab-bar-lines", make_fixnum(0)),
                      p("menu-bar-lines", make_fixnum(1)), p("buried-buffer-list", Qnil),
                      p("unsplittable", Qnil), p("modeline", Qt), p("width", make_fixnum(80)),
                      p("height", make_fixnum(25)), p("name", make_string_auto("F1")),
                      p("font", make_string_auto("tty")), p("background-color", make_string_auto("unspecified-bg")),
                      p("foreground-color", make_string_auto("unspecified-fg")), p("minibuffer", Qt)});
    // The initial terminal frame: 80x25 with a minibuffer window, like `emacs --batch'.
    Value scratch = funcall_lisp(Q<"get-buffer-create">, {make_string_auto("*scratch*")});
    init_frame_windows(the_batch_frame, 80, 25, scratch);
  }
  return the_batch_frame;
}

Value frame_value_or_selected(Value frame) {
  if (nilp(frame)) {
    Value f = elispp::host().selected_frame();
    return nilp(f) ? batch_frame() : f;
  }
  return frame;
}

FrameObj* live_frame(Value frame) {
  Value f = frame_value_or_selected(frame);
  if (!pvecp(f, PVec::Frame) || !native_of<FrameObj>(f)->live) wrong_type(Q<"frame-live-p">, frame);
  return native_of<FrameObj>(f);
}

std::string frame_print_desc(Value v) {
  FrameObj* f = native_of<FrameObj>(v);
  char buf[64];
  snprintf(buf, sizeof buf, " %p>", static_cast<void*>(f));
  return std::string(f->live ? "#<frame " : "#<dead frame ") + std::string(xstring(f->name)->sv()) + buf;
}

static Value frame_param(FrameObj* f, Value key) {
  Value e = assq_value(key, f->params);
  return consp(e) ? XCDR(e) : Qnil;
}

EL_INIT_PRIO(init_frames, 120) {
  register_dump_module({"frames",
    [](DumpOut& o) { o.i64(frame_counter); },
    [](DumpIn& in) { frame_counter = in.i64(); }});
  staticpro(&all_frames);
  staticpro(&the_batch_frame);
  defvar_lisp("default-frame-alist", Qnil);
  defvar_lisp("default-minibuffer-frame", Qnil);
  defvar_lisp("frame-title-format", Qnil);
  defvar_lisp("icon-title-format", Qnil);
  defvar_lisp("frame-inhibit-implied-resize", Qnil);
  defvar_lisp("frame-resize-pixelwise", Qnil);
  defvar_lisp("focus-follows-mouse", Qnil);
  defvar_lisp("terminal-frame", Qnil);
  defvar_lisp("window-system-default-frame-alist", Qnil);
  defvar_lisp("delete-frame-functions", Qnil);
  defvar_lisp("after-make-frame-functions", Qnil);
  defvar_lisp("frame-internal-parameters", Qnil);

  DEFUN("framep", (Value f) -> Value {
    if (!pvecp(f, PVec::Frame)) return Qnil;
    return native_of<FrameObj>(f)->kind;
  });
  DEFUN("frame-live-p", (Value f) -> Value {
    if (!pvecp(f, PVec::Frame) || !native_of<FrameObj>(f)->live) return Qnil;
    return native_of<FrameObj>(f)->kind;
  });
  DEFUN("window-system", (Opt<Value> f) -> Value {
    Value k = live_frame(f.value_or(Qnil))->kind;
    return k == Qt ? Qnil : k;
  });
  DEFUN("selected-frame", () -> Value { return frame_value_or_selected(Qnil); });
  DEFUN("frame-list", () -> Value {
    Value h = elispp::host().frame_list();
    if (!nilp(h)) return h;
    // the terminal frame, then its live child frames (oldest first); dead
    // frames are dropped from the registry here (posframe makes and deletes many)
    Value out = Qnil, keep = Qnil;
    for (Value l = all_frames; consp(l); l = XCDR(l)) {
      if (!native_of<FrameObj>(XCAR(l))->live) continue;
      keep = cons(XCAR(l), keep);
      if (!(XCAR(l) == the_batch_frame)) out = cons(XCAR(l), out);
    }
    all_frames = funcall_lisp(Q<"nreverse">, {keep});
    return cons(batch_frame(), out);
  });
  DEFUN("visible-frame-list", () -> Value { return funcall_lisp(Q<"frame-list">, {}); });
  DEFUN("frame-parameters", (Opt<Value> f) -> Value { return funcall_lisp(Q<"copy-alist">, {live_frame(f.value_or(Qnil))->params}); });
  DEFUN("frame-parameter", (Value f, Value key) -> Value {
    FrameObj* fr = live_frame(f);
    if (key == Q<"name">) return fr->name;
    return frame_param(fr, key);
  });
  DEFUN("modify-frame-parameters", (Value f, Value alist) -> Value {
    FrameObj* fr = live_frame(f);
    Value frame = frame_value_or_selected(f);
    // frame.c x_set_frame_parameters: a size is cells, or (text-pixels . N)
    // (fit-frame-to-buffer, posframe); a frame char is one pixel here
    auto size_of = [](Value v) -> int64_t {
      if (fixnump(v)) return xfixnum(v);
      if (consp(v) && XCAR(v) == Q<"text-pixels"> && numberp(XCDR(v)))
        return fixnump(XCDR(v)) ? xfixnum(XCDR(v)) : static_cast<int64_t>(std::ceil(xfloat(XCDR(v))));
      return -1;
    };
    int64_t width = -1, height = -1;
    bool moved = false;
    for (Value l = alist; consp(l); l = XCDR(l)) {
      Value e = XCAR(l);
      if (!consp(e)) continue;
      Value key = XCAR(e), v = XCDR(e);
      if (key == Q<"width">) { if ((width = size_of(v)) >= 0) v = make_fixnum(width); }
      else if (key == Q<"height">) { if ((height = size_of(v)) >= 0) v = make_fixnum(height); }
      else if (key == Q<"left"> || key == Q<"top">) moved = true;
      Value cell = assq_value(key, fr->params);
      if (consp(cell)) xcons(cell)->cdr = v;
      else fr->params = funcall_lisp(Q<"nconc">, {fr->params, list1(cons(key, v))});
      if (key == Q<"name"> && stringp(v)) fr->name = v;
    }
    // a child frame's size is Lisp's (posframe, corfu); the main frame's is
    // the host's window, which sends its own size
    const bool child = !nilp(frame_param(fr, Q<"parent-frame">));
    if (child && (width >= 0 || height >= 0) && pvecp(fr->root_window, PVec::Window)) {
      auto cur = [&](Value k, int64_t d) { Value c = assq_value(k, fr->params); return consp(c) && fixnump(XCDR(c)) ? xfixnum(XCDR(c)) : d; };
      funcall_lisp(Q<"set-frame-size">, {frame, make_fixnum(std::max<int64_t>(1, width >= 0 ? width : cur(Q<"width">, 80))),
                                          make_fixnum(std::max<int64_t>(1, height >= 0 ? height : cur(Q<"height">, 25)))});
    } else if (moved) {
      elispp::host().window_changed(frame);
    }
    return Qnil;
  });
  DEFUN("frame--face-hash-table", (Opt<Value> f) -> Value { return live_frame(f.value_or(Qnil))->faces; });
  DEFUN("frame-visible-p", (Value f) -> Value {
    FrameObj* x = live_frame(f);
    Value e = assq_value(Q<"visibility">, x->params);
    return !consp(e) ? Qt : nilp(XCDR(e)) ? Qnil : XCDR(e) == Q<"icon"> ? Q<"icon"> : Qt;
  });
  DEFUN("frame-focus", (Opt<Value> f) -> Value { return Qnil; });
  DEFUN("redirect-frame-focus", (Value f, Opt<Value> focus) -> Value { return Qnil; });
  DEFUN("select-frame", (Value f, Opt<Value> norecord) -> Value { live_frame(f); return f; });
  DEFUN("frame-native-width", (Opt<Value> f) -> Value { return frame_param(live_frame(f.value_or(Qnil)), Q<"width">); });
  DEFUN("frame-native-height", (Opt<Value> f) -> Value { return frame_param(live_frame(f.value_or(Qnil)), Q<"height">); });
  DEFUN("frame-text-cols", (Opt<Value> f) -> Value { return frame_param(live_frame(f.value_or(Qnil)), Q<"width">); });
  DEFUN("frame-text-lines", (Opt<Value> f) -> Value { return frame_param(live_frame(f.value_or(Qnil)), Q<"height">); });
  DEFUN("frame-char-width", (Opt<Value> f) -> int64_t { return 1; });
  DEFUN("frame-char-height", (Opt<Value> f) -> int64_t { return 1; });
  DEFUN("frame-pixel-width-placeholder", () -> Value { return Qnil; });
  DEFUN("frame-parent", (Opt<Value> f) -> Value {
    Value p = frame_param(live_frame(f.value_or(Qnil)), Q<"parent-frame">);
    return pvecp(p, PVec::Frame) && native_of<FrameObj>(p)->live ? p : Qnil;
  });
  DEFUN("frame-ancestor-p", (Value a, Value d) -> Value {
    live_frame(a);
    for (Value p = frame_param(live_frame(d), Q<"parent-frame">); pvecp(p, PVec::Frame) && native_of<FrameObj>(p)->live;
         p = frame_param(native_of<FrameObj>(p), Q<"parent-frame">))
      if (p == a) return Qt;
    return Qnil;
  });
  DEFUN("tty-type", (Opt<Value> t) -> Value { return Qnil; });
  DEFUN("tty-top-frame", (Opt<Value> t) -> Value { return frame_value_or_selected(Qnil); });
  DEFUN("controlling-tty-p", (Opt<Value> t) -> bool { return false; });
  DEFUN("suspend-tty", (Opt<Value> t) -> Value { return Qnil; });
  DEFUN("resume-tty", (Opt<Value> t) -> Value { return Qnil; });
  DEFUN("tty-display-color-p", (Opt<Value> t) -> bool { return false; });
  DEFUN("tty-display-color-cells", (Opt<Value> t) -> int64_t { return 0; });
  DEFUN("tty-suppress-bold-inverse-default-colors", (Value v) -> Value { return Qnil; });
  DEFUN("tty-color-alist-placeholder", () -> Value { return Qnil; });
  DEFUN("display-color-cells-placeholder", () -> Value { return Qnil; });
}

}  // namespace el
