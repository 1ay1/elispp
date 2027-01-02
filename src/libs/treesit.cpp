// libs/treesit.cpp — treesit.c: tree-sitter integration, part 1: language
// loading, line/column tracking, change recording, visible-region syncing,
// parsers and nodes. Queries, predicates, search and navigation are in
// treesit_query.cpp.
//
// Tree-sitter byte offsets are Emacs-internal multibyte bytes relative to
// the parser's visible_beg, as in Emacs; buffers store chars, so
// buf_charpos_to_bytepos/buf_bytepos_to_charpos convert through a per-buffer
// anchor cache.
#include <chrono>
#include <dlfcn.h>
#include <algorithm>
#include <cstring>
#include <functional>
#include "core/chars.hpp"
#include "core/parallel.hpp"
#include "libs/treesit.hpp"
#include "prims/defun.hpp"

namespace el {

void define_error(Value sym, const char* msg, std::initializer_list<Value> parents);   // runtime/control.cpp

// ------------------------------------------------------------ char <-> byte
// buffer.h buf_charpos_to_bytepos: scan from the nearest of BEG, the cached
// anchor and Z (all positions 1-based; bytes are internal multibyte bytes).
static int64_t char_len(const BufferObj* b, int64_t pos) {
  int64_t c = int64_t(b->text[size_t(pos - 1)]);
  return b->multibyte ? char_bytes(c) : 1;
}
static void ensure_byte_cache(BufferObj* b) {
  if (b->byte_cache_gen != b->text_gen) {
    b->byte_cache_char = b->byte_cache_byte = 1;
    b->byte_cache_gen = b->text_gen;
  }
}
// Characters [AT, AT + N) of a multibyte buffer's text in pieces: the bytes before each, and of all.
static std::vector<size_t> bytes_by_piece(const BufferObj* b, size_t at, size_t n, size_t pieces) {
  std::vector<size_t> bytes(pieces + 1, 0);
  at_once(pieces, [&](size_t k) {
    const size_t a = n / pieces * k, z = k + 1 == pieces ? n : n / pieces * (k + 1);
    b->text.each(at + a, z - a, [&](const auto* t, size_t m) { bytes[k + 1] += chars_bytes(t, m); });
  });
  for (size_t k = 0; k < pieces; ++k) bytes[k + 1] += bytes[k];
  return bytes;
}
// The bytes of positions [FROM, TO) of a multibyte buffer.
static int64_t bytes_between(const BufferObj* b, int64_t from, int64_t to) {
  const size_t n = size_t(to - from);
  if (b->text.thin()) return to - from;
  if (n >= 2 << 20) return int64_t(bytes_by_piece(b, size_t(from - 1), n, pieces_of(n, 1 << 20)).back());
  int64_t bytes = 0;
  b->text.each(size_t(from - 1), n, [&](const auto* t, size_t k) { bytes += int64_t(chars_bytes(t, k)); });
  return bytes;
}
// The byte position of the buffer's end.
static int64_t end_byte_of(BufferObj* b) {
  if (b->end_byte_gen != b->text_gen) {
    b->end_byte = b->byte_cache_byte + bytes_between(b, b->byte_cache_char, b->z());
    b->end_byte_gen = b->text_gen;
  }
  return b->end_byte;
}
// Every character is one byte, and known to be: a position is its own byte
// position. So is nearly every source file. Asking first counts the text
// when the place asked for is FAR from the anchor (an edit keeps the count).
static bool one_byte_each(BufferObj* b, int64_t far) {
  if (b->text.thin()) return true;
  if (b->end_byte_gen != b->text_gen && far < 1000) return false;
  return end_byte_of(b) == b->z();
}
int64_t buf_charpos_to_bytepos(BufferObj* buf, int64_t charpos) {
  BufferObj* b = buf->base ? buf->base : buf;
  // The two ends are asked for at every use of a parser (the region it may
  // see). Through the one anchor each such pair walked the whole text twice:
  // 70 us in a 170 KB file, a thousand times over for one syntax-propertize.
  if (charpos <= 1) return 1;
  if (!b->multibyte) return std::min(charpos, b->z());   // one byte a character
  ensure_byte_cache(b);
  if (charpos >= b->z()) return end_byte_of(b);
  int64_t c = b->byte_cache_char, by = b->byte_cache_byte;
  // (the anchor comes along: left behind a change, it is lost with it, and
  // every one of a replace-all's changes counted the whole text again)
  if (one_byte_each(b, std::abs(charpos - c))) return b->byte_cache_char = b->byte_cache_byte = charpos;
  if (charpos < c / 2) { c = 1; by = 1; }
  else if (charpos > c && b->end_byte_gen == b->text_gen && b->z() - charpos < charpos - c) { c = b->z(); by = b->end_byte; }
  if (c < charpos) by += bytes_between(b, c, charpos);
  else if (c > charpos) by -= bytes_between(b, charpos, c);
  c = charpos;
  b->byte_cache_char = c;
  b->byte_cache_byte = by;
  return by;
}
int64_t buf_bytepos_to_charpos(BufferObj* buf, int64_t bytepos) {
  BufferObj* b = buf->base ? buf->base : buf;
  const int64_t z = b->z();
  if (!b->multibyte) return std::clamp<int64_t>(bytepos, 1, z);
  ensure_byte_cache(b);
  int64_t c = b->byte_cache_char, by = b->byte_cache_byte;
  if (one_byte_each(b, std::abs(bytepos - by))) return std::clamp<int64_t>(bytepos, 1, z);
  if (bytepos < by / 2) { c = 1; by = 1; }
  else if (bytepos > by && b->end_byte_gen == b->text_gen && b->end_byte - bytepos < bytepos - by) { c = z; by = b->end_byte; }
  // by blocks, then the last of the way a character at a time
  constexpr int64_t block = 1024;
  while (by < bytepos && z - c > block) {
    const int64_t n = bytes_between(b, c, c + block);
    if (by + n > bytepos) break;
    by += n, c += block;
  }
  while (by < bytepos && c < z) by += char_len(b, c++);
  while (by > bytepos && c > block) {
    const int64_t n = bytes_between(b, c - block, c);
    if (by - n < bytepos) break;
    by -= n, c -= block;
  }
  while (by > bytepos && c > 1) by -= char_len(b, --c);
  b->byte_cache_char = c;
  b->byte_cache_byte = by;
  return c;
}

int64_t buf_line_at(BufferObj* buf, int64_t pos) {
  BufferObj* b = buf->base ? buf->base : buf;
  if (b->line_cache_gen != b->text_gen) {
    b->line_cache_pos = b->line_cache_line = 1;
    b->line_cache_gen = b->text_gen;
  }
  int64_t p = b->line_cache_pos, line = b->line_cache_line;
  if (pos < p / 2) p = line = 1;
  const auto count = [&](int64_t from, int64_t to) {   // newlines at positions [from, to)
    int64_t k = 0;
    b->text.each(size_t(from - 1), size_t(to - from), [&](const auto* t, size_t n) { k += int64_t(count_newlines(t, n)); });
    return k;
  };
  if (pos > p) line += count(p, pos);
  else line -= count(pos, p);
  b->line_cache_pos = pos;
  b->line_cache_line = line;
  return line;
}
// An edit begins at START: bring the line anchor back before it, when near.
static void line_anchor_before(BufferObj* buf, int64_t start) {
  BufferObj* b = buf->base ? buf->base : buf;
  if (b->line_cache_gen == b->text_gen && b->line_cache_pos > start) buf_line_at(b, start);
}

#if !ELISPP_HAVE_TREESIT
TsEdit treesit_pre_change(BufferObj* b, int64_t start, int64_t) { line_anchor_before(b, start); return {}; }
void treesit_post_change(BufferObj*, const TsEdit&, int64_t) {}
void treesit_outworn(BufferObj*) {}
#else

namespace {

const TsLinecol TREESIT_BOB_LINECOL = {1, 1, 0};
const TsLinecol TREESIT_EMPTY_LINECOL = {0, 0, 0};
const TSPoint TREESIT_TS_POINT_1_0 = {1, 0};

Value var(const char* n) {
  Value v = find_symbol_value(intern(n));
  return v == Qunbound ? Qnil : v;
}

BufferObj* base_of(BufferObj* b) { return b->base ? b->base : b; }
bool buf_tracks_linecol_p(BufferObj* b) { return b->ts_linecol_begv.bytepos != 0; }

// Byte at internal byte position BYTEPOS (1-based) of B, for line counting.
// Only newlines matter, and a newline is always a single-byte char, so
// walking chars is equivalent to Emacs's byte scan.
// treesit_count_lines (display_count_lines on the whole buffer): count up to
// |COUNT| newlines from START_BYTE towards LIMIT_BYTE; *BYTE_POS_PTR is where
// it stopped (after the newline going forward, at the newline going back).
int64_t count_lines(BufferObj* b, int64_t start_byte, int64_t limit_byte, int64_t count, int64_t* byte_pos_ptr) {
  int64_t orig_count = count;
  int64_t cpos = buf_bytepos_to_charpos(b, start_byte), cbyte = start_byte;
  int64_t result;
  if (count > 0) {
    while (cbyte < limit_byte) {
      int64_t ch = int64_t(b->text[size_t(cpos - 1)]);
      cbyte += char_len(b, cpos);
      ++cpos;
      if (ch == '\n' && --count == 0) {
        *byte_pos_ptr = cbyte;
        return orig_count;
      }
    }
    *byte_pos_ptr = cbyte;
    result = orig_count - count;
  } else {
    bool done = false;
    while (cbyte > limit_byte) {
      --cpos;
      cbyte -= char_len(b, cpos);
      if (int64_t(b->text[size_t(cpos - 1)]) == '\n' && ++count == 0) {
        // display_count_lines stops after the newline and returns -orig-1.
        *byte_pos_ptr = cbyte + 1;
        result = -orig_count - 1;
        done = true;
        break;
      }
    }
    if (!done) {
      *byte_pos_ptr = cbyte;
      result = -orig_count + count;
    }
  }
  // treesit_count_lines: going back, stop *at* the newline and count it.
  if (orig_count < 0 && limit_byte != *byte_pos_ptr) {
    result += 1;
    *byte_pos_ptr -= 1;
  }
  return result;
}

// treesit_linecol_of_pos
TsLinecol linecol_of_pos(BufferObj* b, int64_t target_bytepos, TsLinecol cache) {
  int64_t byte_pos_1 = 0, byte_pos_2 = 0, line_delta = 0;
  if (target_bytepos == cache.bytepos) return cache;
  if (cache.bytepos < target_bytepos) {
    byte_pos_2 = cache.bytepos;
    while (byte_pos_2 < target_bytepos) {
      int64_t counted = count_lines(b, byte_pos_2, target_bytepos, 1, &byte_pos_2);
      if (counted > 0) byte_pos_1 = byte_pos_2;
      line_delta += counted;
    }
    TsLinecol t;
    t.bytepos = target_bytepos;
    t.line = cache.line + line_delta;
    t.col = line_delta > 0 ? target_bytepos - byte_pos_1 : target_bytepos - cache.bytepos + cache.col;
    return t;
  }
  byte_pos_2 = cache.bytepos;
  while (byte_pos_2 > target_bytepos) {
    int64_t counted = count_lines(b, byte_pos_2, target_bytepos, -1, &byte_pos_2);
    line_delta -= counted;
  }
  TsLinecol t;
  t.bytepos = target_bytepos;
  t.line = cache.line + line_delta;
  if (line_delta == 0) {
    t.col = cache.col - (cache.bytepos - target_bytepos);
  } else {
    int64_t counted = count_lines(b, byte_pos_2, 1, -1, &byte_pos_2);
    t.col = target_bytepos - (byte_pos_2 + counted == 1 ? 1 : 0);
  }
  return t;
}

TSPoint make_ts_point(TsLinecol visible_beg, TsLinecol pos) {
  TSPoint p;
  if (visible_beg.line == pos.line) {
    p.row = 0;
    p.column = uint32_t(pos.col - visible_beg.col);
  } else {
    p.row = uint32_t(pos.line - visible_beg.line);
    p.column = uint32_t(pos.col);
  }
  return p;
}

void tree_edit_1(TSTree* tree, int64_t start, int64_t old_end, int64_t new_end, TSPoint sp, TSPoint op, TSPoint np) {
  TSInputEdit edit = {uint32_t(start), uint32_t(old_end), uint32_t(new_end), sp, op, np};
  ts_tree_edit(tree, &edit);
}

// compute_new_linecol_by_change
TsLinecol new_linecol_by_change(BufferObj* b, TsLinecol pos, TsLinecol start, TsLinecol old_end, TsLinecol new_end,
                                int64_t target) {
  TsLinecol n;
  if (start.bytepos >= pos.bytepos) {
    n = pos;
  } else if (old_end.bytepos <= pos.bytepos) {
    n.line = pos.line + (new_end.line - old_end.line);
    n.bytepos = pos.bytepos + new_end.bytepos - old_end.bytepos;
    n.col = old_end.line == pos.line ? new_end.col + (pos.col - old_end.col) : pos.col;
  } else if (target - start.bytepos < std::abs(target - new_end.bytepos)) {
    n = linecol_of_pos(b, target, start);
  } else {
    n = linecol_of_pos(b, target, new_end);
  }
  if (n.bytepos != target) n = linecol_of_pos(b, target, n);
  return n;
}

TsLinecol linecol_maybe(BufferObj* b, int64_t pos_byte, TsLinecol cache) {
  if (nilp(base_of(b)->ts_parser_list) || !buf_tracks_linecol_p(b)) return TREESIT_EMPTY_LINECOL;
  return linecol_of_pos(b, pos_byte, cache);
}

// treesit_record_change_1
void record_change_1(BufferObj* cur, int64_t start_byte, int64_t old_end_byte, int64_t new_end_byte,
                     TsLinecol start_lc, TsLinecol old_end_lc, TsLinecol new_end_lc) {
  BufferObj* base = base_of(cur);
  bool buf_tracks = start_lc.bytepos != 0;
  (void)buf_tracks;
  for (Value l = base->ts_parser_list; consp(l); l = XCDR(l)) {
    TsParserObj* p = check_ts_parser(XCAR(l));
    TSTree* tree = p->tree;
    bool parser_tracks = p->visi_beg_linecol.bytepos != 0;
    if (!tree && !p->background) continue;
    int64_t vb = p->visible_beg, ve = p->visible_end;
    int64_t start_offset = std::min(ve, std::max(vb, start_byte)) - vb;
    int64_t old_end_offset = std::min(ve, std::max(vb, old_end_byte)) - vb;
    int64_t new_end_offset = std::max(vb, new_end_byte) - vb;
    int64_t visi_beg_delta = old_end_byte > new_end_byte ? std::min(vb, new_end_byte) - std::min(vb, old_end_byte)
                                                          : (old_end_byte < vb ? new_end_byte - old_end_byte : 0);
    int64_t new_vb = vb + visi_beg_delta;
    int64_t new_ve = ve + visi_beg_delta + (new_end_offset - old_end_offset);
    p->visible_beg = new_vb;
    p->visible_end = new_ve;
    TSPoint sp = TREESIT_TS_POINT_1_0, op = TREESIT_TS_POINT_1_0, np = TREESIT_TS_POINT_1_0;
    if (parser_tracks) {
      TsLinecol old_vb_lc = p->visi_beg_linecol, old_ve_lc = p->visi_end_linecol;
      p->visi_beg_linecol = new_linecol_by_change(cur, old_vb_lc, start_lc, old_end_lc, new_end_lc, new_vb);
      p->visi_end_linecol = new_linecol_by_change(cur, old_ve_lc, start_lc, old_end_lc, new_end_lc, new_ve);
      TsLinecol nb = p->visi_beg_linecol;
      op = make_ts_point(old_vb_lc, old_end_lc);
      sp = make_ts_point(nb, start_lc);
      np = make_ts_point(nb, new_end_lc);
    }
    if (tree && ++p->edits <= TsParserObj::kMaxEdits) tree_edit_1(tree, start_offset, old_end_offset, new_end_offset, sp, op, np);
    if (p->background || p->copy) p->dirty.add(start_offset, old_end_offset, new_end_offset);
    if (p->background && int64_t(p->background->edits.size()) <= TsParserObj::kMaxEdits)
      p->background->edits.push_back({uint32_t(start_offset), uint32_t(old_end_offset), uint32_t(new_end_offset), sp, op, np});
    p->need_reparse = true;
  }
}

TSRange* make_ts_ranges(Value ranges, Value parser, uint32_t* len);

// treesit_sync_visible_region
void sync_visible_region(Value parser) {
  TsParserObj* p = xts_parser(parser);
  TSTree* tree = p->tree;
  BufferObj* buffer = parser_buffer(p);
  bool track = buf_tracks_linecol_p(buffer);
  int64_t begv_byte = buf_charpos_to_bytepos(buffer, buffer->begv);
  int64_t zv_byte = buf_charpos_to_bytepos(buffer, buffer->zv);
  if (!tree) {
    p->visible_beg = begv_byte;
    p->visible_end = zv_byte;
    return;
  }
  int64_t vb = p->visible_beg, ve = p->visible_end;
  if (vb != begv_byte || ve != zv_byte) p->need_reparse = true;
  TsLinecol vb_lc = track ? p->visi_beg_linecol : TREESIT_EMPTY_LINECOL;
  TsLinecol ve_lc = track ? p->visi_end_linecol : TREESIT_EMPTY_LINECOL;
  TsLinecol begv_lc = track ? linecol_of_pos(buffer, begv_byte, buffer->ts_linecol_begv) : TREESIT_EMPTY_LINECOL;
  TsLinecol zv_lc = track ? linecol_of_pos(buffer, zv_byte, buffer->ts_linecol_zv) : TREESIT_EMPTY_LINECOL;
  if (vb > begv_byte) {
    TSPoint ne = track ? make_ts_point(begv_lc, vb_lc) : TREESIT_TS_POINT_1_0;
    tree_edit_1(tree, 0, 0, vb - begv_byte, TREESIT_TS_POINT_1_0, TREESIT_TS_POINT_1_0, ne);
    vb = begv_byte;
    vb_lc = begv_lc;
  }
  if (ve < zv_byte) {
    TSPoint st = track ? make_ts_point(vb_lc, ve_lc) : TREESIT_TS_POINT_1_0;
    TSPoint ne = track ? make_ts_point(vb_lc, zv_lc) : TREESIT_TS_POINT_1_0;
    tree_edit_1(tree, ve - vb, ve - vb, zv_byte - vb, st, st, ne);
    ve = zv_byte;
    ve_lc = zv_lc;
  } else if (ve > zv_byte) {
    TSPoint st = track ? make_ts_point(vb_lc, zv_lc) : TREESIT_TS_POINT_1_0;
    TSPoint oe = track ? make_ts_point(vb_lc, ve_lc) : TREESIT_TS_POINT_1_0;
    tree_edit_1(tree, zv_byte - vb, ve - vb, zv_byte - vb, st, oe, st);
    ve = zv_byte;
    ve_lc = zv_lc;
  }
  if (vb < begv_byte) {
    TSPoint oe = track ? make_ts_point(vb_lc, begv_lc) : TREESIT_TS_POINT_1_0;
    tree_edit_1(tree, 0, begv_byte - vb, 0, TREESIT_TS_POINT_1_0, oe, TREESIT_TS_POINT_1_0);
    vb = begv_byte;
    vb_lc = begv_lc;
  }
  p->visible_beg = vb;
  p->visible_end = ve;
  p->visi_beg_linecol = vb_lc;
  p->visi_end_linecol = ve_lc;
  // Clip the user-set ranges to the visible region.
  Value lisp_ranges = p->last_set_ranges;
  if (nilp(lisp_ranges)) return;
  Value head = lisp_ranges, prev = Qnil;
  for (; consp(lisp_ranges); lisp_ranges = XCDR(lisp_ranges)) {
    Value range = XCAR(lisp_ranges);
    int64_t beg = xfixnum(XCAR(range)), end = xfixnum(XCDR(range));
    if (end <= buffer->begv) {
      head = XCDR(head);
    } else if (beg >= buffer->zv) {
      if (nilp(prev)) head = Qnil;
      else xcons(prev)->cdr = Qnil;
      break;
    } else {
      if (beg < buffer->begv) xcons(range)->car = make_fixnum(buffer->begv);
      if (end > buffer->zv) xcons(range)->cdr = make_fixnum(buffer->zv);
    }
    prev = lisp_ranges;
  }
  if (nilp(head)) head = list1(cons(make_fixnum(buffer->begv), make_fixnum(buffer->begv)));
  p->last_set_ranges = head;
  uint32_t len = 0;
  TSRange* rs = make_ts_ranges(head, parser, &len);
  ts_parser_set_included_ranges(p->parser, rs, len);
  free(rs);
}

void check_buffer_size(BufferObj* b) {
  int64_t bytes = buf_charpos_to_bytepos(b, b->z()) - 1;
  if (bytes > int64_t(UINT32_MAX))
    xsignal2(Q<"treesit-buffer-too-large">, make_string_auto("Buffer size cannot be larger than 4GB"),
             make_fixnum(bytes));
}

Value make_ranges(const TSRange* ranges, uint32_t len, Value parser, BufferObj* buffer) {
  Value list = Qnil;
  TsParserObj* p = xts_parser(parser);
  for (uint32_t i = 0; i < len; ++i) {
    int64_t beg_byte = ranges[i].start_byte + p->visible_beg, end_byte = ranges[i].end_byte + p->visible_beg;
    list = cons(cons(make_fixnum(buf_bytepos_to_charpos(buffer, beg_byte)),
                     make_fixnum(buf_bytepos_to_charpos(buffer, end_byte))),
                list);
  }
  return funcall_lisp(Q<"nreverse">, {list});
}

TSRange* make_ts_ranges(Value ranges, Value parser, uint32_t* len) {
  int64_t n = xfixnum(funcall_lisp(Q<"length">, {ranges}));
  if (n > int64_t(UINT32_MAX)) xsignal2(Qargs_out_of_range, ranges, make_fixnum(n));
  *len = uint32_t(n);
  auto* rs = static_cast<TSRange*>(malloc(sizeof(TSRange) * size_t(std::max<int64_t>(n, 1))));
  TsParserObj* p = xts_parser(parser);
  BufferObj* buffer = parser_buffer(p);
  for (int64_t i = 0; i < n; ++i, ranges = XCDR(ranges)) {
    Value r = XCAR(ranges);
    int64_t bb = buf_charpos_to_bytepos(buffer, xfixnum(XCAR(r)));
    int64_t eb = buf_charpos_to_bytepos(buffer, xfixnum(XCDR(r)));
    rs[i] = TSRange{{0, 0}, {0, 0}, uint32_t(bb - p->visible_beg), uint32_t(eb - p->visible_beg)};
  }
  return rs;
}

Value get_affected_ranges(TSTree* old_tree, TSTree* new_tree, Value parser) {
  BufferObj* buf = parser_buffer(xts_parser(parser));
  if (old_tree) {
    uint32_t len;
    TSRange* ranges = ts_tree_get_changed_ranges(old_tree, new_tree, &len);
    Value r = make_ranges(ranges, len, parser, buf);
    treesit_free(ranges);
    return r;
  }
  return list1(cons(make_fixnum(buf->begv), make_fixnum(buf->zv)));
}

void call_after_change_functions(Value parser, Value ranges) {
  GcRoot k1(parser), k2(ranges);
  for (Value f = xts_parser(parser)->after_change_functions; consp(f); f = XCDR(f)) {
    // safe_calln: errors are logged, not propagated.
    try {
      funcall_lisp(XCAR(f), {ranges, parser});
    } catch (LispSignal& s) {
      funcall_lisp(Q<"message">, {make_string_auto("Error: %S"), cons(s.sym, s.data)});
    }
  }
}

// treesit_read_buffer: the text from BYTE_INDEX past visible_beg on, a chunk of
// whole characters at a time (Emacs hands out one; a call each costs more than
// the parsing).
const char* read_buffer(void* payload, uint32_t byte_index, TSPoint, uint32_t* bytes_read) {
  auto* p = static_cast<TsParserObj*>(payload);
  BufferObj* b = parser_buffer(p);
  int64_t byte_pos = int64_t(byte_index) + p->visible_beg;
  constexpr size_t kChunk = 2048;
  thread_local uint8_t buf[kChunk + 8];
  if (!b->live || byte_pos >= p->visible_end) {
    *bytes_read = 0;
    return nullptr;
  }
  int64_t cpos = buf_bytepos_to_charpos(b, byte_pos);
  const size_t limit = size_t(std::min<int64_t>(int64_t(kChunk), p->visible_end - byte_pos));
  const size_t size = b->text.size();
  size_t n = 0;
  for (size_t i = size_t(cpos - 1); n < limit && i < size; ++i) {
    int64_t c = int64_t(b->text[i]);
    if (!b->multibyte || c < 0x80) buf[n++] = uint8_t(c);
    else n += size_t(char_string(c, buf + n));
  }
  *bytes_read = uint32_t(n);
  return reinterpret_cast<const char*>(buf);
}

// ------------------------------------------------------------ language loading
struct LoadedLang {
  Value symbol;
  const TSLanguage* lang;
  std::string filename, function;
};
std::vector<LoadedLang> lang_cache;

void push_for_each_suffix(Value base, Value* candidates) {
  for (Value s = var("dynamic-library-suffixes"); consp(s); s = XCDR(s)) {
    Value c1 = funcall_lisp(Q<"concat">, {base, XCAR(s)});
    Value c2 = funcall_lisp(Q<"concat">, {c1, make_string_auto(".0")});
    Value c3 = funcall_lisp(Q<"concat">, {c2, make_string_auto(".0")});
    *candidates = cons(c3, *candidates);
    *candidates = cons(c2, *candidates);
    for (int v = TREE_SITTER_MIN_COMPATIBLE_LANGUAGE_VERSION; v <= TREE_SITTER_LANGUAGE_VERSION; ++v)
      *candidates = cons(funcall_lisp(Q<"concat">, {c1, make_string_auto("." + std::to_string(v) + ".0")}), *candidates);
    *candidates = cons(c1, *candidates);
  }
}

bool find_override_name(Value lang, Value* name, Value* c_symbol) {
  Value l = var("treesit-load-name-override-list");
  if (!listp(l)) wrong_type(Qlistp, l);
  for (; consp(l); l = XCDR(l)) {
    Value entry = XCAR(l);
    if (!listp(entry)) wrong_type(Qlistp, entry);
    Value sym = XCAR(entry);
    if (!symbolp(sym)) wrong_type(Qsymbolp, sym);
    if (sym == lang) {
      *name = funcall_lisp(Q<"nth">, {make_fixnum(1), entry});
      if (!stringp(*name)) wrong_type(Qstringp, *name);
      *c_symbol = funcall_lisp(Q<"nth">, {make_fixnum(2), entry});
      if (!stringp(*c_symbol)) wrong_type(Qstringp, *c_symbol);
      return true;
    }
  }
  return false;
}

std::string str(Value s) { return std::string(xstring(s)->sv()); }

}  // namespace

const TSLanguage* treesit_load_language(Value language_symbol, Value* sig, Value* data, const char** filename) {
  for (auto& e : lang_cache)
    if (e.symbol == language_symbol) {
      if (filename) *filename = e.filename.c_str();
      return e.lang;
    }
  Value name = funcall_lisp(Q<"symbol-name">, {language_symbol});
  GcRoot k0(name);
  Value extra = var("treesit-extra-load-path");
  if (!listp(extra)) wrong_type(Qlistp, extra);
  Value lib_base = funcall_lisp(Q<"concat">, {make_string_auto("libtree-sitter-"), name});
  Value base_name = funcall_lisp(Q<"concat">, {make_string_auto("tree-sitter-"), name});
  GcRoot k1(lib_base), k2(base_name);
  Value override_name = Qnil, override_c = Qnil;
  bool found_override = find_override_name(language_symbol, &override_name, &override_c);
  GcRoot k3(override_name), k4(override_c);
  if (found_override) lib_base = override_name;
  Value candidates = Qnil;
  GcRoot k5(candidates);
  push_for_each_suffix(lib_base, &candidates);
  Value lib_name = funcall_lisp(Q<"expand-file-name">, {funcall_lisp(Q<"concat">, {make_string_auto("tree-sitter/"), lib_base}),
                                                     var("user-emacs-directory")});
  push_for_each_suffix(lib_name, &candidates);
  for (Value t = funcall_lisp(Q<"reverse">, {extra}); consp(t); t = XCDR(t))
    push_for_each_suffix(funcall_lisp(Q<"expand-file-name">, {lib_base, XCAR(t)}), &candidates);
  void* handle = nullptr;
  const char* err = nullptr;
  Value errors = Qnil, loaded_lib = Qnil;
  GcRoot k6(errors);
  for (Value t = candidates; consp(t); t = XCDR(t)) {
    std::string lib = str(funcall_lisp(Q<"encode-coding-string">, {XCAR(t), Q<"utf-8">, Qt}));
    dlerror();
    handle = dlopen(lib.c_str(), RTLD_LAZY);
    err = handle ? nullptr : dlerror();
    if (!err) {
      loaded_lib = XCAR(t);
      break;
    }
    errors = cons(make_string_auto(err), errors);
  }
  if (err) {
    *sig = Q<"treesit-load-language-error">;
    *data = cons(Q<"not-found">, funcall_lisp(Q<"nreverse">, {errors}));
    return nullptr;
  }
  std::string c_name = found_override ? str(override_c) : str(base_name);
  if (!found_override) std::replace(c_name.begin(), c_name.end(), '-', '_');
  dlerror();
  auto langfn = reinterpret_cast<const TSLanguage* (*)()>(dlsym(handle, c_name.c_str()));
  err = dlerror();
  if (err) {
    *sig = Q<"treesit-load-language-error">;
    *data = list2(Q<"symbol-error">, make_string_auto(err));
    return nullptr;
  }
  const TSLanguage* lang = langfn();
  TSParser* parser = ts_parser_new();
  bool ok = ts_parser_set_language(parser, lang);
  ts_parser_delete(parser);
  if (!ok) {
    Value msg = funcall_lisp(Q<"format-message">,
                             {make_string_auto("%s's ABI version is %d, but supported versions are %d-%d"), loaded_lib,
                              make_fixnum(ts_language_abi_version(lang)),
                              make_fixnum(TREE_SITTER_MIN_COMPATIBLE_LANGUAGE_VERSION),
                              make_fixnum(TREE_SITTER_LANGUAGE_VERSION)});
    *sig = Q<"treesit-load-language-error">;
    *data = list2(Q<"language-grammar-version-mismatch">, msg);
    return nullptr;
  }
  Dl_info info{};
  std::string fname;
  if (dladdr(reinterpret_cast<void*>(langfn), &info) && info.dli_fname) fname = info.dli_fname;
  lang_cache.push_back({language_symbol, lang, fname, c_name});
  if (filename) *filename = lang_cache.back().filename.c_str();
  return lang;
}

std::pair<std::string, std::string> treesit_language_source(const TSLanguage* lang) {
  for (auto& e : lang_cache) if (e.lang == lang) return {e.filename, e.function};
  return {};
}

Value resolve_language_symbol(Value lang) {
  Value res = funcall_lisp(Q<"assoc">, {lang, var("treesit-language-remap-alist"), Q<"eq">});
  return nilp(res) ? lang : XCDR(res);
}

void treesit_initialize() {}

// ------------------------------------------------------------ change hooks
TsEdit treesit_pre_change(BufferObj* b, int64_t start, int64_t old_end) {
  TsEdit e;
  line_anchor_before(b, start);
  if (nilp(base_of(b)->ts_parser_list)) return e;
  e.active = true;
  e.old_end_byte = buf_charpos_to_bytepos(b, old_end);
  e.start_byte = buf_charpos_to_bytepos(b, start);   // last: leaves the anchor before the change
  if (BufferObj* bb = base_of(b); bb->end_byte_gen == bb->text_gen) e.end_gen = bb->text_gen;
  e.start_lc = linecol_maybe(b, e.start_byte, b->ts_linecol_point);
  e.old_end_lc = linecol_maybe(b, e.old_end_byte, e.start_lc.bytepos ? e.start_lc : b->ts_linecol_point);
  return e;
}

// treesit_record_change
void treesit_post_change(BufferObj* b, const TsEdit& e, int64_t new_end) {
  if (!e.active) return;
  int64_t new_end_byte = buf_charpos_to_bytepos(b, new_end);
  // the end moved by what the change added: known without walking there
  // (a key typed at the top of a 46 MB file would walk all of it)
  // (only when this change is the one thing that happened since it was known)
  if (BufferObj* bb = base_of(b); e.end_gen >= 0 && bb->end_byte_gen == e.end_gen && bb->text_gen == e.end_gen + 1) {
    bb->end_byte += new_end_byte - e.old_end_byte;
    bb->end_byte_gen = bb->text_gen;
  }
  TsLinecol new_end_lc = linecol_maybe(b, new_end_byte, e.start_lc);
  record_change_1(b, e.start_byte, e.old_end_byte, new_end_byte, e.start_lc, e.old_end_lc, new_end_lc);
  if (new_end_lc.bytepos != 0) {
    int64_t begv_byte = buf_charpos_to_bytepos(b, b->begv), zv_byte = buf_charpos_to_bytepos(b, b->zv);
    TsLinecol nb = new_linecol_by_change(b, b->ts_linecol_begv, e.start_lc, e.old_end_lc, new_end_lc, begv_byte);
    TsLinecol nz = new_linecol_by_change(b, b->ts_linecol_zv, e.start_lc, e.old_end_lc, new_end_lc, zv_byte);
    b->ts_linecol_begv = nb;
    b->ts_linecol_point = new_end_lc;
    b->ts_linecol_zv = nz;
  }
}

void treesit_outworn(BufferObj* b) {
  for (Value l = base_of(b)->ts_parser_list; consp(l); l = XCDR(l)) {
    TsParserObj* p = check_ts_parser(XCAR(l));
    p->edits = std::max(p->edits, TsParserObj::kMaxEdits + 1);
  }
}

// ------------------------------------------------------------ objects
TsParserObj::~TsParserObj() {
  if (tree) ts_tree_delete(tree);
  if (parser) ts_parser_delete(parser);
}
std::string TsParserObj::print_desc() const {
  return "#<treesit-parser for " + std::string(symbol_name(language_symbol)) + ">";
}
std::string TsNodeObj::print_desc() const {
  Value self = Qnil;
  (void)self;
  TsParserObj* p = xts_parser(parser);
  if (timestamp != p->timestamp) return "#<treesit-node-outdated>";
  BufferObj* b = parser_buffer(p);
  if (!b->live) return "#<treesit-node-in-killed-buffer>";
  bool named = ts_node_is_named(node);
  const char* type = ts_node_type(node);
  std::string d = named ? "" : "\"";
  int64_t s = buf_bytepos_to_charpos(b, int64_t(ts_node_start_byte(node)) + p->visible_beg);
  int64_t e = buf_bytepos_to_charpos(b, int64_t(ts_node_end_byte(node)) + p->visible_beg);
  return "#<treesit-node " + d + (type ? type : "") + d + " in " + std::to_string(s) + "-" + std::to_string(e) + ">";
}

BufferObj* parser_buffer(TsParserObj* p) { return native_of<BufferObj>(p->buffer); }

TsParserObj* check_ts_parser(Value obj) {
  TsParserObj* p = xts_parser(obj);
  if (!p) wrong_type(Q<"treesit-parser-p">, obj);
  return p;
}
TsNodeObj* check_ts_node(Value obj) {
  TsNodeObj* n = xts_node(obj);
  if (!n) wrong_type(Q<"treesit-node-p">, obj);
  return n;
}
void treesit_check_parser(Value obj) {
  if (check_ts_parser(obj)->deleted) xsignal1(Q<"treesit-parser-deleted">, obj);
}
bool treesit_node_uptodate_p(Value obj) {
  TsNodeObj* n = xts_node(obj);
  return n->timestamp == xts_parser(n->parser)->timestamp;
}
bool treesit_node_buffer_live_p(Value obj) { return parser_buffer(xts_parser(xts_node(obj)->parser))->live; }
void treesit_check_node(Value obj) {
  check_ts_node(obj);
  if (!treesit_node_uptodate_p(obj)) xsignal1(Q<"treesit-node-outdated">, obj);
  if (!treesit_node_buffer_live_p(obj)) xsignal1(Q<"treesit-node-buffer-killed">, obj);
}
int64_t treesit_check_position(Value obj, BufferObj* buf) {
  int64_t pos = position_arg(obj);
  if (pos < buf->begv || pos > buf->zv) xsignal1(Qargs_out_of_range, obj);
  return pos;
}

Value make_treesit_node(Value parser, TSNode node) {
  auto* n = new TsNodeObj;
  n->parser = parser;
  n->node = node;
  n->timestamp = xts_parser(parser)->timestamp;
  return make_lib(n);
}

static Value make_treesit_parser(Value buffer, TSParser* parser, Value language, Value tag, bool tracks_linecol) {
  auto* p = new TsParserObj;
  p->language_symbol = language;
  p->tag = tag;
  p->buffer = buffer;
  p->parser = parser;
  p->input = TSInput{p, read_buffer, TSInputEncodingUTF8, nullptr};
  BufferObj* b = native_of<BufferObj>(buffer);
  p->visible_beg = buf_charpos_to_bytepos(b, b->begv);
  p->visible_end = buf_charpos_to_bytepos(b, b->zv);
  if (tracks_linecol) {
    p->visi_beg_linecol = linecol_of_pos(b, p->visible_beg, TREESIT_BOB_LINECOL);
    p->visi_end_linecol = linecol_of_pos(b, p->visible_end, p->visi_beg_linecol);
  }
  return make_lib(p);
}

// treesit-subtree-stat's depth and width: a walk over the whole tree, so done
// on the parse's thread.
static void measure(TsBackground* b) {
  TSTreeCursor cur = ts_tree_cursor_new(ts_tree_root_node(b->tree));
  int64_t depth = 1;
  std::vector<int64_t> width{1};
  b->depth = b->width = 1;
  for (bool down = true;;) {
    if (b->cancel.load(std::memory_order_relaxed)) break;
    if (down && ts_tree_cursor_goto_first_child(&cur)) {
      b->depth = std::max(b->depth, ++depth);
      width.push_back(1);
    } else if (ts_tree_cursor_goto_next_sibling(&cur)) {
      b->width = std::max(b->width, ++width.back());
      down = true;
    } else if (ts_tree_cursor_goto_parent(&cur)) {
      --depth;
      width.pop_back();
      down = false;
    } else {
      break;
    }
  }
  ts_tree_cursor_delete(&cur);
}

// A tree past its `kMaxEdits' goes: nobody's node of it is good any more.
static void drop_outworn(TsParserObj* p) {
  if (!p->outworn()) return;
  p->edits = 0;
  if (!p->tree) return;
  // (a big tree takes tens of ms to free)
  std::thread([old = std::exchange(p->tree, nullptr)] { ts_tree_delete(old); }).detach();
  p->need_reparse = true;
  p->timestamp++;
}

// Take the tree a background parse made (waiting for it if it isn't done):
// edits since it began are applied to it, and leave it to be reparsed.
static Value take_background(Value parser) {
  TsParserObj* p = xts_parser(parser);
  std::unique_ptr<TsBackground> bg = std::move(p->background);
  bg->thread.join();
  p->copy = std::move(bg->text);
  if (bg->depth) p->depth = bg->depth, p->width = bg->width;
  if (!bg->tree) return Qnil;
  p->last_ms = bg->ms;
  if (int64_t(bg->edits.size()) > TsParserObj::kMaxEdits) {
    // not all of them are there: the next parse drops what there is, which
    // answers until then
    p->edits = TsParserObj::kMaxEdits + 1;
    p->need_reparse = true;
    return Qnil;
  }
  p->edits = int64_t(bg->edits.size());
  TSTree* old = p->tree;
  TSTree* made = std::exchange(bg->tree, nullptr);
  for (const TSInputEdit& e : bg->edits) ts_tree_edit(made, &e);
  p->tree = made;
  p->need_reparse = !bg->edits.empty();
  p->timestamp++;
  Value ranges = Qnil;
  if (!bg->had_base) p->head = 0;
  if (old && !bg->had_base) {   // (a stand-in was asked meanwhile: all of this is new)
    ts_tree_delete(old);
    old = nullptr;
  }
  if (old) {
    // worked out over there; moved by what was edited since
    for (uint32_t i = 0; i < bg->n_changed; ++i)
      for (uint32_t* at : {&bg->changed[i].start_byte, &bg->changed[i].end_byte})
        for (const TSInputEdit& e : bg->edits) {
          if (*at >= e.old_end_byte) *at += e.new_end_byte - e.old_end_byte;
          else if (*at > e.start_byte) *at = e.new_end_byte;
        }
    ranges = make_ranges(bg->changed, bg->n_changed, parser, parser_buffer(p));
    // a big tree takes tens of ms to free
    std::thread([old] { ts_tree_delete(old); }).detach();
  } else {
    ranges = get_affected_ranges(nullptr, made, parser);
  }
  return ranges;
}

// Start parsing PARSER's buffer on another thread, unless its tree is current.
static bool parse_in_background(Value parser) {
  TsParserObj* p = xts_parser(parser);
  if (p->background) return true;
  BufferObj* buffer = parser_buffer(p);
  if (p->within_reparse || !buffer->live || !nilp(p->last_set_ranges)) return false;
  check_buffer_size(buffer);
  drop_outworn(p);
  sync_visible_region(parser);
  if (p->tree && !p->need_reparse) return false;
  auto bg = std::make_unique<TsBackground>();
  const size_t from = size_t(buffer->begv - 1), to = size_t(buffer->zv - 1);
  const auto utf8 = [&](std::string& out, size_t a, size_t z) {
    if (!buffer->multibyte) {
      for (size_t i = a; i < z; ++i) out.push_back(char(buffer->text[i]));
      return;
    }
    const size_t n = z - a, pieces = pieces_of(n, 1 << 20);
    const std::vector<size_t> bytes = bytes_by_piece(buffer, a, n, pieces);
    const size_t base = out.size();
    out.resize_and_overwrite(base + bytes.back(), [&](char* p, size_t) {
      at_once(pieces, [&](size_t k) {
        const size_t i = n / pieces * k, e = k + 1 == pieces ? n : n / pieces * (k + 1);
        uint8_t* o = reinterpret_cast<uint8_t*>(p) + base + bytes[k];
        buffer->text.each(a + i, e - i, [&](const auto* t, size_t m) { o = chars_encode(t, m, o); });
      });
      return base + bytes.back();
    });
  };
  // the last parse's copy, with what changed since spliced in; else a new one
  const int64_t bytes = p->visible_end - p->visible_beg;
  bg->text = std::exchange(p->copy, nullptr);
  if (const TsDirty& d = p->dirty; bg->text && !bg->text->empty() && p->copy_beg == p->visible_beg &&
      int64_t(bg->text->size()) + (d.new_end - d.old_end) == bytes && size_t(d.old_end) <= bg->text->size()) {
    if (d.new_end > d.beg || d.old_end > d.beg) {
      std::string now;
      utf8(now, size_t(buf_bytepos_to_charpos(buffer, p->visible_beg + d.beg) - 1),
           size_t(buf_bytepos_to_charpos(buffer, p->visible_beg + d.new_end) - 1));
      if (bg->text.use_count() == 1) {
        std::atomic_thread_fence(std::memory_order_acquire);
        const_cast<std::string&>(*bg->text).replace(size_t(d.beg), size_t(d.old_end - d.beg), now);
      } else {   // (the buffer's, as it was opened)
        const std::string_view was = *bg->text;
        std::string next;
        next.reserve(size_t(bytes) + size_t(bytes) / 16 + 64);
        next.append(was.substr(0, size_t(d.beg))).append(now).append(was.substr(size_t(d.old_end)));
        bg->text = std::make_shared<std::string>(std::move(next));
      }
    }
  } else if (bg->text = from == 0 && to == buffer->text.size() ? buffer->text.shared() : nullptr; !bg->text) {
    std::string made;
    made.reserve(size_t(bytes) + size_t(bytes) / 16 + 64);
    utf8(made, from, to);
    bg->text = std::make_shared<std::string>(std::move(made));
  }
  p->dirty = {};
  p->copy_beg = p->visible_beg;
  bg->parser = ts_parser_new();
  ts_parser_set_language(bg->parser, ts_parser_language(p->parser));
  if (p->tree) bg->base = ts_tree_copy(p->tree), bg->had_base = true;
  bg->thread = std::thread([b = bg.get()] {
    const auto t0 = std::chrono::steady_clock::now();
    const auto read = [](void* payload, uint32_t at, TSPoint, uint32_t* n) -> const char* {
      auto* b = static_cast<TsBackground*>(payload);
      if (at >= b->text->size() || b->cancel.load(std::memory_order_relaxed)) { *n = 0; return ""; }
      *n = uint32_t(std::min<size_t>(b->text->size() - at, 65536));
      return b->text->data() + at;
    };
    b->tree = ts_parser_parse(b->parser, b->base, TSInput{b, read, TSInputEncodingUTF8, nullptr});
    // more than half of a big text's nodes are another's double
    if (!b->base && b->tree && !b->cancel.load(std::memory_order_relaxed)) {
      ts_parser_delete(std::exchange(b->parser, nullptr));
      treesit_pool_apart();
      TSTree* const all = std::exchange(b->tree, ts_tree_shared_copy(b->tree));
      // (freeing them takes tens of ms, which nobody need wait for)
      std::thread([all] { ts_tree_delete(all); }).detach();
    }
    if (!b->base && b->tree) measure(b);
    if (b->base && b->tree) b->changed = ts_tree_get_changed_ranges(b->base, b->tree, &b->n_changed);
    b->ms = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t0).count();
    b->done.store(true, std::memory_order_release);
  });
  p->background = std::move(bg);
  return true;
}

// A tree to answer with while a big text's first parse is still on its way: of
// the text's opening lines, which takes a ms or two and is what a file just opened shows.
// What is asked of the rest finds nothing; the real tree replaces it.
static void stand_in(TsParserObj* p) {
  if (p->tree) return;
  const std::string_view text = p->background && p->background->text ? std::string_view(*p->background->text) : std::string_view{};
  size_t n = std::min<size_t>(text.size(), 32768);
  // (more lines than a window has, and a third again: `treesit-background-head')
  for (size_t at = 0, lines = 0; (at = text.find('\n', at)) < n; ++at)
    if (++lines == 200) { n = at + 1; break; }
  if (n < text.size()) {
    if (const size_t nl = text.rfind('\n', n); nl != std::string_view::npos) n = nl + 1;
    while (n > 0 && (uint8_t(text[n]) & 0xC0) == 0x80) --n;
  }
  p->tree = ts_parser_parse_string(p->parser, nullptr, text.data(), uint32_t(n));
  p->head = int64_t(n);
  if (p->background) for (const TSInputEdit& e : p->background->edits) ts_tree_edit(p->tree, &e);
  p->timestamp++;
}

// treesit_ensure_parsed: reparse if needed; returns the changed ranges.
//
// Not in GNU Emacs: with `treesit-defer-slow-parses' non-nil a parse that would
// take longer than a key may (a big text: tree-sitter rebuilds every sibling
// after an edit, half a second in a 20 MB file) is not waited for. It runs on
// another thread and the tree so far answers meanwhile: edited, so its
// positions are the text's, and out of date only where the text changed. An
// editor asks its parser from many places at every key (colours, the brackets,
// what the cursor is in): any one of them waiting is the typing waiting.
Value treesit_ensure_parsed(Value parser) {
  TsParserObj* p = xts_parser(parser);
  if (p->within_reparse) return Qnil;
  BufferObj* buffer = parser_buffer(p);
  const Value deferring = find_symbol_value(Q<"treesit-defer-slow-parses">);
  const bool defer = buffer->live && nilp(p->last_set_ranges) && !nilp(deferring) &&
                     (buffer->zv - buffer->begv > 200000 || deferring == Q<"all">);
  if (defer) {
    if (p->background && !p->background->done.load(std::memory_order_acquire)) {
      stand_in(p);
      return Qnil;
    }
    if (!p->background && parse_in_background(parser)) {   // (false: the tree is the text's)
      stand_in(p);
      return Qnil;
    }
  }
  p->within_reparse = true;
  struct Guard { TsParserObj* p; ~Guard() { p->within_reparse = false; } } guard{p};
  if (p->background) {
    Value ranges = take_background(parser);
    GcRoot k(ranges);
    call_after_change_functions(parser, ranges);
    if (!p->need_reparse) {
      sync_visible_region(parser);
      if (!p->need_reparse) return ranges;
    }
    if (defer && p->outworn()) {   // (so much was changed meanwhile that it is no help: the next, over there too)
      p->within_reparse = false;
      if (parse_in_background(parser)) { stand_in(p); return Qnil; }
      p->within_reparse = true;
    }
  }
  check_buffer_size(buffer);
  drop_outworn(p);
  sync_visible_region(parser);
  if (!p->need_reparse) return Qnil;
  TSTree* tree = p->tree;
  const auto t0 = std::chrono::steady_clock::now();
  TSTree* new_tree = ts_parser_parse(p->parser, tree, p->input);
  p->last_ms = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t0).count();
  if (!new_tree) xsignal1(Q<"treesit-parse-error">, p->buffer);
  p->tree = new_tree;
  p->edits = 0;
  p->need_reparse = false;
  p->timestamp++;
  Value ranges = get_affected_ranges(tree, new_tree, parser);
  GcRoot k(ranges);
  if (tree) ts_tree_delete(tree);
  call_after_change_functions(parser, ranges);
  return ranges;
}

// ------------------------------------------------------------ cursor helper
static bool cursor_helper_1(TSTreeCursor* cursor, TSNode* target, uint32_t start_pos, uint32_t end_pos, int64_t limit) {
  if (limit <= 0) return false;
  TSNode cursor_node = ts_tree_cursor_current_node(cursor);
  if (ts_node_eq(cursor_node, *target)) return true;
  if (!((start_pos != end_pos && ts_tree_cursor_goto_first_child_for_byte(cursor, start_pos) != -1) ||
        ts_tree_cursor_goto_first_child(cursor)))
    return false;
  while (ts_node_start_byte(cursor_node = ts_tree_cursor_current_node(cursor)) <= end_pos) {
    if (ts_node_end_byte(cursor_node) >= end_pos && cursor_helper_1(cursor, target, start_pos, end_pos, limit - 1))
      return true;
    if (!ts_tree_cursor_goto_next_sibling(cursor)) break;
  }
  ts_tree_cursor_goto_parent(cursor);
  return false;
}

// treesit_cursor_helper: a cursor positioned at NODE (rooted at the tree root).
bool treesit_cursor_helper(TSTreeCursor* cursor, TSNode node, Value parser) {
  uint32_t start_pos = ts_node_start_byte(node), end_pos = ts_node_end_byte(node);
  TSNode root = ts_tree_root_node(xts_parser(parser)->tree);
  *cursor = ts_tree_cursor_new(root);
  bool ok = cursor_helper_1(cursor, &node, start_pos, end_pos, TREESIT_RECURSION_LIMIT);
  if (!ok) ts_tree_cursor_delete(cursor);
  return ok;
}

// ------------------------------------------------------------ primitives
static void check_range_argument(Value ranges) {
  BufferObj* buffer = current_buffer();
  int64_t last = buffer->begv;
  if (!listp(ranges)) wrong_type(Qlistp, ranges);
  for (Value t = ranges; consp(t); t = XCDR(t)) {
    Value r = XCAR(t);
    if (!consp(r)) wrong_type(Qconsp, r);
    if (!fixnump(XCAR(r))) wrong_type(Qfixnump, XCAR(r));
    if (!fixnump(XCDR(r))) wrong_type(Qfixnump, XCDR(r));
    int64_t beg = xfixnum(XCAR(r)), end = xfixnum(XCDR(r));
    if (!(last <= beg && beg <= end && end <= buffer->zv))
      xsignal2(Q<"treesit-range-invalid">, make_string_auto("RANGE is either overlapping, out-of-order or out-of-range"),
               ranges);
    last = end;
  }
}

static Value buffer_arg(Value buffer, BufferObj** buf) {
  if (nilp(buffer)) {
    *buf = current_buffer();
    return current_buffer_value();
  }
  if (!pvecp(buffer, PVec::Buffer)) wrong_type(Q<"bufferp">, buffer);
  *buf = native_of<BufferObj>(buffer);
  return buffer;
}

static Value parser_create(Value language, Value buffer, Value no_reuse, Value tag) {
  if (!symbolp(language)) wrong_type(Qsymbolp, language);
  if (!symbolp(tag)) wrong_type(Qsymbolp, tag);
  BufferObj* buf;
  Value buf_orig = buffer_arg(buffer, &buf);
  buf = base_of(buf);
  if (tag == Qt) wrong_type(list2(Q<"not">, Qt), Qt);
  check_buffer_size(buf);
  Value remapped = resolve_language_symbol(language);
  if (!symbolp(remapped)) wrong_type(Qsymbolp, remapped);
  if (nilp(no_reuse))
    for (Value t = buf->ts_parser_list; consp(t); t = XCDR(t)) {
      TsParserObj* p = xts_parser(XCAR(t));
      if (p->tag == tag && p->language_symbol == language && p->buffer == buf_orig) return XCAR(t);
    }
  Value sig = Qnil, data = Qnil;
  GcRoot k1(sig), k2(data);
  const TSLanguage* lang = treesit_load_language(remapped, &sig, &data);
  if (!lang) xsignal(sig, data);
  TSParser* parser = ts_parser_new();
  ts_parser_set_language(parser, lang);
  bool need_linecol = !nilp(funcall_lisp(Q<"memq">, {remapped, var("treesit-languages-require-line-column-tracking")}));
  Value lp = make_treesit_parser(buf_orig, parser, language, tag, need_linecol);
  GcRoot k3(lp);
  if (need_linecol && !buf_tracks_linecol_p(buf)) {
    buf->ts_linecol_begv = buf->ts_linecol_point = buf->ts_linecol_zv = TREESIT_BOB_LINECOL;
  }
  buf->ts_parser_list = cons(lp, buf->ts_parser_list);
  return lp;
}

static Value parser_root_node(Value parser) {
  treesit_check_parser(parser);
  treesit_ensure_parsed(parser);
  return make_treesit_node(parser, ts_tree_root_node(xts_parser(parser)->tree));
}

static int64_t node_pos(Value node, bool end) {
  TsNodeObj* n = xts_node(node);
  TsParserObj* p = xts_parser(n->parser);
  uint32_t off = end ? ts_node_end_byte(n->node) : ts_node_start_byte(n->node);
  return buf_bytepos_to_charpos(parser_buffer(p), int64_t(off) + p->visible_beg);
}

static bool cursor_first_child_for_byte(TSTreeCursor* cursor, int64_t pos, bool named) {
  if (ts_tree_cursor_goto_first_child_for_byte(cursor, uint32_t(pos)) == -1 && !ts_tree_cursor_goto_first_child(cursor))
    return false;
  TSNode node = ts_tree_cursor_current_node(cursor);
  while (named && !ts_node_is_named(node)) {
    if (!ts_tree_cursor_goto_next_sibling(cursor)) return false;
    node = ts_tree_cursor_current_node(cursor);
  }
  while (int64_t(ts_node_end_byte(node)) <= pos) {
    if (ts_tree_cursor_goto_next_sibling(cursor)) node = ts_tree_cursor_current_node(cursor);
    else return false;
  }
  return true;
}

EL_INIT_PRIO(init_treesit, 172) {
  define_error(Q<"treesit-error">, "Generic tree-sitter error", {Qerror});
  for (auto [s, m] : std::initializer_list<std::pair<const char*, const char*>>{
           {"treesit-query-error", "Query pattern is malformed"},
           {"treesit-parse-error", "Parse failed"},
           {"treesit-range-invalid", "RANGES are invalid: they have to be ordered and should not overlap"},
           {"treesit-buffer-too-large", "Buffer too large (> 4GiB)"},
           {"treesit-load-language-error", "Cannot load language definition"},
           {"treesit-node-outdated", "This node is outdated, please retrieve a new one"},
           {"treesit-buffer-changed",
            "Buffer content changed, please don't edit buffer in predicate function, etc"},
           {"treesit-node-buffer-killed", "The buffer associated with this node is killed"},
           {"treesit-parser-deleted", "This parser is deleted and cannot be used"},
           {"treesit-invalid-predicate",
            "Invalid predicate, see `treesit-thing-settings' for valid forms for a predicate"}})
    define_error(intern(s), m, {Q<"treesit-error">});

  defvar_lisp("treesit-load-name-override-list", Qnil);
  defvar_lisp("treesit-extra-load-path", Qnil);
  defvar_lisp("treesit-thing-settings", Qnil);
  defvar_lisp("treesit-language-remap-alist", Qnil);
  funcall_lisp(Q<"make-variable-buffer-local">, {Q<"treesit-language-remap-alist">});
  defvar_lisp("treesit-languages-require-line-column-tracking", list1(Q<"haskell">));
  defvar_lisp("treesit-major-mode-remap-alist", Qnil);
  defvar_lisp("treesit-defer-slow-parses", Qnil);   // (treesit_ensure_parsed)

  DEFUN("treesit-available-p", () -> bool { return true; });
  DEFUN("treesit-language-available-p", (Value language, Opt<Value> detail) -> Value {
    if (!symbolp(language)) wrong_type(Qsymbolp, language);
    Value sig = Qnil, data = Qnil;
    GcRoot k1(sig), k2(data);
    const TSLanguage* l = treesit_load_language(language, &sig, &data);
    bool d = !nilp(detail.value_or(Qnil));
    if (!l) return d ? cons(Qnil, data) : Qnil;
    return d ? cons(Qt, Qnil) : Qt;
  });
  DEFUN("treesit-library-abi-version", (Opt<Value> min_compatible) -> int64_t {
    return nilp(min_compatible.value_or(Qnil)) ? TREE_SITTER_LANGUAGE_VERSION
                                               : TREE_SITTER_MIN_COMPATIBLE_LANGUAGE_VERSION;
  });
  DEFUN("treesit-language-abi-version", (Opt<Value> language) -> Value {
    Value lang = language.value_or(Qnil);
    if (!symbolp(lang)) wrong_type(Qsymbolp, lang);
    Value sig = Qnil, data = Qnil;
    const TSLanguage* l = treesit_load_language(lang, &sig, &data);
    return l ? make_fixnum(ts_language_abi_version(l)) : Qnil;
  });
  DEFUN("treesit-grammar-location", (Value language) -> Value {
    if (!symbolp(language)) wrong_type(Qsymbolp, language);
    Value sig = Qnil, data = Qnil;
    const char* fname = nullptr;
    const TSLanguage* l = treesit_load_language(language, &sig, &data, &fname);
    if (!l || !fname || !*fname) return Qnil;
    return funcall_lisp(Q<"decode-coding-string">, {make_string(std::string_view(fname), false), Q<"utf-8">});
  });

  // Line/column tracking.
  DEFUN("treesit-tracking-line-column-p", (Opt<Value> buffer) -> bool {
    BufferObj* b;
    buffer_arg(buffer.value_or(Qnil), &b);
    return buf_tracks_linecol_p(b);
  });
  DEFUN("treesit-parser-tracking-line-column-p", (Value parser) -> bool {
    return check_ts_parser(parser)->visi_beg_linecol.bytepos != 0;
  });
  DEFUN("treesit--linecol-at", (Value pos) -> Value {
    BufferObj* b = current_buffer();
    int64_t fixpos = treesit_check_position(pos, b);
    TsLinecol lc = linecol_of_pos(b, buf_charpos_to_bytepos(b, fixpos), b->ts_linecol_point);
    return cons(make_fixnum(lc.line), make_fixnum(lc.col));
  });
  DEFUN("treesit--linecol-cache-set", (Value line, Value col, Value bytepos) -> Value {
    for (Value v : {line, col, bytepos})
      if (!fixnump(v)) wrong_type(Qfixnump, v);
    current_buffer()->ts_linecol_point = TsLinecol{xfixnum(bytepos), xfixnum(line), xfixnum(col)};
    return Qnil;
  });
  DEFUN("treesit--linecol-cache", () -> Value {
    TsLinecol c = current_buffer()->ts_linecol_point;
    return list({Q<":line">, make_fixnum(c.line), Q<":col">, make_fixnum(c.col), Q<":bytepos">, make_fixnum(c.bytepos)});
  });

  // Parsers.
  DEFUN("treesit-parser-p", (Value o) -> bool { return xts_parser(o) != nullptr; });
  DEFUN("treesit-node-p", (Value o) -> bool { return xts_node(o) != nullptr; });
  DEFUN("treesit-compiled-query-p", (Value o) -> bool { return xts_query(o) != nullptr; });
  DEFUN("treesit-query-p", (Value o) -> bool { return xts_query(o) || consp(o) || stringp(o); });
  DEFUN("treesit-parser-create", (Value language, Opt<Value> buffer, Opt<Value> no_reuse, Opt<Value> tag) -> Value {
    return parser_create(language, buffer.value_or(Qnil), no_reuse.value_or(Qnil), tag.value_or(Qnil));
  });
  DEFUN("treesit-parser-delete", (Value parser) -> Value {
    treesit_check_parser(parser);
    TsParserObj* p = xts_parser(parser);
    BufferObj* b = base_of(parser_buffer(p));
    b->ts_parser_list = funcall_lisp(Q<"delete">, {parser, b->ts_parser_list});
    p->deleted = true;
    return Qnil;
  });
  DEFUN("treesit-parser-list", (Opt<Value> buffer, Opt<Value> language, Opt<Value> tag) -> Value {
    BufferObj* buf;
    Value buf_orig = buffer_arg(buffer.value_or(Qnil), &buf);
    buf = base_of(buf);
    Value lang = language.value_or(Qnil), tg = tag.value_or(Qnil), out = Qnil;
    for (Value t = buf->ts_parser_list; consp(t); t = XCDR(t)) {
      TsParserObj* p = xts_parser(XCAR(t));
      if ((nilp(lang) || lang == p->language_symbol) && (tg == Qt || tg == p->tag) && p->buffer == buf_orig)
        out = cons(XCAR(t), out);
    }
    return funcall_lisp(Q<"nreverse">, {out});
  });
  DEFUN("treesit-parser-buffer", (Value parser) -> Value {
    treesit_check_parser(parser);
    return xts_parser(parser)->buffer;
  });
  DEFUN("treesit-parser-language", (Value parser) -> Value {
    treesit_check_parser(parser);
    return xts_parser(parser)->language_symbol;
  });
  DEFUN("treesit-parser-tag", (Value parser) -> Value {
    treesit_check_parser(parser);
    return xts_parser(parser)->tag;
  });
  DEFUN("treesit-parser-embed-level", (Value parser) -> Value {
    treesit_check_parser(parser);
    return xts_parser(parser)->embed_level;
  });
  DEFUN("treesit-parser-set-embed-level", (Value parser, Value level) -> Value {
    treesit_check_parser(parser);
    if (!nilp(level)) {
      if (!numberp(level)) wrong_type(Q<"numberp">, level);
      if (fixnump(level) && xfixnum(level) < 0) xsignal(Qargs_out_of_range, list1(level));
    }
    xts_parser(parser)->embed_level = level;
    return level;
  });
  DEFUN("treesit-parser-root-node", (Value parser) -> Value { return parser_root_node(parser); });
  DEFUN("treesit-parser-set-included-ranges", (Value parser, Value ranges) -> Value {
    treesit_check_parser(parser);
    if (!nilp(ranges) && !consp(ranges)) wrong_type(Qconsp, ranges);
    TsParserObj* p = xts_parser(parser);
    if (!nilp(funcall_lisp(Q<"equal">, {p->last_set_ranges, ranges}))) return Qnil;
    check_range_argument(ranges);
    check_buffer_size(parser_buffer(p));
    sync_visible_region(parser);
    bool success;
    if (nilp(ranges)) {
      success = ts_parser_set_included_ranges(p->parser, nullptr, 0);
    } else {
      uint32_t len = 0;
      TSRange* rs = make_ts_ranges(ranges, parser, &len);
      success = ts_parser_set_included_ranges(p->parser, rs, len);
      free(rs);
    }
    if (!success)
      xsignal2(Q<"treesit-range-invalid">, make_string_auto("Something went wrong when setting ranges"), ranges);
    p->need_reparse = true;
    p->last_set_ranges = funcall_lisp(Q<"copy-tree">, {ranges});
    return Qnil;
  });
  DEFUN("treesit-parser-included-ranges", (Value parser) -> Value {
    treesit_check_parser(parser);
    sync_visible_region(parser);
    return xts_parser(parser)->last_set_ranges;
  });
  DEFUN("treesit-parser-notifiers", (Value parser) -> Value {
    treesit_check_parser(parser);
    return xts_parser(parser)->after_change_functions;
  });
  DEFUN("treesit-parser-add-notifier", (Value parser, Value function) -> Value {
    treesit_check_parser(parser);
    TsParserObj* p = xts_parser(parser);
    if (nilp(funcall_lisp(Q<"memq">, {function, p->after_change_functions})))
      p->after_change_functions = cons(function, p->after_change_functions);
    return Qnil;
  });
  DEFUN("treesit-parser-remove-notifier", (Value parser, Value function) -> Value {
    treesit_check_parser(parser);
    TsParserObj* p = xts_parser(parser);
    if (!nilp(funcall_lisp(Q<"memq">, {function, p->after_change_functions})))
      p->after_change_functions = funcall_lisp(Q<"delq">, {function, p->after_change_functions});
    return Qnil;
  });
  DEFUN("treesit-parse-string", (Value string, Value language) -> Value {
    if (!symbolp(language)) wrong_type(Qsymbolp, language);
    if (!stringp(string)) wrong_type(Qstringp, string);
    Value name = funcall_lisp(Q<"generate-new-buffer-name">, {make_string_auto(" *treesit-parse-string*"), Qnil});
    Value buffer = funcall_lisp(Q<"get-buffer-create">, {name, Qt});
    GcRoot k(buffer);
    Value old = current_buffer_value();
    funcall_lisp(Q<"set-buffer">, {buffer});
    funcall_lisp(Q<"insert">, {string});
    funcall_lisp(Q<"set-buffer">, {old});
    Value parser = parser_create(language, buffer, Qt, Qnil);
    GcRoot kp(parser);
    xts_parser(parser)->need_to_gc_buffer = true;
    native_of<BufferObj>(buffer)->ts_parser_list = Qnil;
    return parser_root_node(parser);
  });
  // Not in GNU Emacs: t while PARSER's buffer is being parsed on another thread
  // (started now if its tree is out of date), nil when the tree is current.
  DEFUN("treesit-parse-in-background", (Value parser) -> bool {
    treesit_check_parser(parser);
    return parse_in_background(parser);
  });
  // Take the tree a finished background parse made: the ranges that changed.
  // Unlike treesit-parser-changed-regions it doesn't parse what was edited since.
  DEFUN("treesit-take-background", (Value parser) -> Value {
    treesit_check_parser(parser);
    TsParserObj* p = xts_parser(parser);
    if (!p->background || p->within_reparse) return Qnil;
    Value ranges = take_background(parser);
    GcRoot k(ranges);
    call_after_change_functions(parser, ranges);
    return ranges;
  });
  // (DEPTH . WIDTH) of the tree a background parse made first, or nil.
  DEFUN("treesit-background-shape", (Value parser) -> Value {
    treesit_check_parser(parser);
    TsParserObj* p = xts_parser(parser);
    return p->depth ? cons(make_fixnum(p->depth), make_fixnum(p->width)) : Qnil;
  });
  // Is a background parse running and not done? Never waits.
  DEFUN("treesit-background-busy-p", (Value parser) -> bool {
    treesit_check_parser(parser);
    TsParserObj* p = xts_parser(parser);
    return p->background && !p->background->done.load(std::memory_order_acquire);
  });
  // While a big text's first parse is at work: the position up to which the tree so far is of the text (what is
  // near where that was cut left out), nil when it is of none of it or the text has changed.
  DEFUN("treesit-background-head", (Value parser) -> Value {
    treesit_check_parser(parser);
    TsParserObj* p = xts_parser(parser);
    if (!p->background || p->background->had_base || !p->background->edits.empty()) return Qnil;
    stand_in(p);
    return p->head ? make_fixnum(buf_bytepos_to_charpos(parser_buffer(p), p->visible_beg + p->head / 4 * 3)) : Qnil;
  });
  DEFUN("treesit-parser-changed-regions", (Value parser) -> Value {
    treesit_check_parser(parser);
    return treesit_ensure_parsed(parser);
  });

  // Nodes.
  DEFUN("treesit-node-type", (Value node) -> Value {
    if (nilp(node)) return Qnil;
    treesit_check_node(node);
    const char* type = ts_node_type(xts_node(node)->node);
    return make_string_auto(type ? type : "");
  });
  DEFUN("treesit-node-start", (Value node) -> Value {
    if (nilp(node)) return Qnil;
    treesit_check_node(node);
    return make_fixnum(node_pos(node, false));
  });
  DEFUN("treesit-node-end", (Value node) -> Value {
    if (nilp(node)) return Qnil;
    treesit_check_node(node);
    return make_fixnum(node_pos(node, true));
  });
  DEFUN("treesit-node-string", (Value node) -> Value {
    if (nilp(node)) return Qnil;
    treesit_check_node(node);
    char* s = ts_node_string(xts_node(node)->node);
    Value r = make_string_auto(s);
    treesit_free(s);
    return r;
  });
  DEFUN("treesit-node-parent", (Value node) -> Value {
    if (nilp(node)) return Qnil;
    treesit_check_node(node);
    TsNodeObj* n = xts_node(node);
    Value parser = n->parser;
    TSTreeCursor cursor;
    if (!treesit_cursor_helper(&cursor, n->node, parser)) return Qnil;
    Value r = Qnil;
    if (ts_tree_cursor_goto_parent(&cursor)) r = make_treesit_node(parser, ts_tree_cursor_current_node(&cursor));
    ts_tree_cursor_delete(&cursor);
    return r;
  });
  DEFUN("treesit-node-child", (Value node, Value n, Opt<Value> named) -> Value {
    if (nilp(node)) return Qnil;
    treesit_check_node(node);
    if (!integerp(n)) wrong_type(Qintegerp, n);
    int64_t idx = fixnump(n) ? xfixnum(n) : INT64_MAX;
    TSNode tn = xts_node(node)->node;
    bool nm = !nilp(named.value_or(Qnil));
    if (idx < 0) idx += nm ? ts_node_named_child_count(tn) : ts_node_child_count(tn);
    if (idx < 0) return Qnil;
    if (idx > int64_t(UINT32_MAX)) xsignal1(Qargs_out_of_range, n);
    TSNode child = nm ? ts_node_named_child(tn, uint32_t(idx)) : ts_node_child(tn, uint32_t(idx));
    if (ts_node_is_null(child)) return Qnil;
    return make_treesit_node(xts_node(node)->parser, child);
  });
  DEFUN("treesit-node-check", (Value node, Value property) -> Value {
    if (nilp(node)) return Qnil;
    check_ts_node(node);
    if (!symbolp(property)) wrong_type(Qsymbolp, property);
    TsNodeObj* n = xts_node(node);
    TSNode tn = n->node;
    if (property == Q<"outdated">) return treesit_node_uptodate_p(node) ? Qnil : Qt;
    treesit_check_node(node);
    bool r;
    if (property == Q<"named">) r = ts_node_is_named(tn);
    else if (property == Q<"missing">) r = ts_node_is_missing(tn);
    else if (property == Q<"extra">) r = ts_node_is_extra(tn);
    else if (property == Q<"has-error">) r = ts_node_has_error(tn);
    else if (property == Q<"live">) {
      // treesit_parser_live_p
      TsParserObj* p = xts_parser(n->parser);
      r = !p->deleted && parser_buffer(p)->live;
    }
    else
      xsignal2(Qerror, make_string_auto("Expecting `named', `missing', `extra', `outdated', `has-error', or `live', but got"),
               property);
    return r ? Qt : Qnil;
  });
  DEFUN("treesit-node-field-name-for-child", (Value node, Value n) -> Value {
    if (nilp(node)) return Qnil;
    treesit_check_node(node);
    if (!integerp(n)) wrong_type(Qintegerp, n);
    int64_t idx = fixnump(n) ? xfixnum(n) : INT64_MAX;
    TSNode tn = xts_node(node)->node;
    if (idx < 0) idx += ts_node_child_count(tn);
    if (idx < 0) return Qnil;
    if (idx > int64_t(UINT32_MAX)) xsignal1(Qargs_out_of_range, n);
    const char* name = ts_node_field_name_for_child(tn, uint32_t(idx));
    return name ? make_string_auto(name) : Qnil;
  });
  DEFUN("treesit-node-child-count", (Value node, Opt<Value> named) -> Value {
    if (nilp(node)) return Qnil;
    treesit_check_node(node);
    TSNode tn = xts_node(node)->node;
    return make_fixnum(nilp(named.value_or(Qnil)) ? ts_node_child_count(tn) : ts_node_named_child_count(tn));
  });
  DEFUN("treesit-node-child-by-field-name", (Value node, Value field_name) -> Value {
    if (nilp(node)) return Qnil;
    treesit_check_node(node);
    if (!stringp(field_name)) wrong_type(Qstringp, field_name);
    std::string_view f = xstring(field_name)->sv();
    TSNode child = ts_node_child_by_field_name(xts_node(node)->node, f.data(), uint32_t(f.size()));
    if (ts_node_is_null(child)) return Qnil;
    return make_treesit_node(xts_node(node)->parser, child);
  });
  DEFUN("treesit-node-next-sibling", (Value node, Opt<Value> named) -> Value {
    if (nilp(node)) return Qnil;
    treesit_check_node(node);
    TSNode tn = xts_node(node)->node;
    TSNode s = nilp(named.value_or(Qnil)) ? ts_node_next_sibling(tn) : ts_node_next_named_sibling(tn);
    return ts_node_is_null(s) ? Qnil : make_treesit_node(xts_node(node)->parser, s);
  });
  DEFUN("treesit-node-prev-sibling", (Value node, Opt<Value> named) -> Value {
    if (nilp(node)) return Qnil;
    treesit_check_node(node);
    TSNode tn = xts_node(node)->node;
    TSNode s = nilp(named.value_or(Qnil)) ? ts_node_prev_sibling(tn) : ts_node_prev_named_sibling(tn);
    return ts_node_is_null(s) ? Qnil : make_treesit_node(xts_node(node)->parser, s);
  });
  // treesit.el's treesit--children-covering-range-recurse, with a cursor.
  // Its own asks each child for its next sibling, which tree-sitter answers by
  // counting from the parent's first: a file's root has a child a declaration,
  // and far down a 300 000 line file every ask was a millisecond, a dozen of
  // them for each stretch fontified.
  DEFUN("treesit-children-covering-range", (Value node, Value start, Value end, Value threshold, Opt<Value> limit) -> Value {
    if (nilp(node)) return Qnil;
    treesit_check_node(node);
    const Value parser = xts_node(node)->parser;
    TsParserObj* p = xts_parser(parser);
    BufferObj* buf = parser_buffer(p);
    const int64_t from = treesit_check_position(start, buf), to = position_arg(end);
    const int64_t big = position_arg(threshold);
    const int64_t from_byte = buf_charpos_to_bytepos(buf, from) - p->visible_beg;
    const auto charpos = [&](uint32_t off) { return buf_bytepos_to_charpos(buf, int64_t(off) + p->visible_beg); };
    const std::function<Value(TSNode, int64_t)> covering = [&](TSNode nd, int64_t lim) -> Value {
      GcRoot result(Qnil);
      TSTreeCursor cursor = ts_tree_cursor_new(nd);
      bool have = cursor_first_child_for_byte(&cursor, from_byte, false);
      while (lim > 0 && have) {
        const TSNode child = ts_tree_cursor_current_node(&cursor);
        const int64_t cs = charpos(ts_node_start_byte(child));
        if (cs > to) break;
        if (charpos(ts_node_end_byte(child)) - cs > big) {   // still too large: its children
          Value sub = covering(child, lim - 1);
          GcRoot keep(sub);
          for (Value l = sub; consp(l); l = XCDR(l)) result.v = cons(XCAR(l), result.v);
        } else {
          Value made = make_treesit_node(parser, child);
          GcRoot keep(made);
          result.v = cons(made, result.v);
        }
        have = ts_tree_cursor_goto_next_sibling(&cursor);
      }
      ts_tree_cursor_delete(&cursor);
      if (!nilp(result.v) || lim <= 0) return result.v;
      return list1(make_treesit_node(parser, nd));   // no child (or none here): the node itself
    };
    const int64_t lim = limit && !nilp(*limit) ? position_arg(*limit) : 100;
    Value r = covering(xts_node(node)->node, lim);
    return r;
  });
  DEFUN("treesit-node-first-child-for-pos", (Value node, Value pos, Opt<Value> named) -> Value {
    if (nilp(node)) return Qnil;
    treesit_check_node(node);
    TsNodeObj* n = xts_node(node);
    TsParserObj* p = xts_parser(n->parser);
    BufferObj* buf = parser_buffer(p);
    int64_t fixpos = treesit_check_position(pos, buf);
    int64_t byte_pos = buf_charpos_to_bytepos(buf, fixpos);
    TSTreeCursor cursor = ts_tree_cursor_new(n->node);
    if (!cursor_first_child_for_byte(&cursor, byte_pos - p->visible_beg, !nilp(named.value_or(Qnil)))) {
      ts_tree_cursor_delete(&cursor);
      return Qnil;
    }
    Value r = make_treesit_node(n->parser, ts_tree_cursor_current_node(&cursor));
    ts_tree_cursor_delete(&cursor);
    return r;
  });
  DEFUN("treesit-node-descendant-for-range", (Value node, Value beg, Value end, Opt<Value> named) -> Value {
    if (nilp(node)) return Qnil;
    treesit_check_node(node);
    TsNodeObj* n = xts_node(node);
    TsParserObj* p = xts_parser(n->parser);
    BufferObj* buf = parser_buffer(p);
    int64_t fb = treesit_check_position(beg, buf), fe = treesit_check_position(end, buf);
    int64_t bb = buf_charpos_to_bytepos(buf, fb) - p->visible_beg, eb = buf_charpos_to_bytepos(buf, fe) - p->visible_beg;
    TSNode child = nilp(named.value_or(Qnil)) ? ts_node_descendant_for_byte_range(n->node, uint32_t(bb), uint32_t(eb))
                                              : ts_node_named_descendant_for_byte_range(n->node, uint32_t(bb), uint32_t(eb));
    return ts_node_is_null(child) ? Qnil : make_treesit_node(n->parser, child);
  });
  DEFUN("treesit-node-eq", (Value n1, Value n2) -> Value {
    if (nilp(n1) || nilp(n2)) return Qnil;
    check_ts_node(n1);
    check_ts_node(n2);
    return ts_node_eq(xts_node(n1)->node, xts_node(n2)->node) ? Qt : Qnil;
  });
}
#endif

}  // namespace el
