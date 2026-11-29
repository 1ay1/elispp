// prims/defun.hpp — primitives as typed C++ functions.
//
// A primitive's C++ signature IS its Lisp type. From
//
//   DEFUN("substring", (Ref<String> s, Opt<Value> from, Opt<Value> to) -> Value {...});
//
// the compiler derives, with zero runtime bookkeeping:
//   • arity: required params, then Opt<T> (&optional), then Rest (&rest);
//     the ordering is verified by static_assert
//   • a checked cast per argument via TypeTraits<T> (wrong-type-argument
//     with the right predicate symbol)
//   • conversion of the C++ result back to a Lisp Value via ToLisp
//
// Registration is automatic: DEFUN at namespace scope (or inside an
// EL_INIT block) links the primitive into a registry interned at startup.
#pragma once
#include <optional>
#include <tuple>
#include <type_traits>
#include <utility>
#include "core/types.hpp"
#include "runtime/runtime.hpp"

namespace el {

// ------------------------------------------------------------ parameter kinds
template <class T>
struct Opt {
  std::optional<T> o;
  explicit operator bool() const { return o.has_value(); }
  const T& operator*() const { return *o; }
  const T* operator->() const { return &*o; }
  template <class U> T value_or(U&& u) const { return o ? *o : T(std::forward<U>(u)); }
};

struct Rest {
  Value* p;
  int64_t n;
  Value* begin() const { return p; }
  Value* end() const { return p + n; }
  Value operator[](int64_t i) const { return p[i]; }
  int64_t size() const { return n; }
};

// Short names for the common refinements.
using Str = Ref<String>;
using Sym = Ref<Symbol>;
using ConsP = Ref<Cons>;
using Int64 = Ref<Fixnum>;
using Nat = Ref<Natnum>;
using Char = Ref<Character>;
using Num = Ref<Number>;

// ------------------------------------------------------------ FromLisp
template <class T> struct FromLisp;
template <> struct FromLisp<Value> { static Value from(Value v) { return v; } };
template <LispType T> struct FromLisp<Ref<T>> { static Ref<T> from(Value v) { return as<T>(v); } };
// lisp.h CHECK_SYMBOL / XSYMBOL: with symbols-with-pos-enabled a symbol
// with position stands for its bare symbol (cold path: only after the tag
// check failed).
[[gnu::cold]] Value bare_symbol_or_signal(Value v);
template <> struct FromLisp<Ref<Symbol>> {
  [[gnu::always_inline]] static Ref<Symbol> from(Value v) {
    if (is<Symbol>(v)) [[likely]] return Ref<Symbol>::unchecked(v);
    return Ref<Symbol>::unchecked(bare_symbol_or_signal(v));
  }
};
template <class T> struct FromLisp<Opt<T>> {
  static Opt<T> from(Value v) {
    if (nilp(v)) return {};
    return {FromLisp<T>::from(v)};
  }
};

template <class T> concept Param = requires(Value v) { FromLisp<T>::from(v); };

// ------------------------------------------------------------ ToLisp
template <class T> struct ToLisp;
template <> struct ToLisp<Value> { static Value to(Value v) { return v; } };
template <LispType T> struct ToLisp<Ref<T>> { static Value to(Ref<T> r) { return r; } };
template <> struct ToLisp<bool> { static Value to(bool b) { return boolv(b); } };
template <std::integral I> requires(!std::is_same_v<I, bool>)
struct ToLisp<I> { static Value to(I i) { return make_integer(int64_t(i)); } };
template <> struct ToLisp<double> { static Value to(double d) { return make_float(d); } };

template <class T> concept Result = std::is_void_v<T> || requires(T t) { ToLisp<T>::to(t); };

// ------------------------------------------------------------ signature analysis
template <class T> inline constexpr bool is_opt_v = false;
template <class T> inline constexpr bool is_opt_v<Opt<T>> = true;

template <class F> struct Signature;
template <class R, class... A>
struct Signature<R (*)(A...)> {
  using Ret = R;
  using Args = std::tuple<A...>;
  static constexpr size_t arity = sizeof...(A);

  static constexpr bool rest = [] {
    if constexpr (arity == 0) return false;
    else return std::is_same_v<std::tuple_element_t<arity - 1, Args>, Rest>;
  }();
  static constexpr size_t fixed = rest ? arity - 1 : arity;

  static constexpr bool kinds[] = {is_opt_v<A>..., false};
  static constexpr bool rests[] = {std::is_same_v<A, Rest>..., false};

  static constexpr int16_t min_args = [] {
    int16_t n = 0;
    while (size_t(n) < fixed && !kinds[n]) ++n;
    return n;
  }();
  static constexpr int16_t max_args = rest ? MANY : int16_t(arity);

  // Well-formedness of the lambda list, checked at compile time.
  static constexpr bool well_formed = [] {
    for (size_t i = min_args; i < fixed; ++i) if (!kinds[i]) return false;   // required after &optional
    for (size_t i = 0; i < fixed; ++i) if (rests[i]) return false;           // &rest not last
    return true;
  }();
  static_assert(well_formed, "DEFUN: parameters must be REQUIRED... Opt<T>... [Rest]");
  static_assert((Param<A> && ...) || rest, "DEFUN: every parameter needs a FromLisp conversion");
  static_assert(Result<R>, "DEFUN: return type needs a ToLisp conversion");
  static_assert(fixed <= 8, "DEFUN: at most 8 positional parameters (use Rest)");
};

// The trampoline adapts the uniform (Value*, n) calling convention to F.
// call_subr guarantees `args` is padded with nil up to max_args.
template <auto F>
Value trampoline(Value* args, int64_t nargs) {
  using S = Signature<decltype(F)>;
  Value padded[8];
  if constexpr (S::rest) {
    if (nargs < int64_t(S::fixed)) {
      for (int64_t i = 0; i < nargs; ++i) padded[i] = args[i];
      for (size_t i = size_t(nargs); i < S::fixed; ++i) padded[i] = Qnil;
      args = padded;
      nargs = S::fixed;
    }
  }
  return [&]<size_t... I>(std::index_sequence<I...>) -> Value {
    auto call = [&] {
      if constexpr (S::rest)
        return F(FromLisp<std::tuple_element_t<I, typename S::Args>>::from(args[I])...,
                 Rest{args + S::fixed, nargs - int64_t(S::fixed)});
      else
        return F(FromLisp<std::tuple_element_t<I, typename S::Args>>::from(args[I])...);
    };
    if constexpr (std::is_void_v<typename S::Ret>) {
      call();
      return Qnil;
    } else {
      return ToLisp<typename S::Ret>::to(call());
    }
  }(std::make_index_sequence<S::fixed>{});
}

// ------------------------------------------------------------ registration
Value register_subr(const char* name, SubrFn fn, int16_t min_args, int16_t max_args);

template <auto F>
Value defsubr(const char* name) {
  using S = Signature<decltype(F)>;
  return register_subr(name, &trampoline<F>, S::min_args, S::max_args);
}

// Module initializers run after symbols exist, in priority order.
struct InitReg {
  void (*fn)();
  int priority;
  InitReg* next;
  InitReg(void (*f)(), int prio);
};
void run_initializers();

#define EL_CAT2(a, b) a##b
#define EL_CAT(a, b) EL_CAT2(a, b)

#define DEFUN(lname, ...) ::el::defsubr<+[] __VA_ARGS__>(lname)

// EL_INIT(name) { ...statements... }   — priority 100
// EL_INIT_PRIO(name, n) { ... }         — lower runs first
#define EL_INIT_PRIO(name, prio)                                   \
  static void name();                                              \
  static ::el::InitReg EL_CAT(name, _reg){&name, prio};            \
  static void name()
#define EL_INIT(name) EL_INIT_PRIO(name, 100)

#define DEFALIAS(alias, target) ::el::defalias_internal(alias, target)
void defalias_internal(const char* alias, const char* target);

}  // namespace el
