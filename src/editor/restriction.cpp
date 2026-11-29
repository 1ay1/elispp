// editor/restriction.cpp — labeled restrictions (editfns.c):
// `with-restriction' / `without-restriction' via
// internal--labeled-narrow-to-region and internal--labeled-widen, and the
// narrow-to-region / widen behaviour inside them.
#include <algorithm>
#include "editor/buffer.hpp"
#include "gc/heap.hpp"
#include "prims/defun.hpp"

namespace el {

// ((BUF ((LABEL BEGV-MARKER ZV-MARKER) ... (outermost-restriction B Z))) ...)
static Value labeled_restrictions = Qnil;

static Value call(Value f, std::initializer_list<Value> a) { return funcall_lisp(f, a); }
static int64_t mpos(Value m) { return xfixnum(call(Q<"marker-position">, {m})); }

static void lr_remove(Value buf) {
  labeled_restrictions = call(Q<"delq">, {assq_value(buf, labeled_restrictions), labeled_restrictions});
}
static void lr_add(Value buf, Value restrictions) {
  labeled_restrictions = cons(list2(buf, restrictions), labeled_restrictions);
}
static Value lr_get_bound(Value buf, bool begv, bool outermost) {
  if (!native_of<BufferObj>(buf)->live) return Qnil;
  Value r = assq_value(buf, labeled_restrictions);
  if (nilp(r)) return Qnil;
  r = XCAR(XCDR(r));
  Value bounds = outermost ? cdr(assq_value(Q<"outermost-restriction">, r)) : XCDR(XCAR(r));
  return begv ? XCAR(bounds) : XCAR(XCDR(bounds));
}
static Value lr_peek_label(Value buf) {
  if (!native_of<BufferObj>(buf)->live) return Qnil;
  Value r = assq_value(buf, labeled_restrictions);
  if (nilp(r)) return Qnil;
  return XCAR(XCAR(XCAR(XCDR(r))));
}
static void lr_push(Value buf, Value restriction) {
  Value r = assq_value(buf, labeled_restrictions);
  if (nilp(r)) lr_add(buf, list1(restriction));
  else xcons(r)->cdr = list1(cons(restriction, XCAR(XCDR(r))));
}
static void lr_pop(Value buf) {
  Value r = assq_value(buf, labeled_restrictions);
  if (nilp(r)) return;
  if (lr_peek_label(buf) == Q<"outermost-restriction">) lr_remove(buf);
  else xcons(r)->cdr = list1(XCDR(XCAR(XCDR(r))));
}

// For save-restriction: snapshot and restore this buffer's labels.
Value labeled_restrictions_save() {
  Value buf = current_buffer_value();
  Value r = assq_value(buf, labeled_restrictions);
  if (!nilp(r)) r = XCAR(XCDR(r));
  return cons(buf, call(Q<"copy-sequence">, {r}));
}
void labeled_restrictions_restore(Value buf_and_restrictions) {
  Value buf = XCAR(buf_and_restrictions);
  lr_remove(buf);
  if (!nilp(XCDR(buf_and_restrictions))) lr_add(buf, XCDR(buf_and_restrictions));
}
void labeled_restrictions_remove_in_current_buffer() { lr_remove(current_buffer_value()); }

static void widen() {
  BufferObj* b = current_buffer();
  Value buf = current_buffer_value();
  Value label = lr_peek_label(buf);
  if (nilp(label)) {
    b->begv = 1;
    b->zv = b->z();
  } else {
    b->begv = mpos(lr_get_bound(buf, true, false));
    b->zv = mpos(lr_get_bound(buf, false, false));
    if (label == Q<"outermost-restriction">) lr_pop(buf);
  }
}

static void narrow_to_region(Value start, Value end) {
  BufferObj* b = current_buffer();
  int64_t s = position_arg(start), e = position_arg(end);
  if (e < s) std::swap(s, e);
  if (!(1 <= s && s <= e && e <= b->z())) args_out_of_range(start, end);
  Value buf = current_buffer_value();
  if (!nilp(lr_peek_label(buf))) {
    // Stay within the innermost labeled restriction.
    int64_t bv = mpos(lr_get_bound(buf, true, false)), zv = mpos(lr_get_bound(buf, false, false));
    s = std::clamp(s, bv, zv);
    e = std::clamp(e, bv, zv);
  }
  b->begv = s;
  b->zv = e;
  b->pt = std::clamp(b->pt, s, e);
}

EL_INIT_PRIO(init_restriction, 200) {
  staticpro(&labeled_restrictions);
  DEFUN("widen", () -> Value {
    widen();
    return Qnil;
  });
  DEFUN("narrow-to-region", (Value start, Value end) -> Value {
    narrow_to_region(start, end);
    return Qnil;
  });
  DEFUN("internal--labeled-narrow-to-region", (Value start, Value end, Value label) -> Value {
    Value buf = current_buffer_value();
    Value outer = list3(Q<"outermost-restriction">, call(Q<"point-min-marker">, {}),
                        call(Q<"copy-marker">, {call(Q<"point-max">, {}), Qt}));
    GcRoot keep(outer);
    narrow_to_region(start, end);
    if (nilp(lr_peek_label(buf))) lr_push(buf, outer);
    lr_push(buf, list3(label, call(Q<"point-min-marker">, {}), call(Q<"copy-marker">, {call(Q<"point-max">, {}), Qt})));
    return Qnil;
  });
  DEFUN("internal--labeled-widen", (Value label) -> Value {
    Value buf = current_buffer_value();
    if (lr_peek_label(buf) == label) lr_pop(buf);
    widen();
    return Qnil;
  });
}

}  // namespace el
