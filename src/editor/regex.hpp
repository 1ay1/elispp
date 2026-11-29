// editor/regex.hpp — Emacs-syntax regular expressions.
#pragma once
#include <memory>
#include <string_view>
#include <vector>
#include "core/value.hpp"

namespace el {

extern bool regex_posix_mode;   // regex.cpp: longest-match backtracking
struct BufferObj;

// A subject is a sequence of characters with a logical origin (for
// buffers: the position of index 0) and accessible bounds for anchors.
struct Subject {
  std::u32string_view text;
  int64_t point = -1;    // index of point for \= (or -1)
  bool is_buffer = false;
  // With parse-sexp-lookup-properties, the buffer whose `syntax-table'
  // properties override char syntax (index 0 = buffer position ORIGIN).
  struct BufferObj* prop_buf = nullptr;
  int64_t origin = 1;
  mutable int64_t done = INT64_MAX;   // cached syntax-propertize--done
};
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

 private:
  std::vector<Inst> prog_;
  std::vector<CharSet> sets_;
  int ngroups_ = 1;
  int nregs_ = 0;
  bool fold_ = false;
  bool anchored_start_ = false;
  friend struct RegexCompiler;
};

}  // namespace el
