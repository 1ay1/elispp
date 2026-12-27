// editor/overlay.cpp — overlays and char-property navigation.
#include <algorithm>
#include "editor/buffer.hpp"
#include "elispp/elispp.hpp"
#include "prims/defun.hpp"

namespace el {

Value textget(Value plist, Value prop);

static OverlayObj* ov(Value v) { return as<OverlayObj>(v).ptr(); }

static void notify_overlay(OverlayObj* o, int64_t a, int64_t b) {
  if (!o->buf || !o->buf->watched || a >= b) return;
  for (elispp::BufferObserver* obs : elispp::buffer_observers()) obs->on_change({o->buf, a, b, b});
}

std::string overlay_print_desc(Value v) {
  OverlayObj* o = native_of<OverlayObj>(v);
  if (!o->buf || !o->buf->live) return "#<overlay in no buffer>";
  return "#<overlay from " + std::to_string(o->start) + " to " + std::to_string(o->end) + " in " +
         std::string(xstring(o->buf->name)->sv()) + ">";
}

// ---------------------------------------------------------------- the index
static OverlayObj* O(Value v) { return native_of<OverlayObj>(v); }
static bool start_less(Value a, Value b) { return O(a)->start != O(b)->start ? O(a)->start < O(b)->start : O(a)->seq < O(b)->seq; }
static bool end_less(Value a, Value b) { return O(a)->end != O(b)->end ? O(a)->end < O(b)->end : O(a)->seq < O(b)->seq; }

/// B's overlays in order of start and of end, as they are now.
static BufferObj::OverlayIndex& indexed(BufferObj* b) {
  auto& x = b->ovx;
  if (x.state == 2) return x;
  if (x.state == 0) {
    uint64_t seq = 0;
    for (Value v : b->overlays) O(v)->seq = ++seq;
    b->overlay_seq = seq;
    x.by_start = b->overlays;
    x.by_end = b->overlays;
    std::sort(x.by_start.begin(), x.by_start.end(), start_less);
    std::sort(x.by_end.begin(), x.by_end.end(), end_less);
  } else if (x.state == 1) {   // text came or went: every place moved the same way, and the order nearly always holds
    if (!std::is_sorted(x.by_start.begin(), x.by_start.end(), start_less)) std::sort(x.by_start.begin(), x.by_start.end(), start_less);
    if (!std::is_sorted(x.by_end.begin(), x.by_end.end(), end_less)) std::sort(x.by_end.begin(), x.by_end.end(), end_less);
  }
  x.max_end.resize(x.by_start.size());
  int64_t far = 0;
  for (size_t i = 0; i < x.by_start.size(); ++i) x.max_end[i] = far = std::max(far, O(x.by_start[i])->end);
  x.state = 2;
  return x;
}
// One overlay coming, going or moving right after a question keeps the index
// (two small insertions); a second change with no question between means
// many are (a checker's marks all taken down): the index is made again when
// next asked.
static bool index_erase(BufferObj* b, Value v) {   // V as it is placed now; false: the index is stale
  auto& x = b->ovx;
  if (x.state != 2) { x.state = 0; return false; }
  const auto drop = [&](std::vector<Value>& in, bool (*less)(Value, Value)) {
    const auto it = std::lower_bound(in.begin(), in.end(), v, less);
    if (it == in.end() || !(*it == v)) return false;
    in.erase(it);
    return true;
  };
  x.state = drop(x.by_start, start_less) && drop(x.by_end, end_less) ? 3 : 0;
  return x.state == 3;
}
static void index_insert(BufferObj* b, Value v, bool kept) {   // KEPT: the index was in order but for V
  auto& x = b->ovx;
  if (!kept) { x.state = 0; return; }
  x.by_start.insert(std::upper_bound(x.by_start.begin(), x.by_start.end(), v, start_less), v);
  x.by_end.insert(std::upper_bound(x.by_end.begin(), x.by_end.end(), v, end_less), v);
  x.state = 3;
}
static bool hook_property(Value prop) {
  return prop == Q<"modification-hooks"> || prop == Q<"insert-in-front-hooks"> || prop == Q<"insert-behind-hooks">;
}
/// V joins B's overlays (it has its place already).
static void attach(BufferObj* b, Value v) {
  for (Value l = O(v)->plist; consp(l) && consp(XCDR(l)); l = XCDR(XCDR(l)))
    if (hook_property(XCAR(l))) b->overlay_hooks = true;
  b->overlays.push_back(v);
  O(v)->seq = ++b->overlay_seq;
  index_insert(b, v, b->ovx.state == 2);
}
/// The overlays of B that begin at or before HI and reach LO or further, oldest first.
template <class Keep>
static std::vector<Value> overlays_within(BufferObj* b, int64_t lo, int64_t hi, Keep keep) {
  std::vector<Value> out;
  if (b->overlays.empty()) return out;
  auto& x = indexed(b);
  size_t k = size_t(std::upper_bound(x.by_start.begin(), x.by_start.end(), hi, [](int64_t p, Value v) { return p < O(v)->start; }) -
                    x.by_start.begin());
  while (k-- > 0 && x.max_end[k] >= lo)
    if (keep(O(x.by_start[k]))) out.push_back(x.by_start[k]);
  std::sort(out.begin(), out.end(), [](Value a, Value c) { return O(a)->seq < O(c)->seq; });
  return out;
}
std::vector<Value> overlays_touching(BufferObj* b, int64_t start, int64_t end, bool insertion) {
  const auto touches = [&](OverlayObj* o) {
    return insertion ? !(o->end < start || o->start > end) : !(o->end <= start || o->start >= end);
  };
  if (b->ovx.state == 2) return overlays_within(b, start, end, touches);
  // (asked before every change of the text, which unsettles the index each
  // time: while typing, one look at each overlay is less than setting it right)
  std::vector<Value> out;
  for (Value v : b->overlays) if (touches(O(v))) out.push_back(v);
  return out;
}

void overlays_adjust_insert(BufferObj* b, int64_t pos, int64_t n, bool before_markers) {
  if (b->ovx.state >= 2) b->ovx.state = 1;
  for (Value v : b->overlays) {
    OverlayObj* o = native_of<OverlayObj>(v);
    bool empty = o->start == o->end;
    (void)empty;
    if (o->end < pos) continue;   // (wholly before what came: where it was)
    if (o->start > pos || (o->start == pos && (o->front_advance || before_markers))) o->start += n;
    if (o->end > pos || (o->end == pos && (o->rear_advance || before_markers))) o->end += n;
    if (o->end < o->start) o->start = o->end;
  }
}

void overlays_adjust_delete(BufferObj* b, int64_t from, int64_t to) {
  if (b->ovx.state >= 2) b->ovx.state = 1;
  int64_t n = to - from;
  std::vector<Value> evaporated;
  for (Value v : b->overlays) {
    OverlayObj* o = native_of<OverlayObj>(v);
    auto map = [&](int64_t p) { return p <= from ? p : p >= to ? p - n : from; };
    o->start = map(o->start);
    o->end = map(o->end);
    if (o->start == o->end && !nilp(textget(o->plist, Q<"evaporate">))) evaporated.push_back(v);
  }
  for (Value v : evaporated) {
    native_of<OverlayObj>(v)->buf = nullptr;
    native_of<OverlayObj>(v)->bufv = Qnil;
    std::erase(b->overlays, v);
    b->ovx.state = 0;
  }
}

void overlays_detach_all(BufferObj* b) {
  for (Value v : b->overlays) {
    native_of<OverlayObj>(v)->buf = nullptr;
    native_of<OverlayObj>(v)->bufv = Qnil;
  }
  b->overlays.clear();
  b->ovx = {};
  b->overlay_hooks = false;
}

static void detach(Value v) {
  OverlayObj* o = native_of<OverlayObj>(v);
  if (o->buf) {
    index_erase(o->buf, v);
    // (the list is in the order the overlays came, which each one's SEQ says:
    // found by that, not by going through them all)
    auto& all = o->buf->overlays;
    const auto it = std::lower_bound(all.begin(), all.end(), o->seq, [](Value x, uint64_t seq) { return O(x)->seq < seq; });
    if (it != all.end() && *it == v) all.erase(it);
    else std::erase(all, v);
  }
  o->buf = nullptr;
  o->bufv = Qnil;
}

static int64_t priority_of(OverlayObj* o) {
  Value p = textget(o->plist, Q<"priority">);
  if (fixnump(p)) return xfixnum(p);
  if (consp(p) && fixnump(car(p))) return xfixnum(car(p));
  return 0;
}

// Overlays covering POS, sorted by decreasing priority (Emacs's sort_overlays:
// higher priority first; for ties, the one starting later wins).
static std::vector<Value> overlays_covering(BufferObj* b, int64_t pos, bool include_empty) {
  std::vector<Value> out = overlays_within(b, pos, pos, [&](OverlayObj* o) {
    return (o->start <= pos && pos < o->end) || (include_empty && o->start == pos && o->end == pos);
  });
  std::stable_sort(out.begin(), out.end(), [](Value a, Value c) {
    OverlayObj *x = native_of<OverlayObj>(a), *y = native_of<OverlayObj>(c);
    int64_t px = priority_of(x), py = priority_of(y);
    if (px != py) return px > py;
    if (x->start != y->start) return x->start > y->start;
    return x->end < y->end;
  });
  return out;
}

Value overlay_char_property(BufferObj* b, int64_t pos, Value prop, Value* which, Value window) {
  for (Value v : overlays_covering(b, pos, false)) {
    OverlayObj* o = native_of<OverlayObj>(v);
    // textprop.c: with a WINDOW object, an overlay whose `window' property
    // names another window doesn't apply.
    if (!nilp(window)) {
      Value ow = textget(o->plist, Q<"window">);
      if (!nilp(ow) && !(ow == window)) continue;
    }
    Value val = textget(o->plist, prop);
    bool found = false;
    for (Value l = o->plist; consp(l) && consp(XCDR(l)); l = XCDR(XCDR(l)))
      if (XCAR(l) == prop) { found = true; break; }
    if (found || !nilp(val)) {
      *which = v;
      return val;
    }
  }
  *which = Qnil;
  return Qnil;
}

static BufferObj* buf_arg(Value b) {
  return nilp(b) ? current_buffer() : as<BufferObj>(b).ptr();
}

static int64_t next_overlay_change(BufferObj* b, int64_t pos) {
  int64_t best = b->zv;
  if (b->overlays.empty()) return best;
  auto& x = indexed(b);
  const auto s = std::upper_bound(x.by_start.begin(), x.by_start.end(), pos, [](int64_t p, Value v) { return p < O(v)->start; });
  if (s != x.by_start.end()) best = std::min(best, O(*s)->start);
  const auto e = std::upper_bound(x.by_end.begin(), x.by_end.end(), pos, [](int64_t p, Value v) { return p < O(v)->end; });
  if (e != x.by_end.end()) best = std::min(best, O(*e)->end);
  return best;
}
static int64_t previous_overlay_change(BufferObj* b, int64_t pos) {
  int64_t best = b->begv;
  if (b->overlays.empty()) return best;
  auto& x = indexed(b);
  const auto s = std::lower_bound(x.by_start.begin(), x.by_start.end(), pos, [](Value v, int64_t p) { return O(v)->start < p; });
  if (s != x.by_start.begin()) best = std::max(best, O(*(s - 1))->start);
  const auto e = std::lower_bound(x.by_end.begin(), x.by_end.end(), pos, [](Value v, int64_t p) { return O(v)->end < p; });
  if (e != x.by_end.begin()) best = std::max(best, O(*(e - 1))->end);
  return best;
}

static Value list_of(const std::vector<Value>& v) {
  Value r = Qnil;
  for (size_t i = v.size(); i-- > 0;) r = cons(v[i], r);
  return r;
}

EL_INIT(init_overlay) {
  DEFUN("overlayp", (Value o) -> bool { return is<OverlayObj>(o); });
  DEFUN("make-overlay", (Value beg, Value end, Opt<Value> buffer, Opt<Value> fa, Opt<Value> ra) -> Value {
    Value bv = buffer && !nilp(*buffer) ? as<BufferObj>(*buffer).value() : current_buffer_value();
    BufferObj* b = native_of<BufferObj>(bv);
    if (!b->live) error("Attempt to create an overlay in a dead buffer");
    int64_t s = position_arg(beg), e = position_arg(end);
    if (s > e) std::swap(s, e);
    s = std::clamp<int64_t>(s, 1, b->z());
    e = std::clamp<int64_t>(e, 1, b->z());
    auto* o = new OverlayObj;
    o->buf = b;
    o->bufv = bv;
    o->start = s;
    o->end = e;
    o->front_advance = fa && !nilp(*fa);
    o->rear_advance = ra && !nilp(*ra);
    Value v = make_native(PVec::Overlay, o);
    attach(b, v);
    return v;
  });
  DEFUN("overlay-start", (Value o) -> Value { return ov(o)->buf ? make_fixnum(ov(o)->start) : Qnil; });
  DEFUN("overlay-end", (Value o) -> Value { return ov(o)->buf ? make_fixnum(ov(o)->end) : Qnil; });
  DEFUN("overlay-buffer", (Value o) -> Value { return ov(o)->buf ? ov(o)->bufv : Qnil; });
  DEFUN("overlay-properties", (Value o) -> Value { return funcall_lisp(Q<"copy-sequence">, {ov(o)->plist}); });
  DEFUN("overlay-get", (Value o, Value prop) -> Value { return textget(ov(o)->plist, prop); });
  DEFUN("overlay-put", (Value o, Value prop, Value val) -> Value {
    OverlayObj* x = ov(o);
    bool done = false;
    for (Value l = x->plist; consp(l) && consp(XCDR(l)); l = XCDR(XCDR(l)))
      if (XCAR(l) == prop) { xcons(XCDR(l))->car = val; done = true; break; }
    if (!done) x->plist = funcall_lisp(Q<"nconc">, {x->plist, list2(prop, val)});
    if (x->buf && hook_property(prop)) x->buf->overlay_hooks = true;
    notify_overlay(x, x->start, x->end);
    if (prop == Q<"evaporate"> && !nilp(val) && x->start == x->end) detach(o);
    return val;
  });
  DEFUN("delete-overlay", (Value o) -> Value {
    OverlayObj* x = ov(o);
    notify_overlay(x, x->start, x->end);
    detach(o);
    return Qnil;
  });
  DEFUN("move-overlay", (Value o, Value beg, Value end, Opt<Value> buffer) -> Value {
    OverlayObj* x = ov(o);
    Value bv = buffer ? as<BufferObj>(*buffer).value() : (x->buf ? x->bufv : current_buffer_value());
    BufferObj* b = native_of<BufferObj>(bv);
    notify_overlay(x, x->start, x->end);
    const bool comes = x->buf != b;
    if (comes) {
      detach(o);
      x->buf = b;
      x->bufv = bv;
    }
    const bool kept = !comes && index_erase(b, o);
    int64_t s = position_arg(beg), e = position_arg(end);
    if (s > e) std::swap(s, e);
    x->start = std::clamp<int64_t>(s, 1, b->z());
    x->end = std::clamp<int64_t>(e, 1, b->z());
    if (comes) attach(b, o);
    else index_insert(b, o, kept);
    notify_overlay(x, x->start, x->end);
    if (x->start == x->end && !nilp(textget(x->plist, Q<"evaporate">))) detach(o);
    return o;
  });
  DEFUN("overlays-at", (Value pos, Opt<Value> sorted) -> Value {
    std::vector<Value> v = overlays_covering(current_buffer(), position_arg(pos), false);
    if (!sorted) std::reverse(v.begin(), v.end());
    return list_of(v);
  });
  DEFUN("overlays-in", (Value beg, Value end) -> Value {
    BufferObj* b = current_buffer();
    int64_t s = position_arg(beg), e = position_arg(end);
    if (s > e) std::swap(s, e);
    return list_of(overlays_within(b, s, e, [&](OverlayObj* o) {
      bool overlaps = s == e ? (o->start < s && o->end > s) : (o->start < e && o->end > s);
      bool empty_in = o->start == o->end && o->start >= s &&
                      (o->start < e || o->start == s || (o->start == e && e == b->zv));
      return overlaps || empty_in;
    }));
  });
  DEFUN("next-overlay-change", (Value pos) -> int64_t { return next_overlay_change(current_buffer(), position_arg(pos)); });
  DEFUN("previous-overlay-change", (Value pos) -> int64_t {
    return previous_overlay_change(current_buffer(), position_arg(pos));
  });
  DEFUN("overlay-lists", () -> Value {
    Value l = list_of(current_buffer()->overlays);
    return nilp(l) ? cons(Qnil, Qnil) : cons(l, Qnil);
  });
  DEFUN("overlay-recenter", (Value pos) -> Value { return Qnil; });
  DEFUN("delete-all-overlays", (Opt<Value> buffer) -> Value {
    overlays_detach_all(buf_arg(buffer.value_or(Qnil)));
    return Qnil;
  });
  DEFUN("next-char-property-change", (Value pos, Opt<Value> limit) -> Value {
    BufferObj* b = current_buffer();
    int64_t p = position_arg(pos);
    int64_t lim = limit ? position_arg(*limit) : b->zv;
    Value t = funcall_lisp(Q<"next-property-change">, {pos, Qnil, make_fixnum(lim)});
    int64_t q = std::min(fixnump(t) ? xfixnum(t) : lim, next_overlay_change(b, p));
    return make_fixnum(std::min(q, lim));
  });
  DEFUN("previous-char-property-change", (Value pos, Opt<Value> limit) -> Value {
    BufferObj* b = current_buffer();
    int64_t p = position_arg(pos);
    int64_t lim = limit ? position_arg(*limit) : b->begv;
    Value t = funcall_lisp(Q<"previous-property-change">, {pos, Qnil, make_fixnum(lim)});
    int64_t q = std::max(fixnump(t) ? xfixnum(t) : lim, previous_overlay_change(b, p));
    return make_fixnum(std::max(q, lim));
  });
  DEFUN("next-single-char-property-change", (Value pos, Value prop, Opt<Value> object, Opt<Value> limit) -> Value {
    Value obj = object.value_or(Qnil);
    if (stringp(obj)) {
      Value r = funcall_lisp(Q<"next-single-property-change">, {pos, prop, obj, limit.value_or(Qnil)});
      return nilp(r) ? (limit ? *limit : make_fixnum(xstring(obj)->size)) : r;
    }
    Value saved = current_buffer_value();
    if (!nilp(obj)) funcall_lisp(Q<"set-buffer">, {obj});
    BufferObj* b = current_buffer();
    int64_t lim = limit ? std::min(position_arg(*limit), b->zv) : b->zv;
    int64_t p = position_arg(pos);
    Value r;
    if (p >= lim) r = make_fixnum(lim);
    else {
      Value here = funcall_lisp(Q<"get-char-property">, {make_fixnum(p), prop});
      int64_t q = p;
      for (;;) {
        Value n = funcall_lisp(Q<"next-char-property-change">, {make_fixnum(q), make_fixnum(lim)});
        q = xfixnum(n);
        if (q >= lim) { q = lim; break; }
        if (!(funcall_lisp(Q<"get-char-property">, {make_fixnum(q), prop}) == here)) break;
      }
      r = make_fixnum(q);
    }
    funcall_lisp(Q<"set-buffer">, {saved});
    return r;
  });
  DEFUN("previous-single-char-property-change", (Value pos, Value prop, Opt<Value> object, Opt<Value> limit) -> Value {
    Value obj = object.value_or(Qnil);
    if (stringp(obj)) {
      Value r = funcall_lisp(Q<"previous-single-property-change">, {pos, prop, obj, limit.value_or(Qnil)});
      return nilp(r) ? (limit ? *limit : make_fixnum(0)) : r;
    }
    Value saved = current_buffer_value();
    if (!nilp(obj)) funcall_lisp(Q<"set-buffer">, {obj});
    BufferObj* b = current_buffer();
    int64_t lim = limit ? std::max(position_arg(*limit), b->begv) : b->begv;
    int64_t p = position_arg(pos);
    Value r;
    if (p <= lim) r = make_fixnum(lim);
    else {
      Value here = funcall_lisp(Q<"get-char-property">, {make_fixnum(p - 1), prop});
      int64_t q = p;
      for (;;) {
        Value n = funcall_lisp(Q<"previous-char-property-change">, {make_fixnum(q), make_fixnum(lim)});
        q = xfixnum(n);
        if (q <= lim) { q = lim; break; }
        if (!(funcall_lisp(Q<"get-char-property">, {make_fixnum(q - 1), prop}) == here)) break;
      }
      r = make_fixnum(q);
    }
    funcall_lisp(Q<"set-buffer">, {saved});
    return r;
  });
}

}  // namespace el
