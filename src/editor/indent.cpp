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
  return pos > b->begv ? prev_newline(b, pos, b->begv) + 1 : pos;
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

// indent.c check_display_width: the column width of a `display' property
// starting at POS (its run ends at *ENDP), or -1.  (space :width/:align-to)
// and display strings; images count as unknown without a display engine.
static int64_t display_width(int64_t pos, int64_t col, int64_t* endp) {
  Value val = funcall_lisp(Q<"get-char-property">, {make_fixnum(pos), Q<"display">});
  if (nilp(val)) return -1;
  int64_t width = -1;
  Value plist = Qnil;
  if (consp(val) && XCAR(val) == Q<"space">) {
    plist = XCDR(val);
    auto pget = [&](Value k) { return funcall_lisp(Q<"plist-get">, {plist, k}); };
    Value prop = pget(Q<":width">);
    if (!(fixnump(prop) && xfixnum(prop) >= 0)) {
      Value rw = pget(Q<":relative-width">);
      if (fixnump(rw) && xfixnum(rw) >= 0) prop = rw;
    }
    if (fixnump(prop) && xfixnum(prop) >= 0) width = xfixnum(prop);
    else if (floatp(prop) && xfloat(prop) >= 0) width = int64_t(xfloat(prop) + 0.5);
    else {
      prop = pget(Q<":align-to">);
      if (fixnump(prop) && xfixnum(prop) >= col) width = xfixnum(prop) - col;
      else if (floatp(prop) && xfloat(prop) >= double(col)) width = int64_t(xfloat(prop) + 0.5) - col;
    }
  } else if (stringp(val)) {
    width = xfixnum(funcall_lisp(Q<"string-width">, {val}));
  }
  if (width < 0) return -1;
  // The end of the property's run (text property or overlay).
  Value e = funcall_lisp(Q<"next-single-char-property-change">, {make_fixnum(pos), Q<"display">});
  *endp = fixnump(e) ? xfixnum(e) : pos + 1;
  if (!nilp(plist) && !nilp(funcall_lisp(Q<"plist-get">, {plist, Q<":relative-width">})) &&
      current_buffer()->multibyte)
    width *= std::max<int64_t>(1, char_width(int64_t(current_buffer()->text[size_t(pos - 1)])));
  return width;
}

// Can nothing between FROM and its line's end (or END) be invisible, or shown
// as something else?  Asked of the line's runs and overlays once: asking at
// each character (it is asked twice there) was most of what a column cost in
// coloured text.
static bool shown_as_is(BufferObj* b, int64_t from, int64_t end) {
  if (const Value v = find_symbol_value(Q<"default-text-properties">); v != Qunbound && !nilp(v)) return false;
  // (font-lock has one in every buffer, for `face')
  if (const Value v = find_symbol_value(Q<"char-property-alias-alist">); consp(v) && (!nilp(assq_value(Q<"display">, v)) || !nilp(assq_value(Q<"invisible">, v))))
    return false;
  int64_t to = from;
  while (to < end && b->text[size_t(to - 1)] != U'\n') ++to;
  auto plain = [](Value plist) {
    for (Value l = plist; consp(l) && consp(XCDR(l)); l = XCDR(XCDR(l)))
      if (XCAR(l) == Q<"display"> || XCAR(l) == Q<"invisible"> || XCAR(l) == Q<"category">) return false;
    return true;
  };
  const auto& runs = buffer_props(b).runs;
  // (TO itself too: a run that begins there may be asked about)
  for (size_t i = runs.first_end_after(from - 1); i < runs.size() && runs.peek(i).start < to; ++i)
    if (!plain(runs.peek(i).plist)) return false;
  for (Value o : b->overlays) {
    const OverlayObj* ov = native_of<OverlayObj>(o);
    if (ov->start <= to && ov->end >= from && !plain(ov->plist)) return false;
  }
  return true;
}

// indent.c scan_for_column: scan from the start of POS's line to END or
// until the column reaches GOAL, whichever comes first.  Returns the
// position reached; COL/PREV_* get the column there and the position and
// column of the last character before it.
struct ColumnScan {
  int64_t pos, col, prev_pos, prev_col;
};
static ColumnScan scan_for_column(BufferObj* b, int64_t from, int64_t end, int64_t goal) {
  int64_t tw = tab_width();
  bool ctl = !nilp(find_symbol_value(Q<"ctl-arrow">));
  Value cip = find_symbol_value(Q<"column-ignore-props">);
  bool ignore_props = !nilp(cip) && cip != Qunbound;
  bool props = !ignore_props && has_props(b);
  Value dt = ignore_props ? Qnil : find_symbol_value(Q<"buffer-display-table">);
  if (dt == Qunbound) dt = Qnil;
  if (!ignore_props && nilp(dt)) {
    Value sdt = find_symbol_value(Q<"standard-display-table">);
    if (sdt != Qunbound) dt = sdt;
  }
  bool sel_disp = find_symbol_value(Q<"selective-display">) == Qt;
  if (props && shown_as_is(b, line_start(b, from), end)) props = false;
  int64_t scan = line_start(b, from), col = 0, prev_col = 0, prev_pos = scan;
  while (scan < end) {
    if (props) {
      int64_t q = skip_invisible(scan, end);
      if (q != scan) { scan = q; continue; }
    }
    if (col >= goal) break;
    prev_col = col;
    prev_pos = scan;
    if (props) {
      int64_t endp = scan;
      int64_t w = display_width(scan, col, &endp);
      if (w >= 0) {
        col += w;
        if (endp > scan) { scan = endp; continue; }
      }
    }
    int64_t c = int64_t(b->text[size_t(scan - 1)]);
    Value dv = Qnil;
    if (!nilp(dt) && pvecp(dt, PVec::CharTable)) dv = aref_value(dt, make_fixnum(c));
    if (vectorp(dv)) {
      bool stop = false;
      for (int64_t i = 0; i < xvector(dv)->size; ++i) {
        Value g = xvector(dv)->items()[i];
        int64_t gc = fixnump(g) ? (xfixnum(g) & 0x3FFFFF) : ' ';
        if (gc == '\n' || (gc == '\r' && sel_disp)) { stop = true; break; }
        if (gc == '\t') col = (col + tw) / tw * tw;
        else ++col;
      }
      if (stop) break;
    } else {
      if (c == '\n' || (c == '\r' && sel_disp)) break;
      col = advance(col, c, tw, ctl);
    }
    ++scan;
  }
  return {scan, col, prev_pos, prev_col};
}

static int64_t column_at(BufferObj* b, int64_t pos) {
  return scan_for_column(b, pos, pos, INT64_MAX).col;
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
    int64_t goal = column.get();
    ColumnScan s = scan_for_column(b, b->pt, b->zv, goal);
    b->pt = s.pos;
    int64_t col = s.col;
    // A tab made us overshoot: change it to spaces and scan through it again.
    if (force && !nilp(*force) && col > goal && s.prev_pos < b->pt &&
        b->text[size_t(s.prev_pos - 1)] == U'\t' && s.prev_col < goal) {
      b->pt = s.prev_pos;
      funcall_lisp(Q<"insert-char">, {make_fixnum(' '), make_fixnum(goal - s.prev_col), Qt});
      funcall_lisp(Q<"delete-region">, {make_fixnum(b->pt), make_fixnum(b->pt + 1)});
      int64_t goal_pt = b->pt;
      funcall_lisp(Q<"indent-to">, {make_fixnum(col)});
      b->pt = goal_pt;
      col = goal;
    }
    if (col < goal && force && *force == Qt) {
      funcall_lisp(Q<"indent-to">, {make_fixnum(goal)});
      col = goal;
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
    // Batch Emacs has no glyph matrices: indent.c vmotion/compute_motion
    // (editor/vmotion.cpp). A display host overrides vertical-motion.
    extern int64_t batch_vertical_motion(Value, Value);
    if (!nilp(find_symbol_value(Q<"noninteractive">))) return batch_vertical_motion(lines, window.value_or(Qnil));
    // Without a display, a screen line is a buffer line.  LINES may be
    // (COLS . LINES): then stop at column COLS of the target line.
    Value cols = Qnil;
    if (consp(lines)) {
      cols = XCAR(lines);
      lines = XCDR(lines);
      if (!numberp(cols)) wrong_type(Qnumberp, cols);
    }
    int64_t n = as<Fixnum>(lines).get();
    // Moves by buffer lines, like forward-line. (Batch Emacs, above, leaves
    // COLS unapplied; with a display it is where on the line to stop.)
    // The lines moved are the newlines crossed: forward-line reports a
    // partial last line as moved over, vertical-motion doesn't (term.el
    // relies on it to decide whether to add a line).
    BufferObj* cb = current_buffer();
    const int64_t from = cb->pt;
    (void)funcall_lisp(Q<"forward-line">, {make_fixnum(n)});
    const int64_t lo = std::min(from, cb->pt), hi = std::max(from, cb->pt);
    int64_t crossed = 0;
    for (int64_t p = lo; p < hi; ++p)
      if (cb->text[size_t(p - 1)] == U'\n') ++crossed;
    const int64_t to = cb->pt;   // the lines moved are counted to here: COLS stays on this one
    if (!nilp(cols)) {
      const double want = floatp(cols) ? xfloat(cols) : fixnump(cols) ? double(xfixnum(cols)) : 0;
      const int64_t goal = want > 0 ? int64_t(std::min(want, 1e9)) : 0;
      cb->pt = line_start(cb, cb->pt);
      const ColumnScan s = scan_for_column(cb, cb->pt, cb->zv, goal);
      cb->pt = s.col > goal ? s.prev_pos : s.pos;   // a wide character or a tab over COLS: before it
    }
    return to < from ? -crossed : crossed;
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
