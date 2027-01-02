// editor/buffer.cpp — buffers, markers, narrowing, buffer-local variables.
#include <algorithm>
#include <memory>
#include <cstdlib>
#include <string>
#include <vector>
#include <unistd.h>
#include "core/parallel.hpp"
#include "editor/buffer.hpp"
#include "editor/insdel.hpp"
#include "elispp/elispp.hpp"
#include "gc/heap.hpp"
#include "io/reader.hpp"
#include "libs/treesit.hpp"
#include "prims/defun.hpp"
#include "prims/strings.hpp"

namespace el {

static Value current_buffer_v = Qnil;
static Value buffer_list = Qnil;   // live buffers, most recent first
Value nconc_append(Value list, Value x);
static BufferObj* cur() { return native_of<BufferObj>(current_buffer_v); }
BufferObj* current_buffer() { return cur(); }
Value current_buffer_value() { return current_buffer_v; }
// Thread switch: make B current without observer noise.
void set_current_buffer_internal(Value b) { current_buffer_v = b; }
Value buffer_value_of(BufferObj* b) { return b->self; }
Value marker_value_of(MarkerObj* m) { return m->self; }
Value marker_object(MarkerObj* m) {
  Value v = make_native(PVec::Marker, m);
  m->self = v;
  return v;
}

BufferObj::~BufferObj() { markers.clear(); }

// Loops over every marker of a buffer, run for every change: with the wide
// compares of the processor it runs on (x86-64's least has none for 64 bits).
#if defined(__x86_64__) && defined(__linux__)
#define EL_WIDE __attribute__((target_clones("avx2", "default")))
#else
#define EL_WIDE
#endif
EL_WIDE static bool places_inserted(int64_t* p, size_t k, int64_t at, int64_t n) {
  int64_t there = 0;
  for (size_t i = 0; i < k; ++i) {
    there |= -int64_t(p[i] == at);
    p[i] += p[i] > at ? n : 0;
  }
  return there != 0;
}
EL_WIDE static void places_deleted(int64_t* p, size_t k, int64_t from, int64_t to) {
  const int64_t n = to - from;
  for (size_t i = 0; i < k; ++i) p[i] = p[i] >= to ? p[i] - n : p[i] > from ? from : p[i];
}
EL_WIDE static bool places_any(const int64_t* p, size_t k, int64_t from, int64_t to) {
  int64_t hit = 0;
  for (size_t i = 0; i < k; ++i) hit |= -int64_t(p[i] >= from) & -int64_t(p[i] <= to);
  return hit != 0;
}

void MarkerList::inserted(int64_t at, int64_t n, bool before_markers) {
  for (size_t i = 0; i < at_.size(); i += kBlock) {
    const size_t k = std::min(kBlock, at_.size() - i);
    if (!places_inserted(at_.data() + i, k, at, n)) continue;
    for (size_t j = i; j < i + k; ++j)
      if (at_[j] == at && who_[j] && (before_markers || who_[j]->insertion_type)) at_[j] += n;
  }
}
void MarkerList::deleted(int64_t from, int64_t to) { places_deleted(at_.data(), at_.size(), from, to); }
bool MarkerList::any_in(size_t beg, size_t end, int64_t from, int64_t to) const { return places_any(at_.data() + beg, end - beg, from, to); }

void MarkerList::close_up() {
  size_t k = 0;
  for (size_t i = 0; i < who_.size(); ++i)
    if (who_[i]) { who_[k] = who_[i]; at_[k] = at_[i]; who_[k]->slot = uint32_t(k); ++k; }
  who_.resize(k); at_.resize(k);
  gone_ = 0;
}
void MarkerList::drop_dying() {
  for (size_t i = 0; i < who_.size(); ++i)
    if (who_[i] && who_[i]->dying) { who_[i] = nullptr; ++gone_; }
  close_up();
}
void MarkerList::clear() {
  for (size_t i = 0; i < who_.size(); ++i)
    if (MarkerObj* m = who_[i]) { m->last = at_[i]; m->buf = nullptr; m->bufv = Qnil; }
  who_.clear(); at_.clear(); gone_ = 0;
}

void mark_buffer_roots(Tracer& t) {
  t.mark(current_buffer_v);
  t.mark(buffer_list);
}

bool bufferp(Value v) { return is<BufferObj>(v); }
bool markerp(Value v) { return is<MarkerObj>(v); }
Value marker_position_value(Value m) {
  MarkerObj* mk = native_of<MarkerObj>(m);
  if (!mk->buf) error("Marker does not point anywhere");
  return make_fixnum(mk->pos());
}

std::string buffer_print_name(Value b) {
  BufferObj* bo = native_of<BufferObj>(b);
  if (!bo->live) return "#<killed buffer>";
  return "#<buffer " + std::string(xstring(bo->name)->sv()) + ">";
}
std::string marker_print_desc(Value m) {
  MarkerObj* mk = native_of<MarkerObj>(m);
  if (!mk->buf) return "#<marker in no buffer>";
  return "#<marker at " + std::to_string(mk->pos()) + " in " + std::string(xstring(mk->buf->name)->sv()) + ">";
}

// ------------------------------------------------------------ positions
int64_t position_arg(Value v) {
  if (fixnump(v)) return xfixnum(v);
  if (markerp(v)) return xfixnum(marker_position_value(v));
  wrong_type(Qinteger_or_marker_p, v);
}
static int64_t pos_arg(Value v) { return position_arg(v); }
static int64_t check_pos(int64_t p, Value orig) {
  BufferObj* b = cur();
  if (p < b->begv || p > b->zv) args_out_of_range(orig, orig);
  return p;
}

static Value text_to_string(const BufferObj* b, int64_t from, int64_t to, bool props = false) {
  const size_t n = to > from ? size_t(to - from) : 0, at = size_t(from - 1);
  Value s;
  uint8_t* o = nullptr;
  if (!b->multibyte) {
    s = make_string_raw(n, int64_t(n), false, &o);
    b->text.each(at, n, [&](const auto* t, size_t k) {
      for (size_t i = 0; i < k; ++i) {
        const int64_t c = int64_t(t[i]);
        *o++ = uint8_t(c < 0x100 ? c : char_byte8_p(c) ? char_to_byte8(c) : c & 0xFF);
      }
    });
  } else {
    // insdel.c make_buffer_string_both: the string follows the buffer's
    // multibyteness, even when the text is ASCII.
    size_t nbytes = 0;
    b->text.each(at, n, [&](const auto* t, size_t k) { nbytes += chars_bytes(t, k); });
    s = make_string_raw(nbytes, int64_t(n), true, &o);
    b->text.each(at, n, [&](const auto* t, size_t k) { o = chars_encode(t, k, o); });
  }
  if (props && !b->props.empty()) {
    const NoGc still;
    set_string_props(s, b->props.slice(from - 1, to - 1));
  }
  return s;
}

// Change notification for the embedding editor (incremental redisplay).
static void notify_change(BufferObj* b, int64_t start, int64_t old_end, int64_t new_end) {
  if (!b->watched) [[likely]] return;
  for (elispp::BufferObserver* o : elispp::buffer_observers()) o->on_change({b, start, old_end, new_end});
}

Value buffer_text(const BufferObj* b, int64_t from, int64_t to) { return text_to_string(b, from, to, true); }
void notify_text_change(BufferObj* b, int64_t start, int64_t old_end, int64_t new_end) { notify_change(b, start, old_end, new_end); }

// Calls F on every live buffer other than B that shares B's text.
template <class F> static void for_each_sharer(BufferObj* b, F&& f) {
  BufferObj* root = b->base ? b->base : b;
  if (root->indirects.empty()) return;
  if (root != b) f(root);
  for (BufferObj* o : root->indirects) if (o != b) f(o);
}

// (INS in bytes: ASCII)
template <class C> static void insert_text(BufferObj* b, std::basic_string<C>&& ins, bool before_markers = false,
                                           bool inherit = false, Value props_from = Qnil) {
  int64_t at = b->pt;
  int64_t n = int64_t(ins.size());
  if (n == 0) return;
  modify_begin(b, at, at);
  at = b->pt;   // hooks may move point
  TsEdit tse = treesit_pre_change(b, at, at);
  if (b->text.empty() && ins.size() >= 65536) {
    b->text = std::move(ins);   // a file into its buffer: the text is not copied again
  } else {
    b->text.insert(size_t(at - 1), std::basic_string_view<C>(ins));
  }
  treesit_text_changed(b, at);
  b->markers.inserted(at, n, before_markers);
  b->props.insert_gap(at - 1, n, inherit);
  if (!b->overlays.empty()) overlays_adjust_insert(b, at, n, before_markers);
  b->zv += n;
  b->pt += n;
  for_each_sharer(b, [&](BufferObj* o) {
    o->markers.inserted(at, n, before_markers);
    if (!o->overlays.empty()) overlays_adjust_insert(o, at, n, before_markers);
    if (o->pt > at || (o->pt == at && before_markers)) o->pt += n;
    if (o->begv > at || (o->begv == at && before_markers)) o->begv += n;
    if (o->zv >= at) o->zv += n;
    o->modiff = b->modiff; o->chars_modiff = b->chars_modiff;
  });
  treesit_post_change(b, tse, at + n);
  record_insert(b, at, n);
  if (stringp(props_from)) insert_string_props(b, props_from, at, inherit);
  notify_change(b, at, at, at + n);
  modify_end(b, at, at + n, 0);
}

static void insert_chars(BufferObj* b, const std::vector<int64_t>& cs, bool before_markers = false,
                         bool inherit = false, Value props_from = Qnil) {
  std::u32string ins;
  ins.reserve(cs.size());
  for (int64_t c : cs) ins.push_back(char32_t(c));
  insert_text(b, std::move(ins), before_markers, inherit, props_from);
}

// insdel.c copy_text: inserting a unibyte string into a multibyte buffer
// turns bytes >= 0x80 into raw-byte chars; a multibyte string into a
// unibyte buffer keeps only the low byte of each char.
std::vector<int64_t> chars_for_buffer(BufferObj* b, Value s) {
  std::vector<int64_t> cs = string_to_chars(s);
  if (b->multibyte && !xstring(s)->multibyte()) {
    for (int64_t& c : cs) if (c >= 0x80) c += 0x3FFF00;
  } else if (!b->multibyte && xstring(s)->multibyte()) {
    for (int64_t& c : cs) c = c >= 0x3FFF80 ? c - 0x3FFF00 : c & 0xff;
  }
  return cs;
}

// The same, as the buffer stores them: decoded once, with room to type after
// a long text.
static size_t room_after(size_t n) { return n >= 65536 ? n / 16 + 256 : 0; }
// BYTES of the internal form at D, N characters, written at O.
static size_t widen(const uint8_t* d, size_t bytes, char32_t* o, size_t n, bool bmb) {
  size_t k = 0;
  if (bytes == n) {   // a byte a character: nothing to decode
    for (; k < n; ++k) o[k] = d[k];
    return n;
  }
  for (int64_t i = 0, e = int64_t(bytes); i < e && k < n;) {
    if (d[i] < 0x80) {
      while (i + 32 <= e && k + 32 <= n) {   // (plain text by the stretch)
        uint64_t w[4];
        std::memcpy(w, d + i, 32);
        if ((w[0] | w[1] | w[2] | w[3]) & 0x8080808080808080ull) break;
        for (int j = 0; j < 32; ++j) o[k + size_t(j)] = d[i + j];
        i += 32, k += 32;
      }
      if (i < e && k < n && d[i] < 0x80) o[k++] = d[i++];
      continue;
    }
    int len;
    const int64_t c = string_char(d + i, &len);
    o[k++] = char32_t(bmb ? c : c >= 0x3FFF80 ? c - 0x3FFF00 : c & 0xff);
    i += len;
  }
  return k;
}
static std::u32string wide_text(const uint8_t* d, size_t bytes, size_t n, bool smb, bool bmb) {
  std::u32string out;
  out.resize_and_overwrite(n + room_after(n), [&](char32_t* o, size_t) {
    if (smb) return widen(d, bytes, o, n, bmb);
    for (size_t i = 0; i < n; ++i) o[i] = d[i] >= 0x80 && bmb ? char32_t(d[i]) + 0x3FFF00 : char32_t(d[i]);
    return n;
  });
  return out;
}

std::u32string text_for_buffer(BufferObj* b, Value s) {
  const String* st = xstring(s);
  return wide_text(st->data, size_t(st->size_byte), size_t(st->size), st->multibyte(), b->multibyte);
}
// A file's bytes, TEXT of which is its text in the internal form, into a
// multibyte buffer at point: the characters it had.
int64_t insert_file_text(BufferObj* b, std::string&& bytes, std::string_view text, bool ascii) {
  const auto as_it_is = [&] {   // ASCII: the bytes are the buffer's
    const auto n = int64_t(bytes.size());
    insert_text(b, std::move(bytes));
    return n;
  };
  if (ascii && text.size() == bytes.size()) return as_it_is();
  const auto* d = reinterpret_cast<const uint8_t*>(text.data());
  const size_t pieces = pieces_of(text.size(), 1 << 20);
  const std::vector<size_t> from = cut_text(text, pieces);
  std::vector<size_t> at(pieces + 1, 0);   // the characters before each piece
  at_once(pieces, [&](size_t k) {
    at[k + 1] = size_t(std::count_if(d + from[k], d + from[k + 1], [](uint8_t c) { return (c & 0xC0) != 0x80; }));
  });
  for (size_t k = 0; k < pieces; ++k) at[k + 1] += at[k];
  const auto n = int64_t(at[pieces]);
  if (size_t(n) == bytes.size()) return as_it_is();
  std::u32string wide;
  wide.resize_and_overwrite(size_t(n) + room_after(size_t(n)), [&](char32_t* o, size_t) {
    at_once(pieces, [&](size_t k) { widen(d + from[k], from[k + 1] - from[k], o + at[k], at[k + 1] - at[k], true); });
    return size_t(n);
  });
  std::string().swap(bytes);   // (not kept while its text goes in)
  insert_text(b, std::move(wide));
  return n;
}

// Insert a Lisp string (with its text properties) at point.
static void insert_string(BufferObj* b, Value s, bool before_markers, bool inherit) {
  const std::string_view bytes = xstring(s)->sv();
  if (all_ascii(bytes.data(), bytes.size())) insert_text(b, std::string(bytes), before_markers, inherit, s);
  else insert_text(b, text_for_buffer(b, s), before_markers, inherit, s);
}

static void delete_range(BufferObj* b, int64_t from, int64_t to) {
  if (from > to) std::swap(from, to);
  if (from == to) return;
  int64_t range_length = to - from;
  modify_begin(b, from, to, true, &from);
  to = from + range_length;
  from = std::clamp(from, b->begv, b->zv);
  to = std::clamp(to, b->begv, b->zv);
  if (from >= to) return;
  if (undo_recording()) {   // the text is kept only where undo can bring it back
    Value text = text_to_string(b, from, to, true);
    GcRoot keep(text);
    record_delete(b, from, text);
  }
  TsEdit tse = treesit_pre_change(b, from, to);
  b->text.erase(size_t(from - 1), size_t(to - from));
  treesit_text_changed(b, from);
  int64_t n = to - from;
  b->markers.deleted(from, to);
  if (b->pt >= to) b->pt -= n;
  else if (b->pt > from) b->pt = from;
  b->props.delete_range(from - 1, to - 1);
  if (!b->overlays.empty()) overlays_adjust_delete(b, from, to);
  b->zv -= n;
  for_each_sharer(b, [&](BufferObj* o) {
    auto map = [&](int64_t p) { return p >= to ? p - n : p > from ? from : p; };
    o->markers.deleted(from, to);
    if (!o->overlays.empty()) overlays_adjust_delete(o, from, to);
    o->pt = map(o->pt); o->begv = map(o->begv); o->zv = map(o->zv);
    o->modiff = b->modiff; o->chars_modiff = b->chars_modiff;
  });
  treesit_post_change(b, tse, from);
  notify_change(b, from, to, from);
  modify_end(b, from, from, n);
}

void buffer_set_char(BufferObj* b, int64_t pos, int64_t c, bool record_undo) {
  if (record_undo) {
    Value text = text_to_string(b, pos, pos + 1, true);
    GcRoot keep(text);
    record_delete(b, pos, text);
    record_insert(b, pos, 1);
  }
  TsEdit tse = treesit_pre_change(b, pos, pos + 1);
  b->text.put(size_t(pos - 1), char32_t(c));
  treesit_text_changed(b, pos);
  treesit_post_change(b, tse, pos + 1);
  notify_change(b, pos, pos + 1, pos + 1);
}

void casify_unchanged(BufferObj* b, int64_t start, int64_t end) {
  modify_begin(b, start, end);
  Value text = text_to_string(b, start, end, true);
  GcRoot keep(text);
  record_delete(b, start, text);
  record_insert(b, start, end - start);
  ++b->modiff;
  b->chars_modiff = b->modiff;
  b->modified = true;
}

// insdel.c replace_range (as casefiddle uses it): replace [FROM, TO) with
// CS. Same length: text properties, markers and point stay; otherwise the
// old text is deleted and the new inserted, markers after TO shift.
// casify_region: before-change sees [RSTART, REND) and undo records that
// whole region; after-change sees only the changed span.
void replace_buffer_chars(BufferObj* b, int64_t from, int64_t to, const std::vector<int64_t>& cs,
                          int64_t rstart, int64_t rend) {
  int64_t oldlen = to - from, newlen = int64_t(cs.size());
  if (rstart <= 0) { rstart = from; rend = to; }
  modify_begin(b, rstart, rend);
  Value text = text_to_string(b, rstart, rend, true);
  GcRoot keep(text);
  record_delete(b, rstart, text);
  std::u32string ins;
  ins.reserve(cs.size());
  for (int64_t c : cs) ins.push_back(char32_t(c));
  TsEdit tse = treesit_pre_change(b, from, to);
  if (oldlen == newlen) {
    b->text.replace(size_t(from - 1), size_t(oldlen), ins);
    treesit_text_changed(b, from);
  } else {
    b->text.replace(size_t(from - 1), size_t(oldlen), ins);
    treesit_text_changed(b, from);
    int64_t d = newlen - oldlen;
    auto map = [&](int64_t p) { return p >= to ? p + d : p > from + newlen ? from + newlen : p; };
    b->markers.move(map);
    b->pt = map(b->pt);
    if (d > 0) b->props.insert_gap(to - 1, d, true);
    else b->props.delete_range(from + newlen - 1, to - 1);
    if (!b->overlays.empty()) {
      if (d > 0) overlays_adjust_insert(b, to, d, false);
      else overlays_adjust_delete(b, from + newlen, to);
    }
    b->zv += d;
    for_each_sharer(b, [&](BufferObj* o) {
      o->markers.move(map);
      o->pt = map(o->pt); o->zv += d;
    });
  }
  treesit_post_change(b, tse, from + newlen);
  for_each_sharer(b, [&](BufferObj* o) { o->modiff = b->modiff; o->chars_modiff = b->chars_modiff; });
  record_insert(b, rstart, (rend - rstart) + newlen - oldlen);
  notify_change(b, from, to, from + newlen);
  modify_end(b, from, from + newlen, oldlen);
}

// insdel.c replace_range: replace [FROM, TO) of B with NEW (a string,
// with its text properties) as one change. Markers inside the replaced
// text go to FROM; point inside it goes to the end of the new text.
void replace_range_string(BufferObj* b, int64_t from, int64_t to, Value ins_s, bool run_hooks, bool inherit) {
  GcRoot keep_ins(ins_s);
  if (run_hooks) {
    int64_t range_length = to - from;
    modify_begin(b, from, to, true, &from);
    to = from + range_length;
  }
  from = std::clamp(from, b->begv, b->zv);
  to = std::clamp(to, b->begv, b->zv);
  std::vector<int64_t> cs = chars_for_buffer(b, ins_s);
  int64_t oldlen = to - from, newlen = int64_t(cs.size());
  if (oldlen <= 0 && newlen == 0) return;
  Value deletion = Qnil;
  GcRoot keep(deletion);
  if (oldlen > 0) deletion = text_to_string(b, from, to, true);
  std::u32string ins;
  ins.reserve(cs.size());
  for (int64_t c : cs) ins.push_back(char32_t(c));
  TsEdit tse = treesit_pre_change(b, from, to);
  b->text.replace(size_t(from - 1), size_t(oldlen), ins);
  treesit_text_changed(b, from);
  // insdel.c: record the insertion first (after the deletion), so undo
  // deletes the new text before restoring the old.
  if (!nilp(deletion)) {
    record_insert(b, from + oldlen, newlen);
    record_delete(b, from, deletion);
  }
  int64_t d = newlen - oldlen;
  auto move_markers = [&](MarkerList& l) {
    if (oldlen == 0) l.inserted(from, newlen, false);
    else l.move([&](int64_t p) { return p >= to ? p + d : p > from ? from : p; });
  };
  move_markers(b->markers);
  if (from < b->pt || b->pt == to) b->pt += from + newlen - std::min(b->pt, to);
  if (oldlen > 0) b->props.delete_range(from - 1, to - 1);
  if (newlen > 0) b->props.insert_gap(from - 1, newlen, inherit);
  if (!b->overlays.empty()) {
    if (newlen > 0) overlays_adjust_insert(b, from + oldlen, newlen, true);
    if (oldlen > 0) overlays_adjust_delete(b, from, from + oldlen);
  }
  b->zv += d;
  for_each_sharer(b, [&](BufferObj* o) {
    move_markers(o->markers);
    auto mp = [&](int64_t p) { return p >= to ? p + d : p > from ? from : p; };
    o->pt = mp(o->pt);
    o->zv += d;
    o->modiff = b->modiff;
    o->chars_modiff = b->chars_modiff;
  });
  treesit_post_change(b, tse, from + newlen);
  if (newlen > 0) {
    if (nilp(deletion)) record_insert(b, from, newlen);
    insert_string_props(b, ins_s, from, inherit);
  }
  notify_change(b, from, to, from + newlen);
  if (run_hooks) modify_end(b, from, from + newlen, oldlen);
  else { ++b->modiff; b->chars_modiff = b->modiff; b->modified = true; }
}

void replace_range_text(BufferObj* b, int64_t from, int64_t to, BufferObj* src, int64_t sbeg, int64_t send) {
  Value s = text_to_string(src, sbeg, send, true);
  replace_range_string(b, from, to, s, true, false);
}

void insert_into_buffer(Value dest, std::string_view text, bool multibyte) {
  Value saved = current_buffer_v;
  BufferObj* b;
  int64_t savept = -1;
  if (markerp(dest)) {
    MarkerObj* m = native_of<MarkerObj>(dest);
    if (!m->buf) error("Marker does not point anywhere");
    b = m->buf;
    savept = b->pt;
    b->pt = m->pos();
    Value s = make_string(text, multibyte);
    insert_text(b, text_for_buffer(b, s));
    m->set_pos(b->pt);
    b->pt = savept;
    return;
  }
  b = native_of<BufferObj>(dest);
  Value s = make_string(text, multibyte);
  insert_text(b, text_for_buffer(b, s));
  current_buffer_v = saved;
}

// ------------------------------------------------------------ buffer-local variables
struct Blv {
  Value default_value;
  bool local_if_set;
};

static Blv* blv_of(Symbol* s) { return static_cast<Blv*>(s->fwd); }
static std::vector<Blv*> all_blvs;

void mark_blv_roots(Tracer& t) {
  for (Blv* b : all_blvs) t.mark(b->default_value);
}

// A buffer has hundreds of locals and every variable read in it looks one
// up: an index (symbol -> cell) replaces the alist walk. It is rebuilt when
// `locals' has a new head (a push, a rebuild) or locals_gen moved (an
// in-place splice). Lisp can't mutate the alist itself: it is internal.
// A variable that is local somewhere is read through here every time it is
// read (major-mode, buffer-file-name, case-fold-search, every change hook at
// every edit): the last answers are kept by buffer and symbol, good while the
// buffer's locals are the same list at the same generation and nothing was
// collected since (a freed buffer's or cons's address may come back).
namespace {
struct BlvHit { BufferObj* b; Symbol* s; uint64_t gen, head, gc; Value cell; };
BlvHit blv_hits[512];
}
static Value local_cell(BufferObj* b, Symbol* s) {
  BlvHit& hit = blv_hits[((reinterpret_cast<uintptr_t>(b) >> 6) ^ (reinterpret_cast<uintptr_t>(s) >> 4) ^ (reinterpret_cast<uintptr_t>(s) >> 13)) & 511];
  if (hit.b == b && hit.s == s && hit.gen == b->locals_gen && hit.head == b->locals.bits && hit.gc == gc_count) [[likely]]
    return hit.cell;
  if (!(b->locals_head == b->locals) || b->locals_index_gen != b->locals_gen) {
    b->locals_index.clear();
    for (Value l = b->locals; consp(l); l = XCDR(l))
      if (consp(XCAR(l)) && symbolp(XCAR(XCAR(l))))
        b->locals_index.try_emplace(xsymbol(XCAR(XCAR(l))), XCAR(l));   // first entry wins, like the walk
    b->locals_head = b->locals;
    b->locals_index_gen = b->locals_gen;
  }
  auto it = b->locals_index.find(s);
  const Value cell = it == b->locals_index.end() ? Qnil : it->second;
  hit = {b, s, b->locals_gen, b->locals.bits, gc_count, cell};
  return cell;
}

Value blv_value(Symbol* s) {
  if (!nilp(current_buffer_v)) {
    // buffer.c: enable-multibyte-characters is a per-buffer slot, read only
    // (set-buffer-multibyte changes it).
    static Symbol* emc = xsymbol(intern("enable-multibyte-characters"));
    if (s == emc) return boolv(cur()->multibyte);
    Value cell = local_cell(cur(), s);
    if (!nilp(cell)) return XCDR(cell);
  }
  return blv_of(s)->default_value;
}
void blv_set(Symbol* s, Value v, bool bindflag) {
  if (!nilp(current_buffer_v)) {
    Value cell = local_cell(cur(), s);
    if (!nilp(cell)) { xcons(cell)->cdr = v; return; }
    extern bool let_shadows_buffer_binding(Symbol* s);
    if (blv_of(s)->local_if_set && !bindflag && !let_shadows_buffer_binding(s)) {
      cur()->locals = cons(cons(make_symbol_value(s), v), cur()->locals);
      return;
    }
  }
  blv_of(s)->default_value = v;
}
Value blv_default(Symbol* s) { return blv_of(s)->default_value; }
void blv_set_default(Symbol* s, Value v) { blv_of(s)->default_value = v; }
// Snapshot: a Localized symbol is (default, local-if-set); restoring makes
// a fresh Blv for it.
bool blv_dump_local_if_set(Symbol* s) { return blv_of(s)->local_if_set; }
void blv_restore(Symbol* s, Value dflt, bool local_if_set) {
  Blv* b = new Blv{dflt, local_if_set};
  all_blvs.push_back(b);
  s->redirect = Redirect::Localized;
  s->fwd = b;
}
bool blv_has_local_binding(Symbol* s) { return !nilp(current_buffer_v) && !nilp(local_cell(cur(), s)); }
bool blv_is_auto_local(Symbol* s) { return blv_of(s)->local_if_set; }
// eval.c SPECPDL_LET_LOCAL unwinding: restore the value in BUF, but only if
// BUF still has its own binding (Flocal_variable_p).
bool blv_set_in_buffer(Symbol* s, Value buf, Value v) {
  if (!pvecp(buf, PVec::Buffer)) return false;
  BufferObj* b = native_of<BufferObj>(buf);
  if (!b->live) return false;
  Value cell = local_cell(b, s);
  if (nilp(cell)) return false;
  xcons(cell)->cdr = v;
  return true;
}

static void make_localized(Value sym, bool local_if_set);
// Hook variables: buffer-local capable (add-hook LOCAL), not auto-local.
void make_hook_buffer_local(Value sym) { make_localized(sym, false); }
void make_variable_buffer_local(Value sym) { make_localized(sym, true); }

static void make_localized(Value sym, bool local_if_set) {
  Symbol* s = xsymbol(indirect_variable(sym));
  if (s->trap == Trap::NoWrite) xsignal1(Qsetting_constant, sym);
  if (s->redirect == Redirect::Localized) {
    if (local_if_set) blv_of(s)->local_if_set = true;
    return;
  }
  if (s->redirect == Redirect::Forwarded) return;   // C variables stay global here
  Blv* b = new Blv{s->val == Qunbound ? Qnil : s->val, local_if_set};
  if (s->val == Qunbound && !local_if_set) b->default_value = Qunbound;
  if (local_if_set && s->val == Qunbound) b->default_value = Qnil;
  all_blvs.push_back(b);
  s->redirect = Redirect::Localized;
  s->fwd = b;
}

// ------------------------------------------------------------ save forms
Value save_state(int which) {
  if (which == 2) return current_buffer_v;
  BufferObj* b = cur();
  if (which == 0) {
    // (BUFFER . POINT-MARKER)
    auto* m = new MarkerObj;
    m->attach(b, current_buffer_v, b->pt);
    return cons(current_buffer_v, marker_object(m));
  }
  // save-restriction: ((BUFFER BEGV-MARKER . ZV-MARKER) or BUFFER) . LABELS
  extern Value labeled_restrictions_save();
  Value labels = labeled_restrictions_save();
  if (b->begv == 1 && b->zv == b->z()) return cons(current_buffer_v, labels);
  auto mk = [&](int64_t pos, bool ins) {
    auto* m = new MarkerObj;
    m->insertion_type = ins;
    m->attach(b, current_buffer_v, pos);
    return marker_object(m);
  };
  GcRoot keep(labels);
  return cons(cons(current_buffer_v, cons(mk(b->begv, false), mk(b->zv, true))), labels);
}

void restore_state(int which, Value st) {
  if (which == 2) {
    if (bufferp(st) && native_of<BufferObj>(st)->live) current_buffer_v = st;
    return;
  }
  if (which == 0) {
    Value buf = XCAR(st);
    MarkerObj* m = native_of<MarkerObj>(XCDR(st));
    if (native_of<BufferObj>(buf)->live) {
      current_buffer_v = buf;
      BufferObj* b = cur();
      b->pt = std::clamp(m->pos(), b->begv, b->zv);
    }
    m->detach();
    return;
  }
  extern void labeled_restrictions_restore(Value);
  labeled_restrictions_restore(XCDR(st));
  st = XCAR(st);
  if (bufferp(st)) {
    BufferObj* b = native_of<BufferObj>(st);
    b->begv = 1;
    b->zv = b->z();
    return;
  }
  BufferObj* b = native_of<BufferObj>(XCAR(st));
  MarkerObj* m1 = native_of<MarkerObj>(XCAR(XCDR(st)));
  MarkerObj* m2 = native_of<MarkerObj>(XCDR(XCDR(st)));
  if (m1->buf && m2->buf) {
    b->begv = m1->pos();
    b->zv = m2->pos();
    b->pt = std::clamp(b->pt, b->begv, b->zv);
  }
  for (MarkerObj* m : {m1, m2}) m->detach();
}

// ------------------------------------------------------------ buffers
static Value find_buffer(Value name) {
  for (Value l = buffer_list; consp(l); l = XCDR(l))
    if (equal(native_of<BufferObj>(XCAR(l))->name, name)) return XCAR(l);
  return Qnil;
}

// The startup directory, abbreviated like startup.el's command-line does.
static Value initial_directory() {
  char buf[4096];
  std::string d = getcwd(buf, sizeof buf) ? std::string(buf) : "/";
  if (!d.ends_with('/')) d += '/';
  const char* home = std::getenv("HOME");
  if (home && *home && std::string_view(home) != "/") {
    std::string h = home;
    if (h.ends_with('/')) h.pop_back();
    if (d.starts_with(h) && (d.size() == h.size() || d[h.size()] == '/')) d = "~" + d.substr(h.size());
  }
  return make_string_auto(d);
}

// buffer.c per-buffer slots whose local flag index is -1: local in every
// buffer, untouched by kill-all-local-variables (except the mode slots it
// resets explicitly).  enable-multibyte-characters and buffer-undo-list
// are handled separately.
static const std::vector<Value>& always_local_slots() {
  static std::vector<Value> v = [] {
    std::vector<Value> r;
    for (const char* n : {"buffer-file-name", "buffer-read-only", "buffer-saved-size", "buffer-backed-up",
                          "buffer-auto-save-file-name", "major-mode", "local-minor-modes", "mode-name",
                          "mark-active", "buffer-file-format", "buffer-auto-save-file-format",
                          "point-before-scroll", "buffer-file-truename", "buffer-invisibility-spec",
                          "buffer-display-count", "buffer-display-time"})
      r.push_back(intern(n));
    return r;
  }();
  return v;
}
static Value default_value_of(Value sym) { return default_value(sym); }

static Value new_buffer(Value name) {
  extern void fixup_standard_case_table();
  fixup_standard_case_table();   // reset_buffer_local_variables
  auto* b = new BufferObj;
  b->name = name;
  Value v = make_native(PVec::Buffer, b);
  b->self = v;
  buffer_list = nconc_append(buffer_list, v);
  // Like Emacs: buffers whose names start with a space don't record undo.
  if (stringp(name) && xstring(name)->nbytes() > 0 && xstring(name)->data[0] == ' ')
    b->locals = cons(cons(Q<"buffer-undo-list">, Qt), b->locals);
  // buffer.c: a new buffer's directory is the current buffer's.
  Value dir = Qnil;
  if (!nilp(current_buffer_v))
    for (Value l = native_of<BufferObj>(current_buffer_v)->locals; consp(l); l = XCDR(l))
      if (XCAR(XCAR(l)) == Q<"default-directory">) { dir = XCDR(XCAR(l)); break; }
  b->locals = cons(cons(Q<"default-directory">, nilp(dir) ? initial_directory() : dir), b->locals);
  // buffer.c: these per-buffer slots are always local in every buffer.
  for (Value sym : always_local_slots()) {
    if (xsymbol(sym)->redirect != Redirect::Localized) continue;
    bool have = false;
    for (Value l = b->locals; consp(l); l = XCDR(l)) if (XCAR(XCAR(l)) == sym) { have = true; break; }
    if (have) continue;
    Value d = sym == Q<"mode-name"> ? make_string_auto("Fundamental") : default_value_of(sym);
    b->locals = nconc_append(b->locals, cons(sym, d == Qunbound ? Qnil : d));
    ++b->locals_gen;
  }
  return v;
}

static void run_buffer_list_update(BufferObj* b) {
  if (b->inhibit_hooks) return;
  Value h = find_symbol_value(Q<"buffer-list-update-hook">);
  if (nilp(h) || h == Qunbound) return;
  funcall_lisp(Q<"run-hooks">, {Q<"buffer-list-update-hook">});
}

Value nconc_append(Value list, Value x) {
  Value cell = cons(x, Qnil);
  if (nilp(list)) return cell;
  Value t = list;
  while (consp(XCDR(t))) t = XCDR(t);
  xcons(t)->cdr = cell;
  return list;
}

// Remove BUFFER's cell from buffer_list, returning it (or nil).
static Value unlink_buffer_cell(Value buffer) {
  Value prev = Qnil;
  for (Value l = buffer_list; consp(l); prev = l, l = XCDR(l)) {
    if (!(XCAR(l) == buffer)) continue;
    if (nilp(prev)) buffer_list = XCDR(l);
    else xcons(prev)->cdr = XCDR(l);
    xcons(l)->cdr = Qnil;
    return l;
  }
  return Qnil;
}

// buffer.c record_buffer: move BUFFER to the front of the buffer list
// (select-window, switch-to-buffer & co. without NORECORD).
void record_buffer(Value buffer) {
  if (!bufferp(buffer)) wrong_type(Q<"bufferp">, buffer);
  Value cell = unlink_buffer_cell(buffer);
  if (nilp(cell)) return;
  xcons(cell)->cdr = buffer_list;
  buffer_list = cell;
  run_buffer_list_update(native_of<BufferObj>(buffer));
}

static Value buffer_arg(Value b) {
  if (nilp(b)) return current_buffer_v;
  if (stringp(b)) {
    Value f = find_buffer(b);
    if (nilp(f)) error("No such buffer %s", std::string(xstring(b)->sv()).c_str());
    return f;
  }
  return as<BufferObj>(b);
}

static Value generate_name(Value base, Value ignore) {
  // buffer.c Fgenerate_new_buffer_name.
  if ((!nilp(ignore) && equal(base, ignore)) || nilp(find_buffer(base))) return base;
  std::string genbase(xstring(base)->sv());
  if (!genbase.empty() && genbase[0] == ' ') {
    // See bug#1229: internal buffers get a random suffix first.
    genbase += "-" + std::to_string(std::rand() % 1000000);
    Value g = make_string(genbase, xstring(base)->multibyte());
    if (nilp(find_buffer(g))) return g;
  }
  for (int i = 2;; ++i) {
    std::string n = genbase + "<" + std::to_string(i) + ">";
    Value s = make_string(n, xstring(base)->multibyte());
    if (!nilp(ignore) && equal(s, ignore)) return s;
    if (nilp(find_buffer(s))) return s;
  }
}

// `read' from a buffer: the reader works on UTF-8, so the buffer text is
// encoded once per text generation (and per BEGV/ZV) and each read parses
// from the byte offset of its start position.  Re-encoding the rest of the
// buffer on every read made reading a file form by form quadratic.
namespace {
struct ReadCache {
  uint64_t serial = 0;
  int64_t gen = -1, begv = 0, zv = 0;
  std::shared_ptr<const std::string> text;   // UTF-8 of [begv, zv)
  int64_t last_char = 0;                      // char offset (from BEGV) of the last read
  size_t last_byte = 0;                       // and its byte offset
} read_cache;
}  // namespace

Value read_from_buffer(Value stream) {
  BufferObj* b;
  int64_t start;
  MarkerObj* m = nullptr;
  if (markerp(stream)) {
    m = native_of<MarkerObj>(stream);
    b = m->buf;
    start = m->pos();
  } else {
    b = native_of<BufferObj>(buffer_arg(stream));
    start = b->pt;
  }
  BufferObj* tb = b->base ? b->base : b;
  ReadCache& c = read_cache;
  if (!c.text || c.serial != b->serial || c.gen != tb->text_gen || c.begv != b->begv || c.zv != b->zv) {
    auto t = std::make_shared<std::string>();
    for (int64_t i = b->begv; i < b->zv; ++i) append_char(*t, int64_t(b->text[size_t(i - 1)]));
    c.text = std::move(t);
    c.serial = b->serial;
    c.gen = tb->text_gen;
    c.begv = b->begv;
    c.zv = b->zv;
    c.last_char = 0;
    c.last_byte = 0;
  }
  // Keep this encoding alive even if a nested read replaces the cache.
  std::shared_ptr<const std::string> enc = c.text;
  // Byte offset of START (characters are counted from BEGV).
  size_t off = 0;
  {
    int64_t want = std::max<int64_t>(0, start - b->begv);
    const uint8_t* p = reinterpret_cast<const uint8_t*>(enc->data());
    int64_t ch = 0;
    if (c.last_char <= want) ch = c.last_char, off = c.last_byte;
    while (ch < want && off < enc->size()) {
      uint8_t u = p[off];
      off += u < 0x80 ? 1 : u < 0xE0 ? 2 : u < 0xF0 ? 3 : u < 0xF8 ? 4 : 5;
      ++ch;
    }
    if (off > enc->size()) off = enc->size();
    c.last_char = ch, c.last_byte = off;
  }
  std::string_view text = std::string_view(*enc).substr(off);
  Reader r(text, true);
  r.set_pos_base(start);
  auto advance = [&] {
    int64_t consumed = count_chars(reinterpret_cast<const uint8_t*>(text.data()), int64_t(std::min(r.pos(), text.size())));
    if (m) m->set_pos(start + consumed);
    else b->pt = start + consumed;
  };
  Value v;
  try {
    v = r.read_one();
  } catch (LispSignal& e) {
    // Like readchar on a buffer: point stays after what was consumed, and
    // invalid-read-syntax reports the LINE and COLUMN of that position.
    advance();
    if (e.sym == Qinvalid_read_syntax && consp(e.data) && nilp(XCDR(e.data))) {
      Value saved = current_buffer_value();
      extern void set_current_buffer_internal(Value);
      set_current_buffer_internal(b->self);
      int64_t pt = m ? m->pos() : b->pt;
      int64_t line = 1;
      for (int64_t i = b->begv; i < pt; ++i) if (b->text[size_t(i - 1)] == '\n') ++line;
      int64_t saved_pt = b->pt;
      b->pt = pt;
      Value col = funcall_lisp(Q<"current-column">, {});
      b->pt = saved_pt;
      set_current_buffer_internal(saved);
      xsignal(Qinvalid_read_syntax, list3(XCAR(e.data), make_fixnum(line), col));
    }
    // lread.c end_of_file_error: reading a buffer reports it (not a marker).
    if (e.sym == Qend_of_file && nilp(e.data) && !m) xsignal1(Qend_of_file, b->self);
    throw;
  }
  advance();
  return v;
}

EL_INIT_PRIO(init_buffers, 30) {
  staticpro(&current_buffer_v);
  staticpro(&buffer_list);
  // buffer.c syms_of_buffer symbol properties.
  put(Q<"kill-buffer-hook">, Q<"permanent-local">, Qt);
  put(Q<"vertical-scroll-bar">, Q<"choice">, list({Qnil, Qt, Q<"left">, Q<"right">}));
  put(Q<"fraction">, Q<"range">, cons(make_float(0.0), make_float(1.0)));
  put(Q<"overwrite-mode">, Q<"choice">, list({Qnil, Q<"overwrite-mode-textual">, Q<"overwrite-mode-binary">}));
  put(Q<"protected-field">, Qerror_conditions, list({Q<"protected-field">, Qerror}));
  put(Q<"protected-field">, Qerror_message, make_string_auto("Attempt to modify a protected field"));
  put(Q<"erase-buffer">, Q<"disabled">, Qt);
  current_buffer_v = new_buffer(make_string_auto("*scratch*"));
  new_buffer(make_string_auto(" *Minibuf-0*"));
  new_buffer(make_string_auto("*Messages*"));
  defvar_lisp("case-fold-search", Qt);
  make_localized(Q<"case-fold-search">, true);
  for (const char* v : {"buffer-file-name", "default-directory", "major-mode", "mode-name", "buffer-read-only",
                        "buffer-undo-list", "fill-column", "tab-width", "truncate-lines", "left-margin",
                        "buffer-file-truename", "buffer-saved-size", "mark-active", "local-abbrev-table",
                        "buffer-display-table", "indent-tabs-mode", "buffer-invisibility-spec",
                        "enable-multibyte-characters", "buffer-file-coding-system", "point-before-scroll",
                        "selective-display", "ctl-arrow", "word-wrap", "bidi-display-reordering",
                        "cursor-type", "line-spacing", "header-line-format", "mode-line-format",
                        "buffer-auto-save-file-name", "buffer-backed-up", "cache-long-scans",
                        "buffer-display-count", "buffer-display-time", "left-margin-width", "right-margin-width"}) {
    defvar_lisp(v, Qnil);
    make_localized(intern(v), true);
  }
  set_default(Q<"fill-column">, make_fixnum(70));
  set_default(Q<"tab-width">, make_fixnum(8));
  set_default(Q<"indent-tabs-mode">, Qt);
  set_default(Q<"major-mode">, Q<"fundamental-mode">);
  set_default(Q<"mode-name">, Qnil);
  set_default(Q<"enable-multibyte-characters">, Qt);
  set_default(Q<"ctl-arrow">, Qt);
  set_default(Q<"cursor-type">, Qt);
  set_default(Q<"buffer-invisibility-spec">, Qt);
  set_default(Q<"bidi-display-reordering">, Qt);
  // Defaults as GNU Emacs initializes them in buffer.c.
  set_default(Q<"left-margin">, make_fixnum(0));
  set_default(Q<"buffer-saved-size">, make_fixnum(0));
  set_default(Q<"buffer-display-count">, make_fixnum(0));
  set_default(Q<"left-margin-width">, make_fixnum(0));
  set_default(Q<"right-margin-width">, make_fixnum(0));
  set_default(Q<"cache-long-scans">, Qt);
  set_default(Q<"buffer-file-coding-system">, Q<"utf-8-unix">);
  for (const char* v : {"selective-display-ellipses", "cursor-in-non-selected-windows", "vertical-scroll-bar"}) {
    defvar_lisp(v, Qt);
    make_localized(intern(v), true);
  }
  for (const char* v : {"bidi-paragraph-direction", "fringes-outside-margins", "scroll-up-aggressively",
                        "scroll-down-aggressively", "left-fringe-width", "right-fringe-width",
                        "tab-line-format", "text-conversion-style", "buffer-file-format",
                        "auto-fill-function", "overwrite-mode", "abbrev-mode", "buffer-file-number",
                        "scroll-bar-width", "scroll-bar-height", "horizontal-scroll-bar",
                        "fringe-indicator-alist", "fringe-cursor-alist", "indicate-empty-lines",
                        "indicate-buffer-boundaries", "bidi-paragraph-start-re", "bidi-paragraph-separate-re",
                        "cursor-face-highlight-nonselected-window"}) {
    defvar_lisp(v, Qnil);
    make_localized(intern(v), true);
  }
  // More DEFVAR_PER_BUFFER variables (buffer.c, xdisp.c, syntax.c ...):
  // automatically buffer-local when set.
  for (auto [v, d] : std::initializer_list<std::pair<const char*, Value>>{
           {"line-prefix", Qnil}, {"wrap-prefix", Qnil}, {"display-line-numbers", Qnil},
           {"display-line-numbers-width", Qnil}, {"display-line-numbers-offset", make_fixnum(0)},
           {"display-line-numbers-widen", Qnil}, {"display-fill-column-indicator", Qnil},
           {"display-fill-column-indicator-column", Qt}, {"display-fill-column-indicator-character", Qnil},
           {"comment-end-can-be-escaped", Qnil}, {"deactivate-mark", Qnil},
           {"expose-hidden-buffer", Qnil}, {"fontification-functions", Qnil},
           {"make-window-start-visible", Qnil}, {"touch-screen-keyboard-function", Qnil},
           {"touch-screen-word-select-bounds", Qnil}, {"touch-screen-word-select-initial-word", Qnil},
           {"text-property-default-nonsticky", list({cons(Q<"composition">, Qt), cons(Q<"syntax-table">, Qt), cons(Q<"display">, Qt)})}}) {
    Value sym = intern(v);
    if (xsymbol(sym)->redirect == Redirect::Localized) continue;
    Value cur = find_symbol_value(sym);
    defvar_lisp(v, cur == Qunbound ? d : cur);
    make_localized(sym, true);
  }
  // Remaining always-local per-buffer slots (buffer.c DEFVAR_PER_BUFFER).
  for (auto [n, d] : std::initializer_list<std::pair<const char*, Value>>{
           {"buffer-backed-up", Qnil}, {"buffer-auto-save-file-name", Qnil}, {"local-minor-modes", Qnil},
           {"buffer-auto-save-file-format", Qt}, {"buffer-display-count", make_fixnum(0)},
           {"buffer-display-time", Qnil}}) {
    Value sym = intern(n);
    if (xsymbol(sym)->redirect != Redirect::Localized) {
      defvar_lisp(n, d);
      make_localized(sym, true);
      set_default(sym, d);
    }
  }
  for (Value l = buffer_list; consp(l); l = XCDR(l)) {
    BufferObj* b = native_of<BufferObj>(XCAR(l));
    for (Value sym : always_local_slots()) {
      bool have = false;
      for (Value m = b->locals; consp(m); m = XCDR(m)) if (XCAR(XCAR(m)) == sym) { have = true; break; }
      if (have) continue;
      Value d = sym == Q<"mode-name"> ? make_string_auto("Fundamental") : default_value_of(sym);
      b->locals = nconc_append(b->locals, cons(sym, d == Qunbound ? Qnil : d));
    ++b->locals_gen;
    }
  }

  DEFUN("current-buffer", () -> Value { return current_buffer_v; });
  DEFUN("set-buffer", (Value b) -> Value {
    Value buf = buffer_arg(b);
    if (!native_of<BufferObj>(buf)->live) error("Selecting deleted buffer");
    if (!(current_buffer_v == buf))
      for (elispp::BufferObserver* o : elispp::buffer_observers()) o->on_current_buffer(native_of<BufferObj>(buf));
    current_buffer_v = buf;
    return buf;
  });
  DEFUN("get-buffer", (Value name) -> Value { return bufferp(name) ? name : find_buffer(as<String>(name)); });
  DEFUN("get-buffer-create", (Value name, Opt<Value> inhibit) -> Value {
    if (bufferp(name)) return name;
    Value f = find_buffer(as<String>(name));
    if (!nilp(f)) return f;
    if (xstring(name)->size == 0) error("Empty string for buffer name is not allowed");
    Value v = new_buffer(name);
    GcRoot keep(v);
    native_of<BufferObj>(v)->inhibit_hooks = inhibit && !nilp(*inhibit);
    run_buffer_list_update(native_of<BufferObj>(v));
    return v;
  });
  DEFUN("buffer-base-buffer", (Opt<Value> b) -> Value {
    BufferObj* bo = native_of<BufferObj>(buffer_arg(b.value_or(Qnil)));
    return bo->base ? bo->basev : Qnil;
  });
  DEFUN("buffer-last-name", (Opt<Value> b) -> Value {
    return native_of<BufferObj>(buffer_arg(b.value_or(Qnil)))->last_name;
  });
  DEFUN("make-indirect-buffer", (Value base, Str name, Opt<Value> clone, Opt<Value> inhibit) -> Value {
    Value bv = buffer_arg(base);
    BufferObj* bb = native_of<BufferObj>(bv);
    if (!bb->live) error("Base buffer has been killed");
    if (xstring(name.value())->size == 0) error("Empty string for buffer name is not allowed");
    if (!nilp(find_buffer(name.value()))) error("Buffer name `%s' is in use", std::string(xstring(name.value())->sv()).c_str());
    if (bb->base) { bb = bb->base; bv = bb->self; }
    auto* b = new BufferObj(bb);
    b->name = name.value();
    Value v = make_native(PVec::Buffer, b);
    GcRoot keep(v);
    b->self = v;
    b->inhibit_hooks = inhibit && !nilp(*inhibit);
    b->multibyte = bb->multibyte;
    BufferObj* src = native_of<BufferObj>(buffer_arg(base));
    b->pt = src->pt; b->begv = src->begv; b->zv = src->zv;
    b->modiff = bb->modiff; b->chars_modiff = bb->chars_modiff; b->save_modiff = bb->save_modiff;
    bb->indirects.push_back(b);
    buffer_list = nconc_append(buffer_list, v);
    bool cl = clone && !nilp(*clone);
    if (cl) {
      b->locals = funcall_lisp(Q<"copy-alist">, {src->locals});
      ++b->locals_gen;
      b->syntax_table = src->syntax_table;
      b->case_table = src->case_table;
      b->category_table = src->category_table;
    } else {
      Value dir = Qnil;
      for (Value l = src->locals; consp(l); l = XCDR(l))
        if (XCAR(XCAR(l)) == Q<"default-directory">) { dir = XCDR(XCAR(l)); break; }
      if (!nilp(dir)) b->locals = list1(cons(Q<"default-directory">, dir));
    }
    run_buffer_list_update(b);
    if (cl) {
      // Copy overlays, and run clone-indirect-buffer-hook in the new buffer.
      for (Value ov : src->overlays) {
        OverlayObj* o = native_of<OverlayObj>(ov);
        auto* n = new OverlayObj;
        n->buf = b; n->bufv = v; n->start = o->start; n->end = o->end;
        n->plist = funcall_lisp(Q<"copy-sequence">, {o->plist});
        n->front_advance = o->front_advance; n->rear_advance = o->rear_advance;
        b->overlays.push_back(make_native(PVec::Overlay, n));
      }
      overlays_touched(b);
      b->overlay_hooks = src->overlay_hooks;
      Value saved = current_buffer_v;
      current_buffer_v = v;
      funcall_lisp(Q<"run-hooks">, {Q<"clone-indirect-buffer-hook">});
      if (native_of<BufferObj>(saved)->live) current_buffer_v = saved;
    }
    return v;
  });
  DEFUN("buffer-swap-text", (Value other) -> Value {
    BufferObj* a = cur();
    BufferObj* o = as<BufferObj>(other).ptr();
    if (!o->live) error("Cannot swap a dead buffer's text");
    if (a->base || o->base || !a->indirects.empty() || !o->indirects.empty())
      error("Cannot swap indirect buffers's text");
    std::swap(a->text, o->text);
    std::swap(a->props, o->props);
    std::swap(a->pt, o->pt); std::swap(a->begv, o->begv); std::swap(a->zv, o->zv);
    std::swap(a->multibyte, o->multibyte);
    std::swap(a->modiff, o->modiff); std::swap(a->chars_modiff, o->chars_modiff);
    std::swap(a->save_modiff, o->save_modiff); std::swap(a->modified, o->modified);
    a->markers.swap(o->markers);
    a->markers.each([&](MarkerObj* m) { m->buf = a; m->bufv = a->self; });
    o->markers.each([&](MarkerObj* m) { m->buf = o; m->bufv = o->self; });
    std::swap(a->overlays, o->overlays);
    overlays_touched(a);
    overlays_touched(o);
    std::swap(a->overlay_hooks, o->overlay_hooks);
    for (Value v : a->overlays) { native_of<OverlayObj>(v)->buf = a; native_of<OverlayObj>(v)->bufv = a->self; }
    for (Value v : o->overlays) { native_of<OverlayObj>(v)->buf = o; native_of<OverlayObj>(v)->bufv = o->self; }
    // buffer-undo-list, mark etc. are swapped too in Emacs.
    Value ua = Qunbound, uo = Qunbound;
    for (Value l = a->locals; consp(l); l = XCDR(l)) if (XCAR(XCAR(l)) == Q<"buffer-undo-list">) ua = XCAR(l);
    for (Value l = o->locals; consp(l); l = XCDR(l)) if (XCAR(XCAR(l)) == Q<"buffer-undo-list">) uo = XCAR(l);
    if (consp(ua) && consp(uo)) { Value t = XCDR(ua); xcons(ua)->cdr = XCDR(uo); xcons(uo)->cdr = t; }
    return Qnil;
  });
  DEFUN("generate-new-buffer-name", (Str base, Opt<Value> ignore) -> Value {
    return generate_name(base, ignore.value_or(Qnil));
  });
  DEFUN("buffer-name", (Opt<Value> b) -> Value {
    BufferObj* bo = native_of<BufferObj>(buffer_arg(b.value_or(Qnil)));
    return bo->live ? bo->name : Qnil;
  });
  DEFUN("rename-buffer", (Str name, Opt<Value> uniq) -> Value {
    if (xstring(name.value())->size == 0) error("Empty string is invalid as a buffer name");
    Value n = name.value(), requested = n;
    GcRoot keepr(requested);
    bool unique = uniq && !nilp(*uniq);
    Value f = find_buffer(n);
    if (!nilp(f)) {
      // UNIQUE t renames even when NEWNAME is the current name.
      if (!unique && f == current_buffer_v) return cur()->name;
      if (unique) n = funcall_lisp(Q<"generate-new-buffer-name">, {n, cur()->name});
      else error("Buffer name `%s' is in use", std::string(xstring(n)->sv()).c_str());
    }
    cur()->last_name = cur()->name;
    cur()->name = n;
    if (nilp(find_symbol_value(Q<"buffer-file-name">)) && !nilp(find_symbol_value(Q<"buffer-auto-save-file-name">)))
      funcall_lisp(Q<"rename-auto-save-file">, {});
    run_buffer_list_update(cur());
    // buffer.c calls uniquify directly.
    if (!nilp(xsymbol(Q<"uniquify--rename-buffer-advice">)->function))
      funcall_lisp(Q<"uniquify--rename-buffer-advice">, {requested, uniq.value_or(Qnil)});
    return cur()->name;
  });
  DEFUN("buffer-list", (Opt<Value> frame) -> Value {
    Value r = Qnil;
    for (Value l = buffer_list; consp(l); l = XCDR(l)) r = cons(XCAR(l), r);
    return nreverse_list(r);
  });
  DEFUN("buffer-live-p", (Value b) -> bool { return bufferp(b) && native_of<BufferObj>(b)->live; });
  DEFUN("kill-buffer", (Opt<Value> b) -> Value {
    Value buf = buffer_arg(b.value_or(Qnil));
    BufferObj* bo = native_of<BufferObj>(buf);
    if (!bo->live) return Qnil;
    extern bool buffer_current_in_thread(Value buffer, bool protected_only);
    extern void threads_buffer_killed(Value buffer);
    if (buffer_current_in_thread(buf, true)) return Qnil;
    GcRoot keepb(buf);
    if (!bo->inhibit_hooks) {
      Value saved = current_buffer_v;
      GcRoot keeps(saved);
      current_buffer_v = buf;
      Value ok = funcall_lisp(Q<"run-hook-with-args-until-failure">, {Q<"kill-buffer-query-functions">});
      if (native_of<BufferObj>(saved)->live) current_buffer_v = saved;
      if (nilp(ok)) return Qnil;
    }
    {
      Value saved = current_buffer_v;
      GcRoot keeps(saved);
      current_buffer_v = buf;
      auto restore = [&] { if (native_of<BufferObj>(saved)->live) current_buffer_v = saved; };
      auto var = [](const char* n) { Value v = find_symbol_value(intern(n)); return v == Qunbound ? Qnil : v; };
      bool modified = stringp(var("buffer-file-name")) && bo->modiff > bo->save_modiff;
      // Interactive kills of a modified file buffer ask first.
      if (modified && !nilp(funcall_lisp(Q<"called-interactively-p">, {Q<"interactive">}))) {
        if (nilp(funcall_lisp(intern("kill-buffer--possibly-save"), {buf}))) { restore(); return Qnil; }
        modified = bo->modiff > bo->save_modiff;
      }
      Value asfn = var("buffer-auto-save-file-name");
      if (modified && !nilp(var("kill-buffer-delete-auto-save-files")) && !nilp(var("delete-auto-save-files")) &&
          bo->save_modiff < bo->autosave_modiff && stringp(asfn) &&
          !nilp(funcall_lisp(Q<"file-exists-p">, {asfn})) &&
          nilp(funcall_lisp(Q<"string-equal">, {asfn, var("buffer-file-name")}))) {
        Value tem = funcall_lisp(Q<"yes-or-no-p">, {make_string_auto("Delete auto-save file? ")});
        if (!nilp(tem)) funcall_lisp(intern("delete-auto-save-file-if-necessary"), {});
      }
      if (!bo->live) { restore(); return Qt; }
      if (!bo->inhibit_hooks) funcall_lisp(Q<"run-hooks">, {Q<"kill-buffer-hook">});
      restore();
      if (!bo->live) return Qnil;
    }
    // Killing a base buffer kills its indirect buffers.
    while (!bo->indirects.empty()) {
      BufferObj* ib = bo->indirects.back();
      funcall_lisp(Q<"kill-buffer">, {ib->self});
      std::erase(bo->indirects, ib);
    }
    if (!bo->live) return Qnil;
    // Windows showing it get another buffer (window.el), before another
    // buffer becomes current.
    if (!nilp(funcall_lisp(Q<"fboundp">, {intern("replace-buffer-in-windows")})))
      funcall_lisp(intern("replace-buffer-in-windows"), {buf});
    if (!bo->live) return Qt;
    if (current_buffer_v == buf) {
      Value other = funcall_lisp(Q<"other-buffer">, {buf, Qnil, Qnil});
      if (!(other == buf) && pvecp(other, PVec::Buffer)) current_buffer_v = other;
    }
    if (buffer_current_in_thread(buf, true)) return Qnil;
    {
      // Unlock this buffer's file, if it is locked.
      extern void unlock_buffer_file(BufferObj* b, Value bv);
      unlock_buffer_file(bo, buf);
    }
    threads_buffer_killed(buf);
    {
      // replace_buffer_in_windows_safely: no window may keep showing it.
      Value wl = funcall_lisp(Q<"window-list-1">, {Qnil, Qt, Qt});
      GcRoot kw(wl);
      Value other = Qnil;
      GcRoot ko(other);
      for (Value l = wl; consp(l); l = XCDR(l))
        if (funcall_lisp(Q<"window-buffer">, {XCAR(l)}) == buf) {
          if (nilp(other)) other = funcall_lisp(Q<"other-buffer">, {buf, Qnil, Qnil});
          if (!(other == buf)) funcall_lisp(Q<"set-window-buffer">, {XCAR(l), other});
        }
    }
    bo->live = false;
    bo->ts_parser_list = Qnil;   // reset_buffer
    bo->ts_linecol_begv = bo->ts_linecol_point = bo->ts_linecol_zv = {};
    bo->last_name = bo->name;
    if (bo->base) std::erase(bo->base->indirects, bo);
    for (elispp::BufferObserver* o : elispp::buffer_observers()) o->on_buffer_killed(bo);
    Value out = Qnil;
    for (Value l = buffer_list; consp(l); l = XCDR(l)) if (!(XCAR(l) == buf)) out = cons(XCAR(l), out);
    buffer_list = nreverse_list(out);
    bo->markers.clear();
    overlays_detach_all(bo);
    if (current_buffer_v == buf) {
      if (nilp(buffer_list)) buffer_list = list1(new_buffer(make_string_auto("*scratch*")));
      current_buffer_v = XCAR(buffer_list);
    }
    // Its text, its variables and its keys go now (free_buffer_text,
    // reset_buffer_local_variables), not when the last thing that still names
    // it does: a timer, a closure or a history held a killed file's megabytes.
    if (!bo->base) {
      bo->text.release();
      bo->props = PropList{};
      ++bo->text_gen;
    }
    bo->pt = bo->begv = bo->zv = 1;
    bo->locals = Qnil;
    ++bo->locals_gen;
    bo->locals_index.clear();
    bo->keymap = bo->mark = Qnil;
    bo->ovx = {};
    run_buffer_list_update(bo);
    return Qt;
  });
  DEFUN("set-buffer-multibyte", (Value flag) -> Value {
    BufferObj* b = cur();
    bool to = !nilp(flag);
    if (b->base) error("Cannot do `set-buffer-multibyte' on an indirect buffer");
    if (b->multibyte == to) return flag;
    const std::u32string old = b->text.substr(0);
    std::vector<int64_t> map(old.size() + 1);
    std::u32string nt;
    if (!to) {
      for (size_t i = 0; i < old.size(); ++i) {
        map[i] = int64_t(nt.size());
        char32_t c = old[i];
        if (c < 0x80) nt.push_back(c);
        else if (char_byte8_p(c)) nt.push_back(char32_t(char_to_byte8(c)));
        else { uint8_t buf[5]; int n = char_string(c, buf); for (int k = 0; k < n; ++k) nt.push_back(buf[k]); }
      }
      map[old.size()] = int64_t(nt.size());
    } else {
      std::string bytes;
      bytes.reserve(old.size());
      for (char32_t c : old) bytes.push_back(char(c & 0xFF));
      bool na;
      std::string mb = bytes_to_multibyte(bytes, &na);
      // Walk the multibyte result in parallel with the original bytes.
      size_t bi = 0;
      const uint8_t* p = reinterpret_cast<const uint8_t*>(mb.data());
      size_t mi = 0;
      while (mi < mb.size()) {
        int len;
        int64_t c = string_char(p + mi, &len);
        if (char_bytes(c) != len) {
          // Overlong form: each byte is a raw byte.
          for (int k = 0; k < len && bi < old.size(); ++k) {
            map[bi++] = int64_t(nt.size());
            nt.push_back(char32_t(p[mi + size_t(k)] < 0x80 ? p[mi + size_t(k)] : byte8_to_char(p[mi + size_t(k)])));
          }
          mi += size_t(len);
          continue;
        }
        mi += size_t(len);
        int nb = char_byte8_p(c) ? 1 : char_bytes(c);
        for (int k = 0; k < nb && bi < old.size(); ++k) map[bi++] = int64_t(nt.size()) + (k > 0 ? 1 : 0);
        nt.push_back(char32_t(c));
      }
      while (bi <= old.size()) map[bi++] = int64_t(nt.size());
    }
    auto m1 = [&](int64_t p) { return map[size_t(std::clamp<int64_t>(p - 1, 0, int64_t(old.size())))] + 1; };
    b->markers.move(m1);
    b->pt = m1(b->pt); b->begv = m1(b->begv); b->zv = m1(b->zv);
    for (Value v : b->overlays) {
      OverlayObj* o = native_of<OverlayObj>(v);
      o->start = m1(o->start); o->end = m1(o->end);
    }
    overlays_touched(b);
    for (PropRun& r : b->props.runs) { r.start = map[size_t(r.start)]; r.end = map[size_t(r.end)]; }
    erase_if(b->props.runs, [](const PropRun& r) { return r.start >= r.end; });
    b->text = std::move(nt);
    treesit_text_changed(b);
    b->multibyte = to;
    Value ul = find_symbol_value(Q<"buffer-undo-list">);
    if (!(ul == Qt))
      funcall_lisp(Q<"set">, {Q<"buffer-undo-list">,
                              cons(list3(Q<"apply">, Q<"set-buffer-multibyte">, to ? Qnil : Qt), ul)});
    return flag;
  });
  // buffer.c: move BUFFER to the end of the buffer list.
  DEFUN("bury-buffer-internal", (Value b) -> Value {
    if (!bufferp(b)) wrong_type(Q<"bufferp">, b);
    Value cell = unlink_buffer_cell(b);
    if (nilp(cell)) return Qnil;
    if (nilp(buffer_list)) buffer_list = cell;
    else {
      Value t = buffer_list;
      while (consp(XCDR(t))) t = XCDR(t);
      xcons(t)->cdr = cell;
    }
    run_buffer_list_update(native_of<BufferObj>(b));
    return Qnil;
  });

  // text
  DEFUN("point", () -> int64_t { return cur()->pt; });
  DEFUN("point-min", () -> int64_t { return cur()->begv; });
  DEFUN("point-max", () -> int64_t { return cur()->zv; });
  DEFUN("buffer-size", (Opt<Value> b) -> int64_t { return int64_t(native_of<BufferObj>(buffer_arg(b.value_or(Qnil)))->text.size()); });
  DEFUN("goto-char", (Value p) -> Value {
    BufferObj* b = cur();
    b->pt = std::clamp(pos_arg(p), b->begv, b->zv);
    return p;
  });
  DEFUN("char-after", (Opt<Value> p) -> Value {
    BufferObj* b = cur();
    int64_t pos = p ? pos_arg(*p) : b->pt;
    if (pos < b->begv || pos >= b->zv) return Qnil;
    return make_fixnum(int64_t(b->text[size_t(pos - 1)]));
  });
  DEFUN("char-before", (Opt<Value> p) -> Value {
    BufferObj* b = cur();
    int64_t pos = p ? pos_arg(*p) : b->pt;
    if (pos <= b->begv || pos > b->zv) return Qnil;
    return make_fixnum(int64_t(b->text[size_t(pos - 2)]));
  });
  DEFUN("following-char", () -> int64_t { BufferObj* b = cur(); return b->pt < b->zv ? int64_t(b->text[size_t(b->pt - 1)]) : 0; });
  DEFUN("preceding-char", () -> int64_t { BufferObj* b = cur(); return b->pt > b->begv ? int64_t(b->text[size_t(b->pt - 2)]) : 0; });
  DEFUN("bobp", () -> bool { return cur()->pt == cur()->begv; });
  DEFUN("eobp", () -> bool { return cur()->pt == cur()->zv; });
  DEFUN("bolp", () -> bool { BufferObj* b = cur(); return b->pt == b->begv || b->text[size_t(b->pt - 2)] == U'\n'; });
  DEFUN("eolp", () -> bool { BufferObj* b = cur(); return b->pt == b->zv || b->text[size_t(b->pt - 1)] == U'\n'; });
  DEFUN("insert", (Rest r) -> Value {
    for (Value x : r) {
      if (stringp(x)) insert_string(cur(), x, false, false);
      else insert_chars(cur(), {as<Character>(x).get()});
    }
    return Qnil;
  });
  DEFUN("insert-before-markers", (Rest r) -> Value {
    for (Value x : r) {
      if (stringp(x)) insert_string(cur(), x, true, false);
      else insert_chars(cur(), {as<Character>(x).get()}, true);
    }
    return Qnil;
  });
  DEFUN("insert-and-inherit", (Rest r) -> Value {
    for (Value x : r) {
      if (stringp(x)) insert_string(cur(), x, false, true);
      else insert_chars(cur(), {as<Character>(x).get()}, false, true);
    }
    return Qnil;
  });
  DEFUN("insert-before-markers-and-inherit", (Rest r) -> Value {
    for (Value x : r) {
      if (stringp(x)) insert_string(cur(), x, true, true);
      else insert_chars(cur(), {as<Character>(x).get()}, true, true);
    }
    return Qnil;
  });
  DEFUN("insert-char", (Char c, Opt<Value> count, Opt<Value> inherit) -> Value {
    int64_t n = count ? as<Fixnum>(*count).get() : 1;
    if (n > 0) insert_chars(cur(), std::vector<int64_t>(size_t(n), c.get()), false, bool(inherit));
    return Qnil;
  });
  DEFUN("insert-buffer-substring", (Value buf, Opt<Value> start, Opt<Value> end) -> Value {
    BufferObj* src = native_of<BufferObj>(buffer_arg(buf));
    if (!src->live) error("Selecting deleted buffer");
    int64_t a = start ? pos_arg(*start) : src->begv, e = end ? pos_arg(*end) : src->zv;
    if (a > e) std::swap(a, e);
    insert_string(cur(), text_to_string(src, a, e, true), false, false);
    return Qnil;
  });
  DEFUN("buffer-string", () -> Value { return text_to_string(cur(), cur()->begv, cur()->zv, true); });
  DEFUN("buffer-substring", (Value a, Value b) -> Value {
    int64_t x = check_pos(pos_arg(a), a), y = check_pos(pos_arg(b), b);
    if (x > y) std::swap(x, y);
    return text_to_string(cur(), x, y, true);
  });
  DEFUN("buffer-substring-no-properties", (Value a, Value b) -> Value {
    int64_t x = check_pos(pos_arg(a), a), y = check_pos(pos_arg(b), b);
    if (x > y) std::swap(x, y);
    return text_to_string(cur(), x, y);
  });
  DEFUN("delete-region", (Value a, Value b) -> Value {
    int64_t x = check_pos(pos_arg(a), a), y = check_pos(pos_arg(b), b);
    delete_range(cur(), x, y);
    return Qnil;
  });
  DEFUN("delete-and-extract-region", (Value a, Value b) -> Value {
    int64_t x = check_pos(pos_arg(a), a), y = check_pos(pos_arg(b), b);
    if (x > y) std::swap(x, y);
    Value s = text_to_string(cur(), x, y, true);
    delete_range(cur(), x, y);
    return s;
  });
  DEFUN("erase-buffer", () -> Value {
    BufferObj* b = cur();
    b->begv = 1;
    b->zv = b->z();
    delete_range(b, 1, b->z());
    return Qnil;
  });
  DEFUN("buffer-narrowed-p", () -> bool { return cur()->begv != 1 || cur()->zv != cur()->z(); });
  DEFUN("forward-char", (Opt<Value> n) -> Value {
    BufferObj* b = cur();
    int64_t k = n ? as<Fixnum>(*n).get() : 1, np = b->pt + k;
    if (np > b->zv) { b->pt = b->zv; xsignal0(Q<"end-of-buffer">); }
    if (np < b->begv) { b->pt = b->begv; xsignal0(Q<"beginning-of-buffer">); }
    b->pt = np;
    return Qnil;
  });
  DEFUN("backward-char", (Opt<Value> n) -> Value {
    BufferObj* b = cur();
    int64_t k = n ? as<Fixnum>(*n).get() : 1, np = b->pt - k;
    if (np > b->zv) { b->pt = b->zv; xsignal0(Q<"end-of-buffer">); }
    if (np < b->begv) { b->pt = b->begv; xsignal0(Q<"beginning-of-buffer">); }
    b->pt = np;
    return Qnil;
  });
  DEFUN("forward-line", (Opt<Value> n) -> Value {
    // cmds.c: find COUNT newlines forward (or 1-COUNT backward); a partial
    // last line counts as a line moved over.
    BufferObj* b = cur();
    int64_t count;
    Value excess = make_fixnum(0);
    if (!n) count = 1;
    else if (fixnump(*n)) count = xfixnum(*n);
    else {
      if (!integerp(*n)) wrong_type(Qintegerp, *n);
      // A bignum: count as far as the buffer allows; the rest is shortage.
      bool neg = funcall_lisp(Q<"<">, {*n, make_fixnum(0)}) != Qnil;
      count = neg ? MOST_NEGATIVE_FIXNUM : MOST_POSITIVE_FIXNUM;
      excess = funcall_lisp(Q<"-">, {*n, make_fixnum(count)});
    }
    int64_t opoint = b->pt, p = b->pt, shortage;
    if (count <= 0) {
      int64_t need = 1 - count;
      while (need > 0 && p > b->begv) {
        const int64_t nl = prev_newline(b, p, b->begv);
        if (nl < b->begv) break;
        p = nl + 1;
        if (--need == 0) break;
        p = nl;
      }
      if (need > 0) p = b->begv;
      shortage = need;
    } else {
      int64_t need = count;
      while (need > 0 && p < b->zv) {
        p = next_newline(b, p, b->zv);
        if (p < b->zv) --need, ++p;
      }
      shortage = need;
    }
    b->pt = p;
    if (shortage > 0 && (count <= 0 || (b->zv > b->begv && p != opoint && b->text[size_t(p - 2)] != U'\n'))) --shortage;
    Value r = make_integer(count <= 0 ? -shortage : shortage);
    if (!(excess == make_fixnum(0))) r = funcall_lisp(Q<"+">, {r, excess});
    return r;
  });

  // markers
  DEFUN("markerp", (Value m) -> bool { return markerp(m); });
  DEFUN("make-marker", () -> Value { return marker_object(new MarkerObj); });
  // Each buffer owns one mark marker; it points nowhere until the mark is set.
  DEFUN("mark-marker", () -> Value {
    if (nilp(cur()->mark)) cur()->mark = marker_object(new MarkerObj);
    return cur()->mark;
  });
  DEFUN("point-marker", () -> Value {
    auto* m = new MarkerObj;
    m->attach(cur(), current_buffer_v, cur()->pt);
    return marker_object(m);
  });
  DEFUN("point-min-marker", () -> Value {
    auto* m = new MarkerObj;
    m->attach(cur(), current_buffer_v, cur()->begv);
    return marker_object(m);
  });
  DEFUN("point-max-marker", () -> Value {
    auto* m = new MarkerObj;
    m->attach(cur(), current_buffer_v, cur()->zv);
    return marker_object(m);
  });
  DEFUN("set-marker", (Ref<MarkerObj> m, Value pos, Opt<Value> buf) -> Value {
    if (nilp(pos)) {
      m->detach();
      return m;
    }
    Value bv = buffer_arg(buf.value_or(Qnil));
    BufferObj* b = native_of<BufferObj>(bv);
    if (!b->live) {   // in a killed buffer there is no place
      m->detach();
      return m;
    }
    // (moved within its buffer, as markers mostly are, it keeps its place in the list)
    m->attach(b, bv, std::clamp<int64_t>(pos_arg(pos), 1, b->z()));
    return m;
  });
  DEFALIAS("move-marker", "set-marker");
  DEFUN("marker-position", (Ref<MarkerObj> m) -> Value { return m->buf ? make_fixnum(m->pos()) : Qnil; });
  DEFUN("marker-last-position", (Ref<MarkerObj> m) -> int64_t { return m->pos(); });
  DEFUN("marker-buffer", (Ref<MarkerObj> m) -> Value { return m->buf ? m->bufv : Qnil; });
  DEFUN("marker-insertion-type", (Ref<MarkerObj> m) -> bool { return m->insertion_type; });
  DEFUN("set-marker-insertion-type", (Ref<MarkerObj> m, Value t) -> Value { m->insertion_type = !nilp(t); return t; });
  DEFUN("copy-marker", (Opt<Value> src, Opt<Value> type) -> Value {
    auto* m = new MarkerObj;
    Value mv = marker_object(m);
    m->insertion_type = bool(type);
    if (!src) return mv;
    BufferObj* b = cur();
    Value bv = current_buffer_v;
    int64_t pos;
    if (markerp(*src)) {
      MarkerObj* s = native_of<MarkerObj>(*src);
      if (!s->buf) return mv;
      b = s->buf; bv = s->bufv; pos = s->pos();
    } else pos = std::clamp<int64_t>(as<Fixnum>(*src).get(), 1, b->z());
    m->attach(b, bv, pos);
    return mv;
  });

  // buffer-local variables
  DEFUN("make-variable-buffer-local", (Sym s) -> Value { make_localized(s, true); return s; });
  DEFUN("make-local-variable", (Sym s) -> Value {
    Value sym = indirect_variable(s);
    make_localized(sym, false);
    Symbol* ss = xsymbol(sym);
    if (ss->redirect != Redirect::Localized) return s;
    if (nilp(local_cell(cur(), ss))) {
      Value d = blv_of(ss)->default_value;
      cur()->locals = cons(cons(sym, d), cur()->locals);
    }
    return s;
  });
  DEFUN("kill-local-variable", (Sym s) -> Value {
    Value sym = indirect_variable(s);
    // buffer.c: watchers see (SYM nil makunbound BUFFER) for a local binding.
    if (xsymbol(sym)->redirect == Redirect::Localized && !nilp(local_cell(cur(), xsymbol(sym))) &&
        xsymbol(sym)->trap == Trap::Notify) {
      Value w = get(sym, intern("watchers"));
      GcRoot kw(w);
      for (Value l = w; consp(l); l = XCDR(l)) funcall_lisp(XCAR(l), {sym, Qnil, intern("makunbound"), current_buffer_v});
    }
    Value out = Qnil;
    for (Value l = cur()->locals; consp(l); l = XCDR(l)) if (!(XCAR(XCAR(l)) == sym)) out = cons(XCAR(l), out);
    cur()->locals = nreverse_list(out);
    ++cur()->locals_gen;
    return s;
  });
  // buffer.c Fkill_all_local_variables / reset_buffer_local_variables.
  DEFUN("kill-all-local-variables", (Opt<Value> all) -> Value {
    funcall_lisp(Q<"run-hooks">, {Q<"change-major-mode-hook">});
    Value kp = all.value_or(Qnil);
    // permanent_too: 0 keep permanent locals, 1 kill all without watchers,
    // 2 kill all and notify watchers.
    int permanent_too = nilp(kp) ? 0 : (kp == Q<"permanent-local"> || kp == Q<"reset">) ? 1 : 2;
    BufferObj* b = cur();
    if (kp == Q<"reset">) funcall_lisp(Q<"set-buffer-modified-p">, {Qnil});
    // The major mode and everything that depends on it.
    b->keymap = Qnil;
    extern void fixup_standard_case_table();
    fixup_standard_case_table();
    b->case_table = Qnil;
    auto is_slot = [](Value sym) {
      return sym == Q<"major-mode"> || sym == Q<"mode-name"> || sym == Q<"buffer-invisibility-spec">;
    };
    Value out = Qnil;
    if (permanent_too != 1) {
      for (Value l = b->locals; consp(l); l = XCDR(l)) {
        Value sym = XCAR(XCAR(l));
        if (!symbolp(sym) || xsymbol(sym)->trap != Trap::Notify) continue;
        Value w = get(sym, intern("watchers"));
        GcRoot kw(w);
        for (Value m = w; consp(m); m = XCDR(m)) funcall_lisp(XCAR(m), {sym, Qnil, intern("makunbound"), current_buffer_v});
      }
    }
    for (Value l = b->locals; consp(l); l = XCDR(l)) {
      Value sym = XCAR(XCAR(l));
      if (is_slot(sym)) continue;
      if (std::find(always_local_slots().begin(), always_local_slots().end(), sym) != always_local_slots().end()) {
        out = cons(XCAR(l), out);
        continue;
      }
      Value prop = permanent_too ? Qnil : get(sym, Q<"permanent-local">);
      if (nilp(prop)) continue;
      if (prop == Q<"permanent-local-hook">) {
        // A partially permanent hook: keep t and the functions that have a
        // `permanent-local-hook' property.
        Value list = XCDR(XCAR(l)), kept = Qnil;
        if (!consp(list)) kept = list;
        else {
          for (; consp(list); list = XCDR(list)) {
            Value e = XCAR(list);
            if (e == Qt || (symbolp(e) && !nilp(get(e, Q<"permanent-local-hook">)))) kept = cons(e, kept);
          }
          kept = nreverse_list(kept);
        }
        out = cons(cons(sym, kept), out);
        continue;
      }
      out = cons(XCAR(l), out);
    }
    out = cons(cons(Q<"buffer-invisibility-spec">, Qt), out);
    out = cons(cons(Q<"mode-name">, make_string_auto("Fundamental")), out);
    out = cons(cons(Q<"major-mode">, Q<"fundamental-mode">), out);
    b->locals = nreverse_list(out);
    ++b->locals_gen;
    return Qnil;
  });
  DEFUN("local-variable-p", (Sym s, Opt<Value> buf) -> bool {
    Value sym = indirect_variable(s);
    if (xsymbol(sym)->redirect != Redirect::Localized) return false;
    return !nilp(local_cell(native_of<BufferObj>(buffer_arg(buf.value_or(Qnil))), xsymbol(sym)));
  });
  DEFUN("local-variable-if-set-p", (Sym s, Opt<Value> buf) -> bool {
    Value sym = indirect_variable(s);
    Symbol* ss = xsymbol(sym);
    if (ss->redirect != Redirect::Localized) return false;
    return blv_of(ss)->local_if_set || !nilp(local_cell(native_of<BufferObj>(buffer_arg(buf.value_or(Qnil))), ss));
  });
  DEFUN("buffer-local-value", (Sym s, Value buf) -> Value {
    Value sym = indirect_variable(s);
    Symbol* ss = xsymbol(sym);
    if (ss->redirect == Redirect::Localized) {
      if (sym == Q<"enable-multibyte-characters">) return boolv(native_of<BufferObj>(buffer_arg(buf))->multibyte);
      Value cell = local_cell(native_of<BufferObj>(buffer_arg(buf)), ss);
      Value v = nilp(cell) ? blv_of(ss)->default_value : XCDR(cell);
      if (v == Qunbound) xsignal1(Qvoid_variable, s);
      return v;
    }
    return symbol_value(sym);
  });
  DEFUN("buffer-local-variables", (Opt<Value> buf) -> Value {
    BufferObj* b = native_of<BufferObj>(buffer_arg(buf.value_or(Qnil)));
    Value r = Qnil;
    for (Value l = b->locals; consp(l); l = XCDR(l)) r = cons(cons(XCAR(XCAR(l)), XCDR(XCAR(l))), r);
    // enable-multibyte-characters is a per-buffer slot kept in the buffer.
    if (nilp(funcall_lisp(Q<"assq">, {Q<"enable-multibyte-characters">, r})))
      r = cons(cons(Q<"enable-multibyte-characters">, b->multibyte ? Qt : Qnil), r);
    return nreverse_list(r);
  });
  DEFUN("buffer-local-boundp", (Sym s, Value buf) -> bool {
    Value sym = indirect_variable(s);
    Symbol* ss = xsymbol(sym);
    if (ss->redirect == Redirect::Localized) {
      Value cell = local_cell(native_of<BufferObj>(buffer_arg(buf)), ss);
      return !((nilp(cell) ? blv_of(ss)->default_value : XCDR(cell)) == Qunbound);
    }
    return !(find_symbol_value(sym) == Qunbound);
  });
}

}  // namespace el
