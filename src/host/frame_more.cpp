// host/frame_more.cpp — the rest of the frame/window primitives Lisp expects.
//
// Geometry answers come from the window tree in character cells. Anything
// genuinely visual (scrolling by screen lines, mouse position, raising) is
// delegated to the Host where it has meaning, with batch-mode defaults.
#include "editor/buffer.hpp"
#include "elispp/elispp.hpp"
#include "host/frame.hpp"
#include "host/window.hpp"
#include "prims/defun.hpp"

namespace el {

static FrameObj* fr(Value f) { return live_frame(f); }
static int64_t frame_param_int(Value f, const char* key, int64_t dflt) {
  Value e = assq_value(intern(key), fr(f)->params);
  return consp(e) && fixnump(XCDR(e)) ? xfixnum(XCDR(e)) : dflt;
}

static int64_t frame_cols(Value f) { return frame_param_int(f, "width", 80); }
static int64_t frame_lines(Value f) { return frame_param_int(f, "height", 25); }

static void set_frame_size(Value f, int64_t cols, int64_t lines) {
  Value frame = frame_value_or_selected(f);
  FrameObj* x = fr(frame);
  auto setp = [&](const char* k, int64_t v) {
    Value e = assq_value(intern(k), x->params);
    if (consp(e)) xcons(e)->cdr = make_fixnum(v);
    else x->params = cons(cons(intern(k), make_fixnum(v)), x->params);
  };
  setp("width", cols);
  setp("height", lines);
  resize_frame_windows(frame, cols, lines);
}

// Scroll by N screen lines in the text model (a display host may redefine).
static void scroll_lines(int64_t n) {
  Value w = funcall_lisp(Q<"selected-window">, {});
  BufferObj* b = current_buffer();
  Value start = funcall_lisp(Q<"window-start">, {w});
  int64_t p = xfixnum(start);
  if (n > 0) {
    for (int64_t k = 0; k < n; ++k) {
      while (p < b->zv && b->text[size_t(p - 1)] != U'\n') ++p;
      if (p >= b->zv) { if (k == 0) xsignal0(Q<"end-of-buffer">); break; }
      ++p;
    }
  } else {
    for (int64_t k = 0; k < -n; ++k) {
      if (p <= b->begv) { if (k == 0) xsignal0(Q<"beginning-of-buffer">); break; }
      --p;
      while (p > b->begv && b->text[size_t(p - 2)] != U'\n') --p;
    }
  }
  funcall_lisp(Q<"set-window-start">, {w, make_fixnum(p)});
  if (b->pt < p) b->pt = p;
}

EL_INIT_PRIO(init_frame_more, 126) {
  DEFUN("window-list", (Opt<Value> frame, Opt<Value> minibuf, Opt<Value> window) -> Value {
    Value start = window ? *window : funcall_lisp(Q<"frame-first-window">, {frame.value_or(Qnil)});
    return funcall_lisp(Q<"window-list-1">, {start, minibuf.value_or(Qnil), frame.value_or(Qnil)});
  });
  DEFUN("last-nonminibuffer-frame", () -> Value { return frame_value_or_selected(Qnil); });
  DEFUN("frame-total-cols", (Opt<Value> f) -> int64_t { return frame_cols(frame_value_or_selected(f.value_or(Qnil))); });
  DEFUN("frame-total-lines", (Opt<Value> f) -> int64_t { return frame_lines(frame_value_or_selected(f.value_or(Qnil))); });
  DEFUN("frame-text-width", (Opt<Value> f) -> int64_t { return frame_cols(frame_value_or_selected(f.value_or(Qnil))); });
  DEFUN("frame-text-height", (Opt<Value> f) -> int64_t { return frame_lines(frame_value_or_selected(f.value_or(Qnil))) - 1; });
  for (const char* n : {"frame-right-divider-width", "frame-bottom-divider-width", "frame-scroll-bar-width",
                        "frame-scroll-bar-height", "frame-fringe-width", "frame-internal-border-width",
                        "frame-child-frame-border-width", "tool-bar-height", "tab-bar-height", "tool-bar-pixel-width"})
    register_subr(n, +[](Value*, int64_t) -> Value { return make_fixnum(0); }, 0, 2);
  DEFUN("frame-scale-factor", (Opt<Value> f) -> double { return 1.0; });
  DEFUN("frame-position", (Opt<Value> f) -> Value { return cons(make_fixnum(0), make_fixnum(0)); });
  DEFUN("frame-id", (Opt<Value> f) -> int64_t { return 1; });
  DEFUN("frame-root-frame", (Opt<Value> f) -> Value { return frame_value_or_selected(f.value_or(Qnil)); });
  DEFUN("frame-pointer-visible-p", (Opt<Value> f) -> bool { return true; });
  DEFUN("frame-font-cache", (Opt<Value> f) -> Value { return Qnil; });
  DEFUN("frame-after-make-frame", (Value f, Value made) -> Value { return Qnil; });
  DEFUN("frame--set-was-invisible", (Value f, Value was) -> Value { return Qnil; });
  DEFUN("frame--z-order-lessp", (Value a, Value b) -> bool { return false; });
  DEFUN("frame-window-state-change", (Opt<Value> f) -> Value { return Qnil; });
  DEFUN("set-frame-window-state-change", (Opt<Value> f, Opt<Value> arg) -> Value { return Qnil; });
  DEFUN("set-frame-size", (Value f, Int64 w, Int64 h, Opt<Value> px) -> Value { set_frame_size(f, w, h); return Qnil; });
  DEFUN("set-frame-width", (Value f, Int64 w, Opt<Value> pretend, Opt<Value> px) -> Value {
    set_frame_size(f, w, frame_lines(frame_value_or_selected(f)));
    return Qnil;
  });
  DEFUN("set-frame-height", (Value f, Int64 h, Opt<Value> pretend, Opt<Value> px) -> Value {
    set_frame_size(f, frame_cols(frame_value_or_selected(f)), h);
    return Qnil;
  });
  DEFUN("set-frame-position", (Value f, Value x, Value y) -> bool { return true; });
  DEFUN("set-frame-size-and-position-pixelwise", (Value f, Value w, Value h, Value x, Value y, Opt<Value> grav) -> Value { return Qnil; });
  DEFUN("make-frame-visible", (Opt<Value> f) -> Value { return frame_value_or_selected(f.value_or(Qnil)); });
  DEFUN("make-frame-invisible", (Opt<Value> f, Opt<Value> force) -> Value { return Qnil; });
  DEFUN("iconify-frame", (Opt<Value> f) -> Value { return Qnil; });
  DEFUN("raise-frame", (Opt<Value> f) -> Value { return Qnil; });
  DEFUN("lower-frame", (Opt<Value> f) -> Value { return Qnil; });
  DEFUN("redraw-frame", (Opt<Value> f) -> Value { elispp::host().redisplay(true); return Qnil; });
  DEFUN("redraw-display", () -> Value { elispp::host().redisplay(true); return Qnil; });
  DEFUN("delete-frame", (Opt<Value> f, Opt<Value> force) -> Value {
    Value frame = frame_value_or_selected(f.value_or(Qnil));
    if (frame == batch_frame()) error("Attempt to delete the sole visible or iconified frame");
    native_of<FrameObj>(frame)->live = false;
    return Qnil;
  });
  DEFUN("mouse-position", () -> Value { return cons(frame_value_or_selected(Qnil), cons(Qnil, Qnil)); });
  DEFUN("mouse-pixel-position", () -> Value { return cons(frame_value_or_selected(Qnil), cons(Qnil, Qnil)); });
  DEFUN("mouse-position-in-root-frame", () -> Value { return Qnil; });
  DEFUN("minibuffer-selected-window", () -> Value { return Qnil; });
  DEFUN("other-window-for-scrolling", () -> Value {
    Value w = funcall_lisp(Q<"next-window">, {});
    if (w == funcall_lisp(Q<"selected-window">, {})) error("There is no other window");
    return w;
  });
  DEFUN("other-buffer", (Opt<Value> buffer, Opt<Value> visible_ok, Opt<Value> frame) -> Value {
    Value cur = buffer.value_or(current_buffer_value());
    Value fr = funcall_lisp(Q<"window-normalize-frame">, {frame.value_or(Qnil)});
    Value pred = funcall_lisp(Q<"frame-parameter">, {fr, Q<"buffer-predicate">});
    Value notsogood = Qnil;
    GcRoot k1(pred), k2(notsogood);
    for (Value l = funcall_lisp(Q<"buffer-list">, {fr}); consp(l); l = XCDR(l)) {
      Value b = XCAR(l);
      // buffer.c candidate_buffer: live, not BUFFER, not hidden.
      if (b == cur) continue;
      Value name = funcall_lisp(Q<"buffer-name">, {b});
      if (!stringp(name) || (xstring(name)->nbytes() && xstring(name)->data[0] == ' ')) continue;
      if (!nilp(pred) && nilp(funcall_lisp(pred, {b}))) continue;
      if ((visible_ok && !nilp(*visible_ok)) || nilp(funcall_lisp(Q<"get-buffer-window">, {b, Q<"visible">})))
        return b;
      if (nilp(notsogood)) notsogood = b;
    }
    if (!nilp(notsogood)) return notsogood;
    return funcall_lisp(Q<"get-scratch-buffer-create">, {});
  });
  // window.c window_discard_buffer_from_window.
  DEFUN("window-discard-buffer-from-window", (Value buffer, Value window, Opt<Value> all) -> Value {
    if (nilp(funcall_lisp(Q<"buffer-live-p">, {buffer}))) error("Not a live buffer");
    if (nilp(funcall_lisp(Q<"window-live-p">, {window}))) error("Not a live window");
    Value prev = funcall_lisp(Q<"window-prev-buffers">, {window});
    Value out = Qnil;
    for (Value l = prev; consp(l); l = XCDR(l))
      if (!(car(XCAR(l)) == buffer)) out = cons(XCAR(l), out);
    funcall_lisp(Q<"set-window-prev-buffers">, {window, nreverse_list(out)});
    out = Qnil;
    for (Value l = funcall_lisp(Q<"window-next-buffers">, {window}); consp(l); l = XCDR(l))
      if (!(XCAR(l) == buffer)) out = cons(XCAR(l), out);
    funcall_lisp(Q<"set-window-next-buffers">, {window, nreverse_list(out)});
    if (all && !nilp(*all)) {
      auto mentions = [&](Value qr) {
        if (funcall_lisp(Q<"nth">, {make_fixnum(3), qr}) == buffer) return true;
        Value q = consp(qr) && consp(XCDR(qr)) ? XCAR(XCDR(qr)) : Qnil;
        return consp(q) && XCAR(q) == buffer;
      };
      Value qrp = funcall_lisp(Q<"window-parameter">, {window, Q<"quit-restore-prev">});
      if (mentions(qrp)) funcall_lisp(Q<"set-window-parameter">, {window, Q<"quit-restore-prev">, Qnil});
      Value qr = funcall_lisp(Q<"window-parameter">, {window, Q<"quit-restore">});
      if (mentions(qr)) {
        funcall_lisp(Q<"set-window-parameter">,
                     {window, Q<"quit-restore">, funcall_lisp(Q<"window-parameter">, {window, Q<"quit-restore-prev">})});
        funcall_lisp(Q<"set-window-parameter">, {window, Q<"quit-restore-prev">, Qnil});
      }
    }
    return Qnil;
  });
  DEFUN("window-cursor-type", (Opt<Value> w) -> Value { return Qt; });
  DEFUN("set-window-cursor-type", (Value w, Value type) -> Value { return type; });
  DEFUN("window-cursor-info", (Opt<Value> w) -> Value { return Qnil; });
  DEFUN("scroll-up", (Opt<Value> n) -> Value {
    Value w = funcall_lisp(Q<"selected-window">, {});
    int64_t lines = n && fixnump(*n) ? xfixnum(*n) : xfixnum(funcall_lisp(Q<"window-body-height">, {w})) - 2;
    if (n && *n == Q<"-">) lines = -(xfixnum(funcall_lisp(Q<"window-body-height">, {w})) - 2);
    scroll_lines(lines);
    return Qnil;
  });
  DEFUN("scroll-down", (Opt<Value> n) -> Value {
    Value w = funcall_lisp(Q<"selected-window">, {});
    int64_t lines = n && fixnump(*n) ? xfixnum(*n) : xfixnum(funcall_lisp(Q<"window-body-height">, {w})) - 2;
    scroll_lines(-lines);
    return Qnil;
  });
  DEFUN("scroll-left", (Opt<Value> n, Opt<Value> set_min) -> int64_t {
    Value w = funcall_lisp(Q<"selected-window">, {});
    int64_t k = n && fixnump(*n) ? xfixnum(*n) : xfixnum(funcall_lisp(Q<"window-body-width">, {w})) - 2;
    return xfixnum(funcall_lisp(Q<"set-window-hscroll">, {w, make_fixnum(xfixnum(funcall_lisp(Q<"window-hscroll">, {w})) + k)}));
  });
  DEFUN("scroll-right", (Opt<Value> n, Opt<Value> set_min) -> int64_t {
    Value w = funcall_lisp(Q<"selected-window">, {});
    int64_t k = n && fixnump(*n) ? xfixnum(*n) : xfixnum(funcall_lisp(Q<"window-body-width">, {w})) - 2;
    return xfixnum(funcall_lisp(Q<"set-window-hscroll">, {w, make_fixnum(xfixnum(funcall_lisp(Q<"window-hscroll">, {w})) - k)}));
  });
  DEFUN("move-to-window-line", (Value arg) -> int64_t {
    Value w = funcall_lisp(Q<"selected-window">, {});
    int64_t lines = xfixnum(funcall_lisp(Q<"window-body-height">, {w}));
    int64_t target = nilp(arg) ? lines / 2 : fixnump(arg) ? xfixnum(arg) : 0;
    if (target < 0) target += lines;
    funcall_lisp(Q<"goto-char">, {funcall_lisp(Q<"window-start">, {w})});
    Value left = funcall_lisp(Q<"forward-line">, {make_fixnum(target)});
    return target - xfixnum(left);
  });
  DEFUN("posn-at-point", (Opt<Value> pos, Opt<Value> w) -> Value { return Qnil; });
  DEFUN("posn-at-x-y", (Value x, Value y, Opt<Value> f, Opt<Value> whole) -> Value { return Qnil; });
  DEFUN("move-point-visually", (Value dir) -> Value { return funcall_lisp(Q<"forward-char">, {dir}); });
  DEFUN("resize-mini-window-internal", (Value w) -> Value { return Qnil; });
  DEFUN("internal--track-mouse", (Value body) -> Value { return funcall_lisp(body, {}); });
  DEFUN("tty-frame-list-z-order", (Opt<Value> t) -> Value { return funcall_lisp(Q<"frame-list">, {}); });
  DEFUN("tty-frame-geometry", (Opt<Value> f) -> Value { return Qnil; });
  DEFUN("tty-frame-edges", (Opt<Value> f, Opt<Value> type) -> Value { return Qnil; });
  DEFUN("tty-frame-at", (Value x, Value y) -> Value { return frame_value_or_selected(Qnil); });
  DEFUN("tty-frame-restack", (Value a, Value b, Opt<Value> above) -> Value { return Qnil; });
  DEFUN("tty-no-underline", (Opt<Value> t) -> Value { return Qnil; });
  DEFUN("tool-bar-get-system-style", () -> Value { return Qnil; });
  DEFUN("run-window-scroll-functions", (Opt<Value> w) -> Value {
    Value win = w ? *w : funcall_lisp(Q<"selected-window">, {});
    funcall_lisp(Q<"run-hook-with-args">, {Q<"window-scroll-functions">, win, funcall_lisp(Q<"window-start">, {win})});
    return Qnil;
  });
  DEFUN("run-window-configuration-change-hook", (Opt<Value> f) -> Value {
    funcall_lisp(Q<"run-hooks">, {Q<"window-configuration-change-hook">});
    return Qnil;
  });
  DEFUN("get-buffer-window", (Opt<Value> buffer, Opt<Value> all_frames) -> Value {
    Value b = buffer ? funcall_lisp(Q<"get-buffer">, {*buffer}) : current_buffer_value();
    if (nilp(b)) return Qnil;
    // Selected window first, then the cyclic order, like window_loop.
    Value sel = funcall_lisp(Q<"selected-window">, {});
    if (funcall_lisp(Q<"window-buffer">, {sel}) == b) return sel;
    for (Value l = funcall_lisp(Q<"window-list-1">, {sel, Qt}); consp(l); l = XCDR(l))
      if (funcall_lisp(Q<"window-buffer">, {XCAR(l)}) == b) return XCAR(l);
    return Qnil;
  });
  DEFUN("next-frame", (Opt<Value> f, Opt<Value> mini) -> Value { return frame_value_or_selected(f.value_or(Qnil)); });
  DEFUN("previous-frame", (Opt<Value> f, Opt<Value> mini) -> Value { return frame_value_or_selected(f.value_or(Qnil)); });
  DEFUN("old-selected-frame", () -> Value { return frame_value_or_selected(Qnil); });
  DEFUN("handle-switch-frame", (Value ev) -> Value { return Qnil; });
  DEFUN("reconsider-frame-fonts", (Value f) -> Value { return Qnil; });
  DEFUN("make-terminal-frame", (Value params) -> Value { error("Unknown terminal type"); });
  DEFUN("combine-windows", (Value a, Value b) -> Value { return Qnil; });
  DEFUN("uncombine-window", (Value w) -> Value { return Qnil; });
}

}  // namespace el
