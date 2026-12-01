// editor/fields.cpp — text fields (editfns.c: find_field and friends).
#include "editor/buffer.hpp"
#include "prims/defun.hpp"

namespace el {

static Value call(Value fn, std::initializer_list<Value> args) { return funcall_lisp(fn, args); }
static Value char_prop(int64_t pos, Value prop) {
  return call(Q<"get-char-property">, {make_fixnum(pos), prop, Qnil});
}

static int64_t pos_or_point(Value pos) {
  return nilp(pos) ? current_buffer()->pt : position_arg(pos);
}

// Find the field around POS: *BEG / *END (either may be null).
static void find_field(Value posv, Value merge_at_boundary, Value beg_limit, int64_t* beg, Value end_limit,
                       int64_t* end) {
  BufferObj* b = current_buffer();
  int64_t pos = pos_or_point(posv);
  Value after_field = char_prop(pos, Q<"field">);
  // nil would be more obvious, but fails when the buffer starts with a
  // non-sticky field.
  Value before_field = pos > b->begv ? char_prop(pos - 1, Q<"field">) : after_field;
  bool at_field_start = false, at_field_end = false;
  if (nilp(merge_at_boundary)) {
    Value field = call(Q<"get-pos-property">, {make_fixnum(pos), Q<"field">, Qnil});
    if (!(field == after_field)) at_field_end = true;
    if (!(field == before_field)) at_field_start = true;
    // A nil field between non-nil text: a non-editable field (comint prompt),
    // not a zero-length one.
    if (nilp(field) && at_field_start && at_field_end) at_field_end = at_field_start = false;
  }
  if (beg) {
    if (at_field_start) {
      *beg = pos;
    } else {
      Value p = make_fixnum(pos);
      if (!nilp(merge_at_boundary) && before_field == Q<"boundary">)
        p = call(Q<"previous-single-char-property-change">, {p, Q<"field">, Qnil, beg_limit});
      p = call(Q<"previous-single-char-property-change">, {p, Q<"field">, Qnil, beg_limit});
      *beg = nilp(p) ? b->begv : xfixnum(p);
    }
  }
  if (end) {
    if (at_field_end) {
      *end = pos;
    } else {
      Value p = make_fixnum(pos);
      if (!nilp(merge_at_boundary) && after_field == Q<"boundary">)
        p = call(Q<"next-single-char-property-change">, {p, Q<"field">, Qnil, end_limit});
      p = call(Q<"next-single-char-property-change">, {p, Q<"field">, Qnil, end_limit});
      *end = nilp(p) ? b->zv : xfixnum(p);
    }
  }
}

EL_INIT_PRIO(init_fields, 200) {
  DEFUN("field-beginning", (Opt<Value> pos, Opt<Value> esc, Opt<Value> lim) -> int64_t {
    int64_t beg;
    find_field(pos.value_or(Qnil), esc.value_or(Qnil), lim.value_or(Qnil), &beg, Qnil, nullptr);
    return beg;
  });
  DEFUN("field-end", (Opt<Value> pos, Opt<Value> esc, Opt<Value> lim) -> int64_t {
    int64_t end;
    find_field(pos.value_or(Qnil), esc.value_or(Qnil), Qnil, nullptr, lim.value_or(Qnil), &end);
    return end;
  });
  DEFUN("field-string", (Opt<Value> pos) -> Value {
    int64_t beg, end;
    find_field(pos.value_or(Qnil), Qnil, Qnil, &beg, Qnil, &end);
    return call(Q<"buffer-substring">, {make_fixnum(beg), make_fixnum(end)});
  });
  DEFUN("field-string-no-properties", (Opt<Value> pos) -> Value {
    int64_t beg, end;
    find_field(pos.value_or(Qnil), Qnil, Qnil, &beg, Qnil, &end);
    return call(Q<"buffer-substring-no-properties">, {make_fixnum(beg), make_fixnum(end)});
  });
  DEFUN("delete-field", (Opt<Value> pos) -> Value {
    int64_t beg, end;
    find_field(pos.value_or(Qnil), Qnil, Qnil, &beg, Qnil, &end);
    if (beg != end) call(Q<"delete-region">, {make_fixnum(beg), make_fixnum(end)});
    return Qnil;
  });
  DEFUN("constrain-to-field",
        (Value new_pos, Value old_pos, Opt<Value> esc, Opt<Value> only_in_line, Opt<Value> inhibit) -> Value {
          BufferObj* b = current_buffer();
          int64_t orig_point = 0;
          if (nilp(new_pos)) {
            orig_point = b->pt;
            new_pos = make_fixnum(b->pt);
          }
          int64_t np = position_arg(new_pos), op = position_arg(old_pos);
          new_pos = make_fixnum(np);
          bool fwd = np > op;
          Value icp = inhibit.value_or(Qnil);
          Value ift = find_symbol_value(Q<"inhibit-field-text-motion">);
          // editfns.c tests the cheap conditions before any property lookup
          if (np == op || !(nilp(ift) || ift == Qunbound)) return new_pos;
          bool field_near = !nilp(char_prop(np, Q<"field">)) || !nilp(char_prop(op, Q<"field">)) ||
                            (np > b->begv && !nilp(char_prop(np - 1, Q<"field">))) ||
                            (op > b->begv && !nilp(char_prop(op - 1, Q<"field">)));
          if ((nilp(ift) || ift == Qunbound) && np != op && field_near &&
              (nilp(icp) || (nilp(call(Q<"get-pos-property">, {make_fixnum(op), icp, Qnil})) &&
                             (op <= b->begv || nilp(char_prop(op, icp)) || nilp(char_prop(op - 1, icp)))))) {
            Value escv = esc.value_or(Qnil);
            int64_t bound;
            if (fwd) find_field(make_fixnum(op), escv, Qnil, nullptr, new_pos, &bound);
            else find_field(make_fixnum(op), escv, new_pos, &bound, Qnil, nullptr);
            bool same_line = true;
            if (only_in_line && !nilp(*only_in_line)) {
              int64_t lo = std::min(np, bound), hi = std::max(np, bound);
              for (int64_t p = lo; p < hi; ++p)
                if (b->text[size_t(p - 1)] == U'\n') { same_line = false; break; }
            }
            if ((bound < np ? fwd : !fwd) && same_line) new_pos = make_fixnum(bound);
            if (orig_point && xfixnum(new_pos) != orig_point) call(Q<"goto-char">, {new_pos});
          }
          return new_pos;
        });
}

}  // namespace el
