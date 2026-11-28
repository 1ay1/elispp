// prims/charset.hpp — Emacs charsets (charset.c semantics).
#pragma once
#include <memory>
#include <unordered_map>
#include <vector>
#include "core/value.hpp"

namespace el {

struct Tracer;

enum class CharsetMethod : uint8_t { Offset, Map, Subset, Superset };

struct Charset {
  Value name = Qnil, plist = Qnil;
  int64_t id = 0, dimension = 1;
  int64_t code_space[8] = {0, 255, 0, 0, 0, 0, 0, 0};   // min/max per byte, LSB first
  int64_t min_code = 0, max_code = 255;
  int64_t code_offset = 0;
  bool ascii_compatible = false, supplementary = false, unified = false;
  CharsetMethod method = CharsetMethod::Offset;
  Value map_name = Qnil, unify_map = Qnil;
  Value subset = Qnil;     // (PARENT MIN MAX OFFSET)
  Value superset = Qnil;   // list of CHARSET or (CHARSET . OFFSET)
  // Loaded lazily from etc/charsets/NAME.map: code -> char and back.
  bool map_loaded = false;
  std::unordered_map<int64_t, int64_t> decode_map, encode_map;
  bool unify_loaded = false;
  std::unordered_map<int64_t, int64_t> unify_decode, unify_encode;

  bool in_code_space(int64_t code) const;
  int64_t code_index(int64_t code) const;     // linear index in the code space
  int64_t code_count() const;
  int64_t index_to_code(int64_t idx) const;
};

Charset* find_charset(Value sym);
Charset& check_charset(Value sym);
Value decode_char(Charset& cs, int64_t code);   // nil if none
Value encode_char(Charset& cs, int64_t c);      // nil if none
Value char_charset(int64_t c, Value restriction);
void mark_charset_roots(Tracer& t);

}  // namespace el
