// editor/vmotion.cpp — indent.c compute_motion / vmotion: screen-line
// motion without glyph matrices. Batch Emacs's vertical-motion and
// compute-motion use exactly this: a text-terminal window (continuation
// glyph in the last column), tabs, control chars, wide chars, display
// tables, invisible text, overlay strings and selective display, but no
// display properties or line prefixes. Hosts with a display override
// vertical-motion.
#include <algorithm>
#include <climits>
#include "editor/buffer.hpp"
#include "prims/chartab.hpp"
#include "prims/defun.hpp"

namespace el {

int64_t char_width(int64_t c);

namespace {

struct Position {
  int64_t bufpos, hpos, vpos, prevhpos;
  bool contin;
};

BufferObj* cb() { return current_buffer(); }
int64_t fetch(int64_t pos) { return int64_t(cb()->text[size_t(pos - 1)]); }

int64_t sane_tab_width() {
  Value v = find_symbol_value(Q<"tab-width">);
  int64_t w = fixnump(v) ? xfixnum(v) : 8;
  return w <= 0 || w > 1000 ? 8 : w;
}

// TEXT_PROP_MEANS_INVISIBLE.
int prop_means_invisible(Value prop) {
  Value r = funcall_lisp(Q<"invisible-p">, {nilp(prop) ? Qnil : prop});
  if (nilp(prop)) return 0;
  return nilp(r) ? 0 : fixnump(r) ? 2 : 1;
}

// find_newline_no_quit (pos, -1): start of the line containing POS-1's
// newline search, i.e. the position after the previous newline (or BEGV).
int64_t line_beg_from(int64_t pos) {
  BufferObj* b = cb();
  while (pos > b->begv && fetch(pos - 1) != '\n') --pos;
  return pos;
}

// find_before_next_newline (pos, to, 1).
int64_t before_next_newline(int64_t pos, int64_t to) {
  while (pos < to && fetch(pos) != '\n') ++pos;
  return pos;
}

int64_t skip_invisible(int64_t pos, int64_t* next_boundary_p, int64_t to, Value window);

// indent.c position_indentation: invisible text is skipped; multibyte
// chars with the ` ' (space) category count as one column.
int64_t position_indentation(int64_t pos) {
  int64_t tw = sane_tab_width(), col = 0, next_boundary = pos;
  BufferObj* b = cb();
  for (;;) {
    if (pos >= b->zv) return col;
    if (pos == next_boundary) {
      pos = skip_invisible(pos, &next_boundary, b->zv, Qnil);
      if (pos >= b->zv) return col;
    }
    int64_t c = fetch(pos);
    if (c == ' ') ++col;
    else if (c == '\t') col += tw - col % tw;
    else if (c < 0x80 || !b->multibyte) {
      if (!b->multibyte && c == 0240) ++col;
      else return col;
    } else if (!nilp(funcall_lisp(Q<"aref">, {funcall_lisp(Q<"char-category-set">, {make_fixnum(c)}), make_fixnum(' ')}))) {
      ++col;
    } else {
      return col;
    }
    ++pos;
  }
}

// indent.c indented_beyond_p: POS is a line start; skip back over empty
// lines, then compare the indentation of the line found.
bool indented_beyond_p(int64_t pos, int64_t column) {
  BufferObj* b = cb();
  while (pos > b->begv && pos < b->zv && fetch(pos) == '\n') pos = line_beg_from(pos - 1);
  return position_indentation(pos) >= column;
}

// indent.c skip_invisible.
int64_t skip_invisible(int64_t pos, int64_t* next_boundary_p, int64_t to, Value window) {
  Value position = make_fixnum(pos), buffer = current_buffer_value();
  int64_t overlay_limit = xfixnum(funcall_lisp(Q<"next-overlay-change">, {position}));
  Value pl = funcall_lisp(Q<"next-property-change">, {position, buffer, Qt});
  int64_t proplimit = fixnump(pl) ? xfixnum(pl) : cb()->zv;
  if (overlay_limit < proplimit) proplimit = overlay_limit;
  if (proplimit > pos + 100 || proplimit >= to) {
    *next_boundary_p = proplimit;
  } else {
    proplimit = std::min(pos + 100, to);
    if (overlay_limit < proplimit) proplimit = overlay_limit;
    Value tmp = funcall_lisp(Q<"next-single-property-change">, {position, Q<"invisible">, buffer, make_fixnum(proplimit)});
    *next_boundary_p = fixnump(tmp) ? xfixnum(tmp) : proplimit;
  }
  bool in_window = !nilp(window) && pvecp(window, PVec::Window) &&
                   funcall_lisp(Q<"window-buffer">, {window}) == buffer;
  Value prop = funcall_lisp(Q<"get-char-property">, {position, Q<"invisible">, in_window ? window : buffer});
  int inv_p = prop_means_invisible(prop);
  if (nilp(window) ? inv_p == 1 : inv_p) return *next_boundary_p;
  return pos;
}

// buffer.c overlay_strings: total display width of the after-strings of
// overlays ending at POS and the before-strings of overlays starting there.
int64_t overlay_strings_width(int64_t pos, Value window) {
  BufferObj* b = cb();
  if (b->overlays.empty()) return 0;
  int64_t w = 0;
  Value ovs = funcall_lisp(Q<"overlays-in">, {make_fixnum(std::max(b->begv, pos - 1)), make_fixnum(std::min(b->zv, pos + 1))});
  for (Value l = ovs; consp(l); l = XCDR(l)) {
    Value ov = XCAR(l);
    int64_t s = xfixnum(funcall_lisp(Q<"overlay-start">, {ov})), e = xfixnum(funcall_lisp(Q<"overlay-end">, {ov}));
    if (e != pos && s != pos) continue;
    Value win = funcall_lisp(Q<"overlay-get">, {ov, Q<"window">});
    if (pvecp(win, PVec::Window) && win != window) continue;
    Value str;
    if (s == pos && stringp(str = funcall_lisp(Q<"overlay-get">, {ov, Q<"before-string">}))) {
      w += xfixnum(funcall_lisp(Q<"string-width">, {str}));
      if (s == e && stringp(str = funcall_lisp(Q<"overlay-get">, {ov, Q<"after-string">})))
        w += xfixnum(funcall_lisp(Q<"string-width">, {str}));
    } else if (e == pos && stringp(str = funcall_lisp(Q<"overlay-get">, {ov, Q<"after-string">}))) {
      w += xfixnum(funcall_lisp(Q<"string-width">, {str}));
    }
  }
  return w;
}

// window_display_table: the window's table, else the buffer's, else the
// standard one.
Value display_table(Value window) {
  Value t = pvecp(window, PVec::Window) ? funcall_lisp(Q<"window-display-table">, {window}) : Qnil;
  if (char_table_p(t)) return t;
  t = find_symbol_value(Q<"buffer-display-table">);
  if (char_table_p(t)) return t;
  t = find_symbol_value(Q<"standard-display-table">);
  return char_table_p(t) ? t : Qnil;
}

int64_t window_body_cols(Value window) {
  return xfixnum(funcall_lisp(Q<"window-body-width">, {window}));
}

// indent.c compute_motion (see there for the meaning of the arguments).
// Positions are characters; there is no width-run cache and no
// composition handling (both only affect speed or graphical displays).
Position compute_motion(int64_t from, int64_t fromvpos, int64_t fromhpos, bool did_motion, int64_t to,
                        int64_t tovpos, int64_t tohpos, int64_t width, int64_t hscroll, int64_t tab_offset,
                        Value window) {
  BufferObj* b = cb();
  int64_t hpos = fromhpos, vpos = fromvpos;
  int64_t tab_width = sane_tab_width();
  bool ctl_arrow = !nilp(find_symbol_value(Q<"ctl-arrow">));
  Value dp = display_table(window);
  Value sd = find_symbol_value(Q<"selective-display">);
  int64_t selective = fixnump(sd) ? xfixnum(sd) : (!nilp(sd) && sd != Qunbound) ? -1 : 0;
  int64_t selective_rlen = 0;
  if (selective && !nilp(dp)) {
    Value inv = funcall_lisp(Q<"char-table-extra-slot">, {dp, make_fixnum(4)});   // DISP_INVIS_VECTOR
    if (vectorp(inv)) selective_rlen = int64_t(xvector(inv)->size);
  }
  int64_t next_boundary = from;
  bool multibyte = b->multibyte;
  int64_t wide_column_end_hpos = 0;
  int64_t prev_pos, prev_hpos = 0, prev_vpos = 0, contin_hpos;
  int64_t prev_tab_offset;
  if (width < 0) width = window_body_cols(window) - 1;   // continuation glyph column
  const int64_t continuation_glyph_width = 1;
  int64_t pos = prev_pos = from;
  contin_hpos = 0;
  prev_tab_offset = tab_offset;
  int64_t c = 0;

  for (;;) {
    while (pos == next_boundary) {
      int64_t pos_here = pos;
      // Don't skip invisible if we are already at the margin.
      if (vpos > tovpos || (vpos == tovpos && hpos >= tohpos)) {
        if (contin_hpos && prev_hpos == 0 && hpos > tohpos &&
            (contin_hpos == width || wide_column_end_hpos > width)) {
          pos = prev_pos;
          hpos = prev_hpos;
          vpos = prev_vpos;
          tab_offset = prev_tab_offset;
        }
        break;
      }
      if (!did_motion) hpos += overlay_strings_width(pos, window);
      did_motion = false;
      if (pos >= to) break;
      int64_t newpos = skip_invisible(pos, &next_boundary, to, window);
      if (newpos >= to) {
        pos = std::min(to, newpos);
        goto after_loop;
      }
      if (newpos != pos_here) pos = newpos;
    }

    if (hpos > width) {
      int64_t total_width = width + continuation_glyph_width;
      bool truncate = false;
      Value tpw = find_symbol_value(Q<"truncate-partial-width-windows">);
      int64_t frame_cols = xfixnum(funcall_lisp(Q<"frame-width">, {}));
      if (!nilp(tpw) && tpw != Qunbound && total_width < frame_cols)
        truncate = fixnump(tpw) ? total_width < xfixnum(tpw) : true;
      Value tl = find_symbol_value(Q<"truncate-lines">);
      if (hscroll || truncate || (!nilp(tl) && tl != Qunbound)) {
        if (pos <= to) {
          pos = before_next_newline(pos, to);
          hpos = width;
          if (pos >= next_boundary) next_boundary = pos + 1;
          prev_hpos = width;
          prev_vpos = vpos;
          prev_tab_offset = tab_offset;
        }
      } else {
        prev_tab_offset = tab_offset;
        if (wide_column_end_hpos > width) {
          hpos -= prev_hpos;
          tab_offset += prev_hpos;
        } else {
          tab_offset += width;
          hpos -= width;
        }
        vpos++;
        contin_hpos = prev_hpos;
        prev_hpos = 0;
        prev_vpos = vpos;
      }
    }

    if (pos > to) {
      pos = prev_pos;
      hpos = prev_hpos;
      vpos = prev_vpos;
      tab_offset = prev_tab_offset;
      if (contin_hpos && prev_hpos == 0 && contin_hpos < width && !wide_column_end_hpos) {
        hpos = contin_hpos;
        vpos = vpos - 1;
      }
      break;
    }

    if (vpos > tovpos || (vpos == tovpos && hpos >= tohpos)) {
      if (contin_hpos && prev_hpos == 0 && hpos > tohpos &&
          (contin_hpos == width || wide_column_end_hpos > width)) {
        pos = prev_pos;
        hpos = prev_hpos;
        vpos = prev_vpos;
        tab_offset = prev_tab_offset;
      }
      break;
    }
    if (pos == b->zv) break;

    prev_hpos = hpos;
    prev_vpos = vpos;
    prev_pos = pos;
    wide_column_end_hpos = 0;

    {
      c = fetch(pos);
      pos++;
      Value charvec = Qnil;
      int64_t n = 1;
      // Display-table entries apply to single-byte chars (and in a
      // multibyte buffer only to ASCII; others go through the width path).
      bool mbchar = multibyte && c >= 0x80;
      if (!nilp(dp) && !mbchar) {
        Value v = xchartab(dp)->get(c);
        if (vectorp(v)) { charvec = v; n = int64_t(xvector(v)->size); }
      }
      for (int64_t i = 0; i < n; ++i) {
        if (vectorp(charvec)) {
          Value entry = xvector(charvec)->items()[i];
          c = fixnump(entry) ? (xfixnum(entry) & 0x3FFFFF) : ' ';
        }
        if (c >= 040 && c < 0177) {
          hpos++;
        } else if (c == '\t') {
          int64_t tem = (hpos + tab_offset + hscroll - (hscroll > 0)) % tab_width;
          if (tem < 0) tem += tab_width;
          hpos += tab_width - tem;
        } else if (c == '\n') {
          if (selective > 0 && indented_beyond_p(pos, selective)) {
            if (pos < to) {
              do {
                pos = before_next_newline(pos, to);
                if (pos < to) ++pos;
              } while (pos < to && indented_beyond_p(pos, selective));
              if (selective_rlen) {
                hpos += selective_rlen;
                if (hpos >= width) hpos = width;
              }
              --pos;
            }
          } else {
            vpos++;
            hpos = 0;
            hpos -= hscroll;
            if (hscroll > 0) hpos += continuation_glyph_width;
            tab_offset = 0;
          }
          contin_hpos = 0;
        } else if (c == '\r' && selective < 0) {
          if (pos < to) pos = before_next_newline(pos, to);
          if (pos > next_boundary) next_boundary = pos;
          if (selective_rlen) {
            hpos += selective_rlen;
            if (hpos >= width) hpos = width;
          }
        } else if (mbchar && !vectorp(charvec)) {
          // MULTIBYTE_BYTES_WIDTH: raw bytes show as \NNN; others per
          // char-width (or a display-table vector's length).
          int64_t mb_width;
          if (c >= 0x3FFF80) mb_width = 4;
          else {
            Value v = nilp(dp) ? Qnil : xchartab(dp)->get(c);
            mb_width = vectorp(v) ? int64_t(xvector(v)->size) : char_width(c);
          }
          if (mb_width > 1) wide_column_end_hpos = hpos + mb_width;
          hpos += mb_width;
        } else if (vectorp(charvec)) {
          ++hpos;
        } else {
          hpos += (ctl_arrow && c < 0200) ? 2 : 4;
        }
      }
    }
  }
after_loop:
  Position r;
  r.bufpos = pos;
  r.hpos = hpos;
  r.vpos = vpos;
  r.prevhpos = (contin_hpos && prev_hpos == 0) ? contin_hpos : prev_hpos;
  r.contin = contin_hpos && prev_hpos == 0;
  return r;
}

constexpr int64_t BIG = int64_t(1) << 15;   // 1 << (SHRT_WIDTH - 1)

// indent.c vmotion.
Position vmotion(int64_t from, int64_t vtarget, Value window) {
  BufferObj* b = cb();
  int64_t hscroll = xfixnum(funcall_lisp(Q<"window-hscroll">, {window}));
  int64_t vpos = 0, prevline;
  int64_t lmargin = hscroll > 0 ? 1 - hscroll : 0;
  Value sd = find_symbol_value(Q<"selective-display">);
  int64_t selective = fixnump(sd) ? std::max<int64_t>(-1, xfixnum(sd)) : (!nilp(sd) && sd != Qunbound) ? -1 : 0;
  Value text_prop_object =
      funcall_lisp(Q<"window-buffer">, {window}) == current_buffer_value() ? window : current_buffer_value();
  auto invisible_at = [&](int64_t p) {
    return prop_means_invisible(funcall_lisp(Q<"get-char-property">, {make_fixnum(p), Q<"invisible">, text_prop_object}));
  };
  Position pos{};
  if (vpos >= vtarget) {
    bool first = true;
    while ((vpos > vtarget || first) && from > b->begv) {
      prevline = line_beg_from(from - 1);
      while (prevline > b->begv &&
             ((selective > 0 && indented_beyond_p(prevline, selective)) || invisible_at(prevline - 1)))
        prevline = line_beg_from(prevline - 1);
      pos = compute_motion(prevline, 0, lmargin, false, from, BIG, BIG, -1, hscroll, 0, window);
      vpos -= pos.vpos;
      first = false;
      from = prevline;
    }
    if (vpos >= vtarget) return {from, lmargin, vpos, 0, false};
  }
  bool did_motion;
  if (from > b->begv && fetch(from - 1) != '\n') {
    prevline = line_beg_from(from);
    while (prevline > b->begv &&
           ((selective > 0 && indented_beyond_p(prevline, selective)) || invisible_at(prevline)))
      prevline = line_beg_from(prevline - 1);
    pos = compute_motion(prevline, 0, lmargin, false, from, BIG, BIG, -1, hscroll, 0, window);
    did_motion = true;
  } else {
    pos.hpos = lmargin;
    pos.vpos = 0;
    did_motion = false;
  }
  return compute_motion(from, vpos, pos.hpos, did_motion, b->zv, vtarget, -BIG, -1, hscroll, 0, window);
}

Value live_window_or_selected(Value w) {
  if (nilp(w)) return funcall_lisp(Q<"selected-window">, {});
  if (nilp(funcall_lisp(Q<"window-live-p">, {w}))) wrong_type(Q<"window-live-p">, w);
  return w;
}

}  // namespace

// Batch vertical-motion (indent.c Fvertical_motion, noninteractive).
int64_t batch_vertical_motion(Value lines, Value window) {
  if (consp(lines)) {
    if (!numberp(XCAR(lines))) wrong_type(Qnumberp, XCAR(lines));
    lines = XCDR(lines);
  }
  int64_t n = as<Fixnum>(lines).get();
  window = live_window_or_selected(window);
  // The window temporarily shows the current buffer (restore_window_buffer).
  Value wbuf = funcall_lisp(Q<"window-buffer">, {window});
  GcRoot kw(wbuf);
  bool swap = wbuf != current_buffer_value();
  Value saved_pt = Qnil;
  GcRoot ks(saved_pt);
  if (swap) {
    saved_pt = funcall_lisp(Q<"window-point">, {window});
    funcall_lisp(Q<"set-window-buffer">, {window, current_buffer_value(), Qt});
  }
  Position p;
  try {
    p = vmotion(cb()->pt, n, window);
  } catch (...) {
    if (swap) funcall_lisp(Q<"set-window-buffer">, {window, wbuf, Qt});
    throw;
  }
  if (swap) {
    BufferObj* b = cb();
    funcall_lisp(Q<"set-window-buffer">, {window, wbuf, Qt});
    if (funcall_lisp(Q<"buffer-live-p">, {wbuf}) != Qnil && fixnump(saved_pt))
      funcall_lisp(Q<"set-window-point">, {window, saved_pt});
    (void)b;
  }
  cb()->pt = std::clamp(p.bufpos, cb()->begv, cb()->zv);
  return p.vpos;
}

EL_INIT_PRIO(init_vmotion, 210) {
  DEFUN("compute-motion", (Value from, Value frompos, Value to, Value topos, Value width, Value offsets,
                           Value window) -> Value {
    int64_t f = position_arg(from), t = position_arg(to);
    if (!consp(frompos)) wrong_type(Qconsp, frompos);
    check_fixnum(XCAR(frompos));
    check_fixnum(XCDR(frompos));
    if (!nilp(topos)) {
      if (!consp(topos)) wrong_type(Qconsp, topos);
      check_fixnum(XCAR(topos));
      check_fixnum(XCDR(topos));
    }
    if (!nilp(width)) check_fixnum(width);
    int64_t hscroll = 0, tab_offset = 0;
    if (!nilp(offsets)) {
      if (!consp(offsets)) wrong_type(Qconsp, offsets);
      check_fixnum(XCAR(offsets));
      check_fixnum(XCDR(offsets));
      hscroll = xfixnum(XCAR(offsets));
      tab_offset = xfixnum(XCDR(offsets));
      if (hscroll < 0 || tab_offset < 0 || tab_offset > INT_MAX) args_out_of_range(XCAR(offsets), XCDR(offsets));
    }
    Value w = live_window_or_selected(window);
    BufferObj* b = cb();
    if (f < b->begv || f > b->zv) xsignal3(Qargs_out_of_range, from, make_fixnum(b->begv), make_fixnum(b->zv));
    if (t < b->begv || t > b->zv) xsignal3(Qargs_out_of_range, to, make_fixnum(b->begv), make_fixnum(b->zv));
    int64_t tov = nilp(topos) ? xfixnum(funcall_lisp(Q<"window-body-height">, {w})) : xfixnum(XCDR(topos));
    int64_t toh = nilp(topos) ? window_body_cols(w) - 1 : xfixnum(XCAR(topos));
    Position p = compute_motion(f, xfixnum(XCDR(frompos)), xfixnum(XCAR(frompos)), false, t, tov, toh,
                                nilp(width) ? -1 : xfixnum(width), hscroll, tab_offset, w);
    return list({make_fixnum(p.bufpos), make_fixnum(p.hpos), make_fixnum(p.vpos), make_fixnum(p.prevhpos),
                 p.contin ? Qt : Qnil});
  });
}

}  // namespace el
