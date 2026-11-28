// compiler/bytecode.cpp — entry point for byte-code functions (.elc).
//
// Planned: translate Emacs bytecode into the same Node IR the source
// compiler emits (stack slots → frame slots), so .elc files run on the same
// engine with the same inline caches. Until then, signal cleanly.
#include "compiler/compiler.hpp"

namespace el {

Code* compile_bytecode(Value fn) {
  xsignal2(Qerror, make_string_auto("Byte-code functions are not supported yet"), fn);
}

}  // namespace el
