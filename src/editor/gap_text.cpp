#include "editor/gap_text.hpp"

#include "core/parallel.hpp"

namespace el {

void GapText::copy_held(size_t pos, size_t need) {
  const auto was = std::move(held_);
  held_.reset();
  const size_t n = was->size();
  if (was.use_count() == 1) {   // nobody reads it any more
    std::atomic_thread_fence(std::memory_order_acquire);
    b_ = std::move(const_cast<std::string&>(*was));
    in_b();
    return;
  }
  // (room for a first change, not for a sixteenth more text: that is made, by reserve(), for who goes on)
  const size_t more = need + std::clamp<size_t>(n / 16, 256, 1 << 20);
  b_.resize_and_overwrite(n + more, [&](char* o, size_t all) {
    const size_t pieces = pieces_of(n, 1 << 20);
    at_once(pieces, [&](size_t k) {
      const size_t from = n / pieces * k, to = k + 1 == pieces ? n : n / pieces * (k + 1), cut = std::clamp(pos, from, to);
      copy_chars(was->data() + from, cut - from, o + from);
      copy_chars(was->data() + cut, to - cut, o + cut + more);
    });
    std::fill(o + pos, o + pos + more, '\0');
    return all;
  });
  in_b();
  gap_ = pos;
  glen_ = more;
}

void GapText::widen(size_t need) {
  const size_t n = size(), more = need + std::max<size_t>(256, n / 16);
  std::u32string wide;
  wide.resize_and_overwrite(n + more, [&](char32_t* o, size_t all) {
    const size_t pieces = pieces_of(n, 1 << 20);
    at_once(pieces, [&](size_t k) {
      const size_t from = n / pieces * k, to = k + 1 == pieces ? n : n / pieces * (k + 1);
      copy(from, to - from, o + from);
    });
    std::fill(o + n, o + all, U'\0');
    return all;
  });
  const size_t bare_from = bare_from_, bare_to = bare_to_;
  release();
  bare_from_ = bare_from, bare_to_ = bare_to;
  s_ = std::move(wide);
  thin_ = false;
  gap_ = n;
  glen_ = more;
}

}  // namespace el
