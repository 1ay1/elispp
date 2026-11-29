// editor/indent.cpp — columns and indentation (indent.c, text-only semantics).
//
// Columns count what a terminal would show: tabs to the next multiple of
// tab-width, control chars as ^X (2) or \NNN (4) depending on ctl-arrow,
// wide chars per char-width-table. Display properties that replace text are
// the display engine's business; a host may override current-column later.
#include <algorithm>
#include "editor/buffer.hpp"
#include "editor/textprop.hpp"
#include "prims/defun.hpp"

namespace el {

int64_t char_width(int64_t c);

static int64_t tab_width() {
  Value v = find_symbol_value(Q<"tab-width">);
  int64_t w = fixnump(v) ? xfixnum(v) : 8;
  return w <= 0 || w > 1000 ? 8 : w;
}

static int64_t advance(int64_t col, int64_t c, int64_t tw, bool ctl_arrow) {
  if (c == '\t') return (col / tw + 1) * tw;
  if (c < 0x20 || c == 0x7F) return col + (ctl_arrow ? 2 : 4);
  return col + char_width(c);
}

static int64_t line_start(BufferObj* b, int64_t pos) {
  while (pos > b->begv && b->text[size_t(pos - 2)] != U'\n') --pos;
  return pos;
}

// TEXT_PROP_MEANS_INVISIBLE: 0 visible, 1 invisible, 2 invisible w/ ellipsis.
static int invisible_value(Value prop) {
  if (nilp(prop)) return 0;
  Value spec = find_symbol_value(Q<"buffer-invisibility-spec">);
  if (spec == Qt) return 1;
  for (Value l = spec; consp(l); l = cdr(l)) {
    Value e = car(l);
    if (e == prop) return 1;
    if (consp(e) && car(e) == prop) return nilp(cdr(e)) ? 1 : 2;
    if (consp(prop))
      for (Value q = prop; consp(q); q = cdr(q)) {
        if (e == car(q)) return 1;
        if (consp(e) && car(e) == car(q)) return nilp(cdr(e)) ? 1 : 2;
      }
  }
  return 0;
}

// If POS starts invisible text, return the end of that run (capped at END).
static int64_t skip_invisible(int64_t pos, int64_t end) {
  Value prop = funcall_lisp(Q<"get-char-property">, {make_fixnum(pos), Q<"invisible">});
  if (!invisible_value(prop)) return pos;
  Value n = funcall_lisp(Q<"next-single-char-property-change">, {make_fixnum(pos), Q<"invisible">, Qnil, make_fixnum(end)});
  return fixnump(n) ? std::min(xfixnum(n), end) : end;
}

static bool has_props(BufferObj* b) { return !buffer_props(b).empty() || !b->overlays.empty(); }

static int64_t column_at(BufferObj* b, int64_t pos) {
  int64_t tw = tab_width();
  bool ctl = !nilp(find_symbol_value(Q<"ctl-arrow">));
  bool props = has_props(b);
  int64_t col = 0;
  for (int64_t p = line_start(b, pos); p < pos;) {
    if (props) { int64_t q = skip_invisible(p, pos); if (q != p) { p = q; continue; } }
    col = advance(col, int64_t(b->text[size_t(p - 1)]), tw, ctl);
    ++p;
  }
  return col;
}

static void insert_spaces_to(int64_t from_col, int64_t to_col) {
  if (to_col <= from_col) return;
  bool tabs = !nilp(find_symbol_value(Q<"indent-tabs-mode">));
  int64_t tw = tab_width();
  std::string s;
  int64_t col = from_col;
  if (tabs)
    while ((col / tw + 1) * tw <= to_col) { s.push_back('\t'); col = (col / tw + 1) * tw; }
  s.append(size_t(to_col - col), ' ');
  funcall_lisp(Q<"insert-and-inherit">, {make_string(s, false)});
}

// Without a display engine a character cell is one pixel: the size of text
// is its widest line in columns by its number of lines (window_text_pixel_size
// on a terminal frame).
static Value text_pixel_size(BufferObj* b, int64_t from, int64_t to, Value xlim, Value ylim) {
  int64_t tw = tab_width();
  bool ctl = !nilp(find_symbol_value(Q<"ctl-arrow">));
  bool props = has_props(b);
  int64_t width = 0, col = 0, lines = 0;
  bool line_open = false;
  for (int64_t p = from; p < to;) {
    if (props) {
      int64_t q = skip_invisible(p, to);
      if (q != p) { p = q; continue; }
    }
    char32_t c = b->text[size_t(p - 1)];
    ++p;
    if (c == U'\n') {
      if (!line_open) ++lines;
      line_open = false;
      width = std::max(width, col);
      col = 0;
      continue;
    }
    if (!line_open) { ++lines; line_open = true; }
    col = advance(col, int64_t(c), tw, ctl);
  }
  width = std::max(width, col);
  if (fixnump(xlim)) width = std::min(width, xfixnum(xlim));
  if (fixnump(ylim)) lines = std::min(lines, xfixnum(ylim));
  return cons(make_fixnum(width), make_fixnum(lines));
}

EL_INIT(init_indent) {
  defvar_lisp("indent-tabs-mode", Qt);

  DEFUN("current-column", () -> int64_t {
    BufferObj* b = current_buffer();
    return column_at(b, b->pt);
  });
  DEFUN("current-indentation", () -> int64_t {
    BufferObj* b = current_buffer();
    int64_t tw = tab_width();
    int64_t col = 0;
    for (int64_t p = line_start(b, b->pt); p < b->zv; ++p) {
      char32_t c = b->text[size_t(p - 1)];
      if (c == U' ') ++col;
      else if (c == U'\t') col = (col / tw + 1) * tw;
      else break;
    }
    return col;
  });
  DEFUN("indent-to", (Int64 column, Opt<Value> minimum) -> int64_t {
    BufferObj* b = current_buffer();
    int64_t from = column_at(b, b->pt);
    int64_t mn = minimum ? as<Fixnum>(*minimum).get() : 0;
    int64_t to = std::max(column.get(), from + mn);
    insert_spaces_to(from, to);
    return to;
  });
  DEFUN("move-to-column", (Nat column, Opt<Value> force) -> int64_t {
    BufferObj* b = current_buffer();
    int64_t tw = tab_width();
    bool ctl = !nilp(find_symbol_value(Q<"ctl-arrow">));
    bool props = has_props(b);
    int64_t p = line_start(b, b->pt), col = 0, prev_col = 0;
    while (p < b->zv && col < column.get()) {
      if (props) { int64_t q = skip_invisible(p, b->zv); if (q != p) { p = q; continue; } }
      char32_t c = b->text[size_t(p - 1)];
      if (c == U'\n') break;
      prev_col = col;
      col = advance(col, int64_t(c), tw, ctl);
      ++p;
    }
    b->pt = p;
    if (col > column.get() && force && *force == Qt && p > b->begv && b->text[size_t(p - 2)] == U'\t') {
      // Split the tab: replace it with spaces so point lands on COLUMN exactly.
      b->pt = p - 1;
      funcall_lisp(Q<"insert-char">, {make_fixnum(' '), make_fixnum(column.get() - prev_col), Qt});
      funcall_lisp(Q<"delete-region">, {make_fixnum(b->pt), make_fixnum(b->pt + 1)});
      int64_t goal_pt = b->pt;
      insert_spaces_to(column.get(), col);
      b->pt = goal_pt;
      return column.get();
    }
    if (col < column.get() && force && *force == Qt) {
      insert_spaces_to(col, column.get());
      return column.get();
    }
    return col;
  });
  DEFUN("invisible-p", (Value pos_or_prop) -> Value {
    Value prop = pos_or_prop;
    if (!symbolp(pos_or_prop) && !consp(pos_or_prop))
      prop = funcall_lisp(Q<"get-char-property">, {pos_or_prop, Q<"invisible">});
    int v = invisible_value(prop);
    return v == 0 ? Qnil : v == 1 ? Qt : make_fixnum(2);
  });
  DEFUN("line-number-display-width", (Opt<Value> pixelwise) -> int64_t { return 0; });
  // xdisp.c, as on a text terminal (1 line = 1 pixel, no bidi reordering,
  // no continuation lines without a window). Hosts with a real display
  // redefine these.
  DEFUN("line-pixel-height", () -> int64_t { return 1; });
  DEFUN("current-bidi-paragraph-direction", (Opt<Value> buffer) -> Value {
    Value bv = buffer ? funcall_lisp(Q<"get-buffer">, {*buffer}) : current_buffer_value();
    Value d = nilp(bv) ? Qnil : funcall_lisp(Q<"buffer-local-value">, {Q<"bidi-paragraph-direction">, bv});
    return d == Q<"right-to-left"> ? d : Q<"left-to-right">;
  });
  DEFUN("display--line-is-continued-p", () -> Value { return Qnil; });
  DEFUN("vertical-motion", (Value lines, Opt<Value> window, Opt<Value> cur_col) -> int64_t {
    // Without a display, a screen line is a buffer line.
    int64_t n = fixnump(lines) ? xfixnum(lines) : as<Fixnum>(car(cdr(lines))).get();
    Value r = funcall_lisp(Q<"forward-line">, {make_fixnum(n)});
    return n - xfixnum(r);
  });
  DEFUN("buffer-text-pixel-size", (Opt<Value> buffer, Opt<Value> window, Opt<Value> xlim, Opt<Value> ylim) -> Value {
    Value bv = buffer ? funcall_lisp(Q<"get-buffer">, {*buffer}) : current_buffer_value();
    if (!pvecp(bv, PVec::Buffer)) wrong_type(Q<"bufferp">, buffer.value_or(Qnil));
    BufferObj* b = native_of<BufferObj>(bv);
    return text_pixel_size(b, b->begv, b->zv, xlim.value_or(Qnil), ylim.value_or(Qnil));
  });
  DEFUN("window-text-pixel-size", (Rest r) -> Value {
    Value window = r.n > 0 ? r[0] : Qnil;
    Value bv = funcall_lisp(Q<"window-buffer">, {window});
    BufferObj* b = native_of<BufferObj>(bv);
    auto pos = [&](int i, int64_t dflt) {
      Value v = r.n > i ? r[i] : Qnil;
      if (nilp(v) || v == Qt) return dflt;
      return std::clamp(position_arg(v), b->begv, b->zv);
    };
    int64_t from = pos(1, b->begv), to = pos(2, b->zv);
    if (from > to) std::swap(from, to);
    return text_pixel_size(b, from, to, r.n > 3 ? r[3] : Qnil, r.n > 4 ? r[4] : Qnil);
  });
}

}  // namespace el
