// core/types.hpp — the static type layer over dynamically-typed Values.
//
// Lisp is dynamically typed; this header gives the C++ side a *static*
// account of what is known about each Value:
//
//   TypeTraits<T>       a typing judgement: runtime test + predicate symbol
//   LispType<T>         concept: T is a Lisp type (has a judgement)
//   HeapType<T>         concept: T additionally has a heap representation
//   Ref<T>              refinement type: a Value *proven* to inhabit T.
//                       Only obtainable via a check (as/dyn/match) or an
//                       allocator, so `Ref<Cons>::car()` needs no check.
//   Subtype<A, B>       compile-time subtyping lattice (Natnum <: Fixnum <:
//                       Integer <: Number, Cons <: List <: Sequence, ...);
//                       Ref<A> converts implicitly to Ref<B> iff A <: B.
//   Union<"pred", T...> union types, e.g. number-or-marker-p.
//   match(v, arms...)   typed dispatch: each arm's parameter type selects it;
//                       a trailing `Value` arm is the default.
//
// Every check here compiles to the same tag tests as hand-written C, but
// the type of each variable now documents — and the compiler enforces —
// what has been verified.
#pragma once
#include <concepts>
#include <optional>
#include <tuple>
#include <type_traits>
#include "core/value.hpp"

namespace el {

[[noreturn]] void wrong_type(Value pred, Value x);

// ------------------------------------------------------------ type universe
// Heap types are the object structs from value.hpp (Cons, Symbol, String,
// Float, Vector, Closure, Subr ...). Refinements without their own layout:
struct Fixnum;     // 62-bit immediate integer
struct Natnum;     // non-negative fixnum
struct Character;  // fixnum in [0, MAX_CHAR]
struct Integer;    // fixnum or bignum
struct Number;     // integer or float
struct List;       // cons or nil
struct Null;       // exactly nil
struct Sequence;   // list, array
struct Array;      // string, vector, bool-vector, char-table
struct Record;     // #s(...)
struct Keyword;    // interned symbol starting with ':'

template <class T> struct TypeTraits;   // undefined: not a Lisp type

template <class T>
concept LispType = requires(Value v) {
  { TypeTraits<T>::test(v) } -> std::same_as<bool>;
  { TypeTraits<T>::predicate() } -> std::convertible_to<Value>;
};

template <class T>
concept HeapType = LispType<T> && requires(Value v) {
  { TypeTraits<T>::unbox(v) } -> std::same_as<T*>;
};

template <class T>
concept FixnumLike = LispType<T> && TypeTraits<T>::is_fixnum;

template <LispType T>
[[gnu::always_inline]] inline bool is(Value v) { return TypeTraits<T>::test(v); }

// ------------------------------------------------------------ subtyping
// Each trait lists its direct supertypes; Subtype is the reflexive,
// transitive closure, computed at compile time.
template <class A, class B> struct subtype;
template <class A, class B> inline constexpr bool subtype_v = subtype<A, B>::value;

template <class T> struct supers_of { using type = std::tuple<>; };
template <class T> requires requires { typename TypeTraits<T>::supers; }
struct supers_of<T> { using type = typename TypeTraits<T>::supers; };

template <class Tuple, class B> struct any_subtype;
template <class... S, class B>
struct any_subtype<std::tuple<S...>, B> : std::bool_constant<(subtype_v<S, B> || ...)> {};

template <class A, class B>
struct subtype : std::bool_constant<std::is_same_v<A, B> || any_subtype<typename supers_of<A>::type, B>::value> {};

template <class A, class B>
concept Subtype = subtype_v<A, B>;

// ------------------------------------------------------------ refinement
template <LispType T>
class Ref {
  Value v_;
  explicit constexpr Ref(Value v) : v_(v) {}

 public:
  using type = T;
  // The only ways in: a proof (caller already tested) or a checked cast.
  static constexpr Ref unchecked(Value v) { return Ref(v); }

  constexpr Value value() const { return v_; }
  constexpr operator Value() const { return v_; }       // Ref<T> <: Value

  template <LispType U> requires Subtype<T, U>
  constexpr operator Ref<U>() const { return Ref<U>::unchecked(v_); }   // upcast is free

  T* operator->() const requires HeapType<T> { return TypeTraits<T>::unbox(v_); }
  T* ptr() const requires HeapType<T> { return TypeTraits<T>::unbox(v_); }
  int64_t get() const requires FixnumLike<T> { return int64_t(v_.bits) >> 2; }
  operator int64_t() const requires FixnumLike<T> { return get(); }

  bool operator==(const Ref& o) const { return v_ == o.v_; }
};

// Checked downcast: signals (wrong-type-argument PRED V) on failure.
template <LispType T>
[[gnu::always_inline]] inline Ref<T> as(Value v) {
  if (!is<T>(v)) [[unlikely]] wrong_type(TypeTraits<T>::predicate(), v);
  return Ref<T>::unchecked(v);
}

// Checked downcast without signalling.
template <LispType T>
inline std::optional<Ref<T>> dyn(Value v) {
  if (is<T>(v)) return Ref<T>::unchecked(v);
  return std::nullopt;
}

// ------------------------------------------------------------ unions
template <FixedString Pred, LispType... Ts>
struct Union {};

template <FixedString Pred, LispType... Ts>
struct TypeTraits<Union<Pred, Ts...>> {
  static bool test(Value v) { return (TypeTraits<Ts>::test(v) || ...); }
  static Value predicate() { return Q<Pred>; }
};

// Each member is a subtype of the union.
template <class A, FixedString P, class... Ts>
  requires(subtype_v<A, Ts> || ...)
struct subtype<A, Union<P, Ts...>> : std::true_type {};

// ------------------------------------------------------------ judgements
#define EL_TYPE(T, PRED, TEST)                                       \
  template <> struct TypeTraits<T> {                                 \
    static bool test(Value v) { return TEST; }                       \
    static Value predicate() { return Q<PRED>; }                     \
    static constexpr bool is_fixnum = false;

#define EL_END_TYPE };

EL_TYPE(Symbol, "symbolp", symbolp(v))
  static Symbol* unbox(Value v) { return xsymbol(v); }
EL_END_TYPE

EL_TYPE(Cons, "consp", consp(v))
  using supers = std::tuple<List>;
  static Cons* unbox(Value v) { return xcons(v); }
EL_END_TYPE

EL_TYPE(String, "stringp", stringp(v))
  using supers = std::tuple<Array>;
  static String* unbox(Value v) { return xstring(v); }
EL_END_TYPE

EL_TYPE(Float, "floatp", floatp(v))
  using supers = std::tuple<Number>;
  static Float* unbox(Value v) { return untag<Float>(v, T_FLOAT); }
EL_END_TYPE

EL_TYPE(Vector, "vectorp", vectorp(v))
  using supers = std::tuple<Array>;
  static Vector* unbox(Value v) { return xvector(v); }
EL_END_TYPE

EL_TYPE(Closure, "closurep", closurep(v))
  static Closure* unbox(Value v) { return xclosure(v); }
EL_END_TYPE

EL_TYPE(Subr, "subrp", subrp(v))
  static Subr* unbox(Value v) { return xsubr(v); }
EL_END_TYPE

EL_TYPE(Record, "recordp", recordp(v))
EL_END_TYPE

EL_TYPE(Null, "null", nilp(v))
  using supers = std::tuple<List, Symbol>;
EL_END_TYPE

EL_TYPE(List, "listp", listp(v))
  using supers = std::tuple<Sequence>;
EL_END_TYPE

EL_TYPE(Array, "arrayp", stringp(v) || vectorp(v) || pvecp(v, PVec::BoolVector) || pvecp(v, PVec::CharTable))
  using supers = std::tuple<Sequence>;
EL_END_TYPE

EL_TYPE(Sequence, "sequencep", listp(v) || stringp(v) || vectorp(v) || pvecp(v, PVec::BoolVector) ||
                                   pvecp(v, PVec::CharTable) || closurep(v) || recordp(v))
EL_END_TYPE

EL_TYPE(Number, "numberp", numberp(v))
EL_END_TYPE

EL_TYPE(Integer, "integerp", integerp(v))
  using supers = std::tuple<Number>;
EL_END_TYPE

EL_TYPE(Keyword, "keywordp",
        symbolp(v) && xsymbol(v)->interned == 1 && stringp(xsymbol(v)->name) &&
            xstring(xsymbol(v)->name)->nbytes() > 0 && xstring(xsymbol(v)->name)->data[0] == ':')
  using supers = std::tuple<Symbol>;
  static Symbol* unbox(Value v) { return xsymbol(v); }
EL_END_TYPE

#undef EL_TYPE
#undef EL_END_TYPE

constexpr int64_t MAX_CHAR = 0x3FFFFF;

template <> struct TypeTraits<Fixnum> {
  static bool test(Value v) { return fixnump(v); }
  static Value predicate() { return Q<"fixnump">; }
  static constexpr bool is_fixnum = true;
  using supers = std::tuple<Integer>;
};
template <> struct TypeTraits<Natnum> {
  static bool test(Value v) { return fixnump(v) && int64_t(v.bits) >= 0; }
  static Value predicate() { return Q<"wholenump">; }
  static constexpr bool is_fixnum = true;
  using supers = std::tuple<Fixnum>;
};
template <> struct TypeTraits<Character> {
  static bool test(Value v) { return fixnump(v) && v.bits <= uint64_t(MAX_CHAR) << 2; }
  static Value predicate() { return Q<"characterp">; }
  static constexpr bool is_fixnum = true;
  using supers = std::tuple<Natnum>;
};

// ------------------------------------------------------------ compile-time checks of the lattice
static_assert(Subtype<Character, Number>);
static_assert(Subtype<Cons, Sequence>);
static_assert(Subtype<Null, Symbol> && Subtype<Null, List>);
static_assert(!Subtype<Integer, Fixnum>);
static_assert(Subtype<Fixnum, Union<"number-or-marker-p", Number, Symbol>>);

// ------------------------------------------------------------ typed accessors
// Operations whose preconditions are discharged by the type.
inline Value car(Ref<Cons> c) { return c->car; }
inline Value cdr(Ref<Cons> c) { return c->cdr; }
inline double value_of(Ref<Float> f) { return f->d; }
inline std::string_view sv(Ref<String> s) { return s->sv(); }

// ------------------------------------------------------------ match
namespace detail {
template <class F> struct arg_of : arg_of<decltype(&F::operator())> {};
template <class C, class R, class A> struct arg_of<R (C::*)(A) const> { using type = std::remove_cvref_t<A>; };
template <class C, class R, class A> struct arg_of<R (C::*)(A)> { using type = std::remove_cvref_t<A>; };
template <class R, class A> struct arg_of<R (*)(A)> { using type = std::remove_cvref_t<A>; };
template <class F> using arg_t = typename arg_of<std::remove_cvref_t<F>>::type;

template <class A> struct ref_target { using type = void; };
template <class T> struct ref_target<Ref<T>> { using type = T; };

[[noreturn]] void match_failure(Value v);

template <class R>
[[noreturn]] R match_impl(Value v) { match_failure(v); }

template <class R, class F, class... Fs>
R match_impl(Value v, F&& f, Fs&&... fs) {
  using A = arg_t<F>;
  if constexpr (std::is_same_v<A, Value>) {
    static_assert(sizeof...(Fs) == 0, "match: the Value (default) arm must come last");
    return f(v);
  } else {
    using T = typename ref_target<A>::type;
    static_assert(LispType<T>, "match: arms must take Ref<T> or Value");
    if (is<T>(v)) return f(Ref<T>::unchecked(v));
    return match_impl<R>(v, std::forward<Fs>(fs)...);
  }
}
}  // namespace detail

template <class... Fs>
auto match(Value v, Fs&&... fs) {
  using R = std::common_type_t<std::invoke_result_t<Fs, detail::arg_t<Fs>>...>;
  return detail::match_impl<R>(v, std::forward<Fs>(fs)...);
}

}  // namespace el
