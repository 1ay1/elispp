// prims/charset.hpp — Emacs charsets (charset.c semantics).
#pragma once
#include <memory>
#include <unordered_map>
#include <vector>
#include "core/value.hpp"

namespace el {

struct Tracer;
struct Charset;

// A charset map (charset.c load_charset_map): runs of consecutive code
// indices mapped to consecutive chars, searchable both ways. Individual
// entries (vector :map / :unify-map) are runs of length 1.
struct CodeMap {
  struct Run { int64_t idx_from, idx_to, char_from, order; };
  std::vector<Run> by_idx, by_char;   // sorted by idx_from / char_from
  std::vector<int64_t> idx_reach, char_reach;   // prefix max of run ends
  bool sorted = true;
  int64_t next_order = 0;
  void add(int64_t idx_from, int64_t idx_to, int64_t char_from) {
    by_idx.push_back({idx_from, idx_to, char_from, next_order});
    by_char.push_back({idx_from, idx_to, char_from, next_order});
    ++next_order;
    sorted = false;
  }
  void finish();
  bool empty() const { return by_idx.empty(); }
  void clear() { by_idx.clear(); by_char.clear(); idx_reach.clear(); char_reach.clear(); sorted = true; next_order = 0; }
  // Char for code index IDX (the last run defined over it wins), or -1.
  int64_t decode(int64_t idx) const;
  // Code index for char C (the first run defined over it wins), or -1.
  int64_t encode(int64_t c) const;
};

enum class CharsetMethod : uint8_t { Offset, Map, Subset, Superset };

struct Charset {
  Value name = Qnil, plist = Qnil;
  int64_t id = 0, dimension = 1;
  int64_t code_space[8] = {0, 255, 0, 0, 0, 0, 0, 0};   // min/max per byte, LSB first
  int64_t min_code = 0, max_code = 255;
  int64_t code_offset = 0;
  bool ascii_compatible = false, supplementary = false, unified = false;
  int64_t iso_final = -1, iso_revision = -1, emacs_mule_id = -1;
  bool iso_chars_96 = false;
  CharsetMethod method = CharsetMethod::Offset;
  Value map_name = Qnil, unify_map = Qnil;
  Value subset = Qnil;     // (PARENT MIN MAX OFFSET)
  Value superset = Qnil;   // list of CHARSET or (CHARSET . OFFSET)
  // Loaded lazily from etc/charsets/NAME.map (code index -> char runs).
  bool map_loaded = false;
  CodeMap code_map;
  bool unify_loaded = false;
  CodeMap unify_code_map;

  bool in_code_space(int64_t code) const;
  int64_t code_index(int64_t code) const;     // linear index in the code space
  int64_t code_count() const;
  int64_t index_to_code(int64_t idx) const;
};

Charset* find_charset(Value sym);
// charset.c ISO_CHARSET_TABLE (DIMENSION-1, CHARS96, FINAL) and
// emacs_mule_charset[ID]: the charset with those attributes, or null.
extern Charset* iso_charset_table[3][2][128];
extern Charset* emacs_mule_charset[256];
// charset.c char_charset with a list: the first charset in LIST (a list of
// charset symbols) that encodes C, storing the code; null if none.
Charset* char_charset_in(int64_t c, Value list, int64_t* code);
// The charset ordered list (charset-priority-list) as symbols.
Value charset_ordered_list();
Charset* charset_from_id(int64_t id);   // charset.c CHARSET_FROM_ID; null if none
Charset& check_charset(Value sym);
Value decode_char(Charset& cs, int64_t code);   // nil if none
Value encode_char(Charset& cs, int64_t c);      // nil if none
Value char_charset(int64_t c, Value restriction);
void mark_charset_roots(Tracer& t);

}  // namespace el
