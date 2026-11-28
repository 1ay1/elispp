// editor/indent.cpp — columns and indentation (indent.c, text-only semantics).
//
// Columns count what a terminal would show: tabs to the next multiple of
// tab-width, control chars as ^X (2) or \NNN (4) depending on ctl-arrow,
// wide chars per char-width-table. Display properties that replace text are
// the display engine's business; a host may override current-column later.
#include "editor/buffer.hpp"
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

static int64_t column_at(BufferObj* b, int64_t pos) {
  int64_t tw = tab_width();
  bool ctl = !nilp(find_symbol_value(Q<"ctl-arrow">));
  int64_t col = 0;
  for (int64_t p = line_start(b, pos); p < pos; ++p) col = advance(col, int64_t(b->text[size_t(p - 1)]), tw, ctl);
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
    int64_t p = line_start(b, b->pt), col = 0, prev_col = 0;
    while (p < b->zv && col < column.get()) {
      char32_t c = b->text[size_t(p - 1)];
      if (c == U'\n') break;
      prev_col = col;
      col = advance(col, int64_t(c), tw, ctl);
      ++p;
    }
    b->pt = p;
    if (col > column.get() && force && *force == Qt && p > b->begv && b->text[size_t(p - 2)] == U'\t') {
      // Split the tab: replace it with spaces so point lands on COLUMN exactly.
      funcall_lisp(Q<"delete-char">, {make_fixnum(-1)});
      insert_spaces_to(prev_col, col);
      b->pt = b->pt - (col - column.get());
      return column.get();
    }
    if (col < column.get() && force && *force == Qt) {
      insert_spaces_to(col, column.get());
      return column.get();
    }
    return col;
  });
  DEFUN("line-number-display-width", (Opt<Value> pixelwise) -> int64_t { return 0; });
  DEFUN("vertical-motion", (Value lines, Opt<Value> window, Opt<Value> cur_col) -> int64_t {
    // Without a display, a screen line is a buffer line.
    int64_t n = fixnump(lines) ? xfixnum(lines) : as<Fixnum>(car(cdr(lines))).get();
    Value r = funcall_lisp(Q<"forward-line">, {make_fixnum(n)});
    return n - xfixnum(r);
  });
}

}  // namespace el
