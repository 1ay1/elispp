// libs/gnutls.cpp — gnutls.c: cryptography primitives (gnutls-ciphers,
// -macs, -digests, -hash-mac, -hash-digest, -symmetric-encrypt/decrypt),
// error helpers and gnutls-available-p. TLS sessions on network processes
// live in libs/gnutls_tls.cpp.
#include <cstring>
#include "core/platform.hpp"
#include "libs/gnutls.hpp"
#include "prims/defun.hpp"

namespace el {

std::string extract_data_from_object(Value spec);   // prims/coding.cpp

#if ELISPP_HAVE_GNUTLS
const char* emacs_gnutls_strerror(int err) {
  const char* s = gnutls_strerror(err);
  return s ? s : "unknown";
}

namespace {

Value cipher_cache = Qnil;

Value as_spec(Value v) {
  if (stringp(v) || pvecp(v, PVec::Buffer)) return list1(v);
  if (!consp(v)) wrong_type(Qconsp, v);
  return v;
}
void clear_key(Value key) {
  if (stringp(XCAR(key))) funcall_lisp(Q<"clear-string">, {XCAR(key)});
}
Value pget(Value plist, Value k) { return funcall_lisp(Q<"plist-get">, {plist, k}); }
Value unibyte(const void* p, size_t n) { return make_string(std::string_view(static_cast<const char*>(p), n), false); }

Value ciphers() {
  Value out = Qnil;
  for (const gnutls_cipher_algorithm_t* g = gnutls_cipher_list(); *g; ++g) {
    gnutls_cipher_algorithm_t gca = *g;
    if (gca == GNUTLS_CIPHER_NULL) continue;
    const char* name = gnutls_cipher_get_name(gca);
    if (!name) continue;
    int64_t tag = gnutls_cipher_get_tag_size(gca);
    out = cons(list({intern(name), Q<":cipher-id">, make_fixnum(gca), Q<":type">, Q<"gnutls-symmetric-cipher">,
                     Q<":cipher-aead-capable">, tag == 0 ? Qnil : Qt, Q<":cipher-tagsize">, make_fixnum(tag),
                     Q<":cipher-blocksize">, make_fixnum(gnutls_cipher_get_block_size(gca)),
                     Q<":cipher-keysize">, make_fixnum(gnutls_cipher_get_key_size(gca)),
                     Q<":cipher-ivsize">, make_fixnum(gnutls_cipher_get_iv_size(gca))}),
               out);
  }
  return out;
}

Value macs() {
  Value out = Qnil;
  for (const gnutls_mac_algorithm_t* m = gnutls_mac_list(); *m; ++m) {
    gnutls_mac_algorithm_t gma = *m;
    out = cons(list({intern(gnutls_mac_get_name(gma)), Q<":mac-algorithm-id">, make_fixnum(gma), Q<":type">,
                     Q<"gnutls-mac-algorithm">, Q<":mac-algorithm-length">, make_fixnum(gnutls_hmac_get_len(gma)),
                     Q<":mac-algorithm-keysize">, make_fixnum(gnutls_mac_get_key_size(gma)),
                     Q<":mac-algorithm-noncesize">, make_fixnum(gnutls_mac_get_nonce_size(gma))}),
               out);
  }
  return out;
}

Value digests() {
  Value out = Qnil;
  for (const gnutls_digest_algorithm_t* d = gnutls_digest_list(); *d; ++d) {
    gnutls_digest_algorithm_t gda = *d;
    out = cons(list({intern(gnutls_digest_get_name(gda)), Q<":digest-algorithm-id">, make_fixnum(gda), Q<":type">,
                     Q<"gnutls-digest-algorithm">, Q<":digest-algorithm-length">,
                     make_fixnum(gnutls_hash_get_len(gda))}),
               out);
  }
  return out;
}

// Resolve METHOD (string, symbol key of ALIST, plist with ID-KEY, or the
// number) to its numeric id; 0 if unknown.
int resolve_id(Value& method, Value alist, Value id_key, const char* what) {
  int id = 0;
  Value info = Qnil;
  if (stringp(method)) method = intern(xstring(method)->sv());
  if (symbolp(method)) {
    info = funcall_lisp(Q<"assq">, {method, alist});
    if (!consp(info)) xsignal2(Qerror, make_string_auto(std::string("GnuTLS ") + what + " is invalid or not found"), method);
    info = XCDR(info);
  } else if (fixnump(method) && xfixnum(method) >= 0 && xfixnum(method) <= INT32_MAX) {
    id = int(xfixnum(method));
  } else {
    info = method;
  }
  if (consp(info)) {
    Value v = pget(info, id_key);
    if (fixnump(v) && xfixnum(v) >= 0 && xfixnum(v) <= INT32_MAX) id = int(xfixnum(v));
  }
  return id;
}

Value symmetric_aead(bool encrypting, gnutls_cipher_algorithm_t gca, const std::string& k, const std::string& iv,
                     const std::string& in, Value aead_auth) {
  const char* desc = encrypting ? "encrypt" : "decrypt";
  Value actual_iv = unibyte(iv.data(), iv.size());
  GcRoot k1(actual_iv);
  gnutls_aead_cipher_hd_t acipher;
  gnutls_datum_t key_datum = {(unsigned char*)k.data(), unsigned(k.size())};
  int ret = gnutls_aead_cipher_init(&acipher, gca, &key_datum);
  if (ret < GNUTLS_E_SUCCESS)
    error("GnuTLS AEAD cipher %s/%s initialization failed: %s", gnutls_cipher_get_name(gca), desc,
          emacs_gnutls_strerror(ret));
  size_t tag = gnutls_cipher_get_tag_size(gca);
  size_t storage_length = in.size() + tag;
  std::string storage(storage_length, '\0');
  std::string auth;
  if (!nilp(aead_auth)) {
    try {
      auth = extract_data_from_object(as_spec(aead_auth));
    } catch (...) { gnutls_aead_cipher_deinit(acipher); throw; }
  }
  ret = (encrypting ? gnutls_aead_cipher_encrypt : gnutls_aead_cipher_decrypt)(
      acipher, iv.data(), iv.size(), auth.empty() ? nullptr : auth.data(), auth.size(), tag, in.data(), in.size(),
      storage.data(), &storage_length);
  Value output = Qnil;
  if (ret >= GNUTLS_E_SUCCESS) output = unibyte(storage.data(), storage_length);
  el::platform::secure_zero(storage.data(), storage.size());
  gnutls_aead_cipher_deinit(acipher);
  if (ret < GNUTLS_E_SUCCESS)
    error(encrypting ? "GnuTLS AEAD cipher %s encryption failed: %s" : "GnuTLS AEAD cipher %s decryption failed: %s",
          gnutls_cipher_get_name(gca), emacs_gnutls_strerror(ret));
  return list2(output, actual_iv);
}

Value symmetric(bool encrypting, Value cipher, Value key, Value iv, Value input, Value aead_auth) {
  key = as_spec(key);
  GcRoot r1(key);
  input = as_spec(input);
  GcRoot r2(input);
  iv = as_spec(iv);
  GcRoot r3(iv);
  const char* desc = encrypting ? "encrypt" : "decrypt";
  if (nilp(cipher_cache)) cipher_cache = ciphers();
  auto gca = gnutls_cipher_algorithm_t(resolve_id(cipher, cipher_cache, Q<":cipher-id">, "cipher"));
  size_t key_size = gnutls_cipher_get_key_size(gca);
  if (key_size == 0) xsignal2(Qerror, make_string_auto("GnuTLS cipher is invalid or not found"), cipher);
  std::string kdata = extract_data_from_object(key);
  if (kdata.size() != key_size)
    error("GnuTLS cipher %s/%s key length %td is not equal to the required %td", gnutls_cipher_get_name(gca), desc,
          ptrdiff_t(kdata.size()), ptrdiff_t(key_size));
  std::string vdata = extract_data_from_object(iv);
  size_t iv_size = gnutls_cipher_get_iv_size(gca);
  if (vdata.size() != iv_size)
    error("GnuTLS cipher %s/%s IV length %td is not equal to the required %td", gnutls_cipher_get_name(gca), desc,
          ptrdiff_t(vdata.size()), ptrdiff_t(iv_size));
  Value actual_iv = unibyte(vdata.data(), vdata.size());
  GcRoot r4(actual_iv);
  std::string idata = extract_data_from_object(input);
  if (gnutls_cipher_get_tag_size(gca) > 0) {
    Value out = symmetric_aead(encrypting, gca, kdata, vdata, idata, aead_auth);
    clear_key(key);
    el::platform::secure_zero(kdata.data(), kdata.size());
    return out;
  }
  size_t block = gnutls_cipher_get_block_size(gca);
  if (idata.size() % block != 0)
    error("GnuTLS cipher %s/%s input block length %td is not a multiple of the required %td",
          gnutls_cipher_get_name(gca), desc, ptrdiff_t(idata.size()), ptrdiff_t(block));
  gnutls_cipher_hd_t h;
  gnutls_datum_t key_datum = {(unsigned char*)kdata.data(), unsigned(kdata.size())};
  int ret = gnutls_cipher_init(&h, gca, &key_datum, nullptr);
  if (ret < GNUTLS_E_SUCCESS)
    error("GnuTLS cipher %s/%s initialization failed: %s", gnutls_cipher_get_name(gca), desc,
          emacs_gnutls_strerror(ret));
  gnutls_cipher_set_iv(h, vdata.data(), vdata.size());
  std::string storage(idata.size(), '\0');
  ret = (encrypting ? gnutls_cipher_encrypt2 : gnutls_cipher_decrypt2)(h, idata.data(), idata.size(), storage.data(),
                                                                       storage.size());
  clear_key(key);
  el::platform::secure_zero(kdata.data(), kdata.size());
  gnutls_cipher_deinit(h);
  if (ret < GNUTLS_E_SUCCESS)
    error(encrypting ? "GnuTLS cipher %s encryption failed: %s" : "GnuTLS cipher %s decryption failed: %s",
          gnutls_cipher_get_name(gca), emacs_gnutls_strerror(ret));
  return list2(unibyte(storage.data(), storage.size()), actual_iv);
}

Value hash_mac(Value method, Value key, Value input) {
  input = as_spec(input);
  GcRoot r1(input);
  key = as_spec(key);
  GcRoot r2(key);
  Value alist = macs();
  GcRoot r3(alist);
  auto gma = gnutls_mac_algorithm_t(resolve_id(method, alist, Q<":mac-algorithm-id">, "MAC-method"));
  size_t len = gnutls_hmac_get_len(gma);
  if (len == 0) xsignal2(Qerror, make_string_auto("GnuTLS MAC-method is invalid or not found"), method);
  std::string kdata = extract_data_from_object(key);
  gnutls_hmac_hd_t h;
  int ret = gnutls_hmac_init(&h, gma, kdata.data(), kdata.size());
  if (ret < GNUTLS_E_SUCCESS)
    error("GnuTLS MAC %s initialization failed: %s", gnutls_mac_get_name(gma), emacs_gnutls_strerror(ret));
  std::string idata;
  try {
    idata = extract_data_from_object(input);
  } catch (...) { gnutls_hmac_deinit(h, nullptr); throw; }
  ret = gnutls_hmac(h, idata.data(), idata.size());
  clear_key(key);
  if (ret < GNUTLS_E_SUCCESS) {
    gnutls_hmac_deinit(h, nullptr);
    error("GnuTLS MAC %s application failed: %s", gnutls_mac_get_name(gma), emacs_gnutls_strerror(ret));
  }
  std::string out(len, '\0');
  gnutls_hmac_output(h, out.data());
  gnutls_hmac_deinit(h, nullptr);
  return unibyte(out.data(), out.size());
}

Value hash_digest(Value method, Value input) {
  input = as_spec(input);
  GcRoot r1(input);
  Value alist = digests();
  GcRoot r2(alist);
  auto gda = gnutls_digest_algorithm_t(resolve_id(method, alist, Q<":digest-algorithm-id">, "digest-method"));
  size_t len = gnutls_hash_get_len(gda);
  if (len == 0) xsignal2(Qerror, make_string_auto("GnuTLS digest-method is invalid or not found"), method);
  gnutls_hash_hd_t h;
  int ret = gnutls_hash_init(&h, gda);
  if (ret < GNUTLS_E_SUCCESS) error("GnuTLS digest initialization failed: %s", emacs_gnutls_strerror(ret));
  std::string idata;
  try {
    idata = extract_data_from_object(input);
  } catch (...) { gnutls_hash_deinit(h, nullptr); throw; }
  ret = gnutls_hash(h, idata.data(), idata.size());
  if (ret < GNUTLS_E_SUCCESS) {
    gnutls_hash_deinit(h, nullptr);
    error("GnuTLS digest application failed: %s", emacs_gnutls_strerror(ret));
  }
  std::string out(len, '\0');
  gnutls_hash_output(h, out.data());
  gnutls_hash_deinit(h, nullptr);
  return unibyte(out.data(), out.size());
}

}  // namespace
#endif

EL_INIT_PRIO(init_gnutls, 170) {
#if ELISPP_HAVE_GNUTLS
  defvar_lisp("libgnutls-version",
              make_fixnum(GNUTLS_VERSION_MAJOR * 10000 + GNUTLS_VERSION_MINOR * 100 + GNUTLS_VERSION_PATCH));
  staticpro(&cipher_cache);
  DEFUN("gnutls-ciphers", () -> Value { return ciphers(); });
  DEFUN("gnutls-macs", () -> Value { return macs(); });
  DEFUN("gnutls-digests", () -> Value { return digests(); });
  DEFUN("gnutls-hash-mac", (Value m, Value k, Value in) -> Value { return hash_mac(m, k, in); });
  DEFUN("gnutls-hash-digest", (Value m, Value in) -> Value { return hash_digest(m, in); });
  DEFUN("gnutls-symmetric-encrypt", (Value c, Value k, Value iv, Value in, Opt<Value> a) -> Value {
    return symmetric(true, c, k, iv, in, a.value_or(Qnil));
  });
  DEFUN("gnutls-symmetric-decrypt", (Value c, Value k, Value iv, Value in, Opt<Value> a) -> Value {
    return symmetric(false, c, k, iv, in, a.value_or(Qnil));
  });
  DEFUN("gnutls-available-p", () -> Value {
    Value caps = Qnil;
    caps = cons(Q<"gnutls">, caps);
    caps = cons(intern("ClientHello Padding"), caps);
    caps = cons(Q<"gnutls3">, caps);
    caps = cons(Q<"digests">, caps);
    caps = cons(Q<"ciphers">, caps);
    caps = cons(Q<"AEAD-ciphers">, caps);
    caps = cons(Q<"macs">, caps);
    for (unsigned ext = 0; ext < 100; ++ext) {
      const char* name = gnutls_ext_get_name(ext);
      if (!name) continue;
      Value cap = intern(name);
      if (nilp(funcall_lisp(Q<"memq">, {cap, caps}))) caps = cons(cap, caps);
    }
    return caps;
  });
#else
  defvar_lisp("libgnutls-version", make_fixnum(-1));
  DEFUN("gnutls-available-p", () -> Value { return Qnil; });
#endif
}

}  // namespace el
