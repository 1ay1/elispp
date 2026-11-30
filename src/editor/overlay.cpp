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

void overlays_adjust_insert(BufferObj* b, int64_t pos, int64_t n, bool before_markers) {
  for (Value v : b->overlays) {
    OverlayObj* o = native_of<OverlayObj>(v);
    bool empty = o->start == o->end;
    (void)empty;
    if (o->start > pos || (o->start == pos && (o->front_advance || before_markers))) o->start += n;
    if (o->end > pos || (o->end == pos && (o->rear_advance || before_markers))) o->end += n;
    if (o->end < o->start) o->start = o->end;
  }
}

void overlays_adjust_delete(BufferObj* b, int64_t from, int64_t to) {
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
  }
}

void overlays_detach_all(BufferObj* b) {
  for (Value v : b->overlays) {
    native_of<OverlayObj>(v)->buf = nullptr;
    native_of<OverlayObj>(v)->bufv = Qnil;
  }
  b->overlays.clear();
}

static void detach(Value v) {
  OverlayObj* o = native_of<OverlayObj>(v);
  if (o->buf) std::erase(o->buf->overlays, v);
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
  std::vector<Value> out;
  for (Value v : b->overlays) {
    OverlayObj* o = native_of<OverlayObj>(v);
    if ((o->start <= pos && pos < o->end) || (include_empty && o->start == pos && o->end == pos)) out.push_back(v);
  }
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
  for (Value v : b->overlays) {
    OverlayObj* o = native_of<OverlayObj>(v);
    if (o->start > pos && o->start < best) best = o->start;
    if (o->end > pos && o->end < best) best = o->end;
  }
  return best;
}
static int64_t previous_overlay_change(BufferObj* b, int64_t pos) {
  int64_t best = b->begv;
  for (Value v : b->overlays) {
    OverlayObj* o = native_of<OverlayObj>(v);
    if (o->start < pos && o->start > best) best = o->start;
    if (o->end < pos && o->end > best) best = o->end;
  }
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
    b->overlays.push_back(v);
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
    if (x->buf != b) {
      detach(o);
      x->buf = b;
      x->bufv = bv;
      b->overlays.push_back(o);
    }
    int64_t s = position_arg(beg), e = position_arg(end);
    if (s > e) std::swap(s, e);
    x->start = std::clamp<int64_t>(s, 1, b->z());
    x->end = std::clamp<int64_t>(e, 1, b->z());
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
    std::vector<Value> out;
    for (Value v : b->overlays) {
      OverlayObj* o = native_of<OverlayObj>(v);
      bool overlaps = s == e ? (o->start < s && o->end > s) : (o->start < e && o->end > s);
      bool empty_in = o->start == o->end && o->start >= s &&
                      (o->start < e || o->start == s || (o->start == e && e == b->zv));
      if (overlaps || empty_in) out.push_back(v);
    }
    return list_of(out);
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
