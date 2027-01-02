#pragma once
#include <string_view>
#include <vector>
#include "core/value.hpp"

namespace el {

// Reads Lisp objects from text in Emacs internal encoding.
class Reader {
 public:
  // (TEXT isn't copied: one of a Lisp string's own needs that string held)
  Reader(std::string_view text, bool multibyte, size_t pos = 0) : s_(text), pos_(pos), multibyte_(multibyte) {
    // read-positioning-symbols arms the next Reader constructed.
    if (locate_next) { locate_syms_ = true; locate_next = false; }
  }
  // lread.c locate_syms: read symbols as symbols-with-position. Set just
  // before constructing the Reader that should do it; POS_BASE is the
  // position of text index 0 (a buffer position, or 0 for strings).
  static inline bool locate_next = false;
  void set_pos_base(int64_t base) { pos_base_ = base; }
  // Returns false at end of input (after skipping whitespace/comments).
  bool next(Value* out);
  Value read_one();        // signals end-of-file if empty
  size_t pos() const { return pos_; }
  // Char index of current position (for read-from-string).
  int64_t char_pos() const;
  bool lexical_cookie() const;   // scans the first line for -*- lexical-binding: t -*-
  int lexical_cookie_kind() const;   // 0 no cookie, 1 lexical, 2 dynamic
  // Replace PLACEHOLDER by OBJ throughout TREE (cycle-safe, in place).
  static Value substitute(Value tree, Value placeholder, Value obj, int depth);

 private:
  std::string_view s_;
  size_t pos_;
  bool multibyte_;
  bool skip_shorthand_ = false;   // next symbol was read with #_
  bool locate_syms_ = false;
  int64_t pos_base_ = 0;
  size_t cp_byte_ = 0;    // incremental byte -> char index cache
  int64_t cp_char_ = 0;
  int64_t char_index_at(size_t byte);
  struct Label { int64_t n; Value placeholder; Value obj; bool done; };
  std::vector<Label>* labels_ = nullptr;

  int peek() const { return pos_ < s_.size() ? (unsigned char)s_[pos_] : -1; }
  int get() { return pos_ < s_.size() ? (unsigned char)s_[pos_++] : -1; }
  int64_t get_char();   // decodes one character
  void skip_ws();
  [[noreturn]] void invalid(std::string_view what);
  [[noreturn]] void eof();
  Value read0();
  Value read_list(char close);
  Value read_vector_items(char close);
  Value read_string();
  Value read_char_literal();
  int64_t read_escape(int64_t c);
  Value read_atom(int first);
  Value read_hash();
  Value read_radix(int base);
};

Value parse_number(std::string_view s, int base, bool lax);

}  // namespace el
