// prims/mbcodec.hpp — multibyte coding-system codecs (see mbcodec.cpp).
#pragma once
#include <string>
#include <string_view>
#include <utility>
#include <vector>
#include "core/value.hpp"

namespace el {

struct Charset;

// A text span decoded from a non-ASCII charset: coding.c produce_charset
// puts a `charset' text property on it.
struct CharsetRun {
  int64_t from, to;
  Value charset;
};

// The resolved parameters of a multibyte coding system.
struct MbCoding {
  std::vector<Charset*> charsets;   // the coding's :charset-list, in order
  std::vector<Charset*> ordered;    // same, in charset priority order (encoding)
  // iso-2022
  Charset* initial[4] = {nullptr, nullptr, nullptr, nullptr};
  std::vector<std::pair<Charset*, int>> requests;
  int reg94 = 0, reg96 = 0;
  int64_t flags = 0;
  bool ascii_compatible = false;
  bool any_iso_charset = false;     // charset list is every ISO-2022 charset
  // charset-type: first-byte -> candidate charsets (smaller dimension first)
  std::vector<Charset*> valids[256];

  Charset* char_charset(int64_t ch, int64_t* code) const;
  int request_reg(Charset* cs) const;
};

void decode_iso_2022(const MbCoding& c, std::string_view in, std::vector<int64_t>& out, std::vector<CharsetRun>& runs);
// PREFERRED (empty, or one entry per char) holds the charset named by a
// `charset' text property, tried first (coding.c preferred_charset_id).
void encode_iso_2022(const MbCoding& c, const std::vector<int64_t>& chars, std::string& out, int eol,
                     const std::vector<Charset*>& preferred);
void decode_sjis(const MbCoding& c, std::string_view in, std::vector<int64_t>& out, std::vector<CharsetRun>& runs);
void encode_sjis(const MbCoding& c, const std::vector<int64_t>& chars, std::string& out);
void decode_big5(const MbCoding& c, std::string_view in, std::vector<int64_t>& out, std::vector<CharsetRun>& runs);
void encode_big5(const MbCoding& c, const std::vector<int64_t>& chars, std::string& out);
void decode_charset_mb(const MbCoding& c, std::string_view in, std::vector<int64_t>& out, std::vector<CharsetRun>& runs);
void encode_charset_mb(const MbCoding& c, const std::vector<int64_t>& chars, std::string& out);
void decode_emacs_mule(const MbCoding& c, std::string_view in, std::vector<int64_t>& out, std::vector<CharsetRun>& runs);
void encode_emacs_mule(const MbCoding& c, const std::vector<int64_t>& chars, std::string& out,
                       const std::vector<Charset*>& preferred);

}  // namespace el
