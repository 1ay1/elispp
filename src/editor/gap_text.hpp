// editor/gap_text.hpp — a buffer's characters, with a gap where the typing is.
//
// One array held the text: a letter typed in the middle of a 23 MB file moved
// 46 MB to make room (8 ms a key, before anything looked at it). Here the room
// is already there. The array has an unused stretch, the gap, and it sits
// where the last change was: typing fills it, deleting widens it, and only a
// change somewhere else moves text (as much as lies between the two places).
//
// Nearly every text is ASCII and nothing else: it is kept a byte a character
// (`thin`), and is then its own UTF-8 too. The first character that is not
// makes all of it four bytes each, which it stays till it is emptied.
//
// A thin text nothing has changed yet can be held by others too (shared()):
// what draws it and what parses it read the same bytes, and the first change
// copies them, with the gap where that change is.
//
// Readers index it like a string (operator[]), or take it in its stretches,
// each of `const char` or of `const char32_t` (each(), TextView::stretch()).
#pragma once
#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <cwchar>
#include <memory>
#include <string>
#include <string_view>
#include <type_traits>

namespace el {

// Is every one of the N characters at T ASCII?
inline bool all_ascii(const char32_t* t, size_t n) {
  size_t i = 0;
  for (; i + 64 <= n; i += 64) {
    char32_t any = 0;
    for (size_t k = 0; k < 64; ++k) any |= t[i + k];
    if (any >= 0x80) return false;
  }
  for (; i < n; ++i) if (t[i] >= 0x80) return false;
  return true;
}
inline bool all_ascii(const char* t, size_t n) {
  size_t i = 0;
  for (; i + 64 <= n; i += 64) {
    unsigned char any = 0;
    for (size_t k = 0; k < 64; ++k) any = static_cast<unsigned char>(any | static_cast<unsigned char>(t[i + k]));
    if (any >= 0x80) return false;
  }
  for (; i < n; ++i) if (static_cast<unsigned char>(t[i]) >= 0x80) return false;
  return true;
}
// The newlines among the N characters at T (in sums of the characters' own width: a register holds more of them).
template <class C> size_t count_newlines(const C* t, size_t n) {
  using Sum = std::conditional_t<sizeof(C) == 1, unsigned char, uint32_t>;
  size_t all = 0, i = 0;
  for (; i + 128 <= n; i += 128) {
    Sum some = 0;
    for (size_t k = 0; k < 128; ++k) some = static_cast<Sum>(some + Sum(t[i + k] == C('\n')));
    all += some;
  }
  for (; i < n; ++i) all += t[i] == C('\n');
  return all;
}
// N characters from one kind of text to another (to bytes: only ASCII).
template <class From, class To> void copy_chars(const From* from, size_t n, To* to) {
  if constexpr (std::is_same_v<From, To>) { if (n) std::memcpy(to, from, n * sizeof(To)); }
  else for (size_t i = 0; i < n; ++i) to[i] = static_cast<To>(from[i]);
}

// Characters [0, size()) in up to two stretches, read by index. A unibyte
// buffer's bytes 0x80..0xFF read as raw-byte characters when `raw` is set
// (regex-emacs.c), with no copy of the text made for it.
struct TextView {
  const void* a = nullptr;    // [0, na)
  const void* bm = nullptr;   // [na, n), as bm[i]
  size_t na = 0, n = 0;
  char32_t raw = 0;           // added to 0x80..0xFF (0x3FFF00 for a unibyte buffer)
  bool thin = false;          // of bytes, each an ASCII character
  TextView() = default;
  TextView(std::u32string_view v) : a(v.data()), bm(v.data()), na(v.size()), n(v.size()) {}
  TextView(const std::u32string& v) : TextView(std::u32string_view(v)) {}
  template <class C> TextView(std::basic_string_view<C> first, std::basic_string_view<C> second)
      : a(first.data()), bm(second.data() - first.size()), na(first.size()), n(first.size() + second.size()), thin(sizeof(C) == 1) {}
  [[nodiscard]] size_t size() const { return n; }
  [[nodiscard]] bool empty() const { return n == 0; }
  [[nodiscard]] char32_t operator[](size_t i) const {
    const void* p = i < na ? a : bm;
    if (thin) return static_cast<const unsigned char*>(p)[i];
    const char32_t c = static_cast<const char32_t*>(p)[i];
    return raw != 0 && c - 0x80u < 0x80u ? c + raw : c;
  }
  // f(t, from, to) of the stretch that holds I: its characters are t[from] up to t[to].
  template <class F> decltype(auto) stretch(size_t i, F&& f) const {
    const void* p = i < na ? a : bm;
    const size_t from = i < na ? 0 : na, to = i < na ? na : n;
    return thin ? f(static_cast<const char*>(p), from, to) : f(static_cast<const char32_t*>(p), from, to);
  }
};

class GapText {
  // f(the string it lies in), to change it (after own(), which see); f(its characters), to read.
  template <class F> void change(F&& f) {
    if (thin_) { f(b_); in_b(); }
    else f(s_);
  }
  template <class F> decltype(auto) on(F&& f) const { return thin_ ? f(t_) : f(s_.data()); }

 public:
  static constexpr size_t npos = static_cast<size_t>(-1);

  GapText() = default;
  GapText(GapText&& o) noexcept { *this = std::move(o); }
  GapText& operator=(GapText&& o) noexcept {
    if (this == &o) return *this;
    b_ = std::move(o.b_), s_ = std::move(o.s_), held_ = std::move(o.held_);
    thin_ = o.thin_, gap_ = o.gap_, glen_ = o.glen_, bare_from_ = o.bare_from_, bare_to_ = o.bare_to_;
    if (held_) t_ = held_->data(), tn_ = held_->size(); else in_b();
    o.release();
    return *this;
  }
  [[nodiscard]] size_t size() const { return room() - glen_; }
  [[nodiscard]] bool empty() const { return room() == glen_; }
  // Is it ASCII, and a byte a character?
  [[nodiscard]] bool thin() const { return thin_; }
  [[nodiscard]] char32_t operator[](size_t i) const {
    i += i >= gap_ ? glen_ : 0;
    return thin_ ? static_cast<unsigned char>(t_[i]) : s_[i];
  }
  void put(size_t i, char32_t c) {
    if (thin_ && c >= 0x80) widen(0);
    own(i, 0);
    const size_t at = i + (i >= gap_ ? glen_ : 0);
    if (thin_) b_[at] = static_cast<char>(c); else s_[at] = c;
    if (c == U'\n') bare_cut(i, i + 1);
  }

  // [from, to) for an indexed reader.
  [[nodiscard]] TextView view(size_t from, size_t to) const {
    return on([&]<class C>(const C* p) {
      using View = std::basic_string_view<C>;
      if (to <= gap_) return TextView(View(p + from, to - from), View(p + to, 0));
      if (from >= gap_) return TextView(View(p + glen_ + from, to - from), View(p + glen_ + to, 0));
      return TextView(View(p + from, gap_ - from), View(p + gap_ + glen_, to - gap_));
    });
  }
  [[nodiscard]] TextView view() const { return view(0, size()); }

  // [pos, pos + n) as one stretch: the text's own where it is wide and the gap
  // is not inside it, else a copy in TMP.
  [[nodiscard]] std::u32string_view slice(size_t pos, size_t n, std::u32string& tmp) const {
    if (!thin_ && pos + n <= gap_) return {s_.data() + pos, n};
    if (!thin_ && pos >= gap_) return {s_.data() + glen_ + pos, n};
    tmp.resize(n);
    copy(pos, n, tmp.data());
    return tmp;
  }
  // (to bytes: of a thin text)
  template <class C> void copy(size_t pos, size_t n, C* out) const {
    each(pos, n, [&](const auto* p, size_t k) { copy_chars(p, k, out); out += k; });
  }
  // f(p, count) over [pos, pos + n), a stretch at a time, in order.
  template <class F> void each(size_t pos, size_t n, F&& f) const {
    if (n == 0) return;
    on([&](const auto* p) {
      if (pos + n <= gap_) { f(p + pos, n); return; }
      if (pos >= gap_) { f(p + glen_ + pos, n); return; }
      f(p + pos, gap_ - pos);
      f(p + gap_ + glen_, pos + n - gap_);
    });
  }
  [[nodiscard]] std::u32string substr(size_t pos, size_t n = npos) const {
    n = std::min(n, size() - pos);
    std::u32string out(n, U'\0');
    copy(pos, n, out.data());
    return out;
  }

  // The first newline at or after FROM, before LIMIT; LIMIT when there is none.
  // In a file of one long line (minified code, a dump) this looked through
  // megabytes each time, and a command asks it many times: the last long
  // stretch found without one is remembered, through the edits made since.
  [[nodiscard]] size_t next_newline(size_t from, size_t limit) const {
    if (from >= limit) return limit;
    size_t i = from;
    if (from >= bare_from_ && from < bare_to_ && (i = bare_to_) >= limit) return limit;
    const TextView v = view();
    size_t at = limit;
    while (i < limit && at == limit)
      v.stretch(i, [&](const auto* t, size_t, size_t z) {
        z = std::min(z, limit);
        const auto* hit = newline_in(t + i, z - i);
        if (hit) at = size_t(hit - t);
        i = z;
      });
    bare_add(from, at);
    return at;
  }
  // The place after the last newline in [LIMIT, FROM), or LIMIT when there is none (*found: was there one).
  [[nodiscard]] size_t after_prev_newline(size_t from, size_t limit, bool* found) const {
    *found = false;
    if (from <= limit) return limit;
    size_t i = from;
    if (from > bare_from_ && from <= bare_to_ && (i = bare_from_) <= limit) return limit;
    const TextView v = view();
    size_t at = limit;
    while (i > limit && !*found)
      v.stretch(i - 1, [&]<class C>(const C* t, size_t a, size_t) {
        a = std::max(a, limit);
#ifdef __GLIBC__
        if constexpr (sizeof(C) == 1) {
          const void* hit = memrchr(t + a, '\n', i - a);
          i = hit ? size_t(static_cast<const C*>(hit) - t) + 1 : a;
          if (hit) { at = i; *found = true; }
          return;
        }
#endif
        constexpr size_t kBlock = 64;
        while (i - a >= kBlock) {
          bool hit = false;
          for (size_t k = i - kBlock; k < i; ++k) hit |= t[k] == '\n';
          if (hit) break;
          i -= kBlock;
        }
        while (i > a && t[i - 1] != '\n') --i;
        if (i > a) { at = i; *found = true; }
      });
    bare_add(at, from);
    return at;
  }

  template <class C> void insert(size_t pos, std::basic_string_view<C> ins) {
    const size_t n = ins.size();
    if (n == 0) return;
    if (thin_ && !all_ascii(ins.data(), n)) widen(n);
    if (pos <= bare_from_) { bare_from_ += n; bare_to_ += n; }
    else if (pos < bare_to_) {
      bare_to_ += n;
      if (n > kLong || newline_in(ins.data(), n)) bare_cut(pos, pos + n);
    }
    own(pos, n);
    if (n > glen_) grow(n);
    move_gap(pos);
    change([&](auto& s) { copy_chars(ins.data(), n, s.data() + gap_); });
    gap_ += n;
    glen_ -= n;
  }
  void insert(size_t pos, const std::u32string& ins) { insert(pos, std::u32string_view(ins)); }
  void erase(size_t pos, size_t n) {
    n = std::min(n, size() - pos);
    if (n == 0) return;
    if (n == size()) { clear(); return; }
    const auto moved = [&](size_t x) { return x <= pos ? x : x <= pos + n ? pos : x - n; };
    bare_from_ = moved(bare_from_);
    bare_to_ = moved(bare_to_);
    own(pos, 0);
    if (pos + n < gap_) move_gap(pos + n);     // the stretch ends before the gap: bring the gap to its end
    else if (pos > gap_) move_gap(pos);        // it begins after: to its start
    gap_ = pos;                                // (else it lies around the gap already)
    glen_ += n;
    if (glen_ > (size_t(1) << 20) && glen_ > 2 * size()) shrink();
  }
  template <class C> void replace(size_t pos, size_t n, std::basic_string_view<C> with) {
    erase(pos, n);
    insert(pos, with);
  }
  void replace(size_t pos, size_t n, const std::u32string& with) { replace(pos, n, std::u32string_view(with)); }
  void clear() {
    if (b_.capacity() > (size_t(1) << 20)) std::string().swap(b_);
    if (s_.capacity() > (size_t(1) << 18)) std::u32string().swap(s_);
    b_.clear(), s_.clear();
    begin(true);
  }
  // Empty, and the room given back.
  void release() {
    std::string().swap(b_);
    std::u32string().swap(s_);
    begin(true);
  }
  void assign(const char32_t* p, size_t n) { clear(); insert(0, std::u32string_view(p, n)); }
  // A text made elsewhere becomes this one, not copied: what room it has
  // past its end is the gap.
  GapText& operator=(std::u32string&& s) {
    release();
    if (all_ascii(s.data(), s.size())) {
      b_.resize_and_overwrite(s.size() + s.size() / 16 + 256, [&](char* o, size_t) { copy_chars(s.data(), s.size(), o); return s.size(); });
      begin(true);
    } else {
      s_ = std::move(s);
      begin(false);
    }
    return *this;
  }
  // (of ASCII)
  GapText& operator=(std::string&& s) {
    release();
    b_ = std::move(s);
    begin(true);
    return *this;
  }
  // The text, to be read by others as long as they like; null where it is wide, or has its gap inside it.
  [[nodiscard]] std::shared_ptr<const std::string> shared() {
    if (held_ || !thin_ || (glen_ != 0 && gap_ != size())) return held_;
    b_.resize(size());
    held_ = std::make_shared<std::string>(std::move(b_));
    b_.clear();
    t_ = held_->data(), tn_ = gap_ = held_->size();
    glen_ = 0;
    return held_;
  }

 private:
  // The text with the gap in it: [gap_, gap_ + glen_) is nobody's. In s_ when it is wide, in b_ when it is
  // thin; or in held_, with no gap, while others may be reading it. t_, tn_: the thin one's characters, wherever.
  std::string b_;
  std::u32string s_;
  std::shared_ptr<const std::string> held_;
  const char* t_ = "";
  size_t tn_ = 0;
  bool thin_ = true;
  size_t gap_ = 0;
  size_t glen_ = 0;
  // [bare_from_, bare_to_) has no newline in it (empty: none is known).
  static constexpr size_t kLong = 4096;   // shorter ones are found again as fast
  mutable size_t bare_from_ = 0, bare_to_ = 0;

  [[nodiscard]] size_t room() const { return thin_ ? tn_ : s_.size(); }
  void in_b() { t_ = b_.data(), tn_ = b_.size(); }
  void begin(bool thin) {
    held_.reset();
    in_b();
    thin_ = thin;
    gap_ = room();
    glen_ = bare_from_ = bare_to_ = 0;
  }
  // Four bytes a character from here on, with room for NEED more.
  void widen(size_t need);
  // Before a change at POS with NEED more characters: a text others hold is theirs, this one's is a copy.
  void own(size_t pos, size_t need) { if (held_) copy_held(pos, need); }
  void copy_held(size_t pos, size_t need);

  // The first newline of the N characters at T, or null (wchar_t is char32_t here: the C library's scan).
  [[nodiscard]] static const char* newline_in(const char* t, size_t n) { return n == 0 ? nullptr : static_cast<const char*>(std::memchr(t, '\n', n)); }
  [[nodiscard]] static const char32_t* newline_in(const char32_t* t, size_t n) {
    if constexpr (sizeof(wchar_t) == sizeof(char32_t)) {
      return static_cast<const char32_t*>(static_cast<const void*>(std::wmemchr(reinterpret_cast<const wchar_t*>(t), L'\n', n)));
    } else {
      const char32_t* at = std::find(t, t + n, U'\n');
      return at == t + n ? nullptr : at;
    }
  }
  // [from, to) was looked through and has none: with what it touches of the known one, or in its place when longer.
  void bare_add(size_t from, size_t to) const {
    if (from <= bare_to_ && to >= bare_from_ && bare_to_ > bare_from_) { bare_from_ = std::min(from, bare_from_); bare_to_ = std::max(to, bare_to_); }
    else if (to - from >= kLong && to - from > bare_to_ - bare_from_) { bare_from_ = from; bare_to_ = to; }
  }
  // There may be one in [from, to) now: the longer side stays.
  void bare_cut(size_t from, size_t to) {
    if (to <= bare_from_ || from >= bare_to_) return;
    const size_t left = from > bare_from_ ? from - bare_from_ : 0, right = bare_to_ > to ? bare_to_ - to : 0;
    if (left >= right) bare_to_ = bare_from_ + left; else bare_from_ = to;
  }

  void move_gap(size_t to) {
    if (to == gap_) return;
    if (glen_ != 0)
      change([&](auto& s) {
        auto* p = s.data();
        if (to < gap_) std::memmove(p + to + glen_, p + to, (gap_ - to) * sizeof *p);
        else std::memmove(p + gap_, p + gap_ + glen_, (to - gap_) * sizeof *p);
      });
    gap_ = to;
  }
  // Room for NEED more characters, and for the typing after them.
  void grow(size_t need) {
    const size_t n = size();
    move_gap(n);
    const size_t more = need + std::max<size_t>(256, n / 16);
    change([&](auto& s) { s.resize(n + more); });   // within a file's spare capacity when it has just been read: no copy
    glen_ = more;
  }
  void shrink() {
    const size_t n = size();
    move_gap(n);
    change([&](auto& s) {
      s.resize(n + std::max<size_t>(256, n / 16));
      s.shrink_to_fit();
      glen_ = s.size() - n;
    });
  }
};

}  // namespace el
