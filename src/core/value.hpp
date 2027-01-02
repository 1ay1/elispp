// lisp.hpp — core object model for elispp.
//
// Value is a single 64-bit tagged word, layout-compatible in spirit with
// GNU Emacs (62-bit fixnums, so `most-positive-fixnum` is identical):
//
//   ....xx00  fixnum        (value << 2; arithmetic works on raw bits)
//   ....0001  Symbol*       (all heap objects are 16-byte aligned)
//   ....0010  Cons*
//   ....0011  String*
//   ....0101  Float*
//   ....0110  VecLike*      (vectors, records, closures, subrs, hash tables,
//                            bignums, boxes ... discriminated by header)
#pragma once
#include <cstdint>
#include <cstddef>
#include <cstring>
#include <string>
#include <string_view>

namespace el {

struct Value {
  uint64_t bits;
  constexpr bool operator==(const Value&) const = default;
};

enum Tag : uint64_t { T_SYMBOL = 1, T_CONS = 2, T_STRING = 3, T_FLOAT = 5, T_VEC = 6 };
constexpr uint64_t TAG_MASK = 15;

constexpr int64_t MOST_POSITIVE_FIXNUM = (int64_t(1) << 61) - 1;
constexpr int64_t MOST_NEGATIVE_FIXNUM = -(int64_t(1) << 61);

// ---------------------------------------------------------------- objects
struct Cons { Value car, cdr; };
struct alignas(16) Float { double d; };

struct String {
  int64_t size;       // characters
  int64_t size_byte;  // bytes, or -1 if unibyte
  uint8_t* data;      // NUL-terminated, internal (extended UTF-8) encoding
  Value plist;        // text properties: flat list (START END PLIST ...) or nil
  bool multibyte() const { return size_byte >= 0; }
  int64_t nbytes() const { return size_byte < 0 ? size : size_byte; }
  std::string_view sv() const { return {reinterpret_cast<const char*>(data), size_t(nbytes())}; }
};

enum class Redirect : uint8_t { Plain, Varalias, Localized, Forwarded };
// Typed: a built-in DEFVAR_INT/DEFVAR_BOOL variable whose writes are
// checked/coerced (see Symbol::builtin); writes take the slow path.
enum class Trap : uint8_t { None, NoWrite, Notify, Typed };
enum class FwdKind : uint8_t { Obj, Int, Bool };

struct Symbol {
  Value val;        // Plain: the value (Qunbound if void); Varalias: target symbol
  Value function;   // nil if void
  Value plist;
  Value name;       // a String
  Redirect redirect;
  Trap trap;
  bool special;     // declared with defvar
  uint8_t interned; // 0 = uninterned, 1 = initial obarray, 2 = other obarray
  FwdKind fwdkind;
  // 0: ordinary; 1: built-in C variable (makunbound is an error);
  // 2: DEFVAR_INT (integers only); 3: DEFVAR_BOOL (stores t/nil).
  uint8_t builtin;
  uint8_t pad8[2];
  void* fwd;        // Forwarded: pointer to C++ storage; Localized: blv
};

enum class PVec : uint8_t {
  Normal, Record, Closure, Subr, HashTable, Bignum, BoolVector, CharTable,
  SubCharTable, Marker, Buffer, Obarray, Finalizer, Overlay, Frame, Window, Process, Other,
  Lib   // optional-library objects (src/libs/libobj.hpp)
};

struct VecLike {
  PVec type;
  uint8_t flags;
  uint16_t pad16;
  uint32_t extra;   // Closure: number of capture cells after the slots
  uint64_t size;    // number of Lisp-visible slots
};
static_assert(sizeof(VecLike) == 16);

struct Vector : VecLike {
  Value* items() { return reinterpret_cast<Value*>(this + 1); }
};

struct Code;  // compiled function (see compiler.hpp)

// PVEC_CLOSURE: byte-code functions and interpreted functions share the
// Emacs slot layout. Hidden native fields precede the visible slots.
enum { CLOSURE_ARGLIST = 0, CLOSURE_CODE = 1, CLOSURE_CONSTANTS = 2,
       CLOSURE_STACK_DEPTH = 3, CLOSURE_DOC_STRING = 4, CLOSURE_INTERACTIVE = 5 };
struct Closure : VecLike {
  Value code;       // Native Code object (nil = not compiled yet)
  Value* slots() { return reinterpret_cast<Value*>(this + 1); }
  Value* caps() { return slots() + size; }
  uint32_t ncaps() const { return extra; }
};
static_assert(sizeof(Closure) == 24);

using SubrFn = Value (*)(Value* args, int64_t nargs);
constexpr int16_t MANY = -1, UNEVALLED = -2;
struct Subr : VecLike {
  SubrFn fn;
  const char* name;
  int16_t min_args, max_args;
  uint32_t barrier;   // 1: its C++ frames must be unwound, not jumped over (runtime.hpp, jumps); 0 for the few that hold nothing
  Value sym;
};

// ---------------------------------------------------------------- tagging
inline bool fixnump(Value v) { return (v.bits & 3) == 0; }
inline int64_t xfixnum(Value v) { return int64_t(v.bits) >> 2; }
inline Value make_fixnum(int64_t i) { return Value{uint64_t(i) << 2}; }
inline bool fixnum_in_range(int64_t i) { return i >= MOST_NEGATIVE_FIXNUM && i <= MOST_POSITIVE_FIXNUM; }

inline bool has_tag(Value v, Tag t) { return (v.bits & TAG_MASK) == t; }
template <class T> inline T* untag(Value v, Tag t) { return reinterpret_cast<T*>(v.bits - t); }
template <class T> inline Value tag(T* p, Tag t) { return Value{reinterpret_cast<uint64_t>(p) + t}; }

inline bool symbolp(Value v) { return has_tag(v, T_SYMBOL); }
inline bool consp(Value v) { return has_tag(v, T_CONS); }
inline bool stringp(Value v) { return has_tag(v, T_STRING); }
inline bool floatp(Value v) { return has_tag(v, T_FLOAT); }
inline bool veclikep(Value v) { return has_tag(v, T_VEC); }

inline Symbol* xsymbol(Value v) { return untag<Symbol>(v, T_SYMBOL); }
inline Cons* xcons(Value v) { return untag<Cons>(v, T_CONS); }
inline String* xstring(Value v) { return untag<String>(v, T_STRING); }
inline double xfloat(Value v) { return untag<Float>(v, T_FLOAT)->d; }
inline VecLike* xvec(Value v) { return untag<VecLike>(v, T_VEC); }

inline Value make_symbol_value(Symbol* s) { return tag(s, T_SYMBOL); }
inline Value make_cons_value(Cons* c) { return tag(c, T_CONS); }
inline Value make_string_value(String* s) { return tag(s, T_STRING); }
inline Value make_vec_value(VecLike* v) { return tag(v, T_VEC); }

inline bool pvecp(Value v, PVec t) { return veclikep(v) && xvec(v)->type == t; }
inline bool vectorp(Value v) { return pvecp(v, PVec::Normal); }
inline bool closurep(Value v) { return pvecp(v, PVec::Closure); }
inline bool subrp(Value v) { return pvecp(v, PVec::Subr); }
inline bool bignump(Value v) { return pvecp(v, PVec::Bignum); }
inline bool recordp(Value v) { return pvecp(v, PVec::Record); }
inline bool hashtablep(Value v) { return pvecp(v, PVec::HashTable); }
inline Vector* xvector(Value v) { return static_cast<Vector*>(xvec(v)); }
inline Closure* xclosure(Value v) { return static_cast<Closure*>(xvec(v)); }
inline Subr* xsubr(Value v) { return static_cast<Subr*>(xvec(v)); }
inline bool integerp(Value v) { return fixnump(v) || bignump(v); }
inline bool numberp(Value v) { return fixnump(v) || floatp(v) || bignump(v); }

// nil and t live at fixed addresses so comparisons need no load: where the
// system lets one choose, the same in every process, as the startup snapshot's
// other objects are (gc/heap.hpp, GcImage), and short enough for a comparison
// to hold. (alloc.cpp puts the page there before anything runs.)
#if defined(__linux__) && __SIZEOF_POINTER__ == 8
constexpr uintptr_t STATIC_SYMBOLS_AT = 0x20000000;
#define sym_nil (*reinterpret_cast<::el::Symbol*>(::el::STATIC_SYMBOLS_AT))
#define sym_t (*reinterpret_cast<::el::Symbol*>(::el::STATIC_SYMBOLS_AT + 128))
#else
alignas(16) extern Symbol sym_nil;
alignas(16) extern Symbol sym_t;
#endif
inline Value vnil() { return make_symbol_value(&sym_nil); }
inline Value vt() { return make_symbol_value(&sym_t); }
#define Qnil (::el::vnil())
#define Qt (::el::vt())
inline bool nilp(Value v) { return v == Qnil; }
inline Value boolv(bool b) { return b ? Qt : Qnil; }
inline bool listp(Value v) { return consp(v) || nilp(v); }

inline Value XCAR(Value v) { return xcons(v)->car; }
inline Value XCDR(Value v) { return xcons(v)->cdr; }

// ---------------------------------------------------------------- heap
void* gc_alloc(size_t bytes);   // 16-byte aligned, zeroed
Value cons(Value a, Value d);
Value make_float(double d);
Value make_string(std::string_view bytes, bool multibyte);
// A then B as one string of NCHARS characters: copied once, not counted again.
Value make_string_joined(std::string_view a, std::string_view b, int64_t nchars, bool multibyte);
// NBYTES bytes (NCHARS characters) the caller writes at *DATA before anything else runs.
Value make_string_raw(size_t nbytes, int64_t nchars, bool multibyte, uint8_t** data);
Value make_unibyte_string(std::string_view bytes);
Value make_string_auto(std::string_view utf8);      // multibyte iff non-ASCII
Value make_vector(int64_t n, Value init);
Value make_pvec(PVec type, int64_t nslots, Value init);
Value make_closure(int64_t nslots, int64_t ncaps);
Value make_integer(int64_t i);   // fixnum or bignum
Value list(std::initializer_list<Value> xs);
inline Value list1(Value a) { return cons(a, Qnil); }
inline Value list2(Value a, Value b) { return cons(a, cons(b, Qnil)); }
inline Value list3(Value a, Value b, Value c) { return cons(a, cons(b, cons(c, Qnil))); }

// ---------------------------------------------------------------- symbols
Value intern(std::string_view name);
bool intern_soft(std::string_view name, Value* out);  // false if absent
Value make_uninterned_symbol(Value name);
inline std::string_view symbol_name(Value sym) { return xstring(xsymbol(sym)->name)->sv(); }

}  // namespace el

#include "core/symbols.hpp"