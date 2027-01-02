// editor/batch.cpp — many changes of one buffer, made as one.
//
// A replacement of a hundred thousand matches, and the undo of it, is that
// many changes one after another, and each goes through the whole protocol: the
// gap moved, the runs of text properties split, every marker looked at, every
// parser told. Here they are written down first (`Changes'), as what becomes of
// which stretch of the text as it was, and then made in one pass over it. What
// listens is told once, of the stretch they are all in. The undo list gets one
// deletion and one insertion for each stretch, which put back the text, its
// properties and its markers as the entries of each change by itself would.
#include <algorithm>
#include <cstring>
#include <memory>
#include <string>
#include <vector>
#include "editor/batch.hpp"
#include "editor/buffer.hpp"
#include "editor/insdel.hpp"
#include "editor/regex.hpp"
#include "editor/textprop.hpp"
#include "libs/treesit.hpp"
#include "prims/defun.hpp"
#include "prims/strings.hpp"

namespace el {

Value copy_list_shallow(Value l);

// ------------------------------------------------------------ writing them down
void Changes::came(int64_t at, int64_t n) {
  for (size_t i = pins_.size(); i-- > 0 && last(pins_[i]); ++work_)
    if (Pin& p = pins_[i]; p.off > at || (p.off == at && p.moves)) p.off += n;
}
void Changes::went(int64_t from, int64_t to) {
  for (size_t i = pins_.size(); i-- > 0 && last(pins_[i]); ++work_)
    if (Pin& p = pins_[i]; p.off > from) p.off = p.off >= to ? p.off - (to - from) : from;
}
void Changes::look() {
  looked_ = true;
  b_->markers.each([&](MarkerObj* m) { there_.push_back({m, nullptr, false, m->insertion_type, 0, m->pos(), 0}); });
  for (Value v : b_->overlays) {
    OverlayObj* o = native_of<OverlayObj>(v);
    there_.push_back({nullptr, o, false, o->front_advance, 0, o->start, 0});
    there_.push_back({nullptr, o, true, o->rear_advance, 0, o->end, 0});
  }
  std::sort(there_.begin(), there_.end(), [](const Pin& x, const Pin& y) { return x.was < y.was; });
}
void Changes::reach(int64_t from, int64_t to, int64_t off) {
  if (!looked_) look();
  auto p = std::lower_bound(there_.begin(), there_.end(), from, [](const Pin& x, int64_t v) { return x.was < v; });
  for (; p != there_.end() && p->was <= to; ++p) {
    pins_.push_back(*p);
    pins_.back().change = all_.size() - 1;
    pins_.back().off = off;
  }
}

Changes::One& Changes::begin(int64_t at, int64_t gone) {
  if (!all_.empty()) shift_ = down_ ? 0 : shift_ + added(all_.back());
  all_.push_back({at, gone, pool_.size(), pool_.size(), spans_.size(), spans_.size()});
  return all_.back();
}

Value Changes::held(Value plist) {
  held_.v = cons(copy_list_shallow(plist), held_.v);
  return XCAR(held_.v);
}

// The characters of S, as the buffer has them, into the pool at AT; its properties with them.
int64_t Changes::put(One& c, size_t at, Value s) {
  const String* st = xstring(s);
  const auto n = size_t(st->size);
  c.mixed |= c.in;
  c.in = true;
  if (size_t(st->size_byte) == n && (st->multibyte() || !b_->multibyte)) {
    const size_t behind = pool_.size() - at;
    pool_.resize(pool_.size() + n);
    char32_t* o = pool_.data() + at;
    if (behind) std::memmove(o + n, o, behind * sizeof(char32_t));
    for (size_t i = 0; i < n; ++i) o[i] = st->data[i];
  } else {
    pool_.insert(at, text_for_buffer(b_, s));
  }
  c.to += n;
  for (size_t i = c.span, e = c.span_to; i < e; ++i) {
    Span& p = spans_[i];
    if (p.from >= at) p.from += n, p.to += n;
    else if (p.to > at) {   // it goes into the middle of one
      spans_.push_back({at + n, p.to + n, held(p.plist)});
      ++c.span_to;
      spans_[i].to = at;
    }
  }
  if (!nilp(st->plist)) {
    const PropList props = string_props(s);
    for (const PropRun& r : props.runs)
      if (!nilp(r.plist)) { spans_.push_back({at + size_t(r.start), at + size_t(r.end), held(r.plist)}); ++c.span_to; }
  }
  if (c.span_to - c.span > 1)
    std::sort(spans_.begin() + ptrdiff_t(c.span), spans_.end(), [](const Span& x, const Span& y) { return x.from < y.from; });
  return int64_t(n);
}

bool Changes::insert(int64_t pos, Value s) {
  if (pos < b_->begv || pos > b_->zv + grown_) return false;
  if (!all_.empty()) {
    One& c = all_.back();
    const int64_t cs = c.at + shift_, ce = cs + c.size();
    if (pos >= cs && pos <= ce) {
      work_ += ce - pos;
      if (work_ > most_work_) return false;
      const int64_t n = put(c, c.from + size_t(pos - cs), s);
      came(pos - cs, n);
      grown_ += n;
      return true;
    }
    if (!turn(pos < cs)) return false;
    begin(down_ ? pos : pos - shift_ - added(c), 0);
  } else {
    begin(pos, 0);
  }
  One& c = all_.back();
  reach(c.at, c.at, 0);
  const int64_t n = put(c, c.from, s);
  came(0, n);
  grown_ += n;
  return true;
}

bool Changes::erase(int64_t from, int64_t to) {
  if (from >= to) return from == to;
  if (from < b_->begv || to > b_->zv + grown_) return false;
  if (all_.empty()) { begin(from, to - from); reach(from, to, 0); grown_ -= to - from; return true; }
  One& c = all_.back();
  const int64_t cs = c.at + shift_, ce = cs + c.size();
  if (to < cs || from > ce) {
    if (!turn(to < cs)) return false;
    const One& d = begin(down_ ? from : from - shift_ - added(c), to - from);
    reach(d.at, d.at + d.gone, 0);
    grown_ -= to - from;
    return true;
  }
  c.mixed |= c.in;
  // some of it is what was put in here, some lies beside it: as far as the next change that way
  const int64_t below = std::max<int64_t>(0, cs - from), above = std::max<int64_t>(0, to - ce);
  if (all_.size() > 1) {
    const One& o = all_[all_.size() - 2];
    if (down_ ? above > 0 && above >= o.at - (c.at + c.gone) : below > 0 && below >= c.at - (o.at + o.gone)) return false;
  }
  const int64_t a = std::max(from, cs) - cs, z = std::min(to, ce) - cs;
  if (z > a) {
    work_ += ce - cs - z;
    if (work_ > most_work_) return false;
    pool_.erase(c.from + size_t(a), size_t(z - a));
    c.to -= size_t(z - a);
    const size_t pa = c.from + size_t(a), pz = c.from + size_t(z);
    const auto map = [&](size_t p) { return p >= pz ? p - (pz - pa) : p > pa ? pa : p; };
    for (size_t i = c.span; i < c.span_to; ++i) spans_[i].from = map(spans_[i].from), spans_[i].to = map(spans_[i].to);
    went(a, z);
  }
  if (above > 0) reach(c.at + c.gone + 1, c.at + c.gone + above, c.size());
  if (below > 0) { reach(c.at - below, c.at - 1, 0); c.at -= below; }
  c.gone += below + above;
  grown_ -= to - from;
  return true;
}

// [FROM, TO) becomes N characters of the pool's end, in a text nothing of which has changed before FROM.
void Changes::replace(int64_t from, int64_t to, std::u32string_view with, Value props_of, Value kept) {
  down_ = false, turned_ = true;
  // (beside one that left nothing: nothing is between what they took, and it comes back as one)
  const bool on = !all_.empty() && all_.back().size() == 0 && all_.back().at + all_.back().gone == from;
  if (on) all_.back().gone += to - from;
  One& c = on ? all_.back() : begin(from, to - from);
  pool_.append(with);
  c.to += with.size();
  if (!nilp(props_of) && !nilp(xstring(props_of)->plist)) {
    const PropList props = string_props(props_of);
    for (const PropRun& r : props.runs)
      if (!nilp(r.plist)) { spans_.push_back({c.from + size_t(r.start), c.from + size_t(r.end), held(r.plist)}); ++c.span_to; }
  }
  if (!nilp(kept) && !with.empty() && c.span_to == c.span && !b_->props.runs.empty()) {
    const RunVec& runs = b_->props.runs;
    if (const size_t k = runs.first_end_from(from); k < runs.size() && runs.peek(k).start < from) {
      bool found = false;
      const Value v = plist_lookup(runs.peek(k).plist, kept, &found);
      if (found) { spans_.push_back({c.from, c.to, held(list2(kept, v))}); ++c.span_to; }
    }
  }
  grown_ += int64_t(with.size()) - (to - from);
}

void Changes::wear(Value plist) {
  One& c = all_.back();
  if (nilp(plist) || c.size() == 0) return;
  spans_.push_back({c.from, c.to, held(plist)});
  ++c.span_to;
}

int64_t Changes::where(const MarkerObj* m) const {
  const int64_t p = m->pos();
  if (all_.empty()) return p;
  const One& c = all_.back();
  if (p < c.at) return down_ || !turned_ ? p : 0;
  if (p > c.at + c.gone) return down_ ? 0 : p + shift_ + added(c);
  for (size_t i = pins_.size(); i-- > 0 && last(pins_[i]);)
    if (pins_[i].marker == m) return c.at + shift_ + pins_[i].off;
  return 0;
}
void Changes::pin(MarkerObj* m, int64_t pos) {
  const One& c = all_.back();
  const int64_t off = std::clamp<int64_t>(pos - c.at - shift_, 0, c.size());
  for (size_t i = pins_.size(); i-- > 0 && last(pins_[i]);)
    if (pins_[i].marker == m) { pins_[i].off = off; return; }
}

bool Changes::loses() const {
  std::vector<std::pair<const OverlayObj*, size_t>> starts, ends;
  for (const Pin& p : pins_)
    if (const One& c = all_[p.change]; p.overlay && c.mixed && c.gone > 0 && c.size() > 0 && !nilp(textget(p.overlay->plist, Q<"evaporate">)))
      (p.end ? ends : starts).emplace_back(p.overlay, p.change);
  std::sort(starts.begin(), starts.end());
  return std::any_of(ends.begin(), ends.end(), [&](const auto& e) { return std::binary_search(starts.begin(), starts.end(), e); });
}

// ------------------------------------------------------------ making them
// Where P is, no pin: where nothing came or went, or `replace' did (insdel.c replace_range:
// a place inside what goes is where that began, one at its end is after what came).
int64_t Changes::now(int64_t p, bool moves) const {
  const auto it = std::upper_bound(all_.begin(), all_.end(), p, [](int64_t x, const One& c) { return x < c.at; });
  if (it == all_.begin()) return p;
  const auto i = size_t(it - all_.begin()) - 1;
  const One& c = all_[i];
  const int64_t end = c.at + c.gone;
  if (p > end || (p == end && (c.gone > 0 || moves))) return p + before_[i + 1];
  return c.at + before_[i];
}

void Changes::record() {
  if (!undo_recording()) return;
  // The markers in what goes, by change: each is put back where it was by an undo.
  struct In { size_t change; MarkerObj* m; int64_t p; };
  std::vector<In> in;
  b_->markers.each([&](MarkerObj* m) {
    const int64_t p = m->pos();
    const auto it = std::upper_bound(all_.begin(), all_.end(), p, [](int64_t x, const One& c) { return x < c.at; });
    if (it == all_.begin()) return;
    if (nilp(marker_value_of(m))) return;
    const auto i = size_t(it - all_.begin()) - 1;
    const One& c = all_[i];
    if (c.gone > 0 && p <= c.at + c.gone) in.push_back({i, m, p});
    // (where one match ends and the next begins: it is in both)
    if (i > 0 && p == c.at && all_[i - 1].gone > 0 && p == all_[i - 1].at + all_[i - 1].gone) in.push_back({i - 1, m, p});
  });
  std::stable_sort(in.begin(), in.end(), [](const In& x, const In& y) { return x.change < y.change; });
  record_many_begin(b_, all_[down_ ? all_.size() - 1 : 0].at);
  Value l = find_symbol_value(Q<"buffer-undo-list">);
  // (one that came to nothing has no entry; where it was is still where undoing this leaves point)
  if (const One& c = all_[down_ ? all_.size() - 1 : 0]; c.gone == 0 && c.size() == 0 && consp(l) && !fixnump(XCAR(l))) l = cons(make_fixnum(c.at), l);
  for (size_t k = 0; k < all_.size(); ++k) {
    const size_t i = down_ ? all_.size() - 1 - k : k;
    const One& c = all_[i];
    const int64_t n = c.size(), at = c.at + (down_ ? 0 : before_[i]);
    // As for a deletion and what was typed in its place: undone, what came goes first,
    // which brings every marker in it to AT, from where each is put where it was.
    if (c.gone > 0) {
      auto e = std::lower_bound(in.begin(), in.end(), i, [](const In& x, size_t v) { return x.change < v; });
      for (; e != in.end() && e->change == i; ++e)
        if (const int64_t adj = e->m->insertion_type ? c.at + c.gone - e->p : c.at - e->p; adj != 0)
          l = cons(cons(marker_value_of(e->m), make_fixnum(adj)), l);
      l = cons(cons(buffer_text(b_, c.at, c.at + c.gone), make_fixnum(at)), l);
    }
    if (n > 0) l = cons(cons(make_fixnum(at), make_fixnum(at + n)), l);
  }
  set_internal(Q<"buffer-undo-list">, l);
}

void Changes::make_text() {
  GapText& t = b_->text;
  const size_t first = size_t(all_.front().at - 1), last = size_t(all_.back().at + all_.back().gone - 1);
  const size_t old = t.size(), size = size_t(int64_t(old) + grown_);
  const bool whole = last - first > old / 4;   // (all of it made anew: each character is copied once)
  const size_t from = whole ? 0 : first, to = whole ? old : last, n = size - (old - (to - from));
  const auto make = [&]<class C>(std::basic_string<C> s) {
    s.resize_and_overwrite(n + (whole ? n / 16 + 256 : 0), [&](C* o, size_t) {
      C* const o0 = o;
      size_t at = from;
      for (const One& c : all_) {
        const size_t till = size_t(c.at - 1), k = c.to - c.from;
        t.copy(at, till - at, o);
        o += till - at;
        copy_chars(pool_.data() + c.from, k, o);
        o += k;
        at = till + size_t(c.gone);
      }
      t.copy(at, to - at, o);
      return size_t(o - o0) + (to - at);
    });
    if (whole) t = std::move(s);
    else t.replace(first, last - first, std::basic_string_view<C>(s));
  };
  if (t.thin() && all_ascii(pool_.data(), pool_.size())) make(std::string());
  else make(std::u32string());
}

void Changes::make_props(int64_t old_size) {
  RunVec& runs = b_->props.runs;
  if (runs.empty()) {
    if (spans_.empty()) return;
    runs.push_back({0, old_size, Qnil});
  }
  const int64_t first = all_.front().at - 1, last = all_.back().at + all_.back().gone - 1;
  const size_t lo = std::min(runs.first_end_from(first), runs.size() - 1);
  const size_t hi = std::max(lo + 1, runs.first_start_from(last));
  std::vector<PropRun> out;
  out.reserve(hi - lo + 2 * all_.size());
  const auto emit = [&](int64_t s, int64_t e, Value plist) {
    if (e <= s) return;
    if (nilp(plist) && !out.empty() && nilp(out.back().plist)) out.back().end = e;
    else out.push_back({s, e, plist});
  };
  size_t k = lo, given = size_t(-1);   // the run to go on from, the last whose properties were handed on
  int64_t at = runs.peek(lo).start, by = 0;
  const auto keep = [&](int64_t to) {   // the text as it was, from AT to TO
    while (at < to && k < hi) {
      const PropRun r = runs.peek(k);
      const int64_t e = std::min(r.end, to);
      if (e > at) {
        emit(at + by, e + by, given == k ? copy_list_shallow(r.plist) : r.plist);
        given = k;
        at = e;
      }
      if (r.end <= to) ++k; else break;
    }
    at = to;
  };
  for (const One& c : all_) {
    keep(c.at - 1);
    const int64_t here = c.at - 1 + by;
    size_t p = c.from;
    for (size_t i = c.span; i < c.span_to; ++i) {
      const Span& s = spans_[i];
      if (s.to <= s.from) continue;
      emit(here + int64_t(p - c.from), here + int64_t(s.from - c.from), Qnil);
      emit(here + int64_t(s.from - c.from), here + int64_t(s.to - c.from), s.plist);
      p = s.to;
    }
    emit(here + int64_t(p - c.from), here + c.size(), Qnil);
    at = c.at - 1 + c.gone;
    while (k < hi && runs.peek(k).end <= at) ++k;
    by += added(c);
  }
  keep(std::max(at, runs.peek(hi - 1).end));
  runs.splice(lo, hi, out, by);
}

// Overlays move as markers do, each end by the side it takes what is put in on.
void Changes::make_overlays() {
  if (b_->overlays.empty()) return;
  overlays_touched(b_);
  std::erase_if(b_->overlays, [&](Value v) {
    OverlayObj* o = native_of<OverlayObj>(v);
    o->start = now(o->start, o->front_advance);
    o->end = now(o->end, o->rear_advance);
    return false;
  });
  for (const Pin& p : pins_)
    if (p.overlay) (p.end ? p.overlay->end : p.overlay->start) = all_[p.change].at + before_[p.change] + p.off;
  std::erase_if(b_->overlays, [&](Value v) {
    OverlayObj* o = native_of<OverlayObj>(v);
    o->start = std::min(o->start, o->end);
    if (o->end > o->start || nilp(textget(o->plist, Q<"evaporate">))) return false;
    o->buf = nullptr;
    o->bufv = Qnil;
    return true;
  });
}

bool Changes::make(int64_t point) {
  const size_t n = all_.size();
  if (n == 0) return true;
  if (down_ && n > 1) {
    std::reverse(all_.begin(), all_.end());
    for (Pin& p : pins_) p.change = n - 1 - p.change;
  }
  before_.resize(n + 1);
  int64_t by = 0;
  for (size_t i = 0; i < n; ++i) { before_[i] = by; by += added(all_[i]); }
  before_[n] = by;
  const int64_t from = all_.front().at, to = all_.back().at + all_.back().gone, old_size = int64_t(b_->text.size());

  const int64_t gen = b_->text_gen;
  modify_begin(b_, from, to);
  if (b_->text_gen != gen) return false;   // (what was told of it changed the text: the places are others now)
  const NoGc still;
  record();
  const TsEdit ts = treesit_pre_change(b_, from, to);
  make_text();
  treesit_text_changed(b_, from);
  make_props(old_size);
  b_->markers.move_each([&](int64_t p, const MarkerObj* m) { return now(p, m->insertion_type); });
  for (const Pin& p : pins_)
    if (p.marker && p.marker->buf == b_) p.marker->set_pos(all_[p.change].at + before_[p.change] + p.off);
  b_->pt = point ? point : now(b_->pt, false);
  make_overlays();
  b_->zv += by;
  if (n > 250) treesit_outworn(b_);   // (first: a tree that will be thrown away needs no edit, 60 ms of it in a big file)
  treesit_post_change(b_, ts, to + by);
  notify_text_change(b_, from, to, to + by);
  modify_end(b_, from, to + by, to - from);
  return true;
}

// ------------------------------------------------------------ Lisp
static bool alone(const BufferObj* b) { return !b->base && b->indirects.empty(); }   // (nobody else shows this text)

// With NAME bound to VALUE.
struct Bound {
  size_t depth = specpdl_depth();
  Bound(Value name, Value value) { specbind(name, value); }
  ~Bound() { unbind_to(depth); }
};

EL_INIT_PRIO(init_batch, 200) {
  // The changes at the front of LIST (an undo list) undone as one, as far as
  // they go one way through the text and are plain (text that came or went);
  // returns what is left of LIST, LIST itself when they are few.
  DEFUN("elispp-undo-run", (Value list) -> Value {
    BufferObj* b = current_buffer();
    if (!alone(b)) return list;
    int many = 0;
    for (Value l = list; consp(l) && !nilp(XCAR(l)) && many < 64; l = XCDR(l)) ++many;
    if (many < 64) return list;
    GcRoot keep(list);
    const NoGc still;
    Changes changes(b);
    int64_t point = 0;
    Value l = list;
    for (; consp(l); l = XCDR(l)) {
      const Value e = XCAR(l);
      if (fixnump(e)) { point = std::clamp(xfixnum(e), b->begv, b->zv + changes.grown()); continue; }
      if (!consp(e)) break;
      const Value a = XCAR(e), d = XCDR(e);
      if (fixnump(a) && fixnump(d)) {
        if (!changes.erase(xfixnum(a), xfixnum(d))) break;
        point = xfixnum(a);
      } else if (stringp(a) && fixnump(d)) {
        const int64_t pos = std::abs(xfixnum(d)), n = xstring(a)->size;
        // the markers that were in it go back to where they were, those nobody has moved since
        std::vector<std::pair<MarkerObj*, int64_t>> back;
        Value rest = l;
        for (Value m = XCDR(l); consp(m) && consp(XCAR(m)) && pvecp(XCAR(XCAR(m)), PVec::Marker) && fixnump(XCDR(XCAR(m))); rest = m, m = XCDR(m)) {
          auto* mk = native_of<MarkerObj>(XCAR(XCAR(m)));
          if (mk->buf == b) back.push_back({mk, xfixnum(XCDR(XCAR(m)))});
        }
        std::erase_if(back, [&](const auto& m) { return changes.where(m.first) != pos; });
        if (n > 0 && !changes.insert(pos, a)) break;
        for (const auto& [m, by] : back) changes.pin(m, (m->insertion_type ? pos + n : pos) - by);
        point = xfixnum(d) < 0 ? pos + n : pos;
        l = rest;
      } else break;
    }
    if (l == list || changes.size() == 0 || changes.loses()) return list;
    const Bound anywhere(Q<"inhibit-read-only">, Qt);
    return changes.make(point) ? l : list;
  });

  // Every match of REGEXP in BEG..END replaced by TO (LITERAL: as it is; else
  // with its \& and \1), all looked for in the text as it is; a match of no
  // characters is passed over.  KEPT: a property what comes takes from what goes,
  // where TO has none of its own.  Returns how many; nil: this can't be done here.
  DEFUN("elispp-replace-all", (Str regexp, Str to, Value literal, Value beg, Value end, Opt<Value> kept) -> Value {
    BufferObj* b = current_buffer();
    if (!alone(b)) return Qnil;
    const int64_t from = std::clamp(position_arg(beg), b->begv, b->zv), lim = std::clamp(position_arg(end), b->begv, b->zv);
    const auto truthy = [](Value v) { return !nilp(v) && !(v == Qunbound); };
    const auto rx = Regex::compile(regexp, truthy(find_symbol_value(Q<"case-fold-search">)));
    // what to put: pieces of text, and groups of the match
    struct Piece { int group; std::u32string text; };
    std::vector<Piece> pieces{{-1, {}}};
    const std::u32string with = text_for_buffer(b, to);
    if (!nilp(literal)) pieces[0].text = with;
    else
      for (size_t i = 0; i < with.size(); ++i) {
        if (with[i] != U'\\') { pieces.back().text += with[i]; continue; }
        const char32_t c = ++i < with.size() ? with[i] : U'\0';
        if (c == U'\\') pieces.back().text += c;
        else if (c == U'&' || (c >= U'1' && c <= U'9')) { pieces.push_back({c == U'&' ? 0 : int(c - U'0'), {}}); pieces.push_back({-1, {}}); }
        else error("Invalid use of `\\' in replacement text");
      }
    const bool plain = pieces.size() == 1;
    Changes changes(b);
    const int64_t origin = b->begv, gen = b->text_gen;
    std::vector<int64_t> g;
    std::u32string made;
    int64_t n = 0;
    for (int64_t at = from; at <= lim;) {
      TextView view = b->text.view(size_t(b->begv - 1), size_t(b->zv - 1));
      if (!b->multibyte) view.raw = 0x3FFF00;
      Subject s{view, b->pt - b->begv, true};
      subject_lookup_props(s, b, b->begv);
      if (rx->search(s, at - origin, lim - origin, lim - origin, g) < 0) break;
      if (b->text_gen != gen) return Qnil;   // (the search runs Lisp, where the syntax is the mode's to say)
      const int64_t x = g[0] + origin, y = g[1] + origin;
      if (x == y) { at = y + 1; continue; }
      if (!plain) {
        made.clear();
        for (const Piece& p : pieces) {
          if (p.group < 0) { made += p.text; continue; }
          const size_t k = size_t(2 * p.group);
          if (k + 1 >= g.size()) error("replace-match subexpression does not exist");
          if (g[k] >= 0) made += b->text.substr(size_t(g[k] + origin - 1), size_t(g[k + 1] - g[k]));
        }
      }
      changes.replace(x, y, plain ? std::u32string_view(pieces[0].text) : std::u32string_view(made), plain ? Value(to) : Qnil, kept.value_or(Qnil));
      ++n;
      at = y;
    }
    if (n > 0 && !changes.make(0)) return Qnil;
    return make_fixnum(n);
  });

  // CHANGES: (BEG END . STRING) each, in the order of the text and none into
  // another, all in the text as it is: each BEG..END becomes its STRING.
  // INHERIT: one without properties has those `insert-and-inherit' would give it.
  // Returns t; nil: they aren't so, or this can't be done here, and nothing is changed.
  DEFUN("elispp-change-all", (Value list, Opt<Value> inherit) -> Value {
    BufferObj* b = current_buffer();
    if (!alone(b)) return Qnil;
    GcRoot keep(list);
    const NoGc still;
    Changes changes(b);
    const bool inherits = !nilp(inherit.value_or(Qnil)) && !b->props.runs.empty();
    std::u32string with;
    Value was = Qnil, left = Qnil, right = Qnil, between = Qnil;
    int64_t at = b->begv;
    for (Value l = list; consp(l); l = XCDR(l)) {
      const Value c = XCAR(l), rest = cdr(c), s = cdr(rest);
      if (!stringp(s)) wrong_type(Q<"stringp">, s);
      const int64_t x = position_arg(car(c)), y = position_arg(car(rest));
      if (x < at || y < x || y > b->zv) return Qnil;
      at = y;
      if (!(s == was)) with = text_for_buffer(b, s), was = s;
      if (x == y && with.empty()) continue;
      changes.replace(x, y, with, s);
      if (!inherits || !nilp(xstring(s)->plist)) continue;
      const Value p = x > 1 ? b->props.plist_at(x - 2) : Qnil, q = b->props.plist_at(y - 1);
      if (!(p == left && q == right)) left = p, right = q, between = sticky_plist(p, q);
      changes.wear(between);
    }
    return changes.make(0) ? Qt : Qnil;
  });
}

}  // namespace el
