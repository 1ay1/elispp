// chars.hpp — Emacs internal character encoding.
// Chars 0..0x10FFFF are UTF-8; 0x110000..0x3FFF7F use 4–5 byte extended
// forms; raw bytes 0x3FFF80..0x3FFFFF encode as C0/C1 + continuation.
#pragma once
#include <cstdint>
#include <string>
#include <string_view>

namespace el {

constexpr int MAX_UNICODE_CHAR = 0x10FFFF;
constexpr int MAX_5_BYTE_CHAR = 0x3FFF7F;
constexpr int BYTE8_BASE = 0x3FFF00;  // raw byte b (0x80..0xFF) = BYTE8_BASE + b

inline bool char_byte8_p(int64_t c) { return c > MAX_5_BYTE_CHAR; }
inline int byte8_to_char(int b) { return BYTE8_BASE + b; }
inline int char_to_byte8(int64_t c) { return int(c - BYTE8_BASE); }

inline int char_bytes(int64_t c) {
  if (c < 0x80) return 1;
  if (c < 0x800) return 2;
  if (c < 0x10000) return 3;
  if (c < 0x200000) return 4;
  if (c <= MAX_5_BYTE_CHAR) return 5;
  return 2;  // raw byte
}

inline int char_string(int64_t c, uint8_t* p) {
  if (c < 0x80) { p[0] = uint8_t(c); return 1; }
  if (c < 0x800) { p[0] = 0xC0 | (c >> 6); p[1] = 0x80 | (c & 0x3F); return 2; }
  if (c < 0x10000) { p[0] = 0xE0 | (c >> 12); p[1] = 0x80 | ((c >> 6) & 0x3F); p[2] = 0x80 | (c & 0x3F); return 3; }
  if (c < 0x200000) {
    p[0] = 0xF0 | (c >> 18); p[1] = 0x80 | ((c >> 12) & 0x3F);
    p[2] = 0x80 | ((c >> 6) & 0x3F); p[3] = 0x80 | (c & 0x3F); return 4;
  }
  if (c <= MAX_5_BYTE_CHAR) {
    p[0] = 0xF8; p[1] = 0x80 | ((c >> 18) & 0x0F); p[2] = 0x80 | ((c >> 12) & 0x3F);
    p[3] = 0x80 | ((c >> 6) & 0x3F); p[4] = 0x80 | (c & 0x3F); return 5;
  }
  int b = char_to_byte8(c);
  p[0] = 0xC0 | ((b >> 6) & 1); p[1] = 0x80 | (b & 0x3F); return 2;
}

inline void append_char(std::string& s, int64_t c) {
  uint8_t buf[5]; int n = char_string(c, buf);
  s.append(reinterpret_cast<char*>(buf), n);
}

// N characters at T in the internal encoding: how many bytes, and the bytes
// themselves written at O (returns where they end). ASCII, which is most of
// any file, goes sixteen characters at a step.
inline size_t chars_bytes(const char32_t* t, size_t n) {
  size_t bytes = n, i = 0;
  while (i < n) {
    while (i + 16 <= n) {
      char32_t any = 0;
      for (size_t k = 0; k < 16; ++k) any |= t[i + k];
      if (any >= 0x80) break;
      i += 16;
    }
    for (const size_t end = i + 16 < n ? i + 16 : n; i < end; ++i)
      if (t[i] >= 0x80) bytes += size_t(char_bytes(int64_t(t[i]))) - 1;
  }
  return bytes;
}
inline uint8_t* chars_encode(const char32_t* t, size_t n, uint8_t* o) {
  size_t i = 0;
  while (i < n) {
    while (i + 16 <= n) {
      char32_t any = 0;
      for (size_t k = 0; k < 16; ++k) any |= t[i + k];
      if (any >= 0x80) break;
      for (size_t k = 0; k < 16; ++k) o[k] = uint8_t(t[i + k]);
      o += 16;
      i += 16;
    }
    for (const size_t end = i + 16 < n ? i + 16 : n; i < end; ++i) {
      if (t[i] < 0x80) *o++ = uint8_t(t[i]);
      else o += char_string(int64_t(t[i]), o);
    }
  }
  return o;
}

// (of ASCII, a byte each)
inline size_t chars_bytes(const char*, size_t n) { return n; }
inline uint8_t* chars_encode(const char* t, size_t n, uint8_t* o) {
  std::memcpy(o, t, n);
  return o + n;
}

// Decode one char from a multibyte string; advances *len.
inline int64_t string_char(const uint8_t* p, int* len) {
  uint8_t c = p[0];
  if (c < 0x80) { *len = 1; return c; }
  if ((c & 0xE0) == 0xC0) {
    *len = 2;
    if (c < 0xC2) return byte8_to_char(0x80 | ((c & 1) << 6) | (p[1] & 0x3F));
    return ((c & 0x1F) << 6) | (p[1] & 0x3F);
  }
  if ((c & 0xF0) == 0xE0) { *len = 3; return ((c & 0x0F) << 12) | ((p[1] & 0x3F) << 6) | (p[2] & 0x3F); }
  if ((c & 0xF8) == 0xF0) {
    *len = 4; return ((c & 0x07) << 18) | ((p[1] & 0x3F) << 12) | ((p[2] & 0x3F) << 6) | (p[3] & 0x3F);
  }
  *len = 5;
  return ((p[1] & 0x0F) << 18) | ((p[2] & 0x3F) << 12) | ((p[3] & 0x3F) << 6) | (p[4] & 0x3F);
}

inline int head_len(uint8_t c) {
  if (c < 0x80) return 1;
  if ((c & 0xE0) == 0xC0) return 2;
  if ((c & 0xF0) == 0xE0) return 3;
  if ((c & 0xF8) == 0xF0) return 4;
  return 5;
}

// Count chars in a byte sequence known to be valid internal encoding.
inline int64_t count_chars(const uint8_t* p, int64_t nbytes) {
  int64_t n = 0;
  for (int64_t i = 0; i < nbytes; i += head_len(p[i])) ++n;
  return n;
}

// Validate/normalize arbitrary bytes as multibyte; invalid bytes become raw-byte chars.
std::string bytes_to_multibyte(std::string_view in, bool* any_nonascii);
bool valid_multibyte(std::string_view in);

}  // namespace el
