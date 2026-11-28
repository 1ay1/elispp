// elispp/defun.hpp — public entry to the typed primitive DSL, for hosts.
//
//   EL_INIT(my_display_prims) {
//     DEFUN("window-width", (Opt<Value> win) -> int64_t { return my_width(win); });
//   }
//
// Hosts usually register from Host::install_primitives() instead of
// EL_INIT, so registration order relative to the engine is explicit.
#pragma once
#include "core/types.hpp"
#include "prims/defun.hpp"
#include "elispp/elispp.hpp"
