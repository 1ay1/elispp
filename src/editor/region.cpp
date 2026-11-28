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
  DEFUN("find-composition-internal", (Value pos, Value limit, Value string, Value detail_p) -> Value {
    Value v = funcall_lisp(Q<"get-text-property">, {pos, Q<"composition">, string});
    if (nilp(v)) return Qnil;
    Value s = funcall_lisp(Q<"previous-single-property-change">,
                           {funcall_lisp(Q<"1+">, {pos}), Q<"composition">, string});
    Value e = funcall_lisp(Q<"next-single-property-change">, {pos, Q<"composition">, string});
    if (nilp(s)) s = nilp(string) ? make_fixnum(current_buffer()->begv) : make_fixnum(0);
    if (nilp(e)) e = nilp(string) ? make_fixnum(current_buffer()->zv) : make_fixnum(xstring(string)->size);
    (void)limit; (void)detail_p;
    return list3(s, e, v);
  });
}

}  // namespace el
