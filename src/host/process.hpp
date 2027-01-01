// host/process.hpp — shared state of the process subsystem (process.cpp,
// netproc.cpp, pty.cpp) and the event loop's fd registration API.
//
// FD REGISTRATION API
//   Any subsystem that owns a file descriptor (gnutls sessions, inotify,
//   D-Bus, ...) can have the single event loop (wait_events, used by
//   accept-process-output / sit-for / sleep-for and Runtime::dispatch_events)
//   watch it:
//
//     int id = el::register_fd(fd, POLLIN, [](int fd, short revents) { ... });
//     el::unregister_fd(id);
//
//   The callback runs on the Lisp thread from inside the event loop and may
//   call Lisp (funcall_lisp etc.); it must not block. It may unregister
//   itself. A registered fd that becomes ready counts as "events handled",
//   so accept-process-output without a process returns t after it ran.
//   Process fds are polled internally and do not go through this table.
#pragma once
#include <unistd.h>
#include <sys/types.h>
#include <functional>
#include <optional>
#include <string>
#include <vector>
#include "gc/heap.hpp"

namespace el {

struct Tracer;

int register_fd(int fd, short events, std::function<void(int fd, short revents)> cb);
void unregister_fd(int id);

// A process object (PVec::Process). Kind distinguishes subprocesses from
// pipe/network/serial processes (process-type).
struct ProcObj final : NativeObj {
  Value name = Qnil, command = Qnil, buffer = Qnil, mark = Qnil, filter = Qnil, sentinel = Qnil;
  Value plist = Qnil, self = Qnil, coding = Qnil, stderr_target = Qnil, contact = Qnil, log = Qnil;
  Value encode_coding = Qnil;   // `coding' is the decoding coding system
  Value datagram_address = Qnil;
  enum class Kind { Real, Pipe, Network, Serial } kind = Kind::Real;
  pid_t pid = -1;
  int in_fd = -1, out_fd = -1, err_fd = -1;   // our ends: write to child / read from child
  int exit_fd = -1;                           // readable once it has exited (Linux's pidfd), -1: there is none, ask waitpid
  void forget_exit() { if (exit_fd >= 0) close(exit_fd); exit_fd = -1; }
  enum class St { Run, Stop, Exit, Signal, Closed, Open, Listen, Connect, Failed } status = St::Run;
  int code = 0;
  bool query_on_exit = true, status_changed = false, reaped = false;
  bool server = false, datagram = false, inherit_coding = false;
  std::string pending;          // undecoded bytes (partial UTF-8 sequences)
  std::string unsent;           // what is still to be written to it, oldest first (process.c write_queue)
  size_t unsent_off = 0;        // how much of `unsent' is written already
  bool big_in = false, big_out = false;   // its pipes were asked to be a megabyte (grow_pipe)
  std::string tty_in, tty_out, tty_err;   // pty slave names per stream (process-tty-name)
  std::string fail_msg;         // status message for Failed / network close
  int listen_watch = -1, connect_watch = -1;   // fd registrations (netproc.cpp)
  int backlog = 5;
  bool stopped_listener = false;
  bool nonblocking_client = false;   // made with :nowait (process.c is_non_blocking_client)
  Value tls_boot_parameters = Qnil;  // (TYPE . PROPLIST) for a :nowait TLS connection
  Value pending_addrinfos = Qnil;    // :nowait connect: addresses left to try (status (connect . ADDRINFOS))
  struct TlsSession* tls = nullptr;  // libs/gnutls_tls.cpp
  ~ProcObj() override;
  void trace(Tracer& t) override {
    for (Value v : {name, command, buffer, mark, filter, sentinel, plist, coding, stderr_target, contact, log,
                    datagram_address, encode_coding, tls_boot_parameters, pending_addrinfos})
      t.mark(v);
  }
};

// process.cpp exports for the other process TUs.
Value register_process(ProcObj* p);
Value unique_process_name(Value name);
Value plist_get_kw(const Value* args, int64_t n, const char* kw);
ProcObj* proc_of(Value p);
void run_filter(ProcObj* p, Value text);
void run_sentinel_msg(ProcObj* p, Value msg);
void init_process_mark(ProcObj* p);
void set_nonblock(int fd);
std::vector<Value>& process_table();
// Choose decode/encode coding systems like process.c (OP is the operation
// for find-operation-coding-system: start-process / open-network-stream).
void setup_process_coding(ProcObj* p, Value coding_arg, Value op_args_list);

// pty.cpp: a pseudo-terminal configured like sysdep.c child_setup_tty.
// The slave fd is the one that was configured: keep it open while the child
// is set up, because BSD kernels (macOS) reset a pty's termios when its last
// slave descriptor closes. nullopt when no pty could be had.
struct Pty {
  int master = -1;
  int slave = -1;
  std::string name;   // the slave's device path
};
std::optional<Pty> open_pty();

// libs/gnutls_tls.cpp: TLS on network processes (gnutls.c). All are no-ops
// (tls_active false) for processes without a TLS session.
bool tls_active(ProcObj* p);           // gnutls_p: reads/writes go through TLS
bool tls_ready(ProcObj* p);            // handshake done (GNUTLS_STAGE_READY)
ssize_t tls_read(ProcObj* p, char* buf, size_t n);         // emacs_gnutls_read
ssize_t tls_write(ProcObj* p, const char* buf, size_t n);  // emacs_gnutls_write
bool tls_pending(ProcObj* p);          // buffered decrypted records
void tls_deinit(ProcObj* p);           // emacs_gnutls_deinit
void tls_free(TlsSession* s);
// A :nowait connection finished connecting: run gnutls-boot with the saved
// :tls-parameters (process.c wait_reading_process_output / connect_network_socket).
void tls_boot_after_connect(ProcObj* p);
// Retry handshakes of non-blocking TLS clients; true if one is still pending.
bool tls_continue_handshakes();
// process.c finish_after_tls_connection: NSM check, then status open.
void finish_after_tls_connection(ProcObj* p);
// Run the event loop once (wait_reading_process_output with a short timeout).
void process_wait_briefly(double seconds);

}  // namespace el
