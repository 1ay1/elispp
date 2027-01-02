// runtime/cvars.cpp — default values of variables GNU Emacs defines in C.
//
// data/cvars.tsv is generated from a real Emacs by tools/gen-cvars.el and
// embedded at build time (#embed). At startup every variable the engine has
// not already defined itself gets Emacs's documented default, so Lisp that
// reads e.g. `help-char' or `minibuffer-prompt-properties' sees the same
// value it would under GNU Emacs. Engine definitions always win.
#include <string>
#include <string_view>
#include "editor/buffer.hpp"
#include "io/reader.hpp"
#include "prims/defun.hpp"

namespace el {

static constexpr unsigned char kCvars_bytes[] = {
#embed "../../data/cvars.tsv"
    , 0};

static Value marker_value(std::string_view lit) {
  if (lit == "<keymap>") return list1(Q<"keymap">);
  if (lit.starts_with("<char-table ")) {
    std::string_view body = lit.substr(12, lit.size() - 13);
    size_t sp = body.rfind(' ');
    std::string_view purpose = sp == std::string_view::npos ? body : body.substr(0, sp);
    int64_t slots = sp == std::string_view::npos ? 0 : std::stoll(std::string(body.substr(sp + 1)));
    Value p = purpose == "nil" ? Qnil : intern(purpose);
    if (!nilp(p) && slots && nilp(get(p, Q<"char-table-extra-slots">)))
      put(p, Q<"char-table-extra-slots">, make_fixnum(slots));
    return funcall_lisp(Q<"make-char-table">, {p, Qnil});
  }
  if (lit.starts_with("<hash-table ")) {
    std::string_view test = lit.substr(12, lit.size() - 13);
    return funcall_lisp(Q<"make-hash-table">, {Qktest, intern(test)});
  }
  return Qnil;   // <opaque>: a structure only the C core can build; start empty
}

// Runs after every engine module (priority 800), before the compiler's
// inline table is frozen.
EL_INIT_PRIO(init_cvars, 800) {
  std::string_view all(reinterpret_cast<const char*>(kCvars_bytes), sizeof kCvars_bytes - 1);
  size_t i = 0;
  int defined = 0;
  while (i < all.size()) {
    size_t nl = all.find('\n', i);
    if (nl == std::string_view::npos) nl = all.size();
    std::string_view line = all.substr(i, nl - i);
    i = nl + 1;
    size_t tab = line.find('\t');
    if (tab == std::string_view::npos) continue;
    Value sym = intern(line.substr(0, tab));
    Symbol* s = xsymbol(sym);
    std::string_view rest = line.substr(tab + 1);
    size_t tab2 = rest.find('\t');
    std::string_view lit = rest.substr(0, tab2);
    std::string_view kind = tab2 == std::string_view::npos ? std::string_view() : rest.substr(tab2 + 1);
    // DEFVAR_INT / DEFVAR_BOOL / forwarded DEFVAR_LISP semantics, also for
    // variables the engine defines itself. (Buffer-local C variables keep
    // their engine representation.)
    auto apply_kind = [&] {
      if (s->redirect == Redirect::Localized || s->redirect == Redirect::Varalias) return;
      if (kind == "int" && s->trap == Trap::None) { s->builtin = 2; s->trap = Trap::Typed; }
      else if (kind == "bool" && s->trap == Trap::None) { s->builtin = 3; s->trap = Trap::Typed; }
      else if (kind == "fwd" || kind == "int" || kind == "bool") { if (!s->builtin) s->builtin = 1; }
    };
    if (s->special || s->redirect != Redirect::Plain || !(s->val == Qunbound)) {   // engine owns it
      apply_kind();
      continue;
    }
    Value v;
    if (lit.starts_with("<")) v = marker_value(lit);
    else {
      Value str = make_string_auto(lit);
      const GcRoot held(str);   // (its bytes are what is read)
      Reader r(xstring(str)->sv(), xstring(str)->multibyte());
      try {
        v = r.read_one();
      } catch (LispSignal&) {
        v = Qnil;
      }
    }
    defvar_lisp(std::string(line.substr(0, tab)).c_str(), v);
    apply_kind();
    ++defined;
  }
  (void)defined;
}

}  // namespace el
