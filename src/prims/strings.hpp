#pragma once
#include <string>
#include <vector>
#include "core/chars.hpp"
#include "core/value.hpp"

namespace el {

std::vector<int64_t> string_to_chars(Value s);
Value chars_to_string(const std::vector<int64_t>& cs);
Value char_to_string(int64_t c);
int64_t string_char_at(Value s, int64_t idx);
void string_set_char(Value s, int64_t idx, int64_t c);
// Bumped by every in-place write to a string's bytes (aset, clear-string,
// fillarray...): caches of a string's decoded text compare it.
extern uint64_t string_mutations;
int64_t string_char_to_byte(Value s, int64_t idx);
// Remember that character CI of S is at byte BI.
void note_string_position(Value s, int64_t ci, int64_t bi);
// Append a Lisp string's characters to `out` in internal multibyte form.
void append_as_multibyte(std::string& out, Value s);
// Build a string from internal bytes; `multibyte` forced if any input was multibyte.
Value build_string(std::string_view bytes, bool multibyte);
std::string to_std(Value s);   // raw bytes
Value Fformat(Value* args, int64_t n, bool message);
Value Fconcat(Value* args, int64_t n);
Value Fsubstring(Value s, Value from, Value to);
int64_t downcase_char(int64_t c);
int64_t upcase_char(int64_t c);

}  // namespace el
