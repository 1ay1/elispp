// host/window.cpp — window tree primitives (window.c semantics).
#include "host/window.hpp"
#include <algorithm>
#include <cmath>
#include "editor/buffer.hpp"
#include "elispp/elispp.hpp"
#include "host/frame.hpp"
#include "prims/defun.hpp"
#include "dump/dump.hpp"

namespace el {

bool window_config_p(Value c);
static int64_t window_counter = 0;
static Value selected_win = Qnil;
static int64_t use_time_counter = 0;

void WindowObj::trace(Tracer& t) {
  for (Value v : {frame, parent, prev, next, contents, start, pointm, old_pointm, normal_cols, normal_lines,
                  new_total, new_normal, new_pixel, combination_limit, dedicated, parameters, prev_buffers,
                  next_buffers, display_table, left_margin, right_margin, fringes, scroll_bars, old_buffer})
    t.mark(v);
}

Value make_window_object() {
  auto* w = new WindowObj;
  w->sequence = ++window_counter;
  w->normal_cols = make_float(1.0);
  w->normal_lines = make_float(1.0);
  w->left_margin = w->right_margin = Qnil;
  w->fringes = Qnil;
  w->scroll_bars = Qnil;
  Value v = make_native(PVec::Window, w);
  w->self = v;
  return v;
}

std::string window_print_desc(Value v) {
  WindowObj* w = xwin(v);
  std::string s = "#<window " + std::to_string(w->sequence);
  if (w->is_live()) s += " on " + std::string(xstring(native_of<BufferObj>(w->contents)->name)->sv());
  return s + ">";
}

Value selected_window_value() { return selected_win; }

static void notify_host(Value frame) {
  extern void host_window_changed(Value frame);
  host_window_changed(frame);
}

// ------------------------------------------------------------ arguments
static WindowObj* live_window(Value w) {
  if (nilp(w)) w = selected_win;
  if (!pvecp(w, PVec::Window) || !xwin(w)->is_live()) wrong_type(Q<"window-live-p">, w);
  return xwin(w);
}
static WindowObj* valid_window(Value w) {
  if (nilp(w)) w = selected_win;
  if (!pvecp(w, PVec::Window) || xwin(w)->deleted) wrong_type(Q<"window-valid-p">, w);
  return xwin(w);
}
static Value window_or_selected(Value w) { return nilp(w) ? selected_win : w; }

// ------------------------------------------------------------ markers
static Value new_marker(Value buffer, int64_t pos) {
  Value m = funcall_lisp(Q<"make-marker">, {});
  funcall_lisp(Q<"set-marker">, {m, make_fixnum(pos), buffer});
  return m;
}
static int64_t marker_pos(Value m, int64_t dflt) {
  if (!pvecp(m, PVec::Marker)) return dflt;
  Value p = funcall_lisp(Q<"marker-position">, {m});
  return fixnump(p) ? xfixnum(p) : dflt;
}

static void set_window_buffer(WindowObj* w, Value buffer, bool keep_margins) {
  BufferObj* b = native_of<BufferObj>(buffer);
  bool samebuf = w->contents == buffer;
  w->contents = buffer;
  w->start = new_marker(buffer, b->begv);
  w->pointm = new_marker(buffer, b->pt);
  w->old_pointm = new_marker(buffer, b->pt);
  // window.c: buffer display time stamps.
  {
    Value saved = funcall_lisp(Q<"current-buffer">, {});
    GcRoot ks(saved);
    funcall_lisp(Q<"set-buffer">, {buffer});
    Value dc = find_symbol_value(Q<"buffer-display-count">);
    if (fixnump(dc)) set_internal(Q<"buffer-display-count">, make_fixnum(xfixnum(dc) + 1));
    set_internal(Q<"buffer-display-time">, funcall_lisp(Q<"current-time">, {}));
    funcall_lisp(Q<"set-buffer">, {saved});
  }
  // window_discard_buffer_from_window: BUFFER leaves the previous and
  // next buffers.
  {
    Value out = Qnil;
    for (Value l = w->prev_buffers; consp(l); l = XCDR(l))
      if (!(consp(XCAR(l)) && XCAR(XCAR(l)) == buffer)) out = cons(XCAR(l), out);
    w->prev_buffers = nreverse_list(out);
    out = Qnil;
    for (Value l = w->next_buffers; consp(l); l = XCDR(l))
      if (!(XCAR(l) == buffer)) out = cons(XCAR(l), out);
    w->next_buffers = nreverse_list(out);
  }
  if (!(keep_margins && samebuf)) w->hscroll = w->min_hscroll = w->vscroll = 0;
  if (!keep_margins) {
    // window.c: the window takes the buffer's margin widths (0: no margin)
    const auto cols = [&](Value sym) -> Value {
      Value v = funcall_lisp(Q<"buffer-local-value">, {sym, buffer});
      return fixnump(v) && xfixnum(v) > 0 ? v : Qnil;
    };
    w->left_margin = cols(Q<"left-margin-width">);
    w->right_margin = cols(Q<"right-margin-width">);
  }
}

// ------------------------------------------------------------ tree walking
static Value frame_root(Value frame) { return live_frame(frame)->root_window; }

static void collect_live(Value w, std::vector<Value>& out) {
  for (; pvecp(w, PVec::Window); w = xwin(w)->next) {
    WindowObj* x = xwin(w);
    if (x->mini) break;   // the root's `next' is the minibuffer window: listed separately
    if (x->is_live()) out.push_back(w);
    else if (x->is_internal()) collect_live(x->contents, out);
  }
}

static std::vector<Value> frame_live_windows(Value frame, bool with_mini) {
  std::vector<Value> out;
  collect_live(frame_root(frame), out);
  if (with_mini) {
    Value mw = live_frame(frame)->minibuffer_window;
    if (pvecp(mw, PVec::Window)) out.push_back(mw);
  }
  return out;
}

static bool minibuffer_active() {
  Value d = funcall_lisp(Q<"minibuffer-depth">, {});
  return fixnump(d) && xfixnum(d) > 0;
}

// ------------------------------------------------------------ sizes
static int64_t mode_line_lines(WindowObj* w) {
  if (w->mini || !w->is_live()) return 0;
  Value mlf = funcall_lisp(Q<"buffer-local-value">, {Q<"mode-line-format">, w->contents});
  return nilp(mlf) ? 0 : 1;
}
static int64_t header_line_lines(WindowObj* w) {
  if (w->mini || !w->is_live()) return 0;
  Value h = funcall_lisp(Q<"buffer-local-value">, {Q<"header-line-format">, w->contents});
  return nilp(h) ? 0 : 1;
}
static int64_t tab_line_lines(WindowObj* w) {
  if (w->mini || !w->is_live()) return 0;
  Value h = funcall_lisp(Q<"buffer-local-value">, {Q<"tab-line-format">, w->contents});
  return nilp(h) ? 0 : 1;
}
static bool rightmost(WindowObj* w) {
  for (WindowObj* x = w;;) {
    if (pvecp(x->next, PVec::Window) && pvecp(x->parent, PVec::Window) && xwin(x->parent)->horizontal) return false;
    if (!pvecp(x->parent, PVec::Window)) return true;
    x = xwin(x->parent);
  }
}
static int64_t margin_cols(WindowObj* w) {
  int64_t n = 0;
  if (fixnump(w->left_margin)) n += xfixnum(w->left_margin);
  if (fixnump(w->right_margin)) n += xfixnum(w->right_margin);
  return n;
}
static int64_t body_lines(WindowObj* w) {
  return std::max<int64_t>(0, w->total_lines - mode_line_lines(w) - header_line_lines(w) - tab_line_lines(w));
}
static int64_t body_cols(WindowObj* w) {
  // On a text terminal a vertical divider column separates side-by-side windows.
  int64_t divider = rightmost(w) || w->mini ? 0 : 1;
  return std::max<int64_t>(0, w->total_cols - margin_cols(w) - divider);
}

// window_resize_apply: commit new sizes top-down, assigning positions.
// Like Emacs, the root window's edge is the frame's top margin (the
// menu-bar line on a text terminal), which is when its top-line, stale
// at 0 since frame creation, gets corrected.
static int64_t frame_top_margin(Value frame) {
  Value e = assq_value(Q<"menu-bar-lines">, live_frame(frame)->params);
  return consp(e) && fixnump(XCDR(e)) ? xfixnum(XCDR(e)) : 0;
}

static void resize_apply(WindowObj* w, bool horflag) {
  if (!pvecp(w->parent, PVec::Window) && !w->mini && !horflag) w->top_line = frame_top_margin(w->frame);
  if (horflag) {
    if (fixnump(w->new_pixel)) w->total_cols = xfixnum(w->new_pixel);
    if (numberp(w->new_normal)) w->normal_cols = w->new_normal;
  } else {
    if (fixnump(w->new_pixel)) w->total_lines = xfixnum(w->new_pixel);
    if (numberp(w->new_normal)) w->normal_lines = w->new_normal;
  }
  if (!w->is_internal()) return;
  int64_t edge = horflag ? w->left_col : w->top_line;
  for (Value c = w->contents; pvecp(c, PVec::Window); c = xwin(c)->next) {
    WindowObj* x = xwin(c);
    if (horflag) x->left_col = w->horizontal ? edge : w->left_col;
    else x->top_line = w->horizontal ? w->top_line : edge;
    resize_apply(x, horflag);
    if (horflag && w->horizontal) edge += x->total_cols;
    if (!horflag && !w->horizontal) edge += x->total_lines;
  }
}

static void resize_apply_total(WindowObj* w, bool horflag) {
  if (!pvecp(w->parent, PVec::Window) && !w->mini && !horflag) w->top_line = frame_top_margin(w->frame);
  if (horflag) {
    if (fixnump(w->new_total)) w->total_cols = xfixnum(w->new_total);
  } else if (fixnump(w->new_total)) w->total_lines = xfixnum(w->new_total);
  if (!w->is_internal()) return;
  int64_t edge = horflag ? w->left_col : w->top_line;
  for (Value c = w->contents; pvecp(c, PVec::Window); c = xwin(c)->next) {
    WindowObj* x = xwin(c);
    if (horflag) x->left_col = w->horizontal ? edge : w->left_col;
    else x->top_line = w->horizontal ? w->top_line : edge;
    resize_apply_total(x, horflag);
    if (horflag && w->horizontal) edge += x->total_cols;
    if (!horflag && !w->horizontal) edge += x->total_lines;
  }
}

// Scale a subtree to new totals (frame resize): each child keeps the share
// it has. (By the sizes there are, not the normal sizes: a divider moved with
// adjust-window-trailing-edge leaves those behind, and the next resize of the
// frame put it back.) Edges are rounded, not sizes, so there and back is the
// same layout.
static void scale_window(WindowObj* w, int64_t cols, int64_t lines) {
  const int64_t was = w->horizontal ? w->total_cols : w->total_lines;
  w->total_cols = cols;
  w->total_lines = lines;
  if (!w->is_internal()) return;
  std::vector<WindowObj*> kids;
  for (Value c = w->contents; pvecp(c, PVec::Window); c = xwin(c)->next) kids.push_back(xwin(c));
  int64_t total = w->horizontal ? cols : lines, used = 0;
  int64_t edge = w->horizontal ? w->left_col : w->top_line;
  int64_t had = 0, upto = 0;
  for (WindowObj* k : kids) had += w->horizontal ? k->total_cols : k->total_lines;
  const bool keep = had > 0 && had == was;   // (a combination just made has no sizes yet: its normal ones)
  for (size_t i = 0; i < kids.size(); ++i) {
    WindowObj* k = kids[i];
    Value nrm = w->horizontal ? k->normal_cols : k->normal_lines;
    double f = floatp(nrm) ? xfloat(nrm) : fixnump(nrm) ? double(xfixnum(nrm)) : 1.0 / double(kids.size());
    upto += w->horizontal ? k->total_cols : k->total_lines;
    const int64_t left = int64_t(kids.size() - i - 1);   // a cell each for the ones after
    int64_t sz = i + 1 == kids.size() ? total - used
                 : keep ? std::llround(double(upto) * double(total) / double(had)) - used
                        : int64_t(std::floor(f * double(total)));
    if (i + 1 < kids.size()) sz = std::max<int64_t>(1, std::min(sz, total - used - left));
    used += sz;
    if (w->horizontal) { k->left_col = edge; k->top_line = w->top_line; scale_window(k, sz, lines); }
    else { k->top_line = edge; k->left_col = w->left_col; scale_window(k, cols, sz); }
    edge += sz;
  }
}

static void scale_window(WindowObj* w, int64_t cols, int64_t lines);
static int64_t frame_top_margin(Value frame);

void init_frame_windows(Value frame, int64_t cols, int64_t lines, Value buffer) {
  FrameObj* f = native_of<FrameObj>(frame);
  Value root = make_window_object();
  Value mini = make_window_object();
  WindowObj* r = xwin(root);
  WindowObj* m = xwin(mini);
  r->frame = m->frame = frame;
  r->total_cols = m->total_cols = cols;
  r->total_lines = lines - 1;
  m->top_line = lines - 1;
  m->total_lines = 1;
  m->mini = true;
  r->next = mini;   // like Emacs: the minibuffer window follows the root
  m->prev = root;
  set_window_buffer(r, buffer, false);
  Value minibuf = funcall_lisp(Q<"get-buffer-create">, {make_string_auto(" *Minibuf-0*")});
  set_window_buffer(m, minibuf, false);
  r->live_ = m->live_ = true;
  f->root_window = root;
  f->minibuffer_window = mini;
  f->selected_window = root;
  if (nilp(selected_win)) selected_win = root;
}

void init_child_frame_windows(Value frame, int64_t cols, int64_t lines, Value buffer) {
  // A child frame (posframe, corfu, which-key): one window, no minibuffer
  // (frame parameter `minibuffer' nil), no menu bar.
  FrameObj* f = native_of<FrameObj>(frame);
  Value root = make_window_object();
  WindowObj* r = xwin(root);
  r->frame = frame;
  r->total_cols = cols;
  r->total_lines = lines;
  set_window_buffer(r, buffer, false);
  r->live_ = true;
  f->root_window = root;
  f->minibuffer_window = Qnil;
  f->selected_window = root;
}

void resize_frame_windows(Value frame, int64_t cols, int64_t lines) {
  FrameObj* f = live_frame(frame);
  WindowObj* r = xwin(f->root_window);
  int64_t mini_lines = pvecp(f->minibuffer_window, PVec::Window) ? xwin(f->minibuffer_window)->total_lines : 0;
  int64_t top = frame_top_margin(frame);
  r->top_line = top;
  r->left_col = std::max<int64_t>(0, f->host_inset_left);
  scale_window(r, std::max<int64_t>(10, cols - std::max<int64_t>(0, f->host_inset_cols)), lines - mini_lines - top);
  if (pvecp(f->minibuffer_window, PVec::Window)) {
    WindowObj* m = xwin(f->minibuffer_window);
    m->top_line = lines - mini_lines;
    m->total_cols = cols;
  }
  notify_host(frame);
}

// ------------------------------------------------------------ select
static void select_window(Value w, bool norecord) {
  WindowObj* nw = live_window(w);
  extern void record_buffer(Value buffer);
  // window.c select_window: make the window's buffer current; if it is
  // already the selected window, point is not swapped from window-point.
  funcall_lisp(Q<"set-buffer">, {nw->contents});
  if (selected_win == w) {
    if (!norecord) {
      nw->use_time = ++use_time_counter;
      record_buffer(nw->contents);
    }
    return;
  }
  if (pvecp(selected_win, PVec::Window) && xwin(selected_win)->is_live()) {
    WindowObj* ow = xwin(selected_win);
    // The selected window's point lives in its buffer; save it.
    BufferObj* ob = native_of<BufferObj>(ow->contents);
    funcall_lisp(Q<"set-marker">, {ow->pointm, make_fixnum(ob->pt), ow->contents});
  }
  selected_win = w;
  live_frame(nw->frame)->selected_window = w;
  BufferObj* b = native_of<BufferObj>(nw->contents);
  b->pt = std::clamp(marker_pos(nw->pointm, b->pt), b->begv, b->zv);
  if (!norecord) {
    // window.c: record_buffer moves the buffer to the front of buffer-list.
    nw->use_time = ++use_time_counter;
    record_buffer(nw->contents);
  }
}

// ------------------------------------------------------------ split / delete
static Value split_window(Value old, Value pixel_size, Value side, Value normal_size, Value refer) {
  WindowObj* o = valid_window(old);
  Value frame = o->frame;
  bool horflag = side == Qt || side == Q<"left"> || side == Q<"right">;
  Value limit = find_symbol_value(Q<"window-combination-limit">);
  bool need_parent = !pvecp(o->parent, PVec::Window) || xwin(o->parent)->horizontal != horflag || limit == Qt;
  if (need_parent) {
    // Make a parent replacing O, with O as its only child.
    Value pv = make_window_object();
    WindowObj* p = xwin(pv);
    p->frame = frame;
    p->parent = o->parent;
    p->prev = o->prev;
    p->next = o->next;
    p->horizontal = horflag;
    p->left_col = o->left_col;
    p->top_line = o->top_line;
    p->total_cols = o->total_cols;
    p->total_lines = o->total_lines;
    p->normal_cols = o->normal_cols;
    p->normal_lines = o->normal_lines;
    if (pvecp(p->prev, PVec::Window)) xwin(p->prev)->next = pv;
    else if (pvecp(p->parent, PVec::Window)) xwin(p->parent)->contents = pv;
    if (pvecp(p->next, PVec::Window)) xwin(p->next)->prev = pv;
    FrameObj* fr = live_frame(frame);
    if (fr->root_window == old) fr->root_window = pv;
    p->contents = old;
    o->parent = pv;
    o->prev = o->next = Qnil;
    if (find_symbol_value(Q<"window-combination-limit">) == Qt) p->combination_limit = Qt;
    p->new_pixel = make_fixnum(horflag ? o->total_cols : o->total_lines);
    p->new_total = p->new_pixel;
    p->new_normal = horflag ? o->normal_cols : o->normal_lines;
    // O fills its new parent along the other dimension.
    if (horflag) o->normal_lines = make_float(1.0);
    else o->normal_cols = make_float(1.0);
  }
  WindowObj* p = xwin(o->parent);
  Value nv = make_window_object();
  WindowObj* n = xwin(nv);
  n->frame = frame;
  n->parent = o->parent;
  if (side == Q<"above"> || side == Q<"left">) {
    n->prev = o->prev;
    if (nilp(n->prev)) p->contents = nv;
    else xwin(n->prev)->next = nv;
    n->next = old;
    o->prev = nv;
  } else {
    n->next = o->next;
    if (pvecp(n->next, PVec::Window)) xwin(n->next)->prev = nv;
    n->prev = old;
    o->next = nv;
  }
  WindowObj* r = pvecp(refer, PVec::Window) ? xwin(refer) : o;
  n->left_margin = r->left_margin;
  n->right_margin = r->right_margin;
  n->fringes = r->fringes;
  n->scroll_bars = r->scroll_bars;
  if (horflag) { n->top_line = o->top_line; n->total_lines = o->total_lines; n->normal_lines = make_float(1.0); }
  else { n->left_col = o->left_col; n->total_cols = o->total_cols; n->normal_cols = make_float(1.0); }
  n->new_pixel = pixel_size;
  n->new_total = pixel_size;
  n->new_normal = normal_size;
  resize_apply(p, horflag);
  Value buf = r->is_live() ? r->contents : (pvecp(refer, PVec::Buffer) ? refer : o->is_live() ? o->contents : Qnil);
  if (pvecp(refer, PVec::Buffer)) buf = refer;
  // window.c: splitting an internal window (display-buffer-in-side-window
  // splits the root) gives the new window the selected window's buffer, so a
  // live window always has one
  if (nilp(buf) && pvecp(selected_win, PVec::Window) && xwin(selected_win)->is_live())
    buf = xwin(selected_win)->contents;
  if (nilp(buf)) buf = funcall_lisp(Q<"other-buffer">, {});
  if (!nilp(buf)) set_window_buffer(n, buf, true);
  n->live_ = true;
  notify_host(frame);
  return nv;
}

static void replace_window(Value parent, Value child) {
  // CHILD takes PARENT's place in the tree (recombination).
  WindowObj* p = xwin(parent);
  WindowObj* c = xwin(child);
  c->parent = p->parent;
  c->prev = p->prev;
  c->next = p->next;
  c->left_col = p->left_col;
  c->top_line = p->top_line;
  c->total_cols = p->total_cols;
  c->total_lines = p->total_lines;
  c->normal_cols = p->normal_cols;
  c->normal_lines = p->normal_lines;
  if (pvecp(c->prev, PVec::Window)) xwin(c->prev)->next = child;
  else if (pvecp(c->parent, PVec::Window)) xwin(c->parent)->contents = child;
  if (pvecp(c->next, PVec::Window)) xwin(c->next)->prev = child;
  FrameObj* f = live_frame(p->frame);
  if (f->root_window == parent) f->root_window = child;
  p->deleted = true;
}

static Value first_live(Value w) {
  while (pvecp(w, PVec::Window) && xwin(w)->is_internal()) w = xwin(w)->contents;
  return w;
}

static void delete_window(Value window) {
  WindowObj* w = valid_window(window);
  if (!pvecp(w->parent, PVec::Window)) error("Attempt to delete minibuffer or sole ordinary window");
  WindowObj* p = xwin(w->parent);
  bool horflag = p->horizontal;
  Value sibling;
  if (nilp(w->prev)) {
    sibling = w->next;
    xwin(sibling)->prev = Qnil;
    p->contents = sibling;
  } else {
    sibling = w->prev;
    xwin(sibling)->next = w->next;
    if (pvecp(w->next, PVec::Window)) xwin(w->next)->prev = sibling;
  }
  w->deleted = true;
  if (w->is_live() || pvecp(w->contents, PVec::Buffer)) {
    // Remember where point was so (window-point) of a dead window still works.
  }
  resize_apply(p, horflag);
  FrameObj* f = live_frame(w->frame);
  WindowObj* s = xwin(sibling);
  if (nilp(s->prev) && nilp(s->next)) replace_window(w->parent, sibling);
  // Deleting the selected window selects the sibling's first live window.
  bool was_selected = selected_win == window || f->selected_window == window;
  auto contains = [&](Value tree, Value target) {
    std::vector<Value> lives;
    if (xwin(tree)->is_live()) lives.push_back(tree);
    else collect_live(xwin(tree)->contents, lives);
    return std::find(lives.begin(), lives.end(), target) != lives.end();
  };
  if (!was_selected && pvecp(f->selected_window, PVec::Window) && xwin(f->selected_window)->deleted) was_selected = true;
  if (!was_selected && pvecp(selected_win, PVec::Window) && !xwin(selected_win)->is_live()) was_selected = true;
  (void)contains;
  if (was_selected) {
    Value nw = first_live(sibling);
    f->selected_window = nw;
    if (selected_win == window || !xwin(selected_win)->is_live()) select_window(nw, true);
  }
  notify_host(w->frame);
}

// ------------------------------------------------------------ list / next
static std::vector<Value> cyclic_list(Value frame, bool with_mini) { return frame_live_windows(frame, with_mini); }

static bool mini_ok(Value minibuf) {
  if (minibuf == Qt) return true;
  if (nilp(minibuf)) return minibuffer_active();
  return false;
}

static Value next_window(Value window, Value minibuf, bool forward) {
  WindowObj* w = live_window(window);
  window = w->self;
  std::vector<Value> ws = cyclic_list(w->frame, mini_ok(minibuf) || w->mini);
  if (!mini_ok(minibuf) && !w->mini) std::erase_if(ws, [](Value x) { return xwin(x)->mini; });
  auto it = std::find(ws.begin(), ws.end(), window);
  if (it == ws.end() || ws.empty()) return window;
  size_t i = size_t(it - ws.begin());
  size_t n = ws.size();
  size_t j = forward ? (i + 1) % n : (i + n - 1) % n;
  if (!mini_ok(minibuf) && xwin(ws[j])->mini && ws.size() > 1) j = forward ? (j + 1) % n : (j + n - 1) % n;
  return ws[j];
}

// ------------------------------------------------------------ configurations
struct SavedWindow {
  Value window;
  Value parent, prev, next, contents;
  bool horizontal, deleted;
  int64_t left_col, top_line, total_cols, total_lines;
  Value normal_cols, normal_lines;
  Value buffer;
  int64_t start, point;
  int64_t hscroll, vscroll;
  Value dedicated, parameters, prev_buffers, next_buffers, left_margin, right_margin;
};

struct WindowConfig final : NativeObj {
  Value frame = Qnil, root = Qnil, selected = Qnil, current_buffer = Qnil, mini = Qnil;
  std::vector<SavedWindow> windows;
  void trace(Tracer& t) override {
    t.mark(frame); t.mark(root); t.mark(selected); t.mark(current_buffer); t.mark(mini);
    for (auto& s : windows)
      for (Value v : {s.window, s.parent, s.prev, s.next, s.contents, s.buffer, s.dedicated, s.parameters,
                      s.prev_buffers, s.next_buffers, s.left_margin, s.right_margin, s.normal_cols, s.normal_lines})
        t.mark(v);
  }
};

static void save_tree(Value w, std::vector<SavedWindow>& out) {
  for (; pvecp(w, PVec::Window); w = xwin(w)->next) {
    WindowObj* x = xwin(w);
    SavedWindow s{w, x->parent, x->prev, x->next, x->contents, x->horizontal, x->deleted, x->left_col, x->top_line,
                  x->total_cols, x->total_lines, x->normal_cols, x->normal_lines, x->is_live() ? x->contents : Qnil,
                  0, 0, x->hscroll, x->vscroll, x->dedicated, x->parameters, x->prev_buffers, x->next_buffers,
                  x->left_margin, x->right_margin};
    if (x->is_live()) {
      BufferObj* b = native_of<BufferObj>(x->contents);
      s.start = marker_pos(x->start, b->begv);
      s.point = w == selected_win ? b->pt : marker_pos(x->pointm, b->pt);
    }
    out.push_back(s);
    if (x->is_internal()) save_tree(x->contents, out);
  }
}

EL_INIT_PRIO(init_windows, 125) {
  register_dump_module({"windows",
    [](DumpOut& o) { o.i64(window_counter); o.i64(use_time_counter); },
    [](DumpIn& in) { window_counter = in.i64(); use_time_counter = in.i64(); }});
  staticpro(&selected_win);
  defvar_lisp("window-combination-limit", Qnil);
  defvar_lisp("window-combination-resize", Qnil);
  defvar_lisp("window-persistent-parameters", list1(cons(Q<"clone-of">, Qt)));
  defvar_lisp("window-configuration-change-hook", Qnil);
  defvar_lisp("window-size-change-functions", Qnil);
  defvar_lisp("window-buffer-change-functions", Qnil);
  defvar_lisp("window-selection-change-functions", Qnil);
  defvar_lisp("window-state-change-functions", Qnil);
  defvar_lisp("window-state-change-hook", Qnil);
  defvar_lisp("window-scroll-functions", Qnil);
  defvar_lisp("window-point-insertion-type", Qnil);
  defvar_lisp("window-restore-killed-buffer-windows", Qnil);
  defvar_lisp("scroll-preserve-screen-position", Qnil);
  defvar_lisp("next-screen-context-lines", make_fixnum(2));
  defvar_lisp("fast-but-imprecise-scrolling", Qnil);
  defvar_lisp("recenter-redisplay", Q<"tty">);
  defvar_lisp("minibuffer-scroll-window", Qnil);
  defvar_lisp("other-window-scroll-buffer", Qnil);
  defvar_lisp("temp-buffer-show-function", Qnil);
  defvar_lisp("mode-line-in-non-selected-windows", Qt);
  defvar_lisp("window-resize-pixelwise", Qnil);
  defvar_lisp("auto-window-vscroll", Qt);

  DEFUN("windowp", (Value w) -> bool { return pvecp(w, PVec::Window); });
  DEFUN("window-live-p", (Value w) -> bool { return pvecp(w, PVec::Window) && xwin(w)->is_live(); });
  DEFUN("window-valid-p", (Value w) -> bool { return pvecp(w, PVec::Window) && !xwin(w)->deleted; });
  DEFUN("window-minibuffer-p", (Opt<Value> w) -> bool { return valid_window(w.value_or(Qnil))->mini; });
  DEFUN("minibuffer-window", (Opt<Value> f) -> Value { return live_frame(f.value_or(Qnil))->minibuffer_window; });
  DEFUN("selected-window", () -> Value {
    Value h = elispp::host().selected_window();
    return nilp(h) ? selected_win : h;
  });
  DEFUN("frame-selected-window", (Opt<Value> f) -> Value { return live_frame(f.value_or(Qnil))->selected_window; });
  DEFUN("set-frame-selected-window", (Value f, Value w, Opt<Value> norecord) -> Value {
    FrameObj* fr = live_frame(f);
    live_window(w);
    fr->selected_window = w;
    if (frame_value_or_selected(Qnil) == (nilp(f) ? frame_value_or_selected(Qnil) : f)) select_window(w, bool(norecord));
    return w;
  });
  DEFUN("select-window", (Value w, Opt<Value> norecord) -> Value {
    select_window(w, bool(norecord));
    return w;
  });
  DEFUN("frame-root-window", (Opt<Value> f) -> Value {
    Value fr = f.value_or(Qnil);
    if (pvecp(fr, PVec::Window)) fr = xwin(fr)->frame;
    return live_frame(fr)->root_window;
  });
  DEFUN("frame-first-window", (Opt<Value> f) -> Value {
    Value fr = f.value_or(Qnil);
    if (pvecp(fr, PVec::Window)) fr = xwin(fr)->frame;
    return first_live(live_frame(fr)->root_window);
  });
  DEFUN("window-frame", (Opt<Value> w) -> Value { return valid_window(w.value_or(Qnil))->frame; });
  DEFUN("window-buffer", (Opt<Value> w) -> Value {
    WindowObj* x = valid_window(w.value_or(Qnil));
    return x->is_live() ? x->contents : Qnil;
  });
  DEFUN("window-old-buffer", (Opt<Value> w) -> Value { return valid_window(w.value_or(Qnil))->old_buffer; });
  DEFUN("set-window-buffer", (Value w, Value buffer, Opt<Value> keep) -> Value {
    WindowObj* x = live_window(w);
    Value buf = funcall_lisp(Q<"get-buffer">, {buffer});
    if (nilp(buf) || !native_of<BufferObj>(buf)->live) error("Attempt to display deleted buffer");
    if (!(x->contents == buf)) {
      // window.c: strongly dedicated windows refuse, weak dedication is
      // reset, and the old buffer is recorded in the previous buffers.
      if (x->dedicated == Qt)
        error("Window is dedicated to `%s'", std::string(xstring(native_of<BufferObj>(x->contents)->name)->sv()).c_str());
      x->dedicated = Qnil;
      if (pvecp(x->contents, PVec::Buffer) && !nilp(xsymbol(Q<"record-window-buffer">)->function))
        funcall_lisp(Q<"record-window-buffer">, {x->self});
    }
    set_window_buffer(x, buf, bool(keep));
    // window.c set_window_buffer sets the buffer current only temporarily
    // (record_unwind_current_buffer), so the caller's buffer stays current.
    notify_host(x->frame);
    return Qnil;
  });
  DEFUN("window-start", (Opt<Value> w) -> int64_t {
    WindowObj* x = live_window(w.value_or(Qnil));
    return marker_pos(x->start, 1);
  });
  DEFUN("set-window-start", (Value w, Value pos, Opt<Value> noforce) -> Value {
    WindowObj* x = live_window(w);
    funcall_lisp(Q<"set-marker">, {x->start, pos, x->contents});
    return pos;
  });
  DEFUN("window-point", (Opt<Value> w) -> int64_t {
    WindowObj* x = live_window(w.value_or(Qnil));
    if (x->self == selected_win) return native_of<BufferObj>(x->contents)->pt;
    return marker_pos(x->pointm, 1);
  });
  DEFUN("window-old-point", (Opt<Value> w) -> int64_t {
    WindowObj* x = live_window(w.value_or(Qnil));
    return marker_pos(x->old_pointm, 1);
  });
  DEFUN("set-window-point", (Value w, Value pos) -> Value {
    WindowObj* x = live_window(w);
    if (x->self == selected_win && native_of<BufferObj>(x->contents) == current_buffer())
      funcall_lisp(Q<"goto-char">, {pos});
    else
      funcall_lisp(Q<"set-marker">, {x->pointm, pos, x->contents});
    return pos;
  });
  DEFUN("window-end", (Opt<Value> w, Opt<Value> update) -> int64_t {
    WindowObj* x = live_window(w.value_or(Qnil));
    BufferObj* b = native_of<BufferObj>(x->contents);
    // Batch Emacs never redisplays: window_end_pos stays 0, so the value
    // is BUF_Z (window.c), whatever the narrowing or window start.
    if (!nilp(find_symbol_value(Q<"noninteractive">))) return b->z();
    int64_t p = marker_pos(x->start, 1), lines = body_lines(x);
    for (int64_t k = 0; k < lines && p < b->zv; ++p)
      if (b->text[size_t(p - 1)] == U'\n') ++k;
    return std::min(p, b->zv);
  });
  DEFUN("window-hscroll", (Opt<Value> w) -> int64_t { return live_window(w.value_or(Qnil))->hscroll; });
  DEFUN("set-window-hscroll", (Value w, Int64 n) -> int64_t { return live_window(w)->hscroll = std::max<int64_t>(0, n.get()); });
  DEFUN("window-vscroll", (Opt<Value> w, Opt<Value> px) -> int64_t { return live_window(w.value_or(Qnil))->vscroll; });
  DEFUN("set-window-vscroll", (Value w, Value v, Opt<Value> px, Opt<Value> preserve) -> Value {
    live_window(w)->vscroll = fixnump(v) ? xfixnum(v) : 0;
    return v;
  });
  DEFUN("window-parent", (Opt<Value> w) -> Value { return valid_window(w.value_or(Qnil))->parent; });
  DEFUN("window-top-child", (Opt<Value> w) -> Value {
    WindowObj* x = valid_window(w.value_or(Qnil));
    return x->is_internal() && !x->horizontal ? x->contents : Qnil;
  });
  DEFUN("window-left-child", (Opt<Value> w) -> Value {
    WindowObj* x = valid_window(w.value_or(Qnil));
    return x->is_internal() && x->horizontal ? x->contents : Qnil;
  });
  DEFUN("window-next-sibling", (Opt<Value> w) -> Value { return valid_window(w.value_or(Qnil))->next; });
  DEFUN("window-prev-sibling", (Opt<Value> w) -> Value { return valid_window(w.value_or(Qnil))->prev; });
  DEFUN("window-combination-limit", (Value w) -> Value { return valid_window(w)->combination_limit; });
  DEFUN("set-window-combination-limit", (Value w, Value limit) -> Value { return valid_window(w)->combination_limit = limit; });
  DEFUN("window-normal-size", (Opt<Value> w, Opt<Value> horizontal) -> Value {
    WindowObj* x = valid_window(w.value_or(Qnil));
    return horizontal ? x->normal_cols : x->normal_lines;
  });
  DEFUN("window-total-width", (Opt<Value> w, Opt<Value> round) -> int64_t { return valid_window(w.value_or(Qnil))->total_cols; });
  DEFUN("window-total-height", (Opt<Value> w, Opt<Value> round) -> int64_t { return valid_window(w.value_or(Qnil))->total_lines; });
  DEFUN("window-pixel-width", (Opt<Value> w) -> int64_t { return valid_window(w.value_or(Qnil))->total_cols; });
  DEFUN("window-pixel-height", (Opt<Value> w) -> int64_t { return valid_window(w.value_or(Qnil))->total_lines; });
  DEFUN("window-old-pixel-width", (Opt<Value> w) -> int64_t { return valid_window(w.value_or(Qnil))->old_pixel_width; });
  DEFUN("window-old-pixel-height", (Opt<Value> w) -> int64_t { return valid_window(w.value_or(Qnil))->old_pixel_height; });
  DEFUN("window-old-body-pixel-width", (Opt<Value> w) -> int64_t { return body_cols(live_window(w.value_or(Qnil))); });
  DEFUN("window-old-body-pixel-height", (Opt<Value> w) -> int64_t { return body_lines(live_window(w.value_or(Qnil))); });
  DEFUN("window-left-column", (Opt<Value> w) -> int64_t { return valid_window(w.value_or(Qnil))->left_col; });
  DEFUN("window-top-line", (Opt<Value> w) -> int64_t { return valid_window(w.value_or(Qnil))->top_line; });
  DEFUN("window-pixel-left", (Opt<Value> w) -> int64_t { return valid_window(w.value_or(Qnil))->left_col; });
  DEFUN("window-pixel-top", (Opt<Value> w) -> int64_t { return valid_window(w.value_or(Qnil))->top_line; });
  DEFUN("window-body-width", (Opt<Value> w, Opt<Value> pixelwise) -> int64_t { return body_cols(live_window(w.value_or(Qnil))); });
  DEFUN("window-body-height", (Opt<Value> w, Opt<Value> pixelwise) -> int64_t { return body_lines(live_window(w.value_or(Qnil))); });
  DEFUN("window-text-width", (Opt<Value> w, Opt<Value> pixelwise) -> int64_t { return body_cols(live_window(w.value_or(Qnil))); });
  DEFUN("window-text-height", (Opt<Value> w, Opt<Value> pixelwise) -> int64_t { return body_lines(live_window(w.value_or(Qnil))); });
  DEFUN("window-mode-line-height", (Opt<Value> w) -> int64_t { return mode_line_lines(live_window(w.value_or(Qnil))); });
  DEFUN("window-header-line-height", (Opt<Value> w) -> int64_t { return header_line_lines(live_window(w.value_or(Qnil))); });
  DEFUN("window-tab-line-height", (Opt<Value> w) -> int64_t { return tab_line_lines(live_window(w.value_or(Qnil))); });
  DEFUN("window-right-divider-width", (Opt<Value> w) -> int64_t { return 0; });
  DEFUN("window-bottom-divider-width", (Opt<Value> w) -> int64_t { return 0; });
  DEFUN("window-scroll-bar-width", (Opt<Value> w) -> int64_t { return 0; });
  DEFUN("window-scroll-bar-height", (Opt<Value> w) -> int64_t { return 0; });
  DEFUN("window-new-total", (Opt<Value> w) -> Value { return valid_window(w.value_or(Qnil))->new_total; });
  DEFUN("window-new-normal", (Opt<Value> w) -> Value { return valid_window(w.value_or(Qnil))->new_normal; });
  DEFUN("window-new-pixel", (Opt<Value> w) -> Value { return valid_window(w.value_or(Qnil))->new_pixel; });
  DEFUN("set-window-new-total", (Value w, Value size, Opt<Value> add) -> Value {
    WindowObj* x = valid_window(w);
    int64_t s = as<Fixnum>(size).get();
    x->new_total = make_fixnum(add && fixnump(x->new_total) ? xfixnum(x->new_total) + s : s);
    return x->new_total;
  });
  DEFUN("set-window-new-normal", (Value w, Opt<Value> size) -> Value { return valid_window(w)->new_normal = size.value_or(Qnil); });
  DEFUN("set-window-new-pixel", (Value w, Value size, Opt<Value> add) -> Value {
    WindowObj* x = valid_window(w);
    int64_t s = as<Fixnum>(size).get();
    x->new_pixel = make_fixnum(add && fixnump(x->new_pixel) ? xfixnum(x->new_pixel) + s : s);
    return x->new_pixel;
  });
  DEFUN("window-resize-apply", (Opt<Value> f, Opt<Value> horizontal) -> bool {
    FrameObj* fr = live_frame(f.value_or(Qnil));
    resize_apply(xwin(fr->root_window), bool(horizontal));
    notify_host(frame_value_or_selected(f.value_or(Qnil)));
    return true;
  });
  DEFUN("window-resize-apply-total", (Opt<Value> f, Opt<Value> horizontal) -> bool {
    FrameObj* fr = live_frame(f.value_or(Qnil));
    resize_apply_total(xwin(fr->root_window), bool(horizontal));
    if (pvecp(fr->minibuffer_window, PVec::Window)) resize_apply_total(xwin(fr->minibuffer_window), bool(horizontal));
    return true;
  });
  DEFUN("split-window-internal", (Value old, Value size, Value side, Value normal, Opt<Value> refer) -> Value {
    return split_window(old, size, side, normal, refer.value_or(Qnil));
  });
  DEFUN("delete-window-internal", (Value w) -> Value {
    delete_window(w);
    return Qnil;
  });
  DEFUN("delete-other-windows-internal", (Opt<Value> w, Opt<Value> root) -> Value {
    WindowObj* x = valid_window(w.value_or(Qnil));
    FrameObj* fr = live_frame(x->frame);
    Value r = root ? *root : fr->root_window;
    if (r == x->self) return Qnil;
    WindowObj* rw = xwin(r);
    std::vector<Value> dead;
    collect_live(rw->contents, dead);   // before relinking: X's siblings change below
    // X takes ROOT's place and size.
    Value xv = x->self;
    x->parent = rw->parent;
    x->prev = rw->prev;
    x->next = rw->next;
    x->left_col = rw->left_col;
    x->top_line = rw->top_line;
    x->total_cols = rw->total_cols;
    x->total_lines = rw->total_lines;
    x->normal_cols = rw->normal_cols;
    x->normal_lines = rw->normal_lines;
    if (pvecp(x->prev, PVec::Window)) xwin(x->prev)->next = xv;
    else if (pvecp(x->parent, PVec::Window)) xwin(x->parent)->contents = xv;
    if (pvecp(x->next, PVec::Window)) xwin(x->next)->prev = xv;
    if (fr->root_window == r) fr->root_window = xv;
    for (Value d : dead) if (!(d == xv)) xwin(d)->deleted = true;
    rw->deleted = true;
    if (x->is_internal()) resize_apply(x, false), resize_apply(x, true);
    if (!xwin(fr->selected_window)->is_live() || xwin(fr->selected_window)->deleted) {
      fr->selected_window = first_live(xv);
      select_window(fr->selected_window, true);
    }
    notify_host(x->frame);
    return Qnil;
  });
  DEFUN("window-dedicated-p", (Opt<Value> w) -> Value { return live_window(w.value_or(Qnil))->dedicated; });
  // Cursor visibility (blink-cursor-mode toggles it); redisplay reads cursor_off.
  DEFUN("internal-show-cursor", (Value w, Value show) -> Value {
    WindowObj* x = live_window(w);
    if (x->cursor_off != nilp(show)) {
      x->cursor_off = nilp(show);
      notify_host(x->frame);
    }
    return Qnil;
  });
  DEFUN("internal-show-cursor-p", (Opt<Value> w) -> bool { return !live_window(w.value_or(Qnil))->cursor_off; });
  DEFUN("set-window-dedicated-p", (Value w, Value flag) -> Value { return live_window(w)->dedicated = flag; });
  DEFUN("window-parameters", (Opt<Value> w) -> Value { return funcall_lisp(Q<"copy-alist">, {valid_window(w.value_or(Qnil))->parameters}); });
  DEFUN("window-parameter", (Value w, Value p) -> Value {
    Value e = assq_value(p, valid_window(w)->parameters);
    return consp(e) ? XCDR(e) : Qnil;
  });
  DEFUN("set-window-parameter", (Value w, Value p, Value v) -> Value {
    WindowObj* x = valid_window(w);
    Value e = assq_value(p, x->parameters);
    if (consp(e)) xcons(e)->cdr = v;
    else x->parameters = cons(cons(p, v), x->parameters);
    return v;
  });
  DEFUN("window-prev-buffers", (Opt<Value> w) -> Value { return live_window(w.value_or(Qnil))->prev_buffers; });
  DEFUN("set-window-prev-buffers", (Value w, Value l) -> Value { return live_window(w)->prev_buffers = l; });
  DEFUN("window-next-buffers", (Opt<Value> w) -> Value { return live_window(w.value_or(Qnil))->next_buffers; });
  DEFUN("set-window-next-buffers", (Value w, Value l) -> Value { return live_window(w)->next_buffers = l; });
  DEFUN("window-display-table", (Opt<Value> w) -> Value { return live_window(w.value_or(Qnil))->display_table; });
  DEFUN("set-window-display-table", (Value w, Value t) -> Value { return live_window(w)->display_table = t; });
  DEFUN("window-margins", (Opt<Value> w) -> Value {
    WindowObj* x = live_window(w.value_or(Qnil));
    return cons(x->left_margin, x->right_margin);
  });
  DEFUN("set-window-margins", (Value w, Value l, Opt<Value> r) -> bool {
    WindowObj* x = live_window(w);
    Value rv = r.value_or(Qnil);
    if (fixnump(l) && xfixnum(l) == 0) l = Qnil;
    if (fixnump(rv) && xfixnum(rv) == 0) rv = Qnil;
    bool changed = !(x->left_margin == l) || !(x->right_margin == rv);
    x->left_margin = l;
    x->right_margin = rv;
    if (changed) notify_host(x->frame);
    return changed;
  });
  DEFUN("window-fringes", (Opt<Value> w) -> Value { live_window(w.value_or(Qnil)); return list({make_fixnum(0), make_fixnum(0), Qnil, Qnil}); });
  DEFUN("set-window-fringes", (Value w, Value l, Opt<Value> r, Opt<Value> o, Opt<Value> p) -> Value { live_window(w)->fringes = list2(l, r.value_or(Qnil)); return Qnil; });
  DEFUN("window-scroll-bars", (Opt<Value> w) -> Value { live_window(w.value_or(Qnil)); return list({make_fixnum(0), make_fixnum(0), Qnil, make_fixnum(0), make_fixnum(0), Qnil, Qnil}); });
  DEFUN("set-window-scroll-bars", (Value w, Rest r) -> Value { return Qnil; });
  DEFUN("window-use-time", (Opt<Value> w) -> int64_t { return live_window(w.value_or(Qnil))->use_time; });
  DEFUN("window-bump-use-time", (Opt<Value> w) -> Value {
    WindowObj* x = live_window(w.value_or(Qnil));
    x->use_time = ++use_time_counter;
    return make_fixnum(x->use_time);
  });
  DEFUN("window-list-1", (Opt<Value> w, Opt<Value> minibuf, Opt<Value> allframes) -> Value {
    Value start = w ? *w : selected_win;
    WindowObj* x = live_window(start);
    bool m = mini_ok(minibuf.value_or(Qnil)) || x->mini;
    std::vector<Value> ws = cyclic_list(x->frame, true);
    if (!m) std::erase_if(ws, [](Value v) { return xwin(v)->mini; });
    auto it = std::find(ws.begin(), ws.end(), x->self);
    if (it != ws.end()) std::rotate(ws.begin(), it, ws.end());
    Value out = Qnil;
    for (auto i = ws.rbegin(); i != ws.rend(); ++i) out = cons(*i, out);
    return out;
  });
  DEFUN("next-window", (Opt<Value> w, Opt<Value> minibuf, Opt<Value> allframes) -> Value {
    return next_window(w.value_or(Qnil), minibuf.value_or(Qnil), true);
  });
  DEFUN("previous-window", (Opt<Value> w, Opt<Value> minibuf, Opt<Value> allframes) -> Value {
    return next_window(w.value_or(Qnil), minibuf.value_or(Qnil), false);
  });
  DEFUN("window-at", (Value x, Value y, Opt<Value> f) -> Value {
    int64_t cx = as<Fixnum>(x).get(), cy = as<Fixnum>(y).get();
    for (Value w : frame_live_windows(frame_value_or_selected(f.value_or(Qnil)), true)) {
      WindowObj* o = xwin(w);
      if (cx >= o->left_col && cx < o->left_col + o->total_cols && cy >= o->top_line && cy < o->top_line + o->total_lines)
        return w;
    }
    return Qnil;
  });
  DEFUN("coordinates-in-window-p", (Value coords, Value w) -> Value {
    WindowObj* o = live_window(w);
    int64_t cx = xfixnum(car(coords)), cy = xfixnum(cdr(coords));
    if (cx < o->left_col || cx >= o->left_col + o->total_cols || cy < o->top_line || cy >= o->top_line + o->total_lines) return Qnil;
    if (cy == o->top_line + o->total_lines - 1 && mode_line_lines(o)) return Q<"mode-line">;
    return cons(make_fixnum(cx - o->left_col), make_fixnum(cy - o->top_line));
  });
  DEFUN("window-line-height", (Opt<Value> line, Opt<Value> w) -> Value { return Qnil; });
  DEFUN("window-lines-pixel-dimensions", (Rest r) -> Value { return Qnil; });
  DEFUN("current-window-configuration", (Opt<Value> f) -> Value {
    Value frame = frame_value_or_selected(f.value_or(Qnil));
    FrameObj* fr = live_frame(frame);
    auto* c = new WindowConfig;
    Value cv = make_native(PVec::Other, c);
    c->frame = frame;
    c->root = fr->root_window;
    c->selected = fr->selected_window;
    c->current_buffer = current_buffer_value();
    c->mini = fr->minibuffer_window;
    save_tree(fr->root_window, c->windows);
    return cv;
  });
  DEFUN("window-configuration-p", (Value c) -> bool { return window_config_p(c); });
  DEFUN("window-configuration-frame", (Value c) -> Value {
    if (!window_config_p(c)) wrong_type(Q<"window-configuration-p">, c);
    return native_of<WindowConfig>(c)->frame;
  });
  DEFUN("set-window-configuration", (Value cv, Opt<Value> dont_set_frame, Opt<Value> dont_set_mini) -> bool {
    if (!window_config_p(cv)) wrong_type(Q<"window-configuration-p">, cv);
    WindowConfig* c = native_of<WindowConfig>(cv);
    FrameObj* fr = live_frame(c->frame);
    for (const SavedWindow& s : c->windows) {
      WindowObj* x = xwin(s.window);
      x->parent = s.parent; x->prev = s.prev; x->next = s.next;
      x->horizontal = s.horizontal; x->deleted = false;
      x->left_col = s.left_col; x->top_line = s.top_line; x->total_cols = s.total_cols; x->total_lines = s.total_lines;
      x->normal_cols = s.normal_cols; x->normal_lines = s.normal_lines;
      x->hscroll = s.hscroll; x->vscroll = s.vscroll;
      x->dedicated = s.dedicated; x->parameters = s.parameters;
      x->prev_buffers = s.prev_buffers; x->next_buffers = s.next_buffers;
      x->left_margin = s.left_margin; x->right_margin = s.right_margin;
      if (pvecp(s.buffer, PVec::Buffer)) {
        Value buf = native_of<BufferObj>(s.buffer)->live ? s.buffer : funcall_lisp(Q<"other-buffer">, {});
        x->contents = buf;
        x->start = new_marker(buf, s.start);
        x->pointm = new_marker(buf, s.point);
      } else {
        x->contents = s.contents;
      }
    }
    fr->root_window = c->root;
    xwin(c->root)->next = c->mini;
    if (pvecp(c->mini, PVec::Window)) xwin(c->mini)->prev = c->root;
    if (pvecp(c->selected, PVec::Window) && xwin(c->selected)->is_live()) {
      fr->selected_window = c->selected;
      selected_win = c->selected;
      funcall_lisp(Q<"set-buffer">, {xwin(c->selected)->contents});
      // window.c: as documented for current-window-configuration, point
      // is not restored in the buffer that was current when the
      // configuration was recorded.
      for (const SavedWindow& s : c->windows)
        if (s.window == c->selected && pvecp(s.buffer, PVec::Buffer)) {
          BufferObj* sb = native_of<BufferObj>(s.buffer);
          if (s.buffer == c->current_buffer)
            funcall_lisp(Q<"set-marker">, {xwin(c->selected)->pointm, make_fixnum(sb->pt), s.buffer});
          else sb->pt = std::clamp(s.point, sb->begv, sb->zv);
        }
    }
    if (pvecp(c->current_buffer, PVec::Buffer) && native_of<BufferObj>(c->current_buffer)->live)
      funcall_lisp(Q<"set-buffer">, {c->current_buffer});
    // Like Emacs, restoring re-lays the tree out against the frame's real size.
    {
      Value w = assq_value(Q<"width">, fr->params), h = assq_value(Q<"height">, fr->params);
      if (consp(w) && consp(h) && fixnump(XCDR(w)) && fixnump(XCDR(h)))
        resize_frame_windows(c->frame, xfixnum(XCDR(w)), xfixnum(XCDR(h)));
    }
    notify_host(c->frame);
    return true;
  });
  DEFUN("window-configuration-equal-p", (Value a, Value b) -> bool {
    if (!window_config_p(a) || !window_config_p(b)) return false;
    WindowConfig *x = native_of<WindowConfig>(a), *y = native_of<WindowConfig>(b);
    if (x->windows.size() != y->windows.size()) return false;
    for (size_t i = 0; i < x->windows.size(); ++i) {
      const SavedWindow &p = x->windows[i], &q = y->windows[i];
      if (!(p.window == q.window) || !(p.buffer == q.buffer) || p.total_cols != q.total_cols || p.total_lines != q.total_lines)
        return false;
    }
    return true;
  });
  DEFUN("old-selected-window", () -> Value { return selected_win; });
  DEFUN("frame-old-selected-window", (Opt<Value> f) -> Value { return live_frame(f.value_or(Qnil))->selected_window; });
  // Scrolling and recentering on the text model; a display host may
  // redefine these with exact screen-line semantics.
  DEFUN("recenter", (Opt<Value> arg, Opt<Value> redisplay) -> Value {
    WindowObj* w = live_window(Qnil);
    BufferObj* b = native_of<BufferObj>(w->contents);
    int64_t lines = body_lines(w);
    int64_t target = arg && fixnump(*arg) ? xfixnum(*arg) : lines / 2;
    if (target < 0) target += lines;
    int64_t p = b->pt;
    while (p > b->begv && b->text[size_t(p - 2)] != U'\n') --p;
    for (int64_t k = 0; k < target && p > b->begv; ++k) {
      --p;
      while (p > b->begv && b->text[size_t(p - 2)] != U'\n') --p;
    }
    funcall_lisp(Q<"set-marker">, {w->start, make_fixnum(p), w->contents});
    return Qnil;
  });
  DEFUN("pos-visible-in-window-p", (Opt<Value> pos, Opt<Value> w, Opt<Value> partial) -> Value {
    WindowObj* x = live_window(w.value_or(Qnil));
    // Batch Emacs has no glyph matrices, so nothing is ever visible
    // (window.c consults the display); hosts with a display compute it.
    if (!nilp(find_symbol_value(Q<"noninteractive">))) return Qnil;
    BufferObj* b = native_of<BufferObj>(x->contents);
    int64_t p = pos && fixnump(*pos) ? xfixnum(*pos) : (x->self == selected_win ? b->pt : marker_pos(x->pointm, 1));
    int64_t s = marker_pos(x->start, 1);
    Value e = funcall_lisp(Q<"window-end">, {x->self});
    bool vis = p >= s && p <= xfixnum(e);
    if (!vis || !partial || nilp(*partial)) return boolv(vis);
    // window.c: with PARTIALLY, (X Y) of POS relative to the window's text
    // area; on a text terminal 1 column = 1 line = 1 pixel.
    int64_t y = 0, col = 0;
    for (int64_t q = s; q < p && q < b->zv; ++q) {
      if (b->text[size_t(q - 1)] == U'\n') { ++y; col = 0; } else ++col;
    }
    int64_t hs = x->hscroll;
    return list2(make_fixnum(col - hs), make_fixnum(y));
  });
  // keyboard.c / xdisp.c on a text terminal: where POS is drawn, as
  // (WINDOW POS (X . Y) 0 nil POS (COL . ROW) nil (0 . 0) (1 . 0)), X/Y in
  // cells relative to the text area (1 column = 1 line = 1 pixel); nil when
  // POS isn't on screen. corfu, company and posframe place popups by it.
  DEFUN("posn-at-point", (Opt<Value> pos, Opt<Value> w) -> Value {
    WindowObj* x = live_window(w.value_or(Qnil));
    if (!nilp(find_symbol_value(Q<"noninteractive">))) return Qnil;   // no display, as batch Emacs
    BufferObj* b = native_of<BufferObj>(x->contents);
    const int64_t p = pos && !nilp(*pos) ? xfixnum(funcall_lisp(Q<"+">, {*pos, make_fixnum(0)}))
                                         : (x->self == selected_win ? b->pt : marker_pos(x->pointm, 1));
    const int64_t s = marker_pos(x->start, 1);
    if (p < s || p > b->zv) return Qnil;
    int64_t y = 0;
    for (int64_t q = s; q < p; ++q)
      if (b->text[size_t(q - 1)] == U'\n') ++y;
    if (y >= xfixnum(funcall_lisp(Q<"window-body-height">, {x->self}))) return Qnil;
    // the column, as current-column counts it (tabs, wide characters)
    Value saved = current_buffer_value();
    GcRoot ks(saved);
    funcall_lisp(Q<"set-buffer">, {x->contents});
    const int64_t opt = b->pt;
    b->pt = p;
    int64_t col = 0;
    try {
      col = xfixnum(funcall_lisp(Q<"current-column">, {}));
    } catch (...) {
      b->pt = opt;
      funcall_lisp(Q<"set-buffer">, {saved});
      throw;
    }
    b->pt = opt;
    funcall_lisp(Q<"set-buffer">, {saved});
    col -= x->hscroll;
    Value xy = cons(make_fixnum(col), make_fixnum(y));
    GcRoot kxy(xy);
    return list({x->self, make_fixnum(p), xy, make_fixnum(0), Qnil, make_fixnum(p), xy, Qnil,
                 cons(make_fixnum(0), make_fixnum(0)), cons(make_fixnum(1), make_fixnum(0))});
  });
}

// Configurations are native objects; recognize them by dynamic type.
bool window_config_p(Value c) {
  if (!pvecp(c, PVec::Other)) return false;
  return dynamic_cast<WindowConfig*>(native_of<NativeObj>(c)) != nullptr;
}

std::string window_config_print_desc(Value c) { return window_config_p(c) ? "#<window-configuration>" : ""; }

}  // namespace el
