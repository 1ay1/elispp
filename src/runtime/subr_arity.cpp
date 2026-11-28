// runtime/subr_arity.cpp — exact arities of C primitives.
//
// data/csubrs.txt (generated from GNU Emacs by tools/gen-csubrs.el) lists
// every C primitive with its MIN and MAX arguments. elispp's typed DEFUNs
// derive arity from the C++ signature; &rest primitives whose leading
// arguments are required (format, apply, message, ...) are declared as
// plain Rest there, so their minimum is corrected from the table. That
// makes func-arity and wrong-number-of-arguments errors exactly Emacs's.
#include <charconv>
#include <string_view>
#include "prims/defun.hpp"

namespace el {

static constexpr unsigned char kCsubrs_bytes[] = {
#embed "../../data/csubrs.txt"
    , 0};

// After all primitives are registered (priority 900, after cvars).
EL_INIT_PRIO(init_subr_arity, 900) {
  std::string_view all(reinterpret_cast<const char*>(kCsubrs_bytes), sizeof kCsubrs_bytes - 1);
  size_t i = 0;
  while (i < all.size()) {
    size_t nl = all.find('\n', i);
    if (nl == std::string_view::npos) nl = all.size();
    std::string_view line = all.substr(i, nl - i);
    i = nl + 1;
    size_t s1 = line.find(' '), s2 = line.rfind(' ');
    if (s1 == std::string_view::npos || s2 == s1) continue;
    std::string_view name = line.substr(0, s1), maxs = line.substr(s2 + 1);
    if (maxs != "many") continue;
    int min = 0;
    std::from_chars(line.data() + s1 + 1, line.data() + s2, min);
    if (min <= 0) continue;
    Value sym = intern(name);
    Value f = xsymbol(sym)->function;
    if (!subrp(f)) continue;
    Subr* s = xsubr(f);
    if (s->max_args == MANY && s->min_args < min && std::string_view(s->name) == name) s->min_args = int16_t(min);
  }
}

}  // namespace el
