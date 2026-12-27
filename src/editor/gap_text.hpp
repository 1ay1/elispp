// editor/gap_text.hpp — a buffer's characters, with a gap where the typing is.
//
// One array held the text: a letter typed in the middle of a 23 MB file moved
// 46 MB to make room (8 ms a key, before anything looked at it). Here the room
// is already there. The array has an unused stretch, the gap, and it sits
// where the last change was: typing fills it, deleting widens it, and only a
// change somewhere else moves text (as much as lies between the two places).
//
// Readers index it like a string (operator[]), or take it in its two
// stretches (first(), second(), view()). data() gives one stretch, by moving
// the gap to the end: right for the rare whole-text reader (a dump, a
// compare), wrong on the path of a key.
#pragma once
#include <algorithm>
#include <cstddef>
#include <cstring>
#include <string>
#include <string_view>

namespace el {

// Characters [0, size()) in up to two stretches, read by index. A unibyte
// buffer's bytes 0x80..0xFF read as raw-byte characters when `raw` is set
// (regex-emacs.c), with no copy of the text made for it.
struct TextView {
  const char32_t* a = nullptr;    // [0, na)
  const char32_t* bm = nullptr;   // [na, n), as bm[i]
  size_t na = 0, n = 0;
  char32_t raw = 0;               // added to 0x80..0xFF (0x3FFF00 for a unibyte buffer)
  TextView() = default;
  TextView(std::u32string_view v) : a(v.data()), bm(v.data()), na(v.size()), n(v.size()) {}
  TextView(const std::u32string& v) : TextView(std::u32string_view(v)) {}
  TextView(std::u32string_view first, std::u32string_view second)
      : a(first.data()), bm(second.data() - first.size()), na(first.size()), n(first.size() + second.size()) {}
  [[nodiscard]] size_t size() const { return n; }
  [[nodiscard]] bool empty() const { return n == 0; }
  [[nodiscard]] char32_t operator[](size_t i) const {
    const char32_t c = (i < na ? a : bm)[i];
    return raw != 0 && c - 0x80u < 0x80u ? c + raw : c;
  }
  // The stretch that holds I, as [*from, *to) of indexes, at T[i].
  [[nodiscard]] const char32_t* stretch(size_t i, size_t* from, size_t* to) const {
    if (i < na) { *from = 0; *to = na; return a; }
    *from = na; *to = n;
    return bm;
  }
};

class GapText {
 public:
  static constexpr size_t npos = static_cast<size_t>(-1);

  GapText() = default;
  [[nodiscard]] size_t size() const { return s_.size() - glen_; }
  [[nodiscard]] bool empty() const { return s_.size() == glen_; }
  [[nodiscard]] size_t capacity() const { return s_.capacity() - glen_; }
  [[nodiscard]] char32_t operator[](size_t i) const { return s_[i + (i >= gap_ ? glen_ : 0)]; }
  [[nodiscard]] char32_t& operator[](size_t i) { return s_[i + (i >= gap_ ? glen_ : 0)]; }

  [[nodiscard]] std::u32string_view first() const { return {s_.data(), gap_}; }
  [[nodiscard]] std::u32string_view second() const { return {s_.data() + gap_ + glen_, s_.size() - gap_ - glen_}; }
  // [from, to) for an indexed reader.
  [[nodiscard]] TextView view(size_t from, size_t to) const {
    if (to <= gap_) return TextView(std::u32string_view(s_.data() + from, to - from));
    if (from >= gap_) return TextView(std::u32string_view(s_.data() + glen_ + from, to - from));
    return TextView(std::u32string_view(s_.data() + from, gap_ - from),
                    std::u32string_view(s_.data() + gap_ + glen_, to - gap_));
  }
  [[nodiscard]] TextView view() const { return view(0, size()); }

  // [pos, pos + n) as one stretch: the text's own where the gap is not inside
  // it, else a copy in TMP.
  [[nodiscard]] std::u32string_view slice(size_t pos, size_t n, std::u32string& tmp) const {
    if (pos + n <= gap_) return {s_.data() + pos, n};
    if (pos >= gap_) return {s_.data() + glen_ + pos, n};
    tmp.resize(n);
    copy(pos, n, tmp.data());
    return tmp;
  }
  void copy(size_t pos, size_t n, char32_t* out) const {
    if (n == 0) return;
    if (pos + n <= gap_) { std::memcpy(out, s_.data() + pos, n * sizeof(char32_t)); return; }
    if (pos >= gap_) { std::memcpy(out, s_.data() + glen_ + pos, n * sizeof(char32_t)); return; }
    const size_t head = gap_ - pos;
    std::memcpy(out, s_.data() + pos, head * sizeof(char32_t));
    std::memcpy(out + head, s_.data() + gap_ + glen_, (n - head) * sizeof(char32_t));
  }
  // F(const char32_t* p, size_t count) over [pos, pos + n), a stretch at a time, in order.
  template <class F> void each(size_t pos, size_t n, F&& f) const {
    if (n == 0) return;
    if (pos + n <= gap_) { f(s_.data() + pos, n); return; }
    if (pos >= gap_) { f(s_.data() + glen_ + pos, n); return; }
    f(s_.data() + pos, gap_ - pos);
    f(s_.data() + gap_ + glen_, pos + n - gap_);
  }
  [[nodiscard]] std::u32string substr(size_t pos, size_t n = npos) const {
    n = std::min(n, size() - pos);
    std::u32string out(n, U'\0');
    copy(pos, n, out.data());
    return out;
  }

  // All of it in one stretch. Moves everything after the gap (see the top).
  [[nodiscard]] const char32_t* data() const { move_gap(size()); return s_.data(); }
  [[nodiscard]] std::u32string_view whole() const { return {data(), size()}; }

  void insert(size_t pos, std::u32string_view ins) {
    const size_t n = ins.size();
    if (n == 0) return;
    if (n > glen_) grow(n);
    move_gap(pos);
    std::memcpy(s_.data() + gap_, ins.data(), n * sizeof(char32_t));
    gap_ += n;
    glen_ -= n;
  }
  void erase(size_t pos, size_t n) {
    n = std::min(n, size() - pos);
    if (n == 0) return;
    if (pos + n < gap_) move_gap(pos + n);     // the stretch ends before the gap: bring the gap to its end
    else if (pos > gap_) move_gap(pos);        // it begins after: to its start
    gap_ = pos;                                // (else it lies around the gap already)
    glen_ += n;
    if (glen_ > (size_t(1) << 20) && glen_ > 2 * size()) shrink();
  }
  void replace(size_t pos, size_t n, std::u32string_view with) {
    erase(pos, n);
    insert(pos, with);
  }
  void clear() {
    if (s_.capacity() > (size_t(1) << 20)) std::u32string().swap(s_);
    else s_.clear();
    gap_ = glen_ = 0;
  }
  void assign(const char32_t* p, size_t n) {
    s_.assign(p, n);
    gap_ = n;
    glen_ = 0;
  }
  // A text made elsewhere becomes this one, not copied: what room it has
  // past its end is the gap.
  GapText& operator=(std::u32string&& s) {
    s_ = std::move(s);
    gap_ = s_.size();
    glen_ = 0;
    return *this;
  }
  void reserve(size_t n) {
    if (n > size() + glen_) grow(n - size());
  }

 private:
  // The text with the gap in it: [gap_, gap_ + glen_) is nobody's.
  mutable std::u32string s_;
  mutable size_t gap_ = 0;
  size_t glen_ = 0;

  void move_gap(size_t to) const {
    if (to == gap_) return;
    if (glen_ != 0) {
      char32_t* p = s_.data();
      if (to < gap_) std::memmove(p + to + glen_, p + to, (gap_ - to) * sizeof(char32_t));
      else std::memmove(p + gap_, p + gap_ + glen_, (to - gap_) * sizeof(char32_t));
    }
    gap_ = to;
  }
  // Room for NEED more characters, and for the typing after them.
  void grow(size_t need) {
    const size_t n = size();
    move_gap(n);
    const size_t room = need + std::max<size_t>(256, n / 16);
    s_.resize(n + room);   // within a file's spare capacity when it has just been read: no copy
    glen_ = room;
  }
  void shrink() {
    const size_t n = size();
    move_gap(n);
    s_.resize(n + std::max<size_t>(256, n / 16));
    s_.shrink_to_fit();
    glen_ = s_.size() - n;
  }
};

}  // namespace el
