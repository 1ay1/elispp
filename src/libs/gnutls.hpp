// libs/gnutls.hpp — shared declarations of the gnutls.c port.
#pragma once
#include "core/value.hpp"
#include "gc/heap.hpp"
#if ELISPP_HAVE_GNUTLS
#include <gnutls/crypto.h>
#include <gnutls/gnutls.h>
#include <gnutls/x509.h>
#endif

namespace el {
#if ELISPP_HAVE_GNUTLS
const char* emacs_gnutls_strerror(int err);
#endif
}  // namespace el
