// libs/gnutls_tls.cpp — gnutls.c TLS sessions on network processes:
// gnutls-boot (credentials, priority, handshake, peer verification),
// gnutls-bye/-deinit, peer status and certificate details, the error-code
// helpers, and the read/write/handshake hooks the process event loop uses
// (process.hpp tls_*).
#include <algorithm>
#include <cerrno>
#include <cstdarg>
#include <cstring>
#include <ctime>
#include <unistd.h>
#include "host/process.hpp"
#include "libs/gnutls.hpp"
#include "prims/defun.hpp"

namespace el {

enum Stage {
  STAGE_EMPTY = 0, STAGE_CRED_ALLOC, STAGE_FILES, STAGE_CALLBACKS, STAGE_INIT, STAGE_PRIORITY, STAGE_CRED_SET,
  STAGE_HANDSHAKE_CANDO = STAGE_CRED_SET, STAGE_TRANSPORT_POINTERS_SET, STAGE_HANDSHAKE_TRIED, STAGE_READY
};
constexpr int HANDSHAKES_LIMIT = 6000;   // GNUTLS_EMACS_HANDSHAKES_LIMIT
constexpr unsigned CERTIFICATE_NOT_MATCHING = 2;

struct TlsSession {
#if ELISPP_HAVE_GNUTLS
  gnutls_session_t state = nullptr;
  gnutls_certificate_credentials_t x509_cred = nullptr;
  gnutls_anon_client_credentials_t anon_cred = nullptr;
  std::vector<gnutls_x509_crt_t> certificates;
#endif
  int initstage = STAGE_EMPTY;
  bool active = false;   // gnutls_p
  bool complete_negotiation = false;
  int log_level = 0;
  unsigned peer_verification = 0, extra_peer_verification = 0;
  int handshakes_tried = 0;
};

#if ELISPP_HAVE_GNUTLS
static void deinit_certificates(TlsSession* s) {
  for (auto c : s->certificates) gnutls_x509_crt_deinit(c);
  s->certificates.clear();
}
static void free_session(TlsSession* s) {
  if (s->x509_cred) gnutls_certificate_free_credentials(s->x509_cred);
  if (s->anon_cred) gnutls_anon_free_client_credentials(s->anon_cred);
  if (s->state) gnutls_deinit(s->state);
  s->x509_cred = nullptr;
  s->anon_cred = nullptr;
  s->state = nullptr;
  deinit_certificates(s);
}
#endif

void tls_free(TlsSession* s) {
  if (!s) return;
#if ELISPP_HAVE_GNUTLS
  free_session(s);
#endif
  delete s;
}

bool tls_active(ProcObj* p) { return p->tls && p->tls->active; }
bool tls_ready(ProcObj* p) { return p->tls && p->tls->initstage == STAGE_READY; }

#if !ELISPP_HAVE_GNUTLS
ssize_t tls_read(ProcObj*, char*, size_t) { errno = EAGAIN; return -1; }
ssize_t tls_write(ProcObj*, const char*, size_t) { errno = EAGAIN; return 0; }
bool tls_pending(ProcObj*) { return false; }
void tls_deinit(ProcObj*) {}
void tls_boot_after_connect(ProcObj*) {}
bool tls_continue_handshakes() { return false; }
#else

static int global_log_level() {
  Value v = find_symbol_value(Q<"gnutls-log-level">);
  return fixnump(v) ? int(xfixnum(v)) : 0;
}
static void log_msg(int level, int max, const std::string& s) {
  if (level <= max) funcall_lisp(Q<"message">, {make_string_auto("gnutls.c: [%d] %s"), make_fixnum(level), make_string_auto(s)});
}

static Value make_error(int err) {
  switch (err) {
    case GNUTLS_E_SUCCESS: return Qt;
    case GNUTLS_E_AGAIN: return Q<"gnutls-e-again">;
    case GNUTLS_E_INTERRUPTED: return Q<"gnutls-e-interrupted">;
    case GNUTLS_E_INVALID_SESSION: return Q<"gnutls-e-invalid-session">;
  }
  return make_fixnum(err);
}

// emacs_gnutls_handle_error: 0 if fatal, else -1 with errno set.
static int handle_error(gnutls_session_t session, int err) {
  int max = global_log_level();
  const char* str = emacs_gnutls_strerror(err);
  int errnum = EINVAL, ret;
  if (gnutls_error_is_fatal(err)) {
    log_msg(err == GNUTLS_E_PREMATURE_TERMINATION ? 3 : 1, max, std::string("(Emacs) fatal error: ") + str);
    ret = 0;
  } else {
    ret = -1;
    if (err == GNUTLS_E_AGAIN) log_msg(3, max, std::string("(Emacs) retry: ") + str);
    log_msg(1, max, std::string("(Emacs) non-fatal error: ") + str);
    if (err == GNUTLS_E_AGAIN) errnum = EAGAIN;
    else if (err == GNUTLS_E_LARGE_PACKET || err == GNUTLS_E_PUSH_ERROR) errnum = EMSGSIZE;
    else if (err == GNUTLS_E_PREMATURE_TERMINATION) errnum = ECONNRESET;
  }
  if (err == GNUTLS_E_WARNING_ALERT_RECEIVED || err == GNUTLS_E_FATAL_ALERT_RECEIVED) {
    const char* a = gnutls_alert_get_name(gnutls_alert_get(session));
    log_msg(err == GNUTLS_E_FATAL_ALERT_RECEIVED ? 0 : 1, max, std::string("(Emacs) Received alert: ") + (a ? a : "unknown"));
  }
  errno = errnum;
  return ret;
}

static int nonblock_errno(gnutls_transport_ptr_t) {
  int err = errno;
  return err == EINPROGRESS || err == ENOTCONN ? EAGAIN : err;
}

// gnutls_try_handshake
static int try_handshake(ProcObj* p) {
  TlsSession* s = p->tls;
  bool non_blocking = p->nonblocking_client && !s->complete_negotiation;
  if (non_blocking) s->active = true;
  int ret;
  while ((ret = gnutls_handshake(s->state)) < 0) {
    if (handle_error(s->state, ret) == 0) break;   // fatal
    if (non_blocking && ret != GNUTLS_E_INTERRUPTED) break;
    // Blocking negotiation: let the peer answer (Emacs sleeps 10ms here).
    struct timespec delay = {0, 10 * 1000 * 1000};
    nanosleep(&delay, nullptr);
  }
  s->initstage = STAGE_HANDSHAKE_TRIED;
  if (ret == GNUTLS_E_SUCCESS) s->initstage = STAGE_READY;
  return ret;
}

static int emacs_handshake(ProcObj* p) {
  TlsSession* s = p->tls;
  if (s->initstage < STAGE_HANDSHAKE_CANDO) return -1;
  if (s->initstage < STAGE_TRANSPORT_POINTERS_SET) {
    gnutls_transport_set_ptr2(s->state, (gnutls_transport_ptr_t)(intptr_t)p->out_fd,
                              (gnutls_transport_ptr_t)(intptr_t)p->in_fd);
    if (p->nonblocking_client) gnutls_transport_set_errno_function(s->state, nonblock_errno);
    s->initstage = STAGE_TRANSPORT_POINTERS_SET;
  }
  return try_handshake(p);
}

ssize_t tls_write(ProcObj* p, const char* buf, size_t nbyte) {
  TlsSession* s = p->tls;
  if (s->initstage != STAGE_READY) { errno = EAGAIN; return 0; }
  ssize_t written = 0;
  while (nbyte > 0) {
    ssize_t r;
    do r = gnutls_record_send(s->state, buf, nbyte);
    while (r == GNUTLS_E_INTERRUPTED);
    if (r < 0) { handle_error(s->state, int(r)); break; }
    buf += r;
    nbyte -= size_t(r);
    written += r;
  }
  return written;
}

ssize_t tls_read(ProcObj* p, char* buf, size_t nbyte) {
  TlsSession* s = p->tls;
  if (s->initstage != STAGE_READY) { errno = EAGAIN; return -1; }
  ssize_t r;
  do r = gnutls_record_recv(s->state, buf, nbyte);
  while (r == GNUTLS_E_INTERRUPTED);
  if (r >= 0) return r;
  if (r == GNUTLS_E_UNEXPECTED_PACKET_LENGTH) return 0;   // the peer closed
  return handle_error(s->state, int(r));
}

bool tls_pending(ProcObj* p) {
  return tls_active(p) && p->tls->state && gnutls_record_check_pending(p->tls->state) > 0;
}

void tls_deinit(ProcObj* p) {
  TlsSession* s = p->tls;
  if (!s || !s->active) return;
  if (s->x509_cred) { gnutls_certificate_free_credentials(s->x509_cred); s->x509_cred = nullptr; }
  if (s->anon_cred) { gnutls_anon_free_client_credentials(s->anon_cred); s->anon_cred = nullptr; }
  if (s->state) {
    gnutls_deinit(s->state);
    s->state = nullptr;
    if (s->initstage >= STAGE_INIT) s->initstage = STAGE_INIT - 1;
  }
  deinit_certificates(s);
  s->active = false;
}

namespace {

ProcObj* check_process(Value proc) {
  if (!pvecp(proc, PVec::Process)) wrong_type(Q<"processp">, proc);
  return native_of<ProcObj>(proc);
}
TlsSession* session(ProcObj* p) {
  if (!p->tls) p->tls = new TlsSession;
  return p->tls;
}
Value pget(Value plist, Value k) { return funcall_lisp(Q<"plist-get">, {plist, k}); }
Value str(const char* s) { return make_string_auto(s ? s : ""); }
Value raw(const void* p, size_t n) { return make_string(std::string_view(static_cast<const char*>(p), n), true); }
void append(Value& res, Value k, Value v) { res = funcall_lisp(Q<"nconc">, {res, list2(k, v)}); }

// boot_error: a non-blocking client records the failure in its status;
// otherwise signal.
std::string vformat(const char* fmt, va_list ap) {
  char buf[512];
  vsnprintf(buf, sizeof buf, fmt, ap);
  return buf;
}
void boot_error(ProcObj* p, const char* fmt, ...) {
  va_list ap;
  va_start(ap, fmt);
  std::string m = vformat(fmt, ap);
  va_end(ap);
  if (p->nonblocking_client) {
    p->status = ProcObj::St::Failed;
    p->fail_msg = m;
  } else {
    error("%s", m.c_str());
  }
}

Value hex_string(const unsigned char* buf, size_t n, const char* prefix) {
  std::string out = prefix;
  char tmp[4];
  for (size_t i = 0; i < n; ++i) {
    snprintf(tmp, sizeof tmp, i == n - 1 ? "%02x" : "%02x:", buf[i]);
    out += tmp;
  }
  return make_string_auto(out);
}

Value export_pem(gnutls_x509_crt_t cert) {
  size_t size = 0;
  int err = gnutls_x509_crt_export(cert, GNUTLS_X509_FMT_PEM, nullptr, &size);
  if (err == GNUTLS_E_SHORT_MEMORY_BUFFER) {
    std::string buf(size, '\0');
    err = gnutls_x509_crt_export(cert, GNUTLS_X509_FMT_PEM, buf.data(), &size);
    if (err < GNUTLS_E_SUCCESS) error("GnuTLS certificate export error: %s", emacs_gnutls_strerror(err));
    return make_string_auto(std::string(buf.c_str()));
  }
  if (err < GNUTLS_E_SUCCESS) error("GnuTLS certificate export error: %s", emacs_gnutls_strerror(err));
  return Qnil;
}

// Fetch a variable-size buffer via the GnuTLS "call with NULL first" idiom.
template <class F>
bool fetch(F f, std::string& out) {
  size_t size = 0;
  if (f(nullptr, &size) != GNUTLS_E_SHORT_MEMORY_BUFFER) return false;
  out.assign(size, '\0');
  if (f(out.data(), &size) < GNUTLS_E_SUCCESS) return false;
  out.resize(size);
  return true;
}

// emacs_gnutls_certificate_details
Value certificate_details(gnutls_x509_crt_t cert) {
  Value res = Qnil;
  GcRoot k(res);
  int version = gnutls_x509_crt_get_version(cert);
  if (version >= GNUTLS_E_SUCCESS) append(res, Q<":version">, make_fixnum(version));
  std::string b;
  if (fetch([&](void* d, size_t* n) { return gnutls_x509_crt_get_serial(cert, d, n); }, b))
    append(res, Q<":serial-number">, hex_string((const unsigned char*)b.data(), b.size(), ""));
  if (fetch([&](void* d, size_t* n) { return gnutls_x509_crt_get_issuer_dn(cert, (char*)d, n); }, b))
    append(res, Q<":issuer">, raw(b.data(), strnlen(b.data(), b.size())));
  {
    char buf[32];
    struct tm t;
    time_t tim = gnutls_x509_crt_get_activation_time(cert);
    if (gmtime_r(&tim, &t) && strftime(buf, sizeof buf, "%Y-%m-%d", &t)) append(res, Q<":valid-from">, str(buf));
    tim = gnutls_x509_crt_get_expiration_time(cert);
    if (gmtime_r(&tim, &t) && strftime(buf, sizeof buf, "%Y-%m-%d", &t)) append(res, Q<":valid-to">, str(buf));
  }
  if (fetch([&](void* d, size_t* n) { return gnutls_x509_crt_get_dn(cert, (char*)d, n); }, b))
    append(res, Q<":subject">, raw(b.data(), strnlen(b.data(), b.size())));
  {
    unsigned bits;
    int err = gnutls_x509_crt_get_pk_algorithm(cert, &bits);
    if (err >= GNUTLS_E_SUCCESS) {
      const char* name = gnutls_pk_algorithm_get_name(gnutls_pk_algorithm_t(err));
      if (name) append(res, Q<":public-key-algorithm">, str(name));
      name = gnutls_sec_param_get_name(gnutls_pk_bits_to_sec_param(gnutls_pk_algorithm_t(err), bits));
      append(res, Q<":certificate-security-level">, str(name));
    }
  }
  if (fetch([&](void* d, size_t* n) { return gnutls_x509_crt_get_issuer_unique_id(cert, (char*)d, n); }, b))
    append(res, Q<":issuer-unique-id">, raw(b.data(), b.size()));
  if (fetch([&](void* d, size_t* n) { return gnutls_x509_crt_get_subject_unique_id(cert, (char*)d, n); }, b))
    append(res, Q<":subject-unique-id">, raw(b.data(), b.size()));
  {
    int err = gnutls_x509_crt_get_signature_algorithm(cert);
    if (err >= GNUTLS_E_SUCCESS) {
      const char* name = gnutls_sign_get_name(gnutls_sign_algorithm_t(err));
      if (name) append(res, Q<":signature-algorithm">, str(name));
    }
  }
  if (fetch([&](void* d, size_t* n) { return gnutls_x509_crt_get_key_id(cert, 0, (unsigned char*)d, n); }, b))
    append(res, Q<":public-key-id">, hex_string((const unsigned char*)b.data(), b.size(), "sha1:"));
  if (fetch([&](void* d, size_t* n) { return gnutls_x509_crt_get_key_id(cert, GNUTLS_KEYID_USE_SHA256, (unsigned char*)d, n); }, b))
    append(res, Q<":public-key-id-sha256">, hex_string((const unsigned char*)b.data(), b.size(), "sha256:"));
  if (fetch([&](void* d, size_t* n) { return gnutls_x509_crt_get_fingerprint(cert, GNUTLS_DIG_SHA1, d, n); }, b))
    append(res, Q<":certificate-id">, hex_string((const unsigned char*)b.data(), b.size(), "sha1:"));
  append(res, Q<":pem">, export_pem(cert));
  return res;
}

Value peer_status(Value proc) {
  ProcObj* p = check_process(proc);
  TlsSession* s = p->tls;
  if (!s || s->initstage != STAGE_READY) return Qnil;
  Value warnings = Qnil, result = Qnil;
  GcRoot k1(warnings), k2(result);
  unsigned v = s->peer_verification;
  struct { unsigned bit; const char* kw; } flags[] = {
      {GNUTLS_CERT_INVALID, ":invalid"}, {GNUTLS_CERT_REVOKED, ":revoked"},
      {GNUTLS_CERT_SIGNER_NOT_FOUND, ":unknown-ca"}, {GNUTLS_CERT_SIGNER_NOT_CA, ":not-ca"},
      {GNUTLS_CERT_INSECURE_ALGORITHM, ":insecure"}, {GNUTLS_CERT_NOT_ACTIVATED, ":not-activated"},
      {GNUTLS_CERT_EXPIRED, ":expired"}, {GNUTLS_CERT_SIGNATURE_FAILURE, ":signature-failure"},
      {GNUTLS_CERT_REVOCATION_DATA_SUPERSEDED, ":revocation-data-superseded"},
      {GNUTLS_CERT_REVOCATION_DATA_ISSUED_IN_FUTURE, ":revocation-data-issued-in-future"},
      {GNUTLS_CERT_SIGNER_CONSTRAINTS_FAILURE, ":signer-constraints-failure"},
      {GNUTLS_CERT_PURPOSE_MISMATCH, ":purpose-mismatch"},
      {GNUTLS_CERT_MISSING_OCSP_STATUS, ":missing-ocsp-status"},
      {GNUTLS_CERT_INVALID_OCSP_STATUS, ":invalid-ocsp-status"}};
  for (auto& f : flags)
    if (v & f.bit) warnings = cons(intern(f.kw), warnings);
  if (s->extra_peer_verification & CERTIFICATE_NOT_MATCHING) warnings = cons(Q<":no-host-match">, warnings);
  if (!s->certificates.empty() && gnutls_x509_crt_check_issuer(s->certificates[0], s->certificates[0]))
    warnings = cons(Q<":self-signed">, warnings);
  if (!nilp(warnings)) result = list2(Q<":warnings">, warnings);
  if (!s->certificates.empty()) {
    Value certs = Qnil;
    GcRoot k3(certs);
    for (auto c : s->certificates) certs = funcall_lisp(Q<"nconc">, {certs, list1(certificate_details(c))});
    append(result, Q<":certificates">, certs);
    append(result, Q<":certificate">, XCAR(certs));
  }
  gnutls_session_t st = s->state;
  int bits = gnutls_dh_get_prime_bits(st);
  if (bits > 0) append(result, Q<":diffie-hellman-prime-bits">, make_fixnum(bits));
  append(result, Q<":key-exchange">, str(gnutls_kx_get_name(gnutls_kx_get(st))));
  gnutls_protocol_t proto = gnutls_protocol_get_version(st);
  append(result, Q<":protocol">, str(gnutls_protocol_get_name(proto)));
  append(result, Q<":cipher">, str(gnutls_cipher_get_name(gnutls_cipher_get(st))));
  append(result, Q<":mac">, str(gnutls_mac_get_name(gnutls_mac_get(st))));
  append(result, Q<":encrypt-then-mac">, gnutls_session_etm_status(st) ? Qt : Qnil);
  if (proto <= GNUTLS_TLS1_2) append(result, Q<":safe-renegotiation">, gnutls_safe_renegotiation_status(st) ? Qt : Qnil);
  return result;
}

Value warning_describe(Value sym) {
  if (!symbolp(sym)) wrong_type(Qsymbolp, sym);
  static const struct { const char* kw; const char* msg; } descs[] = {
      {":invalid", "certificate could not be verified"},
      {":revoked", "certificate was revoked (CRL)"},
      {":self-signed", "certificate signer was not found (self-signed)"},
      {":unknown-ca", "the certificate was signed by an unknown and therefore untrusted authority"},
      {":not-ca", "certificate signer is not a CA"},
      {":insecure", "certificate was signed with an insecure algorithm"},
      {":not-activated", "certificate is not yet activated"},
      {":expired", "certificate has expired"},
      {":no-host-match", "certificate host does not match hostname"},
      {":signature-failure", "certificate signature could not be verified"},
      {":revocation-data-superseded", "certificate revocation data are old and have been superseded"},
      {":revocation-data-issued-in-future", "certificate revocation data have a future issue date"},
      {":signer-constraints-failure", "certificate signer constraints were violated"},
      {":purpose-mismatch", "certificate does not match the intended purpose"},
      {":missing-ocsp-status", "certificate requires the server to send a OCSP certificate status, but no status was received"},
      {":invalid-ocsp-status", "the received OCSP certificate status is invalid"}};
  for (auto& d : descs)
    if (symbol_name(sym) == d.kw) return str(d.msg);
  return Qnil;
}

// gnutls_verify_boot
Value verify_boot(ProcObj* p, Value proplist) {
  TlsSession* s = p->tls;
  gnutls_session_t state = s->state;
  int max = s->log_level;
  if (nilp(proplist)) proplist = funcall_lisp(Q<"cdr">, {pget(p->contact, Q<":tls-parameters">)});
  Value verify_error = pget(proplist, Q<":verify-error">), hostname = pget(proplist, Q<":hostname">);
  bool verify_all = verify_error == Qt;
  if (!verify_all && !nilp(verify_error) && !consp(verify_error)) {
    boot_error(p, "gnutls-boot: invalid :verify_error parameter (not a list)");
    return Qnil;
  }
  if (!stringp(hostname)) {
    boot_error(p, "gnutls-boot: invalid :hostname parameter (not a string)");
    return Qnil;
  }
  std::string host(xstring(hostname)->sv());
  unsigned verification;
  int ret = gnutls_certificate_verify_peers2(state, &verification);
  if (ret < GNUTLS_E_SUCCESS) return make_error(ret);
  s->peer_verification = verification;
  Value warnings = pget(peer_status(p->self), Q<":warnings">);
  for (Value l = warnings; consp(l); l = XCDR(l)) {
    Value m = warning_describe(XCAR(l));
    if (!nilp(m)) log_msg(1, max, "(Emacs) verification: " + std::string(xstring(m)->sv()));
  }
  auto wants = [&](Value k) { return verify_all || !nilp(funcall_lisp(Q<"member">, {k, verify_error})); };
  if (verification != 0) {
    if (wants(Q<":trustfiles">)) {
      tls_deinit(p);
      boot_error(p, "Certificate validation failed %s, verification code %x", host.c_str(), verification);
      return Qnil;
    }
    log_msg(1, max, "(Emacs) certificate validation failed: " + host);
  }
  if (gnutls_certificate_type_get(state) == GNUTLS_CRT_X509) {
    unsigned n;
    const gnutls_datum_t* list = gnutls_certificate_get_peers(state, &n);
    if (!list) {
      tls_deinit(p);
      boot_error(p, "No x509 certificate was found\n");
      return Qnil;
    }
    s->certificates.assign(n, nullptr);
    int failed = 0;
    for (int i = int(n) - 1; i >= 0; --i) {
      gnutls_x509_crt_t cert;
      gnutls_x509_crt_init(&cert);
      if (ret < GNUTLS_E_SUCCESS) failed = ret;
      else {
        ret = gnutls_x509_crt_import(cert, &list[i], GNUTLS_X509_FMT_DER);
        if (ret < GNUTLS_E_SUCCESS) failed = ret;
      }
      s->certificates[size_t(i)] = cert;
    }
    if (failed) {
      deinit_certificates(s);
      return make_error(failed);
    }
    if (!gnutls_x509_crt_check_hostname(s->certificates[0], host.c_str())) {
      s->extra_peer_verification |= CERTIFICATE_NOT_MATCHING;
      if (wants(Q<":hostname">)) {
        tls_deinit(p);
        boot_error(p, "The x509 certificate does not match \"%s\"", host.c_str());
        return Qnil;
      }
      log_msg(1, max, "(Emacs) x509 certificate does not match: " + host);
    }
  }
  s->active = true;
  return make_error(ret);
}

bool ip_address_p(const std::string& s) {
  for (char c : s)
    if (!(c == '.' || c == ':' || (c >= '0' && c <= '9'))) return false;
  return true;
}

unsigned key_file2_flags(Value flags) {
  static const struct { const char* name; unsigned v; } tab[] = {
      {"GNUTLS_PKCS_PLAIN", GNUTLS_PKCS_PLAIN}, {"GNUTLS_PKCS_PKCS12_3DES", GNUTLS_PKCS_PKCS12_3DES},
      {"GNUTLS_PKCS_PKCS12_ARCFOUR", GNUTLS_PKCS_PKCS12_ARCFOUR}, {"GNUTLS_PKCS_PKCS12_RC2_40", GNUTLS_PKCS_PKCS12_RC2_40},
      {"GNUTLS_PKCS_PBES2_3DES", GNUTLS_PKCS_PBES2_3DES}, {"GNUTLS_PKCS_PBES2_AES_128", GNUTLS_PKCS_PBES2_AES_128},
      {"GNUTLS_PKCS_PBES2_AES_192", GNUTLS_PKCS_PBES2_AES_192}, {"GNUTLS_PKCS_PBES2_AES_256", GNUTLS_PKCS_PBES2_AES_256},
      {"GNUTLS_PKCS_NULL_PASSWORD", GNUTLS_PKCS_NULL_PASSWORD}, {"GNUTLS_PKCS_PBES2_DES", GNUTLS_PKCS_PBES2_DES},
      {"GNUTLS_PKCS_PBES1_DES_MD5", GNUTLS_PKCS_PBES1_DES_MD5},
      {"GNUTLS_PKCS_PBES2_GOST_TC26Z", GNUTLS_PKCS_PBES2_GOST_TC26Z},
      {"GNUTLS_PKCS_PBES2_GOST_CPA", GNUTLS_PKCS_PBES2_GOST_CPA}, {"GNUTLS_PKCS_PBES2_GOST_CPB", GNUTLS_PKCS_PBES2_GOST_CPB},
      {"GNUTLS_PKCS_PBES2_GOST_CPC", GNUTLS_PKCS_PBES2_GOST_CPC}, {"GNUTLS_PKCS_PBES2_GOST_CPD", GNUTLS_PKCS_PBES2_GOST_CPD}};
  unsigned rv = 0;
  for (Value l = flags; consp(l); l = XCDR(l))
    if (symbolp(XCAR(l)))
      for (auto& t : tab)
        if (symbol_name(XCAR(l)) == t.name) rv |= t.v;
  return rv;
}

bool global_initialized = false;

std::string encode_file(Value f) { return std::string(xstring(funcall_lisp(Q<"encode-coding-string">, {f, Q<"utf-8">, Qt}))->sv()); }

Value boot(Value proc, Value type, Value proplist) {
  ProcObj* p = check_process(proc);
  if (!symbolp(type)) wrong_type(Qsymbolp, type);
  if (!nilp(proplist) && !consp(proplist)) wrong_type(Qlistp, proplist);
  if (type != Q<"gnutls-x509pki"> && type != Q<"gnutls-anon">) {
    boot_error(p, "Invalid GnuTLS credential type");
    return Qnil;
  }
  Value hostname = pget(proplist, Q<":hostname">), priority = pget(proplist, Q<":priority">);
  Value trustfiles = pget(proplist, Q<":trustfiles">), keylist = pget(proplist, Q<":keylist">);
  Value crlfiles = pget(proplist, Q<":crlfiles">), loglevel = pget(proplist, Q<":loglevel">);
  Value prime_bits = pget(proplist, Q<":min-prime-bits">), pass = pget(proplist, Q<":pass">);
  Value flags = pget(proplist, Q<":flags">);
  if (!stringp(hostname)) {
    boot_error(p, "gnutls-boot: invalid :hostname parameter (not a string)");
    return Qnil;
  }
  std::string host(xstring(hostname)->sv());
  int max = 0;
  if (fixnump(loglevel) || bignump(loglevel)) {
    int level = fixnump(loglevel) ? int(std::clamp<int64_t>(xfixnum(loglevel), INT32_MIN, INT32_MAX))
                                  : (nilp(funcall_lisp(Q<"natnump">, {loglevel})) ? INT32_MIN : INT32_MAX);
    gnutls_global_set_log_level(level);
    max = level;
  }
  log_msg(1, max, "(Emacs) connecting to host: " + host);
  if (!global_initialized) {
    int r = gnutls_global_init();
    if (r != GNUTLS_E_SUCCESS) return make_error(r);
    global_initialized = true;
  }
  TlsSession* s = session(p);
  // Deallocate any credentials PROC already has.
  s->active = true;
  tls_deinit(p);
  s->log_level = max;
  s->initstage = STAGE_EMPTY;
  int ret;
  if (type == Q<"gnutls-x509pki">) {
    gnutls_certificate_allocate_credentials(&s->x509_cred);
    unsigned vflags = GNUTLS_VERIFY_ALLOW_X509_V1_CA_CRT;
    Value vf = pget(proplist, Q<":verify-flags">);
    if (fixnump(vf) && xfixnum(vf) >= 0 && xfixnum(vf) <= UINT32_MAX) vflags = unsigned(xfixnum(vf));
    gnutls_certificate_set_verify_flags(s->x509_cred, vflags);
  } else {
    gnutls_anon_allocate_client_credentials(&s->anon_cred);
  }
  s->initstage = STAGE_CRED_ALLOC;
  if (type == Q<"gnutls-x509pki">) {
    auto fmt = GNUTLS_X509_FMT_PEM;
    ret = gnutls_certificate_set_x509_system_trust(s->x509_cred);
    if (ret < GNUTLS_E_SUCCESS) log_msg(4, max, "setting system trust failed with code " + std::to_string(ret));
    for (Value l = trustfiles; consp(l); l = XCDR(l)) {
      Value f = XCAR(l);
      if (!stringp(f)) {
        tls_deinit(p);
        boot_error(p, "Invalid trustfile");
        return Qnil;
      }
      log_msg(1, max, "(Emacs) setting the trustfile:  " + std::string(xstring(f)->sv()));
      ret = gnutls_certificate_set_x509_trust_file(s->x509_cred, encode_file(f).c_str(), fmt);
      if (ret < GNUTLS_E_SUCCESS) return make_error(ret);
    }
    for (Value l = crlfiles; consp(l); l = XCDR(l)) {
      Value f = XCAR(l);
      if (!stringp(f)) {
        tls_deinit(p);
        boot_error(p, "Invalid CRL file");
        return Qnil;
      }
      ret = gnutls_certificate_set_x509_crl_file(s->x509_cred, encode_file(f).c_str(), fmt);
      if (ret < GNUTLS_E_SUCCESS) return make_error(ret);
    }
    for (Value l = keylist; consp(l); l = XCDR(l)) {
      Value keyfile = funcall_lisp(Q<"car">, {XCAR(l)});
      Value certfile = funcall_lisp(Q<"car">, {funcall_lisp(Q<"cdr">, {XCAR(l)})});
      if (!stringp(keyfile) || !stringp(certfile)) {
        tls_deinit(p);
        boot_error(p, stringp(keyfile) ? "Invalid client cert file" : "Invalid client key file");
        return Qnil;
      }
      std::string kf = encode_file(keyfile), cf = encode_file(certfile);
      if (!nilp(funcall_lisp(Q<"plist-member">, {proplist, Q<":pass">})))
        ret = gnutls_certificate_set_x509_key_file2(s->x509_cred, cf.c_str(), kf.c_str(), fmt,
                                                    stringp(pass) ? std::string(xstring(pass)->sv()).c_str() : nullptr,
                                                    key_file2_flags(flags));
      else
        ret = gnutls_certificate_set_x509_key_file(s->x509_cred, cf.c_str(), kf.c_str(), fmt);
      if (ret < GNUTLS_E_SUCCESS) return make_error(ret);
    }
  }
  s->initstage = STAGE_FILES;
  s->initstage = STAGE_CALLBACKS;
  unsigned gflags = GNUTLS_CLIENT;
  if (p->nonblocking_client) gflags |= GNUTLS_NONBLOCK;
  ret = gnutls_init(&s->state, gflags);
  if (ret < GNUTLS_E_SUCCESS) return make_error(ret);
  s->initstage = STAGE_INIT;
  std::string prio = stringp(priority) ? std::string(xstring(priority)->sv()) : "NORMAL";
  ret = gnutls_priority_set_direct(s->state, prio.c_str(), nullptr);
  if (ret < GNUTLS_E_SUCCESS) return make_error(ret);
  s->initstage = STAGE_PRIORITY;
  if (fixnump(prime_bits)) gnutls_dh_set_prime_bits(s->state, unsigned(xfixnum(prime_bits)));
  ret = type == Q<"gnutls-x509pki"> ? gnutls_credentials_set(s->state, GNUTLS_CRD_CERTIFICATE, s->x509_cred)
                                     : gnutls_credentials_set(s->state, GNUTLS_CRD_ANON, s->anon_cred);
  if (ret < GNUTLS_E_SUCCESS) return make_error(ret);
  if (!ip_address_p(host)) {
    ret = gnutls_server_name_set(s->state, GNUTLS_NAME_DNS, host.data(), host.size());
    if (ret < GNUTLS_E_SUCCESS) return make_error(ret);
  }
  s->complete_negotiation = !nilp(pget(proplist, Q<":complete-negotiation">));
  s->initstage = STAGE_CRED_SET;
  ret = emacs_handshake(p);
  if (ret < GNUTLS_E_SUCCESS) return make_error(ret);
  return verify_boot(p, proplist);
}

int error_code(Value err, bool* ok) {
  *ok = true;
  if (symbolp(err)) {
    Value code = funcall_lisp(Q<"get">, {err, Q<"gnutls-code">});
    if (!fixnump(code) && !floatp(code)) { *ok = false; return 0; }
    err = code;
  }
  if (!fixnump(err) || xfixnum(err) < INT32_MIN || xfixnum(err) > INT32_MAX) { *ok = false; return 1; }
  return int(xfixnum(err));
}

}  // namespace

// process.c: a :nowait connection with :tls-parameters became connected.
void tls_boot_after_connect(ProcObj* p) {
  Value params = p->tls_boot_parameters;
  if (nilp(params)) return;
  GcRoot k(params);
  Value r = boot(p->self, XCAR(params), XCDR(params));
  GcRoot k2(r);
  if (tls_ready(p)) {
    p->tls_boot_parameters = Qnil;
    finish_after_tls_connection(p);
  } else if (!p->tls || p->tls->initstage != STAGE_HANDSHAKE_TRIED) {
    // deactivate_process
    if (p->in_fd >= 0) close(p->in_fd);
    if (p->out_fd >= 0 && p->out_fd != p->in_fd) close(p->out_fd);
    p->in_fd = p->out_fd = -1;
    p->status = ProcObj::St::Failed;
    p->fail_msg = nilp(r) ? "TLS negotiation failed" : std::string(xstring(funcall_lisp(Q<"format">, {make_string_auto("%s"), r}))->sv());
    p->status_changed = true;
  }
}

// wait_reading_process_output: continue pending non-blocking handshakes.
bool tls_continue_handshakes() {
  bool retry = false;
  for (Value v : process_table()) {
    ProcObj* p = native_of<ProcObj>(v);
    TlsSession* s = p->tls;
    if (!s || s->initstage != STAGE_HANDSHAKE_TRIED || !p->nonblocking_client || p->connect_watch >= 0)
      continue;
    if (p->in_fd < 0) continue;
    try_handshake(p);
    s->handshakes_tried++;
    if (s->initstage == STAGE_READY) {
      GcRoot k(v);
      verify_boot(p, Qnil);
      finish_after_tls_connection(p);
    } else {
      retry = true;
      if (s->handshakes_tried > HANDSHAKES_LIMIT) {
        if (p->in_fd >= 0) close(p->in_fd);
        if (p->out_fd >= 0 && p->out_fd != p->in_fd) close(p->out_fd);
        p->in_fd = p->out_fd = -1;
        p->status = ProcObj::St::Failed;
        p->fail_msg = "TLS negotiation failed";
        p->status_changed = true;
      }
    }
  }
  return retry;
}
#endif

EL_INIT_PRIO(init_gnutls_tls, 171) {
  defvar_lisp("gnutls-log-level", make_fixnum(0));
#if ELISPP_HAVE_GNUTLS
  funcall_lisp(Q<"put">, {Q<"gnutls-e-interrupted">, Q<"gnutls-code">, make_fixnum(GNUTLS_E_INTERRUPTED)});
  funcall_lisp(Q<"put">, {Q<"gnutls-e-again">, Q<"gnutls-code">, make_fixnum(GNUTLS_E_AGAIN)});
  funcall_lisp(Q<"put">, {Q<"gnutls-e-invalid-session">, Q<"gnutls-code">, make_fixnum(GNUTLS_E_INVALID_SESSION)});
  funcall_lisp(Q<"put">, {Q<"gnutls-e-not-ready-for-handshake">, Q<"gnutls-code">, make_fixnum(GNUTLS_E_APPLICATION_ERROR_MIN)});

  DEFUN("gnutls-boot", (Value proc, Value type, Value proplist) -> Value { return boot(proc, type, proplist); });
  DEFUN("gnutls-bye", (Value proc, Value cont) -> Value {
    ProcObj* p = check_process(proc);
    TlsSession* s = session(p);
    deinit_certificates(s);
    if (!s->state) return make_error(GNUTLS_E_INVALID_SESSION);
    return make_error(gnutls_bye(s->state, nilp(cont) ? GNUTLS_SHUT_RDWR : GNUTLS_SHUT_WR));
  });
  DEFUN("gnutls-deinit", (Value proc) -> Value {
    ProcObj* p = check_process(proc);
    if (!tls_active(p)) return Qnil;
    tls_deinit(p);
    return Qt;
  });
  DEFUN("gnutls-get-initstage", (Value proc) -> Value {
    ProcObj* p = check_process(proc);
    return make_fixnum(p->tls ? p->tls->initstage : STAGE_EMPTY);
  });
  DEFUN("gnutls-asynchronous-parameters", (Value proc, Value params) -> Value {
    check_process(proc)->tls_boot_parameters = params;
    return Qnil;
  });
  DEFUN("gnutls-errorp", (Value err) -> bool { return !(err == Qt || err == Q<"gnutls-e-again">); });
  DEFUN("gnutls-error-fatalp", (Value err) -> Value {
    if (err == Qt) return Qnil;
    bool ok;
    int code = error_code(err, &ok);
    if (!ok) error(symbolp(err) ? "Symbol has no numeric gnutls-code property" : "Not an error symbol or code");
    return gnutls_error_is_fatal(code) ? Qt : Qnil;
  });
  DEFUN("gnutls-error-string", (Value err) -> Value {
    if (err == Qt) return str("Not an error");
    bool ok;
    int code = error_code(err, &ok);
    if (!ok) return str(symbolp(err) ? "Symbol has no numeric gnutls-code property" : "Not an error symbol or code");
    return str(emacs_gnutls_strerror(code));
  });
  DEFUN("gnutls-peer-status", (Value proc) -> Value { return peer_status(proc); });
  DEFUN("gnutls-peer-status-warning-describe", (Value sym) -> Value { return warning_describe(sym); });
  DEFUN("gnutls-format-certificate", (Str cert) -> Value {
    gnutls_x509_crt_t crt;
    int err = gnutls_x509_crt_init(&crt);
    if (err < GNUTLS_E_SUCCESS) error("gnutls-format-certificate error: %s", emacs_gnutls_strerror(err));
    std::string data(xstring(cert.value())->sv());
    gnutls_datum_t d = {(unsigned char*)data.data(), unsigned(strlen(data.c_str()))};
    err = gnutls_x509_crt_import(crt, &d, GNUTLS_X509_FMT_PEM);
    if (err < GNUTLS_E_SUCCESS) {
      gnutls_x509_crt_deinit(crt);
      error("gnutls-format-certificate error: %s", emacs_gnutls_strerror(err));
    }
    gnutls_datum_t out;
    err = gnutls_x509_crt_print(crt, GNUTLS_CRT_PRINT_FULL, &out);
    if (err < GNUTLS_E_SUCCESS) {
      gnutls_x509_crt_deinit(crt);
      error("gnutls-format-certificate error: %s", emacs_gnutls_strerror(err));
    }
    Value r = make_string(std::string_view((const char*)out.data, out.size), false);
    gnutls_free(out.data);
    gnutls_x509_crt_deinit(crt);
    return r;
  });
#endif
}

}  // namespace el
