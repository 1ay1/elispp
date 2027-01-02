// editor/regex.hpp — Emacs-syntax regular expressions.
#pragma once
#include <memory>
#include <string_view>
#include <vector>
#include "core/value.hpp"
#include "editor/gap_text.hpp"

namespace el {

extern bool regex_posix_mode;   // regex.cpp: longest-match backtracking
struct BufferObj;

// A subject is a sequence of characters with a logical origin (for
// buffers: the position of index 0) and accessible bounds for anchors.
struct Subject {
  TextView text;         // a string, or a buffer's text around its gap
  int64_t point = -1;    // index of point for \= (or -1)
  bool is_buffer = false;
  // With parse-sexp-lookup-properties, the buffer whose `syntax-table'
  // properties override char syntax (index 0 = buffer position ORIGIN).
  struct BufferObj* prop_buf = nullptr;
  int64_t origin = 1;
  mutable int64_t done = INT64_MAX;   // cached syntax-propertize--done
  // The run of text properties last asked about, as 0-based [run_lo, run_hi),
  // and its `syntax-table': a search asks about one character after another,
  // and each was looked up among all the runs of the buffer.
  mutable int64_t run_lo = 1, run_hi = 0;
  mutable Value run_prop{};
};
// The syntax class of C, the character at index I of S (S.prop_buf is set).
int syntax_class_in(const Subject& s, int64_t i, int64_t c);
// Syntax class of the char C at buffer position POS of B, honouring a
// `syntax-table' text property (syntax.c SYNTAX with gl_state set up).
// Positions at or past *DONE are first syntax-propertized.
int syntax_class_at(struct BufferObj* b, int64_t pos, int64_t c, int64_t* done);
// Set S.prop_buf when the current buffer's scans look up properties.
void subject_lookup_props(Subject& s, struct BufferObj* b, int64_t origin);

class Regex {
 public:
  static std::shared_ptr<Regex> compile(Value pattern, bool fold);   // cached
  // Try to match at exactly `start`; fills `groups` (2 per group, -1 unset).
  bool match_at(const Subject& s, int64_t start, int64_t limit, std::vector<int64_t>& groups) const;
  // Search forward from `start` for a match starting in [start, last_start].
  int64_t search(const Subject& s, int64_t start, int64_t last_start, int64_t limit,
                 std::vector<int64_t>& groups) const;
  int ngroups() const { return ngroups_; }

  struct Inst;
  struct CharSet;
  struct Look;

 private:
  std::vector<Inst> prog_;
  std::vector<CharSet> sets_;
  std::vector<std::shared_ptr<const Look>> looks_;   // what is looked at from a place, not matched
  int ngroups_ = 1;
  int nregs_ = 0;
  bool fold_ = false;
  bool anchored_start_ = false;
  bool anchored_point_ = false;   // starts with \=: only point can match
  // The characters a match can start with (regex-emacs.c fastmap).
  uint64_t fast_lo_[4] = {};   // chars 0..255
  bool fast_high_ = true;      // some char >= 256 may start a match
  bool fast_all_ = true;       // no map: try every position
  bool high_char_ = false;     // a literal char >= 256 can start a match
  int32_t lit2_ = -1;          // the second character, when a match begins with two literal ones
  mutable uint64_t second_lo_[4] = {};        // the chars < 256 that fold to it
  mutable const void* second_table_ = reinterpret_cast<const void*>(1);
  mutable uint64_t fold_lo_[4] = {};          // fast_lo_ closed under the canon table
  mutable const void* fold_table_ = reinterpret_cast<const void*>(1);  // ... of this case table (1: none yet)
  void compute_fastmap();
  int64_t match_any(const Subject& s, int64_t start, int64_t last_start, int64_t limit,
                    std::vector<int64_t>& groups) const;
  friend struct RegexCompiler;
};

}  // namespace el
