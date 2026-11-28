// libs/libobj.hpp — common base for heap objects owned by optional-library
// subsystems (sqlite handles, tree-sitter parsers/nodes/queries, ...).
//
// All of them share one pseudovector tag, PVec::Lib; the concrete kind is
// recovered through the virtual interface, so adding a new library object
// type needs no change to value.hpp / print.cpp / data.cpp.
#pragma once
#include <string>
#include "gc/heap.hpp"

namespace el {

struct LibObj : NativeObj {
  virtual std::string print_desc() const = 0;   // e.g. "#<sqlite db=0x... name=nil>"
  virtual Value type_symbol() const = 0;        // what `type-of' returns
};

inline LibObj* lib_obj(Value v) { return pvecp(v, PVec::Lib) ? native_of<LibObj>(v) : nullptr; }
// Returns the object if V is a Lib object of dynamic type T, else nullptr.
template <class T> inline T* lib_cast(Value v) {
  LibObj* o = lib_obj(v);
  return o ? dynamic_cast<T*>(o) : nullptr;
}
inline Value make_lib(LibObj* o) { return make_native(PVec::Lib, o); }

}  // namespace el
