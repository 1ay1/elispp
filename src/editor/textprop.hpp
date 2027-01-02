// editor/textprop.hpp — text properties for strings and buffers.
//
// Properties are a list of runs (START END PLIST) with 0-based half-open
// character ranges. Once any property exists, the runs partition the whole
// text (runs with a nil plist included), exactly like Emacs's interval tree.
// Like Emacs, runs are split where a modification starts or ends and are
// never merged eagerly: printing #("abcd" 0 2 (a 1) 2 4 (a 1)) shows the
// same history-dependent boundaries GNU Emacs does.
#pragma once
#include <algorithm>
#include <cstdint>
#include <initializer_list>
#include <iterator>
#include <vector>
#include "core/value.hpp"

namespace el {

struct Tracer;
struct BufferObj;

struct PropRun {
  int64_t start, end;
  Value plist;   // owned by this run; copied on split
};

/// The runs, in order, as a vector with a gap where they were last changed.
/// Font-lock puts its properties run after run, and each new boundary is an
/// insertion beside the last one: in one array every such insertion moved
/// all the runs after it, hundreds of thousands of them in a fontified file.
/// It reads as a vector does (indices, iterators, insert, erase).
///
/// Text typed or deleted moves every run after it.  That is not written into
/// them at once: the runs from the PEND_th on are PEND_N_ further along than
/// they say, and are corrected when they are looked at (those near the
/// cursor, a few) or when the next change comes elsewhere.  A key typed at
/// the top of a file of 300 000 runs touched them all, each time.
class RunVec {
  mutable std::vector<PropRun> v_;   // the runs are [0, gap_) and [gap_ + glen_, v_.size())
  size_t gap_ = 0, glen_ = 0;
  static constexpr size_t kNone = ~size_t(0);
  mutable size_t pend_ = kNone;
  mutable int64_t pend_n_ = 0;

  [[nodiscard]] size_t phys(size_t i) const { return i < gap_ ? i : i + glen_; }
  /// Write the pending shift into the runs up to the Ith.
  void settle_to(size_t i) const {
    const size_t n = size(), hi = std::min(i + 1, n);
    for (size_t k = pend_; k < hi; ++k) {
      PropRun& r = v_[phys(k)];
      r.start += pend_n_, r.end += pend_n_;
    }
    if (hi >= n) pend_ = kNone, pend_n_ = 0;
    else pend_ = hi;
  }

  void move_gap(size_t i) {
    if (glen_ == 0) { gap_ = i; return; }
    if (i < gap_) std::copy_backward(v_.begin() + ptrdiff_t(i), v_.begin() + ptrdiff_t(gap_), v_.begin() + ptrdiff_t(gap_ + glen_));
    else if (i > gap_) std::copy(v_.begin() + ptrdiff_t(gap_ + glen_), v_.begin() + ptrdiff_t(i + glen_), v_.begin() + ptrdiff_t(gap_));
    gap_ = i;
  }
  void open_gap() {   // room for more, at the gap
    const size_t n = size(), add = std::max<size_t>(16, n / 2), tail = n - gap_;
    v_.resize(v_.size() + add);
    std::copy_backward(v_.begin() + ptrdiff_t(gap_ + glen_), v_.begin() + ptrdiff_t(gap_ + glen_ + tail), v_.end());
    glen_ += add;
  }

 public:
  using value_type = PropRun;
  template <bool Const>
  class Iter {
    using Owner = std::conditional_t<Const, const RunVec, RunVec>;
    Owner* o_ = nullptr;
    size_t i_ = 0;
    friend class RunVec;
    template <bool> friend class Iter;

   public:
    using iterator_category = std::random_access_iterator_tag;
    using value_type = PropRun;
    using difference_type = ptrdiff_t;
    using reference = std::conditional_t<Const, const PropRun&, PropRun&>;
    using pointer = std::conditional_t<Const, const PropRun*, PropRun*>;
    Iter() = default;
    Iter(Owner* o, size_t i) : o_(o), i_(i) {}
    template <bool C2>
      requires(Const && !C2)
    Iter(const Iter<C2>& other) : o_(other.o_), i_(other.i_) {}
    reference operator*() const { return (*o_)[i_]; }
    pointer operator->() const { return &(*o_)[i_]; }
    reference operator[](difference_type n) const { return (*o_)[size_t(ptrdiff_t(i_) + n)]; }
    Iter& operator++() { ++i_; return *this; }
    Iter operator++(int) { Iter t = *this; ++i_; return t; }
    Iter& operator--() { --i_; return *this; }
    Iter operator--(int) { Iter t = *this; --i_; return t; }
    Iter& operator+=(difference_type n) { i_ = size_t(ptrdiff_t(i_) + n); return *this; }
    Iter& operator-=(difference_type n) { i_ = size_t(ptrdiff_t(i_) - n); return *this; }
    friend Iter operator+(Iter a, difference_type n) { return a += n; }
    friend Iter operator+(difference_type n, Iter a) { return a += n; }
    friend Iter operator-(Iter a, difference_type n) { return a -= n; }
    friend difference_type operator-(const Iter& a, const Iter& b) { return ptrdiff_t(a.i_) - ptrdiff_t(b.i_); }
    friend bool operator==(const Iter& a, const Iter& b) { return a.i_ == b.i_; }
    friend auto operator<=>(const Iter& a, const Iter& b) { return a.i_ <=> b.i_; }
  };
  using iterator = Iter<false>;
  using const_iterator = Iter<true>;

  RunVec() = default;
  RunVec(std::initializer_list<PropRun> l) : v_(l), gap_(l.size()) {}
  RunVec& operator=(std::initializer_list<PropRun> l) {
    v_.assign(l);
    gap_ = v_.size(), glen_ = 0, pend_ = kNone, pend_n_ = 0;
    return *this;
  }

  [[nodiscard]] size_t size() const { return v_.size() - glen_; }
  [[nodiscard]] bool empty() const { return v_.size() == glen_; }
  PropRun& operator[](size_t i) {
    if (i >= pend_) [[unlikely]] settle_to(i);
    return v_[phys(i)];
  }
  const PropRun& operator[](size_t i) const {
    if (i >= pend_) [[unlikely]] settle_to(i);
    return v_[phys(i)];
  }
  /// The Ith run as it is, read without correcting those before it (a search looks at runs all over).
  [[nodiscard]] PropRun peek(size_t i) const {
    PropRun r = v_[phys(i)];
    if (i >= pend_) r.start += pend_n_, r.end += pend_n_;
    return r;
  }
  /// The first run that ends after P; that ends at P or after; that starts at P or after.
  [[nodiscard]] size_t first_end_after(int64_t p) const {
    size_t lo = 0, hi = size();
    while (lo < hi) { const size_t mid = lo + (hi - lo) / 2; if (peek(mid).end > p) hi = mid; else lo = mid + 1; }
    return lo;
  }
  [[nodiscard]] size_t first_end_from(int64_t p) const {
    size_t lo = 0, hi = size();
    while (lo < hi) { const size_t mid = lo + (hi - lo) / 2; if (peek(mid).end >= p) hi = mid; else lo = mid + 1; }
    return lo;
  }
  [[nodiscard]] size_t first_start_from(int64_t p) const {
    size_t lo = 0, hi = size();
    while (lo < hi) { const size_t mid = lo + (hi - lo) / 2; if (peek(mid).start >= p) hi = mid; else lo = mid + 1; }
    return lo;
  }
  /// Each run's properties (what a collection marks): their places don't matter.
  template <class F>
  void each_plist(F f) const {
    for (size_t k = 0; k < gap_; ++k) f(v_[k].plist);
    for (size_t k = gap_ + glen_; k < v_.size(); ++k) f(v_[k].plist);
  }
  PropRun& front() { return (*this)[0]; }
  PropRun& back() { return (*this)[size() - 1]; }
  const PropRun& back() const { return (*this)[size() - 1]; }
  iterator begin() { return {this, 0}; }
  iterator end() { return {this, size()}; }
  const_iterator begin() const { return {this, 0}; }
  const_iterator end() const { return {this, size()}; }
  std::reverse_iterator<const_iterator> rbegin() const { return std::reverse_iterator<const_iterator>(end()); }
  std::reverse_iterator<const_iterator> rend() const { return std::reverse_iterator<const_iterator>(begin()); }

  void clear() { v_.clear(); gap_ = glen_ = 0, pend_ = kNone, pend_n_ = 0; }
  void reserve(size_t) {}
  iterator insert(const_iterator at, const PropRun& r) {
    const size_t i = at.i_;
    if (pend_ != kNone) {   // (what is put in says where it really is: so must the runs before it)
      if (i > pend_) settle_to(i - 1);
      if (pend_ != kNone) ++pend_;
    }
    move_gap(i);
    if (glen_ == 0) open_gap();
    v_[gap_++] = r;
    --glen_;
    return {this, i};
  }
  void push_back(const PropRun& r) { insert(end(), r); }
  iterator erase(const_iterator first, const_iterator last) {
    const size_t a = first.i_, b = last.i_;
    if (b > a) {
      move_gap(a);
      glen_ += b - a;
      if (pend_ != kNone) {
        if (b <= pend_) pend_ -= b - a;
        else if (a < pend_) pend_ = a;
        if (pend_ >= size()) pend_ = kNone, pend_n_ = 0;
      }
    }
    return {this, a};
  }
  iterator erase(const_iterator at) { return erase(at, at + 1); }
  /// The runs [LO, HI) are WITH now, and those after them N characters further along.
  void splice(size_t lo, size_t hi, const std::vector<PropRun>& with, int64_t n) {
    if (lo > 0) (void)(*this)[lo - 1];   // (those before it say where they are)
    erase(begin() + ptrdiff_t(lo), begin() + ptrdiff_t(hi));
    size_t i = lo;
    for (const PropRun& r : with) insert(begin() + ptrdiff_t(i++), r);
    shift_from(i, n);
  }
  void resize(size_t n) { if (n < size()) erase(begin() + ptrdiff_t(n), end()); }
  /// Move every run from the Ith on by N characters (text came or went before them).
  void shift_from(size_t i, int64_t n) {
    if (i >= size() || n == 0) return;
    if (pend_ == kNone) { pend_ = i, pend_n_ = n; return; }
    // The place they are behind from goes with the change, as the gap does: the runs
    // between the two are corrected, or are behind now too. (It used to stay at the
    // later one: a hundred thousand lines undone from the last up went over more runs each.)
    const int64_t between = i >= pend_ ? pend_n_ : -pend_n_;
    for (size_t k = std::min(i, pend_), hi = std::max(i, pend_); k < hi; ++k) {
      PropRun& r = v_[phys(k)];
      r.start += between, r.end += between;
    }
    pend_ = i;
    pend_n_ += n;
    if (pend_n_ == 0) pend_ = kNone;
  }
};
template <class Pred>
size_t erase_if(RunVec& v, Pred pred) {
  const auto it = std::remove_if(v.begin(), v.end(), pred);
  const size_t n = size_t(v.end() - it);
  v.erase(it, v.end());
  return n;
}

struct PropList {
  RunVec runs;

  bool empty() const { return runs.empty(); }
  int64_t index_at(int64_t pos) const;           // run containing pos, or -1
  Value plist_at(int64_t pos) const;             // nil if none
  // LEN is the text length (needed to create the partition). Returns true
  // if anything changed. mode: 0 put/add, 1 set, 2 remove.
  bool modify(int64_t len, int64_t a, int64_t b, Value plist, int mode);
  bool add_face(int64_t len, int64_t a, int64_t b, Value prop, Value face, bool append);
  // Text edits. Insert of n chars at pos; `inherit` applies stickiness
  // (insert-and-inherit); otherwise the new text has no properties.
  void insert_gap(int64_t pos, int64_t n, bool inherit);
  void delete_range(int64_t a, int64_t b);
  PropList slice(int64_t a, int64_t b) const;     // [a,b) shifted to 0
  // Apply OTHER's runs at OFFSET with set semantics (inserting a string).
  void graft(int64_t len, const PropList& other, int64_t offset, bool merge = false);

  Value to_flat() const;                          // (S E PLIST ...) non-nil runs only
  static PropList from_flat(Value flat, int64_t len);
  void trace(Tracer& t) const;

 private:
  void ensure(int64_t len);
  void split_at(int64_t pos);
};

// Emacs's intervals_equal: same properties with `eq' values, any order.
bool plists_equal(Value a, Value b);
Value plist_lookup(Value plist, Value prop, bool* found);
Value sticky_plist(Value left, Value right);   // what text put in between the two inherits
// Property lookup through `category', `char-property-alias-alist' and
// `default-text-properties', like Emacs's textget.
Value textget(Value plist, Value prop);

// String properties live in String::plist in flat form.
PropList string_props(Value s);
void set_string_props(Value s, const PropList& p);

// Buffer properties (BufferObj::props) use 0-based indices.
PropList& buffer_props(BufferObj* b);
void notify_prop_change(BufferObj* b, int64_t start1, int64_t end1);   // 1-based

}  // namespace el
