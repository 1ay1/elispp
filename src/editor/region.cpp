// editor/region.cpp — region-beginning/region-end (editfns.c) and the
// composition lookup (composite.c). elispp has no automatic composition, so
// only explicit `composition' text properties can exist.
#include <algorithm>
#include "editor/buffer.hpp"
#include "prims/defun.hpp"

namespace el {

static int64_t region_limit(bool beginningp) {
  BufferObj* b = current_buffer();
  if (!nilp(find_symbol_value(Q<"transient-mark-mode">)) &&
      nilp(find_symbol_value(Q<"mark-even-if-inactive">)) && nilp(find_symbol_value(Q<"mark-active">)))
    xsignal0(Q<"mark-inactive">);
  Value m = funcall_lisp(Q<"marker-position">, {funcall_lisp(Q<"mark-marker">, {})});
  if (nilp(m)) error("The mark is not set now, so there is no region");
  int64_t mk = xfixnum(m), pt = b->pt;
  int64_t r = (pt < mk) == beginningp ? pt : mk;
  return std::clamp(r, b->begv, b->zv);
}

EL_INIT(init_region) {
  DEFUN("region-beginning", () -> int64_t { return region_limit(true); });
  DEFUN("region-end", () -> int64_t { return region_limit(false); });
}

}  // namespace el
