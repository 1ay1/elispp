#pragma once
#include "core/value.hpp"
#include <gmp.h>

namespace el {

struct Bignum : VecLike { mpz_t z; };
inline Bignum* xbignum(Value v) { return static_cast<Bignum*>(xvec(v)); }

Value make_bignum_from_mpz(const mpz_t z);   // normalizes to fixnum if it fits
void integer_to_mpz(Value v, mpz_t out);     // out must be initialized
double integer_to_double(Value v);           // rounds to nearest (bignum.c)
double mpz_get_d_rounded(const mpz_t num);
Value double_to_integer(double d);           // truncates; signals overflow on inf/nan
std::string bignum_to_string(Value v, int base);

}  // namespace el
