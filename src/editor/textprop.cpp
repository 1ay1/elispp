// editor/textprop.cpp — text property intervals and their primitives.
#include "editor/textprop.hpp"
#include <optional>
#include <algorithm>
#include "editor/buffer.hpp"
#include "editor/insdel.hpp"
#include "elispp/elispp.hpp"
#include "gc/heap.hpp"
#include "prims/defun.hpp"

namespace el {

Value copy_list_shallow(Value l) {
  Value head = Qnil, tail = Qnil;
  for (; consp(l); l = XCDR(l)) {
    Value c = cons(XCAR(l), Qnil);
    if (nilp(head)) head = c;
    else xcons(tail)->cdr = c;
    tail = c;
  }
  return head;
}

Value plist_lookup(Value plist, Value prop, bool* found) {
  for (Value l = plist; consp(l) && consp(XCDR(l)); l = XCDR(XCDR(l)))
    if (XCAR(l) == prop) { *found = true; return XCAR(XCDR(l)); }
  *found = false;
  return Qnil;
}

bool plists_equal(Value a, Value b) {
  int64_t na = 0, nb = 0;
  for (Value l = a; consp(l) && consp(XCDR(l)); l = XCDR(XCDR(l))) {
    ++na;
    bool found;
    Value v = plist_lookup(b, XCAR(l), &found);
    if (!found || !(v == XCAR(XCDR(l)))) return false;
  }
  for (Value l = b; consp(l) && consp(XCDR(l)); l = XCDR(XCDR(l))) ++nb;
  return na == nb;
}

Value textget(Value plist, Value prop) {
  bool found;
  Value v = plist_lookup(plist, prop, &found);
  if (found) return v;
  Value cat = plist_lookup(plist, Q<"category">, &found);
  if (found && symbolp(cat) && !nilp(cat)) {
    Value cv = plist_lookup(xsymbol(cat)->plist, prop, &found);
    if (found) return cv;
  }
  Value alias = find_symbol_value(Q<"char-property-alias-alist">);
  if (consp(alias)) {
    Value entry = assq_value(prop, alias);
    for (Value l = cdr(entry); consp(l); l = XCDR(l)) {
      Value av = plist_lookup(plist, XCAR(l), &found);
      if (found) return av;
    }
  }
  Value dflt = find_symbol_value(Q<"default-text-properties">);
  if (consp(dflt)) return plist_lookup(dflt, prop, &found);
  return Qnil;
}

// ------------------------------------------------------------ PropList
int64_t PropList::index_at(int64_t pos) const {
  const size_t i = runs.first_end_after(pos);
  if (i == runs.size() || runs.peek(i).start > pos) return -1;
  return int64_t(i);
}

Value PropList::plist_at(int64_t pos) const {
  int64_t i = index_at(pos);
  return i < 0 ? Qnil : runs[size_t(i)].plist;
}

void PropList::ensure(int64_t len) {
  if (runs.empty() && len > 0) runs.push_back({0, len, Qnil});
}

void PropList::split_at(int64_t pos) {
  int64_t i = index_at(pos);
  if (i < 0) return;
  PropRun& r = runs[size_t(i)];
  if (r.start == pos) return;
  PropRun right{pos, r.end, copy_list_shallow(r.plist)};
  r.end = pos;
  runs.insert(runs.begin() + i + 1, right);
}

// The runs overlapping [a, b): from the first run ending after A (binary
// search), while runs start before B. Runs are sorted and contiguous, so
// a modification touches O(log n + k) runs, not all n (a fontified file
// has hundreds of thousands).
static inline size_t first_overlap(const RunVec& runs, int64_t a) {
  return runs.first_end_after(a);
}

bool PropList::modify(int64_t len, int64_t a, int64_t b, Value plist, int mode) {
  if (a >= b) return false;
  if (runs.empty()) {
    if (mode == 2 || (mode == 1 && nilp(plist))) return false;
    ensure(len);
  }
  // Check first whether anything would change, so unchanged ranges aren't split
  // (Emacs's add_text_properties does the same scan).
  bool any = false;
  for (size_t ri = first_overlap(runs, a); ri < runs.size() && runs[ri].start < b; ++ri) {
    const PropRun& r = runs[ri];
    if (r.end <= a) continue;
    if (mode == 1) { if (!plists_equal(r.plist, plist)) any = true; }
    else if (mode == 3) {
      for (Value l = plist; consp(l); l = cdr(XCDR(l))) {
        bool found;
        plist_lookup(r.plist, XCAR(l), &found);
        if (!found) any = true;
      }
    }
    else {
      for (Value l = plist; consp(l); l = cdr(XCDR(l))) {
        bool found;
        Value v = plist_lookup(r.plist, XCAR(l), &found);
        if (mode == 0 ? (!found || !(v == car(XCDR(l)))) : found) any = true;
      }
    }
    if (any) break;
  }
  if (!any) return false;
  split_at(a);
  split_at(b);
  for (size_t ri = first_overlap(runs, a); ri < runs.size() && runs[ri].start < b; ++ri) {
    PropRun& r = runs[ri];
    if (r.end <= a) continue;
    if (mode == 1) { r.plist = copy_list_shallow(plist); continue; }
    if (mode == 3) {
      // intervals.c merge_properties: add only properties the target lacks.
      for (Value l = plist; consp(l); l = cdr(XCDR(l))) {
        bool found;
        plist_lookup(r.plist, XCAR(l), &found);
        if (!found) r.plist = cons(XCAR(l), cons(car(XCDR(l)), r.plist));
      }
      continue;
    }
    for (Value l = plist; consp(l); l = cdr(XCDR(l))) {
      Value prop = XCAR(l), val = car(XCDR(l));
      if (mode == 0) {
        bool done = false;
        for (Value p = r.plist; consp(p) && consp(XCDR(p)); p = XCDR(XCDR(p)))
          if (XCAR(p) == prop) { xcons(XCDR(p))->car = val; done = true; break; }
        if (!done) r.plist = cons(prop, cons(val, r.plist));
      } else {
        Value prev = Qnil;
        for (Value p = r.plist; consp(p) && consp(XCDR(p)); p = XCDR(XCDR(p))) {
          if (XCAR(p) == prop) {
            if (nilp(prev)) r.plist = XCDR(XCDR(p));
            else xcons(prev)->cdr = XCDR(XCDR(p));
            break;
          }
          prev = XCDR(p);
        }
      }
    }
  }
  return true;
}

bool PropList::add_face(int64_t len, int64_t a, int64_t b, Value prop, Value face, bool append) {
  if (a >= b) return false;
  ensure(len);
  split_at(a);
  split_at(b);
  for (size_t ri = first_overlap(runs, a); ri < runs.size() && runs[ri].start < b; ++ri) {
    PropRun& r = runs[ri];
    if (r.end <= a) continue;
    bool found;
    Value old = plist_lookup(r.plist, prop, &found);
    Value nv;
    if (!found || nilp(old)) nv = face;
    else {
      // A face list vs. a single anonymous face plist like (:weight bold).
      bool old_list = consp(old) && !(symbolp(car(old)) && symbol_name(car(old)).starts_with(':')) &&
                      !(car(old) == Q<"foreground-color">) && !(car(old) == Q<"background-color">);
      Value ol = old_list ? old : list1(old);
      if (append) {
        Value copy = copy_list_shallow(ol);
        nv = funcall_lisp(Q<"append">, {copy, list1(face)});
      } else {
        nv = cons(face, ol);
      }
    }
    bool done = false;
    for (Value p = r.plist; consp(p) && consp(XCDR(p)); p = XCDR(XCDR(p)))
      if (XCAR(p) == prop) { xcons(XCDR(p))->car = nv; done = true; break; }
    if (!done) r.plist = cons(prop, cons(nv, r.plist));
  }
  return true;
}

Value sticky_plist(Value pleft, Value pright) {
  // intervals.c merge_properties_sticky (PLEFT = props before POS, PRIGHT
  // = props after): the properties text inserted at POS inherits, with
  // their front-sticky / rear-nonsticky bookkeeping.
  Value dflt_ns = find_symbol_value(Q<"text-property-default-nonsticky">);
  if (!consp(dflt_ns)) dflt_ns = Qnil;
  auto tmem = [](Value sym, Value set) { return consp(set) ? !nilp(memq_value(sym, set)) : !nilp(set); };
  auto find = [](Value plist, Value sym) -> Value {
    for (Value t = plist; consp(t); t = cdr(XCDR(t)))
      if (XCAR(t) == sym) return t;
    return Qnil;
  };
  Value lfront = textget(pleft, Q<"front-sticky">), lrear = textget(pleft, Q<"rear-nonsticky">);
  Value rfront = textget(pright, Q<"front-sticky">), rrear = textget(pright, Q<"rear-nonsticky">);
  GcVec props;   // (sym val) pairs in order
  Value front = Qnil, rear = Qnil;
  GcRoot kf(front), kr(rear);
  for (Value t1 = pright; consp(t1); t1 = cdr(XCDR(t1))) {
    Value sym = XCAR(t1);
    if (sym == Q<"rear-nonsticky"> || sym == Q<"front-sticky">) continue;
    Value rval = car(XCDR(t1));
    Value t2 = find(pleft, sym);
    bool lpresent = !nilp(t2);
    Value lval = nilp(t2) ? Qnil : car(cdr(t2));
    Value tmp = assq_value(sym, dflt_ns);
    bool use_left = lpresent && !(tmem(sym, lrear) || (consp(tmp) && !nilp(XCDR(tmp))));
    bool use_right = tmem(sym, rfront) || (consp(tmp) && nilp(XCDR(tmp)));
    if (use_left && use_right) {
      if (nilp(lval)) use_left = false;
      else if (nilp(rval)) use_right = false;
    }
    if (use_left) {
      props.push_back(sym); props.push_back(lval);
      if (tmem(sym, lfront)) front = cons(sym, front);
      if (tmem(sym, lrear)) rear = cons(sym, rear);
    } else if (use_right) {
      props.push_back(sym); props.push_back(rval);
      if (tmem(sym, rfront)) front = cons(sym, front);
      if (tmem(sym, rrear)) rear = cons(sym, rear);
    }
  }
  for (Value t2 = pleft; consp(t2); t2 = cdr(XCDR(t2))) {
    Value sym = XCAR(t2);
    if (sym == Q<"rear-nonsticky"> || sym == Q<"front-sticky">) continue;
    if (!nilp(find(pright, sym))) continue;
    Value lval = car(XCDR(t2));
    Value tmp = assq_value(sym, dflt_ns);
    if (!(tmem(sym, lrear) || (consp(tmp) && !nilp(XCDR(tmp))))) {
      props.push_back(sym); props.push_back(lval);
      if (tmem(sym, lfront)) front = cons(sym, front);
    } else if (tmem(sym, rfront) || (consp(tmp) && nilp(XCDR(tmp)))) {
      front = cons(sym, front);
      if (tmem(sym, rrear)) rear = cons(sym, rear);
    }
  }
  Value out = Qnil;
  GcRoot ko(out);
  for (size_t k = props.size(); k >= 2; k -= 2) out = cons(props[k - 2], cons(props[k - 1], out));
  if (!nilp(rear)) out = cons(Q<"rear-nonsticky">, cons(nreverse_list(rear), out));
  Value cat = textget(out, Q<"category">);
  if (!nilp(front) && !(!nilp(cat) && symbolp(cat) && get(cat, Q<"front-sticky">) == Qt))
    out = cons(Q<"front-sticky">, cons(nreverse_list(front), out));
  return out;
}

void PropList::insert_gap(int64_t pos, int64_t n, bool inherit) {
  if (runs.empty() || n <= 0) return;
  // intervals.c adjust_intervals_for_insertion: strictly inside a run whose
  // properties are all sticky the run just grows; otherwise the inserted
  // text gets merge_properties_sticky of its neighbours.
  Value inherited = Qnil;
  bool inside_sticky = false;
  if (inherit) {
    int64_t k = index_at(pos);
    if (pos > 0 && k >= 0 && runs[size_t(k)].start < pos) {
      Value plist = runs[size_t(k)].plist;
      Value rear = textget(plist, Q<"rear-nonsticky">), front = textget(plist, Q<"front-sticky">);
      Value dflt_ns = find_symbol_value(Q<"text-property-default-nonsticky">);
      if (!consp(dflt_ns)) dflt_ns = Qnil;
      Value tail = plist;
      if (!consp(rear) && !nilp(rear)) {
        // all nonsticky: split
      } else if (!consp(front) && !nilp(front)) {
        tail = Qnil;
      } else {
        for (; consp(tail); tail = cdr(XCDR(tail))) {
          Value prop = XCAR(tail);
          if (consp(front) && !nilp(memq_value(prop, front))) continue;
          if (consp(rear) && !nilp(memq_value(prop, rear))) break;
          Value tmp = assq_value(prop, dflt_ns);
          if (consp(tmp)) {
            if (nilp(XCDR(tmp))) continue;
            break;
          }
        }
      }
      if (nilp(tail)) { inside_sticky = true; inherited = plist; }
      else {
        // Split: both neighbours carry the run's properties.
        Value both = plist;
        inherited = sticky_plist(both, both);
      }
    } else {
      inherited = sticky_plist(pos > 0 ? plist_at(pos - 1) : Qnil, plist_at(pos));
    }
  }
  int64_t i = index_at(pos > 0 ? pos - 1 : 0);
  bool extend = false;
  if (inside_sticky) {
    extend = true;
  } else if (pos > 0 && i >= 0 && runs[size_t(i)].end == pos) {
    // At a boundary (or the end): join the left run if it would get the same plist.
    extend = inherit ? plists_equal(runs[size_t(i)].plist, inherited) : nilp(runs[size_t(i)].plist);
  } else if (pos == 0 && !runs.empty()) {
    extend = false;
  } else if (i >= 0 && inherit && plists_equal(runs[size_t(i)].plist, inherited)) {
    extend = true;
  }
  // Only the runs that reach POS move. They are in order and don't overlap, so
  // the first of them is found by its end: appending to a buffer of a hundred
  // thousand runs (a terminal's scrollback, a line each) touches one, not all.
  const PropRun* grown = extend ? &runs[size_t(i)] : nullptr;
  auto it = runs.begin() + ptrdiff_t(runs.first_end_from(pos));
  // (the few at POS are looked at; every run after them just moves up)
  for (; it != runs.end() && it->start <= pos; ++it) {
    PropRun& r = *it;
    if (r.start >= pos && &r != grown) r.start += n;
    if (r.end > pos || &r == grown) r.end += n;
  }
  runs.shift_from(size_t(it - runs.begin()), n);
  if (extend) return;
  // Create a new run [pos, pos+n), splitting the run that contained pos.
  int64_t j = index_at(pos);
  if (j >= 0 && runs[size_t(j)].start < pos) {
    // The containing run was stretched over the gap: split it into three.
    PropRun& r = runs[size_t(j)];
    PropRun right{pos + n, r.end, copy_list_shallow(r.plist)};
    r.end = pos;
    runs.insert(runs.begin() + j + 1, right);
  }
  auto at = runs.begin() + ptrdiff_t(runs.first_start_from(pos));
  runs.insert(at, PropRun{pos, pos + n, copy_list_shallow(inherited)});
}

void PropList::delete_range(int64_t a, int64_t b) {
  if (runs.empty() || a >= b) return;
  int64_t n = b - a;
  // The runs that end at or before A stay as they are; those the deletion
  // reaches shrink or go; the rest only move down.  In place: a fontified
  // file has hundreds of thousands of runs, and Backspace made a new list
  // of all of them.
  size_t w = first_overlap(runs, a), r = w;
  for (; r < runs.size() && runs[r].start < b; ++r) {
    auto map = [&](int64_t p) { return p <= a ? p : p >= b ? p - n : a; };
    int64_t s = map(runs[r].start), e = map(runs[r].end);
    if (e > s) runs[w++] = {s, e, runs[r].plist};
  }
  if (w != r) runs.erase(runs.begin() + ptrdiff_t(w), runs.begin() + ptrdiff_t(r));
  runs.shift_from(w, -n);
}

PropList PropList::slice(int64_t a, int64_t b) const {   // (the caller's NoGc holds what comes)
  PropList out;
  for (size_t ri = first_overlap(runs, a); ri < runs.size() && runs[ri].start < b; ++ri) {
    const PropRun& r = runs[ri];
    int64_t s = std::max(r.start, a), e = std::min(r.end, b);
    if (e > s) out.runs.push_back({s - a, e - a, copy_list_shallow(r.plist)});
  }
  return out;
}

void PropList::graft(int64_t len, const PropList& other, int64_t offset, bool merge) {
  for (const PropRun& r : other.runs)
    if (!nilp(r.plist)) modify(len, r.start + offset, r.end + offset, r.plist, merge ? 3 : 1);
}

Value PropList::to_flat() const {
  const NoGc still;
  Value out = Qnil;
  for (auto it = runs.rbegin(); it != runs.rend(); ++it)
    if (!nilp(it->plist)) out = cons(make_fixnum(it->start), cons(make_fixnum(it->end), cons(it->plist, out)));
  return out;
}

PropList PropList::from_flat(Value flat, int64_t len) {
  PropList p;
  int64_t pos = 0;
  struct Seg { int64_t s, e; Value pl; };
  std::vector<Seg> segs;
  bool sorted = true;
  for (Value l = flat; consp(l) && consp(XCDR(l)) && consp(XCDR(XCDR(l))); l = XCDR(XCDR(XCDR(l)))) {
    Seg g{xfixnum(XCAR(l)), xfixnum(XCAR(XCDR(l))), XCAR(XCDR(XCDR(l)))};
    if (!segs.empty() && g.s < segs.back().s) sorted = false;
    segs.push_back(g);
  }
  if (!sorted) std::stable_sort(segs.begin(), segs.end(), [](const Seg& x, const Seg& y) { return x.s < y.s; });
  for (const Seg& g : segs) {
    int64_t s = std::max(g.s, pos), e = g.e;
    if (s > pos) p.runs.push_back({pos, s, Qnil});
    if (e > s) p.runs.push_back({s, e, g.pl});
    pos = std::max(pos, e);
  }
  if (!p.runs.empty() && pos < len) p.runs.push_back({pos, len, Qnil});
  return p;
}

void PropList::trace(Tracer& t) const {
  runs.each_plist([&](Value plist) { t.mark(plist); });
}

PropList string_props(Value s) { return PropList::from_flat(xstring(s)->plist, xstring(s)->size); }
void set_string_props(Value s, const PropList& p) { xstring(s)->plist = p.to_flat(); }
PropList& buffer_props(BufferObj* b) { return b->props; }

void notify_prop_change(BufferObj* b, int64_t s, int64_t e) {
  if (!b->watched) return;
  for (elispp::BufferObserver* o : elispp::buffer_observers()) o->on_change({b, s, e, e});
}

void insert_string_props(BufferObj* b, Value s, int64_t at1, bool inherit) {
  if (!stringp(s) || nilp(xstring(s)->plist)) return;
  PropList sp = string_props(s);
  // graft_intervals_into_buffer: with INHERIT the inherited properties win
  // (merge_properties), else the string's replace them.
  b->props.graft(int64_t(b->text.size()), sp, at1 - 1, inherit);
}

// ------------------------------------------------------------ object dispatch
// A text-property "object": a string (0-based positions) or a buffer (1-based).
struct PropObj {
  Value obj;
  BufferObj* buf = nullptr;
  PropList strprops;
  bool is_string = false;
  int64_t lo, hi;        // valid position range in the object's own coordinates
  int64_t base;          // subtract to get 0-based index

  std::optional<NoGc> still;   // a string's are made over in STRPROPS, and are its own again with `commit'

  static PropObj of(Value object) { return PropObj(object); }
  explicit PropObj(Value object) {
    if (nilp(object)) object = current_buffer_value();
    obj = object;
    if (stringp(object)) {
      still.emplace();
      is_string = true;
      strprops = string_props(object);
      lo = 0;
      hi = xstring(object)->size;
      base = 0;
    } else {
      buf = as<BufferObj>(object).ptr();
      lo = buf->begv;
      hi = buf->zv;
      base = 1;
    }
  }
  PropList& props() { return is_string ? strprops : buf->props; }
  int64_t len() const { return is_string ? xstring(obj)->size : int64_t(buf->text.size()); }
  int64_t pos(Value v) const {
    int64_t p = is_string ? as<Fixnum>(v).get() : position_arg(v);
    if (p < lo || p > hi) args_out_of_range(v, v);
    return p;
  }
  void commit(int64_t a, int64_t b) {
    if (is_string) set_string_props(obj, strprops);
    else notify_prop_change(buf, a, b);
  }
  // Buffer property change: hooks + undo (one record per affected run and property).
  void begin(int64_t a, int64_t b, Value plist, int mode) {
    if (is_string || a >= b) return;
    modify_begin(buf, a, b, false);
    const auto& rs = buf->props.runs;
    for (size_t ri = first_overlap(rs, a - 1); ri < rs.size() && rs[ri].start + 1 < b; ++ri) {
      const PropRun& r = rs[ri];
      int64_t s = std::max(r.start + 1, a), e = std::min(r.end + 1, b);
      if (s >= e) continue;
      if (mode == 1) {
        for (Value l = r.plist; consp(l) && consp(XCDR(l)); l = XCDR(XCDR(l)))
          record_property_change(buf, s, e - s, XCAR(l), XCAR(XCDR(l)));
        continue;
      }
      for (Value l = plist; consp(l); l = cdr(XCDR(l))) {
        bool found;
        Value old = plist_lookup(r.plist, XCAR(l), &found);
        if (mode == 0 && found && old == car(XCDR(l))) continue;
        if (mode == 2 && !found) continue;
        record_property_change(buf, s, e - s, XCAR(l), old);
      }
    }
    if (buf->props.empty())
      for (Value l = plist; consp(l) && consp(XCDR(l)); l = XCDR(XCDR(l)))
        if (mode == 0) record_property_change(buf, a, b - a, XCAR(l), Qnil);
  }
  void end(int64_t a, int64_t b) {
    if (!is_string) modify_end(buf, a, b, b - a, false);
  }
};

// Would MODE change anything in [a,b)? (Emacs skips hooks when nothing changes.)
static bool would_change(PropList& pl, int64_t a, int64_t b, Value plist, int mode) {
  if (pl.empty()) return mode == 0 ? consp(plist) : mode == 1 ? consp(plist) : false;
  for (size_t ri = first_overlap(pl.runs, a); ri < pl.runs.size() && pl.runs[ri].start < b; ++ri) {
    const PropRun& r = pl.runs[ri];
    if (r.end <= a) continue;
    if (mode == 1) { if (!plists_equal(r.plist, plist)) return true; continue; }
    // textprop.c steps by (cdr (cdr ...)): the last property of an odd
    // length list still counts (remove-text-properties ignores values).
    for (Value l = plist; consp(l); l = cdr(XCDR(l))) {
      bool found;
      Value v = plist_lookup(r.plist, XCAR(l), &found);
      if (mode == 0 ? (!found || !(v == car(XCDR(l)))) : found) return true;
    }
  }
  return false;
}

static Value modify_props(Value start, Value end, Value plist, Value object, int mode) {
  PropObj o = PropObj::of(object);
  int64_t a = o.pos(start), b = o.pos(end);
  if (a > b) std::swap(a, b);
  if (!would_change(o.props(), a - o.base, b - o.base, plist, mode)) return Qnil;
  o.begin(a, b, plist, mode);
  bool changed = o.props().modify(o.len(), a - o.base, b - o.base, plist, mode);
  if (changed) o.commit(a, b);
  o.end(a, b);
  return boolv(changed);
}

// Scan for the next position where SAME(plist_here, plist_there) fails.
// Returns nil (or LIMIT) if nothing changes before the end of the object.
// The first position of [X, Y) whose properties WANTED accepts, or nil: a
// run at a time (jit-lock asks this of the whole window at every redisplay,
// and each character of it was looked up on its own).
template <class Wanted>
static Value first_stretch(PropObj& o, int64_t x, int64_t y, Wanted wanted) {
  PropList& pl = o.props();
  const size_t n = pl.runs.size();
  size_t i = pl.runs.first_end_after(x - o.base);
  for (int64_t p = x; p < y;) {
    Value plist = Qnil;
    int64_t end = y;
    if (i < n) {
      const PropRun r = pl.runs.peek(i);
      if (r.start + o.base <= p) { plist = r.plist; end = std::min(y, r.end + o.base); ++i; }
      else end = std::min(y, r.start + o.base);
    }
    if (wanted(plist)) return make_fixnum(p);
    p = end;
  }
  return Qnil;
}

template <class Same>
static Value scan_change(Value pos, Value object, Value limit, bool forward, Same same) {
  PropObj o = PropObj::of(object);
  int64_t p = o.pos(pos);
  // textprop.c Fnext_property_change: LIMIT t returns the start of the
  // next interval without comparing properties (ZV/length if none).
  if (forward && limit == Qt) {
    PropList& pl0 = o.props();
    int64_t i = pl0.index_at(p - o.base);
    int64_t e = i < 0 ? o.hi : std::min(pl0.runs[size_t(i)].end + o.base, o.hi);
    return make_fixnum(e >= o.hi ? (o.is_string ? o.hi : o.hi) : e);
  }
  int64_t lim = nilp(limit) ? 0 : (o.is_string ? as<Fixnum>(limit).get() : position_arg(limit));
  PropList& pl = o.props();
  auto at = [&](int64_t q) { return pl.plist_at(q - o.base); };
  auto run_end = [&](int64_t q) {
    int64_t i = pl.index_at(q - o.base);
    return i < 0 ? o.hi : std::min(pl.runs[size_t(i)].end + o.base, o.hi);
  };
  auto run_start = [&](int64_t q) {
    int64_t i = pl.index_at(q - o.base);
    return i < 0 ? o.lo : std::max(pl.runs[size_t(i)].start + o.base, o.lo);
  };
  if (forward) {
    if (p >= o.hi) return limit;
    Value here = at(p);
    int64_t q = p;
    const bool bounded = !nilp(limit);
    // (run after run by its index: looking each one up again was two searches a run)
    size_t i = pl.runs.first_end_after(p - o.base);
    const size_t n = pl.runs.size();
    for (;;) {
      if (i < n && pl.runs.peek(i).start + o.base <= q) q = std::min(pl.runs.peek(i++).end + o.base, o.hi);
      else q = o.hi;
      if (bounded && q >= lim) return limit;   // textprop.c: stop at LIMIT, don't walk past it
      if (q >= o.hi) return limit;
      const Value there = i < n && pl.runs.peek(i).start + o.base <= q ? pl.runs.peek(i).plist : Qnil;
      if (!same(here, there)) break;
    }
    return bounded && lim < q ? limit : make_fixnum(q);
  }
  if (p <= o.lo) return limit;
  Value here = at(p - 1);
  int64_t q = p - 1;
  for (;;) {
    int64_t s = run_start(q);
    if (!nilp(limit) && s <= lim) return limit;
    if (s <= o.lo) return limit;
    if (!same(here, at(s - 1))) return !nilp(limit) && lim > s ? limit : make_fixnum(s);
    q = s - 1;
  }
}

// get-char-property: overlays (by priority) then text properties.
Value overlay_char_property(BufferObj* b, int64_t pos, Value prop, Value* which, Value window);   // overlay.cpp
// textprop.c: a window OBJECT means its buffer (window-specific overlays).
static Value window_object(Value& object) {
  if (!pvecp(object, PVec::Window)) return Qnil;
  Value w = object;
  if (nilp(funcall_lisp(Q<"window-live-p">, {w}))) wrong_type(Q<"window-live-p">, w);
  object = funcall_lisp(Q<"window-buffer">, {w});
  return w;
}

static Value get_char_property(Value pos, Value prop, Value object, Value* overlay) {
  if (overlay) *overlay = Qnil;
  Value win = window_object(object);
  if (nilp(object) || pvecp(object, PVec::Buffer)) {
    BufferObj* b = nilp(object) ? current_buffer() : as<BufferObj>(object).ptr();
    int64_t p = position_arg(pos);
    Value which = Qnil;
    Value v = overlay_char_property(b, p, prop, &which, win);
    if (!nilp(which)) { if (overlay) *overlay = which; return v; }
    if (p < 1 || p >= b->z()) return Qnil;
    return textget(b->props.plist_at(p - 1), prop);
  }
  PropObj o = PropObj::of(object);
  int64_t p = o.pos(pos);
  if (p >= o.hi) return Qnil;
  return textget(o.props().plist_at(p - o.base), prop);
}

EL_INIT(init_textprop) {
  defvar_lisp("char-property-alias-alist", Qnil);
  defvar_lisp("default-text-properties", Qnil);
  // textprop.c: syntax-table and display are nonsticky; composite.c adds
  // composition.  The variable is buffer-local when set.
  defvar_lisp("text-property-default-nonsticky",
              list({cons(Q<"composition">, Qt), cons(Q<"syntax-table">, Qt), cons(Q<"display">, Qt)}));
  defvar_lisp("inhibit-point-motion-hooks", Qt);

  DEFUN("text-properties-at", (Value pos, Opt<Value> object) -> Value {
    PropObj o = PropObj::of(object.value_or(Qnil));
    int64_t p = o.pos(pos);
    if (p >= o.hi) return Qnil;
    return o.props().plist_at(p - o.base);
  });
  DEFUN("get-text-property", (Value pos, Value prop, Opt<Value> object) -> Value {
    PropObj o = PropObj::of(object.value_or(Qnil));
    int64_t p = o.pos(pos);
    if (p >= o.hi) return Qnil;
    return textget(o.props().plist_at(p - o.base), prop);
  });
  DEFUN("get-char-property", (Value pos, Value prop, Opt<Value> object) -> Value {
    return get_char_property(pos, prop, object.value_or(Qnil), nullptr);
  });
  DEFUN("get-pos-property", (Value pos, Value prop, Opt<Value> object) -> Value {
    Value obj = object.value_or(Qnil);
    Value win = window_object(obj);
    if (!(nilp(obj) || pvecp(obj, PVec::Buffer))) return get_char_property(pos, prop, obj, nullptr);
    BufferObj* b = nilp(obj) ? current_buffer() : as<BufferObj>(obj).ptr();
    int64_t p = position_arg(pos);
    // Overlays: those that would contain text inserted at P.
    Value best = Qunbound;
    int64_t bestpri = INT64_MIN, beststart = 0;
    for (Value v : b->overlays) {
      OverlayObj* o = native_of<OverlayObj>(v);
      if (o->start > p || o->end < p) continue;
      if (!nilp(win)) {
        Value ow = textget(o->plist, Q<"window">);
        if (!nilp(ow) && !(ow == win)) continue;
      }
      if ((o->start == p && o->front_advance) || (o->end == p && !o->rear_advance)) continue;
      bool found = !nilp(textget(o->plist, prop));
      if (!found) continue;
      Value pr = textget(o->plist, Q<"priority">);
      int64_t pri = fixnump(pr) ? xfixnum(pr) : 0;
      if (best == Qunbound || pri > bestpri || (pri == bestpri && o->start > beststart)) {
        best = textget(o->plist, prop); bestpri = pri; beststart = o->start;
      }
    }
    if (!(best == Qunbound)) return best;
    // Text properties, by stickiness.
    auto member_or_t = [&](Value list) {
      if (list == Qt) return true;
      for (Value l = list; consp(l); l = XCDR(l)) if (XCAR(l) == prop) return true;
      return false;
    };
    if (p > b->begv) {
      Value pl = b->props.plist_at(p - 2);
      Value rn = textget(pl, Q<"rear-nonsticky">);
      bool nonsticky = member_or_t(rn);
      if (!nonsticky && nilp(rn)) {
        Value d = find_symbol_value(Q<"text-property-default-nonsticky">);
        for (Value l = d; consp(l); l = XCDR(l))
          if (consp(XCAR(l)) && XCAR(XCAR(l)) == prop && !nilp(XCDR(XCAR(l)))) nonsticky = true;
      }
      if (!nonsticky) {
        bool has = false;
        for (Value l = pl; consp(l) && consp(XCDR(l)); l = XCDR(XCDR(l))) if (XCAR(l) == prop) has = true;
        if (has) return textget(pl, prop);
      }
    }
    if (p < b->zv) {
      Value pl = b->props.plist_at(p - 1);
      if (member_or_t(textget(pl, Q<"front-sticky">))) return textget(pl, prop);
    }
    return Qnil;
  });
  DEFUN("get-char-property-and-overlay", (Value pos, Value prop, Opt<Value> object) -> Value {
    Value ov;
    Value v = get_char_property(pos, prop, object.value_or(Qnil), &ov);
    return cons(v, ov);
  });
  DEFUN("put-text-property", (Value a, Value b, Value prop, Value val, Opt<Value> object) -> Value {
    modify_props(a, b, list2(prop, val), object.value_or(Qnil), 0);
    return Qnil;
  });
  DEFUN("add-text-properties", (Value a, Value b, Value plist, Opt<Value> object) -> Value {
    return modify_props(a, b, plist, object.value_or(Qnil), 0);
  });
  DEFUN("set-text-properties", (Value a, Value b, Value plist, Opt<Value> object) -> Value {
    PropObj o = PropObj::of(object.value_or(Qnil));
    int64_t x = o.pos(a), y = o.pos(b);
    if (x > y) std::swap(x, y);
    // Setting nil on the whole object removes the tree entirely, like Emacs.
    if (nilp(plist) && x == o.lo && y == o.hi && o.is_string) {
      xstring(o.obj)->plist = Qnil;
      return Qt;
    }
    if (!would_change(o.props(), x - o.base, y - o.base, plist, 1)) return Qt;
    o.begin(x, y, plist, 1);
    o.props().modify(o.len(), x - o.base, y - o.base, plist, 1);
    o.commit(x, y);
    o.end(x, y);
    return Qt;
  });
  DEFUN("remove-text-properties", (Value a, Value b, Value plist, Opt<Value> object) -> Value {
    return modify_props(a, b, plist, object.value_or(Qnil), 2);
  });
  DEFUN("remove-list-of-text-properties", (Value a, Value b, Value props, Opt<Value> object) -> Value {
    Value plist = Qnil;
    for (Value l = props; consp(l); l = XCDR(l)) plist = cons(XCAR(l), cons(Qnil, plist));
    return modify_props(a, b, plist, object.value_or(Qnil), 2);
  });
  DEFUN("add-face-text-property", (Value a, Value b, Value face, Opt<Value> append, Opt<Value> object) -> Value {
    PropObj o = PropObj::of(object.value_or(Qnil));
    int64_t x = o.pos(a), y = o.pos(b);
    if (x > y) std::swap(x, y);
    if (o.props().add_face(o.len(), x - o.base, y - o.base, Q<"face">, face, bool(append))) o.commit(x, y);
    return Qnil;
  });
  DEFUN("propertize", (Str s, Rest props) -> Value {
    if (props.n & 1) xsignal2(Qwrong_number_of_arguments, Q<"propertize">, make_fixnum(props.n + 1));
    Value r = make_string(s->sv(), s->multibyte());
    xstring(r)->plist = s->plist;
    Value plist = Qnil;
    for (int64_t i = 0; i < props.n; i += 2) plist = cons(props[i], cons(props[i + 1], plist));
    const NoGc still;
    PropList pl = string_props(r);
    pl.modify(s->size, 0, s->size, plist, 0);
    set_string_props(r, pl);
    return r;
  });
  DEFUN("next-property-change", (Value pos, Opt<Value> object, Opt<Value> limit) -> Value {
    return scan_change(pos, object.value_or(Qnil), limit.value_or(Qnil), true, plists_equal);
  });
  DEFUN("previous-property-change", (Value pos, Opt<Value> object, Opt<Value> limit) -> Value {
    return scan_change(pos, object.value_or(Qnil), limit.value_or(Qnil), false, plists_equal);
  });
  DEFUN("next-single-property-change", (Value pos, Value prop, Opt<Value> object, Opt<Value> limit) -> Value {
    return scan_change(pos, object.value_or(Qnil), limit.value_or(Qnil), true,
                       [prop](Value a, Value b) { return textget(a, prop) == textget(b, prop); });
  });
  DEFUN("previous-single-property-change", (Value pos, Value prop, Opt<Value> object, Opt<Value> limit) -> Value {
    return scan_change(pos, object.value_or(Qnil), limit.value_or(Qnil), false,
                       [prop](Value a, Value b) { return textget(a, prop) == textget(b, prop); });
  });
  DEFUN("text-property-any", (Value a, Value b, Value prop, Value val, Opt<Value> object) -> Value {
    PropObj o = PropObj::of(object.value_or(Qnil));
    int64_t x = o.pos(a), y = o.pos(b);
    if (x > y) std::swap(x, y);   // (textprop.c validate_interval_range)
    return first_stretch(o, x, y, [&](Value plist) { return textget(plist, prop) == val; });
  });
  DEFUN("text-property-not-all", (Value a, Value b, Value prop, Value val, Opt<Value> object) -> Value {
    PropObj o = PropObj::of(object.value_or(Qnil));
    int64_t x = o.pos(a), y = o.pos(b);
    if (x > y) std::swap(x, y);   // (textprop.c validate_interval_range)
    return first_stretch(o, x, y, [&](Value plist) { return !(textget(plist, prop) == val); });
  });
  DEFUN("text-property-search-forward-placeholder", () -> Value { return Qnil; });
  DEFUN("object-intervals", (Value object) -> Value {
    PropObj o = PropObj::of(object);
    // textprop.c collect_interval: intervals cover the whole text, 0-based
    // even for buffers; property-less stretches have a nil plist.
    int64_t len = stringp(object) ? xstring(object)->size
                                  : native_of<BufferObj>(object)->z() - 1;
    Value out = Qnil;
    int64_t pos = 0;
    if (o.props().runs.empty()) return Qnil;   // no interval tree at all
    std::vector<std::tuple<int64_t, int64_t, Value>> iv;
    for (const auto& r : o.props().runs) {
      if (r.start > pos) iv.emplace_back(pos, r.start, Qnil);
      iv.emplace_back(r.start, r.end, r.plist);
      pos = r.end;
    }
    if (pos < len) iv.emplace_back(pos, len, Qnil);
    for (auto it = iv.rbegin(); it != iv.rend(); ++it)
      out = cons(list3(make_fixnum(std::get<0>(*it)), make_fixnum(std::get<1>(*it)), std::get<2>(*it)), out);
    return out;
  });
}

}  // namespace el
