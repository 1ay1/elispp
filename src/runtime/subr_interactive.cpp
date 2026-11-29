// runtime/subr_interactive.cpp — interactive specs of C primitives.
//
// data/cinteractive.txt (generated from GNU Emacs by
// tools/gen-cinteractive.el) lists, for every interactive C primitive, the
// spec of its DEFUN: a code-letter string or a Lisp form. interactive-form
// and commandp consult it, so `self-insert-command', `forward-char', ...
// are commands with exactly Emacs's argument reading.
#include <string_view>
#include <unordered_map>
#include "gc/heap.hpp"
#include "io/reader.hpp"
#include "prims/defun.hpp"

namespace el {

static constexpr unsigned char kCinteractive_bytes[] = {
#embed "../../data/cinteractive.txt"
    , 0};

static std::unordered_map<const Subr*, Value>& specs() {
  static std::unordered_map<const Subr*, Value> m;
  return m;
}
static GcVec* spec_roots;

// The (interactive SPEC) form of subr S, or nil.
Value subr_interactive_form(Value f) {
  if (!subrp(f)) return Qnil;
  auto it = specs().find(xsubr(f));
  return it == specs().end() ? Qnil : list2(Qinteractive, it->second);
}

EL_INIT_PRIO(init_subr_interactive, 905) {
  spec_roots = new GcVec;
  std::string_view all(reinterpret_cast<const char*>(kCinteractive_bytes), sizeof kCinteractive_bytes - 1);
  size_t i = 0;
  while (i < all.size()) {
    size_t nl = all.find('\n', i);
    if (nl == std::string_view::npos) nl = all.size();
    std::string_view line = all.substr(i, nl - i);
    i = nl + 1;
    size_t sp = line.find(' ');
    if (sp == std::string_view::npos) continue;
    Value sym = intern(line.substr(0, sp));
    Value f = xsymbol(sym)->function;
    if (!subrp(f) || std::string_view(xsubr(f)->name) != line.substr(0, sp)) continue;
    Value spec = funcall_lisp(Q<"car">, {funcall_lisp(Q<"read-from-string">, {make_string(line.substr(sp + 1), true)})});
    spec_roots->push_back(spec);
    specs()[xsubr(f)] = spec;
  }
}

}  // namespace el
