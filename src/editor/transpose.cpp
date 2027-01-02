// editor/transpose.cpp — transpose-regions (editfns.c Ftranspose_regions).
#include <optional>
#include <algorithm>
#include "editor/buffer.hpp"
#include "editor/insdel.hpp"
#include "elispp/elispp.hpp"
#include "libs/treesit.hpp"
#include "prims/defun.hpp"
#include "prims/strings.hpp"

namespace el {


static Value region_text(BufferObj* b, int64_t from, int64_t to) {
  std::vector<int64_t> cs;
  for (int64_t i = from; i < to; ++i) cs.push_back(int64_t(b->text[size_t(i - 1)]));
  Value s = chars_to_string(cs);
  const NoGc still;
  if (!b->props.empty()) set_string_props(s, b->props.slice(from - 1, to - 1));
  return s;
}

// record_change: a deletion followed by an insertion of the same length.
static void record_change(BufferObj* b, int64_t beg, int64_t len) {
  if (len <= 0) return;
  Value t = region_text(b, beg, beg + len);
  GcRoot keep(t);
  record_delete(b, beg, t);
  record_insert(b, beg, len);
}

static void validate(BufferObj* b, Value& a, Value& e, int64_t& s, int64_t& en) {
  s = position_arg(a); en = position_arg(e);
  if (s > en) std::swap(s, en);
  if (s < b->begv || en > b->zv) args_out_of_range(a, e);
}

EL_INIT(init_transpose) {
  DEFUN("transpose-regions", (Value sr1, Value er1, Value sr2, Value er2, Opt<Value> leave_markers) -> Value {
    BufferObj* b = current_buffer();
    int64_t start1, end1, start2, end2;
    validate(b, sr1, er1, start1, end1);
    validate(b, sr2, er2, start2, end2);
    if (start2 < end1) { std::swap(start1, start2); std::swap(end1, end2); }
    int64_t len1 = end1 - start1, len2 = end2 - start2;
    if (start2 < end1) error("Transposed regions overlap");
    if ((start1 == end1 || start2 == end2) && end1 == start2) return Qnil;
    int64_t len_mid = start2 - end1;

    modify_begin(b, start1, end2);
    std::optional<NoGc> still(std::in_place);   // (P1, P2 and PM hold what is on its way)
    PropList p1 = b->props.slice(start1 - 1, end1 - 1);
    PropList p2 = b->props.slice(start2 - 1, end2 - 1);
    PropList pm;
    int64_t tlen = int64_t(b->text.size());
    if (len1 == len2) {
      if (end1 == start2) record_change(b, start1, end2 - start1);
      else { record_change(b, start1, len1); record_change(b, start2, len2); }
      if (!b->props.empty()) {
        b->props.modify(tlen, start1 - 1, end1 - 1, Qnil, 1);
        b->props.modify(tlen, start2 - 1, end2 - 1, Qnil, 1);
      }
    } else {
      record_change(b, start1, end2 - start1);
      pm = b->props.slice(end1 - 1, start2 - 1);
      if (!b->props.empty()) b->props.modify(tlen, start1 - 1, end2 - 1, Qnil, 1);
    }

    std::u32string r1 = b->text.substr(size_t(start1 - 1), size_t(len1));
    std::u32string r2 = b->text.substr(size_t(start2 - 1), size_t(len2));
    std::u32string mid = b->text.substr(size_t(end1 - 1), size_t(len_mid));
    TsEdit tse = treesit_pre_change(b, start1, end2);
    b->text.replace(size_t(start1 - 1), size_t(end2 - start1), r2 + mid + r1);
    treesit_text_changed(b);
    treesit_post_change(b, tse, end2);

    if (!b->props.empty() || !p1.empty() || !p2.empty() || !pm.empty()) {
      if (len1 != len2 && !pm.empty()) b->props.graft(tlen, pm, start1 - 1 + len2);
      if (!p1.empty()) b->props.graft(tlen, p1, end2 - 1 - len1);
      if (!p2.empty()) b->props.graft(tlen, p2, start1 - 1);
    }
    still.reset();

    if (!leave_markers || nilp(*leave_markers)) {
      int64_t amt1 = len2 + len_mid, amt2 = len1 + len_mid, diff = len2 - len1;
      b->markers.move([&](int64_t p) {
        return p < start1 || p >= end2 ? p : p < end1 ? p + amt1 : p < start2 ? p + diff : p - amt2;
      });
    }
    if (b->watched)
      for (elispp::BufferObserver* o : elispp::buffer_observers()) o->on_change({b, start1, end2, end2});
    modify_end(b, start1, end2, end2 - start1);
    return Qnil;
  });
}

}  // namespace el
