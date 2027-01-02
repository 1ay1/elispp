// prims/detect.hpp — coding-system detection (see detect.cpp).
#pragma once
#include <string_view>
#include <vector>
#include "core/value.hpp"

namespace el {

struct Charset;

// One coding category as coding.c's coding_categories[] sees it: the coding
// system bound to it and what its detector needs.
struct DetectCategory {
  bool defined = false;
  Value name = Qnil;                 // base coding system name
  std::vector<Charset*> charsets;    // safe charsets (iso-2022), charset list
  bool any_iso_charset = false;      // iso-2022 full support
  int64_t iso_flags = 0;
  bool ascii_compatible = false;
  std::vector<Charset*> valids[256];  // charset category: first-byte candidates
  unsigned char ccl_valids[256] = {};
};

struct DetectEnv {
  DetectCategory cats[21];
  int priorities[21];
  bool inhibit_null_byte_detection = false;
  bool inhibit_iso_escape_detection = false;
  bool prefer_utf_8 = false;
  mutable bool found = false;   // out: a detector recognised something (not only failed to reject it)
};

// CODING_CAT is the category of the coding system to detect with (20 for
// undecided); EOL_TYPE is nil when that coding's EOL is undecided, else
// unix/dos/mac. EOL_VARIANT maps a base coding name and a detected EOL
// (1 LF, 4 CRLF, 2 CR, else none) to the name to report.
Value detect_coding_system(const DetectEnv& env, std::string_view bytes, size_t nchars, bool highest,
                           int coding_cat, Value coding_name, Value eol_type,
                           Value (*eol_variant)(Value base, int eol));

}  // namespace el
