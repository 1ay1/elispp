// core/parallel.hpp — one long piece of work done as a few at the same time.
#pragma once
#include <algorithm>
#include <atomic>
#include <cstddef>
#include <string_view>
#include <thread>
#include <vector>

namespace el {

// How many pieces a work of SIZE is worth cutting into, none smaller than LEAST.
inline size_t pieces_of(size_t size, size_t least) {
  return std::clamp<size_t>(size / least, 1, std::clamp(std::thread::hardware_concurrency(), 1u, 8u));
}

// f(0) ... f(n - 1) at the same time; back when all of them are done. (None may run Lisp or allocate from its heap.)
template <class F> void at_once(size_t n, F&& f) {
  std::vector<std::jthread> others;
  for (size_t i = 1; i < n; ++i) others.emplace_back([&f, i] { f(i); });
  f(size_t{0});
}

// Where N pieces of TEXT begin, each at a character's first byte, and its end.
inline std::vector<size_t> cut_text(std::string_view text, size_t n) {
  std::vector<size_t> from(n + 1, 0);
  for (size_t k = 1; k < n; ++k) {
    size_t i = std::max(from[k - 1], text.size() / n * k);
    while (i < text.size() && (static_cast<unsigned char>(text[i]) & 0xC0) == 0x80) ++i;
    from[k] = i;
  }
  from[n] = text.size();
  return from;
}

// Is TEXT what every way to read a file leaves as it is: ASCII, with no NUL, no escape and no CR in it?
inline bool plain_text(std::string_view text) {
  const char* p = text.data();
  size_t n = text.size();
  const auto odd = [](unsigned char c) { return static_cast<unsigned char>((c >= 0x80) | (c == 0) | (c == 0x1B) | (c == '\r')); };
  for (; n >= 256; p += 256, n -= 256) {
    unsigned char any = 0;
    for (size_t k = 0; k < 256; ++k) any = static_cast<unsigned char>(any | odd(static_cast<unsigned char>(p[k])));
    if (any) return false;
  }
  for (; n > 0; ++p, --n) if (odd(static_cast<unsigned char>(*p))) return false;
  return true;
}

// Is F true of any piece of TEXT (all of it, when it is short)?
template <class F> bool any_piece(std::string_view text, F&& f) {
  const size_t n = pieces_of(text.size(), 1 << 20);
  if (n == 1) return f(text);
  const std::vector<size_t> from = cut_text(text, n);
  std::atomic<bool> hit = false;
  at_once(n, [&](size_t k) {
    if (f(text.substr(from[k], from[k + 1] - from[k]))) hit.store(true, std::memory_order_relaxed);
  });
  return hit.load();
}

}  // namespace el
