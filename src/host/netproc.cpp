// host/netproc.cpp — network processes (process.c): make-network-process
// for stream/datagram/seqpacket sockets over IPv4, IPv6 and local sockets,
// as clients (blocking or :nowait) and servers, plus address conversion,
// lookup and socket options.
//
// A client's socket becomes the process's in/out fd; the event loop then
// treats it like a pipe. A server's listening socket is watched through the
// fd registration API and every accepted connection becomes a new process
// with the server's filter/sentinel, named "SERVER <HOST:PORT>".
#include <arpa/inet.h>
#include <cerrno>
#include <cstring>
#include <fcntl.h>
#include <net/if.h>
#include <netdb.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <unistd.h>
#include <ifaddrs.h>
#include <poll.h>
#include <sys/ioctl.h>
#include "core/platform.hpp"
#include "host/process.hpp"
#include "prims/defun.hpp"
#include "prims/strings.hpp"

namespace el {

static Value call(Value f, std::initializer_list<Value> a) { return funcall_lisp(f, a); }
static Value var(Value s) {
  Value v = find_symbol_value(s);
  return v == Qunbound ? Qnil : v;
}
static Value pget(Value plist, Value key) { return call(Q<"plist-get">, {plist, key}); }
static Value pput(Value plist, Value key, Value val) { return call(Q<"plist-put">, {plist, key, val}); }

union USockaddr {
  sockaddr sa;
  sockaddr_in in;
  sockaddr_in6 in6;
  sockaddr_un un;
  sockaddr_storage st;
};

// ------------------------------------------------------------ addresses
Value conv_sockaddr_to_lisp(const sockaddr* sa, socklen_t len) {
  if (len < socklen_t(offsetof(sockaddr, sa_family) + sizeof sa->sa_family)) return make_unibyte_string("");
  switch (sa->sa_family) {
    case AF_INET: {
      auto* sin = reinterpret_cast<const sockaddr_in*>(sa);
      Value v = make_vector(5, Qnil);
      auto* cp = reinterpret_cast<const unsigned char*>(&sin->sin_addr);
      for (int i = 0; i < 4; ++i) xvector(v)->items()[i] = make_fixnum(cp[i]);
      xvector(v)->items()[4] = make_fixnum(ntohs(sin->sin_port));
      return v;
    }
    case AF_INET6: {
      auto* sin6 = reinterpret_cast<const sockaddr_in6*>(sa);
      Value v = make_vector(9, Qnil);
      const uint16_t* ip6 = reinterpret_cast<const uint16_t*>(&sin6->sin6_addr);
      for (int i = 0; i < 8; ++i) xvector(v)->items()[i] = make_fixnum(ntohs(ip6[i]));
      xvector(v)->items()[8] = make_fixnum(ntohs(sin6->sin6_port));
      return v;
    }
    case AF_LOCAL: {
      auto* sun = reinterpret_cast<const sockaddr_un*>(sa);
      ptrdiff_t name_length = ptrdiff_t(len) - ptrdiff_t(offsetof(sockaddr_un, sun_path));
      if (name_length > 0 && sun->sun_path[0] != '\0') name_length = ptrdiff_t(strnlen(sun->sun_path, size_t(name_length)));
      if (name_length < 0) name_length = 0;
      return make_unibyte_string(std::string_view(sun->sun_path, size_t(name_length)));
    }
    default: {
      ptrdiff_t n = ptrdiff_t(len) - ptrdiff_t(offsetof(sockaddr, sa_family) + sizeof sa->sa_family);
      Value v = make_vector(n, Qnil);
      auto* cp = reinterpret_cast<const unsigned char*>(&sa->sa_family) + sizeof sa->sa_family;
      for (ptrdiff_t i = 0; i < n; ++i) xvector(v)->items()[i] = make_fixnum(cp[i]);
      return cons(make_fixnum(sa->sa_family), v);
    }
  }
}

static socklen_t get_lisp_to_sockaddr_size(Value address, int* family) {
  if (vectorp(address)) {
    if (xvector(address)->size == 5) { *family = AF_INET; return sizeof(sockaddr_in); }
    if (xvector(address)->size == 9) { *family = AF_INET6; return sizeof(sockaddr_in6); }
  } else if (stringp(address)) {
    *family = AF_LOCAL;
    return sizeof(sockaddr_un);
  } else if (consp(address) && fixnump(XCAR(address)) && vectorp(XCDR(address))) {
    *family = int(xfixnum(XCAR(address)));
    return socklen_t(xvector(XCDR(address))->size + sizeof(sa_family_t));
  }
  return 0;
}

static void conv_lisp_to_sockaddr(int family, Value address, sockaddr* sa, socklen_t len) {
  memset(sa, 0, len);
  if (vectorp(address)) {
    Value* c = xvector(address)->items();
    if (family == AF_INET) {
      auto* sin = reinterpret_cast<sockaddr_in*>(sa);
      sin->sin_port = htons(uint16_t(xfixnum(c[4])));
      auto* cp = reinterpret_cast<unsigned char*>(&sin->sin_addr);
      for (int i = 0; i < 4; ++i)
        if (fixnump(c[i])) cp[i] = uint8_t(xfixnum(c[i]) & 0xff);
      sa->sa_family = sa_family_t(family);
    } else if (family == AF_INET6) {
      auto* sin6 = reinterpret_cast<sockaddr_in6*>(sa);
      sin6->sin6_port = htons(uint16_t(xfixnum(c[8])));
      uint16_t* ip6 = reinterpret_cast<uint16_t*>(&sin6->sin6_addr);
      for (int i = 0; i < 8; ++i)
        if (fixnump(c[i])) ip6[i] = htons(uint16_t(xfixnum(c[i]) & 0xffff));
      sa->sa_family = sa_family_t(family);
    }
    return;
  }
  if (stringp(address)) {
    if (family == AF_LOCAL) {
      auto* sun = reinterpret_cast<sockaddr_un*>(sa);
      std::string_view s = xstring(address)->sv();
      for (size_t i = 0; i < sizeof sun->sun_path && i < s.size() && s[i]; ++i) sun->sun_path[i] = s[i];
      sa->sa_family = sa_family_t(family);
    }
    return;
  }
  // (FAMILY . [BYTES...])
  Value v = XCDR(address);
  sa->sa_family = sa_family_t(family);
  auto* cp = reinterpret_cast<unsigned char*>(sa) + sizeof(sa_family_t);
  for (uint64_t i = 0; i < xvector(v)->size; ++i)
    if (fixnump(xvector(v)->items()[i])) *cp++ = uint8_t(xfixnum(xvector(v)->items()[i]) & 0xff);
}

// ------------------------------------------------------------ socket options
enum OptType { SOPT_UNKNOWN, SOPT_BOOL, SOPT_INT, SOPT_IFNAME, SOPT_LINGER };
struct SockOpt {
  const char* name;
  int level, num;
  OptType type;
};
static const SockOpt socket_options[] = {
#ifdef SO_BINDTODEVICE
    {":bindtodevice", SOL_SOCKET, SO_BINDTODEVICE, SOPT_IFNAME},
#endif
    {":broadcast", SOL_SOCKET, SO_BROADCAST, SOPT_BOOL},
    {":dontroute", SOL_SOCKET, SO_DONTROUTE, SOPT_BOOL},
    {":keepalive", SOL_SOCKET, SO_KEEPALIVE, SOPT_BOOL},
    {":linger", SOL_SOCKET, SO_LINGER, SOPT_LINGER},
    {":oobinline", SOL_SOCKET, SO_OOBINLINE, SOPT_BOOL},
#ifdef SO_PRIORITY
    {":priority", SOL_SOCKET, SO_PRIORITY, SOPT_INT},
#endif
    {":reuseaddr", SOL_SOCKET, SO_REUSEADDR, SOPT_BOOL},
    {":nodelay", IPPROTO_TCP, TCP_NODELAY, SOPT_BOOL},
    {nullptr, 0, 0, SOPT_UNKNOWN}};

// 1 if OPT is a known option (and was set), 0 if unknown; errors on failure.
static int set_socket_option(int s, Value opt, Value val) {
  if (!symbolp(opt)) wrong_type(Qsymbolp, opt);
  std::string name(symbol_name(opt));
  const SockOpt* so = socket_options;
  for (; so->name; ++so)
    if (name == so->name) break;
  int ret = 0;
  switch (so->type) {
    case SOPT_BOOL: {
      int optval = nilp(val) ? 0 : 1;
      ret = setsockopt(s, so->level, so->num, &optval, sizeof optval);
      break;
    }
    case SOPT_INT: {
      if (!fixnump(val)) error("Bad option value for %s", name.c_str());
      int optval = int(xfixnum(val));
      ret = setsockopt(s, so->level, so->num, &optval, sizeof optval);
      break;
    }
    case SOPT_IFNAME: {
      char devname[IFNAMSIZ + 1] = {};
      if (stringp(val)) {
        std::string_view v = xstring(val)->sv();
        memcpy(devname, v.data(), std::min(v.size(), size_t(IFNAMSIZ)));
      } else if (!nilp(val)) {
        error("Bad option value for %s", name.c_str());
      }
      ret = setsockopt(s, so->level, so->num, devname, IFNAMSIZ);
      break;
    }
    case SOPT_LINGER: {
      linger l{};
      l.l_onoff = nilp(val) ? 0 : 1;
      l.l_linger = fixnump(val) ? int(xfixnum(val)) : 0;
      ret = setsockopt(s, so->level, so->num, &l, sizeof l);
      break;
    }
    default: return 0;
  }
  if (ret < 0) {
    int e = errno;
    xsignal3(Qfile_error, make_string_auto("Cannot set network option"), opt, make_string_auto(strerror(e)));
  }
  return 1;
}

// ------------------------------------------------------------ coding
static void set_network_socket_coding_system(ProcObj* p, Value host, Value service, Value name) {
  Value op = Qnil;
  if (!nilp(host) && !nilp(service)) op = list({Q<"open-network-stream">, name, p->buffer, host, service});
  GcRoot k(op);
  setup_process_coding(p, pget(p->contact, Q<":coding">), op);
}

// ------------------------------------------------------------ servers
static void server_accept_connection(Value server);

static void watch_listener(ProcObj* p) {
  Value server = p->self;
  p->listen_watch = register_fd(p->out_fd, POLLIN, [server](int, short) {
    ProcObj* ps = native_of<ProcObj>(server);
    if (ps->status == ProcObj::St::Listen) server_accept_connection(server);
  });
}

static int connect_counter = 0;

static void server_accept_connection(Value server) {
  ProcObj* ps = native_of<ProcObj>(server);
  USockaddr saddr;
  socklen_t len = sizeof saddr;
#if defined(SOCK_CLOEXEC)
  int s = accept4(ps->out_fd, &saddr.sa, &len, SOCK_CLOEXEC);
#else
  int s = el::platform::finish_socket(accept(ps->out_fd, &saddr.sa, &len), true, false);
#endif
  if (s < 0) {
    int code = errno;
    if (code != EAGAIN && code != EWOULDBLOCK && !nilp(ps->log))
      call(ps->log, {server, Qnil, make_string_auto("accept failed with code" + std::to_string(code) + "\n")});
    return;
  }
  connect_counter++;
  Value host = Qt, service = Qnil, caller;
  std::string sname = std::string(xstring(ps->name)->sv());
  char buf[128];
  if (saddr.sa.sa_family == AF_INET) {
    auto* ip = reinterpret_cast<unsigned char*>(&saddr.in.sin_addr.s_addr);
    int port = ntohs(saddr.in.sin_port);
    snprintf(buf, sizeof buf, "%d.%d.%d.%d", ip[0], ip[1], ip[2], ip[3]);
    host = make_string_auto(buf);
    service = make_fixnum(port);
    caller = make_string_auto(" <" + std::string(buf) + ":" + std::to_string(port) + ">");
  } else if (saddr.sa.sa_family == AF_INET6) {
    const uint16_t* ip6 = reinterpret_cast<const uint16_t*>(&saddr.in6.sin6_addr);
    int port = ntohs(saddr.in6.sin6_port);
    snprintf(buf, sizeof buf, "%x:%x:%x:%x:%x:%x:%x:%x", ntohs(ip6[0]), ntohs(ip6[1]), ntohs(ip6[2]), ntohs(ip6[3]),
             ntohs(ip6[4]), ntohs(ip6[5]), ntohs(ip6[6]), ntohs(ip6[7]));
    host = make_string_auto(buf);
    service = make_fixnum(port);
    caller = make_string_auto(" <[" + std::string(buf) + "]:" + std::to_string(port) + ">");
  } else {
    caller = make_string_auto(" <" + std::to_string(connect_counter) + ">");
  }
  GcRoot k1(host), k2(service), k3(caller);
  // A server with a filter (other than the default) gets no buffer; else a
  // new buffer named after the server's buffer (or name) and the caller.
  Value buffer = Qnil;
  if (!(ps->filter == Q<"internal-default-process-filter">) && !nilp(ps->filter) && !(ps->filter == Qt)) {
    buffer = Qnil;
  } else {
    Value base = pvecp(ps->buffer, PVec::Buffer) ? call(Q<"buffer-name">, {ps->buffer}) : ps->name;
    buffer = call(Q<"get-buffer-create">, {call(Q<"generate-new-buffer-name">, {call(Q<"concat">, {base, caller})})});
  }
  GcRoot k4(buffer);
  auto* p = new ProcObj;
  p->kind = ProcObj::Kind::Network;
  p->name = unique_process_name(call(Q<"concat">, {ps->name, caller}));
  p->buffer = buffer;
  p->filter = ps->filter;
  p->sentinel = ps->sentinel;
  p->log = ps->log;
  p->plist = call(Q<"copy-sequence">, {ps->plist});
  p->query_on_exit = ps->query_on_exit;
  p->coding = ps->coding;
  p->encode_coding = ps->encode_coding;
  p->in_fd = s;
  p->out_fd = dup(s);
  fcntl(p->out_fd, F_SETFD, FD_CLOEXEC);
  set_nonblock(p->out_fd);
  p->pid = -1;
  p->reaped = true;
  Value contact = call(Q<"copy-sequence">, {ps->contact});
  contact = pput(contact, Q<":server">, Qnil);
  contact = pput(contact, Q<":host">, host);
  if (!nilp(service)) contact = pput(contact, Q<":service">, service);
  contact = pput(contact, Q<":remote">, conv_sockaddr_to_lisp(&saddr.sa, len));
  USockaddr sa1;
  socklen_t len1 = sizeof sa1;
  if (getsockname(s, &sa1.sa, &len1) == 0) contact = pput(contact, Q<":local">, conv_sockaddr_to_lisp(&sa1.sa, len1));
  p->contact = contact;
  p->status = ProcObj::St::Run;
  Value proc = register_process(p);
  GcRoot k5(proc);
  init_process_mark(p);
  Value host_string = stringp(host) ? host : make_string_auto("-");
  if (!nilp(ps->log))
    call(ps->log, {server, proc, call(Q<"concat">, {make_string_auto("accept from "), host_string, make_string_auto("\n")})});
  run_sentinel_msg(p, call(Q<"concat">, {make_string_auto("open from "), host_string, make_string_auto("\n")}));
}

// ------------------------------------------------------------ connecting
// Try each (PROTOCOL . ADDRESS) in ADDRINFOS; set up P's socket.
static int last_connect_errno = 0;
static void connect_network_socket(ProcObj* p, Value addrinfos, int socktype, bool nowait) {
  int s = -1, xerrno = 0, family = AF_UNSPEC;
  USockaddr sa;
  socklen_t addrlen = 0;
  Value contact = p->contact;
  GcRoot kc(contact);
  for (; consp(addrinfos); addrinfos = XCDR(addrinfos)) {
    Value addrinfo = XCAR(addrinfos);
    int protocol = int(xfixnum(XCAR(addrinfo)));
    Value ip_address = XCDR(addrinfo);
    addrlen = get_lisp_to_sockaddr_size(ip_address, &family);
    if (!addrlen || addrlen > sizeof sa) continue;
    conv_lisp_to_sockaddr(family, ip_address, &sa.sa, addrlen);
    const bool nonblock = nowait && !p->server;
    int st = socktype | el::platform::sock_cloexec | (nonblock ? el::platform::sock_nonblock : 0);
    s = el::platform::finish_socket(socket(family, st, protocol), true, nonblock);
    if (s < 0) {
      xerrno = errno;
      continue;
    }
    if (!p->server && socktype == SOCK_DGRAM) break;
    // Known options in the argument list are set; others are ignored.
    for (Value params = contact; consp(params) && consp(XCDR(params)); params = XCDR(XCDR(params)))
      set_socket_option(s, XCAR(params), XCAR(XCDR(params)));
    if (p->server) {
      // SO_REUSEADDR = 1 is the default for server sockets.
      if (nilp(call(Q<"plist-member">, {contact, Q<":reuseaddr">}))) {
        int optval = 1;
        setsockopt(s, SOL_SOCKET, SO_REUSEADDR, &optval, sizeof optval);
      }
      if (::bind(s, &sa.sa, addrlen) != 0) {
        // process.c: report_file_error, no further addresses are tried.
        int e = errno;
        close(s);
        xsignal2(Qfile_error, make_string_auto("Cannot bind server socket"), make_string_auto(strerror(e)));
      }
      // A port of 0 means the kernel chose one: report it back.
      if (family == AF_INET || family == AF_INET6) {
        USockaddr sa1;
        socklen_t len1 = sizeof sa1;
        if (getsockname(s, &sa1.sa, &len1) == 0) {
          if (family == AF_INET) sa.in.sin_port = sa1.in.sin_port;
          else sa.in6.sin6_port = sa1.in6.sin6_port;
          Value service = make_fixnum(family == AF_INET ? ntohs(sa1.in.sin_port) : ntohs(sa1.in6.sin6_port));
          contact = pput(contact, Q<":service">, service);
        }
      }
      if (socktype != SOCK_DGRAM && listen(s, p->backlog) != 0) {
        int e = errno;
        close(s);
        xsignal2(Qfile_error, make_string_auto("Cannot listen on server socket"), make_string_auto(strerror(e)));
      }
      break;
    }
    int ret;
    do ret = ::connect(s, &sa.sa, addrlen);
    while (ret < 0 && errno == EINTR);
    if (ret == 0) break;
    if (nowait && errno == EINPROGRESS) {
      // process.c: the remaining addresses are kept in the status so a
      // failed asynchronous connect can try the next one.
      p->pending_addrinfos = XCDR(addrinfos);
      break;
    }
    xerrno = errno;
    close(s);
    s = -1;
  }
  if (s >= 0) {
    if (socktype == SOCK_DGRAM) {
      p->datagram = true;
      if (p->server) {
        Value remote = pget(contact, Q<":remote">);
        p->datagram_address = remote;
      } else {
        p->datagram_address = conv_sockaddr_to_lisp(&sa.sa, addrlen);
      }
    }
    contact = pput(contact, p->server ? Q<":local"> : Q<":remote">, conv_sockaddr_to_lisp(&sa.sa, addrlen));
    if (!p->server) {
      USockaddr sa1;
      socklen_t len1 = sizeof sa1;
      if (getsockname(s, &sa1.sa, &len1) == 0) contact = pput(contact, Q<":local">, conv_sockaddr_to_lisp(&sa1.sa, len1));
    }
  }
  p->contact = contact;
  if (s < 0) {
    const char* err = p->server ? "make server process failed" : "make client process failed";
    if (xerrno == 0) xerrno = EADDRNOTAVAIL;
    last_connect_errno = xerrno;
    xsignal3(Qfile_error, make_string_auto(err), make_string_auto(strerror(xerrno)), contact);
  }
  p->in_fd = s;
  p->out_fd = dup(s);
  fcntl(p->out_fd, F_SETFD, FD_CLOEXEC);
  set_nonblock(p->out_fd);
  if (p->server && socktype != SOCK_DGRAM) {
    p->status = ProcObj::St::Listen;
    watch_listener(p);
  } else if (nowait && !p->server && socktype != SOCK_DGRAM) {
    // Connection in progress: becomes `open' (sentinel "open\n") or
    // `failed' once the socket is writable.
    p->status = ProcObj::St::Connect;
    Value proc = p->self;
    p->connect_watch = register_fd(p->in_fd, POLLOUT, [proc](int fd, short) {
      ProcObj* q = native_of<ProcObj>(proc);
      unregister_fd(q->connect_watch);
      q->connect_watch = -1;
      int err = 0;
      socklen_t elen = sizeof err;
      if (getsockopt(fd, SOL_SOCKET, SO_ERROR, &err, &elen) != 0) err = errno;
      if (err && consp(q->pending_addrinfos)) {
        // wait_reading_process_output: deactivate, then connect to the
        // next address.
        Value rest = q->pending_addrinfos;
        GcRoot kr(rest);
        q->pending_addrinfos = Qnil;
        tls_deinit(q);
        if (q->out_fd >= 0) { close(q->out_fd); q->out_fd = -1; }
        if (q->in_fd >= 0) { close(q->in_fd); q->in_fd = -1; }
        extern void retry_network_connect(ProcObj*, Value);
        retry_network_connect(q, rest);
        return;
      }
      if (err) {
        q->status = ProcObj::St::Failed;
        q->code = err;
        q->fail_msg = "failed with code " + std::to_string(err) + "\n";
        tls_deinit(q);
        if (q->out_fd >= 0) { close(q->out_fd); q->out_fd = -1; }
        if (q->in_fd >= 0) { close(q->in_fd); q->in_fd = -1; }
        q->status_changed = true;
        run_sentinel_msg(q, make_string_auto(q->fail_msg));
        q->status_changed = false;
      } else if (nilp(q->tls_boot_parameters) && !tls_active(q)) {
        q->status = ProcObj::St::Run;
        run_sentinel_msg(q, make_string_auto("open\n"));
      }
      // Otherwise an incomplete TLS setup defers the sentinel until the
      // handshake finishes (finish_after_tls_connection).
    });
  } else {
    p->status = ProcObj::St::Run;
  }
  // process.c connect_network_socket: continue an asynchronous TLS
  // connection with the :tls-parameters.
  if (!nilp(p->tls_boot_parameters) && p->in_fd >= 0 && !p->server) tls_boot_after_connect(p);
}

void retry_network_connect(ProcObj* p, Value addrinfos) {
  try {
    connect_network_socket(p, addrinfos, SOCK_STREAM, true);
  } catch (LispSignal& e) {
    // All remaining addresses failed synchronously: the connection fails
    // with the last error (wait_reading_process_output status (failed ERR)).
    p->status = ProcObj::St::Failed;
    p->code = last_connect_errno;
    p->fail_msg = "failed with code " + std::to_string(last_connect_errno) + "\n";
    p->status_changed = true;
    run_sentinel_msg(p, make_string_auto(p->fail_msg));
    p->status_changed = false;
  }
}

static Value lookup_error_msg(Value host, const char* service, int ret) {
  const char* str = gai_strerror(ret);
  return call(Q<"format">, {make_string_auto("%s/%s %s"), host, make_string_auto(service ? service : "0"),
                            make_string_auto(str)});
}

static Value make_network_process(Rest r) {
  if (r.n == 0) return Qnil;
  if (r.n % 2) xsignal2(Qwrong_number_of_arguments, Q<"make-network-process">, make_fixnum(r.n));
  Value contact = Qnil;
  for (int64_t i = r.n; i-- > 0;) contact = cons(r[i], contact);
  GcRoot kc(contact);
  Value tem = pget(contact, Q<":type">);
  int socktype;
  if (nilp(tem)) socktype = SOCK_STREAM;
  else if (tem == Q<"datagram">) socktype = SOCK_DGRAM;
  else if (tem == Q<"seqpacket">) socktype = SOCK_SEQPACKET;
  else error("Unsupported connection type");
  Value name = pget(contact, Q<":name">);
  if (!stringp(name)) error(":name value not a string");
  Value buffer = pget(contact, Q<":buffer">), filter = pget(contact, Q<":filter">), sentinel = pget(contact, Q<":sentinel">);
  Value server = pget(contact, Q<":server">);
  bool nowait = !nilp(pget(contact, Q<":nowait">));
  if (!nilp(server) && nowait) error("`:server' is incompatible with `:nowait'");
  Value address = nilp(server) ? pget(contact, Q<":remote">) : pget(contact, Q<":local">);
  Value addrinfos = Qnil, host = Qnil, service = Qnil;
  GcRoot k1(addrinfos), k2(host), k3(service);
  int family = AF_UNSPEC;
  int port = 0;
  if (!nilp(address)) {
    if (!get_lisp_to_sockaddr_size(address, &family)) error("Malformed :address");
    addrinfos = list1(cons(make_fixnum(0), address));
  } else {
    tem = pget(contact, Q<":family">);
    if (nilp(tem)) family = AF_UNSPEC;
    else if (tem == Q<"local">) family = AF_LOCAL;
    else if (tem == Q<"ipv6">) family = AF_INET6;
    else if (tem == Q<"ipv4">) family = AF_INET;
    else if (fixnump(tem)) family = int(xfixnum(tem));
    else error("Unknown address family");
    service = pget(contact, Q<":service">);
    host = pget(contact, Q<":host">);
    if (nilp(host)) {
      if (family != AF_LOCAL) host = make_string_auto(family == AF_INET6 ? "::1" : "127.0.0.1");
    } else {
      if (host == Q<"local">) host = make_string_auto(family == AF_INET6 ? "::1" : "127.0.0.1");
      if (!stringp(host)) wrong_type(Qstringp, host);
    }
    if (family == AF_LOCAL) {
      if (!nilp(host)) {
        call(Q<"message">, {make_string_auto(":family local ignores the :host property")});
        contact = pput(contact, Q<":host">, Qnil);
        host = Qnil;
      }
      if (!stringp(service)) wrong_type(Qstringp, service);
      if (xstring(service)->nbytes() >= int64_t(sizeof(sockaddr_un{}.sun_path)))
        error("Service name too long");
      addrinfos = list1(cons(make_fixnum(0), service));
    } else {
      // Service: t means any port (servers), an integer, or a name.
      const char* portstring = nullptr;
      std::string portbuf;
      if (fixnump(service)) {
        port = int(xfixnum(service));
        portbuf = std::to_string(port);
        portstring = portbuf.c_str();
      } else if (service == Qt) {
        port = 0;
        portstring = "0";
      } else if (stringp(service)) {
        portbuf = std::string(xstring(service)->sv());
        portstring = portbuf.c_str();
      } else {
        error("Unknown service: %s", "");
      }
      addrinfo hints{};
      hints.ai_flags = AI_ADDRCONFIG;
      hints.ai_family = family;
      hints.ai_socktype = socktype;
      std::string h(xstring(host)->sv());
      if (xstring(host)->multibyte() && xstring(host)->size != xstring(host)->nbytes())
        error("Non-ASCII hostname %s detected, please use `puny-encode-domain'", h.c_str());
      addrinfo* res = nullptr;
      int ret = getaddrinfo(h.c_str(), portstring, &hints, &res);
      if (ret) {
        Value msg = lookup_error_msg(host, portstring, ret);
        xsignal1(Qerror, msg);
      }
      Value rev = Qnil;
      for (addrinfo* lres = res; lres; lres = lres->ai_next)
        rev = cons(cons(make_fixnum(lres->ai_protocol), conv_sockaddr_to_lisp(lres->ai_addr, lres->ai_addrlen)), rev);
      freeaddrinfo(res);
      addrinfos = nreverse_list(rev);
      // getaddrinfo with ai_socktype set yields one entry per address.
    }
  }
  if (!nilp(buffer)) buffer = call(Q<"get-buffer-create">, {buffer, Qnil});
  auto* p = new ProcObj;
  p->kind = ProcObj::Kind::Network;
  p->name = unique_process_name(name);
  p->contact = contact;
  p->plist = call(Q<"copy-sequence">, {pget(contact, Q<":plist">)});
  p->buffer = buffer;
  p->sentinel = sentinel;
  p->filter = filter;
  p->log = pget(contact, Q<":log">);
  p->query_on_exit = nilp(pget(contact, Q<":noquery">));
  p->pid = -1;
  p->reaped = true;
  p->server = !nilp(server);
  p->backlog = fixnump(server) ? int(xfixnum(server)) : 5;
  p->nonblocking_client = nowait && nilp(server);
  {
    Value tp = pget(contact, Q<":tls-parameters">);
    if (!nilp(tp) && !consp(tp)) wrong_type(Qlistp, tp);
    p->tls_boot_parameters = tp;
  }
  Value proc = register_process(p);
  GcRoot k4(proc);
  try {
    set_network_socket_coding_system(p, host, service, name);
    connect_network_socket(p, addrinfos, socktype, nowait);
  } catch (...) {
    std::erase(process_table(), proc);
    throw;
  }
  if (!nilp(pget(p->contact, Q<":stop">))) {
    if (p->status == ProcObj::St::Listen) p->stopped_listener = true;
    else p->status = ProcObj::St::Stop;
  }
  init_process_mark(p);
  return proc;
}

// ------------------------------------------------------------ datagrams
ssize_t send_datagram(ProcObj* p, const std::string& data) {
  int family;
  socklen_t len = get_lisp_to_sockaddr_size(p->datagram_address, &family);
  if (!len) return ::send(p->in_fd, data.data(), data.size(), 0);
  USockaddr sa;
  conv_lisp_to_sockaddr(family, p->datagram_address, &sa.sa, len);
  ssize_t w;
  do w = ::sendto(p->in_fd, data.data(), data.size(), 0, &sa.sa, len);
  while (w < 0 && errno == EINTR);
  return w;
}

ssize_t recv_datagram(ProcObj* p, char* buf, size_t len) {
  USockaddr sa;
  socklen_t slen = sizeof sa;
  ssize_t n = ::recvfrom(p->out_fd, buf, len, 0, &sa.sa, &slen);
  // A datagram server answers whoever sent the last datagram.
  if (n >= 0 && slen > 0 && p->server) p->datagram_address = conv_sockaddr_to_lisp(&sa.sa, slen);
  return n;
}

// ------------------------------------------------------------ interfaces
static Value network_interface_list(bool full, int match) {
  ifaddrs* ifap;
  if (getifaddrs(&ifap) != 0) return Qnil;
  Value res = Qnil;
  for (ifaddrs* it = ifap; it; it = it->ifa_next) {
    if (!it->ifa_addr) continue;
    int fam = it->ifa_addr->sa_family;
    if (match != AF_UNSPEC && fam != match) continue;
    socklen_t len;
    int addr_len;
    uint32_t *maskp, *addrp;
    if (fam == AF_INET) {
      maskp = reinterpret_cast<uint32_t*>(&reinterpret_cast<sockaddr_in*>(it->ifa_netmask)->sin_addr);
      addrp = reinterpret_cast<uint32_t*>(&reinterpret_cast<sockaddr_in*>(it->ifa_addr)->sin_addr);
      len = sizeof(sockaddr_in);
      addr_len = 1;
    } else if (fam == AF_INET6) {
      maskp = reinterpret_cast<uint32_t*>(&reinterpret_cast<sockaddr_in6*>(it->ifa_netmask)->sin6_addr);
      addrp = reinterpret_cast<uint32_t*>(&reinterpret_cast<sockaddr_in6*>(it->ifa_addr)->sin6_addr);
      len = sizeof(sockaddr_in6);
      addr_len = 4;
    } else {
      continue;
    }
    Value addr = conv_sockaddr_to_lisp(it->ifa_addr, len);
    Value elt;
    if (full) {
      // The netmask's family may be unset (Bug#74907); the broadcast
      // address is computed from address and netmask.
      it->ifa_netmask->sa_family = sa_family_t(fam);
      elt = list1(conv_sockaddr_to_lisp(it->ifa_netmask, len));
      for (int i = 0; i < addr_len; i++) {
        uint32_t mask = maskp[i];
        maskp[i] = (addrp[i] & mask) | ~mask;
      }
      elt = cons(conv_sockaddr_to_lisp(it->ifa_netmask, len), elt);
      elt = cons(addr, elt);
    } else {
      elt = addr;
    }
    res = cons(cons(make_string_auto(it->ifa_name), elt), res);
  }
  freeifaddrs(ifap);
  return res;
}

EL_INIT_PRIO(init_netproc, 160) {
  DEFUN("make-network-process", (Rest r) -> Value { return make_network_process(r); });
  DEFUN("network-lookup-address-info", (Value name, Opt<Value> family, Opt<Value> hint) -> Value {
    if (!stringp(name)) wrong_type(Qstringp, name);
    addrinfo hints{};
    Value fam = family.value_or(Qnil);
    if (nilp(fam)) hints.ai_family = AF_UNSPEC;
    else if (fam == Q<"ipv4">) hints.ai_family = AF_INET;
    else if (fam == Q<"ipv6">) hints.ai_family = AF_INET6;
    else error("Unsupported family");
    Value h = hint.value_or(Qnil);
    if (nilp(h)) hints.ai_flags = 0;
    else if (h == Q<"numeric">) hints.ai_flags = AI_NUMERICHOST;
    else error("Unsupported hints value");
    hints.ai_socktype = SOCK_DGRAM;
    String* s = xstring(name);
    if (s->multibyte() && s->size != s->nbytes())
      error("Non-ASCII hostname %s detected, please use `puny-encode-domain'", std::string(s->sv()).c_str());
    addrinfo* res = nullptr;
    std::string host(s->sv());
    int ret = getaddrinfo(host.c_str(), nullptr, &hints, &res);
    if (ret) {
      call(Q<"message">, {make_string_auto("%s"), lookup_error_msg(name, nullptr, ret)});
      return Qnil;
    }
    Value addresses = Qnil;
    for (addrinfo* l = res; l; l = l->ai_next)
      if (l->ai_family == AF_INET || l->ai_family == AF_INET6)
        addresses = cons(conv_sockaddr_to_lisp(l->ai_addr, l->ai_addrlen), addresses);
    freeaddrinfo(res);
    return nreverse_list(addresses);
  });
  DEFUN("format-network-address", (Value address, Opt<Value> omit_port) -> Value {
    bool omit = omit_port && !nilp(*omit_port);
    if (stringp(address)) return address;
    if (vectorp(address)) {
      int64_t size = int64_t(xvector(address)->size);
      Value* c = xvector(address)->items();
      const char* fmt;
      int nargs;
      if (size == 4 || (size == 5 && omit)) fmt = "%d.%d.%d.%d", nargs = 4;
      else if (size == 5) fmt = "%d.%d.%d.%d:%d", nargs = 5;
      else if (size == 8 || (size == 9 && omit)) fmt = "%x:%x:%x:%x:%x:%x:%x:%x", nargs = 8;
      else if (size == 9) fmt = "[%x:%x:%x:%x:%x:%x:%x:%x]:%d", nargs = 9;
      else return Qnil;
      GcVec args;
      args.push_back(make_string_auto(fmt));
      for (int i = 0; i < nargs; ++i) {
        if (!fixnump(c[i]) || xfixnum(c[i]) < 0 || xfixnum(c[i]) > 65535) return Qnil;
        if (nargs <= 5 && i < 4 && xfixnum(c[i]) > 255) return Qnil;
        args.push_back(c[i]);
      }
      return funcall(Q<"format">, args.data(), int64_t(args.size()));
    }
    if (consp(address)) return call(Q<"format">, {make_string_auto("<Family %d>"), car(address)});
    return Qnil;
  });
  DEFUN("set-network-process-option", (Value process, Value option, Value value, Opt<Value> no_error) -> Value {
    ProcObj* p = proc_of(process);
    if (p->kind != ProcObj::Kind::Network) error("Process is not a network process");
    if (p->in_fd < 0) error("Process is not running");
    if (set_socket_option(p->in_fd, option, value)) {
      p->contact = pput(p->contact, option, value);
      return Qt;
    }
    if (!no_error || nilp(*no_error)) error("Unknown or unsupported option");
    return Qnil;
  });
  DEFUN("process-datagram-address", (Value process) -> Value {
    ProcObj* p = proc_of(process);
    if (!p->datagram) return Qnil;
    return p->datagram_address;
  });
  DEFUN("set-process-datagram-address", (Value process, Value address) -> Value {
    ProcObj* p = proc_of(process);
    if (!p->datagram) return Qnil;
    int family;
    if (!get_lisp_to_sockaddr_size(address, &family)) return Qnil;
    p->datagram_address = address;
    return address;
  });
  DEFUN("network-interface-list", (Opt<Value> full, Opt<Value> family) -> Value {
    Value f = family.value_or(Qnil);
    int match = AF_UNSPEC;
    if (f == Q<"ipv4">) match = AF_INET;
    else if (f == Q<"ipv6">) match = AF_INET6;
    else if (!nilp(f)) error("Unsupported address family");
    return network_interface_list(full && !nilp(*full), match);
  });
  DEFUN("network-interface-info", (Value ifname) -> Value {
    if (!stringp(ifname)) wrong_type(Qstringp, ifname);
    if (xstring(ifname)->nbytes() >= IFNAMSIZ) error("interface name too long");
    std::string name(xstring(ifname)->sv());
    int s = el::platform::finish_socket(socket(AF_INET, SOCK_STREAM | el::platform::sock_cloexec, 0), true, false);
    if (s < 0) return Qnil;
    Value elts[5] = {Qnil, Qnil, Qnil, Qnil, Qnil};
    bool any = false;
    ifreq rq{};
    strncpy(rq.ifr_name, name.c_str(), IFNAMSIZ - 1);
    if (ioctl(s, SIOCGIFFLAGS, &rq) == 0) {
      int flags = rq.ifr_flags;
      static const std::pair<int, const char*> flag_names[] = {
          {IFF_UP, "up"},           {IFF_BROADCAST, "broadcast"}, {IFF_DEBUG, "debug"},
          {IFF_LOOPBACK, "loopback"}, {IFF_POINTOPOINT, "pointopoint"}, {IFF_RUNNING, "running"},
          {IFF_NOARP, "noarp"},     {IFF_PROMISC, "promisc"},     {IFF_NOTRAILERS, "notrailers"},
          {IFF_ALLMULTI, "allmulti"}, {IFF_MULTICAST, "multicast"},
#ifdef IFF_MASTER   // Linux bonding / media flags
          {IFF_MASTER, "master"},   {IFF_SLAVE, "slave"},       {IFF_PORTSEL, "portsel"},
          {IFF_AUTOMEDIA, "automedia"}, {IFF_DYNAMIC, "dynamic"},
#endif
      };
      Value fl = Qnil;
      int fnum = 1;
      for (auto [bit, nm] : flag_names) {
        if (flags & bit) {
          fl = cons(intern(nm), fl);
          flags &= ~bit;
        }
      }
      for (; flags; fnum <<= 1, flags >>= 1)
        if (flags & 1) fl = cons(make_fixnum(fnum), fl);
      elts[4] = fl;
      any = true;
    }
#ifdef SIOCGIFHWADDR   // Linux; BSDs report the link address through getifaddrs only
    if (ioctl(s, SIOCGIFHWADDR, &rq) == 0) {
      Value hw = make_vector(6, Qnil);
      for (int n = 0; n < 6; ++n) xvector(hw)->items()[n] = make_fixnum(uint8_t(rq.ifr_hwaddr.sa_data[n]));
      elts[3] = cons(make_fixnum(rq.ifr_hwaddr.sa_family), hw);
      any = true;
    }
#endif
    if (ioctl(s, SIOCGIFNETMASK, &rq) == 0) {
#ifdef ifr_netmask
      elts[2] = conv_sockaddr_to_lisp(&rq.ifr_netmask, sizeof rq.ifr_netmask);
#else   // BSD: the netmask comes back in ifr_addr
      elts[2] = conv_sockaddr_to_lisp(&rq.ifr_addr, sizeof rq.ifr_addr);
#endif
      any = true;
    }
    if (ioctl(s, SIOCGIFBRDADDR, &rq) == 0) {
      elts[1] = conv_sockaddr_to_lisp(&rq.ifr_broadaddr, sizeof rq.ifr_broadaddr);
      any = true;
    }
    if (ioctl(s, SIOCGIFADDR, &rq) == 0) {
      elts[0] = conv_sockaddr_to_lisp(&rq.ifr_addr, sizeof rq.ifr_addr);
      any = true;
    }
    close(s);
    return any ? list({elts[0], elts[1], elts[2], elts[3], elts[4]}) : Qnil;
  });

  // process.c syms_of_process: (provide 'make-network-process SUBFEATURES).
  Value subfeatures = Qnil;
  auto add = [&](Value k, Value v) { subfeatures = cons(list({k, v}), subfeatures); };
  add(Q<":nowait">, Qt);
  add(Q<":type">, Q<"datagram">);
  add(Q<":type">, Q<"seqpacket">);
  add(Q<":family">, Q<"local">);
  add(Q<":family">, Q<"ipv4">);
  add(Q<":family">, Q<"ipv6">);
  add(Q<":service">, Qt);
  add(Q<":server">, Qt);
  for (const SockOpt* so = socket_options; so->name; ++so) subfeatures = cons(intern(so->name), subfeatures);
  funcall_lisp(Q<"provide">, {Q<"make-network-process">, subfeatures});
}

}  // namespace el
