// editor/textprop.hpp — text properties for strings and buffers.
//
// Properties are a list of runs (START END PLIST) with 0-based half-open
// character ranges. Once any property exists, the runs partition the whole
// text (runs with a nil plist included), exactly like Emacs's interval tree.
// Like Emacs, runs are split where a modification starts or ends and are
// never merged eagerly: printing #("abcd" 0 2 (a 1) 2 4 (a 1)) shows the
// same history-dependent boundaries GNU Emacs does.
#pragma once
#include <cstdint>
#include <vector>
#include "core/value.hpp"

namespace el {

struct Tracer;
struct BufferObj;

struct PropRun {
  int64_t start, end;
  Value plist;   // owned by this run; copied on split
};

struct PropList {
  std::vector<PropRun> runs;

  bool empty() const { return runs.empty(); }
  int64_t index_at(int64_t pos) const;           // run containing pos, or -1
  Value plist_at(int64_t pos) const;             // nil if none
  // LEN is the text length (needed to create the partition). Returns true
  // if anything changed. mode: 0 put/add, 1 set, 2 remove.
  bool modify(int64_t len, int64_t a, int64_t b, Value plist, int mode);
  bool add_face(int64_t len, int64_t a, int64_t b, Value prop, Value face, bool append);
  // Text edits. Insert of n chars at pos; `inherit` applies stickiness
  // (insert-and-inherit); otherwise the new text has no properties.
  void insert_gap(int64_t pos, int64_t n, bool inherit);
  void delete_range(int64_t a, int64_t b);
  PropList slice(int64_t a, int64_t b) const;     // [a,b) shifted to 0
  // Apply OTHER's runs at OFFSET with set semantics (inserting a string).
  void graft(int64_t len, const PropList& other, int64_t offset, bool merge = false);

  Value to_flat() const;                          // (S E PLIST ...) non-nil runs only
  static PropList from_flat(Value flat, int64_t len);
  void trace(Tracer& t) const;

 private:
  void ensure(int64_t len);
  void split_at(int64_t pos);
};

// Emacs's intervals_equal: same properties with `eq' values, any order.
bool plists_equal(Value a, Value b);
// Property lookup through `category', `char-property-alias-alist' and
// `default-text-properties', like Emacs's textget.
Value textget(Value plist, Value prop);

// String properties live in String::plist in flat form.
PropList string_props(Value s);
void set_string_props(Value s, const PropList& p);

// Buffer properties (BufferObj::props) use 0-based indices.
PropList& buffer_props(BufferObj* b);
void notify_prop_change(BufferObj* b, int64_t start1, int64_t end1);   // 1-based

}  // namespace el
